#pragma once

#include "duckdb.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context_state.hpp"

#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {

// Telemetry record for the last remote Firebird query *attempted* by this
// ClientContext. The capture point lives in the scanner just before
// OpenCursor, so this is the "last SQL we tried to send" - if OpenCursor
// itself raises, firebird_last_query() will still surface the attempted
// SQL. Timings / rows_read / connection_id / error status are Chunk C+.
struct FirebirdQueryTelemetry {
    std::string remote_sql;
    std::vector<std::string> binds_redacted;
    std::string table_name;
    std::vector<std::string> projected_columns;
    std::vector<std::string> pushed_filters;
    std::vector<std::string> residual_filters;
    int64_t rows_read = 0;
    // G5 — ESTIMATE of Firebird payload bytes pulled by this query:
    // rows_read x XSQLDA row width (sum of the per-column descriptor
    // buffer sizes, fixed at prepare time) + actual BLOB segment bytes
    // read. fbclient exposes no wire-traffic meter, so this is a payload
    // estimate for network budgeting — protocol headers, prepare/bind
    // round-trips and paging metadata are NOT included. See
    // FirebirdStatement::RowWidthBytes()/BytesRead().
    int64_t bytes_read_estimate = 0;
    int64_t firebird_time_us = 0;
    int64_t total_time_us = 0;
    int64_t connection_id = -1;
    bool connection_reused = false;
    bool parallel_scan = false;
    int32_t partitions = 1;
    // How the partitions of this scan relate transactionally:
    //   "serial"      - one partition, one transaction (nothing to share);
    //   "shared"      - every partition read one Firebird snapshot
    //                   (isc_tpb_at_snapshot_number, Firebird 4+);
    //   "independent" - each partition used its own read-committed
    //                   transaction (Firebird 3, or the shared snapshot
    //                   could not be established);
    //   "transaction" - the scan read the snapshot of its DuckDB transaction
    //                   (ATTACH with firebird_transaction_snapshot, FB4+).
    std::string snapshot_mode = "serial";
    // How the table was split: "none" (one partition), "pk" (PK ranges)
    // or "dbkey" (RDB$DB_KEY ranges, partition_by = 'dbkey').
    std::string partition_method = "none";
    // What the record is: "scan" (firebird_scan / an ATTACH table),
    // "query" (firebird_query), "execute" (firebird_execute), "insert"
    // (INSERT INTO an ATTACH table).
    std::string operation = "scan";
    // Writes only (empty = SQL NULL for reads): "row" (one execution per
    // row) or "batch" (Firebird 4+ IBatch).
    std::string write_mode;
    // Writes only: executions (statement runs, source rows or inserted
    // rows); -1 = SQL NULL.
    int64_t rows_written = -1;
    // Writes only: rows inserted + updated + deleted as Firebird reports
    // them; -1 = SQL NULL (not counted, or not reported for the mode).
    int64_t rows_affected = -1;
    // Pushdown explainability (Phase 4 #3). limit_pushed / offset_pushed
    // mirror the ROWS clause actually emitted to Firebird; invalid
    // (optional_idx default) means no paging was pushed and the column
    // surfaces as SQL NULL. not_pushed_reasons carries one coarse reason
    // per residual filter (NONE_CHARSET / UNSUPPORTED_OP / TEXT_IN_BYTEWISE /
    // ROWID_OR_INVALID_COLUMN / UNSUPPORTED_PROJECTION_MAPPING), parallel
    // to residual_filters.
    optional_idx limit_pushed;
    optional_idx offset_pushed;
    std::vector<std::string> not_pushed_reasons;
    timestamp_t captured_at = timestamp_t(0);
    // Empty string when the scan ran cleanly; set to the exception text
    // when OpenCursor or Fetch raised. The "last query attempted" slot
    // stays populated so callers can correlate the failed SQL with the
    // error text.
    std::string error_message;
    bool valid = false;
    // Which record this is (RecordQuery numbers them from 1), so a write
    // whose outcome is only known later (a commit) can find it again.
    uint64_t seq = 0;
};

// Per-ClientContext observability state. Registered on demand via
// ClientContext::registered_state->GetOrCreate<FirebirdObservabilityState>(KEY).
//
// PM directive (Chunk A review): this state must NOT be process-wide.
// Each DuckDB connection / session gets its own telemetry slot so the
// last query of one session never leaks into another's
// firebird_last_query() result.
//
// Future redaction policy (NOT yet implemented in Chunk A/B):
//   * SET firebird_observability_redaction = 'strict' | 'debug'
//   * strict (default): numeric/temporal also redacted by category
//   * debug: surface raw values for diagnostics
class FirebirdObservabilityState : public ClientContextState {
public:
    static constexpr const char *KEY = "firebird.observability";

