#include "firebird_query.hpp"
#include "firebird_param_encoder.hpp"
#include "firebird_types.hpp"

#include <sstream>
#include <unordered_set>

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/null_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#ifdef FIREBIRD_DUCKDB_V2
#include "duckdb/planner/table_filter_set.hpp"  // v2.0: TableFilterSet moved out of table_filter.hpp
#endif
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {

// True for Firebird 4 DECFLOAT(16/34) base SQL types (IEEE Decimal64 /
// Decimal128). Used to decide that the projection must cast the column to
// VARCHAR server-side — see the projection loop in Build().
static inline bool IsDecfloatType(int16_t sqltype) {
    return sqltype == SQL_DEC16 || sqltype == SQL_DEC34;
}

// --- value formatting --------------------------------------------------------
//
// We only emit SQL for filters we are *confident* Firebird will accept. The
// safe set covers the common cases (numerics, dates, strings, BOOLEAN) and
// matches what DuckDB itself produces in its other scanners. Anything outside
// the safe set falls through as a "residual" filter, which the scan applies
// to the fetched rows (Result::scan_filters).

// Whether the value's LogicalType can be safely bound as an input
// parameter to a Firebird prepared statement (matches the encoding
// branches of FirebirdParamEncoder). NULL is fine
// here too — the indicator slot carries the NULL flag and the
// XSQLVAR's described sqltype tells the encoder which buffer shape
// to use, so even a NULL VARCHAR / DATE / etc. binds correctly.
//
// Unsigned integer types are deliberately *not* in this whitelist:
// Firebird has no unsigned counterpart, so the XSQLVAR for a column
// or parameter is always signed and our encoder casts to the matching
// signed width. A UBIGINT > INT64_MAX would silently wrap to a
// negative value — better to let those filters stay residual.
static bool IsBindableType(const LogicalType &t) {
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
    // HUGEINT, DECIMAL (variable width), unsigned ints, TIMESTAMP_TZ,
    // TIME_TZ, BLOB, INTERVAL — not in v0.5 parameter encoding yet.
    // Some still inline as literals through SafeLiteralInline below.
    default:
        return false;
    }
}

// Fallback path for types we can't bind through XSQLDA but can safely
// stringify as literals (HUGEINT, DECIMAL with any precision). Strings
// are deliberately *not* included here — a VARCHAR with an embedded
// apostrophe would corrupt the SQL even with quote-doubling on the
// Firebird side if the storage charset doesn't match, so VARCHARs
// always go through bind variables.
//
// TIMESTAMP_TZ / TIME_TZ are *also* excluded: DuckDB's `Value::ToString()`
// emits a form like '2026-05-25 17:30:00+00' that Firebird's literal
// parser does not accept uniformly across dialects (FB4 added the type
// but the literal syntax varies). Filters with TZ literals stay
// residual until we have a verified bind/literal story
// (tracked in docs/en/roadmap.md "Milestone v0.5").
static bool SafeLiteralInline(const Value &v, std::string &out) {
    if (v.IsNull()) { out = "NULL"; return true; }
    switch (v.type().id()) {
    case LogicalTypeId::HUGEINT:
    case LogicalTypeId::UHUGEINT:
    case LogicalTypeId::DECIMAL:
        out = v.ToString();
        return true;
    default:
        return false;
    }
}

// The column a filter applies to, as the remote WHERE clause spells it.
struct FilterColumn {
    std::string sql;
    const FirebirdColumnDesc *desc = nullptr;  // null when unknown
    size_t max_params = FIREBIRD_MAX_PARAMS;    // of the whole statement, for optional filters
    // A NONE column under a decoding none_encoding: only ASCII text is pushed.
    // `none_refused` tells that a non-ASCII constant was left out.
    bool ascii_only = false;
    mutable bool none_refused = false;
    // A text comparison on a PAD SPACE column that stayed out of the remote SQL.
    // If it was an optional part, DuckDB checks it again byte by byte.
    mutable bool text_refused = false;
    // The `>=` and `<` texts of the ranges DuckDB makes of a prefix LIKE that
    // are on the column (see CollectPrefixBounds).
    std::unordered_set<std::string> prefix_lower_bounds;
    std::unordered_set<std::string> prefix_upper_bounds;
};

static bool IsAscii(const std::string &text) {
    for (const char c : text) {
        if (static_cast<unsigned char>(c) >= 0x80) return false;
    }
    return true;
}

// True when `value` may not go to Firebird on this column: a non-ASCII text on
// a NONE column, whose bytes the none_encoding decodes.
static bool NoneRefuses(const FilterColumn &column, const Value &value) {
    if (!column.ascii_only || value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) return false;
    if (IsAscii(StringValue::Get(value))) return false;
    column.none_refused = true;
    return true;
}

// What a filter became in Firebird SQL.
struct TranslatedFilter {
    // The predicate to push; empty when there is nothing to push. It never
    // excludes a row the filter keeps.
    std::string sql;
    // True when the scan has nothing left to apply: `sql` keeps exactly the
    // filter's rows, or DuckDB checks the filter again itself (an optional
    // filter, the moving bound of ORDER BY ... LIMIT). False when the scan
    // must apply the filter: `sql` keeps rows the filter excludes, or is
    // empty, and DuckDB doesn't check a filter again once it has handed it
    // to the scan.
    bool exact = false;
};

bool FirebirdBoundStaysLocal(const FirebirdColumnDesc *desc, const std::string &text) {
    if (!desc || !desc->pad_space) return false;
    if (!text.empty() && text.back() == ' ') return true;
    for (const char c : text) {
        if (static_cast<unsigned char>(c) < 0x20) return true;
    }
    return false;
}

