// specs/026 D10: of the connections that ask for a catalog at once, one reads it from the server. Needs the test SQL
// Server: many connections of one DuckDB, a lock held on the server and a query interrupted while it waits are out of
// sqllogictest's reach. The number of loads is read from mssql_ducklake_trace. And D6: a mirror that is refused its
// memory fails no query. That is here because the suite checks every load against DuckLake's own, which needs more
// memory than the mirror.
//
//   make test-one-load
#include "duckdb.hpp"
#include "duckdb/main/extension/external_extension_provider.hpp"

#include <dlfcn.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace duckdb;

#define CHECK(x)                                                                                                       \
	do {                                                                                                               \
		if (!(x)) {                                                                                                    \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                               \
			std::_Exit(1); /* threads may be waiting on a lock this test holds */                                      \
		}                                                                                                              \
	} while (0)

static constexpr int CONNECTIONS = 16;
static constexpr int TABLES = 60;
static const char *const SCHEMA = "one_load";
static const char *const CATALOG_LOAD = "/* catalog history */";
static const char *const STATS_LOAD = "ISNULL(MAX(snapshot_id), 0)";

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

static std::string dsn;

//! The connection string never reaches the output.
static std::string Clean(std::string text) {
	for (auto at = text.find(dsn); at != std::string::npos; at = text.find(dsn)) {
		text.replace(at, dsn.size(), "<dsn>");
	}
	return text;
}

static bool Runs(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		fprintf(stderr, "%s\n", Clean(result->GetError()).c_str());
		return false;
	}
	return true;
}

static bool Attach(Connection &con, const std::string &name, const std::string &dir) {
	return Runs(con, "ATTACH 'ducklake:mssql:" + dsn + "' AS " + name + " (DATA_PATH '" + dir +
	                     "/data', METADATA_SCHEMA '" + SCHEMA + "')");
}

static int CountInTrace(const std::string &path, const std::string &text) {
	std::ifstream file(path);
	int count = 0;
	for (std::string line; std::getline(file, line);) {
		count += line.find(text) != std::string::npos ? 1 : 0;
	}
	return count;
}

