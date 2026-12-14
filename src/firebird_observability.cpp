#include "firebird_observability.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"

#include <algorithm>
#include <map>
#include <regex>
#include <sstream>

namespace duckdb {

// ---------------------------------------------------------------------------
//  Per-ClientContext state
// ---------------------------------------------------------------------------
//
// PM directive (Chunk A review): observability must be scoped to a
// DuckDB connection, not process-wide. The state lives in the context's
// RegisteredStateManager so its lifetime ends with the connection and
// one session never reads another's last query.

FirebirdQueryTelemetry FirebirdObservabilityState::GetLastQuery() const {
    std::lock_guard<std::mutex> g(lock_);
    return last_;
}

uint64_t FirebirdObservabilityState::RecordQuery(const FirebirdQueryTelemetry &rec,
                                                  int64_t log_size) {
    std::lock_guard<std::mutex> g(lock_);
    last_ = rec;
    last_.valid = true;
    last_.seq = ++seq_;
    // G2 (none_pushdown): pushed NONE-column filters / remote SQL may
    // intentionally contain non-UTF-8 bytes (re-encoded literals). DuckDB
    // Value construction validates UTF-8, so escape invalid bytes for
    // display before the record is stored. See MakeTelemetrySafeUtf8.
    last_.remote_sql = MakeTelemetrySafeUtf8(last_.remote_sql);
    for (auto &f : last_.pushed_filters) {
        f = MakeTelemetrySafeUtf8(f);
    }
    start_ = std::chrono::steady_clock::now();

    if (log_size <= 0) {
        // Logging disabled: drop any leftover entries so the off state
        // is truly empty even if the user toggled the setting mid-session.
        log_.clear();
        return last_.seq;
    }
    log_.push_back(last_);
    while (log_.size() > static_cast<size_t>(log_size)) {
        log_.pop_front();
    }
    return last_.seq;
}

uint64_t FirebirdObservabilityState::RecordFailureAfter(const FirebirdQueryTelemetry &rec, int64_t log_size,
                                                        uint64_t since_seq) {
    FirebirdQueryTelemetry r = rec;
    r.error_message = SanitizeErrorMessage(r.error_message);
    r.remote_sql = MakeTelemetrySafeUtf8(r.remote_sql);
    for (auto &f : r.pushed_filters) {
        f = MakeTelemetrySafeUtf8(f);
    }
    std::lock_guard<std::mutex> g(lock_);
    r.valid = true;
    r.seq = ++seq_;
    const bool keep_current = last_.valid && last_.seq > since_seq && !last_.error_message.empty();
    if (!keep_current) {
        last_ = r;
        start_ = std::chrono::steady_clock::now();
    }
    if (log_size <= 0) {
        log_.clear();
        return r.seq;
    }
    log_.push_back(r);
    while (log_.size() > static_cast<size_t>(log_size)) {
        log_.pop_front();
    }
    return r.seq;
}

FirebirdQueryTelemetry *FirebirdObservabilityState::CurrentLogEntry() {
    if (!last_.valid) {
        return nullptr;
    }
    // Entries are in seq order; the current record's is usually the last.
    for (auto it = log_.rbegin(); it != log_.rend(); ++it) {
        if (it->seq == last_.seq) {
            return &*it;
        }
        if (it->seq < last_.seq) {
            break;
        }
    }
    return nullptr;
}

uint64_t FirebirdObservabilityState::CurrentSeq() const {
    std::lock_guard<std::mutex> g(lock_);
    return seq_;
}

std::vector<FirebirdQueryTelemetry> FirebirdObservabilityState::SnapshotLog() const {
    std::lock_guard<std::mutex> g(lock_);
    // Most-recent-first.
    std::vector<FirebirdQueryTelemetry> out(log_.rbegin(), log_.rend());
    return out;
}

void FirebirdObservabilityState::AddRows(int64_t n) {
    std::lock_guard<std::mutex> g(lock_);
    last_.rows_read += n;
    // Mirror the metric onto the current record's ring-buffer entry so
    // firebird_query_log() reflects the in-flight totals for the
    // current query. Other entries are frozen.
    if (auto *entry = CurrentLogEntry()) {
        entry->rows_read = last_.rows_read;
    }
}

void FirebirdObservabilityState::AddBytes(int64_t bytes) {
    std::lock_guard<std::mutex> g(lock_);
    last_.bytes_read_estimate += bytes;
    if (auto *entry = CurrentLogEntry()) {
        entry->bytes_read_estimate = last_.bytes_read_estimate;
    }
}

void FirebirdObservabilityState::AddFirebirdTimeUs(int64_t us) {
    std::lock_guard<std::mutex> g(lock_);
    last_.firebird_time_us += us;
    if (auto *entry = CurrentLogEntry()) {
        entry->firebird_time_us = last_.firebird_time_us;
    }
}

void FirebirdObservabilityState::UpdateTotalTimeUs() {
    std::lock_guard<std::mutex> g(lock_);
    auto now = std::chrono::steady_clock::now();
    last_.total_time_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now - start_).count();
    if (auto *entry = CurrentLogEntry()) {
        entry->total_time_us = last_.total_time_us;
    }
}

