#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

// The rows of the DuckLake catalog as the catalog load reads them (specs/020), packed one after another into few large
// blocks of whatever allocator they are given (specs/026 D3): the buffer pool's for the mirror, which DuckDB then
// counts and may refuse, the default one for a load that lives only as long as its call.

enum CatalogRowKind : uint8_t {
	SCHEMA_ROW = 1,
	TABLE_ROW = 2,
	COLUMN_ROW = 3,
	TAG_ROW = 4,
	COLUMN_TAG_ROW = 5,
	INLINED_TABLE_ROW = 6,
	VIEW_ROW = 7,
	VIEW_COLUMN_TAG_ROW = 8,
	MACRO_ROW = 9,
	MACRO_IMPL_ROW = 10,
	MACRO_PARAMETER_ROW = 11,
	PARTITION_ROW = 12,
	PARTITION_COLUMN_ROW = 13,
	SORT_ROW = 14,
	SORT_EXPRESSION_ROW = 15,
	META_ROW = 16
};

//! One packed row. After this header come, 8-aligned: the uuid if there is one, the ids that are not NULL, the lengths
//! of the strings that are not NULL, their bytes. Never copied by value: what follows it would stay behind.
class CatalogRow {
public:
	static constexpr idx_t IDS = 5;
	static constexpr idx_t STRINGS = 6;

	CatalogRow(const CatalogRow &) = delete;
	CatalogRow &operator=(const CatalogRow &) = delete;

	CatalogRowKind Kind() const {
		return static_cast<CatalogRowKind>(kind);
	}
	bool IdNull(idx_t i) const {
		return !(id_mask & (1U << i));
	}
	//! 0 for NULL
	int64_t Number(idx_t i) const {
		return IdNull(i) ? 0 : Ids()[Before(id_mask, i)];
	}
	uint64_t Id(idx_t i) const {
		return static_cast<uint64_t>(Number(i));
	}
	bool StringNull(idx_t i) const {
		return !(string_mask & (1U << i));
	}
	//! empty for NULL
	string String(idx_t i) const;
	//! empty for NULL
	string Uuid() const;
	bool Flag(idx_t i) const {
		return bits & (FIRST_FLAG << i);
	}

	bool VisibleAt(idx_t snapshot) const;
	//! ended at or before the snapshot: no snapshot from it on can see the row
	bool EndedBy(idx_t snapshot) const;
	//! A known row can only have ended since it was read: takes the end if this one is open and `read` is not.
	void TakeEnd(const CatalogRow &read);

	//! What makes a row this row: its key columns and, for a version, the snapshot it began at.
	hash_t KeyHash() const;
	bool SameKey(const CatalogRow &other) const;

	bool IsDead() const {
		return bits & DEAD;
	}
	//! In bytes, with what follows the header.
	idx_t Size() const {
		return size;
	}

private:
	friend class CatalogRowStore;
	CatalogRow() = default;

	static constexpr uint8_t FIRST_FLAG = 1;
	static constexpr uint8_t BEGIN_NULL = 4;
	static constexpr uint8_t END_NULL = 8;
	static constexpr uint8_t HAS_UUID = 16;
	static constexpr uint8_t DEAD = 32;

	//! how many bits of the mask are set below bit i
	static idx_t Before(uint8_t mask, idx_t i) {
		idx_t count = 0;
		for (idx_t bit = 0; bit < i; bit++) {
			count += (mask >> bit) & 1U;
		}
		return count;
	}
	const hugeint_t *UuidData() const {
		return reinterpret_cast<const hugeint_t *>(this + 1);
	}
	const int64_t *Ids() const {
		return reinterpret_cast<const int64_t *>(UuidData() + (bits & HAS_UUID ? 1 : 0));
	}
	const uint32_t *Lengths() const {
		return reinterpret_cast<const uint32_t *>(Ids() + Before(id_mask, IDS));
	}
	const char *Text(idx_t i, idx_t &length) const;
	bool SameText(const CatalogRow &other, idx_t i) const;

	int64_t begin;
	int64_t end;
	uint32_t size;
	uint8_t kind;
	uint8_t id_mask;
	uint8_t string_mask;
	uint8_t bits;
};

//! Rows in the order they were added. A row stays where it is until the store goes.
class CatalogRowStore {
public:
	explicit CatalogRowStore(Allocator &allocator) : allocator(allocator) {
	}

	//! The row of the chunk, in the shape of the catalog statement (CATALOG_COLUMNS); the chunk is flat.
	CatalogRow &Append(DataChunk &chunk, idx_t row);
	CatalogRow &Append(const CatalogRow &row);
	//! Never seen again; its bytes stay until the store goes.
	void Kill(CatalogRow &row);

	template <class F>
	void ForEach(F &&callback) const {
		for (auto &block : blocks) {
			for (idx_t at = 0; at < block.used;) {
				auto &row = *reinterpret_cast<CatalogRow *>(block.data.get() + at);
				at += row.Size();
				if (!row.IsDead()) {
					callback(row);
				}
			}
		}
	}

	idx_t LiveRows() const {
		return live_rows;
	}
	idx_t LiveBytes() const {
		return live_bytes;
	}
	idx_t DeadBytes() const {
		return dead_bytes;
	}
	idx_t AllocatedBytes() const {
		return allocated_bytes;
	}
	Allocator &GetAllocator() const {
		return allocator;
	}

private:
	struct Block {
		mutable AllocatedData data;
		idx_t used;
	};
	data_ptr_t Allocate(idx_t size);

	Allocator &allocator;
	vector<Block> blocks;
	idx_t live_rows = 0;
	idx_t live_bytes = 0;
	idx_t dead_bytes = 0;
	idx_t allocated_bytes = 0;
};

//! The rows of one store by their key: open addressing over row pointers, one allocation. The keys are read from the
//! rows. A row killed in the store keeps its slot until the next growth, which is what a removal needs here.
class CatalogRowIndex {
public:
	//! The live row with the key of this one, if there is one
	optional_ptr<CatalogRow> Find(const CatalogRow &row) const;
	//! `row` is of no key in the index yet
	void Insert(Allocator &allocator, CatalogRow &row);
	//! Room for this many rows more
	void Reserve(Allocator &allocator, idx_t rows);
	idx_t AllocatedBytes() const {
		return slots.GetSize();
	}

private:
	CatalogRow **Slots() const {
		return reinterpret_cast<CatalogRow **>(slots.get());
	}
	void Place(CatalogRow &row);

	mutable AllocatedData slots;
	//! a power of two
	idx_t capacity = 0;
	//! slots taken, by dead rows too
	idx_t taken = 0;
};

} // namespace duckdb
