#include "mssql_catalog_lengths.hpp"
#include "mssql_catalog_registry.hpp"
#include "mssql_load_gate.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "common/ducklake_util.hpp"
#include "functions/ducklake_table_functions.hpp"
#include "storage/ducklake_catalog.hpp"
#include "storage/ducklake_secret.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "storage/ducklake_transaction.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// The lengths (specs/018)
//===--------------------------------------------------------------------===//

namespace {

struct LengthKey {
	const char *key;
	int64_t CatalogLengths::*field;
	int64_t default_length;
};

//! the keys of META_LIMITS, their fields and a new catalog's defaults (0 = MAX)
const LengthKey LENGTH_KEYS[] = {
    {"name_length", &CatalogLengths::name, 256},
    {"path_length", &CatalogLengths::path, 1024},
    {"column_type_length", &CatalogLengths::column_type, 1024},
    {"default_length", &CatalogLengths::default_value, 1024},
    {"text_length", &CatalogLengths::text, 2048},
    {"stats_length", &CatalogLengths::stats, 1024},
};

constexpr int64_t LONGEST = 8000;

string KnownKeys() {
	string out;
	for (auto &entry : LENGTH_KEYS) {
		out += (out.empty() ? "" : ", ") + string(entry.key);
	}
	return out;
}

int64_t LengthFromValue(const string &key, const Value &value) {
	if (value.IsNull()) {
		throw InvalidInputException("META_LIMITS: '%s' is NULL; give a length in bytes (1-%lld) or 'max'", key,
		                            LONGEST);
	}
	if (value.type().id() == LogicalTypeId::VARCHAR) {
		auto text = StringUtil::Lower(StringValue::Get(value));
		StringUtil::Trim(text);
		if (text == "max") {
			return CatalogLengths::MAX;
		}
		int64_t parsed;
		if (!TryCast::Operation(string_t(text), parsed, false)) {
			throw InvalidInputException("META_LIMITS: '%s' is '%s'; give a length in bytes (1-%lld) or 'max'", key,
			                            text, LONGEST);
		}
		return LengthFromValue(key, Value::BIGINT(parsed));
	}
	int64_t length;
	try {
		length = value.GetValue<int64_t>();
	} catch (std::exception &) {
		throw InvalidInputException("META_LIMITS: '%s' is %s; give a length in bytes (1-%lld) or 'max'", key,
		                            value.ToString(), LONGEST);
	}
	if (length < 0 || length > LONGEST) {
		throw InvalidInputException("META_LIMITS: '%s' is %lld; a length is 1-%lld bytes, or 0 / 'max' for MAX", key,
		                            length, LONGEST);
	}
	return length;
}

void SetLength(CatalogLengths &lengths, const string &key, const Value &value) {
	auto lower = StringUtil::Lower(key);
	for (auto &entry : LENGTH_KEYS) {
		if (lower == entry.key) {
			lengths.*entry.field = LengthFromValue(lower, value);
			return;
		}
	}
	throw InvalidInputException("META_LIMITS: unknown key '%s' (the keys are %s)", key, KnownKeys());
}

} // namespace

bool CatalogLengths::AnyGiven() const {
	for (auto &entry : LENGTH_KEYS) {
		if (this->*entry.field != NOT_GIVEN) {
			return true;
		}
	}
	return false;
}

CatalogLengths CatalogLengths::WithDefaults() const {
	auto out = *this;
	for (auto &entry : LENGTH_KEYS) {
		if (out.*entry.field == NOT_GIVEN) {
			out.*entry.field = entry.default_length;
		}
	}
	return out;
}

CatalogLengths CatalogLengths::WithMaxForMissing() const {
	auto out = *this;
	for (auto &entry : LENGTH_KEYS) {
		if (out.*entry.field == NOT_GIVEN) {
			out.*entry.field = MAX;
		}
	}
	return out;
}

CatalogLengths CatalogLengths::OverriddenBy(const CatalogLengths &other) const {
	auto out = *this;
	for (auto &entry : LENGTH_KEYS) {
		if (other.*entry.field != NOT_GIVEN) {
			out.*entry.field = other.*entry.field;
		}
	}
	return out;
}

