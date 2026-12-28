#include "mssql_load_gate.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

LoadGate::Entry LoadGate::Enter(ClientContext &context, Clock::time_point deadline) {
	// a wait cannot be woken by an interrupt, so it looks up this often
	constexpr auto INTERRUPT_INTERVAL = std::chrono::milliseconds(50);

	std::unique_lock<std::mutex> guard(lock);
	if (!loading) {
		loading = true;
		return Entry::TURN;
	}
	const auto seen = loads;
	while (loads == seen) {
		if (Clock::now() >= deadline) {
			return Entry::GAVE_UP;
		}
		ended.wait_for(guard, INTERRUPT_INTERVAL);
		context.BlockingInterruptCheck();
	}
	return Entry::LOADED;
}

void LoadGate::Leave() {
	{
		std::lock_guard<std::mutex> guard(lock);
		loading = false;
		loads++;
	}
	ended.notify_all();
}

bool IsOutOfMemory(const std::exception &error) {
	return ErrorData(error).Type() == ExceptionType::OUT_OF_MEMORY;
}

void CacheRetry::Pause() {
	present = false;
	served = 0;
	drops++;
	skip = next_pause;
	next_pause = MinValue(LONGEST_PAUSE, next_pause * 2);
}

bool CacheRetry::MayUse(bool loaded) {
	std::lock_guard<std::mutex> guard(lock);
	if (loaded) {
		return true;
	}
	if (present) {
		Pause();
	}
	if (skip > 0) {
		skip--;
		return false;
	}
	return true;
}

void CacheRetry::Loaded() {
	std::lock_guard<std::mutex> guard(lock);
	present = true;
}

void CacheRetry::Served() {
	std::lock_guard<std::mutex> guard(lock);
	if (++served >= LONGEST_PAUSE) {
		next_pause = FIRST_PAUSE;
	}
}

void CacheRetry::Refused() {
	std::lock_guard<std::mutex> guard(lock);
	Pause();
}

idx_t CacheRetry::Drops() {
	std::lock_guard<std::mutex> guard(lock);
	return drops;
}

} // namespace duckdb