    FirebirdQueryTelemetry GetLastQuery() const;
    // Chunk E: snapshot the ring buffer most-recent-first. Empty when the
    // log is disabled (size = 0) or has never been written to.
    std::vector<FirebirdQueryTelemetry> SnapshotLog() const;
    // Push a new record into the slot. When log_size > 0 the record is
    // also appended to the ring buffer; the buffer is trimmed (oldest
    // dropped) until it fits log_size. log_size = 0 disables logging
    // and clears any leftover entries so the off state is truly empty.
    // Returns the record's seq.
    uint64_t RecordQuery(const FirebirdQueryTelemetry &rec, int64_t log_size);
    // A failure's record made after the fact (an INSERT's, when it ends):
    // like RecordQuery, with rec complete (its error_message is
    // sanitized here), except that when the current record is newer than
    // since_seq and carries an error, that record stays current: the
    // statement's first failure stays in firebird_last_query(), and rec
    // goes to the ring buffer only. Returns rec's seq.
    uint64_t RecordFailureAfter(const FirebirdQueryTelemetry &rec, int64_t log_size, uint64_t since_seq);
    // The seq of the newest record (0 before the first).
    uint64_t CurrentSeq() const;

    // Chunk C - cumulative metrics for the *current* last_ record.
    // Each also updates that record's ring-buffer entry, found by seq: the
    // newest entry may be a newer record (RecordFailureAfter), which these
    // never touch.
    // Each method grabs the same mutex as RecordQuery; the cost per call
    // is one uncontended lock, called once per fetched chunk (not per
    // row), so it stays off the hot path even for million-row scans.
    void AddRows(int64_t n);
    // G5 — fold a drained bytes_read_estimate delta (statement-level
    // row-width x fetches + BLOB segment bytes) into the current record.
    // Mirrors AddRows: also updates the newest ring-buffer entry so
    // firebird_query_log() shows in-flight totals.
    void AddBytes(int64_t bytes);
    void AddFirebirdTimeUs(int64_t us);
    void UpdateTotalTimeUs();
    // For a record made after the fact (an INSERT records itself when it
    // ends): the wall time it measured itself.
    void SetTotalTimeUs(int64_t us);
    void SetError(const std::string &msg);
    // For an interrupt: records msg only when the query has no error yet.
    // DuckDB interrupts a query itself when one of its pipelines fails
    // (Executor::PushError), so the cancel watcher also cancels the
    // calls of the other pipelines; their interrupt must not replace the
    // error that stopped the query.
    void SetErrorIfEmpty(const std::string &msg);
    // Writes: the final (or in-flight) counts and mode of the current record.
    void SetWriteResult(const std::string &write_mode, int64_t rows_written, int64_t rows_affected);
    // Writes that asked for batches (batch_size > 0) and ran one row at a
    // time: why, as the current record's one not_pushed_reasons entry
    // ("batch: <reason>").
    void SetWriteNote(const std::string &note);
    // A write whose rows were not kept after it recorded itself (its
    // commit failed): the record numbered seq, wherever it is now (the
    // current record, the ring buffer, or both), gets the error,
    // rows_written = 0, and rows_affected = 0 when counted. A record
    // already gone is left alone.
    void FailWrite(uint64_t seq, const std::string &msg);

private:
    mutable std::mutex lock_;
    FirebirdQueryTelemetry last_;
    // Ring buffer for firebird_query_log(). Push-back / pop-front,
    // bounded by the current `firebird_query_log_size` setting at
    // RecordQuery time. std::deque keeps the head/tail O(1).
    std::deque<FirebirdQueryTelemetry> log_;
    // Wall-clock origin for total_time_us. Reset on RecordQuery so
    // every new query gets a fresh clock; UpdateTotalTimeUs computes
    // (now - start_) and stamps last_.total_time_us. Under parallel
    // scan multiple workers update through the same lock, so the
    // surfaced value reflects "scan still in progress" if read mid-flight
    // and "wall time of the slowest partition" once everything settles.
    std::chrono::steady_clock::time_point start_;
    uint64_t seq_ = 0;
    // The ring-buffer entry of last_ (same seq), or null when the log has
    // none (off, or trimmed away). Called with lock_ held.
    FirebirdQueryTelemetry *CurrentLogEntry();
};

