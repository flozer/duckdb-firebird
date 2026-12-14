#include "firebird_scanner.hpp"
#include "firebird_transaction_snapshot.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "firebird_client.hpp"
#include "firebird_cancel.hpp"
#include "firebird_observability.hpp"
#include "firebird_param_encoder.hpp"
#include "firebird_query.hpp"
#include "firebird_types.hpp"
#include "firebird_view_analysis.hpp" // LookupObjectType, ViewAnalysis, AnalyzeViewSource

#include "duckdb/common/types/timestamp.hpp"

namespace duckdb {

// v2.0 made FlatVector::GetData const-correct (returns const T*); mutable
// writes go through GetDataMutable there. v1.5 has a single GetData<T>(Vector&)
// returning T*.
#ifdef FIREBIRD_DUCKDB_V2
template <class T>
static T *FbFlatData(Vector &vector) {
    return FlatVector::GetDataMutable<T>(vector);
}
#else
template <class T>
static T *FbFlatData(Vector &vector) {
    return FlatVector::GetData<T>(vector);
}
#endif

// ---------------------------------------------------------------------------
//  Primary-key partitioning
// ---------------------------------------------------------------------------
//
// For single-column INTEGER/BIGINT primary keys we partition the scan into
// N ranges of equal numeric width and hand each one to its own worker. The
// PK probe runs once at bind time; the partition queue lives on the global
// state. Tables without a usable PK collapse to a single partition (= the
// pre-parallel behaviour).

struct PartitionSpec {
    // Optional filter applied to the cursor for this partition. Empty for
    // the "no PK" / single-partition case, which scans the whole table.
    std::string where_clause;
};

// ---------------------------------------------------------------------------
//  Global state — owns the partition queue + planner pushdown context.
//
// Stored once per query (in InitGlobal) so every worker can rebuild its
// per-partition SELECT with the same projection / filter pushdown the
// planner asked for.
// ---------------------------------------------------------------------------
struct FirebirdGlobalState : public GlobalTableFunctionState {
    std::mutex lock;
    std::vector<PartitionSpec> partitions;
    idx_t next_partition = 0;
    idx_t max_threads = 1;

    // G1 observability — firebird_unpushed_mode fires at most once per
    // scan. The first partition cursor open that sees residual filters
    // wins the exchange(); every other worker (and every later partition
    // of this same query) observes true and skips straight past.
    std::atomic<bool> unpushed_reported{false};

    // Pushdown context captured at init time.
    std::vector<column_t>       column_ids;
    std::vector<idx_t>          projection_ids;
    optional_ptr<TableFilterSet> filters;

    // Shared snapshot (partitioned scans only). The coordinating
    // connection holds a read-only SNAPSHOT transaction for the whole
    // scan; every worker joins it with isc_tpb_at_snapshot_number, so all
    // partitions read one consistent state of the table. snapshot_number
    // stays 0 when the server can't do it (Firebird 3) or starting it
    // failed: workers then keep their independent read-committed
    // transactions, exactly as before. Once it is set, a worker that
    // cannot join fails the scan (FirebirdScanInitLocal).
    std::unique_ptr<FirebirdConnection> snapshot_conn;
    int64_t snapshot_number = 0;

    // Telemetry for a worker that cannot join. The failing worker stores
    // its error here, and the cursor-record path takes the same lock, so
    // the error lands on this scan's newest firebird_last_query() /
    // firebird_query_log() record whichever happens first, and never on
    // the record of an earlier query when no cursor of this scan was
    // recorded.
    std::mutex telemetry_lock;
    bool cursor_recorded = false;
    std::string join_error;
    // StartSharedSnapshot already ran (it may have failed): never try twice.
    bool snapshot_attempted = false;

    // Transaction snapshot (ATTACH path, opt-in): snapshot_number belongs to
    // the DuckDB transaction, not to this scan.
    FirebirdTransactionSnapshot *tx_snapshot = nullptr;

    // How the table was split: "none" (one partition), "pk" (PK ranges)
    // or "dbkey" (RDB$DB_KEY ranges). Reported as partition_method.
    std::string partition_method = "none";

    idx_t MaxThreads() const override { return max_threads; }

    bool NextPartition(PartitionSpec &out) {
        std::lock_guard<std::mutex> g(lock);
        if (next_partition >= partitions.size()) return false;
        out = std::move(partitions[next_partition++]);
        return true;
    }
};

// ---------------------------------------------------------------------------
//  Local state — one connection + at most one active cursor per worker.
// ---------------------------------------------------------------------------
struct FirebirdLocalState : public LocalTableFunctionState {
    std::unique_ptr<FirebirdConnection> conn;
    std::unique_ptr<FirebirdStatement>  cursor;
    // When non-null, conn was leased from this pool; release it back on
    // destruction so it's available for the next query against the same
    // attached database.
    std::shared_ptr<FirebirdConnectionPool> pool;
    // When filter_prune=true and projection_ids is non-empty, DuckDB
    // expects the output chunk to carry only the projected columns —
    // but column_ids may include additional columns needed for filter
    // evaluation. We fetch into this scratch chunk (one slot per
    // column_id) and then ReferenceColumns into the caller's chunk
    // using projection_ids.
    DataChunk fetch_chunk;
    // The filters Firebird does not (fully) apply, ANDed, over fetch_chunk.
    // Null when the remote SQL applies them all.
    unique_ptr<Expression> scan_filter;
    unique_ptr<ExpressionExecutor> scan_filter_executor;
    bool exhausted = false;
    // Phase 2 Chunk C - observability: pulled from the pool lease at
    // InitLocal time. connection_reused stays false for the direct
    // firebird_scan() path (no pool), true when AcquireWithInfo handed
    // back a recycled idle connection.
    bool connection_reused = false;
    // Local-slice fallback (Smart Scan Planning Report, case 4): set by
    // OpenNextPartitionCursor when no safe ORDER BY exists for a ROWS
    // push, so this local state must enforce row_limit/row_offset itself
    // by skipping/capping rows as they're fetched. Inert (both false/
    // unset) for every other case — zero behavior change to the existing
    // fast path.
    bool needs_local_slice = false;
    optional_idx slice_limit;
    optional_idx slice_offset;
    idx_t rows_skipped = 0;
    idx_t rows_emitted  = 0;
    // G4 error context - cumulative rows this worker has pulled off its
    // cursors (across Scan() calls and partition handoffs). Unlike
    // rows_skipped/rows_emitted it counts EVERY successful Fetch(),
    // including local-slice skips: the number that matters when a
    // long-running cursor dies mid-scan is "how far did THIS worker
    // get". Under parallel scans each worker has its own connection and
    // cursor, so the count in the error message is per-worker, not the
    // query-wide total.
    idx_t rows_read = 0;
    // G5 — payload-byte estimate drained from the active cursor since
    // the last flush into the per-query telemetry record (and, on the
    // ATTACH path, into the catalog pool's lifetime counter). The
    // statement counts RowWidthBytes() per Fetch() plus actual BLOB
    // segment bytes; we drain (TakeBytesRead) before every cursor
    // handoff/reset and at the end of every Scan() call so partition
    // handoffs and multi-partition workers never lose bytes.
    int64_t bytes_fetched = 0;

