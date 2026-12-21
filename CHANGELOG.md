# Changelog

## [Unreleased]

## [v1.6.3] - 2026-12-21

### Fixed

- **Windows: a default Firebird install is found without setup** (#150). The
  Firebird installer doesn't add its folder to `PATH`, so `ATTACH` failed with
  "Firebird client library not found" unless `fbclient.dll` was on `PATH`,
  next to the application, or named by `DUCKDB_FIREBIRD_CLIENT_LIBRARY`. After
  `fbclient.dll` and `fbclient_ms.dll`, the extension now also tries
  `%ProgramFiles%\Firebird\Firebird_<N>_0\fbclient.dll` for Firebird 6, 5, 4
  and 3, newest first. When a `fbclient.dll` is there but doesn't load (a
  32-bit one in a 64-bit process, or a missing DLL it needs), the error now
  says why.
- **Wrong rows**: v1.6.2 compared any range bound that ends in a space or has
  a byte below a space byte by byte on a `PAD SPACE` column, ignoring
  `PAD SPACE` and the collation: `C >= 'abc '` missed `'abc'`, and on
  `UNICODE_CI` also `'ABC'`; `C < 'abc '`, `C > 'ABC '`, `C <= 'ABC '` and
  `BETWEEN` were wrong too. Only the range DuckDB makes of a prefix
  `LIKE 'abc %'` (`C >= 'abc '` with its partner `C < 'abc!'`) is now compared
  byte by byte, each bound when it ends in a space or has a byte below a space;
  every other bound goes to Firebird, as on v1.6.1 for every charset but
  `CHARACTER SET NONE` (where v1.6.1 kept text filters in the scan by
  default). A range written by hand as exactly that pair, or that DuckDB
  reduces to it, still gets the `LIKE` answer. An `OR` with such a bound
  (`C = 'a' OR C > 'x '`) now goes to Firebird whole, as other `OR`s of
  comparisons do since v1.6.2.

## [v1.6.2] - 2026-12-14

### Fixed

- **Wrong rows on `CHARACTER SET NONE` text columns**: a filter on a NONE
  `CHAR` / `VARCHAR` column was compared by DuckDB byte by byte, but
  Firebird compares NONE text by byte order with `PAD SPACE`. A row stored
  as `'ABC '` was missing from `C = 'ABC'`, `C IN ('ABC', ...)` and
  `C = 'ABC' OR C = 'X'`, and extra in `C NOT IN ('ABC')`; `C = 'ABC   '`
  returned no row. A filter whose text constants are all ASCII now goes to
  Firebird, without `none_pushdown`: `=`, `<>`, `<`, `<=`, `>`, `>=`,
  `BETWEEN`, `IN`, `NOT IN` and `C = 'a' OR C = 'b'`. A filter with a
  non-ASCII constant still stays in the scan, as `NONE_CHARSET`.
- **Wrong rows**: `LIKE 'ABC %'` on a `PAD SPACE` text column (NONE, and also
  UTF8) returned the row `'ABC'`. DuckDB turns it into a range with the lower
  bound `'ABC '`, and Firebird counts `'ABC' >= 'ABC '` as true. A range bound
  that ends in a space is now compared by the scan, byte by byte; the other
  bound is still pushed. The same goes for a bound with a byte below a space
  (`LIKE 'ABC' || chr(31) || '%'`).
- **Missing rows**: an `OR` of comparisons on a text column
  (`C = 'ABC' OR C > 'X'`) was checked again by DuckDB byte by byte, which
  dropped rows equal only by `PAD SPACE` or the collation. The scan now sends
  the whole `OR` to Firebird when every part can be pushed, a long bound
  included; a constant `NULL` part of the `OR` is skipped. An `OR` that can't
  go whole is now reported (`UNSUPPORTED_OP`) also when another filter on the
  column was pushed. A `NOT IN` of values the
  column can't hold sends `IS NOT NULL`.
- A non-ASCII `IN` list on a NONE column is now reported as `NONE_CHARSET`
  also when another filter on the same column was pushed.
- A range with a text longer than a `CHARACTER SET NONE` column is sent to
  Firebird whole, as on other charsets, instead of being compared by the scan.
