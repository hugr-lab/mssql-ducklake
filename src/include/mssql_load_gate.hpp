#pragma once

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

//! The gates of one ATTACH. They live in the ready marker, which is never evicted: a cache dropped in the middle of a
//! load does not start a second one beside it.
struct CatalogLoadGates {
	LoadGate mirror;
	LoadGate stats;
};

} // namespace duckdb