bool FirebirdColumnTakes(const FirebirdColumnDesc *desc, Value &value, idx_t *cast_length) {
    if (cast_length) *cast_length = 0;
    if (!FirebirdCanBindValue(value)) return false;
    if (!desc || value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) return true;

    idx_t limit;
    bool in_bytes = false;
    // UNICODE_FSS counts a 4-byte character as two.
    const bool fss = desc->character_set_id == 3;
    const bool is_text = desc->sqltype == SQL_TEXT || desc->sqltype == SQL_VARYING;
    if (IsDecfloatType(desc->sqltype)) {
        limit = 64;  // compared as CAST(... AS VARCHAR(64))
    } else if (is_text && desc->char_length > 0) {
        limit = static_cast<idx_t>(desc->char_length);
        in_bytes = desc->character_set_id == 0 || desc->character_set_id == 1;  // NONE, OCTETS
    } else {
        return true;
    }
    const auto &text = StringValue::Get(value);
    // Where the text stops fitting: the byte after `limit` characters.
    size_t end = 0;
    for (idx_t units = 0; end < text.size(); ++end) {
        const auto byte = static_cast<unsigned char>(text[end]);
        if (in_bytes || (byte & 0xC0) != 0x80) {
            units += fss && byte >= 0xF0 ? 2 : 1;
            if (units > limit) break;
        }
    }
    if (end == text.size()) return true;
    if (desc->character_set_id == 1) return false;
    // Only spaces don't fit. With a PAD SPACE collation they don't count.
    const bool only_spaces = text.find_first_not_of(' ', end) == std::string::npos;
    if (only_spaces && desc->pad_space) {
        value = Value(text.substr(0, end));
        return true;
    }
    // Otherwise the text equals no row. To sort it, Firebird needs all of it,
    // which the parameter has no room for: it goes in a cast to the column's
    // charset and collation, as long as the text. Not past 5000 characters,
    // well within a VARCHAR. Not on OCTETS. NONE counts bytes.
    if (!cast_length || !is_text || desc->character_set_id == 1 || desc->charset_name.empty() ||
        desc->collation_name.empty()) {
        return false;
    }
    // UNICODE_FSS sizes a VARCHAR in 3-byte units, and a 4-byte character
    // takes two of them: there the length is the text's bytes.
    idx_t length = 0;
    for (const char c : text) {
        if (fss || desc->character_set_id == 0 || (static_cast<unsigned char>(c) & 0xC0) != 0x80) ++length;
    }
    if (length > 5000) return false;
    *cast_length = length;
    return true;
}

static const char *ComparisonToSql(ExpressionType t) {
    switch (t) {
    case ExpressionType::COMPARE_EQUAL:           return "=";
    case ExpressionType::COMPARE_NOTEQUAL:        return "<>";
    case ExpressionType::COMPARE_LESSTHAN:        return "<";
    case ExpressionType::COMPARE_GREATERTHAN:     return ">";
    case ExpressionType::COMPARE_LESSTHANOREQUALTO:    return "<=";
    case ExpressionType::COMPARE_GREATERTHANOREQUALTO: return ">=";
    default: return nullptr;
    }
}

// `column <op> constant`. Returns an empty predicate when the constant can't
// travel as a parameter or a safe literal.
static TranslatedFilter TranslateConstant(const FilterColumn &column, ExpressionType type, Value constant,
                                          std::vector<Value> &params_out) {
    TranslatedFilter result;
    const char *op = ComparisonToSql(type);
    if (!op) return result;
    if (NoneRefuses(column, constant)) return result;
    const bool pad_text = constant.type().id() == LogicalTypeId::VARCHAR && column.desc && column.desc->pad_space;
    if (constant.type().id() == LogicalTypeId::VARCHAR &&
        ((type == ExpressionType::COMPARE_GREATERTHANOREQUALTO &&
          column.prefix_lower_bounds.count(StringValue::Get(constant))) ||
         (type == ExpressionType::COMPARE_LESSTHAN && column.prefix_upper_bounds.count(StringValue::Get(constant)))) &&
        FirebirdBoundStaysLocal(column.desc, StringValue::Get(constant))) {
        // A bound of the range DuckDB makes of LIKE 'ABC %', with a space at the
        // end or a byte below it: with PAD SPACE, 'ABC' >= 'ABC ' is true for
        // Firebird, and an ICU collation ignores most control characters, so
        // LIKE 'ABC' || chr(31) || '%' would lose its rows to
        // `< 'ABC' || chr(32)`, read as `< 'ABC'`. The scan compares it byte by
        // byte instead, as LIKE does. Any other bound goes to Firebird: there
        // PAD SPACE and the collation are what the query asks for.
        column.text_refused = true;
        return result;
    }
    if (IsBindableType(constant.type())) {
        const bool ordering = type != ExpressionType::COMPARE_EQUAL && type != ExpressionType::COMPARE_NOTEQUAL;
        idx_t cast_length = 0;
        if (!FirebirdColumnTakes(column.desc, constant, ordering ? &cast_length : nullptr)) {
            column.text_refused = column.text_refused || pad_text;
            return result;
        }
        std::string operand = "?";
        std::string column_sql = column.sql;
        if (cast_length) {
            // The parameter arrives as UTF-8, also on a charset='NONE'
            // connection; Firebird converts it to the column's charset.
            const auto &desc = *column.desc;
            const std::string charset = QuoteIdent(desc.charset_name);
            const std::string collation = QuoteIdent(desc.collation_name);
            const std::string len = std::to_string(cast_length);
            operand = "CAST(CAST(? AS VARCHAR(" + len + ") CHARACTER SET UTF8) AS VARCHAR(" + len + ") CHARACTER SET " +
                      charset + ") COLLATE " + collation;
            // The column is cast too, so that Firebird doesn't look the text up
            // in an index: its key could exceed the index's key size, which
            // fails the query.
            column_sql = "CAST(" + column.sql + (desc.sqltype == SQL_TEXT ? " AS CHAR(" : " AS VARCHAR(") +
                         std::to_string(desc.char_length) + ") CHARACTER SET " + charset + ") COLLATE " + collation;
        }
        result.sql = column_sql + " " + op + " " + operand;
        result.exact = true;
        params_out.push_back(constant);
        return result;
    }
    // Fallback for types we can safely stringify (HUGEINT, DECIMAL) but
    // don't yet support as bind parameters. Strings always parametrise.
    std::string lit;
    if (SafeLiteralInline(constant, lit)) {
        result.sql = column.sql + " " + op + " " + lit;
        result.exact = true;
    }
    return result;
}

