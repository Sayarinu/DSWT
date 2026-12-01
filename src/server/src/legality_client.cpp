#include "dswt/server/wire_layout.h"
#include "dswt/server/legality_client.h"
#include "dswt/server/telemetry.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string_view>

#include <grpcpp/grpcpp.h>
#include <openssl/evp.h>

#include "trade.grpc.pb.h"

namespace dswt::server {
namespace {
constexpr std::size_t kMaximumPolicyLength = 64;
constexpr int kMaximumReplyBytes = 1024;
constexpr int kMaximumRequestBytes = 256;
constexpr int kMaximumReasons = 8;
constexpr unsigned kWonderTradeQueueLimit = 16;
constexpr unsigned kGtsQueueLimit = 2;
constexpr unsigned kFriendTradeQueueLimit = 2;
constexpr unsigned kQueueLimits[] = {kWonderTradeQueueLimit, kGtsQueueLimit, kFriendTradeQueueLimit};
static_assert(std::size(kQueueLimits) == static_cast<unsigned>(LegalitySource::Count));
using Clock = std::chrono::steady_clock;
// Match AnalysisBudget and CleanupBudget in src/validator/WorkerRunner.cs.
constexpr auto kMinimumDispatchBudget = std::chrono::seconds(1);
constexpr auto kValidatorCleanupBudget = std::chrono::seconds(1);

bool KnownReason(std::string_view reason) {
  constexpr std::string_view reasons[] = {
      "EGG_NOT_ALLOWED", "ILLEGAL_DATA", "ILLEGAL_ENCOUNTER", "ILLEGAL_MOVES",
      "ILLEGAL_RNG", "INAPPROPRIATE_NAME", "INCOMPATIBLE_FORM", "INCOMPATIBLE_GAME", "INVALID_SPECIES", "INVALID_STRUCTURE",
      "MAIL_NOT_ALLOWED"};
  return std::find(std::begin(reasons), std::end(reasons), reason) != std::end(reasons);
}
} // namespace

int RefusalFor(const std::vector<std::string> &reasons) {
  const auto has = [&](auto match) { return std::any_of(reasons.begin(), reasons.end(), match); };
  const auto starts = [](std::string_view prefix) {
    return [prefix](const std::string &reason) { return std::string_view(reason).substr(0, prefix.size()) == prefix; };
  };
  const auto is = [](std::string_view name) { return [name](const std::string &reason) { return reason == name; }; };
  if (has(is("EGG_NOT_ALLOWED"))) return v1::REFUSAL_EGG;
  if (has(is("MAIL_NOT_ALLOWED"))) return v1::REFUSAL_MAIL;
  if (has(starts("INCOMPATIBLE_"))) return v1::REFUSAL_INCOMPATIBLE;
  if (has(starts("ILLEGAL_")) || has(starts("INVALID_"))) return v1::REFUSAL_ILLEGAL;
  if (has(is(kInappropriateName))) return v1::REFUSAL_NAME;
  return v1::REFUSAL_UNSPECIFIED;
}

struct LegalityClient::Impl {
  std::unique_ptr<v1::PokemonLegality::Stub> stub;
  std::string policy;
  std::chrono::milliseconds timeout;
  unsigned workers = kDefaultValidatorWorkers;
  std::mutex mutex;
  std::condition_variable changed;
  std::array<unsigned, std::size(kQueueLimits)> waiting{};
  struct Worker {
    LegalitySource source = LegalitySource::WonderTrade;
    // An in-flight RPC uses max(). A cancelled worker keeps its source's slot through cleanup.
    Clock::time_point reusable_at = Clock::time_point::min();
  };
  std::array<Worker, kMaximumValidatorWorkers> slots{};

  Worker *Available(LegalitySource source, Clock::time_point &next_wakeup) {
    const auto now = Clock::now();
    Worker *idle = nullptr;
    unsigned busy_lower_priority = 0;
    for (unsigned i = 0; i < workers; ++i) {
      auto &worker = slots[i];
      if (worker.reusable_at <= now) {
        idle = &worker;
      } else {
        next_wakeup = std::min(next_wakeup, worker.reusable_at);
        if (worker.source != LegalitySource::WonderTrade) ++busy_lower_priority;
      }
    }
    if (source != LegalitySource::WonderTrade &&
        (waiting[static_cast<unsigned>(LegalitySource::WonderTrade)] || busy_lower_priority >= workers - 1))
      return nullptr;
    return idle;
  }

  Worker *Acquire(LegalitySource source, Clock::time_point deadline) {
    const auto index = static_cast<unsigned>(source);
    const bool priority = source == LegalitySource::WonderTrade;
    auto &metrics = Telemetry::Global();
    std::unique_lock<std::mutex> lock(mutex);
    auto wakeup = deadline;
    auto *worker = Available(source, wakeup);
    if (!worker) {
      deadline -= kMinimumDispatchBudget;
      // Never occupy the last worker with a non-preemptible lower-priority RPC.
      if ((!priority && workers == 1) || waiting[index] >= kQueueLimits[index]) {
        metrics.ValidatorRejected(source);
        return nullptr;
      }
      const auto start = Clock::now();
      ++waiting[index];
      metrics.ValidatorQueued(source);
      while (!worker && Clock::now() < deadline) {
        changed.wait_until(lock, std::min(wakeup, deadline));
        wakeup = deadline;
        worker = Available(source, wakeup);
      }
      --waiting[index];
      metrics.ValidatorDequeued(source, std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start));
      if (priority && waiting[index] == 0) changed.notify_all();
    }
    if (!worker || Clock::now() >= deadline) {
      metrics.ValidatorRejected(source);
      return nullptr;
    }
    worker->source = source;
    worker->reusable_at = Clock::time_point::max();
    return worker;
  }

