# Release notes — v1.6.1

This release was contributed by **[@fdcastel](https://github.com/fdcastel)
(F.D.Castel)**: he found both wrong-result bugs below (#137, #139) and fixed
them (#138, #140). Our thanks.

**Upgrade recommended.** Before this release, some scans returned wrong or
missing rows without any error. No new functions or settings; the default
ATTACH is still read-only.

## Fixed

### Wrong rows: filters nobody applied (#137, #138)

A `WHERE` filter the scan could not send to Firebird was applied by nobody,
so the scan returned rows the query excludes. The scan now applies every
filter the remote SQL doesn't. Affected:

- a filter on the column of an `ORDER BY ... LIMIT`, such as
  `WHERE ID > 100 ORDER BY ID LIMIT 10`. The filter also reaches Firebird
  again, instead of reading the whole table;
- comparisons with `TIMESTAMP WITH TIME ZONE` and binary `BLOB` columns;
- comparisons with a date or time Firebird can't hold: infinite, before the
  year 1, past the year 9999, or `TIME '24:00:00'` (since v1.5.0).

### Missing rows: text `IN` lists and the column's collation (#139, #140)

`IN` on a text column, or `C = 'a' OR C = 'b'`, dropped the rows that equal a
value only for Firebird: by a collation that ignores case or accents
(`UNICODE_CI`, `WIN_PTBR`), or with trailing spaces. Firebird now decides
alone, as it already did for `=` and `NOT IN`.

- On DuckDB 2.x these lists now reach Firebird instead of reading the whole
  table.
- An `OR` that mixes other conditions is not covered: see "Filters the scan
  applies itself" in the function manual.
- A list the scan can't send whole (too many values, or a value it can't send
  for the column's charset) is reported as `TEXT_IN_BYTEWISE` in
  `not_pushed_reasons`, so `firebird_unpushed_mode = 'error'` stops the query.

### Text longer than the column (#123, #138, #140)

- A text constant longer than the column (`C = 'abcdef'` on a `VARCHAR(5)`)
  failed the scan. In an `IN` / `NOT IN` list, the values that fit are still
  pushed.
- A text longer only by trailing spaces goes to Firebird without them when the
  column's collation is `PAD SPACE`; with a `NO PAD` collation it equals no
  row, as in Firebird.
- `<`, `<=`, `>`, `>=` compare a text longer than the column by the column's
  collation (up to 5000 characters; not on `CHARACTER SET NONE` and `OCTETS`
  columns). Firebird doesn't use an index for these comparisons.
- On a `UNICODE_FSS` column, an `IN` value with 4-byte characters (emoji)
  that doesn't fit could fail the scan.

### Other fixes

- On DuckDB 2.0.1, some filters that combine `OR`, `AND` and `NOT IN` stopped
  with `INTERNAL Error: Mismatch in input vector sizes`, after which the
  database had to be reopened.
- On Firebird 3 and 4, an `IN` or `NOT IN` list of more than 1500 values failed
  the scan.
- `IN` lists (on DuckDB 1.5) and `NOT IN` lists with more values than a
  Firebird statement takes (32767) failed the scan. Text `NOT IN` lists that
  long still do.
- A `NOT IN` list with a value the column can't hold reached Firebird twice.

## Known limitation

The open Firebird issues
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) and
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) can still let a
partitioned scan, and the transaction snapshot, mix two committed states on
Firebird 4/5 under a narrow race. This affects reads only.

## Validation

- Full Firebird 3/4/5 CI matrix on DuckDB v1.5.6 and v2.0.1, plus Linux and
  Windows builds. `firebird_scan_filters.test` has a case for each fix above.
- The collation and `NO PAD` cases were compared with `isql` on Firebird 5,
  over UTF8 and `NONE` connections.

## Downloads and compatibility

Use the package built for your DuckDB line:

- `duckdb-firebird-1.6.1-linux-x64.tar.gz` and
  `duckdb-firebird-1.6.1-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.1-linux-x64-duckdb2.tar.gz` and
  `duckdb-firebird-1.6.1-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

The community catalog remains independent of this repository release.
