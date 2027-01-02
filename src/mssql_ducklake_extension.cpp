#define DUCKDB_EXTENSION_MAIN

#include "mssql_ducklake_extension.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/settings.hpp"
#include "mssql_catalog_lengths.hpp"
#include "mssql_host_allocator.hpp"
#include "mssql_trace.hpp"
#include "mssql_metadata_manager.hpp"
#include "storage/ducklake_metadata_manager.hpp"

#include <mutex>

#ifdef _WIN32
#include "duckdb/common/windows.hpp"
#include "duckdb/common/windows_util.hpp"
#else
#include <dlfcn.h>
#endif

// DuckLake on SQL Server, batteries included (specs/002): this extension COMPILES DUCKLAKE IN -
// the whole untouched pinned source - and adds the mssql metadata manager beside the built-in
// postgres/sqlite ones. One image means the manager registry is ours by construction; the price is
// mutual exclusion with a stock ducklake, whose registry lives behind hidden symbols in its own
// image and whose surface (functions, the `ducklake` ATTACH prefix) would collide with the copy in
// here. Load order matters: load this extension BEFORE the first `ATTACH 'ducklake:...'`, or
// duckdb's autoloading resolves the prefix to stock ducklake first.

// ducklake's own entry point, compiled into this image (ducklake/src/ducklake_extension.cpp)
extern "C" void ducklake_duckdb_cpp_init(duckdb::ExtensionLoader &loader);

namespace duckdb {
namespace {

//! The release version, the way mssql_version() answers for the mssql extension: the constant
//! CMakeLists.txt carries and the release commit bumps. DuckDB's own extension_version (the git hash
//! of the build) stays what Version() returns, for duckdb_extensions().
void MssqlDucklakeVersionFun(DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef MSSQL_DUCKLAKE_VERSION
	result.Reference(Value(MSSQL_DUCKLAKE_VERSION), count_t(args.size()));
#else
	result.Reference(Value(MssqlDucklakeExtension().Version()), count_t(args.size()));
#endif
}

//! The file this image was loaded from; empty when the platform does not say
string OwnImagePath() {
#ifdef _WIN32
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        reinterpret_cast<LPCWSTR>(&OwnImagePath), &module)) {
		return string();
	}
	wchar_t buffer[4096];
	auto length = GetModuleFileNameW(module, buffer, 4096);
	if (length == 0 || length >= 4096) {
		return string();
	}
	return WindowsUtil::UnicodeToUTF8(buffer);
#else
	Dl_info info;
	if (!dladdr(reinterpret_cast<void *>(&OwnImagePath), &info) || !info.dli_fname) {
		return string();
	}
	return info.dli_fname;
#endif
}

//! The user-added extension repository this extension was installed from, empty for any other install.
//! DuckDB keeps those extensions at .../repositories/<name>/<extension>.duckdb_extension, and does not
//! tell an extension being loaded which repository its LOAD named.
string OwnRepository() {
	auto parts = StringUtil::Split(StringUtil::Replace(OwnImagePath(), "\\", "/"), '/');
	if (parts.size() < 3 || parts[parts.size() - 3] != "repositories") {
		return string();
	}
	return parts[parts.size() - 2];
}

//! Bring in the mssql extension the way the user would: LOAD mssql, FROM the user-added repository when this
//! extension came from one. DuckDB's autoload does neither: it trusts core extensions only, so it refuses the
//! community build, and it never looks into a user-added repository. No other repository is tried, so no other
//! key becomes trusted. The autoload is left for a custom repository it can install from.
bool TryLoadMssql(DatabaseInstance &db) {
	if (Settings::Get<AutoloadKnownExtensionsSetting>(db)) {
		try {
			ExtensionLoadOptions options("mssql");
			options.repository = OwnRepository();
			ExtensionHelper::LoadExternalExtension(db, FileSystem::GetFileSystem(db), options);
			return true;
		} catch (std::exception &) { // NOLINT: not installed; the caller's error names the fix
		}
	}
	return ExtensionHelper::TryAutoLoadExtension(db, "mssql");
}