bool FirebirdTranslateTextComparison(const FirebirdColumnDesc &desc, const std::string &column_sql,
                                     ExpressionType type, Value &param, std::string &sql) {
    FilterColumn column;
    column.sql = column_sql;
    column.desc = &desc;
    std::vector<Value> params;
    const auto translated = TranslateConstant(column, type, param, params);
    if (translated.sql.empty() || !translated.exact || params.size() != 1) return false;
    sql = translated.sql;
    param = params[0];
    return true;
}

// `column IN (values)`. A value the column can't hold (longer text, an
// infinite date) equals no row, so pushing the others is still exact.
static TranslatedFilter TranslateIn(const FilterColumn &column, const vector<Value> &values,
                                    std::vector<Value> &params_out) {
    TranslatedFilter result;
    if (values.empty()) {
        // `WHERE col IN ()` is unsatisfiable: push a predicate that
        // guarantees zero rows without fetching any.
        result.sql = "(1=0)";
        result.exact = true;
        return result;
    }
    for (const auto &v : values) {
        if (NoneRefuses(column, v)) return result;
    }
    const size_t saved = params_out.size();
    std::string sql;
    idx_t count = 0;
    for (Value v : values) {
        std::string item;
        if (IsBindableType(v.type())) {
            if (!FirebirdColumnTakes(column.desc, v)) {
                if (column.desc && column.desc->character_set_id == 3) {
                    // UNICODE_FSS: Firebird 3 limits the bytes only, so a
                    // row can hold more characters than declared.
                    params_out.resize(saved);
                    return TranslatedFilter();
                }
                continue;
            }
            item = "?";
            params_out.push_back(v);
        } else if (!SafeLiteralInline(v, item)) {
            params_out.resize(saved);
            return TranslatedFilter();
        }
        if (count++ % FIREBIRD_VALUES_PER_IN == 0) {
            sql += (sql.empty() ? "" : ") OR ") + column.sql + " IN (" + item;
        } else {
            sql += ", " + item;
        }
    }
    result.sql = sql.empty() ? "(1=0)" : sql + ")";
    result.exact = true;
    return result;
}

// Combines the translations of an AND / OR filter's children.
class ConjunctionBuilder {
public:
    ConjunctionBuilder(bool is_and, std::vector<Value> &params) : is_and_(is_and), params_(params), saved_(params.size()) {
    }

    void Add(const TranslatedFilter &child) {
        exact_ = exact_ && child.exact;
        if (child.sql.empty()) {
            // AND: the other children still narrow the rows. OR: this child
            // may keep any row, so nothing can be pushed.
            open_ = open_ || !is_and_;
            return;
        }
        if (!sql_.empty()) sql_ += is_and_ ? " AND " : " OR ";
        sql_ += "(" + child.sql + ")";
    }

    TranslatedFilter Finish() {
        TranslatedFilter result;
        result.exact = exact_ && !open_;
        if (open_) {
            params_.resize(saved_);
        } else {
            result.sql = std::move(sql_);
        }
        return result;
    }

private:
    const bool is_and_;
    std::vector<Value> &params_;
    const size_t saved_;
    std::string sql_;
    bool exact_ = true;
    bool open_ = false;
};

#ifdef FIREBIRD_DUCKDB_V2

// ---------------------------------------------------------------------------
// v2.0 expression decompilation
//
// The v2.0 planner no longer pushes the typed v1.5 filters (ConstantFilter,
// InFilter, ...): it pushes ExpressionFilter objects wrapping *bound
// expressions* over a BoundReferenceExpression(0) placeholder (see
// FilterCombiner). Every predicate the planner pushes as a non-optional
// filter is our responsibility — DuckDB only re-applies filters lifted
// back out via supports_pushdown_type and optional-wrapped ones — so we
// decompile the shapes the FilterCombiner creates into Firebird SQL, and
// the scan applies the rest (FirebirdQueryBuilder::Result::scan_filters):
//   * comparisons col <op> const (also flipped const <op> col)
//   * comparisons over a cast of the column (mirrors projection casts,
//     e.g. DECFLOAT→VARCHAR(64); we push the same CAST to Firebird so the
//     comparison semantics match DuckDB's)
//   * IS NULL / IS NOT NULL checks
//   * IN-lists (COMPARE_IN operator expressions)
//   * AND / OR conjunctions of the above
// Anything else stays residual. Optional filters (the runtime ones of a
// join or of ORDER BY ... LIMIT) are skipped: DuckDB checks them again.
// ---------------------------------------------------------------------------

