#include "mssql_metadata_manager.hpp"
#include "mssql_metadata_internal.hpp"
#include "mssql_catalog_registry.hpp"
#include "mssql_catalog_rows.hpp"

#include <algorithm>
#include <mutex>

#include "common/ducklake_util.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "storage/ducklake_catalog.hpp"
#include "storage/ducklake_transaction.hpp"

namespace duckdb {

// The catalog load (specs/020). DuckLake rebuilds its catalog at a snapshot from fifteen tables in
// seven queries (BuildCatalogForSnapshot); through the catalog path every one of them is several
// scans joined on the client, each a round trip. Here the catalog's rows come from one statement
// the server answers alone - a UNION ALL of one branch per table, in one tagged shape, each
// versioned row with its begin and end snapshot - and the client joins, filters and orders them
// into the structure the base builds (phase A).
//
// The same rows are kept per attached catalog (phase B, the mirror): every row of the catalog's
// history once, then only what changed since, in one small statement. A rebuild at a snapshot the
// mirror has caught up to reads nothing - which is every rebuild a flush or a compaction makes, one
// per table, each at the schema version that table was written at. Committed history does not
// change: a row's begin_snapshot is written by the commit that inserts it, its end_snapshot once by
// the commit that ends it. So a mirror is never wrong, only behind, and behind costs one catch-up.

namespace {

// the shape of every row: the kind, five ids, begin/end snapshot, one uuid, six strings, two flags
const char *const CATALOG_COLUMNS =
    "'k': 'BIGINT', 'i1': 'BIGINT', 'i2': 'BIGINT', 'i3': 'BIGINT', 'i4': 'BIGINT', 'i5': 'BIGINT', 'bs': 'BIGINT', "
    "'es': 'BIGINT', 'u': 'UUID', 's1': 'VARCHAR', 's2': 'VARCHAR', 's3': 'VARCHAR', 's4': 'VARCHAR', 's5': 'VARCHAR', "
    "'s6': 'VARCHAR', 'f1': 'BOOLEAN', 'f2': 'BOOLEAN'";
const vector<string> SLOTS = {"i1", "i2", "i3", "i4", "i5", "bs", "es", "u",
                              "s1", "s2", "s3", "s4", "s5", "s6", "f1", "f2"};

//! What the statement reads: the catalog at one snapshot (phase A), every row of its history that
//! a live snapshot can still see (the mirror's first load), what changed after a snapshot, or only
//! whether the inlined data tables moved - they change without a snapshot, so a mirror that answers
//! from what it holds asks that much first.
enum class CatalogRead { AT_SNAPSHOT, HISTORY, CHANGES, INLINED };

struct BranchBuilder {
	const string &schema;
	CatalogRead read;
	vector<string> branches;