void FirebirdObservabilityState::SetTotalTimeUs(int64_t us) {
    std::lock_guard<std::mutex> g(lock_);
    last_.total_time_us = us;
    if (auto *entry = CurrentLogEntry()) {
        entry->total_time_us = us;
    }
}

void FirebirdObservabilityState::SetError(const std::string &msg) {
    auto sanitized = SanitizeErrorMessage(msg);
    std::lock_guard<std::mutex> g(lock_);
    last_.error_message = sanitized;
    // Mirror the sanitized error onto the current record's ring-buffer
    // entry so firebird_query_log() never carries a raw exception text
    // when the user has the log enabled.
    if (auto *entry = CurrentLogEntry()) {
        entry->error_message = sanitized;
    }
}

void FirebirdObservabilityState::SetErrorIfEmpty(const std::string &msg) {
    auto sanitized = SanitizeErrorMessage(msg);
    std::lock_guard<std::mutex> g(lock_);
    if (!last_.error_message.empty()) {
        return;
    }
    last_.error_message = sanitized;
    auto *entry = CurrentLogEntry();
    if (entry && entry->error_message.empty()) {
        entry->error_message = sanitized;
    }
}

void FirebirdObservabilityState::SetWriteResult(const std::string &write_mode, int64_t rows_written,
                                                int64_t rows_affected) {
    std::lock_guard<std::mutex> g(lock_);
    last_.write_mode = write_mode;
    last_.rows_written = rows_written;
    last_.rows_affected = rows_affected;
    if (auto *entry = CurrentLogEntry()) {
        entry->write_mode = write_mode;
        entry->rows_written = rows_written;
        entry->rows_affected = rows_affected;
    }
}

void FirebirdObservabilityState::SetWriteNote(const std::string &note) {
    std::lock_guard<std::mutex> g(lock_);
    last_.not_pushed_reasons = {note};
    if (auto *entry = CurrentLogEntry()) {
        entry->not_pushed_reasons = {note};
    }
}

void FirebirdObservabilityState::FailWrite(uint64_t seq, const std::string &msg) {
    auto sanitized = SanitizeErrorMessage(msg);
    std::lock_guard<std::mutex> g(lock_);
    if (last_.seq == seq) {
        last_.error_message = sanitized;
        last_.rows_written = 0;
        if (last_.rows_affected > 0) {
            last_.rows_affected = 0;
        }
    }
    for (auto &entry : log_) {
        if (entry.seq == seq) {
            entry.error_message = sanitized;
            entry.rows_written = 0;
            if (entry.rows_affected > 0) {
                entry.rows_affected = 0;
            }
        }
    }
}

int64_t FirebirdQueryLogSize(ClientContext &ctx) {
    Value v;
    if (ctx.TryGetCurrentSetting("firebird_query_log_size", v) && !v.IsNull()) {
        return v.GetValue<int64_t>();
    }
    return 0;
}