    ~FirebirdLocalState() override {
        // Order matters: the cursor has to be torn down before the
        // connection is returned to the pool (otherwise the cursor's
        // dsql_free_statement runs against a connection someone else
        // already grabbed).
        cursor.reset();
        if (pool && conn) {
            // A worker of a shared-snapshot scan is on a SNAPSHOT
            // transaction; pooled connections go back read-committed. If
            // that fails the connection is discarded instead of pooled.
            try {
                conn->RestoreDefaultTransaction();
            } catch (...) {
                pool->Discard(std::move(conn));
                return;
            }
            pool->Release(std::move(conn));
        }
    }
};

// ---------------------------------------------------------------------------
//  Schema discovery.
// ---------------------------------------------------------------------------
//
// Query RDB$RELATION_FIELDS to recover (name, sqltype, subtype, scale, length)
// for every column. We use the same JOIN-with-RDB$FIELDS shape as the
// peregrine extractor: one round-trip per table.

// SQL-quote a single-quoted string literal (doubles embedded quotes). Used
// for any user-controlled value reaching a Firebird WHERE clause — without
// this an attacker who controls the table name (e.g. through a
// firebird_scan('conn', $TBL) call) could escape the string literal and
// inject extra metadata queries.
static std::string SqlLiteral(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('\'');
    for (char c : s) { if (c == '\'') out.push_back('\''); out.push_back(c); }
    out.push_back('\'');
    return out;
}

bool DatabaseCharsetIsNone(FirebirdConnection &conn) {
    try {
        auto cur = conn.OpenCursor(
            "SELECT TRIM(RDB$CHARACTER_SET_NAME) FROM RDB$DATABASE");
        if (!cur->Fetch()) return false;
        if (cur->IsNull(0)) return true;  // NONE is sometimes stored NULL
        auto name = cur->GetText(0);
        std::string upper;
        for (char c : name) {
            upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
        return upper == "NONE";
    } catch (...) {
        return false;
    }
}

// Maps one RDB$RELATION_FIELDS ⋈ RDB$FIELDS metadata row (raw Firebird values)
// to a FirebirdColumnDesc + DuckDB LogicalType. Shared by LoadTableSchema (one
// table) and LoadAllTableSchemas (every table) so the blr_* → SQL_* type
// normalisation and the NONE-charset → BLOB override live in exactly one place.
static std::pair<FirebirdColumnDesc, LogicalType> MapFirebirdColumn(
    std::string name, int16_t field_type, int16_t sub_type, int16_t scale,
    int16_t length, int16_t charset_id, int16_t null_flag, int16_t char_length,
    bool pad_space, std::string collation_name, std::string charset_name,
    NoneEncoding none_encoding, bool numeric_widen_int64) {
    FirebirdColumnDesc desc;
    desc.name             = std::move(name);
    desc.sqltype          = field_type;
    desc.sqlsubtype       = sub_type;
    desc.sqlscale         = scale;
    desc.sqllen           = length;
    desc.character_set_id = charset_id;
    desc.char_length      = char_length;
    desc.pad_space        = pad_space;
    desc.collation_name   = std::move(collation_name);
    desc.charset_name     = std::move(charset_name);
    // RDB$NULL_FLAG: 1 means NOT NULL; absent / 0 means nullable.
    desc.nullable         = (null_flag != 1);

    // RDB$FIELD_TYPE uses Firebird's *internal* blr_* type codes which
    // differ from the SQL-level XSQLDA constants. Codes 7..37/261 are
    // legacy (FB <=3); 23..31 are the Firebird 4 additions. Stay in sync
    // with src/include/firebird/impl/blr.h upstream.
    switch (desc.sqltype) {
    case 7:   desc.sqltype = SQL_SHORT;             break;  // SMALLINT
    case 8:   desc.sqltype = SQL_LONG;              break;  // INTEGER
    case 9:   desc.sqltype = SQL_QUAD;              break;  // QUAD
    case 10:  desc.sqltype = SQL_FLOAT;             break;
    case 11:  desc.sqltype = SQL_D_FLOAT;           break;
    case 12:  desc.sqltype = SQL_TYPE_DATE;         break;  // (Dialect 3)
    case 13:  desc.sqltype = SQL_TYPE_TIME;         break;
    case 14:  desc.sqltype = SQL_TEXT;              break;  // CHAR
    case 16:  desc.sqltype = SQL_INT64;             break;
    case 23:  desc.sqltype = SQL_BOOLEAN;           break;
    case 24:  desc.sqltype = SQL_DEC16;             break;  // FB4 blr_dec64  (IEEE Decimal64 / DECFLOAT(16))
    case 25:  desc.sqltype = SQL_DEC34;             break;  // FB4 blr_dec128 (IEEE Decimal128 / DECFLOAT(34))
    case 26:  desc.sqltype = SQL_INT128;            break;  // FB4 INT128 / DECIMAL/NUMERIC(p>18)
    case 27:  desc.sqltype = SQL_DOUBLE;            break;
    case 28:  desc.sqltype = SQL_TIME_TZ;           break;  // FB4 TIME WITH TIME ZONE
    case 29:  desc.sqltype = SQL_TIMESTAMP_TZ;      break;  // FB4 TIMESTAMP WITH TIME ZONE
    case 30:  desc.sqltype = SQL_TIME_TZ_EX;        break;  // FB4 EXTENDED TIME WITH TIME ZONE
    case 31:  desc.sqltype = SQL_TIMESTAMP_TZ_EX;   break;  // FB4 EXTENDED TIMESTAMP WITH TIME ZONE
    case 35:  desc.sqltype = SQL_TIMESTAMP;         break;
    case 37:  desc.sqltype = SQL_VARYING;           break;
    case 261: desc.sqltype = SQL_BLOB;              break;
    default: /* leave as-is; FirebirdToDuckDBType degrades to VARCHAR */ break;
    }

    // Map to a DuckDB LogicalType. When this is a text column on a
    // NONE storage charset and the caller asked for none_encoding=BLOB,
    // hand the bytes through as raw BLOB instead of pretending they
    // are UTF-8.
    LogicalType lt;
    const bool is_text = (desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING);
    const bool is_blob_subtype_text = (desc.sqltype == SQL_BLOB && desc.sqlsubtype == 1);
    const bool is_none_charset = (desc.character_set_id == 0);
    if (none_encoding == NoneEncoding::BLOB && is_none_charset &&
        (is_text || is_blob_subtype_text)) {
        lt = LogicalType::BLOB;
    } else {
        lt = FirebirdToDuckDBType(desc, numeric_widen_int64);
    }
    return {std::move(desc), lt};
}

void LoadTableSchema(FirebirdConnection &conn,
                     const std::string &table_name,
                     duckdb::vector<std::string> &out_names,
                     duckdb::vector<LogicalType> &out_types,
                     duckdb::vector<FirebirdColumnDesc> &out_descs,
                     NoneEncoding none_encoding,
                     bool numeric_widen_int64) {
    // Firebird stores identifiers upper-cased unless quoted at creation; we
    // upper-case here so callers can pass either form.
    std::string upper = table_name;
    for (auto &c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    // Pulls RDB$CHARACTER_SET_ID alongside the rest so the fetch path
    // can distinguish NONE columns (id = 0) from declared-charset
    // columns (Firebird transliterates those to UTF-8 wire). Non-text
    // columns get NULL → -1 sentinel.
    // `RDB$NULL_FLAG` per Firebird convention: 1 means NOT NULL is set
    // somewhere; NULL/0 means the column accepts NULL. The flag lives
    // on RDB$RELATION_FIELDS (per-column override) and on RDB$FIELDS
    // (domain default); COALESCE picks whichever is non-NULL, with the
    // RF override winning when both are set.
    const std::string sql =
        "SELECT TRIM(rf.RDB$FIELD_NAME), "
        "       f.RDB$FIELD_TYPE, "
        "       COALESCE(f.RDB$FIELD_SUB_TYPE, 0), "
        "       COALESCE(f.RDB$FIELD_SCALE, 0), "
        "       COALESCE(f.RDB$FIELD_LENGTH, 0), "
        "       COALESCE(f.RDB$CHARACTER_SET_ID, -1), "
        "       COALESCE(rf.RDB$NULL_FLAG, f.RDB$NULL_FLAG, 0), "
        "       COALESCE(f.RDB$CHARACTER_LENGTH, f.RDB$FIELD_LENGTH, 0), "
        "       BIN_AND(c.RDB$COLLATION_ATTRIBUTES, 1), "
        "       TRIM(c.RDB$COLLATION_NAME), "
        "       TRIM(cs.RDB$CHARACTER_SET_NAME) "
        "  FROM RDB$RELATION_FIELDS rf "
        "  JOIN RDB$FIELDS f ON f.RDB$FIELD_NAME = rf.RDB$FIELD_SOURCE "
        "  LEFT JOIN RDB$COLLATIONS c ON c.RDB$CHARACTER_SET_ID = f.RDB$CHARACTER_SET_ID "
        "        AND c.RDB$COLLATION_ID = COALESCE(rf.RDB$COLLATION_ID, f.RDB$COLLATION_ID, 0) "
        "  LEFT JOIN RDB$CHARACTER_SETS cs ON cs.RDB$CHARACTER_SET_ID = f.RDB$CHARACTER_SET_ID "
        " WHERE rf.RDB$RELATION_NAME = " + SqlLiteral(upper) + " "
        " ORDER BY rf.RDB$FIELD_POSITION";

    auto cursor = conn.OpenCursor(sql);
    while (cursor->Fetch()) {
        auto mapped = MapFirebirdColumn(
            cursor->GetText(0), cursor->GetShort(1), cursor->GetShort(2),
            cursor->GetShort(3), cursor->GetShort(4), cursor->GetShort(5),
            cursor->GetShort(6), cursor->GetShort(7),
            !cursor->IsNull(8) && cursor->GetShort(8) == 1,
            cursor->IsNull(9) ? std::string() : cursor->GetText(9),
            cursor->IsNull(10) ? std::string() : cursor->GetText(10), none_encoding, numeric_widen_int64);
        out_names.push_back(mapped.first.name);
        out_types.push_back(mapped.second);
        out_descs.push_back(std::move(mapped.first));
    }

    if (out_names.empty()) {
        throw BinderException(
            "firebird_scan: table '" + table_name +
            "' not found or has no readable columns "
            "(RDB$RELATION_FIELDS returned no rows)");
    }
}

// See firebird_scanner.hpp for the contract. Single query + client-side
// grouping; rows are ORDER BY relation so each table's columns arrive
// contiguously.
duckdb::vector<FirebirdTableSchema> LoadAllTableSchemas(
    FirebirdConnection &conn, NoneEncoding none_encoding,
    bool numeric_widen_int64) {
    // Same projection as LoadTableSchema's per-table query, plus the relation
    // name as the grouping key and a JOIN to RDB$RELATIONS so we apply the
    // identical user-relation filter the catalog discovery query uses
    // (system_flag = 0, excluding MON$ snapshots / type 3).
    const std::string sql =
        "SELECT TRIM(rf.RDB$RELATION_NAME), "
        "       TRIM(rf.RDB$FIELD_NAME), "
        "       f.RDB$FIELD_TYPE, "
        "       COALESCE(f.RDB$FIELD_SUB_TYPE, 0), "
        "       COALESCE(f.RDB$FIELD_SCALE, 0), "
        "       COALESCE(f.RDB$FIELD_LENGTH, 0), "
        "       COALESCE(f.RDB$CHARACTER_SET_ID, -1), "
        "       COALESCE(rf.RDB$NULL_FLAG, f.RDB$NULL_FLAG, 0), "
        "       COALESCE(f.RDB$CHARACTER_LENGTH, f.RDB$FIELD_LENGTH, 0), "
        "       r.RDB$VIEW_BLR IS NOT NULL, "
        "       BIN_AND(c.RDB$COLLATION_ATTRIBUTES, 1), "
        "       TRIM(c.RDB$COLLATION_NAME), "
        "       TRIM(cs.RDB$CHARACTER_SET_NAME) "
        "  FROM RDB$RELATION_FIELDS rf "
        "  JOIN RDB$FIELDS f ON f.RDB$FIELD_NAME = rf.RDB$FIELD_SOURCE "
        "  JOIN RDB$RELATIONS r ON r.RDB$RELATION_NAME = rf.RDB$RELATION_NAME "
        "  LEFT JOIN RDB$COLLATIONS c ON c.RDB$CHARACTER_SET_ID = f.RDB$CHARACTER_SET_ID "
        "        AND c.RDB$COLLATION_ID = COALESCE(rf.RDB$COLLATION_ID, f.RDB$COLLATION_ID, 0) "
        "  LEFT JOIN RDB$CHARACTER_SETS cs ON cs.RDB$CHARACTER_SET_ID = f.RDB$CHARACTER_SET_ID "
        " WHERE r.RDB$SYSTEM_FLAG = 0 "
        "   AND (r.RDB$RELATION_TYPE IS NULL OR r.RDB$RELATION_TYPE <> 3) "
        " ORDER BY rf.RDB$RELATION_NAME, rf.RDB$FIELD_POSITION";

    duckdb::vector<FirebirdTableSchema> result;
    auto cursor = conn.OpenCursor(sql);
    // Points into `result`. Only reseated right after a push_back (when the
    // relation name changes), so it never dangles across the column appends.
    FirebirdTableSchema *current = nullptr;
    while (cursor->Fetch()) {
        std::string rel = cursor->GetText(0);
        auto mapped = MapFirebirdColumn(
            cursor->GetText(1), cursor->GetShort(2), cursor->GetShort(3),
            cursor->GetShort(4), cursor->GetShort(5), cursor->GetShort(6),
            cursor->GetShort(7), cursor->GetShort(8),
            !cursor->IsNull(10) && cursor->GetShort(10) == 1,
            cursor->IsNull(11) ? std::string() : cursor->GetText(11),
            cursor->IsNull(12) ? std::string() : cursor->GetText(12), none_encoding, numeric_widen_int64);
        if (!current || current->table_name != rel) {
            FirebirdTableSchema ts;
            ts.table_name = rel;
            ts.is_view = cursor->GetBool(9);
            result.push_back(std::move(ts));
            current = &result.back();
        }
        current->names.push_back(mapped.first.name);
        current->types.push_back(mapped.second);
        current->descs.push_back(std::move(mapped.first));
    }
    return result;
}

// ---------------------------------------------------------------------------
//  Primary-key probe (best-effort)
// ---------------------------------------------------------------------------
//
// Returns a PrimaryKeyInfo iff the table has a *single-column* PK on an
// INTEGER-family column. Composite PKs, non-numeric PKs, and tables with
// no PK at all simply fall through (we'll scan them single-threaded). We
// catch all exceptions because metadata access can fail in benign ways
// (missing privileges, special system tables, MON$ unavailable) and we
// never want a PK probe to break a working scan.

std::unique_ptr<PrimaryKeyInfo> ProbePrimaryKey(
    FirebirdConnection &conn,
    const std::string &table,
    const duckdb::vector<std::string> &all_column_names,
    const duckdb::vector<LogicalType> &all_column_types) {

    std::string upper = table;
    for (auto &c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    try {
        // 1) PK index name.
        std::string pk_index;
        {
            auto cur = conn.OpenCursor(
                "SELECT TRIM(ri.RDB$INDEX_NAME) "
                "  FROM RDB$INDICES ri "
                "  JOIN RDB$RELATION_CONSTRAINTS rc ON ri.RDB$INDEX_NAME = rc.RDB$INDEX_NAME "
                " WHERE ri.RDB$RELATION_NAME = " + SqlLiteral(upper) + " "
                "   AND rc.RDB$CONSTRAINT_TYPE = 'PRIMARY KEY'");
            if (!cur->Fetch()) return nullptr;          // no PK
            pk_index = cur->GetText(0);
        }

        // 2) PK columns (we require exactly one).
        std::vector<std::string> pk_cols;
        {
            auto cur = conn.OpenCursor(
                "SELECT TRIM(seg.RDB$FIELD_NAME) "
                "  FROM RDB$INDEX_SEGMENTS seg "
                " WHERE seg.RDB$INDEX_NAME = " + SqlLiteral(pk_index) + " "
                " ORDER BY seg.RDB$FIELD_POSITION");
            while (cur->Fetch()) pk_cols.push_back(cur->GetText(0));
        }
        if (pk_cols.size() != 1) return nullptr;        // composite PK — fall back

        // 3) Confirm the PK column is INTEGER-family in our resolved schema.
        const std::string &pk_name = pk_cols.front();
        auto it = std::find(all_column_names.begin(), all_column_names.end(), pk_name);
        if (it == all_column_names.end()) return nullptr;
        auto idx = static_cast<idx_t>(it - all_column_names.begin());
        switch (all_column_types[idx].id()) {
        case LogicalTypeId::SMALLINT:
        case LogicalTypeId::INTEGER:
        case LogicalTypeId::BIGINT:
            break;
        default:
            return nullptr;                              // not numeric — fall back
        }

        // 4) MIN/MAX for the PK column. One round trip. Firebird reads MIN
        //    through the ascending PK index, but MAX (and MIN and MAX
        //    together) with a natural scan unless a descending index exists.
        //    Empty tables abort.
        int64_t min_v = 0, max_v = 0;
        {
            std::string sql = "SELECT MIN(" + QuoteIdent(pk_name) + "), "
                              "       MAX(" + QuoteIdent(pk_name) + ") "
                              "  FROM " + QuoteIdent(table);
            auto cur = conn.OpenCursor(sql);
            if (!cur->Fetch()) return nullptr;
            if (cur->IsNull(0) || cur->IsNull(1)) return nullptr;
            // The MIN/MAX of an INTEGER-family column comes back as the same
            // SQL type as the column — read accordingly.
            switch (cur->columns()[0].sqltype) {
            case SQL_SHORT: min_v = cur->GetShort(0); max_v = cur->GetShort(1); break;
            case SQL_LONG:  min_v = cur->GetLong(0);  max_v = cur->GetLong(1);  break;
            case SQL_INT64: min_v = cur->GetInt64(0); max_v = cur->GetInt64(1); break;
            default: return nullptr;
            }
        }

        if (max_v <= min_v) return nullptr;             // 0-1 row table

        auto pk = make_uniq<PrimaryKeyInfo>();
        pk->column = pk_name;
        pk->min_value = min_v;
        pk->max_value = max_v;
        return std::move(pk);
    } catch (...) {
        // Any RDB$ access failure → silently fall back to single-thread.
        return nullptr;
    }
}

// ---------------------------------------------------------------------------
//  Bind.
// ---------------------------------------------------------------------------
static unique_ptr<FunctionData> FirebirdScanBind(ClientContext &context,
                                                 TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
                                                 vector<Identifier> &names) {  // v2.0: Identifier names
#else
                                                 vector<string> &names) {
#endif
    if (input.inputs.size() < 2) {
        throw BinderException("firebird_scan(connection_string, table_name) "
                              "requires two positional arguments");
    }
    auto bind = make_uniq<FirebirdBindData>();
    bind->conn_info = FirebirdConnectionInfo::Parse(input.inputs[0].ToString());
    bind->table_name = input.inputs[1].ToString();

    // v1.2.1 — connection-string preferences seed the NONE settings so
    // they ride the DSN/URI form; the named parameters below keep
    // precedence when explicitly supplied.
    if (!bind->conn_info.none_encoding.empty()) {
        bind->none_encoding = ParseNoneEncoding(bind->conn_info.none_encoding);
    }
    bind->none_pushdown = bind->conn_info.none_pushdown;

    // Per-call overrides via named parameters.
    for (auto &kv : input.named_parameters) {
        auto &key = kv.first;
        auto &val = kv.second;
#ifdef FIREBIRD_DUCKDB_V2
        // v2.0 fills omitted keyword-only parameters with their NULL
        // defaults before bind — a NULL here means "not supplied".
        // (v1.5 only reports explicitly-passed parameters.)
        if (val.IsNull()) continue;
#endif
        if      (key == "user")       bind->conn_info.user     = val.ToString();
        else if (key == "password")   bind->conn_info.password = val.ToString();
        else if (key == "charset") {
            // DuckDB strings are UTF-8 internally; if the user asks for a
            // different client charset we'd be handing raw non-UTF-8
            // bytes to DuckDB, which crashes later (utf8proc fatal). The
            // default UTF8 already works for WIN1252 / ISO_8859_1 / Latin1
            // storage because Firebird transliterates server-side.
            auto c = val.ToString();
            std::string upper = c;
            for (auto &ch : upper) ch = static_cast<char>(std::toupper(
                static_cast<unsigned char>(ch)));
            if (upper != "UTF8" && upper != "UTF-8" && upper != "NONE" &&
                upper != "OCTETS") {
                throw BinderException(
                    "firebird_scan: charset='" + c + "' would deliver non-UTF-8 "
                    "bytes to DuckDB. Use the default UTF8 — Firebird "
                    "transliterates from " + c + "-stored data to UTF-8 wire "
                    "automatically. (See README → 'Charset handling'.)");
            }
            bind->conn_info.charset = c;
        }
        else if (key == "role")       bind->conn_info.role     = val.ToString();
        else if (key == "dialect")    bind->conn_info.dialect  = static_cast<int>(val.GetValue<int32_t>());
        else if (key == "partitions") {
            auto p = val.GetValue<int64_t>();
            if (p < 0) throw BinderException("partitions must be >= 0 (0 = auto)");
            bind->partitions_override = static_cast<idx_t>(p);
        }
        else if (key == "partition_by") {
            const auto v = StringUtil::Lower(val.ToString());
            if (v == "dbkey") {
                bind->partition_by_dbkey = true;
            } else if (v == "pk") {
                bind->partition_by_dbkey = false;
            } else {
                throw BinderException(
                    "partition_by must be 'pk' (default) or 'dbkey', got '%s'",
                    val.ToString());
            }
        }
        else if (key == "row_limit") {
            auto l = val.GetValue<int64_t>();
            if (l <= 0) throw BinderException("row_limit must be > 0");
            bind->limit_override = optional_idx(static_cast<idx_t>(l));
        }
        else if (key == "row_offset") {
            auto o = val.GetValue<int64_t>();
            if (o < 0) throw BinderException("row_offset must be >= 0");
            bind->offset_override = optional_idx(static_cast<idx_t>(o));
        }
        else if (key == "none_encoding") {
            // ParseNoneEncoding throws on unknown values with the list of
            // accepted spellings.
            bind->none_encoding = ParseNoneEncoding(val.ToString());
        }
        else if (key == "none_pushdown") {
            bind->none_pushdown = val.GetValue<bool>();
        }
        else if (key == "numeric_widen_int64") {
            bind->numeric_widen_int64 = val.GetValue<bool>();
        }
    }
    // G4 session stability - keepalive for long fetches. Read at bind
    // time so the connection opened right below for schema discovery,
    // every worker connection opened in InitLocal, and the bind data
    // itself all carry the same interval. 0 (default) = DPB item not
    // sent. ValidateDummyPacketInterval rejects negative / oversized
    // values with the unit in the message.
    {
        Value keepalive;
        if (context.TryGetCurrentSetting("firebird_dummy_packet_interval",
                                         keepalive) &&
            !keepalive.IsNull()) {
            const int64_t secs = keepalive.GetValue<int64_t>();
            ValidateDummyPacketInterval(secs);
            bind->conn_info.dummy_packet_interval_secs = secs;
        }
    }
    // Inline blobs: same lifecycle as the keepalive above.
    {
        Value inline_size;
        if (context.TryGetCurrentSetting("firebird_max_inline_blob_size",
                                         inline_size) &&
            !inline_size.IsNull()) {
            const int64_t bytes = inline_size.GetValue<int64_t>();
            ValidateMaxInlineBlobSize(bytes);
            bind->conn_info.max_inline_blob_size = bytes;
        }
    }
    // v0.5 contract: offset requires limit. Pure offset is a "skip then
    // drain" pattern that is both expensive (Firebird still streams the
    // skipped rows server-side, just throws them away on the wire) and
    // semantically surprising — the caller almost certainly wanted a
    // bounded slice. Force them to express the bound explicitly.
    if (bind->offset_override.IsValid() && !bind->limit_override.IsValid()) {
        throw BinderException(
            "firebird_scan: row_offset requires row_limit. Firebird's "
            "ROWS clause is bound-pair (`ROWS m TO n`), and pure-offset "
            "paging is expensive and surprising. Pass `row_limit=N` "
            "alongside `row_offset=M` to express the slice as "
            "[M+1, M+N].");
    }
    // Paging is global slice semantics, but partitions=N would replicate
    // the ROWS clause inside each per-partition query — a row_limit=100
    // with partitions=4 would return up to 400 rows, not 100. Two
    // protections:
    //
    // 1. An explicit `partitions=N` (N > 1) with row_limit / row_offset
    //    raises a BinderException — the caller asked for parallelism
    //    *and* paging, which are incompatible, so we make them choose.
    //
    // 2. The implicit case (partitions=0 default, or partitions=1) is
    //    silently *forced* to serial. The user wrote
    //    `firebird_scan(..., row_limit=100)` (which used to work in
    //    v0.4) and expects 100 rows; we honour that by collapsing
    //    partitions to 1 internally (the PK probe below still runs,
    //    for the ORDER BY of the ROWS pushdown).
    //    This preserves the v0.4 contract without giving up
    //    correctness — paging via the auto-partition heuristic on a
    //    large table would otherwise over-fetch silently.
    const bool paging =
        bind->limit_override.IsValid() || bind->offset_override.IsValid();
    if (paging && bind->partitions_override > 1) {
        throw BinderException(
            "firebird_scan: row_limit / row_offset are global slice "
            "semantics; combining them with partitions > 1 would "
            "replicate the slice inside each partition (e.g. "
            "row_limit=100 + partitions=4 fetches 400 rows, not 100). "
            "Drop the partitions= argument (the scan will run serial "
            "automatically) or set partitions=1 explicitly.");
    }
    if (paging) {
        // Force serial — the partition queue below will get exactly
        // one entry (with no range predicate), and the builder emits
        // one ROWS m TO n statement.
        bind->partitions_override = 1;
    }
    // Overflow guard: row_offset + row_limit must fit in idx_t (the
    // builder forms ROWS (offset+1) TO (offset+limit)). Reject extreme
    // values at bind time so the scanner never builds malformed SQL.
    if (bind->limit_override.IsValid() && bind->offset_override.IsValid()) {
        const idx_t off = bind->offset_override.GetIndex();
        const idx_t lim = bind->limit_override.GetIndex();
        if (off > std::numeric_limits<idx_t>::max() - lim) {
            throw BinderException(
                "firebird_scan: row_offset + row_limit overflow — "
                "their sum exceeds the maximum representable value "
                "(" + std::to_string(std::numeric_limits<idx_t>::max()) +
                "). Tighten one or the other.");
        }
    }

    FirebirdConnection conn(bind->conn_info);
    // A DuckDB interrupt cancels these catalog round trips (the PK probe's
    // MIN/MAX can be slow) as it does a scan's fetch.
    FirebirdCancelGuard cancel(context, &conn);
    bind->db_charset_none = DatabaseCharsetIsNone(conn);
    LoadTableSchema(conn, bind->table_name,
                    bind->column_names, bind->column_types, bind->column_descs,
                    bind->none_encoding, bind->numeric_widen_int64);

    // PK probe is only worth its three RDB$ round-trips if we might actually
    // parallelize, OR if we're paging and need a safe, cheap ORDER BY
    // column for ROWS pushdown (Smart Scan Planning Report's pagination
    // decision order prefers the PK over RDB$DB_KEY when one exists). A
    // paginated request is typically a one-off/interactive query, not a
    // hot loop, so the extra round trip is a deliberate, acceptable cost
    // here — `paging` is the same local computed above from
    // limit_override/offset_override.
    //
    // partition_by='dbkey' with an explicit partitions >= 2 does not need
    // the probe: its bounds come from the table's DB_KEY geometry. The
    // probe is skipped here and run by FirebirdScanInitGlobal only if the
    // scan falls back to PK ranges (MAX() of an ascending PK index is a
    // full natural scan in Firebird, so this is not a free round trip).
    const bool dbkey_requested =
        bind->partition_by_dbkey && bind->partitions_override > 1;
    if ((bind->partitions_override != 1 && !dbkey_requested) || paging) {
        bind->pk = ProbePrimaryKey(conn, bind->table_name,
                                   bind->column_names, bind->column_types);
    }

    // View-type check + type/descriptor reconciliation (#33): a view's
    // column metadata is frozen in RDB$FIELDS at CREATE VIEW time and can
    // legitimately disagree with what Firebird's live DSQL compiler
    // produces for the identical expression today (confirmed root cause:
    // SUM() over a NUMERIC(10,2) column promotes to BIGINT-backed
    // NUMERIC(18,2) at runtime, while the view's frozen catalog metadata
    // claims INT128-backed DECIMAL(38,2) — allocating the DuckDB Vector
    // from the stale wide type crashes DuckDB's own
    // Vector::VerifyVectorType assertion once the fetch tries to write
    // the narrow real type into it). ReconcileViewColumnTypes (shared
    // with the ATTACH path's FirebirdTableEntry::GetScanFunction, in
    // firebird_storage.cpp) corrects column_types (the field that
    // actually prevents the crash — it drives return_types/Vector
    // allocation below) and column_descs (kept consistent with the real
    // wire type for charset/pushdown-gating purposes) together from a
    // live, execute-free Prepare — never from the catalog alone. Also
    // returns true when the target is a confirmed view OR when object-type
    // classification itself failed (#36 -- uncertainty must never skip
    // reconciliation, since that's exactly what protects against the crash
    // above); only a CONFIRMED non-view returns false here. Reused below
    // instead of a second LookupObjectType call, so treat `is_view` as
    // "might be a view" rather than a hard guarantee.
    bind->is_view = ReconcileViewColumnTypes(
        conn, bind->table_name, bind->column_names,
        bind->column_types, bind->column_descs,
        bind->numeric_widen_int64);

    // Pagination-safety view-shape analysis (Smart Scan Planning Report) —
    // still gated to the paginated, PK-less case only; expensive
    // (RDB$VIEW_SOURCE text parse), and its result is consumed ONLY by
    // OpenNextPartitionCursor's pagination decision.
    if (bind->is_view && !bind->pk && paging) {
        std::string upper_for_pagination_check = bind->table_name;
        for (auto &c : upper_for_pagination_check) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        ViewAnalysis va = AnalyzeViewSource(conn, upper_for_pagination_check);
        bind->is_view_simple_for_pagination =
            va.inspected && !va.has_join && !va.has_group_by &&
            !va.has_aggregate;
    }

    return_types = bind->column_types;
#ifdef FIREBIRD_DUCKDB_V2
    names        = StringsToIdentifiers(bind->column_names);  // v2.0: Identifier names
#else
    names        = bind->column_names;
#endif
    return std::move(bind);
}

// ---------------------------------------------------------------------------
//  Init — slice the PK range into N partitions.
// ---------------------------------------------------------------------------
//
// Heuristic for partition count:
//   - No PK → 1 partition (full-table scan)
//   - PK range / row_estimate ≈ "rows per worker" target of 50k.
//     Bounded by (hardware concurrency, 32) to avoid pathologically many
//     short partitions on huge ranges.
//
// We don't have row_estimate at bind time (no MON$STATS query in the
// probe), so a fixed cap-and-floor is good enough: between 1 and 16
// partitions, scaled by the range width itself.

// Empirical: opening fresh Firebird connections + preparing the XSQLDAs +
// fanning queries through libfbclient's lock manager has measurable cost,
// and on Firebird 3.0 SuperServer (the typical OLTP deployment) the
// server-side scheduler effectively serializes queries against a single
// database file — so naive partitioning actively HURTS performance there.
//
// Defaults are tuned for that pessimistic case: only auto-partition when
// the PK range is large enough that the serial baseline is itself slow
// (a few seconds), and let users opt into finer partitioning via the
// partitions= named parameter when they're hitting Classic mode, multi-
// threaded SuperClassic, or a remote Firebird where parallelism wins.
//
// Concretely:
//   range <  4M rows  → 1 partition  (cheap serial baseline)
//   range >= 4M rows  → min(range / 2M, hardware_concurrency)
static constexpr int64_t MIN_ROWS_PER_PARTITION = 2'000'000;

idx_t PickPartitionCount(int64_t min_v, int64_t max_v) {
    int64_t range = max_v - min_v + 1;
    if (range < MIN_ROWS_PER_PARTITION * 2) return 1;       // not worth the overhead
    auto hw = static_cast<int64_t>(std::thread::hardware_concurrency());
    if (hw <= 0) hw = 4;
    int64_t by_range = range / MIN_ROWS_PER_PARTITION;
    int64_t result   = std::min<int64_t>(by_range, hw);
    return static_cast<idx_t>(std::max<int64_t>(1, result));
}

// Open the coordinating connection of a partitioned scan and pin one
// snapshot for all its workers (see FirebirdGlobalState::snapshot_conn).
// Uses its own attachment, not the ATTACH pool, so pool statistics keep
// counting worker connections only. Any failure leaves snapshot_number
// at 0, which means "independent transactions", today's behavior.
static void StartSharedSnapshot(ClientContext &context,
                                const FirebirdBindData &bind,
                                FirebirdGlobalState &gstate) {
    if (gstate.snapshot_attempted) {
        return;
    }
    gstate.snapshot_attempted = true;
    try {
        auto conn = make_uniq<FirebirdConnection>(bind.conn_info);
        int64_t number = 0;
        {
            FirebirdCancelGuard cancel(context, conn.get());
            if (!conn->TryStartSnapshotTransaction()) {
                ThrowIfFirebirdCancelled(cancel);
                return;
            }
            number = conn->SnapshotNumber();
            ThrowIfFirebirdCancelled(cancel);
        }
        if (number <= 0) {
            return;  // Firebird 3: no snapshot numbers to share
        }
        gstate.snapshot_number = number;
        gstate.snapshot_conn = std::move(conn);
    } catch (const InterruptException &) {
        throw;
    } catch (...) {
        // Fall back to independent transactions. A real connectivity
        // problem resurfaces, with its own message, when the workers
        // attach.
    }
}

// partition_by='dbkey': split a base table into n ranges of RDB$DB_KEY.
//
// A table's DB_KEY carries its relation id and a 40-bit record number; the
// record numbers of a table run over a space fixed by its pointer pages:
//   pointer pages (RDB$PAGES, RDB$PAGE_TYPE = 4)
//     x data pages per pointer page x record slots per data page,
// both derived from the page size with the ODS formulas of
// src/jrd/ods.cpp (stable across ODS 12..14). Equal slices of that space
// are equal slices of the table's physical layout: they do not depend on
// the PK's distribution, need no MIN/MAX probe, and work for tables
// without a usable PK. The space counts whole pointer pages, so the
// partitions balance only to within one pointer page; most of a table
// smaller than a few pointer pages lands in the first partitions.
//
// The predicate uses MAKE_DBKEY(relation id, zero-based record number)
// (Firebird 4.0+), which builds the key in the server's own layout (byte
// order, 1-based record number), so the extension does not reproduce it.
// Without a pushed filter that can use an index, the plan is a bounded
// full scan ("Full Scan (lower bound, upper bound)", CORE-6278); with one,
// each partition repeats the index scan and the DB_KEY bounds are only a
// filter.
// The outer partitions are open-ended so rows added after the geometry
// was read are still covered.
//
// The geometry is read on the coordinating snapshot connection, i.e. in
// the same snapshot the partitions will read; DB_KEY ranges are only used
// inside that one snapshot. Returns false (caller falls back) when there
// is no shared snapshot (Firebird 3, or it could not be started), for
// views and non-persistent relations, or if anything cannot be read.
static bool BuildDbKeyPartitions(ClientContext &context,
                                 const FirebirdBindData &bind,
                                 FirebirdGlobalState &gstate, idx_t n) {
    try {
        FirebirdConnection *conn = gstate.snapshot_conn.get();
        if (!conn || gstate.snapshot_number <= 0) {
            return false;
        }
        FirebirdCancelGuard cancel(context, conn);
        int64_t relation_id = -1;
        int64_t pointer_pages = 0;
        std::string engine;
        {
            std::vector<Value> params {Value(bind.table_name)};
            auto cur = conn->OpenCursor(
                "SELECT CAST(r.RDB$RELATION_ID AS INTEGER), "
                "       (SELECT CAST(COUNT(*) AS INTEGER) FROM RDB$PAGES p "
                "         WHERE p.RDB$RELATION_ID = r.RDB$RELATION_ID "
                "           AND p.RDB$PAGE_TYPE = 4), "
                "       RDB$GET_CONTEXT('SYSTEM', 'ENGINE_VERSION') "
                "  FROM RDB$RELATIONS r "
                " WHERE r.RDB$RELATION_NAME = ? "
                "   AND r.RDB$VIEW_BLR IS NULL "
                "   AND COALESCE(r.RDB$RELATION_TYPE, 0) = 0",
                params);
            if (!cur->Fetch() || cur->IsNull(0)) {
                return false;  // not a persistent base table
            }
            relation_id = cur->GetLong(0);
            pointer_pages = cur->IsNull(1) ? 0 : cur->GetLong(1);
            engine = cur->IsNull(2) ? std::string() : cur->GetText(2);
        }
        // MAKE_DBKEY and bounded DB_KEY scans are Firebird 4.0+. Only the
        // tested 4.x and 5.x are accepted: Firebird 6 adds schemas, which
        // the relation-name lookup above does not handle.
        if (engine.size() < 2 || (engine[0] != '4' && engine[0] != '5') ||
            engine[1] != '.') {
            return false;
        }
        const int64_t page_size = conn->PageSize();
        ThrowIfFirebirdCancelled(cancel);
        if (relation_id < 0 || pointer_pages <= 0 || page_size < 1024) {
            return false;
        }
        const uint64_t ps = static_cast<uint64_t>(page_size);
        const uint64_t data_pages_per_pp = ((ps - 32) * 8 / 40) & ~7ULL;
        const uint64_t records_per_dp = (ps - 28) / 17;
        const uint64_t space = data_pages_per_pp * records_per_dp *
                               static_cast<uint64_t>(pointer_pages);
        if (space == 0) {
            return false;
        }
        const uint64_t step = (space + n - 1) / n;
        const std::string rel = std::to_string(relation_id);
        for (idx_t i = 0; i < n; ++i) {
            PartitionSpec spec;
            if (i > 0) {
                spec.where_clause = "RDB$DB_KEY >= MAKE_DBKEY(" + rel + ", " +
                                    std::to_string(i * step) + ")";
            }
            if (i < n - 1) {
                if (!spec.where_clause.empty()) {
                    spec.where_clause += " AND ";
                }
                spec.where_clause += "RDB$DB_KEY < MAKE_DBKEY(" + rel + ", " +
                                     std::to_string((i + 1) * step) + ")";
            }
            gstate.partitions.push_back(std::move(spec));
        }
        return true;
    } catch (const InterruptException &) {
        gstate.partitions.clear();
        throw;
    } catch (...) {
        gstate.partitions.clear();
        return false;
    }
}

static unique_ptr<GlobalTableFunctionState> FirebirdScanInitGlobal(
    ClientContext &context, TableFunctionInitInput &input) {
    auto &bind = input.bind_data->Cast<FirebirdBindData>();
    auto gstate = make_uniq<FirebirdGlobalState>();

    // Transaction snapshot (ATTACH option transaction_snapshot, or
    // SET firebird_transaction_snapshot): every scan of this ATTACH in the
    // DuckDB transaction, serial ones included, joins one snapshot. On
    // Firebird 3 Pin() returns 0 and the scan behaves as without it.
    if (bind.attach_catalog) {
        if (auto *ts = GetFirebirdTransactionSnapshot(context, *bind.attach_catalog)) {
            int64_t idle_timeout_s = 60;
            Value v;
            if (context.TryGetCurrentSetting("firebird_transaction_snapshot_idle_timeout", v) &&
                !v.IsNull()) {
                idle_timeout_s = v.GetValue<int64_t>();
            }
            ValidateTransactionSnapshotIdleTimeout(idle_timeout_s);
            const int64_t n = ts->Pin(context, idle_timeout_s);
            if (n > 0) {
                gstate->snapshot_number = n;
                gstate->tx_snapshot = ts;
            }
        }
    }

    // partition_by='dbkey' (explicit partitions >= 2, base tables): pin the
    // shared snapshot first so the DB_KEY geometry is read in it.
    bool dbkey_done = false;
    // partition_by is a firebird_scan() parameter, and a direct call never
    // has a transaction snapshot (attach_catalog is null): the two can't
    // meet today. The guard keeps it that way.
    if (bind.partition_by_dbkey && bind.partitions_override > 1 && !bind.is_view &&
        !gstate->tx_snapshot) {
        StartSharedSnapshot(context, bind, *gstate);
        dbkey_done = BuildDbKeyPartitions(context, bind, *gstate, bind.partitions_override);
        if (dbkey_done) {
            gstate->max_threads = gstate->partitions.size();
            gstate->partition_method = "dbkey";
        }
    }

    // The bind skipped the PK probe for an explicit 'dbkey' request; if the
    // scan falls back to PK ranges, probe now (inside the shared snapshot
    // when there is one).
    std::unique_ptr<PrimaryKeyInfo> fallback_pk;
    const PrimaryKeyInfo *pk_info = bind.pk.get();
    if (!dbkey_done && !pk_info && bind.partition_by_dbkey &&
        bind.partitions_override > 1) {
        std::unique_ptr<FirebirdConnection> own;
        FirebirdConnection *conn = gstate->snapshot_conn.get();
        if (!conn) {
            own = make_uniq<FirebirdConnection>(bind.conn_info);
            conn = own.get();
        }
        FirebirdCancelGuard cancel(context, conn);
        fallback_pk = ProbePrimaryKey(*conn, bind.table_name,
                                      bind.column_names, bind.column_types);
        pk_info = fallback_pk.get();
    }

    if (dbkey_done) {
        // partitions already built
    } else if (pk_info) {
        int64_t lo = pk_info->min_value;
        int64_t hi = pk_info->max_value;
        idx_t n = bind.partitions_override > 0
                      ? bind.partitions_override
                      : PickPartitionCount(lo, hi);
        // Never produce empty partitions for a tiny range.
        int64_t row_capacity = hi - lo + 1;
        if (row_capacity > 0 && static_cast<int64_t>(n) > row_capacity) {
            n = static_cast<idx_t>(row_capacity);
        }
        gstate->partitions.reserve(n);
        // Bucket boundaries via floor-div; the last bucket absorbs the
        // remainder. Using long double for the multiply protects against
        // overflow on near-INT64_MAX PK ranges.
        long double width = (static_cast<long double>(hi) - lo + 1.0L) / n;
        std::string pk = QuoteIdent(pk_info->column);
        for (idx_t i = 0; i < n; ++i) {
            int64_t part_lo = lo + static_cast<int64_t>(width * i);
            int64_t part_hi = (i == n - 1)
                ? hi
                : lo + static_cast<int64_t>(width * (i + 1)) - 1;
            // The outer partitions are open-ended: the first has no lower
            // bound, the last no upper bound. lo/hi are a MIN/MAX probe
            // taken before the scan (and cached for the life of an ATTACH),
            // so rows committed since then may lie outside [lo, hi]; with
            // closed outer ranges they belonged to no partition and were
            // silently skipped (#93). Stale bounds now only affect balance.
            PartitionSpec spec;
            if (i > 0) {
                spec.where_clause = pk + " >= " + std::to_string(part_lo);
            }
            if (i < n - 1) {
                if (!spec.where_clause.empty()) {
                    spec.where_clause += " AND ";
                }
                spec.where_clause += pk + " <= " + std::to_string(part_hi);
            }
            gstate->partitions.push_back(std::move(spec));
        }
        gstate->max_threads = n;
        if (n > 1) {
            gstate->partition_method = "pk";
        }
    } else {
        gstate->partitions.push_back(PartitionSpec{});  // single "whole table" slice
        gstate->max_threads = 1;
    }

    if (gstate->tx_snapshot) {
        // The transaction's snapshot is already pinned; no per-scan one.
    } else if (gstate->partitions.size() > 1) {
        StartSharedSnapshot(context, bind, *gstate);
    } else if (gstate->snapshot_conn) {
        // A dbkey attempt pinned a snapshot but the scan ended up serial.
        gstate->snapshot_conn.reset();
        gstate->snapshot_number = 0;
    }

    // Capture pushdown context for the workers.
    gstate->column_ids = std::vector<column_t>(input.column_ids.begin(),
                                               input.column_ids.end());
    gstate->projection_ids = input.projection_ids;
    gstate->filters    = input.filters;
    return std::move(gstate);
}

static unique_ptr<LocalTableFunctionState> FirebirdScanInitLocal(
    ExecutionContext &ctx,
    TableFunctionInitInput &input,
    GlobalTableFunctionState *global_state) {
    auto &bind = input.bind_data->Cast<FirebirdBindData>();
    auto local = make_uniq<FirebirdLocalState>();
    if (bind.pool) {
        // ATTACH path - reuse a warm connection if the pool has one.
        // Use the info-bearing acquire so observability can surface
        // connection_reused; the direct firebird_scan() path below
        // does not go through the pool and keeps connection_reused
        // at its default false.
        local->pool = bind.pool;
        auto lease = bind.pool->AcquireWithInfo();
        local->conn              = std::move(lease.conn);
        local->connection_reused = lease.reused;
    } else {
        local->conn = make_uniq<FirebirdConnection>(bind.conn_info);
    }
    auto &gstate = global_state->Cast<FirebirdGlobalState>();
    if (gstate.snapshot_number > 0) {
        // The coordinator publishes a snapshot number only after it has
        // started a SNAPSHOT transaction and read the number back, so the
        // server can do this. A worker that still cannot join must not go
        // on with its own read-committed transaction: its partitions would
        // be read at a different point in time than the others'.
        std::string error;
        bool joined;
        {
            FirebirdCancelGuard cancel(ctx.client, local->conn.get());
            joined = local->conn->TryStartSnapshotTransaction(gstate.snapshot_number,
                                                              &error);
            if (!joined) {
                ThrowIfFirebirdCancelled(cancel);
            }
        }
        if (!joined) {
            // The connection may be unusable: a pooled attachment killed
            // on the server fails the rollback and keeps its old handle.
            // Never put it back in the pool. (This also drops a connection
            // whose fallback to read committed worked; that only costs a
            // new attachment later.)
            if (local->pool) {
                local->pool->Discard(std::move(local->conn));
            }
            // In a transaction snapshot, a lost coordinator is the likely
            // cause (its number no longer exists): say so when it is.
            std::string lost;
            if (gstate.tx_snapshot) {
                try {
                    gstate.tx_snapshot->CheckHeld();
                } catch (IOException &ex) {
                    lost = ErrorData(ex).RawMessage();
                }
            }
            const std::string msg = !lost.empty() ? lost
                : gstate.tx_snapshot
                ? "Firebird scan of table '" + bind.table_name +
                  "' stopped: a worker could not join the snapshot of this "
                  "DuckDB transaction (number " +
                  std::to_string(gstate.snapshot_number) +
                  "), and reading outside it would mix two states of the "
                  "database. Original error: " + error
                : "Firebird partitioned scan of table '" + bind.table_name +
                  "' stopped: a worker could not join the scan's shared "
                  "snapshot (number " + std::to_string(gstate.snapshot_number) +
                  "), and reading its partitions outside it would mix two "
                  "states of the table. Original error: " + error;
            {
                std::lock_guard<std::mutex> g(gstate.telemetry_lock);
                gstate.join_error = msg;
                if (gstate.cursor_recorded) {
                    GetObservabilityState(ctx.client)->SetError(msg);
                }
            }
            throw IOException(msg);
        }
        if (gstate.tx_snapshot) {
            // The worker may join long after the scan started (its pipeline
            // queued behind another): only now can the coordinator vouch
            // for the number it joined.
            std::string lost;
            try {
                gstate.tx_snapshot->CheckHeld();
            } catch (IOException &ex) {
                lost = ErrorData(ex).RawMessage();
            }
            if (!lost.empty()) {
                if (local->pool) {
                    local->pool->Discard(std::move(local->conn));
                }
                std::lock_guard<std::mutex> g(gstate.telemetry_lock);
                gstate.join_error = lost;
                if (gstate.cursor_recorded) {
                    GetObservabilityState(ctx.client)->SetError(lost);
                }
                throw IOException(lost);
            }
        }
    }
    return std::move(local);
}

// ---------------------------------------------------------------------------
//  Scan.
// ---------------------------------------------------------------------------
//
// Each call to the scan function either continues the worker's current
// cursor or, if it's exhausted (or hasn't been opened yet), pulls the
// next partition from the global queue, opens a fresh cursor for it, and
// continues. The worker is "done" when the queue is empty and the
// current cursor (if any) has been fully drained.

static bool OpenNextPartitionCursor(ClientContext &ctx,
                                    TableFunctionInput &data,
                                    FirebirdLocalState &local) {
    auto &bind   = data.bind_data->Cast<FirebirdBindData>();
    auto &gstate = data.global_state->Cast<FirebirdGlobalState>();

    PartitionSpec spec;
    if (!gstate.NextPartition(spec)) return false;

    // Concatenate the partition range predicate with any extra predicates
    // lifted from BoundFunctionExpression pushdown (LIKE prefix, NOT IN,
    // BETWEEN, boolean NOT). All fragments are already SQL-safe
    // (identifiers via QuoteIdent, literals via SqlLiteral, value
    // positions via `?` placeholders); their params are concatenated
    // *after* whatever TableFilterSet params the builder produced, in
    // the same order they appear in the SQL.
    std::string combined = spec.where_clause;
    duckdb::vector<Value> extra_params;
    for (auto &ep : bind.extra_predicates) {
        if (!combined.empty()) combined += " AND ";
        combined += "(" + ep.sql + ")";
        for (auto &p : ep.params) extra_params.push_back(p);
    }

    // Pagination decision order (Smart Scan Planning Report): a ROWS
    // clause is only pushed when a safe, deterministic server-side
    // ORDER BY is available. `local.needs_local_slice` tells the fetch
    // loop below whether it must enforce row_limit/row_offset itself
    // because Build() below will NOT push ROWS for this partition.
    std::string pagination_order_by;
    optional_idx limit_to_push    = bind.limit_override;
    optional_idx offset_to_push   = bind.offset_override;
    local.needs_local_slice = false;
    if (bind.limit_override.IsValid()) {
        if (bind.pk) {
            // Case 1: single-column numeric PK.
            pagination_order_by = QuoteIdent(bind.pk->column) + " ASC";
        } else if (!bind.is_view) {
            // Case 2: base table, no such PK.
            pagination_order_by = "RDB$DB_KEY";
        } else if (bind.is_view_simple_for_pagination) {
            // Case 3: simple view, no such PK.
            pagination_order_by = "RDB$DB_KEY";
        } else {
            // Case 4: heavy view or uninspectable source — RDB$DB_KEY is
            // not safe here (a self-JOIN + GROUP BY view returns it as
            // SQL NULL, silently, not an error). Do not push ROWS; the
            // fetch loop enforces the slice locally instead.
            limit_to_push  = optional_idx();
            offset_to_push = optional_idx();
            local.needs_local_slice = true;
            local.slice_limit  = bind.limit_override;
            local.slice_offset = bind.offset_override.IsValid()
                ? bind.offset_override
                : optional_idx(static_cast<idx_t>(0));
        }
    }

    auto query = FirebirdQueryBuilder::Build(
        bind.table_name,
        bind.column_names,
        bind.column_types,
        gstate.column_ids,
        gstate.filters,
        limit_to_push,
        combined,
        &bind.column_descs,
        bind.none_encoding,
        offset_to_push,
        pagination_order_by,
        extra_params.size());

    // Every partition gets the same filters, so one executor per worker.
    if (!local.scan_filter_executor) {
        for (const auto &f : query.scan_filters) {
            if (f.column >= gstate.column_ids.size() ||
                (gstate.column_ids[f.column] != COLUMN_IDENTIFIER_ROW_ID &&
                 gstate.column_ids[f.column] >= bind.column_types.size())) {
                throw InvalidInputException("firebird_scan: a filter on '%s' names a column the scan does not read",
                                        bind.table_name);
            }
            const auto cid = gstate.column_ids[f.column];
            const auto type = cid == COLUMN_IDENTIFIER_ROW_ID ? LogicalType(LogicalType::BIGINT) : bind.column_types[cid];
            auto expr = f.filter->ToExpression(BoundReferenceExpression(type, f.column));
            local.scan_filter = local.scan_filter
                ? make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
                                                        std::move(local.scan_filter), std::move(expr))
                : std::move(expr);
        }
        if (local.scan_filter) {
            local.scan_filter_executor = make_uniq<ExpressionExecutor>(ctx, *local.scan_filter);
        }
    }

    // Append extra-predicate params to the builder's params, preserving
    // positional order. The Firebird wire protocol resolves `?` slots
    // strictly in textual order, so any predicate spliced into the
    // combined string above must also have its values appear after the
    // TableFilterSet values.
    for (auto &p : extra_params) query.params.push_back(p);

    // --- Observability capture (Phase 1, Chunk B) ---------------------------
    //
    // Record the SQL we are *about to send* to Firebird, the redacted
    // binds, and what pushdown the planner gave us. Capture happens
    // before OpenCursor, so the slot reflects the "last query attempted"
    // for this ClientContext - if OpenCursor itself fails server-side,
    // firebird_last_query() will still show the SQL we tried (this is
    // intentional for debugging; downstream chunks may add an error
    // field when timings/status land).
    //
    // Per-ClientContext slot, so one connection never reads another's
    // last query. Capture runs on every partition cursor open; under
    // parallel scan the surfaced row is literally the most recently
    // opened partition (parallel_scan flag flags it). Timings, rows_read,
    // and connection_id are out of scope for Chunk B per PM directive.
    {
        FirebirdQueryTelemetry rec;
        rec.remote_sql  = query.sql;
        rec.table_name  = bind.table_name;
        rec.binds_redacted.reserve(query.params.size());
        for (auto &p : query.params) {
            rec.binds_redacted.push_back(RedactBindValue(p));
        }
        rec.projected_columns.reserve(gstate.column_ids.size());
        for (auto cid : gstate.column_ids) {
            if (cid == COLUMN_IDENTIFIER_ROW_ID) {
                rec.projected_columns.push_back("<rowid>");
            } else if (cid < bind.column_names.size()) {
                rec.projected_columns.push_back(bind.column_names[cid]);
            }
        }
        rec.pushed_filters = query.pushed_filter_sql;
        for (auto &ep : bind.extra_predicates) {
            rec.pushed_filters.push_back(ep.sql);
        }
        rec.residual_filters.reserve(query.residual_filter_indices.size());
        for (auto idx : query.residual_filter_indices) {
            rec.residual_filters.push_back("filter[" + std::to_string(idx) + "]");
        }
        // Pushdown explainability (Phase 4 #3): coarse reason per residual
        // filter (parallel to residual_filters), plus the ROWS clause
        // paging that was actually pushed to Firebird.
        rec.not_pushed_reasons = query.residual_filter_reasons;
        // Complex filters (LIKE / NOT IN) gated off by CHARACTER SET NONE
        // never reach the Build() residual set — they were lifted out at
        // pushdown-complex time and re-applied by DuckDB. Surface them too,
        // each with a matching residual_filters placeholder so the two
        // lists stay equal length and the gate is visible.
        for (const auto &reason : bind.gated_complex_reasons) {
            rec.residual_filters.push_back(ComplexFilterPlaceholder(reason));
            rec.not_pushed_reasons.push_back(reason);
        }
        // Use limit_to_push/offset_to_push, not bind.limit_override/
        // offset_override directly: in the local-slice case (heavy view,
        // no safe ORDER BY) those are reset to invalid above and the
        // requested slice is enforced client-side instead — telemetry
        // must reflect what was actually pushed to Firebird, not what
        // was merely requested.
        rec.limit_pushed  = limit_to_push;
        rec.offset_pushed = offset_to_push;
        rec.partitions    = static_cast<int32_t>(gstate.partitions.size());
        rec.parallel_scan = rec.partitions > 1;
        if (gstate.tx_snapshot && local.conn && local.conn->InSnapshotTransaction()) {
            rec.snapshot_mode = "transaction";
        } else if (!rec.parallel_scan) {
            rec.snapshot_mode = "serial";
        } else if (gstate.snapshot_number > 0 && local.conn &&
                   local.conn->InSnapshotTransaction()) {
            rec.snapshot_mode = "shared";
        } else {
            rec.snapshot_mode = "independent";
        }
        rec.partition_method = gstate.partition_method;
        rec.captured_at   = Timestamp::GetCurrentTimestamp();
        // Phase 2 Chunk C - pool identity from the active lease. For
        // the direct firebird_scan() path the connection was not
        // leased from any pool, but it still carries a process-wide
        // monotonic id assigned at construction; connection_reused
        // stays false because nothing was recycled.
        if (local.conn) {
            rec.connection_id = local.conn->Id();
        }
        rec.connection_reused = local.connection_reused;

        // Ring buffer is opt-in via SET firebird_query_log_size = N.
        // The default registered in firebird_extension.cpp is 0 (off).
        // Missing setting -> treat as 0 so a stripped-down embed of the
        // extension that never registered the option does not crash.
        int64_t log_size = 0;
        Value setting_val;
        if (ctx.TryGetCurrentSetting("firebird_query_log_size", setting_val)) {
            if (!setting_val.IsNull()) {
                log_size = setting_val.GetValue<int64_t>();
            }
        }
        {
            // See FirebirdGlobalState::telemetry_lock.
            std::lock_guard<std::mutex> g(gstate.telemetry_lock);
            auto obs = GetObservabilityState(ctx);
            obs->RecordQuery(rec, log_size);
            gstate.cursor_recorded = true;
            if (!gstate.join_error.empty()) {
                obs->SetError(gstate.join_error);
            }
        }

        // G1 observability — firebird_unpushed_mode check point.
        //
        // Deterministic per-query point: the residual set is fully known
        // here (Build() result + gated complex filters) and is identical
        // for every partition of this scan, because gstate.filters,
        // gstate.column_ids and bind.gated_complex_reasons are per-query,
        // not per-partition. The atomic on the global state lets exactly
        // one worker report per query. Costs:
        //   * no residual filters -> one vector::empty() test, nothing else;
        //   * silent mode (default) -> one setting read per QUERY (the
        //     exchange() makes later partitions skip the read entirely);
        //   * warn/error -> fires once, BEFORE OpenCursor, so 'error'
        //     fails the query before any row is fetched (fail-fast for
        //     long loads). Covers the direct firebird_scan() path and the
        //     ATTACH path alike — both run through this function.
        if (!rec.not_pushed_reasons.empty() &&
            !gstate.unpushed_reported.exchange(true)) {
            HandleUnpushedFilters(ctx, rec.not_pushed_reasons);
        }
    }

    {
        // Time the OpenCursor call so firebird_time_us picks up the
        // server round-trip cost (prepare + execute + first XSQLDA).
        // On exception we tag the observability slot with the error
        // message so firebird_last_query() can correlate the failed SQL
        // with what Firebird returned, then rethrow.
        auto fb_t0 = std::chrono::steady_clock::now();
        try {
            local.cursor = query.params.empty()
                ? local.conn->OpenCursor(query.sql)
                : local.conn->OpenCursor(query.sql, query.params);
        } catch (const InterruptException &) {
            GetObservabilityState(ctx)->SetErrorIfEmpty(FirebirdInterruptMessage(*local.conn));
            throw;
        } catch (const std::exception &e) {
            GetObservabilityState(ctx)->SetError(
                std::string("OpenCursor: ") + e.what());
            throw;
        }
        auto fb_t1 = std::chrono::steady_clock::now();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(fb_t1 - fb_t0).count();
        auto obs = GetObservabilityState(ctx);
        obs->AddFirebirdTimeUs(static_cast<int64_t>(us));
        obs->UpdateTotalTimeUs();
    }
    // The XSQLDA gives us a character_set_id for SQL_TEXT / SQL_VARYING
    // (packed in sqlsubtype), but not for text BLOBs — and column_ids
    // maps cursor-column-index back to the original bind position, so
    // splice the LoadTableSchema-derived charset id onto the cursor's
    // FirebirdColumnDesc here. This is what the fetch path reads to
    // decide whether to transcode / reject / pass-through.
    for (idx_t c = 0; c < gstate.column_ids.size(); ++c) {
        auto src_col = gstate.column_ids[c];
        if (src_col == COLUMN_IDENTIFIER_ROW_ID) continue;
        if (src_col >= bind.column_descs.size()) continue;
        auto cs = bind.column_descs[src_col].character_set_id;
        if (cs >= 0) local.cursor->OverrideCharsetId(c, cs);
    }
    return true;
}

// Fetches one chunk. Returns false when it had rows and the scan filters
// removed all of them: an empty chunk would tell DuckDB the scan is over.
static bool FirebirdScanChunk(ClientContext &ctx,
                              TableFunctionInput &data,
                              DataChunk &output) {
    auto &local  = data.local_state->Cast<FirebirdLocalState>();
    auto &bind   = data.bind_data->Cast<FirebirdBindData>();
    auto &gstate = data.global_state->Cast<FirebirdGlobalState>();

    // With filter_prune=true, the output chunk only carries the columns
    // listed in projection_ids; the cursor however emits one slot per
    // column_id. Allocate a scratch chunk shaped by column_ids the
    // first time we're called and reference into the output.
    //
    // When projection_ids is empty (the planner kept all columns), or
    // matches column_ids 1:1, we still go through the scratch path —
    // it is uniform and the ReferenceColumns cost is negligible
    // (vector pointer swaps, no copies).
    if (local.fetch_chunk.ColumnCount() == 0) {
        vector<LogicalType> fetch_types;
        fetch_types.reserve(gstate.column_ids.size());
        for (auto cid : gstate.column_ids) {
            if (cid == COLUMN_IDENTIFIER_ROW_ID) {
                fetch_types.push_back(LogicalType::BIGINT);
            } else {
                fetch_types.push_back(bind.column_types[cid]);
            }
        }
        local.fetch_chunk.Initialize(Allocator::DefaultAllocator(), fetch_types);
    }
    local.fetch_chunk.Reset();

    const idx_t target = STANDARD_VECTOR_SIZE;
    const idx_t n_fetch_cols = local.fetch_chunk.ColumnCount();
    idx_t row = 0;

    // Observability (Chunk C): accumulate only the time spent in the
    // wire-level Fetch() calls. OpenCursor is timed separately in
    // OpenNextPartitionCursor; if we also wrapped the whole loop here
    // we would double-count the OpenCursor cost. The value-copy loop
    // (FirebirdAppendValue) is local CPU work and stays outside the
    // FB-time tally.
    int64_t fetch_us = 0;
    // A DuckDB interrupt cancels the Firebird request this chunk waits on
    // (a cursor open that sorts, a long fetch). The connection stays the
    // same for the whole call.
    FirebirdCancelGuard cancel(ctx, local.conn.get());
    try {
        while (row < target) {
            if (!local.cursor) {
                if (!OpenNextPartitionCursor(ctx, data, local)) break;
            }
            auto t0 = std::chrono::steady_clock::now();
            const bool got = [&]() {
                try {
                    return local.cursor->Fetch();
                } catch (const InterruptException &) {
                    throw;  // a cancel, not a dropped connection
                } catch (const std::exception &e) {
                    // G4 error context - the -504 / -902 fetch-death
                    // path. Only the data Fetch() of a scan cursor is
                    // wrapped (OpenCursor has its own catch below; the
                    // outer catch only records telemetry). Re-throw an
                    // IOException that keeps the original message and
                    // attaches what a human needs: which table, how
                    // far this worker got, the keepalive lever, and
                    // where the exact remote SQL lives. The outer
                    // catch then stores this enriched text in
                    // firebird_last_query().error_message.
                    throw IOException(
                        "Firebird fetch failed for table '" + bind.table_name +
                        "' after " + std::to_string(local.rows_read) +
                        " rows in this scan. The connection/cursor may have "
                        "been dropped (idle NAT/firewall timeout on long "
                        "fetches - consider SET "
                        "firebird_dummy_packet_interval = 60). Inspect "
                        "firebird_last_query() for the exact remote SQL. "
                        "Original error: " + std::string(e.what()));
                }
            }();
            auto t1 = std::chrono::steady_clock::now();
            fetch_us += std::chrono::duration_cast<std::chrono::microseconds>(
                            t1 - t0).count();
            if (!got) {
                // G5 — cursor exhausted: keep its byte count before the
                // statement is destroyed.
                local.bytes_fetched += local.cursor->TakeBytesRead();
                local.cursor.reset();
                continue;
            }
            ++local.rows_read;
            // Local-slice fallback (case 4 of the pagination decision
            // order): no ROWS clause was pushed for this scan, so
            // row_limit/row_offset must be enforced here instead of
            // silently returning every row.
            if (local.needs_local_slice) {
                if (local.slice_offset.IsValid() &&
                    local.rows_skipped < local.slice_offset.GetIndex()) {
                    ++local.rows_skipped;
                    continue;
                }
                if (local.slice_limit.IsValid() &&
                    local.rows_emitted >= local.slice_limit.GetIndex()) {
                    // G5 — drain before dropping the slice-capped cursor.
                    local.bytes_fetched += local.cursor->TakeBytesRead();
                    local.cursor.reset();
                    break;
                }
            }
            for (idx_t c = 0; c < n_fetch_cols; ++c) {
                FirebirdAppendValue(*local.cursor, c,
                                    local.fetch_chunk.data[c], row,
                                    bind.none_encoding);
            }
            ++row;
            if (local.needs_local_slice) {
                ++local.rows_emitted;
            }
        }
    } catch (const InterruptException &) {
        GetObservabilityState(ctx)->SetErrorIfEmpty(FirebirdInterruptMessage(*local.conn));
        throw;
    } catch (const std::exception &e) {
        GetObservabilityState(ctx)->SetError(
            std::string("Fetch: ") + e.what());
        throw;
    }
    FirebirdSetRowCount(local.fetch_chunk, row);

    {
        // G5 — fold this Scan() call's drained payload-byte estimate into
        // the per-query telemetry record, and (ATTACH path only) into the
        // catalog pool's lifetime counter. Direct firebird_scan() has no
        // pool, so it updates only the per-query record — it belongs to
        // no catalog. Scans through an attached catalog land in BOTH:
        // the per-query estimate and the per-catalog accumulation.
        if (local.cursor) {
            local.bytes_fetched += local.cursor->TakeBytesRead();
        }
        auto obs = GetObservabilityState(ctx);
        if (row > 0) {
            obs->AddRows(static_cast<int64_t>(row));
        }
        if (local.bytes_fetched > 0) {
            obs->AddBytes(local.bytes_fetched);
            if (bind.pool) {
                bind.pool->AddBytesReadEstimate(local.bytes_fetched);
            }
            local.bytes_fetched = 0;
        }
        if (fetch_us > 0) {
            obs->AddFirebirdTimeUs(fetch_us);
        }
        obs->UpdateTotalTimeUs();
    }

    if (local.scan_filter_executor && row > 0) {
        SelectionVector selected(STANDARD_VECTOR_SIZE);
        const idx_t count = local.scan_filter_executor->SelectExpression(local.fetch_chunk, selected);
        if (count == 0) return false;
        if (count < row) local.fetch_chunk.Slice(selected, count);
    }

    if (gstate.projection_ids.empty()) {
        // No projection list — caller wants every fetched column.
        output.Reference(local.fetch_chunk);
    } else {
        duckdb::vector<column_t> proj(gstate.projection_ids.begin(),
                                      gstate.projection_ids.end());
        output.ReferenceColumns(local.fetch_chunk, proj);
    }
    return true;
}

static void FirebirdScanFunction(ClientContext &ctx,
                                 TableFunctionInput &data,
                                 DataChunk &output) {
    while (!FirebirdScanChunk(ctx, data, output)) {
    }
}

// ---------------------------------------------------------------------------
//  firebird_tables(connection_string) — discovery table function
// ---------------------------------------------------------------------------
//
// Returns one row per *user* table in the Firebird database, with the
// column count and a flag indicating whether we'd parallelize a scan
// against it. This is the "where do I start?" function for users
// pointed at an unfamiliar legacy database.

struct FirebirdTablesBindData : public TableFunctionData {
    FirebirdConnectionInfo conn_info;
};

struct FirebirdTablesRow {
    std::string table_name;
    std::string kind;               // "table", "view", "external", or "gtt"
    int32_t column_count = 0;
    bool has_pk = false;
    std::string pk_column;          // empty when has_pk is false
};

static const char *RelationKindLabel(int rtype) {
    // RDB$RELATION_TYPE values:
    //   0 (or NULL)        — persistent table
    //   1                  — view
    //   2                  — external table
    //   3                  — virtual / MON$ (excluded by the WHERE clause)
    //   4, 5               — global temporary table
    switch (rtype) {
    case 1:           return "view";
    case 2:           return "external";
    case 4: case 5:   return "gtt";
    default:          return "table";
    }
}

struct FirebirdTablesGlobalState : public GlobalTableFunctionState {
    std::vector<FirebirdTablesRow> rows;
    idx_t cursor = 0;
    idx_t MaxThreads() const override { return 1; }
};

static unique_ptr<FunctionData> FirebirdTablesBind(ClientContext &,
                                                   TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
                                                   vector<Identifier> &names) {  // v2.0: Identifier names
#else
                                                   vector<string> &names) {
#endif
    if (input.inputs.empty()) {
        throw BinderException("firebird_tables(connection_string) "
                              "requires the connection string as a positional argument");
    }
    auto bind = make_uniq<FirebirdTablesBindData>();
    bind->conn_info = FirebirdConnectionInfo::Parse(input.inputs[0].ToString());
    for (auto &kv : input.named_parameters) {
#ifdef FIREBIRD_DUCKDB_V2
        // v2.0: NULL = omitted keyword-only parameter (its default).
        if (kv.second.IsNull()) continue;
#endif
        if      (kv.first == "user")     bind->conn_info.user     = kv.second.ToString();
        else if (kv.first == "password") bind->conn_info.password = kv.second.ToString();
        else if (kv.first == "charset")  bind->conn_info.charset  = kv.second.ToString();
        else if (kv.first == "role")     bind->conn_info.role     = kv.second.ToString();
        else if (kv.first == "dialect")  bind->conn_info.dialect  =
            static_cast<int>(kv.second.GetValue<int32_t>());
    }
    names = {"table_name", "kind", "column_count", "has_pk", "pk_column"};
    return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::VARCHAR};
    return std::move(bind);
}

static unique_ptr<GlobalTableFunctionState> FirebirdTablesInitGlobal(
    ClientContext &, TableFunctionInitInput &input) {
    auto &bind = input.bind_data->Cast<FirebirdTablesBindData>();
    auto gstate = make_uniq<FirebirdTablesGlobalState>();

    FirebirdConnection conn(bind.conn_info);

    // One query gives us name + relation kind + column count + PK column.
    // System tables filtered via SYSTEM_FLAG; we keep persistent tables
    // (type 0/NULL), views (1), external tables (2), and global
    // temporaries (4,5). Only MON$ virtual snapshots (type 3) are
    // intentionally excluded — they're best accessed via direct SQL.
    const std::string sql =
        "SELECT TRIM(r.RDB$RELATION_NAME) AS NAME, "
        "       COALESCE(r.RDB$RELATION_TYPE, 0) AS RTYPE, "
        "       (SELECT COUNT(*) FROM RDB$RELATION_FIELDS rf "
        "          WHERE rf.RDB$RELATION_NAME = r.RDB$RELATION_NAME) AS CC, "
        "       (SELECT TRIM(seg.RDB$FIELD_NAME) "
        "          FROM RDB$INDICES ri "
        "          JOIN RDB$RELATION_CONSTRAINTS rc ON ri.RDB$INDEX_NAME = rc.RDB$INDEX_NAME "
        "          JOIN RDB$INDEX_SEGMENTS seg ON seg.RDB$INDEX_NAME = ri.RDB$INDEX_NAME "
        "         WHERE ri.RDB$RELATION_NAME = r.RDB$RELATION_NAME "
        "           AND rc.RDB$CONSTRAINT_TYPE = 'PRIMARY KEY' "
        "         ROWS 1) AS PK "
        "  FROM RDB$RELATIONS r "
        " WHERE r.RDB$SYSTEM_FLAG = 0 "
        "   AND (r.RDB$RELATION_TYPE IS NULL OR r.RDB$RELATION_TYPE <> 3) "
        " ORDER BY r.RDB$RELATION_NAME";

    auto cursor = conn.OpenCursor(sql);
    while (cursor->Fetch()) {
        FirebirdTablesRow row;
        row.table_name = cursor->GetText(0);
        int rtype = cursor->IsNull(1) ? 0 : cursor->GetShort(1);
        row.kind = RelationKindLabel(rtype);
        row.column_count = cursor->IsNull(2) ? 0 : cursor->GetLong(2);
        if (!cursor->IsNull(3)) {
            row.has_pk = true;
            row.pk_column = cursor->GetText(3);
        }
        gstate->rows.push_back(std::move(row));
    }
    return std::move(gstate);
}

static void FirebirdTablesFunction(ClientContext &, TableFunctionInput &data,
                                   DataChunk &output) {
    auto &gstate = data.global_state->Cast<FirebirdTablesGlobalState>();
    const idx_t target = STANDARD_VECTOR_SIZE;
    idx_t row = 0;
    while (row < target && gstate.cursor < gstate.rows.size()) {
        const auto &r = gstate.rows[gstate.cursor++];
        FbFlatData<string_t>(output.data[0])[row] =
            StringVector::AddString(output.data[0], r.table_name);
        FbFlatData<string_t>(output.data[1])[row] =
            StringVector::AddString(output.data[1], r.kind);
        FbFlatData<int32_t>(output.data[2])[row] = r.column_count;
        FbFlatData<bool>(output.data[3])[row]    = r.has_pk;
        if (r.has_pk) {
            FbFlatData<string_t>(output.data[4])[row] =
                StringVector::AddString(output.data[4], r.pk_column);
        } else {
            FlatVector::SetNull(output.data[4], row, true);
        }
        ++row;
    }
    output.SetCardinality(row);
}

TableFunction GetFirebirdTablesFunction() {
    // Named parameters: on v2.0 they are declared as KEYWORD_ONLY signature
    // parameters, each with a NULL default so omitting it at the call site
    // stays legal (v1.5 semantics; the bind skips NULL values). On v1.5 they
    // live in the fn.named_parameters map (only explicitly-passed parameters
    // reach the bind).
    TableFunction fn("firebird_tables",
#ifdef FIREBIRD_DUCKDB_V2
                     FunctionSignature()
                         .AddPositionalOnly("table_name", LogicalType::VARCHAR)
                         .AddKeywordOnly("user", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("password", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("charset", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("role", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("dialect", LogicalType::INTEGER, Value(LogicalType::INTEGER)),
#else
                     {LogicalType::VARCHAR},
#endif
                     FirebirdTablesFunction,
                     FirebirdTablesBind,
                     FirebirdTablesInitGlobal);
#ifndef FIREBIRD_DUCKDB_V2
    fn.named_parameters["user"]     = LogicalType::VARCHAR;
    fn.named_parameters["password"] = LogicalType::VARCHAR;
    fn.named_parameters["charset"]  = LogicalType::VARCHAR;
    fn.named_parameters["role"]     = LogicalType::VARCHAR;
    fn.named_parameters["dialect"]  = LogicalType::INTEGER;
#endif
    return fn;
}

// ---------------------------------------------------------------------------
//  firebird_attach_sql(connection_string [, target_schema='fb'])
// ---------------------------------------------------------------------------
//
// Returns the DDL needed to "attach" a Firebird database without writing
// a full StorageExtension. The function does no side effects — it just
// emits one row per CREATE statement: the CREATE SCHEMA first, then one
// CREATE OR REPLACE VIEW per user table that wraps firebird_scan().
//
// Usage in the DuckDB CLI:
//
//   COPY (
//     SELECT sql FROM firebird_attach_sql('firebird://…', 'fb')
//   ) TO 'attach.sql' (FORMAT 'csv', HEADER false, QUOTE '');
//   .read attach.sql
//
// or one-shot from the shell:
//
//   duckdb -c "SELECT sql FROM firebird_attach_sql('…', 'fb')" | duckdb my.db
//
// Direct side-effect execution from inside a table function is unsafe in
// DuckDB (nested ctx.Query() deadlocks the client lock), so we deliver
// the DDL as data and let the user route it through their normal SQL
// execution path.

struct FirebirdAttachBindData : public TableFunctionData {
    std::string connection_string;
    FirebirdConnectionInfo conn_info;
    std::string target_schema = "fb";
    bool overwrite = true;
};

struct FirebirdAttachGlobalState : public GlobalTableFunctionState {
    std::vector<std::string> stmts;
    idx_t cursor = 0;
    idx_t MaxThreads() const override { return 1; }
};

static unique_ptr<FunctionData> FirebirdAttachBind(ClientContext &,
                                                   TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
                                                   vector<Identifier> &names) {  // v2.0: Identifier names
#else
                                                   vector<string> &names) {
#endif
    if (input.inputs.empty()) {
        throw BinderException("firebird_attach_sql(connection_string [, schema='fb'])");
    }
    auto bind = make_uniq<FirebirdAttachBindData>();
    bind->connection_string = input.inputs[0].ToString();
    bind->conn_info = FirebirdConnectionInfo::Parse(bind->connection_string);
    if (input.inputs.size() >= 2) {
        bind->target_schema = input.inputs[1].ToString();
    }
    for (auto &kv : input.named_parameters) {
#ifdef FIREBIRD_DUCKDB_V2
        // v2.0: NULL = omitted keyword-only parameter (its default).
        if (kv.second.IsNull()) continue;
#endif
        if      (kv.first == "user")      bind->conn_info.user     = kv.second.ToString();
        else if (kv.first == "password")  bind->conn_info.password = kv.second.ToString();
        else if (kv.first == "charset")   bind->conn_info.charset  = kv.second.ToString();
        else if (kv.first == "role")      bind->conn_info.role     = kv.second.ToString();
        else if (kv.first == "dialect")   bind->conn_info.dialect  =
            static_cast<int>(kv.second.GetValue<int32_t>());
        else if (kv.first == "schema")    bind->target_schema      = kv.second.ToString();
        else if (kv.first == "overwrite") bind->overwrite          = kv.second.GetValue<bool>();
    }
    names = {"sql"};
    return_types = {LogicalType::VARCHAR};
    return std::move(bind);
}

static unique_ptr<GlobalTableFunctionState> FirebirdAttachInitGlobal(
    ClientContext &, TableFunctionInitInput &input) {
    auto &bind = input.bind_data->Cast<FirebirdAttachBindData>();
    auto gstate = make_uniq<FirebirdAttachGlobalState>();

    // List user-visible relations (tables, views, externals, GTTs);
    // skip MON$ virtual snapshots (type 3) and system tables.
    FirebirdConnection conn(bind.conn_info);
    std::vector<std::string> tables;
    {
        auto cur = conn.OpenCursor(
            "SELECT TRIM(r.RDB$RELATION_NAME) "
            "  FROM RDB$RELATIONS r "
            " WHERE r.RDB$SYSTEM_FLAG = 0 "
            "   AND (r.RDB$RELATION_TYPE IS NULL OR r.RDB$RELATION_TYPE <> 3) "
            " ORDER BY r.RDB$RELATION_NAME");
        while (cur->Fetch()) tables.push_back(cur->GetText(0));
    }

    // Each emitted row is one self-contained statement, terminated with
    // `;` so the user can `.read` the result without further processing.
    gstate->stmts.push_back(
        "CREATE SCHEMA IF NOT EXISTS " + QuoteIdent(bind.target_schema) + ";");

    const std::string verb = bind.overwrite
        ? "CREATE OR REPLACE VIEW "
        : "CREATE VIEW IF NOT EXISTS ";
    for (auto &tbl : tables) {
        std::ostringstream ddl;
        ddl << verb
            << QuoteIdent(bind.target_schema) << "." << QuoteIdent(tbl)
            << " AS SELECT * FROM firebird_scan("
            << SqlLiteral(bind.connection_string) << ", "
            << SqlLiteral(tbl) << ");";
        gstate->stmts.push_back(ddl.str());
    }
    return std::move(gstate);
}

static void FirebirdAttachFunction(ClientContext &, TableFunctionInput &data,
                                   DataChunk &output) {
    auto &gstate = data.global_state->Cast<FirebirdAttachGlobalState>();
    const idx_t target = STANDARD_VECTOR_SIZE;
    idx_t row = 0;
    while (row < target && gstate.cursor < gstate.stmts.size()) {
        FbFlatData<string_t>(output.data[0])[row] =
            StringVector::AddString(output.data[0], gstate.stmts[gstate.cursor++]);
        ++row;
    }
    output.SetCardinality(row);
}

TableFunction GetFirebirdAttachFunction() {
    // The optional second positional (target schema): v1.5 declares it as
    // `varargs`; v2.0 as "*args" via AddArgs. Named parameters become
    // KEYWORD_ONLY with NULL defaults on v2.0 (see GetFirebirdTablesFunction).
    // The "*args" parameter name must differ from the "schema" keyword —
    // names share one case-insensitive namespace in a v2.0 signature.
    TableFunction fn("firebird_attach_sql",
#ifdef FIREBIRD_DUCKDB_V2
                     FunctionSignature()
                         .AddPositionalOnly("connection_string", LogicalType::VARCHAR)
                         .AddArgs("extra_positional", LogicalType::VARCHAR)
                         .AddKeywordOnly("user", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("password", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("charset", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("role", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("dialect", LogicalType::INTEGER, Value(LogicalType::INTEGER))
                         .AddKeywordOnly("schema", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("overwrite", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN)),
#else
                     {LogicalType::VARCHAR},
#endif
                     FirebirdAttachFunction,
                     FirebirdAttachBind,
                     FirebirdAttachInitGlobal);
#ifndef FIREBIRD_DUCKDB_V2
    fn.varargs = LogicalType::VARCHAR;            // optional positional schema name
    fn.named_parameters["user"]      = LogicalType::VARCHAR;
    fn.named_parameters["password"]  = LogicalType::VARCHAR;
    fn.named_parameters["charset"]   = LogicalType::VARCHAR;
    fn.named_parameters["role"]      = LogicalType::VARCHAR;
    fn.named_parameters["dialect"]   = LogicalType::INTEGER;
    fn.named_parameters["schema"]    = LogicalType::VARCHAR;
    fn.named_parameters["overwrite"] = LogicalType::BOOLEAN;
#endif
    return fn;
}

// ---------------------------------------------------------------------------
//  Complex-filter pushdown — `col LIKE 'prefix%'`
// ---------------------------------------------------------------------------
//
// `LIKE` reaches the scan as a `BoundFunctionExpression` (scalar function
// `~~`), not a `TableFilter`, so DuckDB hands it over via this hook. We
// only translate the high-value case: a constant right-hand-side whose
// wildcards (`%`, `_`) are all at position >= 1 — Firebird picks an
// index range scan for that. Patterns starting with a wildcard, or any
// pattern we don't recognise, are left in `filters` so DuckDB re-applies
// them above the scan.
//
// Escape rules: we always emit `... ESCAPE '\\'` so a user-supplied
// backslash in the pattern keeps its literal meaning. The pattern
// literal itself goes through SqlLiteral, which doubles embedded
// single quotes; we do not pre-escape `%`/`_` because the user wrote
// them deliberately.

// Returns nullopt if `expr` is not a `col LIKE 'literal'` shape with a
// usable non-wildcard prefix. Otherwise returns the column index and the
// pattern literal.
static bool TryExtractLikePrefix(Expression &expr,
                                 idx_t &out_col,
                                 std::string &out_pattern) {
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
        return false;
    }
    auto &fn = expr.Cast<BoundFunctionExpression>();
    // DuckDB exposes `LIKE` as the scalar function "~~".
#ifdef FIREBIRD_DUCKDB_V2
    if (fn.Function().GetName() != "~~" || fn.GetChildren().size() != 2) return false;

    auto &lhs = *fn.GetChildren()[0];
    auto &rhs = *fn.GetChildren()[1];
#else
    if (fn.function.name != "~~" || fn.children.size() != 2) return false;

    auto &lhs = *fn.children[0];
    auto &rhs = *fn.children[1];
#endif
    if (lhs.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) return false;
    if (rhs.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT)   return false;

    auto &colref = lhs.Cast<BoundColumnRefExpression>();
    auto &constexpr_ = rhs.Cast<BoundConstantExpression>();
#ifdef FIREBIRD_DUCKDB_V2
    if (constexpr_.GetValue().IsNull()) return false;
    if (constexpr_.GetValue().type().id() != LogicalTypeId::VARCHAR) return false;
#else
    if (constexpr_.value.IsNull()) return false;
    if (constexpr_.value.type().id() != LogicalTypeId::VARCHAR) return false;
#endif

#ifdef FIREBIRD_DUCKDB_V2
    auto pattern = constexpr_.GetValue().GetValue<std::string>();
#else
    auto pattern = constexpr_.value.GetValue<std::string>();
#endif
    if (pattern.empty()) return false;
    // Require at least one literal character before any wildcard so
    // Firebird can use an index range scan. A leading `%`/`_` would
    // force a full table scan anyway, with no benefit from pushdown.
    char first = pattern.front();
    if (first == '%' || first == '_') return false;

#ifdef FIREBIRD_DUCKDB_V2
    out_col     = colref.Binding().column_index;
#else
    out_col     = colref.binding.column_index;
#endif
    out_pattern = std::move(pattern);
    return true;
}

// Same bindable-type whitelist the FirebirdQueryBuilder uses (kept in
// sync — both files need the same predicate). Strings, signed
// integers, floats, DATE / TIME / TIMESTAMP, BOOLEAN bind through the
// input XSQLDA path; HUGEINT / DECIMAL / unsigned ints / TZ types fall
// back to inline literals where safe and to residual otherwise.
//
// Unsigned ints are deliberately excluded: Firebird has no unsigned
// counterpart, the XSQLVAR is signed, and a UBIGINT > INT64_MAX would
// silently wrap to a negative value on the bind path. Filters with
// such values stay residual.
static bool ExprValueBindable(const LogicalType &t) {
    switch (t.id()) {
    case LogicalTypeId::BOOLEAN:
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::FLOAT:
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::VARCHAR:
    case LogicalTypeId::DATE:
    case LogicalTypeId::TIME:
    case LogicalTypeId::TIMESTAMP:
        return true;
    default:
        return false;
    }
}

// Detects `col NOT IN (lit, lit, ...)`. DuckDB v1.5 emits COMPARE_NOT_IN;
// v2.0 normalizes it to OPERATOR_NOT around COMPARE_IN. children[0] is the
// column, children[1..] are the constants. We require every constant to be
// bindable so the predicate ships through the input XSQLDA path (strings
// always parametrise, mixed-type lists end up residual).
static bool TryExtractNotIn(Expression &expr,
                             idx_t &out_col,
                             duckdb::vector<Value> &out_values) {
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR) return false;
#ifdef FIREBIRD_DUCKDB_V2
    auto *op = &expr.Cast<BoundOperatorExpression>();
    if (op->GetExpressionType() == ExpressionType::OPERATOR_NOT) {
        if (op->GetChildren().size() != 1) return false;
        auto &inner = *op->GetChildren()[0];
        if (inner.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR) return false;
        op = &inner.Cast<BoundOperatorExpression>();
        if (op->GetExpressionType() != ExpressionType::COMPARE_IN) return false;
    } else if (op->GetExpressionType() != ExpressionType::COMPARE_NOT_IN) {
        return false;
    }
    if (op->GetChildren().size() < 2) return false;
    if (op->GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) return false;

    out_values.clear();
    for (size_t i = 1; i < op->GetChildren().size(); ++i) {
        auto &child = *op->GetChildren()[i];
        if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) return false;
        const auto &v = child.Cast<BoundConstantExpression>().GetValue();
        if (v.IsNull()) return false;                          // NULL in IN-list is squirrelly
        if (!ExprValueBindable(v.type())) return false;
        out_values.push_back(v);
    }
    out_col = op->GetChildren()[0]->Cast<BoundColumnRefExpression>().Binding().column_index;
#else
    auto &op = expr.Cast<BoundOperatorExpression>();
    if (op.GetExpressionType() != ExpressionType::COMPARE_NOT_IN) return false;
    if (op.children.size() < 2) return false;
    if (op.children[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) return false;

    out_values.clear();
    for (size_t i = 1; i < op.children.size(); ++i) {
        auto &child = *op.children[i];
        if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) return false;
        const auto &v = child.Cast<BoundConstantExpression>().value;
        if (v.IsNull()) return false;                          // NULL in IN-list is squirrelly
        if (!ExprValueBindable(v.type())) return false;
        out_values.push_back(v);
    }
    out_col = op.children[0]->Cast<BoundColumnRefExpression>().binding.column_index;
#endif
    return true;
}

// Detects `NOT bool_col` — boolean negation of a column reference. Used
// to push `WHERE NOT ACTIVE` and friends as `NOT (...)` to Firebird.
// Anything more complex than a bare column reference stays residual so
// we don't have to reason about precedence / nullability flipping.
static bool TryExtractNotBoolColumn(Expression &expr, idx_t &out_col) {
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR) return false;
    auto &op = expr.Cast<BoundOperatorExpression>();
    if (op.GetExpressionType() != ExpressionType::OPERATOR_NOT) return false;
#ifdef FIREBIRD_DUCKDB_V2
    if (op.GetChildren().size() != 1) return false;
    auto &inner = *op.GetChildren()[0];
    if (inner.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) return false;
    if (inner.GetReturnType().id() != LogicalTypeId::BOOLEAN) return false;
    out_col = inner.Cast<BoundColumnRefExpression>().Binding().column_index;
#else
    if (op.children.size() != 1) return false;
    auto &inner = *op.children[0];
    if (inner.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) return false;
    if (inner.return_type.id() != LogicalTypeId::BOOLEAN) return false;
    out_col = inner.Cast<BoundColumnRefExpression>().binding.column_index;
#endif
    return true;
}

// Whitelist hook called by DuckDB's planner *before* it commits a
// TableFilterSet entry to pushdown. Returning false makes DuckDB add a
// FILTER operator on top of the scan AND drop the filter from the set
// we hand to the builder — exactly the behaviour we need for NONE text
// columns whose bytes have to be transcoded client-side before any
// UTF-8 literal can match them.
static bool FirebirdScanSupportsPushdownType(const FunctionData &bind_data,
                                             idx_t col_idx) {
    auto &bind = bind_data.Cast<FirebirdBindData>();
    if (col_idx >= bind.column_descs.size()) return true;
    const auto &desc = bind.column_descs[col_idx];
    if (bind.none_encoding == NoneEncoding::STRICT) return true;
    if (desc.character_set_id != 0) return true;
    // NONE CHAR / VARCHAR: Build() pushes what is ASCII and leaves the rest
    // to the scan.
    if (FirebirdNoneAsciiPushable(desc, bind.none_encoding)) return true;
    const bool is_text_or_text_blob =
        desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING ||
        (desc.sqltype == SQL_BLOB && desc.sqlsubtype == 1);
    return !is_text_or_text_blob;
}

// ---------------------------------------------------------------------------
//  G2 — `none_pushdown`: opt-in pushdown of `=` / IN on CHARACTER SET NONE
//  CHAR/VARCHAR columns under WIN1252 / ISO-8859-1 transcoding.
// ---------------------------------------------------------------------------
//
// Firebird stores NONE text as raw bytes and compares those bytes
// byte-by-byte (binary collation). DuckDB literals are UTF-8, so a plain
// bind or inline UTF-8 literal cannot match, say, Windows-1252 stored bytes
// ('São Paulo' is `53 E3 6F ...` on disk vs `53 C3 A3 6F ...` in UTF-8).
// The fix is simple and lossless for encodable text: re-encode each UTF-8
// filter literal into the *target storage encoding's bytes* and inline
// those bytes in the remote SQL literal. The server then compares the
// stored bytes with the literal bytes directly.
//
// Scope (deliberate):
//   * `=` and `IN (constants)` only. Ranges (`<`, `<=`, `>`, `>=`) are NOT
//     pushed: byte order in a single-byte encoding does not always agree
//     with Unicode code-point order (the CP1252 0x80–0x9F hole), so a
//     transcoded range predicate could match a different row set than
//     DuckDB's code-point semantics. NOT IN / LIKE keep the existing
//     NONE_CHARSET gating.
//   * CHAR / VARCHAR only (SQL_TEXT / SQL_VARYING). Firebird cannot compare
//     BLOB values with `=` / IN at all, so NONE text BLOBs never take this
//     path.
//   * WIN1252 and ISO_8859_1 modes only. STRICT already pushes valid UTF-8
//     through the TableFilter path; BLOB columns are DuckDB BLOBs whose
//     filters never reach the text matcher below.
//
// Fallback: any literal that cannot be represented in the target encoding
// (e.g. '€' under ISO-8859-1, Cyrillic under WIN1252) leaves the filter in
// DuckDB — the planner re-applies it above the scan — and records the
// stable NONE_CHARSET reason so telemetry and the firebird_unpushed_mode
// guard stay truthful.

// Windows-1252 maps the 0x80–0x9F range to a fixed set of Unicode
// codepoints (the "CP1252 hole"). Five byte slots are unallocated; bytes
// stored there have no round-trippable Unicode value and make literals
// containing them unencodable.
struct Win1252Special {
    uint8_t  byte;
    uint32_t codepoint;
};

static constexpr Win1252Special kWin1252Special[] = {
    {0x80, 0x20AC}, // EURO SIGN
    {0x82, 0x201A}, // SINGLE LOW-9 QUOTATION MARK
    {0x83, 0x0192}, // LATIN SMALL LETTER F WITH HOOK
    {0x84, 0x201E}, // DOUBLE LOW-9 QUOTATION MARK
    {0x85, 0x2026}, // HORIZONTAL ELLIPSIS
    {0x86, 0x2020}, // DAGGER
    {0x87, 0x2021}, // DOUBLE DAGGER
    {0x88, 0x02C6}, // MODIFIER LETTER CIRCUMFLEX ACCENT
    {0x89, 0x2030}, // PER MILLE SIGN
    {0x8A, 0x0160}, // LATIN CAPITAL LETTER S WITH CARON
    {0x8B, 0x2039}, // SINGLE LEFT-POINTING ANGLE QUOTATION MARK
    {0x8C, 0x0152}, // LATIN CAPITAL LIGATURE OE
    {0x8E, 0x017D}, // LATIN CAPITAL LETTER Z WITH CARON
    {0x91, 0x2018}, // LEFT SINGLE QUOTATION MARK
    {0x92, 0x2019}, // RIGHT SINGLE QUOTATION MARK
    {0x93, 0x201C}, // LEFT DOUBLE QUOTATION MARK
    {0x94, 0x201D}, // RIGHT DOUBLE QUOTATION MARK
    {0x95, 0x2022}, // BULLET
    {0x96, 0x2013}, // EN DASH
    {0x97, 0x2014}, // EM DASH
    {0x98, 0x02DC}, // SMALL TILDE
    {0x99, 0x2122}, // TRADE MARK SIGN
    {0x9A, 0x0161}, // LATIN SMALL LETTER S WITH CARON
    {0x9B, 0x203A}, // SINGLE RIGHT-POINTING ANGLE QUOTATION MARK
    {0x9C, 0x0153}, // LATIN SMALL LIGATURE OE
    {0x9E, 0x017E}, // LATIN SMALL LETTER Z WITH CARON
    {0x9F, 0x0178}, // LATIN CAPITAL LETTER Y WITH DIAERESIS
};

// Decodes one strict UTF-8 sequence starting at `pos`. On success advances
// `pos` and returns the codepoint; on any malformed input (bad lead byte,
// truncated sequence, bad continuation, overlong form, surrogate, or
// out-of-range codepoint) returns 0xFFFFFFFF and leaves `pos` untouched.
// DuckDB VARCHAR values are valid UTF-8, but this stays defensive: an
// unparseable literal must fall back to residual, never crash or emit
// garbage bytes.
static bool DecodeUtf8Codepoint(const std::string &s, size_t &pos,
                                uint32_t &out_cp) {
    const auto byte_at = [&](size_t i) -> uint32_t {
        return static_cast<uint8_t>(s[i]);
    };
    const uint32_t lead = byte_at(pos);
    size_t len;
    uint32_t cp;
    if (lead < 0x80) {
        out_cp = lead;
        pos += 1;
        return true;
    } else if ((lead & 0xE0) == 0xC0) {
        len = 2;
        cp  = lead & 0x1F;
    } else if ((lead & 0xF0) == 0xE0) {
        len = 3;
        cp  = lead & 0x0F;
    } else if ((lead & 0xF8) == 0xF0) {
        len = 4;
        cp  = lead & 0x07;
    } else {
        return false;
    }
    if (pos + len > s.size()) return false;
    for (size_t i = 1; i < len; ++i) {
        const uint32_t cont = byte_at(pos + i);
        if ((cont & 0xC0) != 0x80) return false;
        cp = (cp << 6) | (cont & 0x3F);
    }
    // Reject overlong forms, surrogates, and out-of-range codepoints.
    static constexpr uint32_t kMinCp[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < kMinCp[len] || cp > 0x10FFFF) return false;
    if (cp >= 0xD800 && cp <= 0xDFFF) return false;
    out_cp = cp;
    pos += len;
    return true;
}

// Re-encodes a UTF-8 DuckDB literal into the raw bytes of the target NONE
// transcoding. Returns false when any codepoint has no representation
// (the caller then leaves the filter residual with reason NONE_CHARSET).
static bool TryEncodeNoneLiteral(const std::string &utf8, NoneEncoding mode,
                                 std::string &out_bytes) {
    out_bytes.clear();
    out_bytes.reserve(utf8.size());
    size_t pos = 0;
    while (pos < utf8.size()) {
        uint32_t cp;
        if (!DecodeUtf8Codepoint(utf8, pos, cp)) return false;
        uint8_t out;
        if (mode == NoneEncoding::ISO_8859_1) {
            // Latin-1: every codepoint <= 0xFF is the identical byte
            // (including the C1 control range); nothing above encodes.
            if (cp > 0xFF) return false;
            out = static_cast<uint8_t>(cp);
        } else { // WIN1252
            if (cp < 0x80 || (cp >= 0xA0 && cp <= 0xFF)) {
                out = static_cast<uint8_t>(cp);
            } else {
                bool found = false;
                for (const auto &sp : kWin1252Special) {
                    if (sp.codepoint == cp) {
                        out   = sp.byte;
                        found = true;
                        break;
                    }
                }
                if (!found) return false;
            }
        }
        out_bytes.push_back(static_cast<char>(out));
    }
    return true;
}

bool FirebirdEncodeNoneText(const std::string &utf8, NoneEncoding mode,
                            std::string &out_bytes) {
    return TryEncodeNoneLiteral(utf8, mode, out_bytes);
}

// True when `none_pushdown` opt-in applies for this bind: the caller asked
// for it and the transcoding target is one of the single-byte encodings
// where byte-wise comparison is lossless. STRICT needs no help (its filters
// already push as UTF-8); BLOB columns are not text to DuckDB.
static bool NonePushdownActive(const FirebirdBindData &bind) {
    if (!bind.none_pushdown) return false;
    return bind.none_encoding == NoneEncoding::WIN1252 ||
           bind.none_encoding == NoneEncoding::ISO_8859_1;
}

// Firebird charset introducer for the transcoding target. REQUIRED for the
// inline-literal trick: without an introducer, a DSQL string literal is
// taken to be in the *connection* charset (UTF8) and isc_dsql_prepare
// rejects non-UTF-8 bytes with "Malformed string" (verified live). The
// introducer declares the literal's bytes as WIN1252 / ISO8859_1, skipping
// connection-charset validation; since the column side is NONE, Firebird
// then compares byte-by-byte with no transliteration.
static const char *NonePushdownIntroducer(NoneEncoding mode) {
    return mode == NoneEncoding::ISO_8859_1 ? "_ISO8859_1 " : "_WIN1252 ";
}

// True when the column is a NONE *CHAR/VARCHAR* — the only shape the
// G2 `=` / IN pushdown may target. Text BLOBs are excluded: Firebird does
// not support `=` / IN comparisons on BLOB values, so an inlined predicate
// would fail at prepare time on the server.
static bool IsNoneCharVarcharColumn(const FirebirdColumnDesc &desc) {
    return desc.character_set_id == 0 &&
           (desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING);
}

// Detects `col = 'literal'` (or the flipped `'literal' = col`). DuckDB
// binds simple comparisons as comparison expressions of type COMPARE_EQUAL.
// Returns the projected column index and the constant's string value.
// Only VARCHAR constants participate: those are the ones a NONE text
// column can be compared with under DuckDB's schema for this column.
// (v2.0: comparison expressions are function expressions; the
// BoundComparisonExpression facade exposes left/right. v1.5 has a proper
// BoundComparisonExpression node with public left/right members.)
static bool IsTextComparisonType(ExpressionType t, bool equality_only) {
    if (t == ExpressionType::COMPARE_EQUAL) return true;
    if (equality_only) return false;
    return t == ExpressionType::COMPARE_NOTEQUAL || t == ExpressionType::COMPARE_LESSTHAN ||
           t == ExpressionType::COMPARE_GREATERTHAN || t == ExpressionType::COMPARE_LESSTHANOREQUALTO ||
           t == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
}

// Also `col <op> 'x'` for the other comparisons when `equality_only` is false;
// `out_type` is then the operator as if the column were on the left.
static bool TryExtractEquality(Expression &expr, idx_t &out_col,
                               std::string &out_value, bool equality_only = true,
                               ExpressionType *out_type = nullptr) {
    ExpressionType cmp_type = ExpressionType::INVALID;
    bool flipped = false;
#ifdef FIREBIRD_DUCKDB_V2
    if (!BoundComparisonExpression::IsComparison(expr)) {
        return false;
    }
    cmp_type = expr.GetExpressionType();
    if (!IsTextComparisonType(cmp_type, equality_only)) return false;
    auto &cmp = expr.Cast<BoundFunctionExpression>();
    auto &lhs = BoundComparisonExpression::Left(cmp);
    auto &rhs = BoundComparisonExpression::Right(cmp);
    const BoundColumnRefExpression *colref = nullptr;
    const BoundConstantExpression *conref = nullptr;
    if (lhs.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
        rhs.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
        colref = &lhs.Cast<BoundColumnRefExpression>();
        conref = &rhs.Cast<BoundConstantExpression>();
    } else if (rhs.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
               lhs.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
        colref = &rhs.Cast<BoundColumnRefExpression>();
        conref = &lhs.Cast<BoundConstantExpression>();
        flipped = true;
    }
    if (!colref || !conref) return false;
    const auto &v = conref->GetValue();
    if (v.IsNull()) return false;
    if (v.type().id() != LogicalTypeId::VARCHAR) return false;
    out_col   = colref->Binding().column_index;
#else
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_COMPARISON) {
        return false;
    }
    auto &cmp = expr.Cast<BoundComparisonExpression>();
    cmp_type = cmp.GetExpressionType();
    if (!IsTextComparisonType(cmp_type, equality_only)) return false;
    auto &lhs = *cmp.left;
    auto &rhs = *cmp.right;
    auto *colref = dynamic_cast<BoundColumnRefExpression *>(&lhs);
    auto *conref = dynamic_cast<BoundConstantExpression *>(&rhs);
    if (!colref) {
        // Flipped literal = col.
        colref = dynamic_cast<BoundColumnRefExpression *>(&rhs);
        conref = dynamic_cast<BoundConstantExpression *>(&lhs);
        flipped = true;
    }
    if (!colref || !conref) return false;
    const auto &v = conref->value;
    if (v.IsNull()) return false;
    if (v.type().id() != LogicalTypeId::VARCHAR) return false;
    out_col   = colref->binding.column_index;
#endif
    out_value = v.GetValue<std::string>();
    if (out_type) *out_type = flipped ? FlipComparisonExpression(cmp_type) : cmp_type;
    return true;
}

// Detects `col IN ('a', 'b', ...)`. DuckDB emits this as a
// BoundOperatorExpression with type COMPARE_IN; children[0] is the column,
// children[1..] are the constants. Only non-NULL VARCHAR constants
// participate; anything else stays with DuckDB.
static bool TryExtractInList(Expression &expr, idx_t &out_col,
                             duckdb::vector<std::string> &out_values,
                             bool skip_nulls = false) {
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR) {
        return false;
    }
    auto &op = expr.Cast<BoundOperatorExpression>();
    if (op.GetExpressionType() != ExpressionType::COMPARE_IN) return false;
#ifdef FIREBIRD_DUCKDB_V2
    if (op.GetChildren().size() < 2) return false;
    if (op.GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
        return false;
    }
    out_values.clear();
    for (size_t i = 1; i < op.GetChildren().size(); ++i) {
        auto &child = *op.GetChildren()[i];
        if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
            return false;
        }
        const auto &v = child.Cast<BoundConstantExpression>().GetValue();
        if (v.IsNull()) {
            if (!skip_nulls) return false;
            continue;
        }
        if (v.type().id() != LogicalTypeId::VARCHAR) return false;
        out_values.push_back(v.GetValue<std::string>());
    }
    out_col = op.GetChildren()[0]->Cast<BoundColumnRefExpression>()
                  .Binding().column_index;
#else
    if (op.children.size() < 2) return false;
    if (op.children[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
        return false;
    }
    out_values.clear();
    for (size_t i = 1; i < op.children.size(); ++i) {
        auto &child = *op.children[i];
        if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
            return false;
        }
        const auto &v = child.Cast<BoundConstantExpression>().value;
        if (v.IsNull()) {
            if (!skip_nulls) return false;
            continue;
        }
        if (v.type().id() != LogicalTypeId::VARCHAR) return false;
        out_values.push_back(v.GetValue<std::string>());
    }
    out_col = op.children[0]->Cast<BoundColumnRefExpression>()
                  .binding.column_index;
#endif
    return true;
}

// Detects `col IN ('a', 'b', ...)` and the same condition written as
// `col = 'a' OR col = 'b' ...`. A NULL in the list is skipped: in a WHERE,
// `col = NULL` never keeps a row.
static bool TryExtractTextList(Expression &expr, idx_t &out_col,
                               duckdb::vector<std::string> &out_values) {
    if (TryExtractInList(expr, out_col, out_values, true)) return !out_values.empty();
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION ||
        expr.GetExpressionType() != ExpressionType::CONJUNCTION_OR) {
        return false;
    }
#ifdef FIREBIRD_DUCKDB_V2
    const auto &children = expr.Cast<BoundConjunctionExpression>().GetChildren();
#else
    const auto &children = expr.Cast<BoundConjunctionExpression>().children;
#endif
    out_values.clear();
    for (auto &child : children) {
        if (child->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
#ifdef FIREBIRD_DUCKDB_V2
            const auto &v = child->Cast<BoundConstantExpression>().GetValue();
#else
            const auto &v = child->Cast<BoundConstantExpression>().value;
#endif
            if (!v.IsNull()) return false;
            continue;
        }
        idx_t col = 0;
        std::string value;
        duckdb::vector<std::string> values;
        if (TryExtractEquality(*child, col, value)) {
            values.push_back(std::move(value));
        } else if (!TryExtractTextList(*child, col, values)) {
            return false;
        }
        if (!out_values.empty() && col != out_col) return false;
        out_col = col;
        for (auto &v : values) out_values.push_back(std::move(v));
    }
    return !out_values.empty();
}

// How a text column's charset takes a value.
enum class CharsetFit {
    TAKES,
    LACKS_CHARACTER,  // no row holds it, and Firebird refuses it
    UNKNOWN,          // we have no table for this charset
};

static CharsetFit FitCharset(int16_t charset_id, const std::string &value) {
    std::string bytes;
    switch (charset_id) {
    case 0: case 1: case 2: case 3: case 4:  // NONE, OCTETS, ASCII, UNICODE_FSS, UTF8
        return CharsetFit::TAKES;
    case 21:
        return TryEncodeNoneLiteral(value, NoneEncoding::ISO_8859_1, bytes) ? CharsetFit::TAKES
                                                                            : CharsetFit::LACKS_CHARACTER;
    case 53:
        return TryEncodeNoneLiteral(value, NoneEncoding::WIN1252, bytes) ? CharsetFit::TAKES
                                                                         : CharsetFit::LACKS_CHARACTER;
    default:
        for (const char c : value) {
            if (static_cast<unsigned char>(c) >= 0x80) return CharsetFit::UNKNOWN;
        }
        return CharsetFit::TAKES;
    }
}

static void FirebirdScanPushdownComplexFilter(
    ClientContext & /*ctx*/, LogicalGet &get, FunctionData *bind_data_p,
    vector<unique_ptr<Expression>> &filters) {

    if (!bind_data_p) return;
    auto &bind = bind_data_p->Cast<FirebirdBindData>();

    // `column_index` in BoundColumnRefExpression is an index into the
    // scan's projected columns (i.e. into LogicalGet::GetColumnIds()),
    // not into bind.column_names. Resolve through GetColumnIds() to find
    // the original column index.
    const auto &col_ids = get.GetColumnIds();

    // Helper: resolve a projected column index from a BoundColumnRef onto
    // the source column index in bind.column_names, returning -1 sentinel
    // (cast to idx_t) when the binding is the virtual row-id or out of
    // range. Returns true on success.
    auto resolve_src_col = [&](idx_t projected_col, idx_t &out) -> bool {
        if (projected_col >= col_ids.size()) return false;
        auto src = col_ids[projected_col].GetPrimaryIndex();
        if (src == COLUMN_IDENTIFIER_ROW_ID || src >= bind.column_names.size())
            return false;
        out = src;
        return true;
    };

    // Helper: NONE-text columns under non-strict transcoding never push.
    auto is_none_text_gated = [&](idx_t src_col_idx) -> bool {
        if (src_col_idx >= bind.column_descs.size()) return false;
        const auto &desc = bind.column_descs[src_col_idx];
        if (bind.none_encoding == NoneEncoding::STRICT) return false;
        if (desc.character_set_id != 0) return false;
        return desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING ||
               (desc.sqltype == SQL_BLOB && desc.sqlsubtype == 1);
    };

    // A NONE text column takes ASCII text like any other: its bytes are the
    // same in every none_encoding, and Firebird decides (byte order, PAD
    // SPACE). Other text on it stays gated.
    auto none_takes_ascii = [&](idx_t src_col_idx, const duckdb::vector<std::string> &texts) -> bool {
        if (src_col_idx >= bind.column_descs.size()) return false;
        if (!FirebirdNoneAsciiPushable(bind.column_descs[src_col_idx], bind.none_encoding)) return false;
        for (const auto &t : texts) {
            for (const char c : t) {
                if (static_cast<unsigned char>(c) >= 0x80) return false;
            }
        }
        return true;
    };
    auto none_gated_for_values = [&](idx_t src_col_idx, const duckdb::vector<Value> &values) -> bool {
        if (!is_none_text_gated(src_col_idx)) return false;
        duckdb::vector<std::string> texts;
        for (const auto &v : values) {
            if (v.IsNull()) continue;
            if (v.type().id() != LogicalTypeId::VARCHAR) return true;
            texts.push_back(StringValue::Get(v));
        }
        return !none_takes_ascii(src_col_idx, texts);
    };

    // Helper: DECFLOAT(16/34) is exposed to DuckDB as VARCHAR and projected
    // as CAST(col AS VARCHAR(64)). A pushed complex filter must compare
    // against the SAME expression — otherwise Firebird would compare
    // numerically while DuckDB believes the column is text. Since lifted
    // complex predicates are NOT re-checked by DuckDB, the column reference
    // here must mirror the projection's cast.
    auto is_decfloat = [&](idx_t src_col_idx) -> bool {
        if (src_col_idx >= bind.column_descs.size()) return false;
        const auto &desc = bind.column_descs[src_col_idx];
        return desc.sqltype == SQL_DEC16 || desc.sqltype == SQL_DEC34;
    };
    // Column SQL expression for a complex-filter predicate: the casted form
    // for DECFLOAT, the plain quoted identifier otherwise.
    auto col_expr = [&](idx_t src_col_idx) -> std::string {
        if (is_decfloat(src_col_idx)) {
            return "CAST(" + QuoteIdent(bind.column_names[src_col_idx]) +
                   " AS VARCHAR(64))";
        }
        return QuoteIdent(bind.column_names[src_col_idx]);
    };

    // Records why a filter stays in DuckDB. DuckDB can call this hook twice for
    // one scan and passes the filters it kept both times, so each filter is
    // recorded once.
    auto gate = [&](const char *reason, const Expression &filter) {
        if (bind.gated_complex_seen.insert(std::string(reason) + '\x1f' + filter.ToString()).second) {
            bind.gated_complex_reasons.push_back(reason);
        }
    };
    // A NOT IN pushed in part stays in `filters` for DuckDB: the second call
    // must not push it again.
    auto not_in_key = [](const Expression &filter) { return "NOT IN\x1f" + filter.ToString(); };

    // An IN list is taken over only when the statement has room for it and the
    // NOT IN lists. DuckDB can call this twice for one scan (the second time
    // with the filters above a CTE), so some may be pushed already.
    size_t not_in_params = 0;
    for (const auto &ep : bind.extra_predicates) {
        if (ep.param_bytes == 0) not_in_params += ep.params.size();
    }
    for (auto &filter : filters) {
        idx_t projected_col = 0;
        duckdb::vector<Value> values;
        idx_t src = 0;
        if (!TryExtractNotIn(*filter, projected_col, values) || !resolve_src_col(projected_col, src) ||
            none_gated_for_values(src, values) || bind.gated_complex_seen.count(not_in_key(*filter))) {
            continue;
        }
        // See below: a long list of numbers is left to DuckDB.
        if (values[0].type().id() == LogicalTypeId::VARCHAR || not_in_params + values.size() <= FIREBIRD_MAX_PARAMS) {
            not_in_params += values.size();
        }
    }

    // Parameters of the ORs taken over in this call, and whether `n` more fit
    // in the statement beside every list already taken over.
    size_t or_params = 0;
    auto or_room = [&](size_t n) -> bool {
        size_t total = not_in_params + or_params + n;
        for (const auto &other : bind.extra_predicates) {
            if (other.param_bytes != 0) total += other.params.size();
        }
        return total <= FIREBIRD_MAX_PARAMS;
    };

    auto it = filters.begin();
    while (it != filters.end()) {
        // --- LIKE 'prefix%' ----------------------------------------------
        {
            idx_t projected_col = 0;
            std::string pattern;
            if (TryExtractLikePrefix(**it, projected_col, pattern)) {
                idx_t src;
                if (!resolve_src_col(projected_col, src)) { ++it; continue; }
                if (is_none_text_gated(src)) {
                    // NONE-text gating: the LIKE can't be pushed because a
                    // UTF-8 pattern won't match raw CP1252/Latin-1 bytes
                    // server-side. DuckDB still applies it post-transcode;
                    // record the reason so the pushdown report isn't blind
                    // to the gate. See Phase 4 #3.
                    gate("NONE_CHARSET", **it);
                    ++it;
                    continue;
                }
                FirebirdBindData::ExtraPredicate ep;
                ep.sql = col_expr(src) +
                         " LIKE " + SqlLiteral(pattern) +
                         " ESCAPE '\\'";
                bind.extra_predicates.push_back(std::move(ep));
                it = filters.erase(it);
                continue;
            }
        }

        // --- text_col IN ('a', 'b', ...) -----------------------------------
        // The planner would offer this list to the scan as an optional filter
        // and check it again itself, byte by byte. That drops the rows only
        // Firebird finds equal: a case-insensitive collation, trailing
        // spaces. `=` and NOT IN follow the column's collation, so IN does
        // too: Firebird alone decides.
        {
            idx_t projected_col = 0;
            idx_t src = 0;
            duckdb::vector<std::string> values;
            const bool is_text_list = TryExtractTextList(**it, projected_col, values) &&
                                      resolve_src_col(projected_col, src) && src < bind.column_descs.size();
            if (is_text_list && (!is_none_text_gated(src) || none_takes_ascii(src, values))) {
                const auto &desc = bind.column_descs[src];
                // A statement takes 32767 parameters, and Firebird 3 failed with
                // 12 MB of them. These limits stay well below that. They are for
                // all lists the scan takes over; the others are left to DuckDB.
                static constexpr size_t kMaxValues = 15000;
                static constexpr size_t kMaxBytes = 4000000;
                const size_t value_bytes = 4 * static_cast<size_t>(desc.char_length > 0 ? desc.char_length : desc.sqllen);
                size_t total_values = values.size();
                size_t total_bytes = values.size() * value_bytes;
                for (const auto &other : bind.extra_predicates) {
                    if (other.param_bytes == 0) continue;  // not an IN list
                    total_values += other.params.size();
                    total_bytes += other.param_bytes;
                }
                if ((desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING) &&
                    total_values <= kMaxValues && total_bytes <= kMaxBytes &&
                    total_values + not_in_params + or_params <= FIREBIRD_MAX_PARAMS) {
                    FirebirdBindData::ExtraPredicate ep;
                    bool push = true;
                    for (auto &value : values) {
                        const auto fit = FitCharset(desc.character_set_id, value);
                        if (fit == CharsetFit::UNKNOWN) {
                            push = false;
                            break;
                        }
                        // Values the column can't hold equal no row. (A
                        // UNICODE_FSS column can hold more than its length.)
                        Value param(value);
                        if (fit == CharsetFit::LACKS_CHARACTER) continue;
                        if (!FirebirdColumnTakes(&desc, param)) {
                            if (desc.character_set_id != 3) continue;
                            push = false;
                            break;
                        }
                        if (ep.params.size() % FIREBIRD_VALUES_PER_IN == 0) {
                            if (!ep.params.empty()) ep.sql += ") OR ";
                            ep.sql += col_expr(src) + " IN (?";
                        } else {
                            ep.sql += ", ?";
                        }
                        ep.params.push_back(std::move(param));
                    }
                    if (push) {
                        ep.sql += ep.params.empty() ? "1=0" : ")";
                        ep.param_bytes = ep.params.size() * value_bytes;
                        bind.extra_predicates.push_back(std::move(ep));
                        it = filters.erase(it);
                        continue;
                    }
                }
                // Left to DuckDB, which compares byte by byte: rows equal only
                // by the collation or by trailing spaces can be missing.
                // Unless none_pushdown takes the list over just below.
                bool g2_takes = false;
                idx_t g2_col = 0;
                duckdb::vector<std::string> g2_values;
                if (NonePushdownActive(bind) && IsNoneCharVarcharColumn(desc) &&
                    TryExtractInList(**it, g2_col, g2_values)) {
                    g2_takes = true;
                    for (const auto &v : g2_values) {
                        std::string bytes;
                        if (!TryEncodeNoneLiteral(v, bind.none_encoding, bytes)) g2_takes = false;
                    }
                }
                if (!g2_takes && (desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING)) {
                    gate("TEXT_IN_BYTEWISE", **it);
                }
            } else if (is_text_list && IsNoneCharVarcharColumn(bind.column_descs[src])) {
                // Non-ASCII text on a NONE column. A list with a NULL never
                // reaches the scan as a filter, so nothing else reports it;
                // the others are reported there.
                idx_t unused_col = 0;
                duckdb::vector<std::string> unused_values;
                bool has_null = false;
                if ((*it)->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
#ifdef FIREBIRD_DUCKDB_V2
                    for (auto &child : (*it)->Cast<BoundConjunctionExpression>().GetChildren()) {
#else
                    for (auto &child : (*it)->Cast<BoundConjunctionExpression>().children) {
#endif
                        if (child->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) has_null = true;
                    }
                } else {
                    has_null = !TryExtractInList(**it, unused_col, unused_values);
                }
                if (has_null) {
                    gate("NONE_CHARSET", **it);
                }
            }
        }

        // --- text_col = 'a' OR text_col > 'b' ... ---------------------------
        // The planner would push an OR of comparisons as an optional filter and
        // check it again byte by byte, losing rows Firebird finds equal by
        // PAD SPACE or the collation. When every part can go to Firebird, the
        // scan takes the whole OR over. Otherwise it stays: Build() reports the
        // part it can't push.
        {
            auto &expr = **it;
            if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
                expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
#ifdef FIREBIRD_DUCKDB_V2
                const auto &children = expr.Cast<BoundConjunctionExpression>().GetChildren();
#else
                const auto &children = expr.Cast<BoundConjunctionExpression>().children;
#endif
                struct OrItem {
                    ExpressionType type;
                    std::string text;
                };
                duckdb::vector<OrItem> items;
                idx_t col = 0;
                bool ok = true;
                bool has_other_than_equal = false;
                for (auto &child : children) {
                    // A constant NULL arm never keeps a row in WHERE.
                    if (child->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
#ifdef FIREBIRD_DUCKDB_V2
                        const bool null_arm = child->Cast<BoundConstantExpression>().GetValue().IsNull();
#else
                        const bool null_arm = child->Cast<BoundConstantExpression>().value.IsNull();
#endif
                        if (null_arm) continue;
                    }
                    idx_t c = 0;
                    std::string v;
                    ExpressionType t = ExpressionType::INVALID;
                    if (!TryExtractEquality(*child, c, v, false, &t) || (!items.empty() && c != col)) {
                        ok = false;
                        break;
                    }
                    col = c;
                    if (t != ExpressionType::COMPARE_EQUAL) has_other_than_equal = true;
                    items.push_back({t, std::move(v)});
                }
                idx_t src = 0;
                if (ok && has_other_than_equal && resolve_src_col(col, src) && src < bind.column_descs.size()) {
                    const auto &desc = bind.column_descs[src];
                    duckdb::vector<std::string> texts;
                    for (const auto &item : items) texts.push_back(item.text);
                    if ((desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING) &&
                        (!is_none_text_gated(src) || none_takes_ascii(src, texts))) {
                        FirebirdBindData::ExtraPredicate ep;
                        bool report = false;  // declined here, so Build() won't see why
                        for (const auto &item : items) {
                            Value param(item.text);
                            std::string sql;
                            if (FitCharset(desc.character_set_id, item.text) != CharsetFit::TAKES) {
                                ok = false;
                                report = true;
                                break;
                            }
                            if (!FirebirdTranslateTextComparison(desc, col_expr(src), item.type, param, sql)) {
                                ok = false;
                                break;
                            }
                            if (!ep.sql.empty()) ep.sql += " OR ";
                            ep.sql += "(" + sql + ")";
                            ep.params.push_back(std::move(param));
                        }
                        if (ok && or_room(ep.params.size())) {
                            ok = true;
                        } else if (ok) {
                            ok = false;
                            report = true;
                        }
                        if (report) gate("UNSUPPORTED_OP", expr);
                        if (ok) {
                            ep.sql = "(" + ep.sql + ")";
                            or_params += ep.params.size();
                            bind.extra_predicates.push_back(std::move(ep));
                            it = filters.erase(it);
                            continue;
                        }
                    }
                }
            }
        }

        // --- G2 opt-in: col = 'lit' / col IN ('a','b',...) ----------------
        // CHARACTER SET NONE CHAR/VARCHAR under WIN1252 / ISO-8859-1
        // transcoding: re-encode each UTF-8 literal to the storage bytes
        // and inline it (Firebird compares NONE columns byte-wise, so this
        // is lossless for encodable literals). Unencodable literals stay in
        // DuckDB and record NONE_CHARSET. Without the opt-in, or for every
        // non-equality shape, the pre-existing behaviour is untouched.
        {
            idx_t projected_col = 0;
            std::string eq_value;
            duckdb::vector<std::string> in_values;
            const bool is_in   = TryExtractInList(**it, projected_col, in_values);
            const bool matched = is_in ||
                TryExtractEquality(**it, projected_col, eq_value);
            if (matched) {
                idx_t src;
                if (!resolve_src_col(projected_col, src)) {
                    ++it;
                    continue;
                }
                if (!NonePushdownActive(bind)) {
                    // Opt-in absent: exact pre-G2 behaviour — simple
                    // comparisons / IN on a NONE text column flow on to
                    // the TableFilter path, get gated by
                    // supports_pushdown_type, and are re-applied by DuckDB
                    // above the scan (invisible to telemetry).
                    ++it;
                    continue;
                }
                if (src >= bind.column_descs.size()) {
                    ++it;
                    continue;
                }
                const auto &desc = bind.column_descs[src];
                if (!IsNoneCharVarcharColumn(desc)) {
                    if (is_none_text_gated(src)) {
                        // NONE text BLOB with the opt-in on: Firebird
                        // cannot evaluate `=` / IN on BLOB values, so this
                        // can never push. Record the stable gate reason —
                        // the filter stays in DuckDB (re-applied above).
                        gate("NONE_CHARSET", **it);
                    }
                    ++it;
                    continue;
                }
                // Transcode every literal; one failure pushes nothing and
                // leaves the whole filter with DuckDB.
                duckdb::vector<std::string> encoded;
                encoded.reserve(is_in ? in_values.size() : 1);
                bool all_encoded = true;
                if (is_in) {
                    for (const auto &v : in_values) {
                        std::string bytes;
                        if (!TryEncodeNoneLiteral(v, bind.none_encoding, bytes)) {
                            all_encoded = false;
                            break;
                        }
                        encoded.push_back(std::move(bytes));
                    }
                } else {
                    std::string bytes;
                    all_encoded =
                        TryEncodeNoneLiteral(eq_value, bind.none_encoding, bytes);
                    if (all_encoded) encoded.push_back(std::move(bytes));
                }
                if (!all_encoded) {
                    // Conservative fallback: unencodable literal (e.g. '€'
                    // under ISO-8859-1, Cyrillic under WIN1252). Do NOT
                    // erase: the filter goes on to the scan, whose
                    // FirebirdQueryBuilder::Build() applies it after
                    // transcoding and records NONE_CHARSET (telemetry +
                    // firebird_unpushed_mode stay truthful).
                    ++it;
                    continue;
                }
                FirebirdBindData::ExtraPredicate ep;
                const char *introducer =
                    NonePushdownIntroducer(bind.none_encoding);
                if (is_in) {
                    std::string sql = col_expr(src) + " IN (";
                    for (size_t i = 0; i < encoded.size(); ++i) {
                        if (i) sql += i % FIREBIRD_VALUES_PER_IN ? std::string(", ") : ") OR " + col_expr(src) + " IN (";
                        // Doubles embedded single quotes; the payload is
                        // the re-encoded raw byte string, NOT UTF-8. The
                        // charset introducer keeps the server from
                        // validating it as connection-charset UTF-8, so
                        // the remote SQL intentionally carries those bytes.
                        sql += std::string(introducer) + SqlLiteral(encoded[i]);
                    }
                    sql += ")";
                    ep.sql = std::move(sql);
                } else {
                    ep.sql = col_expr(src) + " = " +
                             std::string(introducer) + SqlLiteral(encoded[0]);
                }
                bind.extra_predicates.push_back(std::move(ep));
                it = filters.erase(it);
                continue;
            }
        }

        // --- col NOT IN (?, ?, ...) --------------------------------------
        {
            idx_t projected_col = 0;
            duckdb::vector<Value> values;
            if (TryExtractNotIn(**it, projected_col, values)) {
                idx_t src;
                if (!resolve_src_col(projected_col, src)) { ++it; continue; }
                if (none_gated_for_values(src, values)) {
                    gate("NONE_CHARSET", **it);
                    ++it;
                    continue;
                }
                // A list that doesn't fit in the statement is left to DuckDB,
                // except text: DuckDB ignores the collation, so failing is
                // better than rows the list excludes.
                if (values[0].type().id() != LogicalTypeId::VARCHAR) {
                    size_t params = values.size();
                    for (const auto &ep : bind.extra_predicates) params += ep.params.size();
                    if (params > FIREBIRD_MAX_PARAMS) {
                        ++it;
                        continue;
                    }
                }
                // Firebird gets the values the column can hold. If others
                // are left out, DuckDB still checks the whole list.
                const std::string key = not_in_key(**it);
                if (bind.gated_complex_seen.count(key)) {
                    ++it;
                    continue;
                }
                const FirebirdColumnDesc *desc =
                    src < bind.column_descs.size() ? &bind.column_descs[src] : nullptr;
                FirebirdBindData::ExtraPredicate ep;
                std::string sql = col_expr(src) + " NOT IN (";
                for (auto &value : values) {
                    if (!FirebirdColumnTakes(desc, value)) continue;
                    if (!ep.params.empty()) {
                        sql += ep.params.size() % FIREBIRD_VALUES_PER_IN ? std::string(", ") : ") AND " + col_expr(src) + " NOT IN (";
                    }
                    sql += "?";
                    ep.params.push_back(value);
                }
                sql += ")";
                const bool all_pushed = ep.params.size() == values.size();
                if (!ep.params.empty()) {
                    ep.sql = std::move(sql);
                    bind.extra_predicates.push_back(std::move(ep));
                } else {
                    // No value fits the column: none equals a row, so the list
                    // keeps every row that is not NULL. DuckDB still checks it.
                    FirebirdBindData::ExtraPredicate not_null;
                    not_null.sql = col_expr(src) + " IS NOT NULL";
                    bind.extra_predicates.push_back(std::move(not_null));
                }
                if (all_pushed) {
                    it = filters.erase(it);
                } else {
                    bind.gated_complex_seen.insert(key);
                    ++it;
                }
                continue;
            }
        }

        // --- NOT bool_col -------------------------------------------------
        {
            idx_t projected_col = 0;
            if (TryExtractNotBoolColumn(**it, projected_col)) {
                idx_t src;
                if (!resolve_src_col(projected_col, src)) { ++it; continue; }
                // Defensive: a DECFLOAT column is VARCHAR to DuckDB and never
                // boolean, so this matcher should not fire for it — but never
                // emit `NOT <decfloat>` server-side; leave it to DuckDB.
                if (is_decfloat(src)) { ++it; continue; }
                FirebirdBindData::ExtraPredicate ep;
                ep.sql = "NOT " + QuoteIdent(bind.column_names[src]);
                bind.extra_predicates.push_back(std::move(ep));
                it = filters.erase(it);
                continue;
            }
        }

        ++it;
    }
}

// ---------------------------------------------------------------------------
//  Registration.
// ---------------------------------------------------------------------------
TableFunction GetFirebirdScanFunction() {
    // Named parameters: on v2.0 they are declared as KEYWORD_ONLY signature
    // parameters with NULL defaults (see GetFirebirdTablesFunction); the
    // bind skips NULL values so omitting one at the call site keeps the
    // v1.5 semantics. On v1.5 they live in the fn.named_parameters map.
    TableFunction fn("firebird_scan",
#ifdef FIREBIRD_DUCKDB_V2
                     FunctionSignature()
                         .AddPositionalOnly("connection_string", LogicalType::VARCHAR)
                         .AddPositionalOnly("table_name", LogicalType::VARCHAR)
                         .AddKeywordOnly("user", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("password", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("charset", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("role", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("dialect", LogicalType::INTEGER, Value(LogicalType::INTEGER))
                         .AddKeywordOnly("partitions", LogicalType::BIGINT, Value(LogicalType::BIGINT))
                         .AddKeywordOnly("partition_by", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("row_limit", LogicalType::BIGINT, Value(LogicalType::BIGINT))
                         .AddKeywordOnly("row_offset", LogicalType::BIGINT, Value(LogicalType::BIGINT))
                         .AddKeywordOnly("none_encoding", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
                         .AddKeywordOnly("none_pushdown", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN))
                         .AddKeywordOnly("numeric_widen_int64", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN)),
#else
                     {LogicalType::VARCHAR, LogicalType::VARCHAR},
#endif
                     FirebirdScanFunction,
                     FirebirdScanBind,
                     FirebirdScanInitGlobal,
                     FirebirdScanInitLocal);
#ifndef FIREBIRD_DUCKDB_V2
    fn.named_parameters["user"]          = LogicalType::VARCHAR;
    fn.named_parameters["password"]      = LogicalType::VARCHAR;
    fn.named_parameters["charset"]       = LogicalType::VARCHAR;
    fn.named_parameters["role"]          = LogicalType::VARCHAR;
    fn.named_parameters["dialect"]       = LogicalType::INTEGER;
    fn.named_parameters["partitions"]    = LogicalType::BIGINT;
    fn.named_parameters["partition_by"]  = LogicalType::VARCHAR;
    fn.named_parameters["row_limit"]     = LogicalType::BIGINT;
    fn.named_parameters["row_offset"]    = LogicalType::BIGINT;
    fn.named_parameters["none_encoding"] = LogicalType::VARCHAR;
    fn.named_parameters["none_pushdown"] = LogicalType::BOOLEAN;
    fn.named_parameters["numeric_widen_int64"] = LogicalType::BOOLEAN;
#endif

    // Pushdown advertisements — DuckDB's planner now knows it can hand us
    // narrowed column lists and TableFilterSet entries.
    fn.projection_pushdown = true;
    fn.filter_pushdown     = true;
    // filter_prune lets DuckDB tell us, via input.projection_ids, that
    // some columns in input.column_ids are filter-only (not needed in
    // the output). The scan loop fetches into a scratch chunk shaped
    // by column_ids and then ReferenceColumns by projection_ids into
    // the caller's output. Necessary for supports_pushdown_type to
    // work without DataChunk-size mismatches.
    fn.filter_prune        = true;
    // LIKE-prefix pushdown (BoundFunctionExpression that the TableFilter
    // path can't express). See FirebirdScanPushdownComplexFilter.
    fn.pushdown_complex_filter = FirebirdScanPushdownComplexFilter;
    // Per-column opt-out from filter pushdown. Currently used to keep
    // Firebird CHARACTER SET NONE text columns out of the pushed
    // TableFilterSet when the caller is transcoding client-side: the
    // SqlLiteral we'd emit is UTF-8 and would not match the raw bytes
    // server-side. See FirebirdScanSupportsPushdownType.
    fn.supports_pushdown_type = FirebirdScanSupportsPushdownType;

    return fn;
}

} // namespace duckdb