// Whether `expr` denotes the scanned column: the BoundReference placeholder
// the planner substitutes for the column, a bound column ref, or a cast
// chain over one of those.
static bool IsColumnSubject(const Expression &expr) {
    switch (expr.GetExpressionClass()) {
    case ExpressionClass::BOUND_REF:
    case ExpressionClass::BOUND_COLUMN_REF:
        return true;
    case ExpressionClass::BOUND_FUNCTION:
        if (BoundCastExpression::IsCast(expr)) {
            auto &cast = expr.Cast<BoundFunctionExpression>();
            return IsColumnSubject(BoundCastExpression::Child(cast));
        }
        return false;
    default:
        return false;
    }
}

// Extract the constant a comparison candidate carries. The combiner only
// pairs constants whose type equals the column's type, and a folded
// constant arrives as a bare BoundConstantExpression.
static bool TryGetConstant(const Expression &expr, Value &out) {
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) return false;
    out = expr.Cast<BoundConstantExpression>().GetValue();
    return true;
}

// Translate `col <op> const` / `const <op> col` (v2.0 comparison expressions
// are function expressions; BoundComparisonExpression is a helper facade).
static TranslatedFilter TranslateComparison(const FilterColumn &column, const Expression &expr,
                                            std::vector<Value> &params_out) {
    auto &cmp = expr.Cast<BoundFunctionExpression>();
    auto &left = BoundComparisonExpression::Left(cmp);
    auto &right = BoundComparisonExpression::Right(cmp);
    auto type = expr.GetExpressionType();

    Value constant;
    bool col_on_left = IsColumnSubject(left);
    if (col_on_left == IsColumnSubject(right)) return TranslatedFilter();
    if (col_on_left) {
        if (!TryGetConstant(right, constant)) return TranslatedFilter();
    } else {
        if (!TryGetConstant(left, constant)) return TranslatedFilter();
        type = FlipComparisonExpression(type);
    }
    if (constant.IsNull()) {
        // `x <op> NULL` is never true — DuckDB plans it away; refuse so we
        // never emit a predicate Firebird would read as an IS-NOT-NULL.
        return TranslatedFilter();
    }
    return TranslateConstant(column, type, constant, params_out);
}

// Translate an IN-list over the column (operator expression COMPARE_IN).
static TranslatedFilter TranslateInList(const FilterColumn &column, const BoundOperatorExpression &op,
                                        std::vector<Value> &params_out) {
    if (op.GetChildren().size() < 2) return TranslatedFilter();
    if (!IsColumnSubject(*op.GetChildren()[0])) return TranslatedFilter();

    vector<Value> values;
    for (size_t i = 1; i < op.GetChildren().size(); ++i) {
        Value v;
        if (!TryGetConstant(*op.GetChildren()[i], v)) return TranslatedFilter();
        if (v.IsNull()) return TranslatedFilter();   // NULL in IN-list: leave to DuckDB
        values.push_back(std::move(v));
    }
    return TranslateIn(column, values, params_out);
}

// Recursively decompile a bound filter expression into a Firebird WHERE
// fragment.
static TranslatedFilter TranslateFilterExpression(const FilterColumn &column, const Expression &expr,
                                                  std::vector<Value> &params_out) {
    TranslatedFilter result;
    switch (expr.GetExpressionClass()) {
    case ExpressionClass::BOUND_FUNCTION:
        if (ExpressionFilter::IsRootOptionalExpression(expr)) {
            // Nothing to push, nothing to check: DuckDB checks it again. Still
            // translate what it wraps, to learn whether a part (a non-ASCII IN
            // list on a NONE column, a bound that stays local) was left to
            // DuckDB, which compares text byte by byte. Build() reports it.
            std::vector<Value> unused;
            auto child = ExpressionFilter::GetOptionalFilterChild(expr);
            if (child) TranslateFilterExpression(column, *child, unused);
            result.exact = true;
            return result;
        }
        if (BoundComparisonExpression::IsComparison(expr)) {
            return TranslateComparison(column, expr, params_out);
        }
        return result;
    case ExpressionClass::BOUND_OPERATOR: {
        auto &op = expr.Cast<BoundOperatorExpression>();
        switch (op.GetExpressionType()) {
        case ExpressionType::COMPARE_IN:
            return TranslateInList(column, op, params_out);
        case ExpressionType::OPERATOR_IS_NULL:
        case ExpressionType::OPERATOR_IS_NOT_NULL:
            if (op.GetChildren().size() != 1) return result;
            if (!IsColumnSubject(*op.GetChildren()[0])) return result;
            result.sql = column.sql +
                         (op.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL
                              ? " IS NULL"
                              : " IS NOT NULL");
            result.exact = true;
            return result;
        default:
            return result;
        }
    }
    case ExpressionClass::BOUND_CONJUNCTION: {
        auto &conj = expr.Cast<BoundConjunctionExpression>();
        const bool is_and = conj.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
        if (!is_and && conj.GetExpressionType() != ExpressionType::CONJUNCTION_OR) return result;
        ConjunctionBuilder builder(is_and, params_out);
        for (auto &child : conj.GetChildren()) {
            builder.Add(TranslateFilterExpression(column, *child, params_out));
        }
        return builder.Finish();
    }
    default:
        return result;
    }
}
#endif  // FIREBIRD_DUCKDB_V2 (v2.0 expression decompilation)

#ifndef FIREBIRD_DUCKDB_V2
// v1.5: the same filter family, under its pre-"Legacy" names (the member
// surface is identical — only the type/enum spellings differ in v2.0).
using LegacyConstantFilter = ConstantFilter;
using LegacyConjunctionAndFilter = ConjunctionAndFilter;
using LegacyConjunctionOrFilter = ConjunctionOrFilter;
using LegacyInFilter = InFilter;
using LegacyOptionalFilter = OptionalFilter;
// v2.0 renamed the enum entries to LEGACY_*; v1.5 keeps the bare names.
#define FB_TFT(name) TableFilterType::name
#else
#define FB_TFT(name) TableFilterType::LEGACY_##name
#endif