// Fetch (or create) the observability state attached to this ClientContext.
// Always returns a non-null shared_ptr; lifetime is tied to the context.
shared_ptr<FirebirdObservabilityState> GetObservabilityState(ClientContext &ctx);

// Starts the telemetry record of a write (firebird_execute or INSERT into
// an ATTACH table): operation "execute" or "insert", the SQL as prepared,
// write_mode "row" until the caller sets the result.
// Returns the record's seq (see FirebirdObservabilityState::FailWrite).
uint64_t RecordFirebirdWrite(ClientContext &ctx, const std::string &sql, const std::string &operation,
                             const std::string &table_name, int64_t connection_id);
// The record RecordFirebirdWrite starts, for a caller that fills it in
// before recording it (see RecordFailureAfter).
FirebirdQueryTelemetry MakeFirebirdWriteRecord(const std::string &sql, const std::string &operation,
                                               const std::string &table_name, int64_t connection_id);

// The query log size the session has set (firebird_query_log_size).
int64_t FirebirdQueryLogSize(ClientContext &ctx);

// G1 observability wave — react to a scan that has residual (not pushed)
// filters, according to the firebird_unpushed_mode session setting:
//
//   'silent' (default) — no-op, returns immediately;
//   'warn'             — emits a warning through DuckDB's native logging
//                        channel (the same mechanism the engine uses for
//                        its own deprecation notices; the DuckDB CLI prints
//                        it to the console out of the box);
//   'error'            — throws InvalidInputException with an actionable
//                        per-reason message (count, codes, remedies).
//
// `reasons` is the scan's not_pushed_reasons set. The caller (scanner)
// guards this with a once-per-query atomic and only calls it when
// `reasons` is non-empty, so the silent path costs nothing per row or per
// partition. An unknown setting value throws InvalidInputException as soon
// as there is something to report — a typo must not silently disable the
// guard the user asked for.
void HandleUnpushedFilters(ClientContext &ctx,
                           const std::vector<std::string> &reasons);

// The residual_filters entry of a complex filter the scan left to DuckDB,
// for its reason in not_pushed_reasons.
inline std::string ComplexFilterPlaceholder(const std::string &reason) {
    return reason == "TEXT_IN_BYTEWISE" ? "complex_filter[text_in]" : "complex_filter[none_gated]";
}

// Redact a single bind value for surface in observability output.
//
// PM-approved Phase 1 policy:
//   * NULL                                       -> "<null>"
//   * VARCHAR / CHAR / BLOB                      -> "<text:redacted>"
//     (length intentionally not exposed - it can proxy for sensitive
//     content such as CPF length, e-mail length).
//   * Numeric / temporal / boolean               -> raw Value::ToString()
std::string RedactBindValue(const Value &v);

// Sanitize an exception string before surfacing it through
// firebird_last_query().error_message. Strips obvious credential
// patterns ("password=...", "scheme://user:pass@host") so a raised
// libfbclient diagnostic that happened to echo a connection string
// cannot leak the password.
std::string SanitizeErrorMessage(std::string msg);

// G2 (none_pushdown) — make a telemetry string safe for DuckDB VARCHAR
// Value construction. Pushed `=` / IN filters on CHARACTER SET NONE
// columns intentionally carry non-UTF-8 bytes (the re-encoded storage
// bytes behind a charset introducer), and `Value(std::string)` validates
// UTF-8 and would throw. Valid UTF-8 sequences pass through byte-identical
// (normal SQL is untouched); every byte that is not part of a valid UTF-8
// sequence is escaped as `\xNN` (literal backslash, 'x', two hex digits),
// so the display form still shows exactly which bytes went to the server.
// The wire SQL itself is NOT touched — Firebird receives the real bytes.
std::string MakeTelemetrySafeUtf8(const std::string &in);

// firebird_last_query() table function. Returns at most one row, with the
// most recently captured FirebirdQueryTelemetry FOR THIS CONNECTION.
// Empty result when no query has been captured yet on this context.
TableFunction GetFirebirdLastQueryFunction();

// firebird_query_log() table function. Returns 0..N rows from the
// per-ClientContext ring buffer, most-recent-first. Opt-in via
// `SET firebird_query_log_size = N`; default 0 disables the log.
TableFunction GetFirebirdQueryLogFunction();

} // namespace duckdb