static bool WaitFor(const std::function<bool()> &done) {
	for (int i = 0; i < 100; i++) {
		if (done()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	return false;
}

struct Outcome {
	std::atomic<int> finished {0};
	std::atomic<int> failed {0};
	std::atomic<int> wrong {0};
};

//! Every connection reads the same table at once.
static void AllAsk(std::vector<std::unique_ptr<Connection>> &cons, const std::string &lake, Outcome &outcome) {
	std::atomic<bool> go(false);
	std::vector<std::thread> threads;
	for (auto &con : cons) {
		threads.emplace_back([&] {
			while (!go) {
				std::this_thread::yield();
			}
			auto result = con->Query("SELECT count(*) FROM " + lake + ".t0");
			if (result->HasError()) {
				outcome.failed++;
			} else if (result->Fetch()->GetValue(0, 0).ToString() != "5") {
				outcome.wrong++;
			}
			outcome.finished++;
		});
	}
	go = true;
	for (auto &thread : threads) {
		thread.join();
	}
}

int main(int argc, char **argv) {
	auto env = getenv("MSSQL_DUCKLAKE_TEST_DSN");
	if (argc != 2 || !env) {
		fprintf(stderr, "usage: MSSQL_DUCKLAKE_TEST_DSN=... %s <an empty directory>\n", argv[0]);
		return 1;
	}
	dsn = env;
	const std::string dir = argv[1];

	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", Value::BOOLEAN(true));
	DuckDB db(nullptr, &config);
	db.instance->config.SetExternalExtensionProvider(make_shared_ptr<Provider>());
	Connection con(db);
	for (std::string name : {"core_functions", "parquet", "mssql", "mssql_ducklake"}) {
		CHECK(Runs(con, "LOAD 'build/release/extension/" + name + "/" + name + ".duckdb_extension'"));
	}

	// a lake of its own schema, made anew
	CHECK(Runs(con, "ATTACH '" + dsn + "' AS srv (TYPE mssql)"));
	const std::string schema = SCHEMA;
	CHECK(Runs(con, "SELECT mssql_exec('srv', '"
	                "DECLARE @sql NVARCHAR(MAX) = N''''; "
	                "SELECT @sql += N''DROP TABLE '' + QUOTENAME(s.name) + N''.'' + QUOTENAME(t.name) + N'';'' "
	                "FROM sys.tables t JOIN sys.schemas s ON s.schema_id = t.schema_id WHERE s.name = ''" +
	                    schema + "''; EXEC sp_executesql @sql; IF SCHEMA_ID(''" + schema +
	                    "'') IS NULL EXEC(''CREATE SCHEMA " + schema + "'')')"));
	CHECK(Attach(con, "made", dir));
	std::string tables = "BEGIN;";
	for (int i = 0; i < TABLES; i++) {
		tables += "CREATE TABLE made.t" + std::to_string(i) + "(a BIGINT, b VARCHAR, c DOUBLE);";
	}
	CHECK(Runs(con, tables + "COMMIT;"));
	CHECK(Runs(con, "INSERT INTO made.t0 SELECT r, 'v', 0 FROM range(5) x(r)"));

	std::vector<std::unique_ptr<Connection>> cons;
	for (int i = 0; i < CONNECTIONS; i++) {
		cons.push_back(std::unique_ptr<Connection>(new Connection(db)));
	}

	// 1. A freshly attached lake: one load of the catalog, one of the stats.
	{
		const auto trace = dir + "/trace1";
		CHECK(Attach(con, "fresh", dir));
		CHECK(Runs(con, "SELECT mssql_ducklake_trace('fresh', '" + trace + "')"));
		Outcome outcome;
		AllAsk(cons, "fresh", outcome);
		CHECK(Runs(con, "SELECT mssql_ducklake_trace('fresh', '')"));
		const auto loads = CountInTrace(trace, CATALOG_LOAD);
		const auto stats = CountInTrace(trace, STATS_LOAD);
		printf("%d connections: %d catalog loads, %d stats loads\n", CONNECTIONS, loads, stats);
		CHECK(outcome.failed == 0 && outcome.wrong == 0);
		CHECK(loads == 1);
		CHECK(stats <= 1);
	}

	// 2. The loader is blocked on the server. A waiter that is interrupted leaves at once; when the loader is
	// interrupted it alone fails, and another connection loads for the rest.
	{
		const auto trace = dir + "/trace2";
		CHECK(Attach(con, "blocked", dir));
		CHECK(Runs(con, "SELECT mssql_ducklake_trace('blocked', '" + trace + "')"));
		// a schema lock stops every reader, whatever the database's isolation
		Connection blocker(db);
		CHECK(Runs(blocker, "BEGIN"));
		CHECK(
		    Runs(blocker, "SELECT mssql_exec('srv', 'ALTER TABLE " + schema + ".ducklake_column ADD probe INT NULL')"));

		Connection loader(db);
		std::atomic<bool> loader_failed(false), loader_done(false);
		std::thread first([&] {
			loader_failed = loader.Query("SELECT count(*) FROM blocked.t0")->HasError();
			loader_done = true;
		});
		std::this_thread::sleep_for(std::chrono::seconds(2));
		CHECK(!loader_done);
		Outcome outcome;
		std::thread rest([&] { AllAsk(cons, "blocked", outcome); });
		std::this_thread::sleep_for(std::chrono::seconds(1));
		CHECK(outcome.finished == 0);
		cons[0]->Interrupt();
		CHECK(WaitFor([&] { return outcome.finished == 1; }));
		loader.Interrupt();
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		CHECK(Runs(blocker, "ROLLBACK"));
		first.join();
		rest.join();
		CHECK(Runs(con, "SELECT mssql_ducklake_trace('blocked', '')"));
		const auto loads = CountInTrace(trace, CATALOG_LOAD);
		printf("blocked: the loader %s, %d of %d others failed, %d catalog loads\n",
		       loader_failed ? "was interrupted" : "finished", outcome.failed.load(), CONNECTIONS, loads);
		CHECK(outcome.failed == 1 && outcome.wrong == 0);
		CHECK(loads <= 2);
	}

	// 3. A history larger than the memory limit, of versions long ended: the mirror would hold them all, a load at one
	// snapshot reads none. Every query is answered, and the history is not read again on every use.
	{
		const auto trace = dir + "/trace3";
		// before the limit: DuckLake's commit of a new table reads the whole history itself
		for (int i = 0; i < 8; i++) {
			CHECK(Runs(con, "CREATE TABLE made.more" + std::to_string(i) + "(a BIGINT)"));
		}
		CHECK(Runs(con, "SELECT mssql_exec('srv', 'INSERT INTO " + schema +
		                    ".ducklake_tag (object_id, begin_snapshot, end_snapshot, [key], [value]) "
		                    "SELECT table_id, begin_snapshot, begin_snapshot + 1, CONCAT(''long'', n), "
		                    "REPLICATE(''x'', 900) FROM " +
		                    schema +
		                    ".ducklake_table CROSS JOIN (SELECT TOP 400 object_id AS n FROM sys.all_objects "
		                    "ORDER BY object_id) numbers')"));
		CHECK(Runs(con, "DETACH made"));
		CHECK(Runs(con, "DETACH fresh"));
		CHECK(Runs(con, "DETACH blocked"));
		CHECK(Runs(con, "SET temp_directory = '" + dir + "/spill'"));
		CHECK(Runs(con, "SET memory_limit = '12MB'"));
		CHECK(Attach(con, "refused", dir));
		CHECK(Runs(con, "SELECT mssql_ducklake_trace('refused', '" + trace + "')"));
		Outcome outcome;
		AllAsk(cons, "refused", outcome);
		// every schema version is one more load
		for (int i = 0; i < 8; i++) {
			CHECK(Runs(con, "SELECT count(*) FROM refused.t0 AT (VERSION => " + std::to_string(3 + i) + ")"));
		}
		CHECK(Runs(con, "INSERT INTO refused.t1 SELECT r, 'v', 0 FROM range(3) x(r)"));
		auto rows = con.Query("SELECT count(*) FROM refused.t1");
		CHECK(!rows->HasError() && rows->Fetch()->GetValue(0, 0).ToString() == "3");
		auto drops = con.Query("SELECT value::BIGINT FROM mssql_ducklake_catalog_info('refused') "
		                       "WHERE name = 'catalog_mirror_drops'");
		CHECK(!drops->HasError());
		const auto refusals = drops->Fetch()->GetValue(0, 0).GetValue<int64_t>();
		CHECK(Runs(con, "SELECT mssql_ducklake_trace('refused', '')"));
		const auto loads = CountInTrace(trace, CATALOG_LOAD);
		printf("refused: %d of %d failed, %d catalog loads, %d times refused\n", outcome.failed.load(), CONNECTIONS,
		       loads, static_cast<int>(refusals));
		CHECK(outcome.failed == 0 && outcome.wrong == 0);
		CHECK(refusals >= 1);
		CHECK(loads <= 3);
	}

	// 4. Lifetimes, for a sanitizer to look at: the caches are dropped for the memory, and the lake detached, while
	// other connections read and write through them. A statement may fail for the memory DuckDB itself lacks or for the
	// lake that is gone, for nothing else, and no answer is wrong.
	{
		CHECK(Runs(con, "SET memory_limit = '4GB'"));
		CHECK(Runs(con, "DETACH refused"));
		CHECK(Attach(con, "kept", dir));
		CHECK(Attach(con, "gone", dir));
		std::atomic<bool> stop(false);
		std::atomic<int> answered(0), excused(0), bad(0);
		auto run = [&](Connection &own, const std::string &sql, const char *expected) {
			auto result = own.Query(sql);
			if (result->HasError()) {
				const auto error = Clean(result->GetError());
				// the advice DuckDB ends each of its memory errors with; DuckLake wraps what stands before it
				const bool memory = error.find("Increasing the memory limit") != std::string::npos;
				// what DuckDB says of a catalog that is not there: asked for AT a version, by its name, or by the name
				// of the metadata catalog DuckLake attaches for it, when the lake goes in the middle of the statement
				const bool detached = sql.find("gone.") != std::string::npos &&
				                      (error.find("does not support time travel") != std::string::npos ||
				                       error.find("\"gone") != std::string::npos ||
				                       error.find("\"__ducklake_metadata_gone\" does not exist") != std::string::npos);
				if (memory || detached) {
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
					excused++;
				} else {
					fprintf(stderr, "%s\n", error.c_str());
					bad++;
				}
			} else if (expected && result->Fetch()->GetValue(0, 0).ToString() != expected) {
				fprintf(stderr, "wrong answer: %s\n", sql.c_str());
				bad++;
			} else {
				answered++;
			}
		};
		std::vector<std::thread> threads;
		for (int i = 0; i < 8; i++) {
			threads.emplace_back([&, i] {
				const std::string lake = i % 2 ? "gone" : "kept";
				for (int n = 0; !stop; n++) {
					run(*cons[i],
					    "SELECT count(*) FROM " + lake + ".main.t0 AT (VERSION => " + std::to_string(3 + n % 8) + ")",
					    "5");
				}
			});
		}
		threads.emplace_back([&] {
			while (!stop) {
				run(*cons[8], "INSERT INTO kept.t2 VALUES (1, 'v', 0)", nullptr);
			}
		});
		threads.emplace_back([&] {
			while (!stop) {
				cons[9]->Query(
				    "SET memory_limit = '20KB'"); // fails when a query holds more; what it could free is gone
				cons[9]->Query("SET memory_limit = '4GB'");
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
			}
		});
		for (int i = 0; i < 10; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
			con.Query("DETACH gone");
			// the attach itself may meet the low limit
			CHECK(WaitFor([&] { return Attach(con, "gone", dir); }));
		}
		stop = true;
		for (auto &thread : threads) {
			thread.join();
		}
		printf("lifetimes: %d answered, %d without memory or the lake, %d bad\n", answered.load(), excused.load(),
		       bad.load());
		CHECK(bad == 0);
		CHECK(answered > 0);
	}
	printf("ok\n");
	return 0;
}