- `IN` lists with a non-ASCII value and a `NULL` on a NONE column are now
  reported as `NONE_CHARSET`. With `none_pushdown=true`, a list the scan sends
  is no longer also reported as `TEXT_IN_BYTEWISE`.

## [v1.6.1] - 2026-12-12

### Fixed

- **Wrong rows**: a `WHERE` filter that could not be sent to Firebird was
  applied by nobody, so the scan returned rows the query excludes, without an
  error. The scan now applies every filter the remote SQL doesn't. Affected:
  - a filter on the column of an `ORDER BY ... LIMIT`, such as
    `WHERE ID > 100 ORDER BY ID LIMIT 10`. The filter also reaches Firebird
    again, instead of reading the whole table;
  - comparisons with `TIMESTAMP WITH TIME ZONE` and binary `BLOB` columns;
  - comparisons with a date or time Firebird can't hold: infinite, before
    the year 1, past the year 9999, or `TIME '24:00:00'` (since v1.5.0).
- A text constant longer than the column (`C = 'abcdef'` on a `VARCHAR(5)`)
  failed the scan. It is now compared by the scan. In an `IN` / `NOT IN`
  list, the values that fit are still pushed. The same goes for dates
  Firebird can't hold in a `NOT IN` list. A text longer only by spaces at its
  end goes to Firebird without them when the column's collation is
  `PAD SPACE`; with a `NO PAD` collation it equals no row. `<`, `<=`, `>`,
  `>=` compare a text longer than the column by the column's collation (up to
  5000 characters, not on `CHARACTER SET NONE` and `OCTETS` columns).
- On DuckDB 2.0.1, some filters that combine `OR`, `AND` and `NOT IN` stopped
  with `INTERNAL Error: Mismatch in input vector sizes`, after which the
  database had to be reopened.
- **Missing rows**: `IN` on a text column, or `C = 'a' OR C = 'b'`, dropped the
  rows that equal a value only for Firebird: by a collation that ignores case
  or accents (`UNICODE_CI`, `WIN_PTBR`), or with trailing spaces. Firebird now
  decides alone, as it already did for `=` and `NOT IN`. On DuckDB 2.x these
  lists now reach Firebird instead of reading the whole table. An `OR` that
  mixes other conditions is not covered: see "Filters the scan applies itself"
  in the function manual. A list the scan can't send whole (too many values,
  a value it can't send for the column's charset) is reported as
  `TEXT_IN_BYTEWISE` in `not_pushed_reasons`, so
  `firebird_unpushed_mode = 'error'` stops the query.
- On Firebird 3 and 4, an `IN` or `NOT IN` list of more than 1500 values failed
  the scan.
- On a `UNICODE_FSS` column, which counts a 4-byte character (an emoji) as two,
  an `IN` value with such characters that doesn't fit could fail the scan
  (seen on Firebird 5).
- A `NOT IN` list with a value the column can't hold reached Firebird twice.
- `IN` lists (on DuckDB 1.5) and `NOT IN` lists with more values than a Firebird
  statement takes (32767) failed the scan. Text `NOT IN` lists that long still
  do.

## [v1.6.0] - 2026-12-07

### Added

- `firebird_execute` runs `CREATE DATABASE` (#131): it creates another
  database with the ATTACH's SQL dialect, outside the DuckDB transaction (a
  `ROLLBACK` keeps the database), needs `READ_WRITE`, refuses `source`, and
  never logs the statement's password. The password of `CREATE USER`,
  `ALTER USER` and `EXECUTE STATEMENT ... PASSWORD` is now hidden in
  telemetry and errors also when it is not quoted. Thanks @fdcastel.

### Fixed

- Release assets: the Windows DuckDB v2 package (`-windows-x64-duckdb2.zip`)
  was stamped for DuckDB v1.5.6 (its build step inherited the workflow's
  `DUCKDB_VERSION`), so DuckDB v2.0.1 refused to load it, since v1.3.0. The
  build now targets v2.0.1, a step fails the job if the stamp is wrong, and
  a manual run with a tag rebuilds that tag's source.