	string Table(const string &name) const {
		return schema + "." + name;
	}
	//! the rows of a versioned table this read wants
	string Versioned(const string &alias) const {
		switch (read) {
		case CatalogRead::AT_SNAPSHOT:
			return StringUtil::Format("%s.begin_snapshot <= @s AND (@s < %s.end_snapshot OR %s.end_snapshot IS NULL)",
			                          alias, alias, alias);
		case CatalogRead::HISTORY:
			// a row that ended at or before the oldest snapshot is invisible to every snapshot left
			return StringUtil::Format("(%s.end_snapshot IS NULL OR %s.end_snapshot > @oldest)", alias, alias);
		default:
			return StringUtil::Format("(%s.begin_snapshot > @a OR %s.end_snapshot > @a)", alias, alias);
		}
	}
	//! the children of the parents this read wants: a new parent's children came with it
	string Children(const string &parent_table, const string &key, const string &alias) const {
		auto parent = read == CatalogRead::CHANGES ? string("p.begin_snapshot > @a") : Versioned("p");
		return StringUtil::Format("EXISTS (SELECT 1 FROM %s p WHERE p.%s = %s.%s AND %s)", Table(parent_table), key,
		                          alias, key, parent);
	}
	//! one branch: the given slots filled, the rest typed NULLs
	void Add(int64_t kind, const map<string, string> &slots, const string &from) {
		string select = StringUtil::Format("CAST(%lld AS BIGINT)", static_cast<long long>(kind));
		for (auto &slot : SLOTS) {
			auto entry = slots.find(slot);
			if (entry != slots.end()) {
				select += ", " + entry->second;
			} else if (slot[0] == 'u') {
				select += ", CAST(NULL AS UNIQUEIDENTIFIER)";
			} else if (slot[0] == 's') {
				// VARCHAR(1): a UNION column takes its widest branch, and MAX made every string MAX
				select += ", CAST(NULL AS VARCHAR(1))";
			} else if (slot[0] == 'f') {
				select += ", CAST(NULL AS BIT)";
			} else {
				select += ", CAST(NULL AS BIGINT)";
			}
		}
		branches.push_back("SELECT " + select + " FROM " + from);
	}
	void AddVersioned(int64_t kind, map<string, string> slots, const string &table, const string &alias) {
		slots["bs"] = alias + ".begin_snapshot";
		slots["es"] = alias + ".end_snapshot";
		Add(kind, slots, Table(table) + " " + alias + " WHERE " + Versioned(alias));
	}
};

//! The mirror's reads start with the snapshots, in a statement of their own and before anything
//! else: once snapshot @latest is seen committed, every snapshot up to it is (a commit takes the
//! next id under the primary key, so none overtakes another). Whatever a branch read after it sees
//! past it is a committed fact too, read again next time - never one missed.
string MirrorPreamble(const BranchBuilder &b) {
	return StringUtil::Format(
	    "DECLARE @latest BIGINT = (SELECT MAX(snapshot_id) FROM %s);\n"
	    "DECLARE @oldest BIGINT = (SELECT MIN(snapshot_id) FROM %s);\n"
	    "DECLARE @n BIGINT, @c BIGINT;\n"
	    "SELECT @n = COUNT_BIG(*), @c = ISNULL(CHECKSUM_AGG(CHECKSUM(table_id, schema_version, table_name)), 0) "
	    "FROM %s;\n",
	    b.Table("ducklake_snapshot"), b.Table("ducklake_snapshot"), b.Table("ducklake_inlined_data_tables"));
}

void AddMeta(BranchBuilder &b) {
	b.Add(META_ROW, {{"i1", "@latest"}, {"i2", "@oldest"}, {"i3", "@n"}, {"i4", "@c"}}, "(SELECT 1 AS one) meta");
}

string CatalogStatement(const string &schema, bool v1_1, CatalogRead read) {
	BranchBuilder b {schema, read, {}};
	if (read == CatalogRead::INLINED) {
		b.Add(INLINED_TABLE_ROW, {{"i1", "idt.table_id"}, {"i2", "idt.schema_version"}, {"s1", "idt.table_name"}},
		      b.Table("ducklake_inlined_data_tables") + " idt WHERE @n <> @known_n OR @c <> @known_c");
		AddMeta(b);
		return MirrorPreamble(b) + StringUtil::Join(b.branches, "\nUNION ALL\n");
	}
	map<string, string> schema_slots = {{"i1", "sch.schema_id"},
	                                    {"u", "sch.schema_uuid"},
	                                    {"s1", "sch.schema_name"},
	                                    {"s2", "sch.path"},
	                                    {"f1", "sch.path_is_relative"}};
	if (v1_1) {
		schema_slots["i2"] = "sch.parent_schema_id";
	}
	b.AddVersioned(SCHEMA_ROW, schema_slots, "ducklake_schema", "sch");
	b.AddVersioned(TABLE_ROW,
	               {{"i1", "tbl.table_id"},
	                {"i2", "tbl.schema_id"},
	                {"u", "tbl.table_uuid"},
	                {"s1", "tbl.table_name"},
	                {"s2", "tbl.path"},
	                {"f1", "tbl.path_is_relative"}},
	               "ducklake_table", "tbl");
	b.AddVersioned(COLUMN_ROW,
	               {{"i1", "col.table_id"},
	                {"i2", "col.column_id"},
	                {"i3", "col.column_order"},
	                {"i4", "col.parent_column"},
	                {"s1", "col.column_name"},
	                {"s2", "col.column_type"},
	                {"s3", "col.initial_default"},
	                {"s4", "col.default_value"},
	                {"s5", "col.default_value_type"},
	                {"f1", "col.nulls_allowed"}},
	               "ducklake_column", "col");
	b.AddVersioned(TAG_ROW, {{"i1", "tag.object_id"}, {"s1", "tag.[key]"}, {"s2", "tag.[value]"}}, "ducklake_tag",
	               "tag");
	b.AddVersioned(COLUMN_TAG_ROW,
	               {{"i1", "ct.table_id"}, {"i2", "ct.column_id"}, {"s1", "ct.[key]"}, {"s2", "ct.[value]"}},
	               "ducklake_column_tag", "ct");
	// every inlined data table, with no snapshot to filter by - as the base reads them. They change
	// without a snapshot (an empty one is dropped after a commit), so a read of changes brings them
	// all whenever their fingerprint moved, and none otherwise
	b.Add(INLINED_TABLE_ROW, {{"i1", "idt.table_id"}, {"i2", "idt.schema_version"}, {"s1", "idt.table_name"}},
	      b.Table("ducklake_inlined_data_tables") + " idt" +
	          (read == CatalogRead::CHANGES ? " WHERE @n <> @known_n OR @c <> @known_c" : ""));

	b.AddVersioned(VIEW_ROW,
	               {{"i1", "vw.view_id"},
	                {"i2", "vw.schema_id"},
	                {"u", "vw.view_uuid"},
	                {"s1", "vw.view_name"},
	                {"s2", "vw.dialect"},
	                {"s3", "vw.[sql]"},
	                {"s4", "vw.column_aliases"}},
	               "ducklake_view", "vw");
	if (v1_1) {
		b.AddVersioned(VIEW_COLUMN_TAG_ROW,
		               {{"i1", "vct.view_id"}, {"s1", "vct.column_name"}, {"s2", "vct.[key]"}, {"s3", "vct.[value]"}},
		               "ducklake_view_column_tag", "vct");
	}
	b.AddVersioned(MACRO_ROW, {{"i1", "mac.macro_id"}, {"i2", "mac.schema_id"}, {"s1", "mac.macro_name"}},
	               "ducklake_macro", "mac");
	b.Add(MACRO_IMPL_ROW,
	      {{"i1", "imp.macro_id"},
	       {"i2", "imp.impl_id"},
	       {"s1", "imp.dialect"},
	       {"s2", "imp.[sql]"},
	       {"s3", "imp.[type]"}},
	      b.Table("ducklake_macro_impl") + " imp WHERE " + b.Children("ducklake_macro", "macro_id", "imp"));
	b.Add(MACRO_PARAMETER_ROW,
	      {{"i1", "par.macro_id"},
	       {"i2", "par.impl_id"},
	       {"i3", "par.column_id"},
	       {"s1", "par.parameter_name"},
	       {"s2", "par.parameter_type"},
	       {"s3", "par.default_value"},
	       {"s4", "par.default_value_type"}},
	      b.Table("ducklake_macro_parameters") + " par WHERE " + b.Children("ducklake_macro", "macro_id", "par"));
	b.AddVersioned(PARTITION_ROW, {{"i1", "part.partition_id"}, {"i2", "part.table_id"}}, "ducklake_partition_info",
	               "part");
	b.Add(PARTITION_COLUMN_ROW,
	      {{"i1", "pc.partition_id"}, {"i2", "pc.partition_key_index"}, {"i3", "pc.column_id"}, {"s1", "pc.transform"}},
	      b.Table("ducklake_partition_column") + " pc WHERE " +
	          b.Children("ducklake_partition_info", "partition_id", "pc"));
	b.AddVersioned(SORT_ROW, {{"i1", "srt.sort_id"}, {"i2", "srt.table_id"}}, "ducklake_sort_info", "srt");
	b.Add(SORT_EXPRESSION_ROW,
	      {{"i1", "se.sort_id"},
	       {"i2", "se.sort_key_index"},
	       {"s1", "se.expression"},
	       {"s2", "se.dialect"},
	       {"s3", "se.sort_direction"},
	       {"s4", "se.null_order"}},
	      b.Table("ducklake_sort_expression") + " se WHERE " + b.Children("ducklake_sort_info", "sort_id", "se"));
	if (read == CatalogRead::AT_SNAPSHOT) {
		return StringUtil::Join(b.branches, "\nUNION ALL\n");
	}
	AddMeta(b);
	return MirrorPreamble(b) + StringUtil::Join(b.branches, "\nUNION ALL\n");
}

//! the base's AddChildColumn: a nested column goes under its parent, wherever that sits
bool AddChildColumn(vector<DuckLakeColumnInfo> &columns, FieldIndex parent_id, DuckLakeColumnInfo &column_info) {
	for (auto &col : columns) {
		if (col.id == parent_id) {
			col.children.push_back(std::move(column_info));
			return true;
		}
		if (AddChildColumn(col.children, parent_id, column_info)) {
			return true;
		}
	}
	return false;
}

Value StringValue(const CatalogRow &row, idx_t i) {
	return row.StringNull(i) ? Value() : Value(row.String(i));
}

//! The catalog at `snapshot` from catalog rows, the way BuildCatalogForSnapshot builds it from its
//! seven queries: the same fields, the same order where the base orders, the same refusals.
DuckLakeCatalogInfo AssembleCatalog(const CatalogRowStore &store, idx_t snapshot, const string &base_data_path,
                                    const string &separator, bool v1_1) {
	map<int64_t, vector<reference<const CatalogRow>>> rows;
	store.ForEach([&](const CatalogRow &row) {
		if (row.VisibleAt(snapshot)) {
			rows[row.Kind()].push_back(row);
		}
	});
	auto sorted = [&](int64_t kind, std::function<bool(const CatalogRow &, const CatalogRow &)> less) {
		auto &list = rows[kind];
		std::stable_sort(list.begin(), list.end(),
		                 [&](reference<const CatalogRow> a, reference<const CatalogRow> b) { return less(a, b); });
		return list;
	};
	auto by_id = [](const CatalogRow &a, const CatalogRow &b) {
		return a.Number(0) < b.Number(0);
	};

	DuckLakeCatalogInfo catalog;
	map<idx_t, idx_t> schema_map;
	for (const CatalogRow &row : sorted(SCHEMA_ROW, by_id)) {
		DuckLakeSchemaInfo schema;
		schema.id = SchemaIndex(row.Id(0));
		schema.uuid = row.Uuid();
		schema.name = row.String(0);
		if (row.StringNull(1)) {
			schema.path = base_data_path;
		} else {
			DuckLakePath path {row.String(1), row.Flag(0)};
			schema.path = DuckLakeMetadataManager::FromRelativePath(path, base_data_path, separator);
		}
		if (v1_1 && !row.IdNull(1)) {
			schema.parent_id = SchemaIndex(row.Id(1));
		}
		schema_map[schema.id.index] = catalog.schemas.size();
		catalog.schemas.push_back(std::move(schema));
	}

	// tags by object, column tags by (table, column), inlined tables by table
	map<idx_t, vector<DuckLakeTag>> object_tags;
	for (const CatalogRow &row : rows[TAG_ROW]) {
		// the base's LoadTags: a tag without a value is skipped
		if (!row.StringNull(1)) {
			object_tags[row.Id(0)].push_back({row.String(0), row.String(1)});
		}
	}
	map<pair<idx_t, idx_t>, vector<DuckLakeTag>> column_tags;
	for (const CatalogRow &row : rows[COLUMN_TAG_ROW]) {
		if (!row.StringNull(1)) {
			column_tags[{row.Id(0), row.Id(1)}].push_back({row.String(0), row.String(1)});
		}
	}
	map<idx_t, vector<DuckLakeInlinedTableInfo>> inlined_tables;
	for (const CatalogRow &row : sorted(
	         INLINED_TABLE_ROW, [](const CatalogRow &a, const CatalogRow &b) { return a.Number(1) < b.Number(1); })) {
		inlined_tables[row.Id(0)].push_back({row.String(0), row.Id(1)});
	}

	// tables, with their columns in the base's order: parent_column NULLS FIRST, then column_order
	map<idx_t, vector<reference<const CatalogRow>>> table_columns;
	for (const CatalogRow &row : rows[COLUMN_ROW]) {
		table_columns[row.Id(0)].push_back(row);
	}
	std::function<void(vector<DuckLakeColumnInfo> &, idx_t)> attach_column_tags =
	    [&](vector<DuckLakeColumnInfo> &columns, idx_t table_id) {
		    for (auto &column : columns) {
			    auto entry = column_tags.find({table_id, column.id.index});
			    if (entry != column_tags.end()) {
				    column.tags = entry->second;
			    }
			    attach_column_tags(column.children, table_id);
		    }
	    };
	for (const CatalogRow &row : sorted(TABLE_ROW, by_id)) {
		DuckLakeTableInfo table;
		table.id = TableIndex(row.Id(0));
		table.schema_id = SchemaIndex(row.Id(1));
		table.uuid = row.Uuid();
		table.name = row.String(0);
		auto schema_entry = schema_map.find(table.schema_id.index);
		if (schema_entry == schema_map.end()) {
			throw InvalidInputException(
			    "Failed to load DuckLake - table with id %d references schema id %d that does not exist",
			    table.id.index, table.schema_id.index);
		}
		auto &schema = catalog.schemas[schema_entry->second];
		if (row.StringNull(1)) {
			table.path = schema.path;
		} else {
			DuckLakePath path {row.String(1), row.Flag(0)};
			table.path = DuckLakeMetadataManager::FromRelativePath(path, schema.path, separator);
		}
		auto columns = table_columns.find(table.id.index);
		if (columns == table_columns.end() || columns->second.empty()) {
			throw InvalidInputException("Failed to load DuckLake - Table entry \"%s\" does not have any columns",
			                            table.name);
		}
		auto &list = columns->second;
		std::stable_sort(list.begin(), list.end(), [](reference<const CatalogRow> a, reference<const CatalogRow> b) {
			const CatalogRow &x = a, &y = b;
			if (x.IdNull(3) != y.IdNull(3)) {
				return x.IdNull(3);
			}
			if (x.Number(3) != y.Number(3)) {
				return x.Number(3) < y.Number(3);
			}
			return x.Number(2) < y.Number(2);
		});
		for (const CatalogRow &col : list) {
			DuckLakeColumnInfo column;
			column.id = FieldIndex(col.Id(1));
			column.name = col.String(0);
			column.type = col.String(1);
			if (!col.StringNull(2)) {
				column.initial_default = Value(col.String(2));
			}
			if (!col.StringNull(3)) {
				column.default_value = col.String(3) == "NULL" ? Value() : Value(col.String(3));
			}
			if (!col.StringNull(4)) {
				column.default_value_type = col.String(4);
			}
			column.nulls_allowed = col.Flag(0);
			if (col.IdNull(3)) {
				table.columns.push_back(std::move(column));
			} else if (!AddChildColumn(table.columns, FieldIndex(col.Id(3)), column)) {
				throw InvalidInputException("Failed to load DuckLake - Could not find parent column for column %s",
				                            column.name);
			}
		}
		attach_column_tags(table.columns, table.id.index);
		auto tags = object_tags.find(table.id.index);
		if (tags != object_tags.end()) {
			table.tags = tags->second;
		}
		auto inlined = inlined_tables.find(table.id.index);
		if (inlined != inlined_tables.end()) {
			table.inlined_data_tables = inlined->second;
		}
		catalog.tables.push_back(std::move(table));
	}

	map<idx_t, vector<DuckLakeViewColumnTag>> view_column_tags;
	for (const CatalogRow &row : rows[VIEW_COLUMN_TAG_ROW]) {
		DuckLakeViewColumnTag tag;
		tag.column_name = row.String(0);
		tag.key = row.String(1);
		tag.value = StringValue(row, 2);
		view_column_tags[row.Id(0)].push_back(std::move(tag));
	}
	for (const CatalogRow &row : sorted(VIEW_ROW, by_id)) {
		DuckLakeViewInfo view;
		view.id = TableIndex(row.Id(0));
		view.schema_id = SchemaIndex(row.Id(1));
		view.uuid = row.Uuid();
		view.name = row.String(0);
		view.dialect = row.String(1);
		view.sql = row.String(2);
		if (!row.StringNull(3)) {
			view.column_aliases = DuckLakeUtil::ParseQuotedList(row.String(3));
		}
		auto tags = object_tags.find(view.id.index);
		if (tags != object_tags.end()) {
			view.tags = tags->second;
		}
		auto vct = view_column_tags.find(view.id.index);
		if (vct != view_column_tags.end()) {
			view.column_tags = vct->second;
		}
		catalog.views.push_back(std::move(view));
	}

	// macros: their implementations by impl_id, each implementation's parameters by column_id
	map<pair<idx_t, idx_t>, vector<DuckLakeMacroParameters>> parameters;
	for (const CatalogRow &row : sorted(
	         MACRO_PARAMETER_ROW, [](const CatalogRow &a, const CatalogRow &b) { return a.Number(2) < b.Number(2); })) {
		DuckLakeMacroParameters parameter;
		parameter.parameter_name = row.String(0);
		parameter.parameter_type = row.String(1);
		parameter.default_value = StringValue(row, 2);
		parameter.default_value_type = row.StringNull(3) ? string() : row.String(3);
		parameters[{row.Id(0), row.Id(1)}].push_back(std::move(parameter));
	}
	map<idx_t, vector<DuckLakeMacroImplementation>> implementations;
	for (const CatalogRow &row :
	     sorted(MACRO_IMPL_ROW, [](const CatalogRow &a, const CatalogRow &b) { return a.Number(1) < b.Number(1); })) {
		DuckLakeMacroImplementation impl;
		impl.dialect = row.String(0);
		impl.sql = row.String(1);
		impl.type = row.String(2);
		auto entry = parameters.find({row.Id(0), row.Id(1)});
		if (entry != parameters.end()) {
			impl.parameters = entry->second;
		}
		implementations[row.Id(0)].push_back(std::move(impl));
	}
	for (const CatalogRow &row : sorted(MACRO_ROW, by_id)) {
		DuckLakeMacroInfo macro;
		macro.macro_id = MacroIndex(row.Id(0));
		macro.schema_id = SchemaIndex(row.Id(1));
		macro.macro_name = row.String(0);
		auto entry = implementations.find(row.Id(0));
		if (entry != implementations.end()) {
			macro.implementations = entry->second;
		}
		catalog.macros.push_back(std::move(macro));
	}

	// partitions and sorts: ordered by table, then the spec's id, then the key - the base's ORDER BY -
	// and one entry per table, carrying its first spec's id
	auto keyed_children = [&](int64_t kind) {
		map<idx_t, vector<reference<const CatalogRow>>> out;
		for (const CatalogRow &row : rows[kind]) {
			out[row.Id(0)].push_back(row);
		}
		for (auto &entry : out) {
			std::stable_sort(entry.second.begin(), entry.second.end(),
			                 [](reference<const CatalogRow> a, reference<const CatalogRow> b) {
				                 return a.get().Number(1) < b.get().Number(1);
			                 });
		}
		return out;
	};
	auto by_table_then_id = [](const CatalogRow &a, const CatalogRow &b) {
		return a.Number(1) != b.Number(1) ? a.Number(1) < b.Number(1) : a.Number(0) < b.Number(0);
	};
	auto partition_columns = keyed_children(PARTITION_COLUMN_ROW);
	for (const CatalogRow &row : sorted(PARTITION_ROW, by_table_then_id)) {
		auto table_id = TableIndex(row.Id(1));
		auto fields = partition_columns.find(row.Id(0));
		if (fields == partition_columns.end()) {
			continue; // the base's inner join: a spec without columns is not loaded
		}
		if (catalog.partitions.empty() || catalog.partitions.back().table_id != table_id) {
			DuckLakePartitionInfo partition;
			partition.id = row.Id(0);
			partition.table_id = table_id;
			catalog.partitions.push_back(std::move(partition));
		}
		for (const CatalogRow &col : fields->second) {
			DuckLakePartitionFieldInfo field;
			field.partition_key_index = col.Id(1);
			field.field_id = FieldIndex(col.Id(2));
			field.transform = col.String(0);
			catalog.partitions.back().fields.push_back(std::move(field));
		}
	}
	auto sort_expressions = keyed_children(SORT_EXPRESSION_ROW);
	for (const CatalogRow &row : sorted(SORT_ROW, by_table_then_id)) {
		auto table_id = TableIndex(row.Id(1));
		auto fields = sort_expressions.find(row.Id(0));
		if (fields == sort_expressions.end()) {
			continue;
		}
		if (catalog.sorts.empty() || catalog.sorts.back().table_id != table_id) {
			DuckLakeSortInfo sort;
			sort.id = row.Id(0);
			sort.table_id = table_id;
			catalog.sorts.push_back(std::move(sort));
		}
		for (const CatalogRow &expr : fields->second) {
			DuckLakeSortFieldInfo field;
			field.sort_key_index = expr.Id(1);
			field.expression = expr.String(0);
			field.dialect = expr.String(1);
			field.sort_direction =
			    StringUtil::CIEquals(expr.String(2), "DESC") ? OrderType::DESCENDING : OrderType::ASCENDING;
			field.null_order = StringUtil::CIEquals(expr.String(3), "NULLS_FIRST") ? OrderByNullType::NULLS_FIRST
			                                                                       : OrderByNullType::NULLS_LAST;
			catalog.sorts.back().fields.push_back(std::move(field));
		}
	}
	return catalog;
}

//! The mirror of one attached catalog (phase B), in the DuckDB instance's object cache under the
//! attached database's oid - one per ATTACH, never shared between lakes or two attaches of one. Its rows and their
//! index are in the buffer pool's memory (specs/026): DuckDB counts them, may drop the mirror for the memory and may
//! refuse it more. Dropped, refused and not loaded yet are the same state: read the server.
struct MSSQLCatalogMirror : public ObjectCacheEntry {
	//! Taken before the object cache's own lock, never after it: an allocation under this one may evict.
	std::mutex lock;
	bool loaded = false;
	//! the oldest snapshot the rows can answer for, and the one they are caught up to
	idx_t base = 0;
	idx_t as_of = 0;
	//! the fingerprint of ducklake_inlined_data_tables the rows were read with
	int64_t inlined_count = -1;
	int64_t inlined_checksum = 0;
	//! no store before the first load: this constructor runs under the object cache's lock, where an allocation that
	//! evicts would wait for itself
	unique_ptr<CatalogRowStore> rows;
	CatalogRowIndex index;

