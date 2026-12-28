#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_ptr.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace duckdb {
class ClientContext;

//! One load at a time (specs/026 D10): of the connections that find a cache behind, one reads the server and the
//! others wait for it, then look at the cache again. Nothing but the turn is shared: a load that failed says nothing
//! about the others, one of them takes the next turn.
class LoadGate {
public:
	using Clock = std::chrono::steady_clock;

	enum class Entry : uint8_t {
		//! the turn is the caller's, until Leave
		TURN,
		//! somebody's load ended: look at the cache again
		LOADED,
		//! waited until the deadline: read without the cache
		GAVE_UP
	};

	//! Throws when the waiting query is interrupted. The deadline only guards against a cycle nobody foresaw.
	Entry Enter(ClientContext &context, Clock::time_point deadline);
	void Leave();

	static Clock::time_point Deadline() {
		return Clock::now() + std::chrono::seconds(30);
	}

private:
	std::mutex lock;
	std::condition_variable ended;
	bool loading = false;
	//! loads ended so far: what a waiter waits to see move, since the next load may begin before it wakes
	idx_t loads = 0;
};

//! The turn, given back on every way out.
class LoadTurn {
public:
	LoadTurn() = default;
	~LoadTurn() {
		End();
	}
	LoadTurn(const LoadTurn &) = delete;
	LoadTurn &operator=(const LoadTurn &) = delete;

	void Take(LoadGate &gate_p) {
		gate = &gate_p;
	}
	void End() {
		if (gate) {
			gate->Leave();
			gate = nullptr;
		}
	}
	explicit operator bool() const {
		return gate;
	}

private:
	optional_ptr<LoadGate> gate;
};

//! Whether the pool refused memory. Asked of the error's type and not by catching OutOfMemoryException: DuckDB throws
//! it from its own binary, whose class of that name is not this one's where the loader keeps the two apart (macOS).
bool IsOutOfMemory(const std::exception &error);

//! When to fill a cache again that DuckDB refused memory or dropped for it (specs/026 D6). Without a pause it would be
//! read whole, dropped and read again on every use, just when memory is short: the next 16 uses do without it, twice
//! as many each time it happens again up to 256, and 16 again once a cache has served 256.
class CacheRetry {
public:
	//! Whether this use goes through the cache. `loaded` says the cache is there now; one that was and is not was
	//! dropped.
	bool MayUse(bool loaded);
	void Loaded();
	void Served();
	void Refused();
	//! How often the cache was refused or dropped
	idx_t Drops();

private:
	static constexpr idx_t FIRST_PAUSE = 16;
	static constexpr idx_t LONGEST_PAUSE = 256;
	void Pause();

	std::mutex lock;
	bool present = false;
	idx_t skip = 0;
	idx_t next_pause = FIRST_PAUSE;
	idx_t served = 0;
	idx_t drops = 0;
};

//! What one ATTACH knows of its caches besides their content. It lives in the ready marker, which is never evicted: a
//! cache dropped in the middle of a load does not start a second one beside it.
struct CatalogLoadGates {
	LoadGate mirror;
	LoadGate stats;
	CacheRetry mirror_retry;
	CacheRetry stats_retry;
	//! the catalog grew past the row budget: this attach loads at each snapshot instead (specs/020 phase A)
	atomic<bool> mirror_over_budget {false};
};

} // namespace duckdb