## [v1.5.0] - 2026-11-30

### Added

- Opt-in writes to Firebird. Nothing writes unless the ATTACH is opened
  with DuckDB's `READ_WRITE` option; the default ATTACH stays read-only,
  and reads keep their own read-only connections and transactions.
  - `firebird_execute(alias, sql)` runs one Firebird statement (DML, DDL,
    `EXECUTE PROCEDURE`, `EXECUTE BLOCK`) in the DuckDB transaction's
    Firebird write transaction, on a second connection pool of the ATTACH
    (`pool = 'write'` in `firebird_pool_stats()`). In autocommit each call
    is one Firebird transaction; between `BEGIN` and `COMMIT`, every write
    of the DuckDB transaction commits or rolls back with it. On DuckDB 2.0
    in autocommit the call must be the whole statement, so it can't commit
    before the rest of the statement fails. Session statements
    (`SET ROLE`, `ALTER SESSION`, ...) are refused, and string literals of
    statements that mention `PASSWORD` are masked in the query log and in
    errors.
  - `firebird_execute(..., source := '<duckdb query>')` runs the statement
    once per row of a DuckDB query, with the row's values as parameters,
    each sent in a Firebird type that represents it exactly (no silent
    truncation). `commit_every := N` commits every N rows;
    `count_rows := false` skips the record counts.
  - `INSERT INTO fb.main.T ...` (and `COPY fb.main.T FROM ...`) inserts
    into a Firebird table through a prepared
    `INSERT INTO "T" (...) VALUES (?, ...)`: the only SQL the extension
    writes. `RETURNING`, `DEFAULT VALUES`, `ON CONFLICT`,
    `INSERT OR REPLACE` and `MERGE` are refused before any row is written;
    `UPDATE`, `DELETE` and DDL through `fb.main` are not supported (use
    `firebird_execute`). The first failing row rolls every row back.
  - Batched writes on Firebird 4+: `SET firebird_write_batch_size = N`, or
    `batch_size := N` on a call, sends the rows N at a time through
    Firebird's `IBatch` interface instead of one round trip each (default
    0: one row at a time). Firebird 3, older client libraries, BLOB
    parameters and statements that return values run one row at a time;
    `not_pushed_reasons` says why a batch wasn't used.
  - `firebird_clear_cache(alias)` forgets an ATTACH's loaded tables, for
    DDL made outside it; DDL through `firebird_execute` refreshes `fb.main`
    by itself.
  - `SET firebird_write_lock_timeout = SECONDS` (default 10) bounds how
    long a write waits for a row lock held elsewhere.
  - `SET firebird_pool_session_reset = BOOLEAN` (default `true`): on
    Firebird 4+, a connection that ran a write transaction or a
    `firebird_query` gets `ALTER SESSION RESET` before it goes back to the
    pool, so later queries don't inherit its session state.
  - `firebird_last_query()` / `firebird_query_log()` gain `operation`
    (`scan`, `query`, `execute`, `insert`), `write_mode` (`row` or
    `batch`), `rows_written` and `rows_affected` (25 columns).
  - Interrupting a write cancels the Firebird request it waits on and
    rolls the write back; rows an earlier `commit_every` committed stay.
    Inside `BEGIN`, the transaction stays open until `ROLLBACK`.
- Interrupting a DuckDB query cancels the Firebird request it waits on
  (`fb_cancel_operation`): a scan or `firebird_query` blocked on a long
  cursor open, a fetch or a scan's setup round trip ends within a fraction
  of a second with DuckDB's "Interrupted!" error, instead of waiting for
  the server. The connection it ran on is dropped from the pool, and
  `firebird_last_query().error_message` says whether the request was
  cancelled or its connection closed; a query that failed keeps its own
  error there, not the interrupt DuckDB then sends to its other parts. A
  client library without
  `fb_cancel_operation` still loads; its interrupts wait, as before.
