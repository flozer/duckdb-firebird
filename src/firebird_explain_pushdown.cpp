// PK-range pushdown explainability helpers.
//
// ClassifyPkRange: pure function — derives one of four normalized reasons
// from a PrimaryKeyDescriptor that was populated at ATTACH time (zero new I/O).
// The four normalized reason strings are the stable contract used by Task 5's
// SQL tests.
//
// firebird_explain_pushdown(sql VARCHAR): table function (Task 3 skeleton).
// Parses the given SQL, enforces the read-only SELECT allow-list, rejects
// direct firebird_scan() references, then returns the 14-column schema with
// zero rows (plan walk added in Task 4).

#include "firebird_explain_pushdown.hpp"
#include "firebird_scanner.hpp"
#include "firebird_query_function.hpp"
#include "firebird_query.hpp"
#include "firebird_observability.hpp" // MakeTelemetrySafeUtf8
#include "firebird_view_analysis.hpp" // LookupObjectType, ViewAnalysis, AnalyzeViewSource

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace duckdb {

// ---------------------------------------------------------------------------
//  ClassifyPkRange (Task 2)
// ---------------------------------------------------------------------------

PkRangeClassification ClassifyPkRange(const PrimaryKeyDescriptor &d) {
    if (!d.has_pk)
        return {false, "",           "no primary key",   PkRangeStrategy::SERIAL};
    if (d.columns.size() > 1)
        return {false, "",           "composite PK",     PkRangeStrategy::SERIAL};
    if (!d.single_numeric)
        return {false, d.columns[0], "non-numeric PK",   PkRangeStrategy::SERIAL};
    return     {true,  d.columns[0], "single numeric PK", PkRangeStrategy::PK_RANGE_PARTITIONABLE};
}

// ---------------------------------------------------------------------------
//  firebird_explain_pushdown() — Task 3 skeleton
// ---------------------------------------------------------------------------
//
// ExplainRow: holds one row of the 14-column output schema. Task 4 fills it;
// here the vector stays empty so valid SELECTs return 0 rows.

struct ExplainRow {
    int64_t      scan_ordinal      = 0;
    std::string  table_name;
    std::string  remote_sql;
    std::vector<std::string> projected_columns;
    std::vector<std::string> pushed_filters;
    std::vector<std::string> residual_filters;
    std::vector<std::string> not_pushed_reasons;
    // Paging columns surface as SQL NULL (not 0) when no ROWS clause was
    // pushed, so a real limit/offset of 0 is never confused with "no limit".
    bool         limit_pushed_valid  = false;
    int64_t      limit_pushed        = 0;
    bool         offset_pushed_valid = false;
    int64_t      offset_pushed       = 0;
    bool         rows_clause_valid   = false;
    std::string  rows_clause;
    bool         pk_range_eligible = false;
    std::string  pk_range_column;
    std::string  pk_range_reason;
    std::string  scan_strategy;
    bool         view_heavy_valid = false;
    bool         view_heavy       = false;
    std::vector<std::string> view_heavy_reasons;
    bool         charset_pushdown_blocked = false;
    bool         planned_partitions_valid = false;
    int64_t      planned_partitions       = 0;
    // firebird_query(alias, sql): its SQL goes to Firebird as written, so
    // there is no table and nothing DuckDB plans into it.
    bool         passthrough = false;
};

// ---------------------------------------------------------------------------
//  firebird_scan detection: walk the parsed TableRef tree recursively.
//  Returns true if any TableFunctionRef with function_name == "firebird_scan"
//  (case-insensitive) is found.
// ---------------------------------------------------------------------------

static std::string ToLower(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

// Forward declare so TableRef walker and QueryNode walker can call each other.
static bool HasFirebirdScanInNode(const QueryNode &node);

static bool HasFirebirdScanInTableRef(const TableRef *ref) {
    if (!ref) return false;
    switch (ref->type) {
    case TableReferenceType::TABLE_FUNCTION: {
        const auto &tf = ref->Cast<TableFunctionRef>();
        if (tf.function &&
            tf.function->GetExpressionClass() == ExpressionClass::FUNCTION) {
            const auto &fe = tf.function->Cast<FunctionExpression>();
#ifdef FIREBIRD_DUCKDB_V2
            if (ToLower(fe.FunctionName().GetIdentifierName()) == "firebird_scan")
#else
            if (ToLower(fe.function_name) == "firebird_scan")
#endif
                return true;
        }
        // Also recurse into a nested subquery argument if present.
        if (tf.subquery)
            return HasFirebirdScanInNode(*tf.subquery->node);
        return false;
    }
    case TableReferenceType::JOIN: {
        const auto &jr = ref->Cast<JoinRef>();
        return HasFirebirdScanInTableRef(jr.left.get()) ||
               HasFirebirdScanInTableRef(jr.right.get());
    }
    case TableReferenceType::SUBQUERY: {
        const auto &sq = ref->Cast<SubqueryRef>();
        if (sq.subquery)
            return HasFirebirdScanInNode(*sq.subquery->node);
        return false;
    }
    default:
        return false;
    }
}

static bool HasFirebirdScanInNode(const QueryNode &node) {
    // Walk CTE definitions (WITH clauses).
    // (v2.0: CommonTableExpressionInfo holds the QueryNode directly
    // (query_node); v1.5 wrapped it in a SelectStatement.)
    for (auto &kv : node.cte_map.map) {
#ifdef FIREBIRD_DUCKDB_V2
        if (kv.second && kv.second->query_node)
            if (HasFirebirdScanInNode(*kv.second->query_node))
#else
        if (kv.second && kv.second->query)
            if (HasFirebirdScanInNode(*kv.second->query->node))
#endif
            return true;
    }
    // Walk the node itself.
    if (node.type == QueryNodeType::SELECT_NODE) {
        const auto &sn = node.Cast<SelectNode>();
        if (HasFirebirdScanInTableRef(sn.from_table.get()))
            return true;
    }
    // UNION / INTERSECT / EXCEPT: recurse both branches so a firebird_scan
    // hidden inside a set operation can't evade rejection.
    if (node.type == QueryNodeType::SET_OPERATION_NODE) {
        const auto &so = node.Cast<SetOperationNode>();
        for (const auto &child : so.children) {
            if (child && HasFirebirdScanInNode(*child))
                return true;
        }
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
//  Bind / GlobalState / Function
// ---------------------------------------------------------------------------

struct ExplainPushdownBindData : public TableFunctionData {
    std::string sql;
};

struct ExplainPushdownGlobalState : public GlobalTableFunctionState {
    std::vector<ExplainRow> rows;
    idx_t cursor = 0;
    idx_t MaxThreads() const override { return 1; }
};

static unique_ptr<FunctionData>
ExplainPushdownBind(ClientContext &context,
                    TableFunctionBindInput &input,
                    vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
                    vector<Identifier> &names) {  // v2.0: Identifier names
#else
                    vector<string> &names) {
#endif
    // Require exactly one VARCHAR argument.
    if (input.inputs.size() != 1 ||
        input.inputs[0].type().id() != LogicalTypeId::VARCHAR) {
        throw BinderException(
            "firebird_explain_pushdown(sql VARCHAR): exactly one VARCHAR "
            "argument required");
    }
    const std::string sql = input.inputs[0].GetValue<std::string>();

    // --- Guard 1: parse + require exactly one SELECT statement ---
#ifdef FIREBIRD_DUCKDB_V2
    // v2.0: the Parser needs a ClientContext (connection settings, grammar).
    Parser p(context);
#else
    Parser p;
#endif
    p.ParseQuery(sql);
    if (p.statements.size() != 1 ||
        p.statements[0]->type != StatementType::SELECT_STATEMENT) {
        throw BinderException(
            "firebird_explain_pushdown: only a single read-only "
            "SELECT/WITH...SELECT is allowed");
    }

    // --- Guard 2: reject direct firebird_scan() references ---
    auto &sel = p.statements[0]->Cast<SelectStatement>();
    if (HasFirebirdScanInNode(*sel.node)) {
        throw BinderException(
            "firebird_explain_pushdown: direct firebird_scan(...) is not "
            "supported here (it would open a Firebird connection at bind). "
            "ATTACH … (TYPE firebird) and reference alias.main.table "
            "instead.");
    }

    // --- Schema: 18 columns (14 original + 4 Task 3 additions: view_heavy,
    // view_heavy_reasons, charset_pushdown_blocked, planned_partitions) ---
    names = {
        "scan_ordinal",
        "table_name",
        "remote_sql",
        "projected_columns",
        "pushed_filters",
        "residual_filters",
        "not_pushed_reasons",
        "limit_pushed",
        "offset_pushed",
        "rows_clause",
        "pk_range_eligible",
        "pk_range_column",
        "pk_range_reason",
        "scan_strategy",
        "view_heavy",
        "view_heavy_reasons",
        "charset_pushdown_blocked",
        "planned_partitions",
    };
    return_types = {
        LogicalType::BIGINT,
        LogicalType::VARCHAR,
        LogicalType::VARCHAR,
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::BIGINT,
        LogicalType::BIGINT,
        LogicalType::VARCHAR,
        LogicalType::BOOLEAN,
        LogicalType::VARCHAR,
        LogicalType::VARCHAR,
        LogicalType::VARCHAR,
        LogicalType::BOOLEAN,
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::BOOLEAN,
        LogicalType::BIGINT,
    };

    auto data = make_uniq<ExplainPushdownBindData>();
    data->sql = sql;
    return std::move(data);
}

// ---------------------------------------------------------------------------
//  Plan walk (Task 4)
// ---------------------------------------------------------------------------
//
// Recurse the optimized LogicalOperator plan in preorder (node before its
// children). For every Firebird LogicalGet (function.name == "firebird_scan")
// emit one ExplainRow, assigning scan_ordinal 1-based in visitation order.
// Build() is called capture-only — it produces the remote SQL + pushdown
// telemetry without touching Firebird (no OpenCursor). This mirrors the
// scanner's own observability capture (firebird_scanner.cpp ~696-769).
//
// limit_pushed / offset_pushed / rows_clause reflect ONLY the real pushdown:
// the row_limit= / row_offset= named-parameter path (bd.limit_override /
// bd.offset_override). SQL LIMIT is applied by DuckDB above the scan in a
// LogicalLimit node and is NOT pushed into the Firebird ROWS clause. These
// three columns are NULL for ordinary ATTACH-path SELECTs (no named params).

static void WalkPlan(LogicalOperator &op,
                     std::vector<ExplainRow> &rows,
                     int64_t &next_ordinal) {
    if (op.type == LogicalOperatorType::LOGICAL_GET) {
        auto &get = op.Cast<LogicalGet>();
#ifdef FIREBIRD_DUCKDB_V2
        if (get.function.GetName() == "firebird_scan" && get.bind_data) {
#else
        if (get.function.name == "firebird_scan" && get.bind_data) {
#endif
            auto &bd = get.bind_data->Cast<FirebirdBindData>();

            // Real pushdown only: named-param path (row_limit= / row_offset=).
            // SQL LIMIT lands in a LogicalLimit parent — not pushed to Firebird.
            const optional_idx &real_limit  = bd.limit_override;
            const optional_idx &real_offset = bd.offset_override;

            // Project the ColumnIndex list down to raw column ids (column_t),
            // matching the scanner's gstate.column_ids contract. RowId comes
            // through as COLUMN_IDENTIFIER_ROW_ID.
            std::vector<column_t> column_ids;
            const auto &col_idx = get.GetColumnIds();
            column_ids.reserve(col_idx.size());
            for (const auto &ci : col_idx) {
                column_ids.push_back(ci.GetPrimaryIndex());
            }

            // LogicalGet::table_filters keying differs by version.
#ifdef FIREBIRD_DUCKDB_V2
            // v2.0: keys are ProjectionIndex values relative to the scan's
            // projection list (the physical planner moves them as-is into
            // the scan's init input — see plan_get.cpp MoveTableFilters).
            // That is exactly the relative form Build() expects, so the
            // filters pass through unchanged.
            TableFilterSet *scan_filters =
                get.table_filters.HasFilters() ? &get.table_filters : nullptr;
#else
            // v1.5: keys are ABSOLUTE source column ids (the physical
            // planner's CreateTableFilterSet in plan_get.cpp converts them
            // to column_ids-relative positions before handing them to the
            // scan). Build() expects the relative form; passing the
            // absolute keys mis-attributed filters whenever a column's
            // absolute id differed from its position in the projected list
            // (e.g. a LABEL predicate was reported as `"ID" = ?`). Mirror
            // the physical planner's conversion so the explain row matches
            // the scanner's real telemetry.
            unique_ptr<TableFilterSet> scan_filters;
            if (!get.table_filters.filters.empty()) {
                scan_filters = make_uniq<TableFilterSet>();
                for (auto &entry : get.table_filters.filters) {
                    for (idx_t i = 0; i < column_ids.size(); ++i) {
                        if (column_ids[i] == entry.first) {
                            scan_filters->filters[i] = entry.second->Copy();
                            break;
                        }
                    }
                }
            }
#endif

            // Capture-only Build — serial WHERE, no PK bounds, no extra
            // predicate string (extra_predicates are appended below as
            // pushed_filters telemetry, exactly as the scanner does).
            //
            // pagination_order_by defaults to "RDB$DB_KEY" defensively: today
            // real_limit is provably never valid here (this function rejects
            // direct firebird_scan(...) input and limit_pushdown is
            // unsupported, so no named-param limit can reach this bind), so
            // Build's internal ORDER-BY-with-ROWS invariant never actually
            // exercises this value. If that ever changes, a display-only
            // RDB$DB_KEY default is strictly safer than relying solely on a
            // release-compiled-out D_ASSERT to catch the gap.
            size_t extra_params = 0;
            for (auto &ep : bd.extra_predicates) extra_params += ep.params.size();
            auto result = FirebirdQueryBuilder::Build(
                bd.table_name,
                bd.column_names,
                bd.column_types,
                column_ids,
#ifdef FIREBIRD_DUCKDB_V2
                scan_filters,
#else
                scan_filters.get(),
#endif
                real_limit,
                /*extra_predicate=*/"",
                &bd.column_descs,
                bd.none_encoding,
                real_offset,
                /*pagination_order_by=*/"RDB$DB_KEY",
                extra_params);

            ExplainRow r;
            r.scan_ordinal = next_ordinal++;
            r.table_name   = bd.table_name;
            // G2 (none_pushdown): re-encoded NONE-column literals carry
            // non-UTF-8 bytes; escape them for display (see
            // MakeTelemetrySafeUtf8) so Value construction cannot throw.
            r.remote_sql   = MakeTelemetrySafeUtf8(result.sql);

            // projected_columns: map column_ids -> column_names; rowid sentinel
            // surfaces as "<rowid>".
            r.projected_columns.reserve(column_ids.size());
            for (auto cid : column_ids) {
                if (cid == COLUMN_IDENTIFIER_ROW_ID) {
                    r.projected_columns.push_back("<rowid>");
                } else if (cid < bd.column_names.size()) {
                    r.projected_columns.push_back(bd.column_names[cid]);
                }
            }

            // pushed_filters: builder's pushed TableFilterSet conditions, then
            // each complex extra_predicate (LIKE / NOT IN / BETWEEN) lifted at
            // pushdown-complex time.
            r.pushed_filters = result.pushed_filter_sql;
            for (auto &ep : bd.extra_predicates) {
                r.pushed_filters.push_back(MakeTelemetrySafeUtf8(ep.sql));
            }

            // residual_filters: one placeholder per residual TableFilterSet
            // index, parallel reasons; then NONE-gated complex filters.
            r.residual_filters.reserve(result.residual_filter_indices.size());
            for (auto idx : result.residual_filter_indices) {
                r.residual_filters.push_back("filter[" + std::to_string(idx) + "]");
            }
            r.not_pushed_reasons = result.residual_filter_reasons;
            for (const auto &reason : bd.gated_complex_reasons) {
                r.residual_filters.push_back(ComplexFilterPlaceholder(reason));
                r.not_pushed_reasons.push_back(reason);
            }
            // Cardinality invariant: residual_filters and not_pushed_reasons
            // must always be parallel — one reason per residual slot.
            D_ASSERT(r.residual_filters.size() == r.not_pushed_reasons.size());

            // Paging: reflect only the real row_limit=/row_offset= pushdown.
            // NULL (via _valid=false) when no named-param override was set.
            r.limit_pushed_valid  = real_limit.IsValid();
            if (r.limit_pushed_valid) {
                r.limit_pushed = static_cast<int64_t>(real_limit.GetIndex());
            }
            r.offset_pushed_valid = real_offset.IsValid();
            if (r.offset_pushed_valid) {
                r.offset_pushed = static_cast<int64_t>(real_offset.GetIndex());
            }
            // ROWS clause — copy firebird_query.cpp:390-396 formatting.
            // Only set when the real named-param limit is present.
            if (real_limit.IsValid()) {
                if (real_offset.IsValid()) {
                    const idx_t start = real_offset.GetIndex() + 1;
                    const idx_t end   = real_offset.GetIndex() +
                                        real_limit.GetIndex();
                    r.rows_clause = "ROWS " + std::to_string(start) +
                                    " TO " + std::to_string(end);
                } else {
                    r.rows_clause = "ROWS " +
                                    std::to_string(real_limit.GetIndex());
                }
                r.rows_clause_valid = true;
            }

            // PK-range eligibility (Task 5): classify from the PrimaryKeyDescriptor
            // cached on FirebirdBindData at ATTACH time — zero I/O.
            // bd.pk_descriptor is always populated (default: has_pk=false) so
            // ClassifyPkRange can be called unconditionally for any firebird_scan
            // LogicalGet.
            // Note: LogicalGet::GetTable() returns nullptr for firebird_scan
            // because the function does not register a get_bind_info callback;
            // the bind-data descriptor is the correct and only source.
            {
                auto c = ClassifyPkRange(bd.pk_descriptor);
                r.pk_range_eligible = c.eligible;
                r.pk_range_column   = c.column;
                r.pk_range_reason   = c.reason;
                r.scan_strategy     =
                    (c.strategy == PkRangeStrategy::PK_RANGE_PARTITIONABLE)
                        ? "pk-range-partitionable"
                        : "serial";
            }

            // planned_partitions: the REAL count PickPartitionCount would
            // pick for this table's PK range, zero additional I/O — bd.pk
            // is already populated (lazily, memoized) by
            // FirebirdTableEntry::GetScanFunction at ATTACH-bind time, the
            // same round trip a real scan already pays.
            //
            // Gated on bd.pk (not pk_range_eligible, computed just above
            // from bd.pk_descriptor): the two fields are derived
            // independently but both encode "single-column numeric PK",
            // so planned_partitions is NULL exactly when pk_range_eligible
            // is false. If either classifier's definition of "usable PK"
            // ever diverges from the other, this documented invariant
            // breaks silently — keep them in sync.
            if (bd.pk) {
                r.planned_partitions_valid = true;
                r.planned_partitions = static_cast<int64_t>(
                    PickPartitionCount(bd.pk->min_value, bd.pk->max_value));
            }

            // charset_pushdown_blocked: pure synthesis of the already-
            // computed not_pushed_reasons — no new detection logic.
            r.charset_pushdown_blocked =
                std::find(r.not_pushed_reasons.begin(),
                          r.not_pushed_reasons.end(),
                          "NONE_CHARSET") != r.not_pushed_reasons.end();

            // view_heavy / view_heavy_reasons: this is the one genuinely
            // new I/O in this function — reading RDB$RELATIONS /
            // RDB$VIEW_SOURCE requires a live connection, which capture-
            // only pushdown telemetry never needed before. Opened
            // directly from the cached conn_info (same pattern
            // FirebirdScanBind itself uses), scoped to this one lookup.
            //
            // Semantics (design doc §3): view_heavy is NULL for a base
            // table (view_heavy_valid stays false — not just "false for a
            // view that happens to be light"), and true/false only among
            // views, classifying whether the view is *heavy* (join or
            // aggregation) rather than merely "is this a view". A view
            // whose source can't be inspected is conservatively treated
            // as heavy, matching firebird_profile_table's existing
            // "treat as potentially heavy" stance for the same signal.
            {
                FirebirdConnection conn(bd.conn_info);
                std::string upper = bd.table_name;
                for (auto &c : upper) {
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                }
                std::string object_type;
                if (LookupObjectType(conn, upper, object_type) &&
                    object_type == "VIEW") {
                    r.view_heavy_valid = true;
                    ViewAnalysis va = AnalyzeViewSource(conn, upper);
                    if (!va.inspected) {
                        r.view_heavy = true;
                        r.view_heavy_reasons.push_back(
                            "view definition not inspected "
                            "(RDB$VIEW_SOURCE unavailable or unreadable)");
                    } else {
                        r.view_heavy = va.has_join || va.has_group_by ||
                                       va.has_aggregate;
                        if (va.has_join) {
                            r.view_heavy_reasons.push_back(
                                "view contains a JOIN");
                        }
                        if (va.has_group_by || va.has_aggregate) {
                            r.view_heavy_reasons.push_back(
                                "view contains aggregation "
                                "(GROUP BY or aggregate functions)");
                        }
                        if (!va.has_where) {
                            r.view_heavy_reasons.push_back(
                                "view has no WHERE filter in its "
                                "definition");
                        }
                    }
                }
            }

            rows.push_back(std::move(r));
        }
#ifdef FIREBIRD_DUCKDB_V2
        if (get.function.GetName() == "firebird_query" && get.bind_data) {
#else
        if (get.function.name == "firebird_query" && get.bind_data) {
#endif
            // Not planned by DuckDB: no projection, filter or paging is
            // pushed into it, and it is never partitioned. DuckDB applies
            // any filter written around it after the rows arrive.
            ExplainRow r;
            r.scan_ordinal = next_ordinal++;
            r.passthrough = true;
            DescribeFirebirdQueryBind(*get.bind_data, r.remote_sql, r.projected_columns);
            r.pk_range_reason = "firebird_query sends its SQL as written";
            r.scan_strategy = "passthrough";
            r.planned_partitions_valid = true;
            r.planned_partitions = 1;
            rows.push_back(std::move(r));
        }
    }
    for (auto &child : op.children) {
        WalkPlan(*child, rows, next_ordinal);
    }
}

static unique_ptr<GlobalTableFunctionState>
ExplainPushdownInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
    auto gstate = make_uniq<ExplainPushdownGlobalState>();
    const auto &bind = input.bind_data->Cast<ExplainPushdownBindData>();

    // CRITICAL (spike verdict): ExtractPlan takes the context's NON-recursive
    // lock. Calling it on the outer ClientContext (the one running this
    // function) would deadlock. A fresh Connection over the same
    // DatabaseInstance has its own ClientContext+lock and shares the ATTACHed
    // Firebird catalogs, so extraction here is safe — and execute-phase is
    // outside any held context lock.
    Connection con(*context.db);

    // Guard the optimizer: an un-optimized plan would lack filter/projection
    // pushdown and the pushdown-complex callback, defeating the report. Force
    // it on for this throwaway connection.
#ifdef FIREBIRD_DUCKDB_V2
    // v2.0: `enable_optimizer` left ClientConfig — it is a raw global setting
    // read/written through the Settings facade (settings.hpp). SESSION scope
    // stores a per-connection user setting, matching the v1.5 behaviour of
    // touching only this connection's config.
    if (!Settings::Get<EnableOptimizerSetting>(*con.context)) {
        Settings::Set<EnableOptimizerSetting>(*con.context, SetScope::SESSION, Value::BOOLEAN(true));
    }
#else
    if (!con.context->config.enable_optimizer) {
        con.context->config.enable_optimizer = true;
    }
#endif

    auto plan = con.context->ExtractPlan(bind.sql);
    if (plan) {
        int64_t next_ordinal = 1;
        WalkPlan(*plan, gstate->rows, next_ordinal);
    }
    return std::move(gstate);
}

static void ExplainPushdownFunction(ClientContext &,
                                    TableFunctionInput &input,
                                    DataChunk &output) {
    auto &g = input.global_state->Cast<ExplainPushdownGlobalState>();
    const idx_t target = STANDARD_VECTOR_SIZE;
    idx_t row = 0;

    auto make_varchar_list = [](const std::vector<std::string> &xs) {
        vector<Value> vals;
        vals.reserve(xs.size());
        for (auto &s : xs)
            vals.emplace_back(Value(s));
        return Value::LIST(LogicalType::VARCHAR, std::move(vals));
    };

    while (row < target && g.cursor < g.rows.size()) {
        const auto &r = g.rows[g.cursor++];
        output.data[0].SetValue(row, Value::BIGINT(r.scan_ordinal));
        output.data[1].SetValue(row, r.passthrough ? Value(LogicalType::VARCHAR) : Value(r.table_name));
        output.data[2].SetValue(row, Value(r.remote_sql));
        output.data[3].SetValue(row, make_varchar_list(r.projected_columns));
        output.data[4].SetValue(row, make_varchar_list(r.pushed_filters));
        output.data[5].SetValue(row, make_varchar_list(r.residual_filters));
        output.data[6].SetValue(row, make_varchar_list(r.not_pushed_reasons));
        output.data[7].SetValue(row, r.limit_pushed_valid
            ? Value::BIGINT(r.limit_pushed)
            : Value(LogicalType::BIGINT));
        output.data[8].SetValue(row, r.offset_pushed_valid
            ? Value::BIGINT(r.offset_pushed)
            : Value(LogicalType::BIGINT));
        output.data[9].SetValue(row, r.rows_clause_valid
            ? Value(r.rows_clause)
            : Value(LogicalType::VARCHAR));
        output.data[10].SetValue(row, Value::BOOLEAN(r.pk_range_eligible));
        output.data[11].SetValue(row, r.pk_range_column.empty()
            ? Value(LogicalType::VARCHAR)
            : Value(r.pk_range_column));
        output.data[12].SetValue(row, Value(r.pk_range_reason));
        output.data[13].SetValue(row, Value(r.scan_strategy));
        output.data[14].SetValue(row, r.view_heavy_valid
            ? Value::BOOLEAN(r.view_heavy)
            : Value(LogicalType::BOOLEAN));
        output.data[15].SetValue(row, make_varchar_list(r.view_heavy_reasons));
        output.data[16].SetValue(row, Value::BOOLEAN(r.charset_pushdown_blocked));
        output.data[17].SetValue(row, r.planned_partitions_valid
            ? Value::BIGINT(r.planned_partitions)
            : Value(LogicalType::BIGINT));
        ++row;
    }
    output.SetCardinality(row);
}

TableFunction GetFirebirdExplainPushdownFunction() {
    TableFunction fn("firebird_explain_pushdown",
#ifdef FIREBIRD_DUCKDB_V2
                     FunctionSignature()
                         .AddPositionalOnly("sql", LogicalType::VARCHAR),
#else
                     {LogicalType::VARCHAR},
#endif
                     ExplainPushdownFunction,
                     ExplainPushdownBind,
                     ExplainPushdownInitGlobal);
    return fn;
}

} // namespace duckdb