FirebirdQueryTelemetry MakeFirebirdWriteRecord(const std::string &sql, const std::string &operation,
                                               const std::string &table_name, int64_t connection_id) {
    FirebirdQueryTelemetry rec;
    rec.remote_sql = sql;
    rec.table_name = table_name;
    rec.operation = operation;
    rec.write_mode = "row";
    rec.rows_written = 0;
    rec.partitions = 1;
    rec.connection_id = connection_id;
    rec.captured_at = Timestamp::GetCurrentTimestamp();
    return rec;
}

uint64_t RecordFirebirdWrite(ClientContext &ctx, const std::string &sql, const std::string &operation,
                             const std::string &table_name, int64_t connection_id) {
    return GetObservabilityState(ctx)->RecordQuery(MakeFirebirdWriteRecord(sql, operation, table_name, connection_id),
                                                   FirebirdQueryLogSize(ctx));
}

shared_ptr<FirebirdObservabilityState> GetObservabilityState(ClientContext &ctx) {
    return ctx.registered_state->GetOrCreate<FirebirdObservabilityState>(
        FirebirdObservabilityState::KEY);
}

// ---------------------------------------------------------------------------
//  firebird_unpushed_mode — residual-filter guard (G1 observability wave)
// ---------------------------------------------------------------------------
//
// The scanner calls HandleUnpushedFilters once per scan when a scan ends up
// with residual (not pushed) filters — the same codes telemetry surfaces in
// not_pushed_reasons. The codes are a stable API; the table below only adds
// a human-facing remedy on top of each one.

static const char *RemedyForReason(const std::string &reason) {
    if (reason == "NONE_CHARSET") {
        return "columns declared CHARACTER SET NONE push text filters with "
               "ASCII constants only, or under none_encoding='strict' or, "
               "for '=' / IN on CHAR / VARCHAR, with the none_pushdown=true "
               "opt-in - ranges, LIKE and NOT IN with other characters are "
               "always transcoded client-side";
    }
    if (reason == "TEXT_IN_BYTEWISE") {
        return "a text IN list the scan can't send whole (too many values, "
               "or a value the connection can't send for this column) is "
               "compared by DuckDB byte by byte, so rows equal only by the "
               "column's collation or by trailing spaces are missing; split "
               "a long list, otherwise use firebird_query";
    }
    if (reason == "UNSUPPORTED_OP") {
        return "the filter operator/shape/constant type has no Firebird SQL "
               "translation yet; simplify the predicate or accept "
               "DuckDB-side filtering";
    }
    if (reason == "ROWID_OR_INVALID_COLUMN") {
        return "the filter targets the virtual rowid or a column outside "
               "the resolved schema; filter on real columns instead";
    }
    if (reason == "UNSUPPORTED_PROJECTION_MAPPING") {
        return "the filter's projected column could not be mapped back to "
               "a source column; check the query's column list";
    }
    return "unknown reason; inspect firebird_last_query()";
}

void HandleUnpushedFilters(ClientContext &ctx,
                           const std::vector<std::string> &reasons) {
    // Load the mode. A missing setting (a stripped-down embed that never
    // registered the option) behaves exactly like 'silent'.
    std::string mode = "silent";
    Value setting_val;
    if (ctx.TryGetCurrentSetting("firebird_unpushed_mode", setting_val) &&
        !setting_val.IsNull()) {
        mode = StringUtil::Lower(setting_val.ToString());
    }
    if (mode == "silent") {
        return;
    }
    if (mode != "warn" && mode != "error") {
        // Fail loud rather than silently ignoring a typo'd value: the
        // user believes a guard is armed when it is not. This only ever
        // fires when residual filters exist, i.e. when the mode matters.
        throw InvalidInputException(
            "firebird_unpushed_mode='%s' is not valid; use 'silent', "
            "'warn' or 'error'", mode);
    }

    // Count occurrences per code, preserving first-seen order so the
    // message is deterministic across parallel workers.
    std::vector<std::string> order;
    std::map<std::string, idx_t> counts;
    for (const auto &reason : reasons) {
        if (counts.find(reason) == counts.end()) {
            order.push_back(reason);
        }
        ++counts[reason];
    }

    std::ostringstream msg;
    msg << "firebird_unpushed_mode='" << mode << "': this scan kept "
        << reasons.size() << " filter(s) in DuckDB instead of pushing them "
                           "down to Firebird.";
    for (const auto &reason : order) {
        msg << " " << reason << " (" << counts[reason]
            << "): " << RemedyForReason(reason) << ".";
    }
    msg << " Verify with firebird_explain_pushdown() / "
           "firebird_last_query(). Reset with SET firebird_unpushed_mode = "
           "'silent'.";

    if (mode == "error") {
        throw InvalidInputException(msg.str());
    }
    // 'warn': DuckDB's native warning channel — the exact mechanism the
    // engine itself uses for deprecation notices (see
    // duckdb/logging/logger.hpp, DUCKDB_LOG_WARNING). The DuckDB CLI
    // registers a stdout log storage at LOG_WARNING level, so the warning
    // prints to the console out of the box; embedded hosts receive it
    // through the logging subsystem, and can promote it to an error with
    // warnings_as_errors. Limitation: hosts that never enable logging
    // (default NopLogger) do not see the warning — that is DuckDB's
    // platform behaviour, not something the extension can bypass without
    // falling back to raw Printer output.
    DUCKDB_LOG_WARNING(ctx, msg.str());
}

