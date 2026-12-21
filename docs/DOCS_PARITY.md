# Documentation parity map

Docs must stay standardized across Portuguese and English.

Rule:

- what exists in Portuguese should exist in English
- what exists in English should exist in Portuguese
- structure, meaning, status, caveats, and roadmap decisions should match
- if a document intentionally exists in one language only, this file must
  say why

## Public docs

| Topic | English | Portuguese | Status |
|---|---|---|---|
| Usage guide | `docs/en/usage_guide.md` | `docs/pt/usage_guide.md` | Paired |
| Function manual | `docs/en/function_manual.md` | `docs/pt/function_manual.md` | Paired |
| `firebird_query(alias, sql)` | `docs/en/function_manual.md` | `docs/pt/function_manual.md` | Paired, including where read-only stops |
| Writes: `firebird_execute(alias, sql [, source, commit_every, count_rows, batch_size])` (parameters from a DuckDB query, exact values, `commit_every`, `count_rows`; batches on Firebird 4+ with `SET firebird_write_batch_size` or `batch_size :=`, `write_mode = 'batch'`, and the `batch: <reason>` entry in `not_pushed_reasons` when a batch isn't used), `CREATE DATABASE` (outside the transaction, the ATTACH's dialect, no `source`, never logged), what a read sees after a write, no atomicity across engines, the write pool in `firebird_pool_stats()` | `docs/en/function_manual.md`, `docs/en/observability.md` | `docs/pt/function_manual.md` | Paired; PT keeps its observability in the manual |
| Writes: `INSERT INTO fb.main.T` on a `READ_WRITE` ATTACH (the refusals: `RETURNING`, `DEFAULT VALUES`, `ON CONFLICT`, `INSERT OR REPLACE`, `MERGE`, no `READ_WRITE`, `READ_ONLY`; `COPY ... FROM`; `DEFAULT` in `VALUES` becoming NULL; `operation = 'insert'` in the telemetry; batches with `SET firebird_write_batch_size`, `write_mode = 'batch'` and Firebird's record counts in `rows_affected`) | `docs/en/function_manual.md` | `docs/pt/function_manual.md` | Paired |
| Filters the scan applies itself: text compared byte by byte, text `IN` lists and `TEXT_IN_BYTEWISE`, `PAD SPACE` / `NO PAD`, a range with a text longer than the column (cast to the column's charset and collation), text `NOT IN`, ASCII filters on `CHARACTER SET NONE` columns (`PAD SPACE`, no `none_pushdown` needed), the range DuckDB makes of a prefix `LIKE` (byte by byte only as a pair; a hand-written or reduced pair gets the `LIKE` answer) | `docs/en/function_manual.md`, `docs/en/observability.md`, `docs/en/usage_guide.md` | `docs/pt/function_manual.md`, `docs/pt/usage_guide.md` | Paired; PT keeps its observability in the manual; the SQL the scan sends is in `docs/en/architecture.md` only |
| `firebird_clear_cache(alias)` | `docs/en/function_manual.md` | `docs/pt/function_manual.md` | Paired |
| Firebird users and grants (read-only user, separate write user) | `docs/en/usage_guide.md` | `docs/pt/usage_guide.md` | Paired |
| Interrupting a query (reads and writes) | `docs/en/function_manual.md`, `docs/en/observability.md` ("Interrupted queries") | `docs/pt/function_manual.md` ("Interromper uma query") | Paired; PT keeps its observability part in the same section, as for the rest of observability |
| Roadmap | `docs/en/roadmap.md` | `docs/pt/roadmap.md` | Paired for current strategy; EN keeps full historical detail |
| Linux guide | `docs/en/guide_linux.md` | `docs/pt/guide_linux.md` | Paired (v1.0.0) |
| Windows guide | `docs/en/guide_windows.md` | `docs/pt/guide_windows.md` | Paired (v1.0.0) |
| Observability | `docs/en/observability.md` | covered inside `docs/pt/function_manual.md` | Acceptable for now; split PT page when observability changes again |
| Release notes v1.1.0 | `docs/en/release_notes_v1.1.0.md` | `docs/pt/release_notes_v1.1.0.md` | Paired |
| Release notes v1.2.0 | `docs/en/release_notes_v1.2.0.md` | `docs/pt/release_notes_v1.2.0.md` | Paired |
| Release notes v1.2.1 | `docs/en/release_notes_v1.2.1.md` | `docs/pt/release_notes_v1.2.1.md` | Paired |
| Release notes v1.3.0 | `docs/en/release_notes_v1.3.0.md` | `docs/pt/release_notes_v1.3.0.md` | Paired |
| Release notes v1.3.1 | `docs/en/release_notes_v1.3.1.md` | `docs/pt/release_notes_v1.3.1.md` | Paired |
| Release notes v1.4.0 | `docs/en/release_notes_v1.4.0.md` | `docs/pt/release_notes_v1.4.0.md` | Paired |
| Release notes v1.4.1 | `docs/en/release_notes_v1.4.1.md` | `docs/pt/release_notes_v1.4.1.md` | Paired |
| Release notes v1.5.0 | `docs/en/release_notes_v1.5.0.md` | `docs/pt/release_notes_v1.5.0.md` | Paired |
| Release notes v1.6.0 | `docs/en/release_notes_v1.6.0.md` | `docs/pt/release_notes_v1.6.0.md` | Paired |
| Release notes v1.6.2 | `docs/en/release_notes_v1.6.2.md` | `docs/pt/release_notes_v1.6.2.md` | Paired |
| Release notes v1.6.3 | `docs/en/release_notes_v1.6.3.md` | `docs/pt/release_notes_v1.6.3.md` | Paired |
| Release notes v1.6.1 | `docs/en/release_notes_v1.6.1.md` | `docs/pt/release_notes_v1.6.1.md` | Paired |
| DuckDB 1.5.x compatibility plan | covered by `docs/en/roadmap.md` compatibility matrix | `docs/pt/duckdb_1_5_compatibility_plan.md` | Paired for decisions; PT carries the per-version validation records |
| Architecture | `docs/en/architecture.md` | pending | Internal/developer doc; translate when DEV workflow depends on it |
| Test report | `docs/en/test_report.md` | pending | Release evidence; translate or summarize per release |
| v0.4 review report | `docs/en/review_report_v0.4.md` | pending | Historical report; translate only if referenced publicly |

## Historical closeouts

These are local project-management records written in Portuguese:

- `docs/pt/phase1_closeout.md`
- `docs/pt/phase2_closeout.md`
- `docs/pt/phase3_closeout.md`
- `docs/pt/hotfix_v0.5.5_closeout.md`
- `docs/pt/hotfix_v0.5.6_closeout.md`

They are not user-facing manuals. English counterparts are optional unless
they become public release notes, onboarding material, or active DEV input.

## Required review before closing doc tasks

Before closing any documentation task:

1. Check whether the changed topic has both PT and EN surfaces.
2. Update both surfaces when both exist.
3. If only one language is updated, record the reason in the final report.
4. Keep examples and status labels aligned.
5. Keep roadmap decisions aligned in `docs/en/roadmap.md` and
   `docs/pt/roadmap.md`.
