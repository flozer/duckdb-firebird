# Release notes — v1.6.2

**Upgrade recommended** if you filter on text columns declared
`CHARACTER SET NONE`, common in legacy databases. Before this release, some
scans returned wrong or missing rows without any error. No new functions or
settings; the default ATTACH is still read-only.

## Fixed

### Missing rows on `CHARACTER SET NONE` text columns (#143)

A filter on a NONE `CHAR` / `VARCHAR` column stayed in DuckDB, which compares
text byte by byte. Firebird compares NONE text by byte order with
`PAD SPACE`, so trailing spaces don't count. As a result:

- a row stored as `'ABC '` was missing from `C = 'ABC'`, `C IN ('ABC', ...)`
  and `C = 'ABC' OR C = 'X'`, and extra in `C NOT IN ('ABC')`;
- `C = 'ABC   '` returned no row.

A filter whose text constants are all ASCII now goes to Firebird, without
`none_pushdown`: `=`, `<>`, `<`, `<=`, `>`, `>=`, `BETWEEN`, `IN`, `NOT IN`
and an `OR` of these. ASCII bytes are the same in every `none_encoding`. A
filter with a non-ASCII constant still stays in the scan and is reported as
`NONE_CHARSET`; `none_pushdown=true` still sends `=` and `IN` for those.

On a real 76 GB ERP database, 600 sampled filters went from 526 to 588
matching Firebird's own answer. The 12 left are an artefact of the test, not
the scan: it sent UTF-8 literals against single-byte data.

### `OR` of comparisons on a text column (#143)

`C = 'ABC' OR C > 'X'` was checked again by DuckDB byte by byte, which
dropped rows equal only by `PAD SPACE` or the column's collation. This
happened on every charset, UTF8 included. The scan now sends the whole `OR`
to Firebird when every part can be pushed. A constant `NULL` part of the
`OR` is skipped.

### `LIKE 'ABC %'` on `PAD SPACE` columns (#143)

DuckDB turns `LIKE 'ABC %'` into a range whose lower bound is `'ABC '`, and
Firebird counts `'ABC' >= 'ABC '` as true, so the row `'ABC'` came back. This
happened on every charset. A range bound that ends in a space, or holds a byte
below a space, is now compared by the scan, byte by byte; the other bound is
still pushed.

**Changed behaviour:** an explicit range bound with trailing spaces, such as
`C >= 'joao   '`, is now compared byte by byte instead of by Firebird. The
scan can't tell it from a rewritten `LIKE`.

*Narrowed after v1.6.2 (#145):* only a bound of the range DuckDB makes of a
prefix `LIKE` (`C >= 'joao '` with its partner `C < 'joao!'`) is compared byte
by byte, when it ends in a space or has a byte below a space; any other bound
goes to Firebird. See the `CHANGELOG`.

### Reported filters

`firebird_unpushed_mode = 'error'` now stops these filters, which DuckDB
compared byte by byte without a reason in `not_pushed_reasons`:

- an `OR` that can't go to Firebird whole, also when another filter on the
  column was pushed;
- a non-ASCII `IN` list on a NONE column next to a pushed filter, or with a
  `NULL` in it, also on DuckDB 2.0.

### Other fixes

- A range with a text longer than a NONE column is sent to Firebird, as on
  other charsets.
- A `NOT IN` of values the column can't hold sends `IS NOT NULL`.
- With `none_pushdown=true`, a long `IN` list the scan sends is no longer also
  reported as `TEXT_IN_BYTEWISE`.

## Known limits

In these cases DuckDB still compares text byte by byte, without `PAD SPACE`
or collation, as in v1.6.1:

- an `OR` across different columns (`C = 'ABC' OR ID = 4`);
- a filter checked again above a `MATERIALIZED` CTE;
- a `LIKE` prefix when stored values hold control characters.

The open Firebird issues
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) and
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) can still let a
partitioned scan, and the transaction snapshot, mix two committed states on
Firebird 4/5 under a narrow race. This affects reads only.

## Validation

- Full Firebird 3/4/5 CI matrix on DuckDB v1.5.6 and v2.0.1, plus Linux and
  Windows builds. `firebird_scan_filters.test` has NONE and UTF8 cases for
  each fix above; they fail on v1.6.1.
- The filter forms were compared with `isql` on Firebird 5, over UTF8 and
  `NONE` connections, with and without `none_pushdown`.

## Downloads and compatibility

Use the package built for your DuckDB line:

- `duckdb-firebird-1.6.2-linux-x64.tar.gz` and
  `duckdb-firebird-1.6.2-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.2-linux-x64-duckdb2.tar.gz` and
  `duckdb-firebird-1.6.2-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

The community catalog remains independent of this repository release.