- `firebird_query(alias, sql)`: runs one Firebird `SELECT` on an ATTACH
  exactly as written (selectable procedures, CTEs, `FIRST`/`SKIP`, Firebird
  functions) and returns its rows, typed as a scan types the same Firebird
  types. Non-SELECT statements fail at bind; it runs in a read-only
  transaction (or the DuckDB transaction's snapshot with
  `firebird_transaction_snapshot`), though a `GEN_ID` / `NEXT VALUE FOR`
  in the SELECT still advances its sequence. It leaves a
  `firebird_last_query()` / `firebird_query_log()` record, and appears in
  `firebird_explain_pushdown()` as `scan_strategy = 'passthrough'`.

### Changed

- CI and the release assets build DuckDB v2.0.1 instead of v2.0.0.
  DuckDB loads a C++ extension only into the exact version it was built
  for, so the v2.0.0 asset does not load in v2.0.1, and v2.0.1 fixes
  v2.0.0 bugs (wrong results, lost rows after a restart, deadlocks).

### Fixed

- Connection strings in the space-separated key=value form used by the
  function examples (`'database=... user=... password=...'`) were not
  parsed: with no `;` the whole string was taken as a bare database path,
  so the attach failed and its error message showed the password. They
  now parse like the `;` form when every token is a known key. Attach
  errors, and the database path shown by `duckdb_databases()`, are now
  redacted: `password=` values, `scheme://user:pass@` user info, and any
  literal occurrence of the password.
- CI: the Linux workflows never saved their ccache cache. They cached
  `~/.ccache`, but ccache 4.x keeps its files in `~/.cache/ccache` unless
  `~/.ccache` already exists, so every run ended with "Path Validation
  Error" and rebuilt DuckDB from scratch. `CCACHE_DIR` now points ccache at
  `~/.ccache`, and the build steps print `ccache --show-stats`.
- Community build: `firebird_secrets.test` needed a Firebird client
  library, which the community-extensions image doesn't have, and the
  MinGW build didn't compile `firebird_query`'s statement setup. Both are
  fixed, so this release builds on every community platform.

## [v1.4.1] - 2026-11-17

### Changed

- The `firebird_profile_table()` alerts for tables without a usable primary
  key (`no_primary_key`, `composite_pk_serial`, `non_numeric_pk_serial`) now
  point to `partition_by = 'dbkey'` on Firebird 4/5.

### Added

- `scripts/check_catalog_load_failure.sh`: kills a pooled attachment before
  the first table query of an ATTACH and checks that the failed catalog load
  leaves no connection leased; run as its own step on every Firebird 3/4/5
  leg of the Linux matrix.
- `partition_by = 'pk' | 'dbkey'` for `firebird_scan()`. `'dbkey'` (explicit
  `partitions >= 2`, base tables, Firebird 4 and 5) splits the table into
  `RDB$DB_KEY` ranges over its physical record space (`RDB$PAGES`,
  `MAKE_DBKEY`), read inside the shared snapshot: no `MIN`/`MAX` probe, a
  split that does not depend on how the keys are distributed (balanced to
  within one pointer page), and tables without a usable primary key can be
  split. The default `'pk'` keeps the previous behavior;
  anything `'dbkey'` can't handle (including a scan whose shared snapshot
  could not be started) falls back to it. With a pushed filter that can
  use an index, every DB_KEY partition repeats the index scan, so `'pk'` is
  the better choice there.
- `partition_method` column (`'none'` / `'pk'` / `'dbkey'`) in
  `firebird_last_query()` and `firebird_query_log()`, appended after
  `snapshot_mode` (21 columns).
- `scripts/check_shared_snapshot.sh` also runs `partition_by = 'dbkey'`
  scans, checks `partition_method` on every scan, and on Firebird 4/5
  checks that every DB_KEY range of a scan holds rows.
- `scripts/check_dead_pooled_connection.sh`: kills a pooled attachment and
  checks that `firebird_health()` and scans work again from the call after
  the failed one, and that an auto-partitioned table is partitioned again;
  on Firebird 4/5 also for a connection killed by the server's idle timeout.
  Its own step on every Firebird 3/4/5 leg of the Linux matrix.
