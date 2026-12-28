//===----------------------------------------------------------------------===//
// What the instance keeps for its attached catalogs, and its removal once they are detached (specs/026 D7)
//===----------------------------------------------------------------------===//

#include "mssql_catalog_registry.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <algorithm>
#include <mutex>

namespace duckdb {

string CatalogReadyKey(idx_t oid) {
	return StringUtil::Format("mssql_ducklake:ready:%llu", oid);
}

string CatalogMirrorKey(idx_t oid) {
	return StringUtil::Format("mssql_ducklake:catalog_mirror:%llu", oid);
}

string GlobalStatsKey(idx_t oid) {
	return StringUtil::Format("mssql_ducklake:global_stats:%llu", oid);
}

namespace {

class CatalogRegistry : public ObjectCacheEntry {
public:
	struct Attach {
		//! empty until the first use: the ATTACH handler runs inside the database's constructor, before there is a
		//! shared pointer to take one from
		weak_ptr<AttachedDatabase> database;
		//! the oids its caches are keyed by, none until the first use. Two for one ATTACH, usually: DuckDB gives the
		//! database another when the ATTACH ends (DatabaseManager::FinalizeAttach), after DuckLake has initialized
		//! under the first
		vector<idx_t> oids;
		CatalogLengths requested;
	};

	static string ObjectType() {
		return "mssql_ducklake_catalogs";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	//! never evicted: it is what the removal goes by, and some tens of bytes an ATTACH
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

	static shared_ptr<CatalogRegistry> Get(DatabaseInstance &db) {
		return db.GetObjectCache().GetOrCreate<CatalogRegistry>(ObjectType());
	}

	//! Takes out the used ATTACHes whose database is gone, returning the oids their caches are keyed by. Before
	//! anything is looked up or added: a new database may have the address of a gone one.
	vector<idx_t> TakeGone() {
		vector<idx_t> gone;
		for (auto entry = attaches.begin(); entry != attaches.end();) {
			auto &attach = entry->second;
			if (!attach.oids.empty() && attach.database.expired()) {
				gone.insert(gone.end(), attach.oids.begin(), attach.oids.end());
				entry = attaches.erase(entry);
			} else {
				++entry;
			}
		}
		return gone;
	}

	std::mutex lock;
	//! by address, the one thing an attached database keeps from its constructor on
	unordered_map<const AttachedDatabase *, Attach> attaches;
};

//! Without the registry's lock: the object cache has its own.
void RemoveCaches(DatabaseInstance &db, const vector<idx_t> &oids) {
	auto &cache = db.GetObjectCache();
	for (auto oid : oids) {
		cache.Delete(CatalogMirrorKey(oid));
		cache.Delete(GlobalStatsKey(oid));
		cache.Delete(CatalogReadyKey(oid));
	}
}

} // namespace

void RememberRequestedLengths(AttachedDatabase &db, const CatalogLengths &lengths) {
	auto registry = CatalogRegistry::Get(db.GetDatabase());
	vector<idx_t> gone;
	{
		std::lock_guard<std::mutex> guard(registry->lock);
		gone = registry->TakeGone();
		// what is left under this address was never used, and its database is gone: this one has the address now
		registry->attaches.erase(&db);
		if (lengths.AnyGiven()) {
			registry->attaches[&db].requested = lengths;
		}
	}
	RemoveCaches(db.GetDatabase(), gone);
}

void ForgetRequestedLengths(AttachedDatabase &db) {
	auto registry = CatalogRegistry::Get(db.GetDatabase());
	std::lock_guard<std::mutex> guard(registry->lock);
	registry->attaches.erase(&db);
}

CatalogLengths RequestedLengths(AttachedDatabase &db) {
	auto registry = CatalogRegistry::Get(db.GetDatabase());
	std::lock_guard<std::mutex> guard(registry->lock);
	auto entry = registry->attaches.find(&db);
	return entry == registry->attaches.end() ? CatalogLengths() : entry->second.requested;
}

void RegisterCatalogUse(AttachedDatabase &db) {
	auto registry = CatalogRegistry::Get(db.GetDatabase());
	vector<idx_t> gone;
	{
		std::lock_guard<std::mutex> guard(registry->lock);
		gone = registry->TakeGone();
		auto &attach = registry->attaches[&db];
		if (attach.oids.empty()) {
			attach.database = db.shared_from_this();
		}
		if (std::find(attach.oids.begin(), attach.oids.end(), db.oid) == attach.oids.end()) {
			attach.oids.push_back(db.oid);
		}
	}
	RemoveCaches(db.GetDatabase(), gone);
}

idx_t RegisteredCatalogCount(DatabaseInstance &db) {
	auto registry = CatalogRegistry::Get(db);
	std::lock_guard<std::mutex> guard(registry->lock);
	idx_t count = 0;
	for (auto &entry : registry->attaches) {
		// without an oid it was never used: only its META_LIMITS are kept
		count += entry.second.oids.empty() ? 0 : 1;
	}
	return count;
}

} // namespace duckdb