string CatalogLengths::Serialize() const {
	string out;
	for (auto &entry : LENGTH_KEYS) {
		auto length = this->*entry.field;
		if (length == NOT_GIVEN) {
			continue;
		}
		out += StringUtil::Format("%s%s=%s", out.empty() ? "" : ",", entry.key,
		                          length == MAX ? string("max") : to_string(length));
	}
	return out;
}

CatalogLengths CatalogLengths::Parse(const string &text) {
	CatalogLengths lengths;
	for (auto &pair : StringUtil::Split(text, ',')) {
		auto eq = pair.find('=');
		if (eq == string::npos) {
			throw InvalidInputException("META_LIMITS: '%s' is not key=length", pair);
		}
		auto key = pair.substr(0, eq);
		StringUtil::Trim(key);
		SetLength(lengths, key, Value(pair.substr(eq + 1)));
	}
	return lengths;
}

CatalogLengths CatalogLengths::FromValue(const Value &value) {
	CatalogLengths lengths;
	switch (value.type().id()) {
	case LogicalTypeId::STRUCT: {
		auto &names = StructType::GetChildTypes(value.type());
		auto &children = StructValue::GetChildren(value);
		for (idx_t i = 0; i < children.size(); i++) {
			SetLength(lengths, names[i].first.GetIdentifierName(), children[i]);
		}
		return lengths;
	}
	case LogicalTypeId::MAP:
		for (auto &entry : MapValue::GetChildren(value)) {
			auto &key_value = StructValue::GetChildren(entry);
			SetLength(lengths, key_value[0].ToString(), key_value[1]);
		}
		return lengths;
	case LogicalTypeId::VARCHAR:
		return Parse(StringValue::Get(value));
	default:
		throw InvalidInputException("META_LIMITS is a struct of lengths, e.g. META_LIMITS {'name_length': 256, "
		                            "'path_length': 1024, 'stats_length': 'max'}");
	}
}

bool CatalogLengths::operator==(const CatalogLengths &other) const {
	for (auto &entry : LENGTH_KEYS) {
		if (this->*entry.field != other.*entry.field) {
			return false;
		}
	}
	return true;
}

//===--------------------------------------------------------------------===//
// What each column holds
//===--------------------------------------------------------------------===//

