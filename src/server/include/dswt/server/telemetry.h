#pragma once

#include "dswt/server/legality_client.h"
#include "dswt/server/wire_layout.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include <grpcpp/server_context.h>

namespace dswt::server {

enum class TelemetryRole { Gateway, Backend, Matcher, Gts };
enum class Operation : unsigned { Invalid, Enroll, Submit, Status, Cancel, Collect, Acknowledge, Reconcile, Friend, Match, Legality, GtsInfo, GtsProfile, GtsPost, GtsPostFinish, GtsSearch, GtsResult, GtsGet, GtsDelete, GtsReturn, GtsExchange, GtsExchangeFinish, GtsChallenge, GtsValidate, Count };

inline constexpr unsigned kTradeGenerations = 2;
inline constexpr unsigned kTradeModes = 2;

struct OfferModeMetrics {
  std::uint64_t queued = 0, pending = 0;
  double oldest_queue_seconds = 0, oldest_delivery_seconds = 0;
};

struct LedgerMetrics {
  bool up = false;
  std::uint64_t queued = 0, pending = 0, matched = 0, completed = 0, acknowledged = 0, unknown_queue_ages = 0, unknown_delivery_ages = 0;
  double oldest_queue_seconds = 0, oldest_delivery_seconds = 0;
  bool mode_metrics_up = false;
  std::array<std::array<OfferModeMetrics, kTradeModes>, kTradeGenerations> modes{};
  // Queued offers the matcher could pair now, and how long the oldest such pair
  // has existed (the age of its newer offer); NaN when an age is unknown.
  bool matchable_up = false;
  std::uint64_t matchable_offers = 0;
  double oldest_matchable_pair_seconds = 0;
};

struct LogQueue;

// Only fixed operation/result labels and explicit bounded IDs enter telemetry.
// Ownership evidence remains in PostgreSQL, never in this process's counters/logs.
class Telemetry {
public:
  Telemetry();
  ~Telemetry();
  Telemetry(const Telemetry &) = delete;
  Telemetry &operator=(const Telemetry &) = delete;
  static Telemetry &Global();
  void Initialize(TelemetryRole role);
  void Record(Operation, unsigned result, std::chrono::microseconds elapsed,
              std::string_view request_id = {}, std::string_view operation_id = {}, std::string_view trade_id = {}) noexcept;
  void GtsDepositPublished() noexcept { gts_deposits_.fetch_add(1, std::memory_order_relaxed); }
  void Replay() noexcept { replays_.fetch_add(1, std::memory_order_relaxed); }
  void Refused() noexcept { refused_.fetch_add(1, std::memory_order_relaxed); }
  void SubmissionRefused(bool gen5, bool allow_custom) noexcept {
    submit_refusals_[gen5][allow_custom].fetch_add(1, std::memory_order_relaxed);
  }
  void ValidatorQueued(LegalitySource source) noexcept;
  void ValidatorDequeued(LegalitySource source, std::chrono::microseconds wait) noexcept;
  void ValidatorRejected(LegalitySource source) noexcept;
  void SetLedger(LedgerMetrics);
  // Tests only: replace stderr as the log destination, and wait until queued lines are written.
  void SetLogSinkForTesting(std::function<bool(std::string_view)> sink);
  void FlushLogsForTesting();
  std::string Render() const;
  static std::string LogLine(Operation, unsigned result, std::uint64_t elapsed_us,
                             std::string_view request_id, std::string_view operation_id, std::string_view trade_id,
                             TelemetryRole role = TelemetryRole::Backend);

private:
  static constexpr unsigned kOperations = static_cast<unsigned>(Operation::Count), kResults = 12, kBuckets = 10;
  std::array<std::array<std::atomic<std::uint64_t>, kResults>, kOperations> requests_{};
  std::array<std::array<std::atomic<std::uint64_t>, kBuckets + 1>, kOperations> latency_{};
  std::array<std::atomic<std::uint64_t>, kOperations> elapsed_us_{};
  std::atomic<std::uint64_t> gts_deposits_{0}, replays_{0}, dropped_logs_{0}, refused_{0};
  std::array<std::array<std::atomic<std::uint64_t>, kTradeModes>, kTradeGenerations> submit_refusals_{};
  struct ValidatorQueueMetrics {
    std::atomic<unsigned> depth{0};
    std::atomic<std::uint64_t> wait_us{0}, waits{0}, rejected{0};
  };
  std::array<ValidatorQueueMetrics, static_cast<unsigned>(LegalitySource::Count)> validator_queues_{};
  std::atomic<bool> logs_{false};
  TelemetryRole role_ = TelemetryRole::Backend;
  mutable std::mutex ledger_mutex_;
  // Lines go to a bounded queue that one writer thread drains, so requests never wait on output.
  std::shared_ptr<LogQueue> log_queue_;
  LedgerMetrics ledger_;
  double last_ledger_success_ = 0;
};

// The reply object outlives this scope. No protobuf body/credential is formatted.
class RpcTelemetry {
public:
  RpcTelemetry(Operation, grpc::ServerContext *, std::function<unsigned()> result,
               std::string_view operation_id = {}, std::string_view trade_id = {}, std::string_view request_id = {}) noexcept;
  ~RpcTelemetry();
  RpcTelemetry(const RpcTelemetry &) = delete;
  RpcTelemetry &operator=(const RpcTelemetry &) = delete;
  void Trade(std::string_view id) noexcept { try { if (id.size() == wire::kIdSize) trade_id_.assign(id); } catch (...) {} }
private:
  Operation operation_;
  std::function<unsigned()> result_;
  std::chrono::steady_clock::time_point begin_ = std::chrono::steady_clock::now();
  std::string request_id_, operation_id_, trade_id_;
};

} // namespace dswt::server
