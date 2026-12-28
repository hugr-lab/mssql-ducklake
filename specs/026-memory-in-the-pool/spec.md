# Spec 026: the extension's memory in DuckDB's pool

- **Status**: draft
- **Date**: 2026-12-28
- **Author**: vgsml, with Claude

## Summary

What this extension keeps between statements is to be allocated by DuckDB's allocator, counted within
`memory_limit`, and given up when DuckDB needs the memory. Today the largest cache, the catalog mirror
(specs/020), is invisible to DuckDB and never given up, and the next one, the global stats (specs/019), is
counted as 1 KB whatever it holds. Both move into memory of the buffer allocator. A cache that is dropped
or refused memory costs a read from SQL Server, never a failed query. The extension also stops using its
own copy of DuckDB's default allocator, which the whole embedded DuckLake runs on.

This follows spec 102 of the mssql extension, which does the same for the other half of the pair.

## Problem

### What is kept today

| holder | where | life | counted | given up |
| --- | --- | --- | --- | --- |
| catalog mirror, `MSSQLCatalogMirror` (020) | object cache, one per ATTACH | the instance | **no** | **never**, not even after DETACH |
| global stats, `MSSQLGlobalStatsEntry` (019) | object cache, one per ATTACH | until evicted | **1 KB**, whatever it holds | yes |
| ready marker, `MSSQLCatalogReadyEntry` | object cache, one per ATTACH | the instance | no (tens of bytes) | never |
| `META_LIMITS` of each ATTACH, `Requested()` (018) | a static map of the process | the process | no (tens of bytes) | never |

- **The mirror.** Its entry reports no size, so DuckDB files it with the entries it neither counts nor evicts.
  A row is 264 bytes and its strings, plus an index entry with a text key: about 340 bytes. By that rate the
  1000-table bench's 60,000 rows are about 20 MB, and the budget of 1,000,000 rows about 340 MB. Spec 020
  calls it "a few MB". These figures are computed from the structures; PR 1 measures them.
- **After DETACH** nothing deletes it. The key is the attached database's oid, which is never used again, so
  each ATTACH/DETACH cycle leaves a whole mirror behind until the instance closes.
- **The stats.** The object cache asks an entry's size once, when it is inserted. That is before the first
  load, so the answer is the initial 1024. The later `EstimateStatsBytes` is never read. The state is also
  copied whole on every commit, and copied again into the answer.
- **`Requested()`** is keyed by the address of an `AttachedDatabase`. An entry stays after the database is
  gone. Every DuckLake ATTACH writes its own entry, so a reused address is overwritten, not misread; what is
  wrong is only that the map grows.

### The allocator

A loadable extension links DuckDB statically, so `Allocator::DefaultAllocator()` here is not the host's. On
Linux it is a second jemalloc, with pages of its own that DuckDB's flushes do not reach. In this extension
that covers more than our code: all of the embedded DuckLake runs in this image. The mssql extension
measured the second jemalloc at 64 and 79 MB kept after two scans on Linux (its spec 102). Not measured here.

### Not caches, or not ours

- **DuckLake's own caches.** The schema cache, the table stats and the record counts are in the object cache
  with estimates of their size, and are evictable. The name maps, the inlined-deletion results and the schema
  versions are plain members of its catalog. The sources are never edited, so these stay as they are.
- **What one transaction holds.** The commit batch's text, the inlined rows waiting for it and the result
  rows being assembled end with the transaction or the call. They are bounded by the commit, not by the
  catalog's age, and are left out of this spec (Follow-ups).
- **The mssql extension's metadata cache**, which holds the catalog's tables too, is counted there since its
  spec 102. Our pin `6df11bc` is older than that; a later pin brings it.

## Design

### D1. One allocator in the process

At load, once, the extension points its `Allocator::DefaultAllocatorReference()` at the host's
`DBConfig::default_allocator`. The former allocator is kept alive on purpose: what it gave out is freed
through it. It is the first thing the loadable's entry point does, under `std::call_once`, before DuckLake's
init allocates anything. This counts nothing by itself. It makes our memory, and DuckLake's, part of the heap
that DuckDB flushes.

