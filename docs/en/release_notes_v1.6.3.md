# Release notes — v1.6.3

**Upgrade recommended** if you filter text columns with a range whose bound
ends in a space, or if you use the extension on Windows. v1.6.2 returned wrong
rows without an error for such a range, and on Windows a default Firebird
install wasn't found. No new functions or settings; the default ATTACH is
still read-only.

Thanks to [@fdcastel](https://github.com/fdcastel) for reporting and fixing
the range regression (#145, #147), and to
[@Prussian1870](https://github.com/Prussian1870) for reporting the Windows
client library problem (#150).

## Fixed

### Range bounds that end in a space (#145, #147)

v1.6.2 compared, byte by byte, any range bound that ends in a space or holds a
byte below a space on a `PAD SPACE` column. That ignored `PAD SPACE` and the
column's collation:

- `C >= 'abc '` missed `'abc'`, and on `UNICODE_CI` also `'ABC'`;
- `C < 'abc '`, `C > 'ABC '`, `C <= 'ABC '` and `BETWEEN` were wrong too.

Only the range DuckDB makes of a prefix `LIKE 'abc %'` (`C >= 'abc '` with its
partner `C < 'abc!'`) is now compared byte by byte, each bound when it ends in
a space or holds a byte below a space. Every other bound goes to Firebird, as
on v1.6.1. An `OR` with such a bound (`C = 'a' OR C > 'x '`) now goes to
Firebird whole, like other `OR`s of comparisons since v1.6.2.

### Windows: a default Firebird install is found (#150)

The Firebird installer for Windows doesn't add its folder to `PATH`. So
`ATTACH` failed with "Firebird client library not found" unless `fbclient.dll`
was on `PATH`, next to the application, or named by
`DUCKDB_FIREBIRD_CLIENT_LIBRARY`. After `fbclient.dll` and `fbclient_ms.dll`,
the extension now also tries
`%ProgramFiles%\Firebird\Firebird_<N>_0\fbclient.dll` for Firebird 6, 5, 4 and
3, newest first. When a `fbclient.dll` is there but doesn't load (a 32-bit one
in a 64-bit process, or a missing DLL it needs), the error now says why.
`DUCKDB_FIREBIRD_CLIENT_LIBRARY`, when set, is still the only path tried.

## Known limits

- A range written by hand as exactly the `LIKE` pair above, or one DuckDB
  reduces to it, still gets the `LIKE` answer. On DuckDB 1.5, a lone
  `C >= 'p'` whose text ends in U+10FFFF and holds a byte below a space is
  compared by the scan too.
- A prefix `LIKE` on a `UNICODE`, `UNICODE_CI` or `UNICODE_CI_AI` column can
  lose or add rows, because Firebird compares the range bounds by the
  collation, which isn't in code point order. This is older than v1.6.2 and
  is tracked in #149.
- In these cases DuckDB still compares text byte by byte, as in v1.6.2: an
  `OR` across different columns, a filter checked again above a
  `MATERIALIZED` CTE, and a `LIKE` prefix when stored values hold control
  characters.

The open Firebird issues
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) and
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) can still let a
partitioned scan, and the transaction snapshot, mix two committed states on
Firebird 4/5 under a narrow race. This affects reads only.

## Validation

- Full Firebird 3/4/5 CI matrix on DuckDB v1.5.6 and v2.0.1, plus Linux and
  Windows builds. `firebird_scan_filters.test` has a case for each row of the
  #145 table; they fail on v1.6.2.
- The filter forms were compared with `isql` on Firebird 5.
- On Windows, the client lookup was checked with a local build in a folder
  without `fbclient.dll` and with Firebird not on `PATH`.

## Downloads and compatibility

Use the package built for your DuckDB line:

- `duckdb-firebird-1.6.3-linux-x64.tar.gz` and
  `duckdb-firebird-1.6.3-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.3-linux-x64-duckdb2.tar.gz` and
  `duckdb-firebird-1.6.3-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

The community catalog remains independent of this repository release.