  struct Slot {
    Impl &client;
    Worker &worker;
    Clock::time_point reusable_at = Clock::time_point::min();
    ~Slot() {
      std::lock_guard<std::mutex> lock(client.mutex);
      worker.reusable_at = reusable_at;
      client.changed.notify_all();
    }
  };
};

LegalityClient::LegalityClient(const std::string &address,
                               const std::string &expected_policy,
                               std::chrono::milliseconds timeout, unsigned workers)
    : impl_(std::make_unique<Impl>()) {
  if (expected_policy.empty() || expected_policy.size() > kMaximumPolicyLength ||
      !std::all_of(expected_policy.begin(), expected_policy.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
      }) || timeout.count() < 1 || timeout > kMaximumLegalityTimeout)
    throw std::invalid_argument("invalid legality policy or deadline");
  if (workers == 0 || workers > kMaximumValidatorWorkers)
    throw std::invalid_argument("invalid validator worker count");
  grpc::ChannelArguments limits;
  limits.SetMaxReceiveMessageSize(kMaximumReplyBytes);
  limits.SetMaxSendMessageSize(kMaximumRequestBytes);
  limits.SetInt(GRPC_ARG_ENABLE_RETRIES, 0);
  impl_->stub = v1::PokemonLegality::NewStub(
      grpc::CreateCustomChannel(address, grpc::InsecureChannelCredentials(), limits));
  impl_->policy = expected_policy;
  impl_->timeout = timeout;
  impl_->workers = workers;
}

LegalityClient::~LegalityClient() = default;

LegalityDecision LegalityClient::CheckNewSubmission(
    LegalitySource source, const std::array<unsigned char, wire::kPk4Size> &pk4, PokemonFormat format) {
  const auto deadline = Clock::now() + impl_->timeout;
  const auto rpc_deadline = std::chrono::system_clock::now() + impl_->timeout;
  unsigned verdict = v1::RESULT_UNAVAILABLE;
  RpcTelemetry trace(Operation::Legality, nullptr, [&] { return verdict; });
  if (static_cast<unsigned>(source) >= std::size(kQueueLimits)) return {};
  auto *worker = impl_->Acquire(source, deadline);
  if (!worker) {
    verdict = v1::RESULT_CAPACITY;
    return {LegalityVerdict::Busy, {}};
  }
  Impl::Slot slot{*impl_, *worker};
  std::array<unsigned char, wire::kDigestSize> digest{};
  std::size_t digest_size = 0;
  if (EVP_Q_digest(nullptr, "SHA256", nullptr, pk4.data(), pk4.size(),
                   digest.data(), &digest_size) != 1 || digest_size != digest.size())
    return {};
  const std::string hash(reinterpret_cast<const char *>(digest.data()), digest.size());
  v1::ValidateRequest request;
  request.mutable_pokemon()->set_pk4(pk4.data(), pk4.size());
  request.mutable_pokemon()->set_sha256(hash);
  request.set_format(format == PokemonFormat::PK5 ? v1::FORMAT_PK5 : v1::FORMAT_PK4);
  v1::ValidateReply reply;
  grpc::ClientContext context;
  context.set_deadline(rpc_deadline);
  context.set_wait_for_ready(false);
  auto status = impl_->stub->Validate(&context, request, &reply);
  if (status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED || status.error_code() == grpc::StatusCode::CANCELLED)
    slot.reusable_at = Clock::now() + kValidatorCleanupBudget;
  if (!status.ok() || reply.policy_version() != impl_->policy || reply.sha256() != hash ||
      reply.format() != request.format() ||
      reply.reason_codes_size() > kMaximumReasons || (reply.destinations() & ~FormatDestinations(format)) != 0)
    return {};
  if (reply.legal()) {
    // An empty destination set (as from a validator predating the field) is
    // malformed, never "every game".
    if (reply.custom_compatible() || !reply.reason_codes().empty() || reply.destinations() == 0) return {};
    verdict = v1::RESULT_OK;
    return {LegalityVerdict::Legal, {}, reply.destinations()};
  }
  if (reply.reason_codes().empty() || reply.custom_compatible() != (reply.destinations() != 0))
    return {};
  LegalityDecision decision{reply.custom_compatible() ? LegalityVerdict::Custom : LegalityVerdict::Illegal,
                            {}, reply.destinations()};
  for (const auto &reason : reply.reason_codes()) {
    if (!KnownReason(reason) || (!decision.reasons.empty() && decision.reasons.back() >= reason))
      return {};
    if (reply.custom_compatible() && reason != "ILLEGAL_ENCOUNTER" && reason != "ILLEGAL_MOVES"
        && reason != "ILLEGAL_DATA") return {};
    decision.reasons.push_back(reason);
  }
  verdict = reply.custom_compatible() ? v1::RESULT_OK : v1::RESULT_ILLEGAL_POKEMON;
  return decision;
}

} // namespace dswt::server
