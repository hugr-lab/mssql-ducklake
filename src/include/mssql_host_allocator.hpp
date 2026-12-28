#pragma once

#include "duckdb/main/config.hpp"

namespace duckdb {

//! One allocator in the process (specs/026 D1). A loadable extension links DuckDB statically, so its
//! Allocator::DefaultAllocator() is a copy of the host's - on Linux a second jemalloc - and the whole embedded
//! DuckLake allocates through it. This points the copy at the allocator the host's database was opened with. Once a
//! process, and the first thing the loadable's entry point does.
void UseHostAllocator(DBConfig &config);

} // namespace duckdb
