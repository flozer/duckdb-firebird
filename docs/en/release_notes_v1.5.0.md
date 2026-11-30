# Release notes — v1.5.0

This release was contributed by **[@fdcastel](https://github.com/fdcastel)
(F.D.Castel)**. The write path he proposed in
[#120](https://github.com/flozer/duckdb-firebird/issues/120), `firebird_query`
([#115](https://github.com/flozer/duckdb-firebird/issues/115)), query
cancellation and the fixes below are his work. Our thanks: this release
exists because of that contribution.

The headline is an **opt-in write path**. The extension still reads by
default: nothing writes unless an ATTACH is opened with DuckDB's
`READ_WRITE` option, and reads keep their own read-only connections and
transactions. Existing queries are unchanged.

## Added

### Opt-in writes: `READ_WRITE`, `firebird_execute`, `INSERT INTO` (#121, #122, #124)

```sql
ATTACH 'database=C:/data/erp.fdb;user=APP_WRITER;password=secret'
  AS fb (TYPE firebird, READ_WRITE);

SELECT * FROM firebird_execute('fb', 'UPDATE CUSTOMER SET ACTIVE = TRUE WHERE ID = 1');
SELECT * FROM firebird_execute('fb',
    'UPDATE OR INSERT INTO CUSTOMER (ID, NAME) VALUES (?, ?) MATCHING (ID)',
    source := 'SELECT id, name FROM staging_customers');
INSERT INTO fb.main.CUSTOMER SELECT id, name, city FROM staging_customers;
```

- **`firebird_execute(alias, sql)`** runs one Firebird statement (DML,
  DDL, `EXECUTE PROCEDURE`, `EXECUTE BLOCK`) in the DuckDB transaction's
  Firebird write transaction, on a second connection pool of the ATTACH
  (`pool = 'write'` in `firebird_pool_stats()`). In autocommit each call
  is one Firebird transaction; between `BEGIN` and `COMMIT`, every write of
  the DuckDB transaction commits or rolls back with it. On DuckDB 2.0, in
  autocommit, the call must be the whole statement, so the rest of a
  statement can't fail after the write committed.
- **`source := '<duckdb query>'`** runs the statement once per row of a
  DuckDB query, with the row's values as parameters. Each value travels in
  a Firebird type that represents it exactly, so rounding, overflow and
  truncation are what the same literal gets, never silent truncation.
  `commit_every := N` commits every N rows; `count_rows := false` skips
  the record counts.
- **`INSERT INTO fb.main.T`** (and `COPY fb.main.T FROM ...`) inserts
  through a prepared `INSERT INTO "T" (...) VALUES (?, ...)`, the only SQL
  the extension writes. The first failing row rolls every row back.
  `RETURNING`, `DEFAULT VALUES`, `ON CONFLICT`, `INSERT OR REPLACE` and
  `MERGE` are refused before any row is written; `UPDATE`, `DELETE` and
  DDL through `fb.main` are not supported (use `firebird_execute`).
- **`firebird_clear_cache(alias)`** forgets an ATTACH's loaded tables, for
  DDL made outside it. DDL through `firebird_execute` refreshes `fb.main`
  by itself.
- **Guardrails.** Session statements (`SET ROLE`, `ALTER SESSION`, ...)
  are refused. On Firebird 4+, a connection that ran a write transaction
  or a `firebird_query` gets `ALTER SESSION RESET` before it goes back to
  the pool (`SET firebird_pool_session_reset`, default `true`). String
  literals of a statement that mentions `PASSWORD` are masked in the query
  log and in errors. A write waits at most
  `SET firebird_write_lock_timeout` seconds (default 10) for a row lock
  held elsewhere.
- **Telemetry.** `firebird_last_query()` and `firebird_query_log()` gain
  `operation` (`scan`, `query`, `execute`, `insert`), `write_mode`,
  `rows_written` and `rows_affected` (25 columns).

### Batched writes on Firebird 4+ (#125)

`SET firebird_write_batch_size = N`, or `batch_size := N` on a
`firebird_execute` call, sends the rows N at a time through Firebird's
`IBatch` interface instead of one round trip each (default 0: one row at a
time). Over a network this turns minutes into seconds for large inserts.
`INSERT`, `UPDATE` and `DELETE` batch on Firebird 4+, `EXECUTE PROCEDURE`
and `EXECUTE BLOCK` on Firebird 5+. Firebird 3, client libraries older than
Firebird 4, BLOB parameters and statements that return values run one row
at a time, and `not_pushed_reasons` says why. The Firebird 5.0.3 OO API
headers this needs are vendored in `third_party/firebird-oo/` (IDPL).

### `firebird_query(alias, sql)` (#116)

Runs one Firebird `SELECT` on an ATTACH exactly as written (selectable
procedures, CTEs, `FIRST`/`SKIP`, Firebird functions) and returns its rows,
typed as a scan types them. Non-`SELECT` statements fail at bind, and it
runs in a read-only transaction. It appears in
`firebird_explain_pushdown()` as `scan_strategy = 'passthrough'`.

### Interrupting a query cancels the Firebird request (#119, #126)

Ctrl+C in the CLI, or `interrupt()` in a client, now cancels the Firebird
request the query waits on (`fb_cancel_operation`): a long cursor open,
fetch, or write ends within a fraction of a second instead of waiting for
the server. An interrupted write rolls back (rows an earlier
`commit_every` committed stay; inside `BEGIN`, the transaction stays open
until `ROLLBACK`). The connection is dropped from its pool, and
`firebird_last_query().error_message` says whether the request was
cancelled or its connection closed.

## Changed

- Release assets and CI build DuckDB v2.0.1 instead of v2.0.0 (#117):
  DuckDB loads a C++ extension only into the exact version it was built
  for, and v2.0.1 fixes v2.0.0 bugs.

## Fixed

- Space-separated connection strings
  (`'database=... user=... password=...'`) parse like the `;` form, and
  attach errors no longer show the password (#114).
- The community-extensions build: a test needed a client library the
  community image doesn't have, and the MinGW build didn't compile
  `firebird_query`'s statement setup (#125).
- CI saves its ccache cache (#112).

## Known limitation

The open Firebird issues
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) and
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) can still let a
partitioned scan, and the transaction snapshot, mix two committed states
on Firebird 4/5 under a narrow race. This affects reads only.

## Validation

- Full Firebird 3/4/5 CI matrix on DuckDB v1.5.6 and v2.0.1, plus Linux
  and Windows builds. The write path has its own suites (atomicity,
  autocommit on DuckDB 2.0, exact parameter values, `INSERT INTO`,
  batches, Firebird 4+ types, WIN1252), and
  `scripts/check_cancel_writes.py` interrupts writes on every leg,
  checking that nothing is kept.
- The community-extensions build ran green on every platform (Linux
  amd64/arm64, macOS arm64, Windows MSVC and MinGW) for DuckDB v2.0.1 and
  v1.5.6.

## Downloads and compatibility

Use the package built for your DuckDB line:

- `duckdb-firebird-1.5.0-linux-x64.tar.gz` and
  `duckdb-firebird-1.5.0-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.5.0-linux-x64-duckdb2.tar.gz` and
  `duckdb-firebird-1.5.0-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

The community catalog remains independent of this repository release.