const vector<CatalogStringColumn> &CatalogStringColumns() {
	using C = LengthClass;
	static const vector<CatalogStringColumn> columns = {
	    {"ducklake_schema", "schema_name", C::NAME},
	    {"ducklake_schema", "path", C::PATH},
	    {"ducklake_table", "table_name", C::NAME},
	    {"ducklake_table", "path", C::PATH},
	    {"ducklake_view", "view_name", C::NAME},
	    {"ducklake_view", "dialect", C::SHORT},
	    {"ducklake_view", "sql", C::TEXT},
	    {"ducklake_view", "column_aliases", C::TEXT},
	    {"ducklake_column", "column_name", C::NAME},
	    {"ducklake_column", "column_type", C::COLUMN_TYPE},
	    {"ducklake_column", "initial_default", C::DEFAULT_VALUE},
	    {"ducklake_column", "default_value", C::DEFAULT_VALUE},
	    {"ducklake_column", "default_value_type", C::SHORT},
	    {"ducklake_column", "default_value_dialect", C::SHORT},
	    {"ducklake_tag", "value", C::TEXT},
	    {"ducklake_column_tag", "value", C::TEXT},
	    {"ducklake_view_column_tag", "value", C::TEXT},
	    {"ducklake_data_file", "path", C::PATH},
	    {"ducklake_data_file", "file_format", C::SHORT},
	    {"ducklake_data_file", "encryption_key", C::KEY_MATERIAL},
	    {"ducklake_delete_file", "path", C::PATH},
	    {"ducklake_delete_file", "format", C::SHORT},
	    {"ducklake_delete_file", "encryption_key", C::KEY_MATERIAL},
	    {"ducklake_files_scheduled_for_deletion", "path", C::PATH},
	    {"ducklake_file_column_stats", "min_value", C::STATS},
	    {"ducklake_file_column_stats", "max_value", C::STATS},
	    {"ducklake_file_column_stats", "extra_stats", C::TEXT},
	    {"ducklake_table_column_stats", "min_value", C::STATS},
	    {"ducklake_table_column_stats", "max_value", C::STATS},
	    {"ducklake_table_column_stats", "extra_stats", C::TEXT},
	    {"ducklake_file_variant_stats", "shredded_type", C::SHORT},
	    {"ducklake_file_variant_stats", "min_value", C::STATS},
	    {"ducklake_file_variant_stats", "max_value", C::STATS},
	    {"ducklake_file_variant_stats", "extra_stats", C::TEXT},
	    {"ducklake_inlined_data_tables", "table_name", C::GENERATED_NAME},
	    {"ducklake_metadata", "value", C::TEXT},
	    {"ducklake_metadata", "scope", C::SHORT},
	    {"ducklake_snapshot_changes", "changes_made", C::UNBOUNDED},
	    {"ducklake_snapshot_changes", "author", C::TEXT},
	    {"ducklake_snapshot_changes", "commit_message", C::TEXT},
	    {"ducklake_snapshot_changes", "commit_extra_info", C::TEXT},
	    {"ducklake_macro", "macro_name", C::NAME},
	    {"ducklake_macro_impl", "dialect", C::SHORT},
	    {"ducklake_macro_impl", "sql", C::TEXT},
	    {"ducklake_macro_impl", "type", C::SHORT},
	    {"ducklake_macro_parameters", "parameter_name", C::NAME},
	    {"ducklake_macro_parameters", "parameter_type", C::COLUMN_TYPE},
	    {"ducklake_macro_parameters", "default_value", C::DEFAULT_VALUE},
	    {"ducklake_macro_parameters", "default_value_type", C::SHORT},
	    {"ducklake_partition_column", "transform", C::SHORT},
	    {"ducklake_sort_expression", "expression", C::DEFAULT_VALUE},
	    {"ducklake_sort_expression", "dialect", C::SHORT},
	    {"ducklake_sort_expression", "sort_direction", C::SHORT},
	    {"ducklake_sort_expression", "null_order", C::SHORT},
	    {"ducklake_column_mapping", "type", C::COLUMN_TYPE},
	    {"ducklake_name_mapping", "source_name", C::NAME},
	};
	return columns;
}

int64_t LengthOf(LengthClass length_class, const CatalogLengths &lengths) {
	auto given = [](int64_t length) {
		return length == CatalogLengths::NOT_GIVEN ? CatalogLengths::MAX : length;
	};
	switch (length_class) {
	case LengthClass::NAME:
		return given(lengths.name);
	case LengthClass::PATH:
		return given(lengths.path);
	case LengthClass::COLUMN_TYPE:
		return given(lengths.column_type);
	case LengthClass::DEFAULT_VALUE:
		return given(lengths.default_value);
	case LengthClass::TEXT:
		return given(lengths.text);
	case LengthClass::STATS:
		return given(lengths.stats);
	case LengthClass::SHORT:
		return 64;
	case LengthClass::GENERATED_NAME:
		return 128;
	case LengthClass::KEY_MATERIAL:
		return 256;
	case LengthClass::UNBOUNDED:
		return CatalogLengths::MAX;
	}
	return CatalogLengths::MAX;
}

string VarcharOf(int64_t length) {
	return length == CatalogLengths::MAX ? string("VARCHAR(MAX)") : StringUtil::Format("VARCHAR(%lld)", length);
}

//===--------------------------------------------------------------------===//
// META_LIMITS, taken out of DuckLake's ATTACH
//===--------------------------------------------------------------------===//