- `SET firebird_max_inline_blob_size = BYTES`: tunes or disables Firebird
  5.0.3+ inline blobs (`isc_dpb_max_inline_blob_size`, `-1` = client
  default, `0` = off, max 65535), read at `firebird_scan()` bind and at
  `ATTACH` like `firebird_dummy_packet_interval`. Inlining is already on by
  default for TCP attachments when the client library and the server are
  both 5.0.3+ (the server does not inline blobs over XNET or embedded).
- `firebird_health()`: `client_version`, `inline_blob_size` and
  `network_protocol` columns (18 columns), and the
  `inline_blobs_unavailable` warning for a 5.0.3+ server reached over TCP
  through an older client library.
- Transaction snapshot on the ATTACH path (opt-in, off by default):
  `SET firebird_transaction_snapshot = true`, or the ATTACH option
  `transaction_snapshot`, makes every scan of the ATTACH in one DuckDB
  transaction, serial scans included, read one Firebird snapshot
  (Firebird 4+): one per statement in autocommit, one per
  `BEGIN … COMMIT`. A coordinator from the ATTACH pool holds it until
  commit or rollback; scans report `snapshot_mode = 'transaction'`.
  Firebird 3 keeps the per-scan behavior. `SET
  firebird_transaction_snapshot_idle_timeout = SECONDS` (default 60,
  `0` = none) has the server release the snapshot (`SET SESSION IDLE
  TIMEOUT`) when no scan of the ATTACH follows the end of a statement in
  time; the next scan then fails with a message naming the setting.
  `scripts/check_shared_snapshot.sh` checks it under the concurrent writer,
  `scripts/check_dead_pooled_connection.sh` kills its coordinator and the
  parked connections and has another session reuse a lost snapshot number,
  and `test/sql/firebird_transaction_snapshot.test` covers the settings and
  modes.
- CI: a DuckDB v2.0.0 × Firebird 5 leg in the Linux Firebird matrix, so the
  FB4+-only tests and scripts also run on the DuckDB v2.0 build.
