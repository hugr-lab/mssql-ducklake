//===----------------------------------------------------------------------===//
// The global stats, a block per table (specs/026 D4)
//===----------------------------------------------------------------------===//

#include "mssql_stats_store.hpp"

#include "duckdb/common/numeric_utils.hpp"

#include <cstring>

namespace duckdb {

namespace {

//! What a block begins with; the columns follow, then the text of their strings, one after another.
struct TableHeader {
	idx_t record_count;
	idx_t next_row_id;
	idx_t table_size_bytes;
	uint32_t columns;
	bool initialized;
	bool record_count_unknown;
	bool missing_table_size;
};

struct ColumnHeader {
	idx_t column_id;
	uint32_t min_length;
	uint32_t max_length;
	uint32_t extra_length;
	bool contains_null;
	bool has_contains_null;
	bool contains_nan;
	bool has_contains_nan;
	bool has_min;
	bool has_max;
	bool has_extra_stats;
	bool min_is_exact;
	bool max_is_exact;
};

} // namespace

GlobalStatsStore::~GlobalStatsStore() {
	for (idx_t i = 0; i < count; i++) {
		Free(Entries()[i]);
	}
}

void GlobalStatsStore::Free(const Entry &entry) {
	allocator.FreeData(entry.block, entry.size);
	block_bytes -= entry.size;
}

idx_t GlobalStatsStore::Position(idx_t table_id) const {
	idx_t low = 0;
	idx_t high = count;
	while (low < high) {
		const auto middle = low + (high - low) / 2;
		if (Entries()[middle].table_id < table_id) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	return low;
}

void GlobalStatsStore::Put(const DuckLakeGlobalStatsInfo &stats) {
	const auto table_id = stats.table_id.index;
	const auto position = Position(table_id);
	const bool known = IsAt(position, table_id);
	if (!known && (count + 1) * sizeof(Entry) > directory.GetSize()) {
		// the directory first: once the block is allocated nothing here can fail
		auto grown = allocator.Allocate(MaxValue<idx_t>(32, count * 2) * sizeof(Entry));
		if (count > 0) {
			memcpy(grown.get(), directory.get(), count * sizeof(Entry));
		}
		directory = std::move(grown);
	}

	idx_t size = sizeof(TableHeader) + stats.column_stats.size() * sizeof(ColumnHeader);
	for (auto &column : stats.column_stats) {
		size += column.min_val.size() + column.max_val.size() + column.extra_stats.size();
	}
	NumericCast<uint32_t>(size); // no length below is cut short
	Entry entry {table_id, allocator.AllocateData(size), size};
	block_bytes += size;

	auto at = entry.block;
	auto write = [&](const void *data, idx_t length) {
		memcpy(at, data, length);
		at += length;
	};
	TableHeader header {};
	header.record_count = stats.record_count;
	header.next_row_id = stats.next_row_id;
	header.table_size_bytes = stats.table_size_bytes;
	header.columns = static_cast<uint32_t>(stats.column_stats.size());
	header.initialized = stats.initialized;
	header.record_count_unknown = stats.record_count_unknown;
	header.missing_table_size = stats.missing_table_size;
	write(&header, sizeof(header));
	for (auto &column : stats.column_stats) {
		ColumnHeader out {};
		out.column_id = column.column_id.index;
		out.min_length = static_cast<uint32_t>(column.min_val.size());
		out.max_length = static_cast<uint32_t>(column.max_val.size());
		out.extra_length = static_cast<uint32_t>(column.extra_stats.size());
		out.contains_null = column.contains_null;
		out.has_contains_null = column.has_contains_null;
		out.contains_nan = column.contains_nan;
		out.has_contains_nan = column.has_contains_nan;
		out.has_min = column.has_min;
		out.has_max = column.has_max;
		out.has_extra_stats = column.has_extra_stats;
		out.min_is_exact = column.min_is_exact;
		out.max_is_exact = column.max_is_exact;
		write(&out, sizeof(out));
	}
	for (auto &column : stats.column_stats) {
		write(column.min_val.data(), column.min_val.size());
		write(column.max_val.data(), column.max_val.size());
		write(column.extra_stats.data(), column.extra_stats.size());
	}

	auto entries = Entries();
	if (known) {
		Free(entries[position]);
	} else {
		memmove(entries + position + 1, entries + position, (count - position) * sizeof(Entry));
		count++;
	}
	entries[position] = entry;
}

void GlobalStatsStore::Erase(TableIndex table) {
	const auto position = Position(table.index);
	if (!IsAt(position, table.index)) {
		return;
	}
	auto entries = Entries();
	Free(entries[position]);
	count--;
	memmove(entries + position, entries + position + 1, (count - position) * sizeof(Entry));
}

vector<DuckLakeGlobalStatsInfo> GlobalStatsStore::Read() const {
	vector<DuckLakeGlobalStatsInfo> result;
	result.reserve(count);
	for (idx_t i = 0; i < count; i++) {
		const_data_ptr_t at = Entries()[i].block;
		TableHeader header;
		memcpy(&header, at, sizeof(header));
		at += sizeof(header);
		auto text = const_char_ptr_cast(at + header.columns * sizeof(ColumnHeader));
		auto take = [&](uint32_t length) {
			string value(text, length);
			text += length;
			return value;
		};

		DuckLakeGlobalStatsInfo stats;
		stats.table_id = TableIndex(Entries()[i].table_id);
		stats.initialized = header.initialized;
		stats.record_count = header.record_count;
		stats.next_row_id = header.next_row_id;
		stats.table_size_bytes = header.table_size_bytes;
		stats.record_count_unknown = header.record_count_unknown;
		stats.missing_table_size = header.missing_table_size;
		stats.column_stats.reserve(header.columns);
		for (idx_t c = 0; c < header.columns; c++) {
			ColumnHeader in;
			memcpy(&in, at, sizeof(in));
			at += sizeof(in);
			DuckLakeGlobalColumnStatsInfo column;
			column.column_id = FieldIndex(in.column_id);
			column.contains_null = in.contains_null;
			column.has_contains_null = in.has_contains_null;
			column.contains_nan = in.contains_nan;
			column.has_contains_nan = in.has_contains_nan;
			column.min_val = take(in.min_length);
			column.has_min = in.has_min;
			column.max_val = take(in.max_length);
			column.has_max = in.has_max;
			column.extra_stats = take(in.extra_length);
			column.has_extra_stats = in.has_extra_stats;
			column.min_is_exact = in.min_is_exact;
			column.max_is_exact = in.max_is_exact;
			stats.column_stats.push_back(std::move(column));
		}
		result.push_back(std::move(stats));
	}
	return result;
}

} // namespace duckdb