// DuckDB turns LIKE 'p%' and prefix(col, 'p') into `col >= 'p' AND col < 'q'`,
// where `q` is `p` with its last code point raised by one (FindNextLegalUTF8).
// When that code point is U+10FFFF, DuckDB 1.5 makes no upper bound, and
// DuckDB 2.0 drops it and raises the one before. False when there is no `q`.
static bool RaiseLastCodePoint(std::string text, std::string &raised) {
    uint32_t cp = 0;
    size_t start = 0;
    while (true) {
        start = text.size();
        while (start > 0 && (static_cast<unsigned char>(text[start - 1]) & 0xC0) == 0x80) --start;
        if (start == 0) return false;
        --start;
        const auto lead = static_cast<unsigned char>(text[start]);
        const size_t size = text.size() - start;
        if (lead < 0x80 && size == 1) {
            cp = lead;
        } else if ((lead & 0xE0) == 0xC0 && size == 2) {
            cp = lead & 0x1F;
        } else if ((lead & 0xF0) == 0xE0 && size == 3) {
            cp = lead & 0x0F;
        } else if ((lead & 0xF8) == 0xF0 && size == 4) {
            cp = lead & 0x07;
        } else {
            return false;
        }
        for (size_t i = start + 1; i < text.size(); ++i) cp = (cp << 6) | (static_cast<unsigned char>(text[i]) & 0x3F);
        ++cp;
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xE000;
        if (cp <= 0x10FFFF) break;
#ifdef FIREBIRD_DUCKDB_V2
        text.resize(start);
#else
        return false;
#endif
    }
    raised = text.substr(0, start);
    if (cp < 0x80) {
        raised += static_cast<char>(cp);
    } else if (cp < 0x800) {
        raised += static_cast<char>(0xC0 | (cp >> 6));
        raised += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        raised += static_cast<char>(0xE0 | (cp >> 12));
        raised += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        raised += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        raised += static_cast<char>(0xF0 | (cp >> 18));
        raised += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        raised += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        raised += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return true;
}

// The text bounds of the conditions that all hold on a column.
struct TextBounds {
    std::vector<std::string> lower;          // `>= 'p'`
    std::unordered_set<std::string> upper;   // `< 'q'`
};

static void AddTextBound(ExpressionType type, const Value &constant, TextBounds &out) {
    if (constant.IsNull() || constant.type().id() != LogicalTypeId::VARCHAR) return;
    if (type == ExpressionType::COMPARE_GREATERTHANOREQUALTO) out.lower.push_back(StringValue::Get(constant));
    if (type == ExpressionType::COMPARE_LESSTHAN) out.upper.insert(StringValue::Get(constant));
}

#ifdef FIREBIRD_DUCKDB_V2
// DuckDB 2.0: the conditions are comparisons in nested ANDs.
static void CollectTextBounds(const Expression &expr, TextBounds &out) {
    if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
        expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
        for (auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) CollectTextBounds(*child, out);
        return;
    }
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || !BoundComparisonExpression::IsComparison(expr) ||
        ExpressionFilter::IsRootOptionalExpression(expr)) {
        return;
    }
    auto &cmp = expr.Cast<BoundFunctionExpression>();
    auto &left = BoundComparisonExpression::Left(cmp);
    auto &right = BoundComparisonExpression::Right(cmp);
    const bool col_on_left = IsColumnSubject(left);
    if (col_on_left == IsColumnSubject(right)) return;
    Value constant;
    if (!TryGetConstant(col_on_left ? right : left, constant)) return;
    const auto type = col_on_left ? expr.GetExpressionType() : FlipComparisonExpression(expr.GetExpressionType());
    AddTextBound(type, constant, out);
}
#endif

// DuckDB 1.5: constant filters in a flat AND.
static void CollectTextBounds(const TableFilter &filter, TextBounds &out) {
    switch (filter.filter_type) {
#ifdef FIREBIRD_DUCKDB_V2
    case TableFilterType::EXPRESSION_FILTER: {
        auto &ef = filter.Cast<ExpressionFilter>();
        if (ef.expr) CollectTextBounds(*ef.expr, out);
        return;
    }
#endif
    case FB_TFT(CONSTANT_COMPARISON): {
        auto &c = filter.Cast<LegacyConstantFilter>();
        AddTextBound(c.comparison_type, c.constant, out);
        return;
    }
    case FB_TFT(CONJUNCTION_AND):
        for (auto &child : filter.Cast<LegacyConjunctionAndFilter>().child_filters) CollectTextBounds(*child, out);
        return;
    default:
        return;
    }
}

#ifdef FIREBIRD_DUCKDB_V2
// DuckDB 2.0 also turns ILIKE 'p%' into a range, for an ASCII `p`: the lower
// bound is `p` in upper case, the upper bound `p` in lower case (with 'i' and
// 'k' as U+0130 and U+212A) raised by one. Gives that upper bound's text before
// it is raised, from the lower bound.
static bool CaseInsensitiveUpperText(const std::string &lower_bound, std::string &out) {
    out.clear();
    for (const char c : lower_bound) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte & 0x80) return false;
        const char lower = static_cast<char>(StringUtil::CharacterToLower(static_cast<char>(byte)));
        if (lower == 'i') {
            out += "\xC4\xB0";
        } else if (lower == 'k') {
            out += "\xE2\x84\xAA";
        } else {
            out += lower;
        }
    }
    return !out.empty();
}
#endif