void LoadInternal(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();

	// the embedded copy cannot coexist with a loaded stock ducklake: same function names, same
	// ATTACH prefix, and each image reads its own manager registry
	if (db.ExtensionIsLoaded("ducklake")) {
		throw InvalidInputException(
		    "mssql_ducklake embeds ducklake and cannot be loaded together with the ducklake extension. "
		    "Use one of the two: LOAD mssql_ducklake (DuckLake incl. SQL Server catalogs) or LOAD ducklake "
		    "(stock, no SQL Server catalog support).");
	}

	// the manager's generated SQL runs through mssql_exec/mssql_scan, so the other half of the pair
	// must be around before the first ducklake:mssql attach - fail here, with the fix, not there
	if (!db.ExtensionIsLoaded("mssql") && !TryLoadMssql(db)) {
		auto repository = OwnRepository();
		auto from = repository.empty() ? string("community") : repository;
		throw MissingExtensionException(
		    "mssql_ducklake needs the mssql extension (the metadata manager's SQL runs through "
		    "mssql_exec/mssql_scan). Run: INSTALL mssql FROM %s; LOAD mssql%s; and then LOAD mssql_ducklake%s;",
		    from, repository.empty() ? "" : " FROM " + repository, repository.empty() ? "" : " FROM " + repository);
	}

	// the full ducklake surface: the `ducklake` ATTACH prefix, ducklake_* functions, secret type,
	// settings - registered by ducklake's own init, same image
	ducklake_duckdb_cpp_init(loader);
	// META_LIMITS - the lengths of a catalog's string columns (specs/018) - is this extension's, not
	// DuckLake's: read and taken out on the way into DuckLake's ATTACH
	WatchDuckLakeAttach(DBConfig::GetConfig(db));

	// the registry is process-global while Load runs per database instance; a second Register of
	// the same key throws by design
	static std::once_flag register_once;
	std::call_once(register_once, [] { DuckLakeMetadataManager::Register("mssql", MSSQLMetadataManager::Create); });

	loader.SetDescription("DuckLake with SQL Server metadata catalog support (embeds ducklake)");
	// The database-wide things the manager does to a catalog's database, and so the ones with an
	// opt-out (specs/012, 017). Read when the catalog is shaped - at its creation, or at the first attach
	// with a build whose shape version is newer - not on every attach.
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(
	    "mssql_ducklake_forced_parameterization",
	    "Set PARAMETERIZATION FORCED on a DuckLake catalog's SQL Server database when the catalog "
	    "is shaped; one plan per query shape instead of one per literal",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);
	config.AddExtensionOption(
	    "mssql_ducklake_async_statistics",
	    "Set AUTO_UPDATE_STATISTICS_ASYNC ON on a DuckLake catalog's SQL Server database when the "
	    "catalog is shaped; a query that finds stale statistics no longer waits for their update",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);
	RegisterCatalogInfoFunction(loader);
	RegisterTraceFunctions(loader);
	loader.RegisterFunction(
	    ScalarFunction("mssql_ducklake_version", {}, LogicalType::VARCHAR, MssqlDucklakeVersionFun));
}

} // namespace

void MssqlDucklakeExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}
std::string MssqlDucklakeExtension::Name() {
	return "mssql_ducklake";
}

std::string MssqlDucklakeExtension::Version() const {
#ifdef EXT_VERSION_MSSQL_DUCKLAKE
	return EXT_VERSION_MSSQL_DUCKLAKE;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(mssql_ducklake, loader) {
	// here and not in LoadInternal: a build with the extension linked in has the process's allocator already
	duckdb::UseHostAllocator(duckdb::DBConfig::GetConfig(loader.GetDatabaseInstance()));
	duckdb::LoadInternal(loader);
}
}
