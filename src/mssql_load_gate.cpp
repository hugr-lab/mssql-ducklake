#include "mssql_load_gate.hpp"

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

} // namespace duckdb
