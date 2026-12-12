#pragma once

#include "duckdb.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "firebird_client.hpp"  // FirebirdColumnDesc, NoneEncoding

namespace duckdb {

// Whether Firebird takes `value` as the parameter of a comparison with the
// column: false for a date Firebird can't hold and for text longer than the
// column, which fail the whole statement. When only spaces at the end don't
// fit, they are cut from `value` if the collation is PAD SPACE. Otherwise
// the text equals no row, and the answer is false. For `<`, `<=`, `>` and
// `>=`, pass `cast_length`: on a CHAR / VARCHAR it gets the length of the
// VARCHAR, in the column's charset and collation, that the whole text must
// be cast to (0 when no cast is needed). The answer stays false past 5000
// characters (bytes on UNICODE_FSS), on NONE and OCTETS, and when the names
// of the column's charset and collation are not known. UNICODE_FSS counts a
// 4-byte character as two.
bool FirebirdColumnTakes(const FirebirdColumnDesc *desc, Value &value, idx_t *cast_length = nullptr);

// Firebird 3 and 4 take at most this many values in one IN list.
static constexpr idx_t FIREBIRD_VALUES_PER_IN = 1500;

// A statement takes 32767 parameters. Past this limit, a list is left to
// DuckDB where that gives the same rows.
static constexpr size_t FIREBIRD_MAX_PARAMS = 32000;

// Builds the SELECT statement that DuckDB will execute against Firebird,
// translating projection pushdown (column_ids) and filter pushdown
// (TableFilterSet) into native Firebird SQL.
//
// DuckDB does not check a filter again once it has handed it to the scan. A
// filter that can't be fully expressed in Firebird SQL is returned in
// Result::scan_filters, and the scan must apply it to the rows it fetched.
//
// Text columns whose Firebird CHARACTER SET is NONE (character_set_id == 0)
// are special-cased: when `none_encoding != STRICT`, any predicate that
// touches such a column is left residual so DuckDB re-evaluates it after
// transcoding. The SqlLiteral we'd otherwise emit is UTF-8 and would not
// compare equal to raw CP1252 / Latin-1 bytes server-side.
class FirebirdQueryBuilder {
public:
    // A filter the scan applies itself. `column` indexes column_ids; `filter`
    // points into the TableFilterSet passed to Build(), or to `owned`.
    struct ScanFilter {
        column_t column;
        const TableFilter *filter;
        shared_ptr<TableFilter> owned = nullptr;
    };

    struct Result {
        std::string sql;
        std::vector<ScanFilter> scan_filters;
        // Indices into the original filter set that were *not* pushed down,
        // or only in part. For telemetry: scan_filters is what the scan has
        // to apply.
        std::vector<idx_t> residual_filter_indices;
        // Coarse, factual reason each residual filter was not pushed,
        // parallel to residual_filter_indices (same length, same order).
        // One of: NONE_CHARSET, UNSUPPORTED_OP, ROWID_OR_INVALID_COLUMN,
        // UNSUPPORTED_PROJECTION_MAPPING. Consumed by the observability
        // surface; does not affect SQL generation.
        std::vector<std::string> residual_filter_reasons;
        // Parameter values bound positionally to the `?` placeholders in
        // `sql`. Empty when no filters were parametrised (the no-filter
        // case, or filters whose literal types can't be bound — those go
        // residual instead of being interpolated).
        std::vector<Value> params;
        // Human-readable record of the conditions that *were* pushed into
        // the WHERE clause. One entry per pushed condition (already
        // qualified with column name + operator + `?` / literal). Consumed
        // by the observability surface (firebird_last_query()); does not
        // affect SQL generation.
        std::vector<std::string> pushed_filter_sql;
    };

    static Result Build(const std::string &table_name,
                        const std::vector<std::string> &all_column_names,
                        const std::vector<LogicalType>  &all_column_types,
                        const std::vector<column_t>     &column_ids,
                        optional_ptr<TableFilterSet>     filters,
                        optional_idx                     limit,
                        const std::string               &extra_predicate = {},
                        const std::vector<FirebirdColumnDesc> *column_descs = nullptr,
                        NoneEncoding                     none_encoding = NoneEncoding::WIN1252,
                        optional_idx                     offset = optional_idx(),
                        // Server-side ORDER BY column emitted alongside a
                        // ROWS clause, required whenever `limit` is valid.
                        // A ROWS clause without ORDER BY is non-deterministic
                        // across pages. Callers that determined no safe
                        // order exists must pass an invalid `limit` instead
                        // of an empty string here (see firebird_scanner.cpp's
                        // pagination decision order).
                        const std::string               &pagination_order_by = {},
                        // Parameters of `extra_predicate`.
                        size_t                           extra_params = 0);
};

} // namespace duckdb
