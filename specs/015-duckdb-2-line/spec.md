# Spec 015: the DuckDB 2.0 line — rework, after the prototype

- **Status**: draft. The prototype is the branch `recon/duckdb-2.0-pushdown` (never merged; its
  commits from `f68b8e1` to `5f1a236` and the probe below). It is evidence, not a base: what follows
  may rewrite any of it. The research log is `design/005-duckdb-2-bump/PORT-LOG.md` (local,
  gitignored).
- **Date**: 2026-10-06
- **Author**: hugr-lab

## Summary

The bump to the DuckDB 2.0 line brings three changes at once:

- DuckLake's format `1.1-dev1`. It adds columns and a table, renames the inlined tables' metadata
  columns, and its migration re-runs on every writable attach.
- The mssql extension's 2.0 line: TLS verification (its spec 074), the remote-pushdown rewriter
  (079/080), and given-shape and parameterised calls (081).
- A DuckLake that throws away a registered third-party manager in the attach transaction of a 1.1
  catalog.

A prototype took the manager through all three and measured everything it touched. The measurements
overturned the plan the project had been working to since specs/004. The commit is **not** where a
large catalog's time goes: a DDL commit spends 86% of its time reloading the catalog, and the commit
itself is ~15 ms of it. So this spec has three parts:

- what the prototype proved;
- what we keep, what we redo, and what we drop;
- the target design, its dependencies on the mssql extension, and an order of work in which every
  step is measured before the next one starts.

## What the prototype proved

All numbers are from the 1000-table catalog: 10 schemas, 40 columns of mixed types per table,
~41k rows in `ducklake_column`. The tool is `scripts/bench/attach_probe.py`. It puts DuckDB's
QueryLog in front of the workload, which records DuckLake's internal connection too. The pushdown
arms are alternated and a warm-up run goes first, because the first attach of a process costs 2–3x
the rest.

**One attach is 27 statements, and none of them is per table.** The catalog load is the last eight:
snapshot, schemas, tables+columns (one statement, three correlated `LIST` subqueries), views,
macros, partitions, sort keys, and table stats. After the prototype, an attach costs **385 ms with
pushdown on and 389 ms off**; 7 ms of that is the manager's. The bench's `reattach` phase takes
**0.28 s**, down from 4.45 s on and 2.77 s off.

**A DDL commit is a catalog reload, twice.** One `CREATE TABLE` (41 columns) costs ~245 ms. Of that:

| what | ms per commit |
| --- | ---: |
| full catalog load, run **twice**: tables+columns 85 + 84, sort keys 26 + 1, views 6 + 6, macros 4 + 3, schemas and partitions ~2 each | **~210** |
| creating the inlined table (ours) | 5 |
| the commit batch (ours, one `mssql_exec`) | 3 |
| two `mssql_invalidate_cache` calls | 6 |

DuckLake caches the catalog by schema version, and a DDL commit makes a new version. Both loads run
**before** the commit batch, inside the same transaction. Why there are two has not been determined
yet. This is the bench's `create_tables` phase: 169 s for 1000 tables, the largest line of the
benchmark. **A server-side commit cannot touch it.**

**A data commit is five round trips.** A file-backed insert (200 rows) costs ~19 ms in steady state:

- the latest-snapshot read and the conflict check: 4.9 ms;
- the appender into `ducklake_file_column_stats`: 3.9 ms;
- the table stats read: 3.0 ms;
- the appender into `ducklake_data_file`: 1.2 ms;
- the commit batch: ~0.8 ms;
- the rest is local: writing the parquet file.

An inlined insert (2 rows) costs the same ~19 ms. A procedure can collapse these round trips into
one.