namespace {

//! DuckLake's own handler, called after META_LIMITS is out
attach_function_t ducklake_attach = nullptr;

unique_ptr<Catalog> AttachWithLimits(optional_ptr<StorageExtensionInfo> storage_info, ClientContext &context,
                                     AttachedDatabase &db, const string &name, AttachInfo &info,
                                     AttachOptions &options) {
	CatalogLengths lengths;
	bool on_mssql = StringUtil::StartsWith(StringUtil::Lower(info.path), "mssql:");
	bool native_types_given = false;
	bool min_connections_given = false;
	bool preload_given = false;
	bool lazy_validation = false;
	string metadata_schema;
	// What decides the options below, from wherever DuckLake takes it: a ducklake secret first - the
	// ATTACH's name for one (`ducklake:<secret>`), or the default secret with no path - looked up the
	// way DuckLake looks it up, through every registered secret storage (a remote one too); then the
	// ATTACH's own options, which override the secret's as they do in DuckLake.
	auto consider = [&](const string &raw_key, const Value &value) {
		auto key = StringUtil::Lower(raw_key);
		if (key == "metadata_path") {
			on_mssql = StringUtil::StartsWith(StringUtil::Lower(value.ToString()), "mssql:");
		} else if (key == "meta_type") {
			on_mssql = StringUtil::Lower(value.ToString()) == "mssql";
		} else if (key == "meta_native_types") {
			native_types_given = true;
		} else if (key == "meta_min_connections") {
			min_connections_given = true;
		} else if (key == "meta_preload" || key == "meta_schema_filter") {
			preload_given = true;
		} else if (key == "meta_lazy_validation" || key == "meta_lazyvalidation") {
			lazy_validation = true;
		} else if (key == "metadata_schema") {
			metadata_schema = value.ToString();
		} else if (key == "metadata_parameters" && value.type().id() == LogicalTypeId::MAP) {
			for (auto &child : MapValue::GetChildren(value)) {
				auto &key_value = StructValue::GetChildren(child);
				auto parameter = StringUtil::Lower(key_value[0].ToString());
				native_types_given = native_types_given || parameter == "native_types";
				min_connections_given = min_connections_given || parameter == "min_connections";
				preload_given = preload_given || parameter == "preload" || parameter == "schema_filter";
				lazy_validation = lazy_validation || parameter == "lazy_validation" || parameter == "lazyvalidation";
				if (parameter == "type") {
					on_mssql = StringUtil::Lower(key_value[1].ToString()) == "mssql";
				}
			}
		}
	};
	auto secret = DuckLakeSecret::GetSecret(context, info.path.empty() ? DuckLakeSecret::DEFAULT_SECRET : info.path);
	if (secret) {
		on_mssql = false; // the path named a secret, not a metadata path
		for (auto &entry : secret->secret->Cast<KeyValueSecret>().secret_map) {
			consider(entry.first.GetIdentifierName(), entry.second);
		}
	}
	for (auto it = options.options.begin(); it != options.options.end();) {
		auto key = StringUtil::Lower(it->first);
		consider(it->first, it->second);
		if (key == "meta_limits") {
			lengths = CatalogLengths::FromValue(it->second);
			it = options.options.erase(it);
		} else {
			++it;
		}
	}
	// The catalog's bounded strings as plain VARCHAR: under the mssql extension's native types they
	// arrive as MSSQL_VARCHAR(n), and DuckLake reads each catalog row with GetValue<string>, which
	// for a type that is not VARCHAR is a full cast per value - a third of the client's time on a
	// commit (specs/018). Only for this catalog's metadata database (mssql #416); META_NATIVE_TYPES
	// or a native_types metadata parameter given at the ATTACH wins.
	if (on_mssql && !native_types_given) {
		options.options["meta_native_types"] = Value::BOOLEAN(false);
	}
	// A warm pool: the mssql extension opens these at the metadata ATTACH, the logins in parallel,
	// and keeps them past its idle timeout. A connection opened on demand is a TLS login, ~200 ms
	// here, paid by the first metadata query that needs one (specs/015); 4 covers the
	// transaction's pinned connection and a few concurrent autocommit reads.
	// (not with lazy_validation, which the extension refuses beside it: it defers every connection)
	if (on_mssql && !min_connections_given && !lazy_validation) {
		options.options["meta_min_connections"] = Value::BIGINT(4);
	}
	// The catalog's metadata loaded at the metadata ATTACH, in one pass and outside any transaction,
	// instead of table by table on first use: the first scan of an inlined table 3.1 -> 1.1 ms, 20
	// first reads of a fresh session 891-1382 -> 837-864 ms (specs/015). Filtered to the lake's
	// schema - the metadata database sees no other - so the pass reads only it: the ATTACH costs the
	// same as without it (514-528 ms against 898-1168 for the whole database). Only where all of it is
	// known to hold: the schema named at this ATTACH (without METADATA_SCHEMA the catalog lands in
	// whatever default schema the connection or its secret names, which a guessed filter would hide),
	// no lazy_validation (which the extension refuses beside a preload), and not inside an explicit
	// transaction (where it refuses to preload a catalog that transaction may have used).
	if (on_mssql && !preload_given && !metadata_schema.empty() && !lazy_validation &&
	    context.transaction.IsAutoCommit()) {
		// the regex's metacharacters escaped and nothing else, so the extension can still turn the
		// filter into a LIKE on the server
		string pattern = "^";
		for (auto c : metadata_schema) {
			if (strchr("\\^$.|?*+()[]{}", c)) {
				pattern += '\\';
			}
			pattern += c;
		}
		pattern += "$";
		options.options["meta_preload"] = Value::BOOLEAN(true);
		options.options["meta_schema_filter"] = Value(pattern);
	}
	// under the same AttachedDatabase the manager meets as its catalog's GetAttached()
	RememberRequestedLengths(db, lengths);
	try {
		return ducklake_attach(storage_info, context, db, name, info, options);
	} catch (...) {
		ForgetRequestedLengths(db);
		throw;
	}
}

} // namespace