### D2. A cache allocates through the instance's buffer allocator

`BufferAllocator::Get(DatabaseInstance &)`: it evicts, counts (tag `ALLOCATOR`) and refuses before it
allocates, and it frees through DuckDB's block allocator. The instance's, never `BufferManager::
GetBufferManager(context)`: that one is the connection's and ends with it. No allocator of our own, and no
`ReserveMemory` beside a `std::vector`, which would count bytes that `malloc` still keeps.

- **Growth is allocate, copy, free.** `ReallocateData` counts a growth without evicting or refusing.
- **Few, large allocations.** One costs about 57 ns, about 1 us with eight threads at it (measured in spec
  102 there). So an arena or a block per table, never an allocation per row or string.

### D3. The mirror in an arena

- **Rows** are packed in an `ArenaAllocator` over D2: the kind and flags, a NULL mask, the ids, begin and end,
  the uuid as its 16 bytes, and the strings as length and pointer into the same arena. A row's `end_snapshot`
  is stored in place, the only change a row ever sees (020 B1).
- **The index** is an open-addressing table of row pointers in one allocation of D2. It hashes and compares
  the key columns in the rows themselves; the text keys go.
- **`AssembleCatalog` reads row views** and makes `std::string`s only for what goes into DuckLake's structs.
  One function still serves the mirror and phase A's rows.
- **Loading** goes from the result's chunks straight into the arena, without a `vector<CatalogRow>` between
  them. The result is complete before the mirror's lock is taken, as now: no round trip under the lock.
- **Dead rows** (`Prune`, a changed set of inlined tables) stay in the arena until they are more than the live
  ones. Then the live rows are copied to a new arena. Both are counted while that lasts. If the new one is
  refused, the mirror is dropped (D6).

### D4. The stats, a block per table

Each table's stats are one allocation of D2: the fixed fields, the columns' fields, then their strings. A
reread table replaces its block, which frees the old one exactly, so there is nothing to compact. The table
directory, ordered by table id, is one more allocation.

An answer is built from the blocks once, under the entry's lock. The copy of the whole map on each commit
goes. The update still runs its round trips without the lock and publishes only if nobody moved the state
meanwhile (019).

### D5. DuckDB decides when they go

Both entries become evictable. The weight they report is their own object only, because the arena and the
blocks are already counted by the allocator: reporting them again would count them twice.