**The pushdown rewriter is slow on one shape only**: many distinct remote scans in one plan. With
1000 distinct tables under one `UNION ALL`, each read `LIMIT 0`, planning costs 2.95 s on and 1.20 s
off at mssql `spec/079-e2`. On the mssql fix 998660e the same plan costs 0.63 s on and 0.016 s off.
**Corrected 2026-10-06: there is no such gap.** The probe wrote its list of inlined tables as CSV
with the header, so the first branch named a table `table_name`: every `--union-distinct`
statement it ever measured failed (*Catalog Error*), and failed differently with pushdown on and
off - the 0.63/0.016 above, and a re-run at 11.0/7.9 s that was mssql-extension#412's full reload on
that failure. With the header fixed, on mssql 4e8df71 (#407 + #413): 1000 branches cost 2.8–3.0 s
with pushdown on and off alike on the first run in a session (the cold metadata of 1000 tables),
0.18 s on and 0.16 s off on the second.
The fix removed the round trips; the dry run's own CPU is still there. Exactly one statement of an
attach has this shape: DuckLake's probe of the inlined tables' column names. The prototype's own
migration no longer issues it.

**A given shape halves a scan.** The manager's latest-snapshot read, 100 calls in one transaction:

| | pushdown on | pushdown off |
| --- | ---: | ---: |
| `mssql_scan` (describes the statement first) | 155 ms | 132 ms |
| `mssql_scan_unsafe` (shape given) | 70 ms | 72 ms |

**Composition works.** Inside a transaction, these all run on the pinned connection:

- a catalog read beside an unsafe scan;
- two unsafe scans;
- a `UNION ALL` of a catalog read and an unsafe scan.

specs/008 kept every server scan as the sole source of its query because these failed. That
restriction can go.

**Defects found by the prototype:**

- The 1.0 → 1.1 migration cannot run on SQL Server. DuckLake's `{IF_NOT_EXISTS}` placeholder has no
  T-SQL form, so the first column that already exists fails with `error 2705`, and the error is
  swallowed into a warning.
- The shaping assumed its own format and died on a 1.1-only table (`error 4902`).
- The server-side commit merged per-table bounds as text: `max '9'` for values 0..49. DuckDB built a
  perfect-hash aggregate on that bound, and the query failed.
- The server-side commit's size threshold is checked after the local staging. Armed, it costs 2x on
  small commits: `second_commits` went from 21 s to 43 s.
- `make tidy-check` matches no file. ci-tools' pattern is `src/.*/`, and our `src/` is flat.
- `make test-integration-fast-path` is not run in CI. That is how the bounds bug survived.

## Prototype → rework: kept, redone, dropped

| prototype | verdict | why |
| --- | --- | --- |
| our own 1.0 → 1.1 migration in T-SQL (overriding the `Migrate*` virtuals, every step guarded, the rename all-or-nothing) | **keep** | it is the only way to upgrade a catalog; DuckLake's own SQL is never edited |
| shaping guarded by table existence rather than by version | **keep** | the version says what should exist; the server says what does |
| the shape stamp also standing for the migration (`SHAPE_VERSION` 6) | **keep** | 4.45 s → 0.28 s per attach |
| all six manager scans on `mssql_scan_unsafe` | **keep** | half the cost of every scan |
| `given_shape.test`, `migrate_v11.test`, the bounds regressions | **keep** | |
| TLS in the test DSN (`TrustServerCertificate=yes`) | **keep** | mssql's spec 074 refuses an unverifiable certificate |
| the probe and `metadata-log` taking the DSN from the environment | **keep** | every finding above came from them |
| strict-batch guard scoped to `DUCKLAKE_LATEST_VERSION`, a kinds table for 1.1 only | **redo** (R1) | with both formats supported, existing 1.0 catalogs would silently lose the T-SQL batch |
| typed bounds via `TRY_CAST(… AS DECIMAL(38,10))` | **redo** (R5) | it rounds at the tenth digit, so a bound can come out tighter than the data — a wrong bound |
| the ducklake patch: `CreateVersionedManager` hook plus a header-only `DuckLakeMetadataManagerV1_1` | **drop** (R1) | the manager stops depending on surviving the attach |
| mssql pinned to a local commit (a71c57c) | **temporary** | waits for a pushed ref |
| phase 2's `#temp` + BCP apply as the road to speed | **demote** (R5) | it addresses ~15 ms of a 245 ms DDL commit; it stays for large data commits only |

## Target design

### R1 — registration and formats: both 1.0 and 1.1, no patch

**How the 2.0-line ducklake works.**

- A manager is created **per transaction**, from the registry, by `MetadataType()`. The factory is
  not told the version, and it should not be: the version belongs to the catalog.
- Everything that depends on the version is driven from `catalog.SupportsV1_1Metadata()`, at 28
  sites — never from the manager's class.
- The manager's class matters for exactly seven virtuals, and only when a catalog is created: six
  catalog DDL statements, plus `GetVersionString()`.

**Where the swap happens, and where it does not.** `SetVersionedMetadataManager` replaces a class
it does not know with a stock manager. It does that only at format 1.1, and only in the attach
transaction. The migrations run on our manager before the swap. Every later transaction gets our
manager back from the registry.

**The rule, therefore: the manager does nothing in the attach that it depends on.** The collation
probe and the shaping move from `InitializeDuckLake` and `ProbeServerCapabilities` to the **first
use** in a transaction of ours, behind the stamp:

- one `mssql_scan_unsafe` of the stamp, per process and per catalog;
- `EnsureCatalogShape` when the stamp is behind.

At 1.1, the stock manager creates a catalog with stock DDL, and our shaping converts it. Converting
a catalog created by someone else's DDL is the job the shaping was written for.

**To verify first.** The stock 2.0-line `InitializeDuckLake` must be able to create a catalog
through the 2.0-line mssql writer (its spec 080). One integration run on an untouched ducklake
answers that. Fallback if it cannot: create new catalogs at 1.0 by giving
`ducklake_default_version` a default.

**The commit batch must recognise both formats.** At 1.0, the kinds table is the 1.1 one without
the trailing columns of five tables: `data_file`, `delete_file`, `file_column_stats`,
`table_column_stats` and `schema`. The strict guard checks against the catalog's own format, so an
unrecognised statement is an error at either format. A 1.0 catalog keeps the T-SQL batch it has
today.

**Upstream.** Throwing away the registered manager is upstream's bug, and ducklake#1066's libSQL
manager hits the same problem. The fix is one line: leave alone a manager whose
`GetVersionString()` already equals the requested version. To be proposed, without urgency;
nothing here depends on it.

### R2 — the migration (as prototyped)

The order of the steps:

1. The inlined data tables' metadata columns are renamed to `_ducklake_`, in one transaction under
   `XACT_ABORT`. The list comes from `ducklake_inlined_data_tables`. The inlined deletion tables keep
   their names.
2. Columns are added behind `COL_LENGTH` guards, in this catalog's types.
3. `ducklake_view_column_tag` is created behind `OBJECT_ID`.
4. The version is moved, from `1.0` or `1.1-dev1` only.
5. The stamp is dropped.

Two T-SQL facts cost a round each in the prototype:

- `SELECT DISTINCT @v += …` has no defined result. The batch uses `STRING_AGG` over a `DISTINCT`
  derived table instead.
- Joining a BIN2 `VARCHAR` to `sysname` needs `COLLATE DATABASE_DEFAULT`.

The upgrade is explicit: `ATTACH … (AUTOMATIC_MIGRATION TRUE)`. A plain attach of a 1.0 catalog
stays at 1.0, and that is supported (R1).

No performance work is planned for the migration: it runs once per catalog, when the format
changes. The only cost that matters here is DuckLake *calling* it again on every writable attach
while the format is `1.1-dev1`. That is attach cost, not migration cost, and R3's stamp check makes
the repeated call return at once. When 1.1 is final, the repeated calls stop.

### R3 — shaping and the migration marker: two stamps, read together

- Every statement that names a table is guarded by `OBJECT_ID`.
- **The shape stamp** (`mssql_ducklake_shape` = `SHAPE_VERSION`) is written last by the shaping, and
  it means only that: the catalog has this build's keys, collations and indexes. R1 moves the
  shaping's trigger from the attach to first use.
- **The migration marker** (`mssql_ducklake_migration` = the format plus the revision of our
  migration, e.g. `1.1-dev1/1`) is written as the last step of our migration. On every writable
  attach of a dev-format catalog, `MigrateV10Dev` compares the marker with the build's value. If
  they are equal, it does nothing. If not, it runs the migration (idempotent) and rewrites the
  marker. The revision exists because upstream can add a column under the same `1.1-dev1` name:
  raising the revision brings already-migrated catalogs along, and only them.
- Both are extended properties on `ducklake_metadata`, which DuckLake never reads. A row in its
  key/value table would not do: DuckLake reads every row of that table on every attach. Both
  properties are read **in one statement**, the one that reads the stamp today, so the check costs
  no extra round trip.
- The prototype tied the two into one stamp (`SHAPE_VERSION` 6 meant "shaped and migrated"), which
  forced the rule "move `SHAPE_VERSION` when the migration changes". With two markers that rule is
  gone: the shaping and the migration move independently.
- **Several nodes attaching a new catalog** (measured 2026-10-14, `make test-concurrent`, six
  writer processes per round): 2-3 of 60 writers were lost in one run of three, 1205 in the marker
  read at ATTACH - on the old pins and the new alike. The deadlock graph: the marker read held S on
  a `sysxprops` row and waited for Sch-S on `ducklake_metadata`; another node's migration batch held
  Sch-M there (rewriting the marker) and waited for X on that row. Two defects behind it:
  - a catalog this build *created* carried no migration marker, so every writable attach until the
    first migration finished ran the whole batch. The shaping now writes the marker too, when the
    server says everything the migration adds is there and the version is `1.1-dev1` - which is
    true of a new catalog;
  - nothing ordered the three: the shaping took the `mssql_ducklake_shape:<schema>` applock, the
    migration and the read did not. The migration now runs in a transaction of its own under that
    lock, exclusive, and re-checks the marker under it - the nodes that waited do nothing; the read
    takes it shared for its one statement (owned by the session and released in the same batch:
    held by the attach transaction it would make the attach's own shaping a conversion two
    attaches deadlock on; the same session holding it exclusively is granted at once, verified).
  After: 0 of 60 in five runs.
- **Format 1.1, final** (ducklake#1799, 2026-10-17; pinned at `ca86db02` with DuckDB `f8f3f4dcd95`).
  `1.1` replaces `1.1-dev1` as the latest format, and DuckLake no longer evolves a dev catalog in
  place: a plain attach of a `1.1-dev1` catalog refuses and asks for `AUTOMATIC_MIGRATION`, which
  runs the one migration `MigrateV10(from_dev1)` - from `1.0` and `1.1-dev1` alike. So:
  - `MigrateV10Dev` is gone, and with it the per-attach re-run this section was about. The marker
    stays (`1.1/1`): it is what the nodes that waited on the shaping lock read to do nothing. A
    `1.1-dev1` catalog an earlier build migrated carries `1.1-dev1/1`, so its migration runs again,
    guarded as ever, and moves the version from `1.1-dev1` to `1.1`.
  - Upstream's migration gained two data repairs, and both are T-SQL in our batch, outside the
    attach transaction like the rest of it. The struct-field defaults a rename lost
    (`MigrateRenamedFieldDefaults`) are an `UPDATE … AS … FROM` with no T-SQL form. The schema
    versions of older inlined tables (`MigrateInlinedSchemaVersions`) would run through duckdb, but
    inside the attach transaction, holding locks on `ducklake_schema_versions` while the shaping, on
    a connection of its own, may rebuild that table's key. `migrate_v11.test` removes such a row
    from a 1.0 catalog and checks the migration restores it.
  - The migration marker is no longer read: only `MigrateV10Dev` asked it. The batch still checks it
    under the shaping lock.
  - DuckLake now substitutes placeholders outside quoted text only (`ReplacePlaceholders`, so a value
    that spells one is left alone), and dropped `{METADATA_SCHEMA_ESCAPED}`. Our server scans carry
    their T-SQL as the string literal of `mssql_scan(_params)_unsafe`, so their `{SNAPSHOT_ID}` and
    schema went to the server raw - every attach failed, and with the attach fixed the conflict
    check still did: `make test-concurrent` lost 42 of 60 writers, which the one-connection suite
    never reaches. The manager now substitutes, the plain way, in its own server scans only
    (`SubstituteServerScanPlaceholders`); `write_shapes.test` commits two transactions from two
    connections so the suite runs the conflict check too (it fails without the fix).
  - The rest of the port: the global stats query lost its table filter, ours
    adds it before the `ORDER BY` (and fails loudly if that anchor moves); the deletion-table
    lookup lost its create path (the batch's DDL creates the table, through the Execute seam);
    `DroppedTablesStayReadable` answers `false`, as on postgres and sqlite.
  - DuckLake now refuses to inline a negative interval (ducklake#1727): it could not be flushed to
    Parquet. `inlined_rows.test` asserts the refusal and keeps a large positive one.
- **ducklake `dcf71031` on DuckDB `d54cbbe3df1`** (2026-10-20; the commit community-extensions builds
  as `v2.0.0`). The re-audit found four things:
  - **The migration gained another repair.** `MigrateRetypedBounds` clears statistics bounds that
    older versions stored in the wrong type: a FLOAT bound read as DOUBLE, a timestamp finer than
    its column, a timestamptz that lost its nanoseconds. Such a bound can prune away rows. It runs
    in the base `MigrateV10`, which we replace, so it is T-SQL in our batch now.
    - One difference from upstream: DuckLake clears a DOUBLE bound when its text is a FLOAT's
      shortest form. T-SQL cannot print that form, so ours clears any bound a REAL does not hold
      exactly. More bounds lose pruning, and no row is lost.
    - `migrate_v11.test` writes such a bound and checks that the migration clears it and the rows
      come back. The test fails without the repair.
  - **A commit statement no test had written.** It predates this pin: `ALTER … TYPE` from FLOAT to
    DOUBLE over a file makes `WriteFloatWidenedStats` rewrite the column's bounds. Its
    `(table_id, column_id) IN ((t, c), …)` is not T-SQL, so the batch sent it to the base path.
    - The batch now recognises it: a joined `VALUES`, and the widened DOUBLE in
      `CONVERT(…, 3)`'s 17 digits. That is the same DOUBLE as DuckDB's shortest form, only spelled
      differently.
    - `write_shapes.test` widens a FLOAT over a file and prunes on both sides of the FLOAT 1.1.
  - **The conflict check is a virtual now:** `GetSnapshotAndStatsAndChangesQuery(snapshot, …)`, as
    postgres overrides it. Ours returns the T-SQL statement instead of swapping DuckLake's text in
    `Query`. DuckLake's text is still compared with our copy at attach.
  - **Every `ORDER BY` in DuckLake's queries says `ASC` now.** The two anchors on that text moved
    with it: the copy of the conflict-check query and the global stats query's `ORDER BY`. The
    catalog load's column filter (above) is DuckLake's own now, and our rewrite is gone.

### R4 — reads: the catalog load is the target

The load is DuckLake's eight statements over the catalog path. Its tables+columns statement costs
85 ms on 41k column rows. DuckDB pulls those rows and builds the nested lists locally, because the
rewriter vetoes nested-type constructors. A DDL commit runs the load twice.

1. **Why twice — answered, and both halves are upstream's.** Traced on the 1000-table catalog by
   DuckDB connection and query id (`attach_probe.py`, `duckdb_logs.connection_id` /
   `query_id`). Each `CREATE TABLE`'s metadata transaction runs:
   - **the load at its start snapshot N.** The previous commit created schema version N, and
     DuckLake's cache, keyed by schema version, holds only the previous one, so it misses. That
     cache is not filled from the committed state after a commit; filling it is upstream work,
     close to incremental loading;
   - **a full build at the commit snapshot N+1, before N+1 is written.** `ducklake_transaction_state.cpp:1788`:
     a commit that creates tables calls the static
     `DuckLakeMetadataManager::BuildCatalogForSnapshot` — every table, column, view, macro and sort
     — and uses **only `existing_catalog.partitions`** from it, for `WriteNewPartitionKeys`. About
     105 ms of the ~245 ms. Because the function is static, it bypasses the `GetCatalogForSnapshot`
     virtual: a prototype that reused the previous load through that virtual never fired, which is
     how this was found (eight virtual calls, twelve executed loads).

   **Nothing safe to do here.** Its statements reach our `Query` exactly like a real load. Answering
   them "empty except partitions" would make correctness depend on upstream reading nothing else
   from that object. The upstream fix is small and measured: query the partitions, not the
   catalog. Filing it is the owner's decision (it is a third-party repository). A `DROP TABLE`
   commit makes no such call: one load per commit.
   **And a third place, measured after: the flush.** `ducklake_flush_inlined_data` costs ~214 ms a
   table on the 1000-table catalog, and ~165 ms of that is a full catalog load **per table**. Each
   table's flush asks for its schema version's `begin_snapshot`
   (`SELECT begin_snapshot FROM ducklake_schema_versions WHERE table_id = ? AND schema_version = ?`)
   and loads the whole catalog at that historical snapshot, to read the inlined rows with the schema
   they were written under. Tables created in different schema versions share no cache entry. This
   is upstream's per-schema-version whole-catalog load (specs/005 D12), and it is the bench's
   `flush_inlined` phase (135–144 s).

   **So the cost to attack is one catalog load, ~165 ms here.** `create_tables` pays it twice per
   table, the flush once per table, an attach once.

2. ~~**The tables+columns load as our T-SQL.**~~ **Measured, and not worth it.** The catalog in
   question has ~41k rows in `ducklake_column`, and the time is mostly moving them over TDS:

   | what is read | ms |
   | --- | ---: |
   | DuckLake's tables+columns statement, catalog path (in a transaction, as a commit runs it) | 76–82 |
   | the same tables × columns as one T-SQL join, without the tags | 80–93 |
   | the same through T-SQL with `FOR JSON` for the nested parts | 312–337 |
   | all of `ducklake_column` through the catalog path, nothing else | 56–62 |

   (A first measurement that wrapped the statement in `SELECT count(*)` read 22–33 ms. That was the
   optimizer dropping the correlated subqueries and the unused columns; the numbers above
   materialise the full result.) Three quarters of a load is the transfer of the column rows. No
   rewrite of the statement on our side can beat it, and the server-side join with JSON is four times
   slower. What helps is *not loading*, and all three avoidable loads are upstream's. M1 loses its
   point with this.
3. **Composition.** The file-column-stats CTE from specs/008 becomes a direct scan.
4. **Later:** all eight load statements from one call, when multiple result sets exist (M2).

Incremental loading — only what changed since the cached schema version — is upstream work, and
the real answer at large scale. It is noted, not planned.

### R5 — the commit

**Bounds, exact.** The per-file bounds (`ducklake_file_column_stats`) are what file pruning reads,
and they are inserted verbatim. The per-table bounds (`ducklake_table_column_stats`) are what the
planner reads, and when the server applies a commit, the server merges them. The merge must
compare exactly, in the column's order:

| DuckLake type | compare as |
| --- | --- |
| `int8…int64`, `uint8…uint32` | `BIGINT` |
| `uint64` | `DECIMAL(20,0)` |
| `decimal(p,s)` | `DECIMAL(p,s)`, from the type string |
| `float`, `double` | `FLOAT(53)`: DuckLake writes 17 significant digits, so the text round-trips; scientific notation parses too |
| `hugeint`, `uhugeint` | open — `DECIMAL(38,0)` stops at ±10³⁸, and HUGEINT goes up to ±1.7·10³⁸ |
| dates, timestamps, booleans, strings, blobs, uuids | BIN2 text order, which is already DuckDB's |

A value that cannot be compared exactly leaves the per-table bound NULL. DuckLake reads NULL as "no
statistics": file pruning is not affected, and only the table-level bound is lost. A guessed bound
is never written.

**Measured (2026-10-06): the merge goes to the client.** Both merges were built behind
`MSSQL_DUCKLAKE_STATS_MERGE` (`client` by default, `server`) and compared:

- **Correctness.** One workload of edge cases went through the client loop and through both merges:
  negatives of differing lengths, a 128-bit HUGEINT, doubles in exponent form, dates, timestamps,
  `timestamptz`, an all-NULL column turned sticky-unknown, a partitioned multi-file commit. The
  stored per-table stats were byte-identical in all three. The client merge matched on its first
  run. The server merge needed a second: the first run wrote `0` for an unknown NaN flag and
  exactness for an absent bound — the second copy of the rules drifting, which is exactly the risk.
- **Speed.** The 1000-table bench with the apply engaged on every commit
  (`MSSQL_DUCKLAKE_SERVER_COMMIT_MIN_FILES=1`); `second_commits` is 1000 data commits of one file
  each:

  | | client loop | apply, client merge | apply, server merge |
  | --- | ---: | ---: | ---: |
  | `second_commits` | 21.3 s | 77.8 s | 166.8 s |
  | total | 491.9 s | 552.2 s | 637.5 s |

  The server merge costs ~90 ms more per commit than the client merge for the same apply.

The decision is the client merge, and the server merge's code goes.

**The `#temp` apply itself is 3.6x the client loop on a one-file commit**, and this breakdown is
why the small-commit design below has no temp tables at all (applied commit ~76–96 ms against
~19 ms):

| what | ms per commit |
| --- | ---: |
| DuckLake's local staging: one `INSERT` per column (41) into duckdb temp tables | 16.4 |
| three `COPY … TO` — one BCP per staged table | 24.0 |
| the apply batch | 18.5 |
| reading the result back from `#temp` | 6.4 |
| the latest snapshot and the conflict check | 8.0 |
| the lock and the stats read (client merge) | 5.1 |

**What is left of a data commit, measured after D7.1 and R5.** A one-file data commit costs ~21 ms
in steady state, the same with the appender on or off. With it off, the appender's two round trips
(6 ms) go, but DuckLake adds a schema/table path lookup (3 ms) for the `INSERT … VALUES`. What
remains are three reads DuckLake's protocol makes on the client: the transaction's snapshot, the
conflict check with the stored stats, and the paths. Then the batch, and ~8 ms of local work
(writing the parquet file). With the merge on the client (above), a server procedure cannot remove
those reads. **The small-commit procedure is worth a few milliseconds at most and drops in
priority**; it still waits on M5.

D7.1 is done: with the apply armed at its default threshold, `second_commits` is 20.8 s, against
21.3 s for the client loop and 43 s for the prototype.

**Small commits: one call, no temp tables.** Most commits are small. A data commit's five round
trips become one:

```
mssql_scan_params_unsafe(ctx, 'EXEC dbo.ducklake_commit @payload = @p', {'p': <json>}, columns := {…})
```

- The payload carries the commit's rows: the data file, a stats row per column, the snapshot and
  its changes. The server reads it with `OPENJSON`, which needs SQL Server 2016; the catalog already
  needs 2019.
- Inside the procedure: snapshot allocation, the conflict check, the typed bound merge, and the
  retry.
- The snapshot id comes back in the same round trip. That also removes the separate `#temp` read
  and the latest-snapshot scan.

This depends on M5: the scan must run exactly once. The JSON payload stands in until TVPs exist
(M3). Measured target: the 19 ms data commit, minus the round trips it saves.

**Large commits** keep the prototype's `#temp` + BCP apply, which was measured at 0.40x at 256
files. Its threshold is now decided **before** staging: the count is in
`LocalTableDataChanges::new_data_files`.

**Schema-changing commits** go through the same procedure once data commits are measured. They are
small in rows. Their cost is the catalog reload (R4), not the commit, so they come after R4.

### R6 — pins, tooling, CI

| piece | rework | before merge |
| --- | --- | --- |
| duckdb | the 2.0 line | a released tag |
| ducklake | **untouched** (R1) | the bump's SHA |
| mssql | hugr-lab/mssql-extension#407 head 9f369d5 (pushed; 081 on top of main 88fe137) | a release tag |
| `CMakeLists.txt` | the new `format.py` wants 80 columns | ~~one reformat commit~~ done; `make format-check` passes |
| `make tidy-check` | the pattern without the trailing slash | validated in CI |
| fast-path suite | — | in CI |
| bench catalog | in its own schema | the integration suite resets `dbo`, and it wiped the bench catalog three times |

## Against postgres, measured (2026-10-06)

The same reduced bench (1000 tables, 10 schemas, 40 columns, no deep history, no partitioned tables)
on both backends in one run. postgres_scanner is built from duckdb-postgres `main` (no binary exists
for a dev duckdb), with one call patched for our duckdb pin.

| phase | mssql | postgres | mssql / postgres |
| --- | ---: | ---: | ---: |
| `create_tables` | 179.3 | 186.7 | 0.96 |
| `first_commits` (inlined inserts) | 25.8 | 18.2 | **1.42** |
| `first_commits`, after the inlined rows went into the run (mssql re-run, same bench) | 18.8 | 18.2 | 1.03 |
| `second_commits` (file-backed) | 21.9 | 63.7 | 0.34 |
| `flush_inlined` | 147.6 | 137.1 | 1.08 |
| `merge_adjacent` | 9.3 | 30.1 | 0.31 |
| `partitioned_merge_adjacent` (a merge over the whole lake here) | 119.1 | 82.2 | **1.45** |
| `filtered_read` | 0.44 | 0.22 | **2.01** |
| `table_info` / `cleanup_files` / `deep_read_filtered` | 0.06 / 0.10 / 0.09 | 0.01 / 0.005 / 0.01 | **5–20** |
| reattach phases | 0.4–0.7 | 0.9–1.3 | 0.35–0.72 |
| **total** | **507.5** | **522.4** | **0.97** |
| total, that re-run | 493.2 | 522.4 | 0.94 |

**On this line the mssql backend is no longer the slower one overall.** The two largest phases,
`create_tables` and `flush_inlined`, are at parity. Both are dominated by upstream's catalog loads,
and the postgres manager pays those loads exactly as we do: its reads go through the base path.

Where postgres is still ahead:

1. **inlined inserts**, ~7.6 ms a commit — narrowed since. The user's rows took DuckDB's DML path
   through the attached catalog: their own round trip (~7 ms), which also split the T-SQL run around
   them. `WriteNewInlinedData` is now ours: the rows are rendered as T-SQL literals and joined to the
   run, so the whole commit batch is one `mssql_exec`. A row set with a value we do not render (an
   alias type, a nested one, `ENUM`, `BIT`, `VARIANT`, `GEOMETRY`, a date past four-digit years, a
   string with a NUL) goes to the base as before; `MSSQL_DUCKLAKE_NO_INLINED_TSQL=1` sends them all
   there. What the server holds was compared against the DML path row by row over every scalar
   type and its extremes: identical, an interval in DuckLake's own `months/days/microseconds` form
   included — except where the DML path is wrong: it substitutes the commit's snapshot id into a
   user string that contains `{SNAPSHOT_ID}` (the base's placeholder replacement runs over the user's
   values too; ours never puts the values through it). `inlined_rows.test` pins both.
   `mssql_exec_params` was measured first and lost: inside `sp_executesql` forced parameterization
   does not apply, so the run compiled on every commit — 14 ms a commit, against 4 for the same run
   as literals in a plain batch, and 7–8 for the variants that keep the run's text constant
   (`EXEC(@rest)` plus parameters, or two calls). Measured on the 1000-table lake, the first insert
   into a fresh table: **~21 → ~16.5 ms** steady. What is left of such a commit is DuckLake's: the
   snapshot read (3 ms), the table stats read (2–3), the inlined-table lookup (2), and the run with
   the commit itself;
2. **a merge of adjacent files over the whole lake**, 37 s — decomposed, and not ours. One merge
   over the 1000-table lake costs 113.8 s, 9 statements a table, and **~91% of it is catalog loads**:
   per table one full load at an old schema version (tables+columns 72 ms, the building after the
   sort keys 17.6, views 5.8, macros 3.7, schemas 2.5, partitions 2.2 — ~104 ms of the 113.8). The
   file list for the compaction itself is 7 ms, the schema-version lookup 1.4. The cause is in
   DuckLake's compaction (`can_merge_into_latest`, `ducklake_compaction_functions.cpp:307-333`): a
   file whose schema version is not the *lake's* current one has its table looked up at that
   version, and that lookup loads the whole catalog as it was. Every table of the bench was created
   by its own DDL commit, so every table has its own version and every table pays a load whose size
   grows with the tables that existed then. postgres pays the same loads; the gap is the price of
   each. A rewrite of the load cannot beat its transfer (above), and a partial catalog cannot be
   returned (it is cached by schema version and serves time travel). The fix is upstream's: compare
   the table's own schema version, or look up one table without the whole catalog. Filing it is the
   owner's call;
3. **the read path** — closed since. The postgres manager overrides `GenerateFileListQuery` and the
   file-column-stats CTE and runs the whole file-list query natively in postgres through one
   `postgres_query`; ours went through the catalog path piece by piece. Now ours does the same: the
   file list is DuckLake's query, its casts and the few non-T-SQL spellings rewritten (`TRY_CONVERT`,
   `COALESCE` extremes for `MIN`/`MAX`, `contains_nan`, `IS DISTINCT FROM`, `NULLS LAST`), sent as one
   `mssql_scan_params_unsafe` with the shape given. A filter it does not cover goes to the catalog path
   (strict mode: an error naming it); `MSSQL_DUCKLAKE_NO_SERVER_FILE_LIST=1` forces the catalog path.
   Every constant, the table id, the column ids and the snapshot are **parameters**, so the text is
   one per filter shape, whatever the table or the value, and no literal has to survive the
   database's code page (a `раздел3` literal did not, before). Measured, 500-table lake, a
   range read of one table: catalog path 13 ms, server statement 9–11 ms (postgres: 10 ms). Over 40
   reads of different tables with different bounds the server holds 2 prepared plans used 80 times —
   identically under `PARAMETERIZATION SIMPLE` and `FORCED`, so the read no longer depends on
   specs/012's best-effort option. `read_pruning.test` pins the pruning type by type, file against file.

The errors in both runs' logs are the reduced configuration's (queries for partitioned and deep
tables it was told not to make), identical across every run of the day and on both backends.

## A file-backed commit, 1.5.6 against 2.0 (measured 2026-10-06)

The same 20 commits (200 rows, the bench's width) on both lines, interleaved three times on one
machine, every step timed from the query log: **15.5 ms a commit on 1.5.6, 23.2 on 2.0.** The
round trips are the same five on both - the snapshot read, the table stats read, the two appenders,
the batch - so the difference is in what each costs:

- **the batch, +4 ms.** DuckLake's v1.5 head writes the per-column statistics refresh as one
  `UPDATE` per column (41 here) instead of one `UPDATE ... FROM (VALUES ...)`, to sidestep a
  DuckDB-catalog bug with long strings beside NULLs in a multi-row VALUES; the batch grew from 4
  statements and 2.6 KB to 44 and 11 KB. `UpdateGlobalTableStatsSql` is static, so `Execute`
  gathers a run of those statements for one table (exactly that shape, the column ids distinct)
  and sends them as one statement again, its booleans bare 1/0 rather than a cast each - the text is
  parsed on every commit. Equal to the base path row for row; `write_shapes.test` pins the shape.
  **23.2 → 19.5 ms.**
- **the rest, ~4 ms, is not ours**: DuckDB 2.0's parquet write (+1.3 ms around the COPY), its
  parser (+0.3–0.5 ms per statement), and the appenders (+1.4, the column-stats rows two columns
  wider at format 1.1). The manager's own reads are at parity: `mssql_scan_unsafe` in a
  transaction costs 2.14 ms against 1.5.6's `mssql_scan` at 2.09.
- **`mssql_scan` itself regressed** on the mssql line we pin: 0.62 → 3.47 ms in autocommit, 2.09 →
  4.70 in a transaction, for `SELECT TOP 1` of two columns. The manager no longer uses it, but users
  do; for the extension.
- **`AUTO_UPDATE_STATISTICS_ASYNC`** (specs/017) costs the commit nothing: 20.1–20.9 ms either way.

## The flush's one commit, past the server's memory (measured 2026-10-06)

Both 2.0 runs of the full bench had one error, in `flush_inlined`: *SQL Server error 701: There is
insufficient system memory in resource pool 'default'* (the integration server runs with 2 GB).
The flush of 1000 tables is ONE commit, and the T-SQL run sent it as ONE `mssql_exec`: per table a
`ducklake_table_stats` update, the column-stats refresh (41 statements before the coalescing above,
one after) and a `DELETE` from its inlined table - ~3000 statements, ~2.7 MB (11 MB before the
coalescing). SQL Server parses and compiles a batch whole, and the cost is superlinear: 0.27 MB
took 218 ms, 0.80 MB 1245–1820 ms. A run now goes as several calls past 256 KB, cut between
statements, all on the transaction's connection - the commit stays one transaction. At 300 tables
the commit's run went from one 0.80 MB call in 1820 ms to three of at most 0.28 MB, ~0.7 s together;
64 KB is worse again (twelve calls). `MSSQL_DUCKLAKE_RUN_LIMIT_KB` overrides it; the suite passes
with it at 1 KB, every statement nearly its own call.

## The lake-wide merge against postgres, query by query (measured 2026-10-06)

The upstream cause of `partitioned_merge_adjacent` 64 → 121 s (postgres 9.7 → 85 s) is DuckLake's:
since its v1.5 head `can_merge_into_latest` looks every candidate file's table up at the file's
schema version when it is not the lake's latest, a full catalog load per table, where the old pin
loaded only for groups it was about to merge. Not ours to change, and not filed (the owner's call).
**The 121 against 85 is ours.** Same build, the same 300-table lake on both, the DuckLakeMetadata
log's own elapsed time per query: 16.3 s on SQL Server, 11.9 on postgres; two thirds of the
difference is the tables+columns load (8.0 s against 5.0).

The server's statistics said why: of the merge's 18.7 s, SQL Server worked 4.4, and 3.95 of that
was one statement - all of `ducklake_column`, 12,300 rows, for every load (3.6M rows for 293
loads). The statement filters the columns *after* its `LEFT JOIN` (`((<visible>) OR column_id IS
NULL)`), where no filter can be pushed below the join, so every load reads every column of every
version on any backend - postgres just pays less a row (with or without the mssql extension's
pushdown, and with or without TLS, the same). Our `Query(snapshot)` now moves that filter into the
joined table, matched on the template's exact text: 3.6M → 1.5M rows, the scan 3.95 → 1.97 s on
the server, **the merge 18.4 → 16.7 s (postgres 16.4)**. The loaded schemas at every version of a
table with dropped, renamed, added nested and re-defaulted columns are identical to the base's.
`MSSQL_DUCKLAKE_NO_LOAD_REWRITE=1` turns it off. *Superseded at ducklake `dcf71031`*: DuckLake now
filters the columns inside the joined table itself (its #66), so the rewrite and its switch are gone.

Found on the way, for the extension: a query naming a table that does not exist loads every
schema's metadata of the catalog's database (DuckDB's "did you mean" enumeration), and on this
line it does so on every such query - 27–34 s each on a 4,724-table database, 0.011 s cached on
v0.2.5 (hugr-lab/mssql-extension#412).

## Why postgres is faster on the same statements (measured 2026-10-06)

DuckDB and DuckLake are the same on both sides, and so is their work on each statement (parse,
plan, the `LIST`/`STRUCT` building). What differs is one remote scan. Per statement, inside a
transaction, wall and client CPU over 1000 statements (mssql at #407 + #413, 4e8df71):

| | wall | client CPU |
| --- | ---: | ---: |
| `mssql_exec('SELECT 1')` | 0.66 ms | 0.23 |
| `postgres_execute('SELECT 1')` | 0.78 ms | 0.15 |
| a one-row catalog scan, SQL Server | 0.96–1.01 ms | 0.36–0.39 |
| the same, filter constants as literals | 0.73 ms | 0.30 |
| a one-row catalog scan, postgres | 0.48–0.50 ms | 0.22 |

The bare round trip is not slower on SQL Server. The difference is the mssql extension's work per
catalog scan - +0.15 ms of client CPU and +0.3 ms of waiting, ~0.3 ms of which is the filter's
`DECLARE ...; EXEC sp_executesql` (a new ad-hoc batch per call). A catalog load is ~15 scans, so
~9 ms a load (`evolution_read_latest`: 154 loads, 7.3 s against 3.3; ~1 s more was pushdown
planning the vetoed tables+columns statement: 7.3 → 6.2 s with it off).

Two things tried on our side, and not kept:
- **the load prefetched in one call** (all visible rows of its 14 tables in one wide `UNION ALL`,
  DuckLake's six statements run locally on temp copies, identical results): 36 → 33 ms a load at
  150 tables, 37 → 30.5 ms on a one-table catalog. Most of a small load is DuckDB's own planning of
  six correlated statements, and the 15 temp tables ate half of what the round trips saved.
- **literal filters on the manager's connection** (`SET SESSION mssql_scan_parameterize_filters =
  false` when the database is FORCED): faster on a repeated statement, *slower* on the real load
  (4.6 → 5.2 s for the 154 loads) - every snapshot id makes a new text, and the extension's describe
  cache is keyed by text.

What is left is the extension's per-scan cost (M1: the joins of a vetoed plan pushed with the
`LIST` built locally - one statement instead of five; pushdown not planning what it will veto) and
upstream's loads.

## The metadata database's ATTACH, and cold reads (measured 2026-10-07)

Measured with a trace of every metadata round trip (`mssql_ducklake_trace`, the manager's calls and
DuckLake's query callback) beside the servers' own (Extended Events, postgres' statement log).

**The server's memory first.** At `MSSQL_MEMORY_LIMIT_MB=2048` SQL Server shrank its target to ~0.5
GB under the 1000-table bench: an almost empty plan cache, compiles stalling 0.7–41 s on
`CMEMTHREAD`, new logins timing out - and the flush's final commit (a 262 KB batch that replays in
0.33 s) timing out at 30 s, its locks then blocking `merge_adjacent` for 22 s. At 8192
(`MSSQL_DUCKLAKE_MEMORY_MB`, the docker setting) the run is clean. The numbers below are at 8 GB.

**Steady reads are at parity.** The same table read 200 times: 163 ops/s against 159 on postgres
(N=1), 519 against 514 (N=4). What the benches showed as slower reads is the cold path - the
concurrent bench's 20 operations a thread are dominated by the first, and every read phase of the
scale bench is one cold read.

Three defaults on the metadata ATTACH, all passed by the ATTACH wrapper unless the ATTACH names
them (mssql #324, #416, #417):

| | why | measured |
| --- | --- | --- |
| `META_NATIVE_TYPES false` | the bounded columns (specs/018) otherwise arrive as `MSSQL_VARCHAR(n)`, and DuckLake's `GetValue<string>` per catalog row became a full cast per value | 400 CREATE TABLEs: client CPU 43–45 → 36 s (postgres 39); the scale bench 587 → 477 s |
| `META_MIN_CONNECTIONS 4` | a connection opened on demand is a TLS login, ~200 ms, paid by the first query that needs it | 4 cold concurrent readers: max 238–280 → 95–107 ms; the ATTACH ~+15 ms |
| `META_PRELOAD true`, `META_SCHEMA_FILTER '^<schema>$'` | a table's first use is its describe; one pass over the lake's schema instead, outside any transaction | 20 first reads of a fresh session 921–1332 → 897–902 ms; the inlined table's first scan 3.1 → 1.1 ms; the ATTACH unchanged (the whole database: +400 ms) |

A preloaded entry is as stale as a server change behind it, so the migrations drop exactly what they
changed: the 1.1 tables they add columns to (when they add any), the tables META_LIMITS narrows,
and the inlined tables they rename columns in - listed before the rename. Nothing else leaves the
cache: a schema-wide clear would throw the preload away.

**Found after v0.2.0: parallel scans mixed their constants.** The parameters of the file-list statement were
collected in a member of the manager, which all scans of a transaction share, and DuckDB initializes scans in
parallel. A query with several filtered scans of file-backed tables could prune one scan's files by another's
constant: a wrong answer without an error (115 of 400 runs of one three-scan query), or `Must declare the scalar
variable "@p2"`. The state now belongs to the one build, tied to its thread; `parallel_scans.test` holds it.
v0.2.0 has the bug; `SET threads = 1` or `MSSQL_DUCKLAKE_NO_SERVER_FILE_LIST=1` avoids it there.

**Not kept: query hints on the file list.** Each new file-list shape compiles in ~11 ms on SQL
Server (postgres plans in ~1), whatever the hint: `MAXDOP 1`, `KEEPFIXED PLAN`, both, `FORCE ORDER`
all 55–59 ms for the same five shapes on a cold plan cache, 1.7–2.0 ms a call after. It is the
optimizer's price per shape per process; fewer shapes (they vary with the set of filtered columns)
is the only lever left.

**Shaping a new catalog, from one read of its state.** It compiled ~25 `IF EXISTS (… sys.key_constraints
…)` guards at ~33 ms each (12.7 s of the 44.7 s compile in a full bench run with its concurrent part,
Query Store) - `create_schemas`, which pays the shaping of the catalog just created, 1.63–1.88 s
against postgres 0.3. One statement now reads the tables, keys with their columns, indexes, string
columns and properties, and the DDL is generated from it without guards: the state read 145–151 ms,
the column batch 124–145, the key and index batch 27–29; the phase 0.63–0.71 s.

## Dependencies on the mssql extension

Sent to the mssql session on 2026-10-06, ranked by the measurements above.

| | need | for |
| --- | --- | --- |
| M1 | push the joins and filters of a plan vetoed for its nested-type constructors, and leave only the `LIST`/`STRUCT` building to DuckDB | R4.2, without our own copy of the load |
| M2 | several result sets from one call | R4.4: the eight load statements in one round trip |
| M3 | real TDS RPC: TVPs, binary and `OUTPUT` parameters, a procedure's return code. Today parameters travel as text in a `DECLARE` line | R5: commit rows without JSON |
| M4 | `mssql_exec_params` that sends many rows in one batch, instead of one batch per row | staging |
| M5 | a guarantee that a side-effecting `*_unsafe` scan runs exactly once — or an `mssql_exec` that returns rows | R5: the commit procedure returning its snapshot |
| M6 | the dry run's CPU per node; `mssql_invalidate_cache(schema)` must see a table created after the attach | reported |
| M7 | a pushed and released 081 | merge |

## Enforcement & security

- A migration step that fails surfaces as an error; nothing is swallowed into a warning. The rename
  is all-or-nothing.
- A scan whose declared shape does not match the stream fails with an error that names the
  statement. Nothing is coerced.
- A bound that cannot be compared exactly is NULL, never a guess.
- When a statement fails, the test runner echoes it **after** substitution, so the DSN, password
  included, appears in the failed run's output. Redact it before pasting a failure anywhere.

## Testing

- From the prototype, kept:
  - `migrate_v11.test`: the 1.0 → 1.1 upgrade with data; attached plain, migrated, then twice more.
  - `given_shape.test`: the type rules, both refusals, and the three composed shapes.
  - In `attach_mssql.test`: the stored bounds of a partitioned column, and a HUGEINT past the cast's
    range.
- New:
  - a 1.0 catalog writing through the T-SQL batch under the strict guard (R1);
  - a 1.1 catalog created by the stock manager, then converted on first use (R1);
  - bounds at the edges of each row of the R5 table;
  - the catalog-load override answering exactly what DuckLake's own statement answers, on the same
    catalog (R4).
- Both suites — the default and the fast path — must agree, and both run in CI.
- Every step of the work is measured with the probe, before and after:
  - `--create-tables` and `--insert-commits` (the breakdowns above);
  - `--rounds` for the attach;
  - `--shape-ab`;
  - the bench, with its catalog in a schema of its own.

## Alternatives considered

- **Patching DuckLake's migration SQL, or its versioned-manager swap.** Rejected: the virtuals and
  first-use cover both.
- **Pinning the format to 1.0.** Kept only as the fallback in R1.
- **Phase 2's `#temp` apply as the main lever.** Demoted by the DDL breakdown.
- **Shadow typed columns for the per-table bounds.** Rejected: DuckLake's positional INSERTs on the
  base path would hit columns they do not know about.
- **Merging the per-table bounds on the client.** Rejected: it costs a round trip.
- **`remote_pushdown: false` for the metadata catalog.** Withdrawn: the attach no longer has the
  statement that made it worth it.

## Order of work

Each step lands with its tests and its before/after numbers.

1. ~~R4.1~~ — answered: both loads in a DDL commit are upstream's.
2. ~~R1, R3~~ — both formats on an untouched ducklake; the migration marker (`334923a`).
3. ~~R5, the merge~~ — the client merge, measured against the server one and kept; the server one
   removed (`0f5dffb`, `68e0ff7`).
4. ~~D7.1~~ — the apply's size decided before staging.
5. ~~R4.2~~ — measured; a rewrite of the load cannot beat the transfer of the column rows.
6. **Upstream, the owner's call** — four measured issues, the largest first:
   - the flush's historical catalog load per table (~165 ms a table);
   - the full catalog build for `partitions` only in a commit that creates tables (~105 ms);
   - the reload after every DDL commit because the cache is not filled from the committed state;
   - the registered manager discarded in the attach transaction at 1.1 (a one-line fix; we no longer
     depend on it).
7. ~~Ours~~ — done or explained:
   - **the sort-keys statement is not slow.** It costs 1–3 ms at any snapshot, inside or outside a
     transaction, with pushdown on or off; the first touch in a process is ~170 ms (the
     extension's metadata of the two tables). The "~30 ms" in the breakdowns was the attribution:
     a statement's time is the gap to the next log entry, the sort keys are the last statement of a
     load, and what follows them is DuckLake building the catalog's objects in memory from ~41k
     column rows (~28 ms). That is DuckLake's, not the server's and not ours;
   - **the inlined-table creation stays where it is** (5–14 ms): on a connection of its own, outside
     the transaction, because a commit that creates a table and inlines rows into it (any small
     `CREATE TABLE … AS`) needs the extension to see the table before the batch, and a table created
     inside the transaction holds a lock the extension's metadata read waits on;
   - **the second cache refresh is gone.** The table was refreshed right after we created it; the
     clear after the commit named it again only so as not to fall back to the whole schema. It now
     skips tables already refreshed: one round trip less per DDL commit.
8. **R6** — before merge.
