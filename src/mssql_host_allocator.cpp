#include "mssql_host_allocator.hpp"

#include "duckdb/common/allocator.hpp"

#include <mutex>

namespace duckdb {

void UseHostAllocator(DBConfig &config) {
	static std::once_flag once;
	std::call_once(once, [&config] {
		auto &own = Allocator::DefaultAllocatorReference();
		if (!config.default_allocator || config.default_allocator.get() == own.get()) {
			return; // the same one already: a platform whose loader shares DuckDB's symbols
		}
		// Both are kept for the life of the process: what the former gave out until now is freed through it, and a
		// static of this image may free through the host's after the host's own statics are gone.
		static auto *kept = new pair<shared_ptr<Allocator>, shared_ptr<Allocator>>(own, config.default_allocator);
		own = kept->second;
	});
}

} // namespace duckdb
