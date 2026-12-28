//===----------------------------------------------------------------------===//
// The catalog's rows, packed (specs/026 D3)
//===----------------------------------------------------------------------===//

#include "mssql_catalog_rows.hpp"

#include "duckdb/common/helper.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"

#include <cstring>

namespace duckdb {

namespace {

//! the kinds that carry begin_snapshot/end_snapshot; the rest belong to a versioned parent
bool IsVersioned(CatalogRowKind kind) {
	switch (kind) {
	case SCHEMA_ROW:
	case TABLE_ROW:
	case COLUMN_ROW:
	case TAG_ROW:
	case COLUMN_TAG_ROW:
	case VIEW_ROW:
	case VIEW_COLUMN_TAG_ROW:
	case MACRO_ROW:
	case PARTITION_ROW:
	case SORT_ROW:
		return true;
	default:
		return false;
	}
}

//! how many of the ids are the key's
idx_t KeyIds(CatalogRowKind kind) {
	switch (kind) {
	case COLUMN_ROW:
	case COLUMN_TAG_ROW:
	case INLINED_TABLE_ROW:
	case MACRO_IMPL_ROW:
	case PARTITION_COLUMN_ROW:
	case SORT_EXPRESSION_ROW:
		return 2;
	case MACRO_PARAMETER_ROW:
		return 3;
	default:
		return 1;
	}
}

//! how many of the strings are the key's
idx_t KeyStrings(CatalogRowKind kind) {
	switch (kind) {
	case TAG_ROW:
	case COLUMN_TAG_ROW:
		return 1;
	case VIEW_COLUMN_TAG_ROW:
		return 2;
	default:
		return 0;
	}
}

} // namespace

//===--------------------------------------------------------------------===//
// A row
//===--------------------------------------------------------------------===//

const char *CatalogRow::Text(idx_t i, idx_t &length) const {
	if (StringNull(i)) {
		length = 0;
		return "";
	}
	auto lengths = Lengths();
	const auto index = Before(string_mask, i);
	auto text = reinterpret_cast<const char *>(lengths + Before(string_mask, STRINGS));
	for (idx_t before = 0; before < index; before++) {
		text += lengths[before];
	}
	length = lengths[index];
	return text;
}

string CatalogRow::String(idx_t i) const {
	idx_t length;
	auto text = Text(i, length);
	return string(text, length);
}

string CatalogRow::Uuid() const {
	return bits & HAS_UUID ? UUID::ToString(*UuidData()) : string();
}

bool CatalogRow::VisibleAt(idx_t snapshot) const {
	if (!IsVersioned(Kind())) {
		return true;
	}
	auto s = static_cast<int64_t>(snapshot);
	return !(bits & BEGIN_NULL) && begin <= s && ((bits & END_NULL) || s < end);
}

bool CatalogRow::EndedBy(idx_t snapshot) const {
	return IsVersioned(Kind()) && !(bits & END_NULL) && end <= static_cast<int64_t>(snapshot);
}

void CatalogRow::TakeEnd(const CatalogRow &read) {
	if ((bits & END_NULL) && !(read.bits & END_NULL)) {
		end = read.end;
		bits &= static_cast<uint8_t>(~END_NULL);
	}
}

hash_t CatalogRow::KeyHash() const {
	auto hash = Hash<uint64_t>(kind);
	for (idx_t i = 0; i < KeyIds(Kind()); i++) {
		hash = CombineHash(hash, Hash<int64_t>(Number(i)));
	}
	if (IsVersioned(Kind())) {
		hash = CombineHash(hash, Hash<int64_t>(begin));
	}
	for (idx_t i = 0; i < KeyStrings(Kind()); i++) {
		idx_t length;
		auto text = Text(i, length);
		hash = CombineHash(hash, Hash(text, length));
	}
	return hash;
}

bool CatalogRow::SameText(const CatalogRow &other, idx_t i) const {
	idx_t length, other_length;
	auto text = Text(i, length);
	auto other_text = other.Text(i, other_length);
	return length == other_length && memcmp(text, other_text, length) == 0;
}

bool CatalogRow::SameKey(const CatalogRow &other) const {
	if (kind != other.kind || (IsVersioned(Kind()) && begin != other.begin)) {
		return false;
	}
	for (idx_t i = 0; i < KeyIds(Kind()); i++) {
		if (Number(i) != other.Number(i)) {
			return false;
		}
	}
	for (idx_t i = 0; i < KeyStrings(Kind()); i++) {
		if (!SameText(other, i)) {
			return false;
		}
	}
	return true;
}

//===--------------------------------------------------------------------===//
// The store
//===--------------------------------------------------------------------===//

data_ptr_t CatalogRowStore::Allocate(idx_t size) {
	if (blocks.empty() || blocks.back().used + size > blocks.back().data.GetSize()) {
		// a block of a quarter of what is there, so that no more than that is ever allocated for nothing
		constexpr idx_t SMALLEST = 8192;
		constexpr idx_t LARGEST = 4194304;
		auto block_size = MaxValue(size, MinValue(LARGEST, MaxValue(SMALLEST, AlignValue(allocated_bytes / 4))));
		blocks.push_back(Block {allocator.Allocate(block_size), 0});
		allocated_bytes += block_size;
	}
	auto &block = blocks.back();
	auto result = block.data.get() + block.used;
	block.used += size;
	live_rows++;
	live_bytes += size;
	return result;
}

CatalogRow &CatalogRowStore::Append(DataChunk &chunk, idx_t row) {
	auto is_null = [&](idx_t column) {
		return FlatVector::IsNull(chunk.data[column], row);
	};
	auto number = [&](idx_t column) {
		return is_null(column) ? 0 : FlatVector::GetData<int64_t>(chunk.data[column])[row];
	};
	constexpr idx_t FIRST_ID = 1, BEGIN = 6, END = 7, UUID_COLUMN = 8, FIRST_STRING = 9, FIRST_BOOLEAN = 15;

	uint8_t id_mask = 0, string_mask = 0, bits = 0;
	idx_t size = sizeof(CatalogRow);
	for (idx_t i = 0; i < CatalogRow::IDS; i++) {
		if (!is_null(FIRST_ID + i)) {
			id_mask |= static_cast<uint8_t>(1U << i);
			size += sizeof(int64_t);
		}
	}
	for (idx_t i = 0; i < CatalogRow::STRINGS; i++) {
		if (!is_null(FIRST_STRING + i)) {
			string_mask |= static_cast<uint8_t>(1U << i);
			size += sizeof(uint32_t) + FlatVector::GetData<string_t>(chunk.data[FIRST_STRING + i])[row].GetSize();
		}
	}
	for (idx_t i = 0; i < 2; i++) {
		if (!is_null(FIRST_BOOLEAN + i) && FlatVector::GetData<bool>(chunk.data[FIRST_BOOLEAN + i])[row]) {
			bits |= static_cast<uint8_t>(CatalogRow::FIRST_FLAG << i);
		}
	}
	bits |= is_null(BEGIN) ? CatalogRow::BEGIN_NULL : 0;
	bits |= is_null(END) ? CatalogRow::END_NULL : 0;
	if (!is_null(UUID_COLUMN)) {
		bits |= CatalogRow::HAS_UUID;
		size += sizeof(hugeint_t);
	}
	size = AlignValue(size);
	const auto stored_size = NumericCast<uint32_t>(size);

	auto &out = *new (Allocate(size)) CatalogRow();
	out.begin = number(BEGIN);
	out.end = number(END);
	out.size = stored_size;
	out.kind = static_cast<uint8_t>(number(0));
	out.id_mask = id_mask;
	out.string_mask = string_mask;
	out.bits = bits;

	auto at = data_ptr_cast(&out + 1);
	auto write = [&](const void *data, idx_t length) {
		memcpy(at, data, length);
		at += length;
	};
	if (bits & CatalogRow::HAS_UUID) {
		write(&FlatVector::GetData<hugeint_t>(chunk.data[UUID_COLUMN])[row], sizeof(hugeint_t));
	}
	for (idx_t i = 0; i < CatalogRow::IDS; i++) {
		if (id_mask & (1U << i)) {
			auto value = number(FIRST_ID + i);
			write(&value, sizeof(value));
		}
	}
	for (idx_t i = 0; i < CatalogRow::STRINGS; i++) {
		if (string_mask & (1U << i)) {
			auto length =
			    static_cast<uint32_t>(FlatVector::GetData<string_t>(chunk.data[FIRST_STRING + i])[row].GetSize());
			write(&length, sizeof(length));
		}
	}
	for (idx_t i = 0; i < CatalogRow::STRINGS; i++) {
		if (string_mask & (1U << i)) {
			auto &text = FlatVector::GetData<string_t>(chunk.data[FIRST_STRING + i])[row];
			write(text.GetData(), text.GetSize());
		}
	}
	return out;
}

CatalogRow &CatalogRowStore::Append(const CatalogRow &row) {
	auto copy = Allocate(row.Size());
	memcpy(copy, const_data_ptr_cast(&row), row.Size());
	return *reinterpret_cast<CatalogRow *>(copy);
}

void CatalogRowStore::Kill(CatalogRow &row) {
	if (row.IsDead()) {
		return;
	}
	row.bits |= CatalogRow::DEAD;
	live_rows--;
	live_bytes -= row.Size();
	dead_bytes += row.Size();
}

//===--------------------------------------------------------------------===//
// The index
//===--------------------------------------------------------------------===//

optional_ptr<CatalogRow> CatalogRowIndex::Find(const CatalogRow &row) const {
	if (capacity == 0) {
		return nullptr;
	}
	auto rows = Slots();
	for (auto slot = row.KeyHash() & (capacity - 1); rows[slot]; slot = (slot + 1) & (capacity - 1)) {
		if (!rows[slot]->IsDead() && rows[slot]->SameKey(row)) {
			return rows[slot];
		}
	}
	return nullptr;
}

void CatalogRowIndex::Place(CatalogRow &row) {
	auto rows = Slots();
	auto slot = row.KeyHash() & (capacity - 1);
	while (rows[slot]) {
		slot = (slot + 1) & (capacity - 1);
	}
	rows[slot] = &row;
	taken++;
}

void CatalogRowIndex::Reserve(Allocator &allocator, idx_t rows) {
	// at most two thirds full
	if ((taken + rows) * 3 <= capacity * 2) {
		return;
	}
	idx_t live = 0;
	for (idx_t slot = 0; slot < capacity; slot++) {
		live += Slots()[slot] && !Slots()[slot]->IsDead() ? 1 : 0;
	}
	idx_t wanted = 64;
	while (wanted < (live + rows) * 2) { // half full, so the next growth is not soon
		wanted *= 2;
	}
	auto old = std::move(slots);
	const auto old_capacity = capacity;
	capacity = 0;
	taken = 0;
	slots = allocator.Allocate(wanted * sizeof(CatalogRow *));
	capacity = wanted;
	memset(slots.get(), 0, slots.GetSize());
	auto old_rows = reinterpret_cast<CatalogRow **>(old.get());
	for (idx_t slot = 0; slot < old_capacity; slot++) {
		if (old_rows[slot] && !old_rows[slot]->IsDead()) {
			Place(*old_rows[slot]);
		}
	}
}

void CatalogRowIndex::Insert(Allocator &allocator, CatalogRow &row) {
	Reserve(allocator, 1);
	Place(row);
}

} // namespace duckdb