// Fills `column.prefix_lower_bounds` and `prefix_upper_bounds`: the `>= 'p'`
// conditions of `filter` that come with the `< 'q'` partner DuckDB makes of a
// prefix (LIKE, also ILIKE on DuckDB 2.0), or that have no partner because
// DuckDB makes none, and those partners.
static void CollectPrefixBounds(FilterColumn &column, const TableFilter &filter) {
    TextBounds bounds;
    CollectTextBounds(filter, bounds);
    for (const auto &p : bounds.lower) {
        std::string q;
        // No `q`: on DuckDB 1.5, a `p` that ends in U+10FFFF (DuckDB text is
        // valid UTF-8). DuckDB checks the prefix again, but Firebird could drop
        // a row it keeps ('p' || chr(9) under PAD SPACE), so the lone `>=` stays
        // with the scan. A hand-written `>= 'p'` of that shape can't be told
        // apart. On DuckDB 2.0 only a `p` made of U+10FFFF alone, never local.
        if (!RaiseLastCodePoint(p, q)) {
            column.prefix_lower_bounds.insert(p);
            continue;
        }
        if (bounds.upper.count(q)) {
            column.prefix_lower_bounds.insert(p);
            column.prefix_upper_bounds.insert(q);
            continue;
        }
#ifdef FIREBIRD_DUCKDB_V2
        std::string text;
        if (CaseInsensitiveUpperText(p, text) && RaiseLastCodePoint(text, q) && bounds.upper.count(q)) {
            column.prefix_lower_bounds.insert(p);
            column.prefix_upper_bounds.insert(q);
        }
#endif
    }
}

// Recursively translate a TableFilter on `column`, appending its bindable
// constants to `params_out` in the order of the `?` placeholders.
//
// Why strings never fall back to literal interpolation here: CHARACTER SET
// NONE strings would be a foot-gun on Firebird's side. A predicate is either
// fully parameterised or left to the scan.
static TranslatedFilter TranslateFilter(const FilterColumn &column, const TableFilter &filter,
                                        std::vector<Value> &params_out) {
    TranslatedFilter result;
    switch (filter.filter_type) {
#ifdef FIREBIRD_DUCKDB_V2
    case TableFilterType::EXPRESSION_FILTER: {
        // v2.0 runtime shape: the planner pushes bound expressions.
        auto &ef = filter.Cast<ExpressionFilter>();
        if (!ef.expr) return result;
        return TranslateFilterExpression(column, *ef.expr, params_out);
    }
#endif
    case FB_TFT(IS_NULL):
        result.sql = column.sql + " IS NULL";
        result.exact = true;
        return result;
    case FB_TFT(IS_NOT_NULL):
        result.sql = column.sql + " IS NOT NULL";
        result.exact = true;
        return result;
    case FB_TFT(CONSTANT_COMPARISON): {
        auto &c = filter.Cast<LegacyConstantFilter>();
        return TranslateConstant(column, c.comparison_type, c.constant, params_out);
    }
    case FB_TFT(CONJUNCTION_AND): {
        ConjunctionBuilder builder(true, params_out);
        for (auto &child : filter.Cast<LegacyConjunctionAndFilter>().child_filters) {
            builder.Add(TranslateFilter(column, *child, params_out));
        }
        return builder.Finish();
    }
    case FB_TFT(CONJUNCTION_OR): {
        ConjunctionBuilder builder(false, params_out);
        for (auto &child : filter.Cast<LegacyConjunctionOrFilter>().child_filters) {
            builder.Add(TranslateFilter(column, *child, params_out));
        }
        return builder.Finish();
    }
    case FB_TFT(IN_FILTER):
        return TranslateIn(column, filter.Cast<LegacyInFilter>().values, params_out);
    case FB_TFT(OPTIONAL_FILTER): {
        // "Optional" means DuckDB will still re-check this filter, so
        // pushing it down is a pure win when we *can*, and there is nothing
        // left to check when we can't, or when the statement would get too
        // many parameters.
        auto &c = filter.Cast<LegacyOptionalFilter>();
        const size_t saved = params_out.size();
        if (c.child_filter) result.sql = TranslateFilter(column, *c.child_filter, params_out).sql;
        if (params_out.size() > saved && params_out.size() > column.max_params) {
            params_out.resize(saved);
            result.sql.clear();
        }
        result.exact = true;
        return result;
    }
    case FB_TFT(DYNAMIC_FILTER):
        // The moving bound of an ORDER BY ... LIMIT. The sort above the scan
        // enforces it; its value is not known yet when the scan starts.
        result.exact = true;
        return result;
    default:
        return result;  // unsupported: the scan applies it
    }
}

// Adds what the scan must apply of a filter whose translation is not exact.
// Of an AND, only the conditions Firebird doesn't fully apply: the scan
// compares text byte by byte, so checking the others again could drop rows
// that match by the column's collation.
#ifdef FIREBIRD_DUCKDB_V2
static void AddScanFilters(const FilterColumn &column, column_t projected_col, const Expression &expr,
                           std::vector<FirebirdQueryBuilder::ScanFilter> &out) {
    if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
        expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
        std::vector<Value> unused;
        for (auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
            if (TranslateFilterExpression(column, *child, unused).exact) continue;
            AddScanFilters(column, projected_col, *child, out);
        }
        return;
    }
    auto owned = make_shared_ptr<ExpressionFilter>(expr.Copy());
    const TableFilter *ptr = owned.get();
    out.push_back({projected_col, ptr, std::move(owned)});
}
#endif

