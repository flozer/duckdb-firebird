# Release notes — v1.6.0

This release was contributed by **[@fdcastel](https://github.com/fdcastel)
(F.D.Castel)**: `CREATE DATABASE` through `firebird_execute` and the
password hiding below are his work. Our thanks.

Existing queries are unchanged. The default ATTACH is still read-only, and
nothing writes unless an ATTACH is opened with `READ_WRITE`.

## Added

### `CREATE DATABASE` through `firebird_execute` (#131)

`firebird_execute` on an ATTACH opened with `READ_WRITE` now runs a
`CREATE DATABASE` statement, so a DuckDB session can create another
Firebird database:

```sql
SELECT * FROM firebird_execute('fb',
    'CREATE DATABASE ''srv:/data/scratch.fdb'' USER ''APP_ADMIN'' PASSWORD ''secret''');
```

- The new database gets the ATTACH's SQL dialect; the statement names its
  own server, user, password, page size and character set.
- It is **not** part of the DuckDB transaction: the database exists as
  soon as the call returns, and a `ROLLBACK` does not remove it.
- It takes no `source` and no `batch_size` (it runs once).
- Its errors never quote the statement or its password, and the query log
  records it as `CREATE DATABASE <statement not logged>`.

## Fixed

- **Unquoted passwords are hidden too.** In v1.5.0, a password written
  without quotes in `CREATE USER`, `ALTER USER` or
  `EXECUTE STATEMENT ... PASSWORD` could appear in `firebird_last_query()`,
  `firebird_query_log()` and error messages; only quoted passwords were
  hidden. Now every form is hidden, read the way Firebird's own lexer reads
  it (#131).
- Release assets: the Windows DuckDB v2 package (`-windows-x64-duckdb2.zip`)
  was stamped for DuckDB v1.5.6, so DuckDB v2.0.1 refused to load it, since
  v1.3.0. The build now targets v2.0.1 and fails if the stamp is wrong
  (#130). The v1.5.0 assets were rebuilt with the fix.

## Known limitation

The open Firebird issues
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) and
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) can still let a
partitioned scan, and the transaction snapshot, mix two committed states
on Firebird 4/5 under a narrow race. This affects reads only.

## Validation

- Full Firebird 3/4/5 CI matrix on DuckDB v1.5.6 and v2.0.1, plus Linux
  and Windows builds. `firebird_execute_create_db.test` creates databases
  on every Firebird leg and checks the dialect, the transaction boundary
  and that the password never reaches telemetry or errors.
- Every source file passes a MinGW (GCC) compile check against DuckDB
  v1.5.6, the toolchain of the community catalog's Windows MinGW build.

## Downloads and compatibility

Use the package built for your DuckDB line:

- `duckdb-firebird-1.6.0-linux-x64.tar.gz` and
  `duckdb-firebird-1.6.0-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.0-linux-x64-duckdb2.tar.gz` and
  `duckdb-firebird-1.6.0-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

The community catalog remains independent of this repository release.
