#pragma once

#include "duckdb/common/allocator.hpp"
#include "storage/ducklake_metadata_info.hpp"

namespace duckdb {

//! The global stats of the tables, each table's in one allocation of its own, so that a table read again gives back
//! exactly what it held (specs/026 D4). The directory, ordered by table id, is one allocation more. Any of them may
//! be refused by the allocator; the store is then as it was before the call.
class GlobalStatsStore {
public:
	explicit GlobalStatsStore(Allocator &allocator) : allocator(allocator) {
	}
	~GlobalStatsStore();
	GlobalStatsStore(const GlobalStatsStore &) = delete;
	GlobalStatsStore &operator=(const GlobalStatsStore &) = delete;

	//! In place of what the table had
	void Put(const DuckLakeGlobalStatsInfo &stats);
	void Erase(TableIndex table);
	//! Every table's, by table id - the order of DuckLake's own query
	vector<DuckLakeGlobalStatsInfo> Read() const;

	idx_t Tables() const {
		return count;
	}
	idx_t AllocatedBytes() const {
		return directory.GetSize() + block_bytes;
	}

private:
	struct Entry {
		idx_t table_id;
		data_ptr_t block;
		idx_t size;
	};
	Entry *Entries() const {
		return reinterpret_cast<Entry *>(directory.get());
	}
	//! The first entry not before the table
	idx_t Position(idx_t table_id) const;
	bool IsAt(idx_t position, idx_t table_id) const {
		return position < count && Entries()[position].table_id == table_id;
	}
	void Free(const Entry &entry);

	Allocator &allocator;
	mutable AllocatedData directory;
	idx_t count = 0;
	idx_t block_bytes = 0;
};

} // namespace duckdb