static void AddScanFilters(const FilterColumn &column, column_t projected_col, const TableFilter &filter,
                           std::vector<FirebirdQueryBuilder::ScanFilter> &out) {
    std::vector<Value> unused;
#ifdef FIREBIRD_DUCKDB_V2
    if (filter.filter_type == TableFilterType::EXPRESSION_FILTER) {
        auto &ef = filter.Cast<ExpressionFilter>();
        if (ef.expr) {
            AddScanFilters(column, projected_col, *ef.expr, out);
            return;
        }
    }
#endif
    if (filter.filter_type == FB_TFT(CONJUNCTION_AND)) {
        for (auto &child : filter.Cast<LegacyConjunctionAndFilter>().child_filters) {
            if (TranslateFilter(column, *child, unused).exact) continue;
            AddScanFilters(column, projected_col, *child, out);
        }
        return;
    }
    out.push_back({projected_col, &filter});
}

// A predicate that touches a Firebird CHARACTER SET NONE text column is not
// pushed when `none_encoding != STRICT`, unless every text constant in it is
// ASCII: the server compares raw bytes, and a UTF-8 literal with other
// characters would not match what the writing application stored. ASCII bytes
// are the same in every encoding, so Firebird decides, as on any other charset
// (byte order, PAD SPACE: 'ABC ' equals 'ABC'). DuckDB would compare byte by
// byte and lose those rows.
//
// In STRICT mode the row would fail UTF-8 validation at fetch time
// anyway (the scanner raises an IOException there), so leaving the
// predicate pushable is fine — Firebird does the filtering, DuckDB
// never sees the offending bytes. Hence we return false for STRICT.
static bool IsNoneTextColumnGated(const FirebirdColumnDesc &desc,
                                   NoneEncoding mode) {
    if (mode == NoneEncoding::STRICT) return false;
    if (desc.character_set_id != 0) return false;
    return desc.sqltype == SQL_TEXT ||
           desc.sqltype == SQL_VARYING ||
           (desc.sqltype == SQL_BLOB && desc.sqlsubtype == 1);
}

bool FirebirdNoneAsciiPushable(const FirebirdColumnDesc &desc, NoneEncoding mode) {
    return mode != NoneEncoding::BLOB && desc.character_set_id == 0 &&
           (desc.sqltype == SQL_TEXT || desc.sqltype == SQL_VARYING);
}

