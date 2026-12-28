#pragma once

#include "duckdb/common/common.hpp"
#include "mssql_catalog_lengths.hpp"

namespace duckdb {
class AttachedDatabase;
class DatabaseInstance;
class ObjectCache;
struct CatalogLoadGates;

//! The object-cache keys of what one ATTACH keeps, by the attached database's oid: DuckDB hands an oid out once and
//! never reuses it within an instance, so two lakes, or two attaches of one, never share an entry. It gives the
//! database a new oid as the ATTACH ends, so what was kept during it is asked for once more after.
string CatalogReadyKey(idx_t oid);
string CatalogMirrorKey(idx_t oid);
string GlobalStatsKey(idx_t oid);

//! What this instance keeps for its attached DuckLake catalogs (specs/026 D7). DuckLake's OnDetach is not ours to
//! extend, so nothing tells us when an ATTACH is gone: the registry holds a weak pointer to each, and the next ATTACH
//! of a DuckLake, or the first use of another catalog, removes the caches of those that are.

//! Called at every DuckLake ATTACH, with what META_LIMITS asked for, if anything.
void RememberRequestedLengths(AttachedDatabase &db, const CatalogLengths &lengths);
//! That ATTACH failed: nothing will ask for them.
void ForgetRequestedLengths(AttachedDatabase &db);
//! The first use of an attached catalog: from here on its caches go when it does. Removes those of detached ones.
void RegisterCatalogUse(AttachedDatabase &db);
//! The attached catalogs the instance keeps anything for.
idx_t RegisteredCatalogCount(DatabaseInstance &db);

//! What a cache holds, for mssql_ducklake_catalog_info: walked when asked, never on a query's path. `bytes` counts the
//! objects and the strings past their inline buffer, without malloc's own overhead.
struct CacheUsage {
	idx_t entries = 0;
	idx_t bytes = 0;
};
CacheUsage CatalogMirrorUsage(ObjectCache &cache, idx_t oid);
//! The load gates of an attached catalog; nothing before its first use
shared_ptr<CatalogLoadGates> CatalogGates(ObjectCache &cache, idx_t oid);
CacheUsage GlobalStatsUsage(ObjectCache &cache, idx_t oid);

//! The heap block a string owns; nothing when its text is inside the object.
inline idx_t StringHeapBytes(const string &text) {
	static const idx_t inline_capacity = string().capacity();
	return text.capacity() > inline_capacity ? text.capacity() + 1 : 0;
}

} // namespace duckdb