void WatchDuckLakeAttach(DBConfig &config) {
	auto storage = StorageExtension::Find(config, "ducklake");
	if (!storage) {
		throw InternalException("mssql_ducklake: the embedded ducklake registered no storage extension");
	}
	if (storage->attach == AttachWithLimits) {
		return;
	}
	ducklake_attach = storage->attach;
	storage->attach = AttachWithLimits;
}

} // namespace duckdb

//===--------------------------------------------------------------------===//
// mssql_ducklake_catalog_info('lake')
//===--------------------------------------------------------------------===//

namespace duckdb {

namespace {

unique_ptr<FunctionData> CatalogInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &catalog = DuckLakeBaseMetadataFunction::GetCatalog(context, input);
	auto &ducklake_catalog = catalog.Cast<DuckLakeCatalog>();
	if (ducklake_catalog.MetadataType() != "mssql") {
		throw InvalidInputException("mssql_ducklake_catalog_info: '%s' is not a DuckLake catalog on SQL Server",
		                            input.inputs[0].ToString());
	}
	for (auto name : {"kind", "name", "value"}) {
		names.emplace_back(name);
		return_types.emplace_back(LogicalType::VARCHAR);
	}

	auto schema = ducklake_catalog.MetadataSchemaName().GetIdentifierName();
	auto schema_literal = StringUtil::Replace(schema, "'", "''");
	// one statement: the catalog's own markers, the database's options, and every string column as
	// the server declares it - the truth about the catalog, whatever was asked for at its ATTACH
	auto tsql = StringUtil::Format(R"(
SELECT CAST(N'property' AS NVARCHAR(16)) AS kind, CAST(p.name AS NVARCHAR(256)) AS name, CAST(p.value AS NVARCHAR(400)) AS value
FROM sys.extended_properties p
WHERE p.class = 1 AND p.major_id = OBJECT_ID(QUOTENAME(N'%s') + N'.ducklake_metadata') AND p.minor_id = 0 AND p.name LIKE N'mssql[_]ducklake[_]%%'
UNION ALL SELECT N'database', N'parameterization_forced', CAST(d.is_parameterization_forced AS NVARCHAR(400)) FROM sys.databases d WHERE d.database_id = DB_ID()
UNION ALL SELECT N'database', N'auto_update_statistics_async', CAST(d.is_auto_update_stats_async_on AS NVARCHAR(400)) FROM sys.databases d WHERE d.database_id = DB_ID()
UNION ALL SELECT N'database', N'read_committed_snapshot', CAST(d.is_read_committed_snapshot_on AS NVARCHAR(400)) FROM sys.databases d WHERE d.database_id = DB_ID()
UNION ALL SELECT N'column', CAST(t.name + N'.' + c.name AS NVARCHAR(256)),
       CAST(UPPER(ty.name) + N'(' + CASE WHEN c.max_length = -1 THEN N'MAX' WHEN ty.name LIKE N'n%%' THEN CAST(c.max_length / 2 AS NVARCHAR(10)) ELSE CAST(c.max_length AS NVARCHAR(10)) END + N')' AS NVARCHAR(400))
FROM sys.columns c JOIN sys.tables t ON t.object_id = c.object_id JOIN sys.types ty ON ty.user_type_id = c.user_type_id
WHERE t.schema_id = SCHEMA_ID(N'%s') AND t.name LIKE N'ducklake[_]%%' AND t.name NOT LIKE N'ducklake[_]inlined[_]data[_][0-9]%%'
  AND t.name NOT LIKE N'ducklake[_]inlined[_]delete[_][0-9]%%' AND ty.name IN (N'varchar', N'nvarchar'))",
	                               schema_literal, schema_literal);
	auto &transaction = DuckLakeTransaction::Get(context, ducklake_catalog);
	auto query =
	    StringUtil::Format("SELECT * FROM mssql_scan_unsafe(%s, %s, columns := {'kind': 'VARCHAR', 'name': "
	                       "'VARCHAR', 'value': 'VARCHAR'}) ORDER BY kind DESC, name",
	                       SQLString::ToString(ducklake_catalog.MetadataDatabaseName()), SQLString::ToString(tsql));
	auto result = transaction.GetConnection().Query(query);
	if (result->HasError()) {
		result->GetErrorObject().Throw("mssql_ducklake_catalog_info: ");
	}
	auto bind = make_uniq<MetadataBindData>();
	while (auto chunk = result->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			auto kind = chunk->GetValue(0, row).ToString();
			auto name = chunk->GetValue(1, row).ToString();
			auto value = chunk->GetValue(2, row);
			if (kind == "property" && name == "mssql_ducklake_limits" && !value.IsNull()) {
				// the recorded limits one key a row, the way META_LIMITS gives them
				auto lengths = CatalogLengths::Parse(value.ToString());
				for (auto &entry : LENGTH_KEYS) {
					auto length = lengths.*entry.field;
					if (length == CatalogLengths::NOT_GIVEN) {
						continue;
					}
					bind->rows.push_back({Value("limit"), Value(entry.key),
					                      Value(length == CatalogLengths::MAX ? string("max") : to_string(length))});
				}
				continue;
			}
			bind->rows.push_back({Value(kind), Value(name), value});
		}
	}
	// what this DuckDB keeps in memory for the catalog (specs/026 D9)
	auto &instance = DatabaseInstance::GetDatabase(context);
	auto &cache = instance.GetObjectCache();
	auto oid = ducklake_catalog.GetAttached().oid;
	auto mirror = CatalogMirrorUsage(cache, oid);
	auto stats = GlobalStatsUsage(cache, oid);
	auto gates = CatalogGates(cache, oid);
	auto add = [&](const char *name, idx_t value) {
		bind->rows.push_back({Value("cache"), Value(name), Value(to_string(value))});
	};
	add("attached_catalogs", RegisteredCatalogCount(instance));
	add("catalog_mirror_bytes", mirror.bytes);
	add("catalog_mirror_drops", gates ? gates->mirror_retry.Drops() : 0);
	add("catalog_mirror_rows", mirror.entries);
	add("global_stats_bytes", stats.bytes);
	add("global_stats_drops", gates ? gates->stats_retry.Drops() : 0);
	add("global_stats_tables", stats.entries);
	return std::move(bind);
}

class CatalogInfoFunction : public DuckLakeBaseMetadataFunction {
public:
	CatalogInfoFunction() : DuckLakeBaseMetadataFunction("mssql_ducklake_catalog_info", CatalogInfoBind) {
	}
};

} // namespace

void RegisterCatalogInfoFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(CatalogInfoFunction());
}

} // namespace duckdb