FirebirdQueryBuilder::Result FirebirdQueryBuilder::Build(
    const std::string &table_name,
    const std::vector<std::string> &all_column_names,
    const std::vector<LogicalType>  &/*all_column_types*/,
    const std::vector<column_t>     &column_ids,
    optional_ptr<TableFilterSet>     filters,
    optional_idx                     limit,
    const std::string               &extra_predicate,
    const std::vector<FirebirdColumnDesc> *column_descs,
    NoneEncoding                     none_encoding,
    optional_idx                     offset,
    const std::string               &pagination_order_by,
    size_t                           extra_params) {

    Result r;
    std::ostringstream sql;
    sql << "SELECT ";

    // --- projection pushdown -------------------------------------------------
    //
    // Important: we always emit *exactly one SELECT expression per entry
    // in column_ids*, in the same order. Otherwise the scan-time loop
    // (output column i ⇄ Firebird column i) gets misaligned. For
    // COLUMN_IDENTIFIER_ROW_ID we don't have a real rowid in Firebird, so
    // we emit a typed NULL placeholder. BIGINT matches DuckDB's
    // virtual-rowid type and keeps the cell shape valid for COUNT(*)-
    // style queries that project only the rowid.
    if (column_ids.empty()) {
        sql << "*";
    } else {
        for (size_t i = 0; i < column_ids.size(); ++i) {
            if (i) sql << ", ";
            auto cid = column_ids[i];
            if (cid == COLUMN_IDENTIFIER_ROW_ID) {
                sql << "CAST(NULL AS BIGINT)";
            } else if (column_descs && cid < column_descs->size() &&
                       IsDecfloatType((*column_descs)[cid].sqltype)) {
                // Firebird 4 DECFLOAT(16/34) is IEEE Decimal64/Decimal128
                // with no native DuckDB type. The legacy isc_/XSQLDA path
                // we use has no decimal-float decoder, so rather than
                // emit a silent NULL we let Firebird stringify it
                // server-side — a lossless, stable representation
                // (validated: 0, decimals, exponent form, NaN, +/-Inf;
                // longest observed 40 chars for DECFLOAT(34), VARCHAR(64)
                // is comfortable headroom). The column is surfaced as
                // VARCHAR (see FirebirdToDuckDBType), and a real NULL
                // casts to NULL so NULLs are preserved.
                sql << "CAST(" << QuoteIdent(all_column_names[cid])
                    << " AS VARCHAR(64))";
            } else {
                sql << QuoteIdent(all_column_names[cid]);
            }
        }
    }

    sql << " FROM " << QuoteIdent(table_name);

    // --- filter pushdown -----------------------------------------------------
#ifdef FIREBIRD_DUCKDB_V2
    if (filters && filters->HasFilters()) {
#else
    if (filters && !filters->filters.empty()) {
#endif
        std::vector<std::string> conds;
        idx_t filter_idx = 0;
#ifdef FIREBIRD_DUCKDB_V2
        // v2.0: TableFilterSet::filters is private — iterate via the
        // public iterator (InsertionIndex entry.GetIndex() + entry.Filter()).
        for (auto &entry : *filters) {
            column_t projected_col = entry.GetIndex();    // index into column_ids
            auto &filter = entry.Filter();
#else
        for (auto &kv : filters->filters) {
            column_t projected_col = kv.first;            // index into column_ids
            auto &filter = *kv.second;
#endif
            // Resolve projected column back to the original column name.
            if (projected_col >= column_ids.size()) {
                r.residual_filter_indices.push_back(filter_idx++);
                r.residual_filter_reasons.push_back(
                    "UNSUPPORTED_PROJECTION_MAPPING");
                // The scan can't apply it either, and fails on it.
                r.scan_filters.push_back({projected_col, &filter});
                continue;
            }
            column_t source_col = column_ids[projected_col];
            if (source_col == COLUMN_IDENTIFIER_ROW_ID ||
                source_col >= all_column_names.size()) {
                r.residual_filter_indices.push_back(filter_idx++);
                r.residual_filter_reasons.push_back("ROWID_OR_INVALID_COLUMN");
                r.scan_filters.push_back({projected_col, &filter});
                continue;
            }
            // CHARACTER SET NONE text + caller is transcoding bytes
            // client-side: drop the predicate and let the scan filter
            // post-transcode. See IsNoneTextColumnGated() comment.
            bool none_ascii = false;
            if (column_descs && source_col < column_descs->size() &&
                IsNoneTextColumnGated((*column_descs)[source_col], none_encoding)) {
                none_ascii = FirebirdNoneAsciiPushable((*column_descs)[source_col], none_encoding);
            }
            if (column_descs && source_col < column_descs->size() && !none_ascii &&
                IsNoneTextColumnGated((*column_descs)[source_col], none_encoding)) {
                r.residual_filter_indices.push_back(filter_idx++);
                r.residual_filter_reasons.push_back("NONE_CHARSET");
                r.scan_filters.push_back({projected_col, &filter});
                continue;
            }
            // DECFLOAT is exposed to DuckDB as VARCHAR and projected as
            // CAST(col AS VARCHAR(64)). A pushed filter must compare against
            // the SAME expression, or Firebird would compare numerically
            // (DECFLOAT) while DuckDB believes the column is text — e.g.
            // `D16 = '123.450'` should be FALSE under text semantics but a
            // raw `"D16" = ?` bind would let Firebird accept the numerically
            // equal 123.45. Nobody checks a pushed filter again, so the bind
            // expression must mirror the projection.
            FilterColumn column;
            column.sql = QuoteIdent(all_column_names[source_col]);
            column.max_params = FIREBIRD_MAX_PARAMS - MinValue(extra_params, FIREBIRD_MAX_PARAMS);
            column.ascii_only = none_ascii;
            if (column_descs && source_col < column_descs->size()) {
                column.desc = &(*column_descs)[source_col];
                if (IsDecfloatType(column.desc->sqltype)) {
                    column.sql = "CAST(" + column.sql + " AS VARCHAR(64))";
                }
            }
            CollectPrefixBounds(column, filter);
            const auto translated = TranslateFilter(column, filter, r.params);
            if (!translated.sql.empty()) {
                conds.push_back("(" + translated.sql + ")");
                r.pushed_filter_sql.push_back(translated.sql);
            }
            if (!translated.exact) {
                AddScanFilters(column, projected_col, filter, r.scan_filters);
            }
            if (!translated.exact || translated.sql.empty()) {
                r.residual_filter_indices.push_back(filter_idx);
                r.residual_filter_reasons.push_back(column.none_refused ? "NONE_CHARSET" : "UNSUPPORTED_OP");
            } else if (column.none_refused || column.text_refused) {
                // An optional part (an IN list, an OR) was left to DuckDB, which
                // compares it byte by byte, while the rest was pushed.
                r.residual_filter_indices.push_back(filter_idx);
                r.residual_filter_reasons.push_back(column.none_refused ? "NONE_CHARSET" : "UNSUPPORTED_OP");
            }
            ++filter_idx;
        }
        if (!conds.empty()) {
            sql << " WHERE ";
            for (size_t i = 0; i < conds.size(); ++i) {
                if (i) sql << " AND ";
                sql << conds[i];
            }
        }
    }

    // --- Partition predicate (parallel scan) --------------------------------
    // Injected by the scanner once per worker. The text is built locally
    // from integers only ("pk >= a AND pk <= b", or RDB$DB_KEY bounds with
    // MAKE_DBKEY(relation id, record number)) so no escaping is needed.
    if (!extra_predicate.empty()) {
        if (sql.str().find(" WHERE ") == std::string::npos) {
            sql << " WHERE ";
        } else {
            sql << " AND ";
        }
        sql << "(" << extra_predicate << ")";
    }

    // --- LIMIT / OFFSET pushdown --------------------------------------------
    // Firebird >= 1.5 uses `ROWS N` for top-N and `ROWS m TO n` (1-based,
    // inclusive) for offset+limit. We never emit offset without limit —
    // FirebirdScanBind rejects that combination at bind time so the caller
    // sees an actionable error instead of an over-fetch.
    //
    // A ROWS clause is only deterministic across pages when paired with a
    // server-side ORDER BY. The caller (firebird_scanner.cpp) is
    // responsible for determining a safe order column BEFORE calling
    // Build with a valid `limit` — pagination_order_by must be non-empty
    // whenever `limit` is valid. If no safe order exists, the caller must
    // not set `limit` at all here (it applies the slice locally instead).
    if (limit.IsValid()) {
        D_ASSERT(!pagination_order_by.empty());
        sql << " ORDER BY " << pagination_order_by;
        if (offset.IsValid()) {
            const idx_t start = offset.GetIndex() + 1;       // 1-based
            const idx_t end   = offset.GetIndex() + limit.GetIndex();
            sql << " ROWS " << start << " TO " << end;
        } else {
            sql << " ROWS " << limit.GetIndex();
        }
    }

    r.sql = sql.str();
    return r;
}

} // namespace duckdb
