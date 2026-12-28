// specs/026 D1: the loadable extension, loaded as a user loads it, allocates through its host's allocator. This binary
// is the host: DuckDB linked in without the extension, and an allocator of its own that notes who called it. A block
// asked for by code inside the extension's file came through the extension's copy of Allocator, which knows the host's
// only once the entry point has called UseHostAllocator. No SQL Server. After the mssql extension's test of the same
// name (its spec 102 D1). Linux and macOS: Windows has no dladdr.
//
//   make test-allocator
#include "duckdb.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/main/extension/external_extension_provider.hpp"

#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

using namespace duckdb;

#define CHECK(x)                                                                                                       \
	do {                                                                                                               \
		if (!(x)) {                                                                                                    \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                               \
			return 1;                                                                                                  \
		}                                                                                                              \
	} while (0)

static const char *CORE_FUNCTIONS = "build/release/extension/core_functions/core_functions.duckdb_extension";
static const char *PARQUET = "build/release/extension/parquet/parquet.duckdb_extension";
static const char *MSSQL = "build/release/extension/mssql/mssql.duckdb_extension";
static const char *MSSQL_DUCKLAKE = "build/release/extension/mssql_ducklake/mssql_ducklake.duckdb_extension";

struct Noting : public PrivateAllocatorData {
	std::mutex lock;
	std::unordered_map<data_ptr_t, idx_t> live;
	idx_t from_extension = 0; // blocks its code asked for
	idx_t foreign_frees = 0;  // frees of a block this allocator never gave out, or of another size
};

static bool InExtension(void *caller) {
	Dl_info info;
	return dladdr(caller, &info) && info.dli_fname &&
	       std::string(info.dli_fname).find("mssql_ducklake.duckdb_extension") != std::string::npos;
}

static void Note(Noting &notes, data_ptr_t pointer, idx_t size, void *caller) {
	std::lock_guard<std::mutex> guard(notes.lock);
	notes.live[pointer] = size;
	notes.from_extension += InExtension(caller) ? 1 : 0;
}

static bool Forget(Noting &notes, data_ptr_t pointer, idx_t size) {
	std::lock_guard<std::mutex> guard(notes.lock);
	auto entry = notes.live.find(pointer);
	if (entry == notes.live.end() || entry->second != size) {
		notes.foreign_frees++;
		return false;
	}
	notes.live.erase(entry);
	return true;
}

static data_ptr_t NotingAllocate(PrivateAllocatorData *data, idx_t size) {
	auto pointer = static_cast<data_ptr_t>(malloc(size));
	Note(*static_cast<Noting *>(data), pointer, size, __builtin_return_address(0));
	return pointer;
}
static void NotingFree(PrivateAllocatorData *data, data_ptr_t pointer, idx_t size) {
	if (Forget(*static_cast<Noting *>(data), pointer, size)) {
		free(pointer);
	}
}
static data_ptr_t NotingReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto &notes = *static_cast<Noting *>(data);
	if (!Forget(notes, pointer, old_size)) {
		return nullptr;
	}
	auto grown = static_cast<data_ptr_t>(realloc(pointer, size));
	Note(notes, grown, size, __builtin_return_address(0));
	return grown;
}

// What DuckDB's loadable_extensions library does on POSIX; the test does not link it.
class Provider : public ExternalExtensionProvider {
public:
	string GetName() const override {
		return "test";
	}
	bool SupportsExternalExtensions() const override {
		return true;
	}
	void *OpenLibrary(const string &filename, const string &) override {
		auto library = dlopen(filename.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (!library) {
			throw IOException("%s", GetLibraryError());
		}
		return library;
	}
	void *TryLoadFunction(void *library, const string &name) override {
		return dlsym(library, name.c_str());
	}
	string GetLibraryError() override {
		auto error = dlerror();
		return error ? error : "";
	}
};

static bool Runs(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		fprintf(stderr, "%s\n", result->GetError().c_str());
		return false;
	}
	return true;
}

int main(int argc, char **argv) {
	if (argc != 2) {
		fprintf(stderr, "usage: %s <an empty directory>\n", argv[0]);
		return 1;
	}
	const std::string dir = argv[1];
	auto data = make_uniq<Noting>();
	auto &notes = *data;
	// Kept to the end: the extension keeps it for the life of the process.
	auto host = make_shared_ptr<Allocator>(NotingAllocate, NotingFree, NotingReallocate, std::move(data));
	// Before the database is opened: it takes its default allocator from here.
	Allocator::DefaultAllocatorReference() = host;
	{
		DBConfig config;
		config.SetOptionByName("allow_unsigned_extensions", Value::BOOLEAN(true));
		DuckDB db(nullptr, &config);
		db.instance->config.SetExternalExtensionProvider(make_shared_ptr<Provider>());
		Connection con(db);

		CHECK(con.Query("SELECT mssql_ducklake_version()")->HasError());
		CHECK(Runs(con, "LOAD '" + std::string(CORE_FUNCTIONS) + "'")); // DuckLake's own queries use them
		CHECK(Runs(con, "LOAD '" + std::string(PARQUET) + "'"));        // and its scans bind parquet's
		CHECK(Runs(con, "LOAD '" + std::string(MSSQL) + "'"));
		CHECK(notes.from_extension == 0);
		CHECK(Runs(con, "LOAD '" + std::string(MSSQL_DUCKLAKE) + "'"));
		// the embedded DuckLake on a local lake: inlined rows
		const auto before = notes.from_extension;
		CHECK(Runs(con, "ATTACH 'ducklake:" + dir + "/meta.db' AS lake (DATA_PATH '" + dir + "/data')"));
		CHECK(Runs(con, "CREATE TABLE lake.t(i INTEGER, v VARCHAR)"));
		CHECK(Runs(con, "SELECT * FROM lake.t"));
		CHECK(Runs(con, "SELECT * FROM ducklake_snapshots('lake')"));
		printf("%llu blocks asked for by the extension\n",
		       static_cast<unsigned long long>(notes.from_extension - before));
		CHECK(notes.from_extension > before);
	}
	CHECK(notes.foreign_frees == 0);
	printf("ok\n");
	return 0;
}