// ---------------------------------------------------------------------------
//  Redaction
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
//  Telemetry-safe UTF-8 (G2 none_pushdown)
// ---------------------------------------------------------------------------
//
// Walks the input as UTF-8. Valid sequences are copied byte-identical;
// any byte that starts an invalid sequence is emitted as `\xNN`. This
// keeps firebird_last_query() / firebird_query_log() /
// firebird_explain_pushdown() renderable (DuckDB validates VARCHAR on
// Value construction) while still showing the exact bytes that were sent
// to Firebird for re-encoded NONE-column literals.

std::string MakeTelemetrySafeUtf8(const std::string &in) {
    // Fast path: pure ASCII / already-valid UTF-8 is by far the common
    // case for every filter the extension pushes.
    bool all_valid = true;
    for (unsigned char c : in) {
        if (c >= 0x80) {
            all_valid = false;
            break;
        }
    }
    if (all_valid) return in;

    std::string out;
    out.reserve(in.size() + 8);
    const auto cont = [&](size_t i) {
        return (static_cast<unsigned char>(in[i]) & 0xC0) == 0x80;
    };
    size_t i = 0;
    while (i < in.size()) {
        const unsigned char lead = static_cast<unsigned char>(in[i]);
        size_t len = 0;
        uint32_t cp = 0;
        if (lead < 0x80) {
            len = 1;
            cp = lead;
        } else if ((lead & 0xE0) == 0xC0 && i + 1 < in.size() && cont(i + 1)) {
            len = 2;
            cp = (lead & 0x1F) << 6 | (in[i + 1] & 0x3F);
        } else if ((lead & 0xF0) == 0xE0 && i + 2 < in.size() &&
                   cont(i + 1) && cont(i + 2)) {
            len = 3;
            cp = (lead & 0x0F) << 12 | (in[i + 1] & 0x3F) << 6 |
                 (in[i + 2] & 0x3F);
        } else if ((lead & 0xF8) == 0xF0 && i + 3 < in.size() &&
                   cont(i + 1) && cont(i + 2) && cont(i + 3)) {
            len = 4;
            cp = (lead & 0x07) << 18 | (in[i + 1] & 0x3F) << 12 |
                 (in[i + 2] & 0x3F) << 6 | (in[i + 3] & 0x3F);
        }
        // Reject overlong / surrogate / out-of-range forms as invalid.
        static const uint32_t kMinCp[] = {0, 1, 0x80, 0x800, 0x10000};
        const bool valid =
            len != 0 && cp >= kMinCp[len] && cp <= 0x10FFFF &&
            !(cp >= 0xD800 && cp <= 0xDFFF);
        if (valid) {
            out.append(in, i, len);
            i += len;
        } else {
            const char hex[] = "0123456789ABCDEF";
            out += '\\';
            out += 'x';
            out += hex[(lead >> 4) & 0xF];
            out += hex[lead & 0xF];
            i += 1;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
//  Error-message sanitizer
// ---------------------------------------------------------------------------
//
// Defensive layer (PM Chunk C finding media). libfbclient diagnostics
// commonly carry SQL/identifiers but, in some failure modes, can echo
// fragments of a connection string. Strip the two obvious credential
// patterns before the error reaches firebird_last_query().error_message
// or the ring buffer:
//   * "password=..." (case-insensitive) up to the next separator
//   * "scheme://user:pass@host" -> user:pass replaced with <redacted>
// Anything else flows through unchanged - we deliberately do NOT try to
// guess additional shapes here; that would risk over-redacting legitimate
// error text (table names, IDs, dates) and hurt debuggability.

std::string SanitizeErrorMessage(std::string msg) {
    try {
        static const std::regex pw_re(
            R"((password\s*=\s*)[^\s;'"]*)",
            std::regex_constants::icase);
        msg = std::regex_replace(msg, pw_re, "$1<redacted>");
        static const std::regex up_re(R"((://)[^/@\s:]+:[^/@\s]+(@))");
        msg = std::regex_replace(msg, up_re, "$1<redacted>$2");
    } catch (...) {
        // Regex implementations differ across platforms; we never want
        // sanitization to swallow the error path itself.
    }
    return msg;
}

std::string RedactBindValue(const Value &v) {
    if (v.IsNull()) {
        return "<null>";
    }
    switch (v.type().id()) {
    case LogicalTypeId::VARCHAR:
    case LogicalTypeId::CHAR:
    case LogicalTypeId::BLOB:
        return "<text:redacted>";
    default:
        return v.ToString();
    }
}

// ---------------------------------------------------------------------------
//  firebird_last_query() — table function
// ---------------------------------------------------------------------------
//
// Output schema (one row, or zero rows when nothing has been captured yet):
//
//   remote_sql         VARCHAR
//   binds              VARCHAR[]
//   table_name         VARCHAR
//   projected_columns  VARCHAR[]
//   pushed_filters     VARCHAR[]
//   residual_filters   VARCHAR[]
//   rows_read          BIGINT
//   firebird_time_us   BIGINT
//   total_time_us      BIGINT
//   connection_id      BIGINT
//   connection_reused  BOOLEAN
//   parallel_scan      BOOLEAN
//   partitions         INTEGER
//   captured_at        TIMESTAMP
//   error_message      VARCHAR   - empty when scan ran cleanly
//   limit_pushed        BIGINT    - SQL NULL when no ROWS was pushed
//   offset_pushed       BIGINT    - SQL NULL when no ROWS was pushed
//   not_pushed_reasons  VARCHAR[]
//   bytes_read_estimate BIGINT    - G5 payload-bytes estimate (rows x
//                                   XSQLDA width + BLOB segments)
//   snapshot_mode       VARCHAR   - 'serial' | 'shared' | 'independent' | 'transaction'
//   partition_method    VARCHAR   - 'none' | 'pk' | 'dbkey'
//   operation           VARCHAR   - 'scan' | 'query' | 'execute' | 'insert'
//   write_mode          VARCHAR   - writes: 'row' | 'batch'; NULL for reads
//   rows_written        BIGINT    - writes: executions; NULL for reads
//   rows_affected       BIGINT    - writes: Firebird's record counts; NULL
//                                   for reads or when not counted

// Forward declarations - shared by firebird_last_query() and
// firebird_query_log() below.
#ifdef FIREBIRD_DUCKDB_V2
static void TelemetrySchema(vector<Identifier> &names,  // v2.0: Identifier names
#else
static void TelemetrySchema(vector<string> &names,
#endif

                             vector<LogicalType> &types);
static void EmitTelemetryRow(DataChunk &output, idx_t row,
                              const FirebirdQueryTelemetry &t);

struct LastQueryBindData : public TableFunctionData {};

struct LastQueryGlobalState : public GlobalTableFunctionState {
    bool emitted = false;
    FirebirdQueryTelemetry snapshot;
    idx_t MaxThreads() const override { return 1; }
};

static unique_ptr<FunctionData>
LastQueryBind(ClientContext &, TableFunctionBindInput &,
              vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
              vector<Identifier> &names) {  // v2.0: Identifier names
#else
              vector<string> &names) {
#endif
    TelemetrySchema(names, return_types);
    return make_uniq<LastQueryBindData>();
}

static unique_ptr<GlobalTableFunctionState>
LastQueryInitGlobal(ClientContext &context, TableFunctionInitInput &) {
    auto g = make_uniq<LastQueryGlobalState>();
    auto st = GetObservabilityState(context);
    g->snapshot = st->GetLastQuery();
    return std::move(g);
}

static Value VarcharList(const std::vector<std::string> &xs) {
    vector<Value> vals;
    vals.reserve(xs.size());
    for (auto &s : xs) {
        vals.emplace_back(Value(s));
    }
    return Value::LIST(LogicalType::VARCHAR, std::move(vals));
}

// Emit one FirebirdQueryTelemetry into the output chunk at index `row`.
// Shared by firebird_last_query() and firebird_query_log() to keep the
// 21-column schema in lockstep.
static void EmitTelemetryRow(DataChunk &output, idx_t row,
                              const FirebirdQueryTelemetry &t) {
    output.data[0].SetValue(row, Value(t.remote_sql));
    output.data[1].SetValue(row, VarcharList(t.binds_redacted));
    output.data[2].SetValue(row, Value(t.table_name));
    output.data[3].SetValue(row, VarcharList(t.projected_columns));
    output.data[4].SetValue(row, VarcharList(t.pushed_filters));
    output.data[5].SetValue(row, VarcharList(t.residual_filters));
    output.data[6].SetValue(row, Value::BIGINT(t.rows_read));
    output.data[7].SetValue(row, Value::BIGINT(t.firebird_time_us));
    output.data[8].SetValue(row, Value::BIGINT(t.total_time_us));
    output.data[9].SetValue(row, Value::BIGINT(t.connection_id));
    output.data[10].SetValue(row, Value::BOOLEAN(t.connection_reused));
    output.data[11].SetValue(row, Value::BOOLEAN(t.parallel_scan));
    output.data[12].SetValue(row, Value::INTEGER(t.partitions));
    output.data[13].SetValue(row, Value::TIMESTAMP(t.captured_at));
    output.data[14].SetValue(row, Value(t.error_message));
    // Phase 4 #3 pushdown explainability. Paging columns surface as SQL
    // NULL (not 0) when no ROWS clause was pushed, so a real limit of 0 is
    // never confused with "no limit".
    output.data[15].SetValue(row, t.limit_pushed.IsValid()
        ? Value::BIGINT(static_cast<int64_t>(t.limit_pushed.GetIndex()))
        : Value(LogicalType::BIGINT));
    output.data[16].SetValue(row, t.offset_pushed.IsValid()
        ? Value::BIGINT(static_cast<int64_t>(t.offset_pushed.GetIndex()))
        : Value(LogicalType::BIGINT));
    output.data[17].SetValue(row, VarcharList(t.not_pushed_reasons));
    // G5 — additive tail column; appended AFTER not_pushed_reasons so the
    // historical 18-column prefix keeps its order (additive schema
    // evolution contract documented in docs/*/function_manual.md).
    output.data[18].SetValue(row, Value::BIGINT(t.bytes_read_estimate));
    // Additive tail column (shared snapshot for partitioned scans).
    output.data[19].SetValue(row, Value(t.snapshot_mode));
    output.data[20].SetValue(row, Value(t.partition_method));
    // Additive tail columns: what the record is, and the write counts.
    output.data[21].SetValue(row, Value(t.operation));
    output.data[22].SetValue(row, t.write_mode.empty() ? Value(LogicalType::VARCHAR) : Value(t.write_mode));
    output.data[23].SetValue(row, t.rows_written < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(t.rows_written));
    output.data[24].SetValue(row, t.rows_affected < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(t.rows_affected));
}

// Returns the canonical (names, types) the two observability table
// functions share. Kept in one place so adding a column never gets out
// of sync between the two.
#ifdef FIREBIRD_DUCKDB_V2
static void TelemetrySchema(vector<Identifier> &names,  // v2.0: Identifier names
#else
static void TelemetrySchema(vector<string> &names,
#endif
                             vector<LogicalType> &types) {
    names = {
        "remote_sql",
        "binds",
        "table_name",
        "projected_columns",
        "pushed_filters",
        "residual_filters",
        "rows_read",
        "firebird_time_us",
        "total_time_us",
        "connection_id",
        "connection_reused",
        "parallel_scan",
        "partitions",
        "captured_at",
        "error_message",
        "limit_pushed",
        "offset_pushed",
        "not_pushed_reasons",
        "bytes_read_estimate",
        "snapshot_mode",
        "partition_method",
        "operation",
        "write_mode",
        "rows_written",
        "rows_affected",
    };
    types = {
        LogicalType::VARCHAR,
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::VARCHAR,
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::BIGINT,
        LogicalType::BIGINT,
        LogicalType::BIGINT,
        LogicalType::BIGINT,
        LogicalType::BOOLEAN,
        LogicalType::BOOLEAN,
        LogicalType::INTEGER,
        LogicalType::TIMESTAMP,
        LogicalType::VARCHAR,
        LogicalType::BIGINT,
        LogicalType::BIGINT,
        LogicalType::LIST(LogicalType::VARCHAR),
        LogicalType::BIGINT,
        LogicalType::VARCHAR,
        LogicalType::VARCHAR,
        LogicalType::VARCHAR,
        LogicalType::VARCHAR,
        LogicalType::BIGINT,
        LogicalType::BIGINT,
    };
}

static void LastQueryFunction(ClientContext &, TableFunctionInput &input,
                              DataChunk &output) {
    auto &g = input.global_state->Cast<LastQueryGlobalState>();
    if (g.emitted || !g.snapshot.valid) {
        output.SetCardinality(0);
        return;
    }
    output.SetCardinality(1);
    EmitTelemetryRow(output, 0, g.snapshot);
    g.emitted = true;
}

TableFunction GetFirebirdLastQueryFunction() {
    TableFunction fn("firebird_last_query",
#ifdef FIREBIRD_DUCKDB_V2
                     FunctionSignature(),
#else
                     {},
#endif
                     LastQueryFunction,
                     LastQueryBind,
                     LastQueryInitGlobal);
    return fn;
}

// ---------------------------------------------------------------------------
//  firebird_query_log() — ring-buffer table function (Chunk E)
// ---------------------------------------------------------------------------
//
// Opt-in via `SET firebird_query_log_size = N`. Default 0 keeps the log
// disabled and returns zero rows. Each captured query (most-recent-first)
// is one row; rotation is per-ClientContext, never process-wide.

struct QueryLogBindData : public TableFunctionData {};

struct QueryLogGlobalState : public GlobalTableFunctionState {
    std::vector<FirebirdQueryTelemetry> snapshot;
    idx_t cursor = 0;
    idx_t MaxThreads() const override { return 1; }
};

static unique_ptr<FunctionData>
QueryLogBind(ClientContext &, TableFunctionBindInput &,
             vector<LogicalType> &return_types,
#ifdef FIREBIRD_DUCKDB_V2
             vector<Identifier> &names) {  // v2.0: Identifier names
#else
             vector<string> &names) {
#endif
    TelemetrySchema(names, return_types);
    return make_uniq<QueryLogBindData>();
}

static unique_ptr<GlobalTableFunctionState>
QueryLogInitGlobal(ClientContext &context, TableFunctionInitInput &) {
    auto g = make_uniq<QueryLogGlobalState>();
    g->snapshot = GetObservabilityState(context)->SnapshotLog();
    return std::move(g);
}

static void QueryLogFunction(ClientContext &, TableFunctionInput &input,
                              DataChunk &output) {
    auto &g = input.global_state->Cast<QueryLogGlobalState>();
    const idx_t target = STANDARD_VECTOR_SIZE;
    idx_t row = 0;
    while (row < target && g.cursor < g.snapshot.size()) {
        EmitTelemetryRow(output, row, g.snapshot[g.cursor++]);
        ++row;
    }
    output.SetCardinality(row);
}

TableFunction GetFirebirdQueryLogFunction() {
    TableFunction fn("firebird_query_log",
#ifdef FIREBIRD_DUCKDB_V2
                     FunctionSignature(),
#else
                     {},
#endif
                     QueryLogFunction,
                     QueryLogBind,
                     QueryLogInitGlobal);
    return fn;
}

} // namespace duckdb