DuckDB evicts its blocks first and the object cache last, least recently used first, until it is under the
limit. An evicted entry frees its memory when the last call that holds it returns. The next catalog load
reads the history again, one statement (020's `HISTORY`).

The row budget (`MSSQL_DUCKLAKE_CATALOG_MIRROR_ROWS`) stays as it is, as a bound on the assembly's time. There
is no size setting: `memory_limit` is the limit.

### D6. A cache never fails a query

An `OutOfMemoryException` from a cache's allocation is caught where the cache is filled. The half-built state
is discarded, the entry is deleted from the object cache, and the call answers from the server: phase A's
statement for the catalog, the base's query for the stats. Any other exception goes up as before.

**No thrashing.** A mirror that is refused or evicted would otherwise be read whole, dropped and read again
on every load. The ready marker, which outlives it, keeps the count: after a refusal or an eviction, the next
16 catalog loads of that ATTACH use phase A's statement, doubling to 256 while it repeats, and starting over
once a mirror has served 256 loads. The numbers are first guesses, to be measured in PR 2.

### D7. Nothing stays after DETACH

An instance-wide entry in the object cache lists our ATTACHes: the oid, a weak pointer to the
`AttachedDatabase`, and the limits asked for in `META_LIMITS`. It replaces the static `Requested()`. The weak
pointer is taken at the catalog's first use: the ATTACH handler runs inside the database's constructor, before
there is one to take. Each first use of a catalog deletes the entries of databases that are gone.

DuckLake's `OnDetach` is not ours to extend, so the memory goes at the next catalog's first use, or
earlier when DuckDB evicts. Until then it is counted.

### D8. Locks

The entry's lock is taken first, the object cache's second, because an allocation may evict. From that:

- **An entry's constructor allocates nothing from the pool.** `GetOrCreate` runs it under the object cache's
  lock, which eviction takes too: it would deadlock on itself. The arena is created at the first load.
- **`GetEstimatedCacheMemory` and the destructors take no lock of ours**: DuckDB calls both under its own.
- **Our code never calls the object cache under an entry's lock**, D6's delete included. Only an allocation
  reaches it from there, by evicting.

### D9. Seeing it

`mssql_ducklake_catalog_info('lake')` gains rows of a new kind, `cache`: the mirror's rows and bytes, the
stats' tables and bytes, and how often each was dropped. `duckdb_memory()` shows them under `ALLOCATOR`,
together with everything else of that tag.

### What stays outside

DuckLake takes the catalog and the stats as `std::string`, `vector` and `map`. That copy exists for the length
of a call, through `malloc`, and is not counted. What DuckLake then keeps is counted by its own estimates.

## Enforcement & security

- **Fail closed, unchanged.** A cache answers only for snapshots it has caught up to. Dropped, refused and
  empty are the same state: read the server.
- **The verify switch** (`MSSQL_DUCKLAKE_VERIFY_CATALOG`) stays on in the suite and compares the mirror's
  answers with DuckLake's own across evictions.
- **A bump of DuckDB** re-checks four facts this rests on: the size asked once at insertion, the constructor
  run under the cache's lock, the object cache evicted by the pool, and the object cache destroyed before the
  buffer manager.

## Testing

- **Counted.** After attaching a lake of a few hundred tables, `duckdb_memory()`'s `ALLOCATOR` grows by what
  `catalog_info` reports, within 10 percent. After DETACH and another ATTACH it is back.
- **Given up.** `memory_limit` is lowered below what the caches hold: the entries go, the next statements
  succeed, and the drops show in `catalog_info`.
- **Never fails a query.** The integration suite runs once more under a `memory_limit` that refuses the
  mirror, with the verify switch on.
- **Lifetimes.** ASan on Linux: DETACH and closing the instance while another connection reads the catalog,
  and eviction in the middle of an update, with `make test-concurrent`'s writers.
- **One allocator.** The built file is loaded into a host with an allocator of its own (Linux, macOS, Windows),
  as the mssql extension's `test_loadable_allocator.cpp` does.
- **No slower.** The 1000-table scale bench, interleaved with `main`: `create_tables`, `first_commits`,
  `second_commits`, `flush_inlined`, `evolution`. Within noise, and the commits should gain from D4.
- **On Linux**, the process's memory after the bench, before and after D1.

## Tasks

1. **PR 1:** measurements of today's state (the sizes above, Linux RSS); D1, D7, D9.
2. **PR 2:** the mirror: D3, D5, D6, D8.
3. **PR 3:** the stats: D4, on the same rules.
4. The docs: a section on memory in `website/docs/performance.md`; spec 020's "never evicted" and "a few MB"
   point here.

## Alternatives considered

- **`ColumnDataCollection` over the buffer manager.** Counted, and spilled block by block. But a spilled cache
  writes to disk just when memory is short, to save a read from the server; changing `end_snapshot` in place
  goes around its interface; and it still needs an index by key beside it.
- **Counting only** (`ReserveMemory`, or an honest `GetEstimatedCacheMemory`). A smaller change, but the pages
  stay with `malloc` after they are freed, and the size is asked once, so each growth would mean inserting
  the entry again.
- **A limit setting of our own**, as the mssql extension's `mssql_catalog_cache_limit`. It needs one because
  its cache is not evictable. Ours is.
- **Dropping the mirror table by table.** Its answer for a snapshot needs all of it.

## Follow-ups

- The commit path: a large commit's batch text and inlined rows, measured first.
- The caches that are plain members of DuckLake's catalog: upstream, if they prove large. Not filed without
  asking.
- The pin of mssql with its spec 102, so that both halves of the pair are counted.