	static string ObjectType() {
		return "mssql_ducklake_catalog_mirror";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	//! evictable, at the weight of this object: the rows are counted by the allocator that gave them
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(sizeof(*this));
	}

	//! Gives the memory back; the next load reads the history again.
	void Clear() {
		loaded = false;
		base = 0;
		as_of = 0;
		inlined_count = -1;
		inlined_checksum = 0;
		index = CatalogRowIndex();
		rows.reset();
	}

	//! Merge rows read from the server: a new row is added; a known one can only have ended since,
	//! so its end_snapshot is taken if it was open. Reading a row twice, or two readers' rows in
	//! either order, ends in the same state. Throws when the memory is refused: Clear it then.
	void Merge(unique_ptr<CatalogRowStore> read, bool inlined_changed) {
		if (!rows) {
			// the first load: its rows are the mirror's
			rows = std::move(read);
			index.Reserve(rows->GetAllocator(), rows->LiveRows());
			rows->ForEach([&](CatalogRow &row) {
				if (auto known = index.Find(row)) {
					known->TakeEnd(row);
					rows->Kill(row);
				} else {
					index.Insert(rows->GetAllocator(), row);
				}
			});
			return;
		}
		if (inlined_changed) {
			rows->ForEach([&](CatalogRow &row) {
				if (row.Kind() == INLINED_TABLE_ROW) {
					rows->Kill(row);
				}
			});
		}
		read->ForEach([&](const CatalogRow &row) {
			if (auto known = index.Find(row)) {
				known->TakeEnd(row);
			} else {
				index.Insert(rows->GetAllocator(), rows->Append(row));
			}
		});
	}