- CI: the DuckDB v1.5.6 × Firebird 5 leg of the Linux matrix also reaches
  its Firebird 5 server through a Firebird 4 `libfbclient`: it checks that
  `firebird_health()` reports `inline_blob_size` NULL and the
  `inline_blobs_unavailable` warning for that pairing, and reruns
  `firebird_health.test` (#108).
- Docs: a note on the open Firebird issues #9227 and #9301, which can still
  let a partitioned scan (and the transaction snapshot) mix two committed
  states on Firebird 4/5.

### Fixed

- ATTACH: a pooled connection whose attachment was gone (killed on the
  server or by its idle timeout, network failure) went back to the pool
  after a failed query, so
  every later query on the ATTACH failed the same way until it was
  re-attached. This happened after a failed `firebird_health()` or other
  catalog function, a failed scan, and a failed PK probe, which also
  remembered "no usable primary key" for the table, so it was never
  partitioned again. A connection now marks itself broken when a call fails
  with a lost-connection error, and the pool discards it instead of parking
  it; the PK probe doesn't remember a result it got on a broken connection,
  and a table list loaded on one isn't cached. The first query that gets
  such a connection still fails (#105).
- ATTACH: when loading the table list failed (for example because the
  pooled connection's attachment had been killed on the server), the
  connection was dropped without telling the pool, so each failed load left
  `firebird_pool_stats().active_connections` one too high for the rest of
  the ATTACH. The connection is now counted as discarded.
- The functions that take an ATTACH alias (`firebird_health()`,
  `firebird_pool_stats()`, `firebird_profile_table()`,
  `firebird_index_profile()`, `firebird_generators()` and the other catalog
  metadata functions such as `firebird_indexes()`) reported an unknown or
  non-Firebird alias under the name `firebird_generate_dbt_sources`. The
  error now names the function that was called.

## [v1.4.0] - 2026-11-15

### Changed

- Partitioned scans (`partitions > 1`, or automatic partitioning on the
  ATTACH path) now read **one Firebird snapshot**. A coordinating
  connection starts a read-only SNAPSHOT transaction and every partition
  worker joins it with `isc_tpb_at_snapshot_number` (Firebird 4+). Before,
  each partition ran its own read-committed transaction, so partitions
  could see different committed states of the table: a row moved or a
  value transferred between partitions during the scan could be counted
  twice or missed. Serial scans are unchanged.
- On Firebird 3 (no snapshot numbers), or if the shared snapshot cannot be
  established, partitioned scans keep the previous behavior exactly
  (independent read-committed transactions).
- Once the shared snapshot is established, a partition worker that cannot
  join it fails the scan with an error; no partition is read outside the
  snapshot, and the worker's pooled connection is discarded. The error is
  also set in `firebird_last_query()` when another worker of the scan opens
  a cursor.

### Added

- `snapshot_mode` column (`'serial'` / `'shared'` / `'independent'`) in
  `firebird_last_query()` and `firebird_query_log()`, appended after
  `bytes_read_estimate` (20 columns).
- `scripts/check_shared_snapshot.sh`: consistency check under a concurrent
  writer, run as its own step on every Firebird 3/4/5 leg of the Linux
  matrix.
- `scripts/check_snapshot_join_failure.sh`: kills one, then all, of the
  pooled attachments of an ATTACH and checks that the next partitioned scan
  fails with the "could not join" error, that the dead connections are
  discarded rather than pooled, what `firebird_last_query()` shows, and that
  a later scan succeeds (Firebird 4+; its own step in the Linux matrix,
  skipped on Firebird 3).

### Fixed

- Scans of a table with a single-column integer primary key no longer skip
  rows whose key lies outside the `MIN`/`MAX` probed before the scan (#93).
  On the ATTACH path the bounds are probed the first time a query references
  a table and then cached, so every row inserted afterwards with a key above
  the cached `MAX` or below the cached `MIN` was silently missing from every
  later scan of that table, partitioned or not, including filtered ones,
  until the database was re-attached. The first partition now has no lower
  bound and the last no upper bound; a single-partition scan sends no range
  predicate at all.
- Read `INT128`, `NUMERIC(19+)`, `DECFLOAT`, `TIMESTAMP`/`TIME WITH TIME ZONE`
  and `BOOLEAN` correctly from servers with `DataTypeCompatibility = 3.0`
  or `2.5`. Before, `INT128` and `BOOLEAN` raised a DuckDB `INTERNAL Error`,
  which invalidates the database instance, and the time zone types came
  back shifted or garbled without an error. The extension now asks for the
  native types on every attachment (`isc_dpb_set_bind`).
- Windows: loading the client library from a path
  (`DUCKDB_FIREBIRD_CLIENT_LIBRARY`) now resolves its dependent DLLs from
  the library's own folder first (`LOAD_WITH_ALTERED_SEARCH_PATH`). A
  Firebird 3 `fbclient.dll` (which ships `msvcr100.dll`, `zlib1.dll` and
  ICU next to it) failed with "The specified module could not be found"
  unless its folder was also on `PATH`.

## [v1.3.1] - 2026-10-26

Patch release completing DuckDB v2.0 compatibility. No SQL functions,
parameters, or default behavior were added or changed.

### Fixed

- Recognize DuckDB v2.0's normalized `NOT IN` expression
  (`OPERATOR_NOT` around `COMPARE_IN`) in the complex-filter pushdown hook.
- Restore remote `NOT IN` pushdown, NONE-column residual telemetry, and
  `firebird_unpushed_mode` guards on DuckDB v2.0.
- Update lambda syntax in five test assertions so the same suite runs on
  DuckDB v1.5.6 and v2.0.
- Require all four release-asset builds; DuckDB v2 artifacts can no longer
  fail without failing the release workflow.

### Validated

- DuckDB v1.5.6: 26/26 test files, 1,082 assertions on Windows with
  Firebird 5.0.3.
- DuckDB v2.0.0: 26/26 test files, 1,082 assertions on Windows with
  Firebird 5.0.3.
- EMPLOYEE smoke test passed on both DuckDB lines: native ATTACH, scan,
  metadata discovery, and telemetry.

### Downloads

Linux x64 and Windows x64 packages are provided separately for DuckDB
v1.5.6+ and DuckDB v2.0+ (`-duckdb2` suffix).

[v1.3.1]: https://github.com/flozer/duckdb-firebird/releases/tag/v1.3.1
