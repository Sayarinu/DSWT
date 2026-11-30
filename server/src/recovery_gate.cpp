#include "recovery_gate.h"

#include "postgres.h"
#include "trade_encoding.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace dswt::server::detail {

namespace {
constexpr std::size_t kMaxRecoveryEntries = 4096;
} // namespace


RecoveryGate::RecoveryGate(RecoveryBarrier provider, std::chrono::milliseconds wait) : provider_(std::move(provider)), wait_(wait) {}

bool RecoveryGate::Covers(Database &database, const std::string &key, std::uint64_t generation) {
  if (!provider_) return false;
  auto row = database.Execute("SELECT (pg_current_wal_flush_lsn() - '0/0'::pg_lsn)::text");
  auto position = Unsigned(PQgetvalue(row.get(), 0, 0));
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto existing = entries_.find(key);
    if (existing != entries_.end() && existing->second.first >= generation) position = existing->second.second;
    else {
      if (existing == entries_.end() && entries_.size() >= kMaxRecoveryEntries) entries_.erase(entries_.begin());
      entries_[key] = {generation, position};
    }
  }
  // Retail has no PROCESSING reply. Give its archive time to cover this
  // committed position without replaying the database mutation.
  constexpr auto kPollInterval = std::chrono::milliseconds(50);
  const auto deadline = std::chrono::steady_clock::now() + wait_;
  while (!provider_(position)) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_until(std::min(deadline, std::chrono::steady_clock::now() + kPollInterval));
  }
  return true;
}

} // namespace dswt::server::detail