	//! Drop the versions no snapshot left can see - expire_snapshots removed their snapshots.
	void Prune(idx_t oldest) {
		rows->ForEach([&](CatalogRow &row) {
			if (row.EndedBy(oldest)) {
				rows->Kill(row);
			}
		});
	}

	//! The rows that are gone keep their bytes until they are more than the live ones; then those move to a new store.
	void Compact() {
		if (rows->DeadBytes() <= rows->LiveBytes()) {
			return;
		}
		auto &allocator = rows->GetAllocator();
		auto kept = make_uniq<CatalogRowStore>(allocator);
		CatalogRowIndex kept_index;
		kept_index.Reserve(allocator, rows->LiveRows());
		rows->ForEach([&](const CatalogRow &row) { kept_index.Insert(allocator, kept->Append(row)); });
		index = std::move(kept_index);
		rows = std::move(kept);
	}

	CacheUsage Usage() const {
		CacheUsage usage;
		usage.bytes = sizeof(*this) + index.AllocatedBytes();
		if (rows) {
			usage.entries = rows->LiveRows();
			usage.bytes += rows->AllocatedBytes();
		}
		return usage;
	}
};

//! The row the mirror's reads begin with: what the snapshots and the inlined tables were at that moment.
struct CatalogReadMeta {
	bool present = false;
	idx_t latest = 0;
	idx_t oldest = 0;
	int64_t inlined_count = 0;
	int64_t inlined_checksum = 0;
};

unique_ptr<CatalogRowStore> ReadCatalogRows(QueryResult &result, Allocator &allocator, CatalogReadMeta &meta) {
	auto rows = make_uniq<CatalogRowStore>(allocator);
	while (true) {
		auto chunk = result.Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		chunk->Flatten();
		for (idx_t i = 0; i < chunk->size(); i++) {
			auto &row = rows->Append(*chunk, i);
			if (row.Kind() == META_ROW) {
				// an empty snapshot table has no latest one
				meta.present = !row.IdNull(0);
				meta.latest = row.Id(0);
				meta.oldest = row.Id(1);
				meta.inlined_count = row.Number(2);
				meta.inlined_checksum = row.Number(3);
				rows->Kill(row);
			}
		}
	}
	return rows;
}

} // namespace

CacheUsage CatalogMirrorUsage(ObjectCache &cache, idx_t oid) {
	auto mirror = cache.Get<MSSQLCatalogMirror>(CatalogMirrorKey(oid));
	if (!mirror) {
		return CacheUsage();
	}
	std::lock_guard<std::mutex> guard(mirror->lock);
	return mirror->Usage();
}

DuckLakeCatalogInfo MSSQLMetadataManager::GetCatalogForSnapshot(DuckLakeSnapshot snapshot) {
	if (CatalogStatementDisabled()) {
		return DuckLakeMetadataManager::GetCatalogForSnapshot(snapshot);
	}
	auto catalog = LoadCatalog(snapshot);
	if (VerifyCatalogEnabled()) {
		auto base = DuckLakeMetadataManager::GetCatalogForSnapshot(snapshot);
		auto difference = CatalogDifference(base, catalog);
		if (!difference.empty()) {
			throw InvalidInputException("mssql_ducklake: the catalog load differs from DuckLake's at snapshot %llu: %s",
			                            snapshot.snapshot_id, difference);
		}
	}
	return catalog;
}

DuckLakeCatalogInfo MSSQLMetadataManager::LoadCatalog(DuckLakeSnapshot snapshot) {
	auto &ducklake_catalog = transaction.GetCatalog();
	const bool v1_1 = ducklake_catalog.SupportsV1_1Metadata();
	const auto &base_data_path = ducklake_catalog.DataPath();
	const auto &separator = ducklake_catalog.Separator();
	const auto schema = SchemaIdentifier();

	auto query = [&](CatalogRead what, const string &params, const string &declarations) {
		// the comment names the read in the trace; it does not reach the server
		auto text = StringUtil::Format(
		    "SELECT * %sFROM mssql_scan_params_unsafe({METADATA_CATALOG_NAME_LITERAL}, %s, {%s}, %s, columns := {%s})",
		    what == CatalogRead::HISTORY ? "/* catalog history */ " : "",
		    SQLString(CatalogStatement(schema, v1_1, what)), params, SQLString(declarations), CATALOG_COLUMNS);
		auto result = Query(snapshot, text);
		if (result->HasError()) {
			result->GetErrorObject().Throw("Failed to load the DuckLake catalog from SQL Server: ");
		}
		return result;
	};
	LoadTurn turn;
	auto at_snapshot = [&]() {
		turn.End(); // this read is the caller's alone, nobody waits for it
		auto result = query(CatalogRead::AT_SNAPSHOT, "'s': {SNAPSHOT_ID}", "@s BIGINT");
		CatalogReadMeta none;
		// gone with this call, so not the pool's to refuse
		auto rows = ReadCatalogRows(*result, Allocator::DefaultAllocator(), none);
		return AssembleCatalog(*rows, snapshot.snapshot_id, base_data_path, separator, v1_1);
	};

	// A transaction that has written reads its own uncommitted rows on its connection: those are not
	// the committed history the mirror holds, so it reads at its snapshot and leaves the mirror be.
	EnsureReady();
	auto client_context = transaction.context.lock();
	if (CatalogMirrorDisabled() || wrote_in_transaction || !client_context || !load_gates) {
		return at_snapshot();
	}
	auto &gates = *load_gates;
	if (gates.mirror_over_budget) {
		return at_snapshot();
	}
	auto &cache = ObjectCache::GetObjectCache(*client_context);
	auto key = CatalogMirrorKey(ducklake_catalog.GetAttached().oid);
	auto mirror = cache.GetOrCreate<MSSQLCatalogMirror>(key);

	bool full;
	bool held;
	bool answerable;
	idx_t as_of;
	int64_t known_count, known_checksum;
	auto look = [&]() {
		std::lock_guard<std::mutex> guard(mirror->lock);
		// a snapshot before the oldest one kept is not the mirror's to answer, caught up or not
		answerable =
		    !(mirror->loaded && snapshot.snapshot_id < mirror->base) && gates.mirror_retry.MayUse(mirror->loaded);
		// held: the rows of every snapshot up to as_of. A flush or a compaction asks for older schema
		// versions, one per table - only whether the inlined tables moved is read for those
		held = mirror->loaded && snapshot.snapshot_id >= mirror->base && snapshot.snapshot_id <= mirror->as_of;
		full = !mirror->loaded;
		as_of = mirror->as_of;
		known_count = mirror->inlined_count;
		known_checksum = mirror->inlined_checksum;
	};
	// One connection at a time reads what the mirror lacks, the rest wait and look again (specs/026 D10). Every caller
	// makes the fingerprint read of a held snapshot itself: the inlined tables change without a snapshot, and a read
	// begun before this call may miss one the caller has just registered.
	const auto deadline = LoadGate::Deadline();
	for (look(); answerable && !held && !turn && !holds_server_locks; look()) {
		switch (gates.mirror.Enter(*client_context, deadline)) {
		case LoadGate::Entry::TURN:
			turn.Take(gates.mirror); // and look once more: a load may have ended just before
			break;
		case LoadGate::Entry::LOADED:
			break;
		case LoadGate::Entry::GAVE_UP:
			return at_snapshot();
		}
	}
	if (!answerable) {
		return at_snapshot();
	}
	if (held) {
		turn.End();
	}

	// the round trip runs without the lock: a reader waiting on the server never holds up the rest
	auto result =
	    full ? query(CatalogRead::HISTORY, "", "")
	         : query(held ? CatalogRead::INLINED : CatalogRead::CHANGES,
	                 StringUtil::Format("'a': %llu, 'known_n': %lld, 'known_c': %lld", as_of,
	                                    static_cast<long long>(known_count), static_cast<long long>(known_checksum)),
	                 "@a BIGINT, @known_n BIGINT, @known_c BIGINT");

	// From here to the merged state the memory is the pool's, which may refuse it. A cache never fails a query
	// (specs/026 D6): the mirror is given up and the call answers from the server.
	// Nothing else is read in here: an error of a query is the query's.
	bool refused = false;
	bool over_budget = false;
	bool answered = false;
	DuckLakeCatalogInfo catalog;
	auto merge = [&]() {
		CatalogReadMeta meta;
		auto rows = ReadCatalogRows(*result, BufferAllocator::Get(ducklake_catalog.GetDatabase()), meta);
		result.reset();
		if (!meta.present) {
			return; // an empty snapshot table: nothing to mirror yet
		}
		std::lock_guard<std::mutex> guard(mirror->lock);
		if (!full && !mirror->loaded) {
			return; // cleared since: these rows are only what changed after a state that is gone
		}
		const bool inlined_changed =
		    meta.inlined_count != mirror->inlined_count || meta.inlined_checksum != mirror->inlined_checksum;
		// a full read brings every inlined table, a read of changes or of the fingerprint only when it moved
		mirror->Merge(std::move(rows), full || inlined_changed);
		if (inlined_changed) {
			mirror->inlined_count = meta.inlined_count;
			mirror->inlined_checksum = meta.inlined_checksum;
		}
		if (!mirror->loaded) {
			mirror->loaded = true;
			mirror->base = meta.oldest;
			gates.mirror_retry.Loaded();
		}
		// only a read of rows moves as_of: the fingerprint read of a held snapshot looked at no versioned
		// table, so a snapshot committed since is still to be read
		if (!held) {
			mirror->as_of = MaxValue(mirror->as_of, meta.latest);
		}
		if (meta.oldest > mirror->base) {
			mirror->Prune(meta.oldest);
			mirror->base = meta.oldest;
		}
		mirror->Compact();
		over_budget = mirror->rows->LiveRows() > CatalogMirrorRowBudget();
		if (over_budget) {
			gates.mirror_over_budget = true;
			mirror->Clear();
		} else if (snapshot.snapshot_id >= mirror->base && snapshot.snapshot_id <= mirror->as_of) {
			gates.mirror_retry.Served();
			catalog = AssembleCatalog(*mirror->rows, snapshot.snapshot_id, base_data_path, separator, v1_1);
			answered = true;
		}
	};
	try {
		merge();
	} catch (std::exception &error) {
		if (!IsOutOfMemory(error)) {
			throw;
		}
		refused = true;
	}
	result.reset(); // what a refusal left unread is the pool's memory too, and the read below needs it
	if (refused) {
		{
			std::lock_guard<std::mutex> guard(mirror->lock);
			mirror->Clear();
		}
		gates.mirror_retry.Refused();
	}
	if (answered) {
		return catalog;
	}
	if (refused || over_budget) {
		// never under the mirror's lock: the object cache's comes second (specs/026 D8)
		cache.Delete(key);
	}
	// or a snapshot past what the server just said is the latest, or before the oldest: not ours to answer
	return at_snapshot();
}

// The verify switch (specs/020 B6): the base's answer and ours, field by field. Lists the base
// builds with LIST() carry no order (tags, inlined tables, view column tags), so those are compared
// sorted; everything else in the order it came.
namespace {

template <class T, class LESS>
vector<T> Sorted(vector<T> items, LESS less) {
	std::sort(items.begin(), items.end(), less);
	return items;
}

string TagsText(const vector<DuckLakeTag> &tags) {
	auto sorted = Sorted(tags, [](const DuckLakeTag &a, const DuckLakeTag &b) {
		return a.key != b.key ? a.key < b.key : a.value < b.value;
	});
	string out;
	for (auto &tag : sorted) {
		out += tag.key + "=" + tag.value + ";";
	}
	return out;
}

string ColumnText(const DuckLakeColumnInfo &column) {
	string out = StringUtil::Format("%llu:%s:%s:%s:%s:%s:%d:[%s]", column.id.index, column.name, column.type,
	                                column.initial_default.ToSQLString(), column.default_value.ToSQLString(),
	                                column.default_value_type, column.nulls_allowed, TagsText(column.tags));
	out += "{";
	for (auto &child : column.children) {
		out += ColumnText(child) + ",";
	}
	return out + "}";
}

string TableText(const DuckLakeTableInfo &table) {
	auto inlined =
	    Sorted(table.inlined_data_tables, [](const DuckLakeInlinedTableInfo &a, const DuckLakeInlinedTableInfo &b) {
		    return a.schema_version != b.schema_version ? a.schema_version < b.schema_version
		                                                : a.table_name < b.table_name;
	    });
	string out = StringUtil::Format("table %llu schema %llu %s %s %s tags[%s] inlined[", table.id.index,
	                                table.schema_id.index, table.uuid, table.name, table.path, TagsText(table.tags));
	for (auto &entry : inlined) {
		out += StringUtil::Format("%s@%llu,", entry.table_name, entry.schema_version);
	}
	out += "] columns[";
	for (auto &column : table.columns) {
		out += ColumnText(column) + ",";
	}
	return out + "]";
}

string ViewText(const DuckLakeViewInfo &view) {
	auto vct = Sorted(view.column_tags, [](const DuckLakeViewColumnTag &a, const DuckLakeViewColumnTag &b) {
		return a.column_name != b.column_name ? a.column_name < b.column_name : a.key < b.key;
	});
	string out = StringUtil::Format("view %llu schema %llu %s %s %s %s aliases[%s] tags[%s] column_tags[",
	                                view.id.index, view.schema_id.index, view.uuid, view.name, view.dialect, view.sql,
	                                StringUtil::Join(view.column_aliases, ","), TagsText(view.tags));
	for (auto &tag : vct) {
		out += tag.column_name + "." + tag.key + "=" + tag.value.ToSQLString() + ";";
	}
	return out + "]";
}

string MacroText(const DuckLakeMacroInfo &macro) {
	string out =
	    StringUtil::Format("macro %llu schema %llu %s", macro.macro_id.index, macro.schema_id.index, macro.macro_name);
	for (auto &impl : macro.implementations) {
		out += StringUtil::Format(" impl(%s,%s,%s", impl.dialect, impl.sql, impl.type);
		for (auto &parameter : impl.parameters) {
			out += StringUtil::Format(",%s:%s:%s:%s", parameter.parameter_name, parameter.parameter_type,
			                          parameter.default_value.ToSQLString(), parameter.default_value_type);
		}
		out += ")";
	}
	return out;
}

template <class T, class TEXT>
string ListDifference(const string &what, const vector<T> &base, const vector<T> &ours, TEXT text) {
	for (idx_t i = 0; i < MaxValue(base.size(), ours.size()); i++) {
		auto a = i < base.size() ? text(base[i]) : string("<missing>");
		auto b = i < ours.size() ? text(ours[i]) : string("<missing>");
		if (a != b) {
			return StringUtil::Format("%s #%llu: DuckLake's %s, ours %s", what, i, a, b);
		}
	}
	return string();
}

} // namespace

string MSSQLMetadataManager::CatalogDifference(const DuckLakeCatalogInfo &base, const DuckLakeCatalogInfo &ours) {
	// the base reads schemas, views and macros in no order; ours come by id
	auto by_schema = [](const DuckLakeSchemaInfo &a, const DuckLakeSchemaInfo &b) {
		return a.id.index < b.id.index;
	};
	auto by_view = [](const DuckLakeViewInfo &a, const DuckLakeViewInfo &b) {
		return a.id.index < b.id.index;
	};
	auto by_macro = [](const DuckLakeMacroInfo &a, const DuckLakeMacroInfo &b) {
		return a.macro_id.index < b.macro_id.index;
	};
	auto difference =
	    ListDifference("schema", Sorted(base.schemas, by_schema), Sorted(ours.schemas, by_schema),
	                   [](const DuckLakeSchemaInfo &schema) {
		                   return StringUtil::Format("%llu %llu %s %s %s", schema.id.index, schema.parent_id.index,
		                                             schema.uuid, schema.name, schema.path);
	                   });
	if (difference.empty()) {
		difference = ListDifference("table", base.tables, ours.tables, TableText);
	}
	if (difference.empty()) {
		difference = ListDifference("view", Sorted(base.views, by_view), Sorted(ours.views, by_view), ViewText);
	}
	if (difference.empty()) {
		difference = ListDifference("macro", Sorted(base.macros, by_macro), Sorted(ours.macros, by_macro), MacroText);
	}
	if (difference.empty()) {
		difference = ListDifference("partition", base.partitions, ours.partitions, [](const DuckLakePartitionInfo &p) {
			string out = StringUtil::Format("%s table %llu", p.id.IsValid() ? to_string(p.id.GetIndex()) : "-",
			                                p.table_id.index);
			for (auto &field : p.fields) {
				out += StringUtil::Format(" %llu:%llu:%s", field.partition_key_index, field.field_id.index,
				                          field.transform);
			}
			return out;
		});
	}
	if (difference.empty()) {
		difference = ListDifference("sort", base.sorts, ours.sorts, [](const DuckLakeSortInfo &s) {
			string out = StringUtil::Format("%s table %llu", s.id.IsValid() ? to_string(s.id.GetIndex()) : "-",
			                                s.table_id.index);
			for (auto &field : s.fields) {
				out += StringUtil::Format(" %llu:%s:%s:%d:%d", field.sort_key_index, field.expression, field.dialect,
				                          static_cast<int>(field.sort_direction), static_cast<int>(field.null_order));
			}
			return out;
		});
	}
	return difference;
}

} // namespace duckdb
