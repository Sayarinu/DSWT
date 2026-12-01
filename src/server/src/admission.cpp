#include "dswt/server/wire_layout.h"
#include "admission.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace dswt::server::detail {
namespace {
constexpr std::size_t kMappedZeroBytes = 10;
constexpr std::size_t kIpv4Bytes = 4;
constexpr std::size_t kIpv6PrefixBytes = 8;
constexpr auto kNetworkEnrollmentWindow = std::chrono::hours(24);
constexpr std::size_t kEnrollmentKeyBytes = 16;
constexpr std::size_t kMaximumQuotaKeys = 4096;
constexpr std::size_t kMaximumEnrollmentNetworks = 4096;
constexpr std::size_t kMaximumKeyBytes = 64;
constexpr unsigned kMaximumBurstSeconds = 60;
constexpr auto kSweepInterval = std::chrono::seconds(1);
constexpr auto kIdleRetention = std::chrono::seconds(kMaximumBurstSeconds);
} // namespace


struct Quota::State {
  enum class Grant { Exhausted, Available, Leased };
  using JoinOrder = std::multimap<std::pair<Grant, Clock::time_point>, std::string_view>;
  struct Bucket {
    double tokens;
    Clock::time_point refreshed, touched;
    unsigned active = 0;
    JoinOrder::iterator position{};
  };
  Limits limits;
  Now now;
  std::mutex mutex;
  unsigned active = 0;
  std::map<std::string, Bucket, std::less<>> buckets;
  Clock::time_point next_sweep{};
  JoinOrder join_order; // Keys refer to the map entries and leave the index before eviction.

  State(Limits value, Now clock) : limits(value), now(std::move(clock)) {}

  double Balance(const Bucket &bucket, Clock::time_point time) const {
    const auto elapsed = std::max(0.0, std::chrono::duration<double>(time - bucket.refreshed).count());
    return std::min(static_cast<double>(limits.burst), bucket.tokens + elapsed * limits.refill / limits.period.count());
  }

  void ReorderJoin(Bucket &bucket) {
    if (!limits.join_cache_keys) return;
    const auto grant = bucket.active ? Grant::Leased : (bucket.tokens < 1 ? Grant::Exhausted : Grant::Available);
    auto node = join_order.extract(bucket.position);
    node.key() = {grant, bucket.touched};
    bucket.position = join_order.insert(std::move(node));
  }

  bool MakeJoinSpace(Clock::time_point time) {
    // Several buckets may have refilled since their last lookup. Reclassify
    // each once so a stream of new keys does not rescan the entire table.
    while (!join_order.empty()) {
      auto oldest = join_order.begin();
      if (oldest->first.first == Grant::Leased) return false;
      auto victim = buckets.find(oldest->second);
      auto &bucket = victim->second;
      const auto balance = Balance(bucket, time);
      if (oldest->first.first == Grant::Exhausted && balance >= 1) {
        bucket.tokens = balance;
        bucket.refreshed = time;
        ReorderJoin(bucket);
        continue;
      }
      join_order.erase(oldest);
      buckets.erase(victim);
      return true;
    }
    return false;
  }
};

Quota::Quota(Limits limits, Now now) : state_(std::make_shared<State>(limits, std::move(now))) {
  if (!limits.total || !limits.per_key || !limits.burst || !limits.refill ||
      limits.burst > kMaximumBurstSeconds * static_cast<std::uint64_t>(limits.refill) || limits.period.count() < 1 || !state_->now)
    throw std::invalid_argument("invalid admission budget");
}

Quota::Permit::Permit(std::shared_ptr<State> state, std::string key) : state_(std::move(state)), key_(std::move(key)) {}
Quota::Permit::~Permit() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  --state_->active;
  if (!key_.empty()) {
    auto &bucket = state_->buckets.at(key_);
    --bucket.active;
    state_->ReorderJoin(bucket);
  }
}

void Quota::Permit::Refund() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (key_.empty()) return;
  auto &bucket = state_->buckets.at(key_);
  bucket.tokens = std::min(static_cast<double>(state_->limits.burst), bucket.tokens + 1);
  --bucket.active;
  state_->ReorderJoin(bucket);
  key_.clear();
}

ServiceAdmission::JoinAttempt ServiceAdmission::ReserveJoin(std::string_view save, std::string_view network) {
  JoinAttempt attempt{join_saves_.Acquire(save), {}};
  if (attempt.save) {
    attempt.network = join_networks_.Acquire(network);
    if (!attempt.network) attempt.save->Refund();
  }
  return attempt;
}

std::unique_ptr<Quota::Permit> Quota::Acquire() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->active >= state_->limits.total) return {};
  auto permit = std::unique_ptr<Permit>(new Permit(state_, {}));
  ++state_->active;
  return permit;
}

std::unique_ptr<Quota::Permit> Quota::Acquire(std::string_view key) {
  auto permit = Acquire();
  if (!permit || !permit->Bind(key)) return {};
  return permit;
}

bool Quota::Permit::Bind(std::string_view key) {
  if (key.empty() || key.size() > kMaximumKeyBytes) return false;
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!key_.empty()) return key_ == key;
  const auto now = state_->now();
  auto found = state_->buckets.find(key);
  if (found == state_->buckets.end()) {
    const auto join_keys = state_->limits.join_cache_keys;
    if (join_keys) {
      if (state_->buckets.size() == join_keys && !state_->MakeJoinSpace(now)) return false;
    } else if (state_->buckets.size() == kMaximumQuotaKeys && now >= state_->next_sweep) {
      state_->next_sweep = now + kSweepInterval;
      const auto &limit = state_->limits;
      const auto retention = std::max(kIdleRetention, limit.period * ((limit.burst - 1) / limit.refill + 1));
      for (auto it = state_->buckets.begin(); it != state_->buckets.end();) {
        if (it->second.active == 0 && now - it->second.touched >= retention) it = state_->buckets.erase(it);
        else ++it;
      }
    }
    if (!join_keys && state_->buckets.size() == kMaximumQuotaKeys) return false;
    found = state_->buckets.emplace(std::string(key), State::Bucket{static_cast<double>(state_->limits.burst), now, now}).first;
    if (join_keys) {
      try {
        found->second.position = state_->join_order.emplace(std::make_pair(State::Grant::Available, now), found->first);
      } catch (...) {
        state_->buckets.erase(found);
        throw;
      }
    }
  }
  auto &bucket = found->second;
  bucket.tokens = state_->Balance(bucket, now);
  bucket.refreshed = std::max(now, bucket.refreshed);
  bucket.touched = std::max(now, bucket.touched);
  if (bucket.active >= state_->limits.per_key || bucket.tokens < 1) {
    state_->ReorderJoin(bucket);
    return false;
  }
  key_ = found->first;
  --bucket.tokens;
  ++bucket.active;
  state_->ReorderJoin(bucket);
  return true;
}

EnrollmentBudget::EnrollmentBudget(Limits limits, Quota::Now now)
    : limits_(limits), now_(std::move(now)), hour_started_(now_()) {
  if (!limits.per_network_daily || !limits.hourly) throw std::invalid_argument("invalid enrollment budget");
}

bool EnrollmentBudget::Allow(const std::string &network, std::string_view request) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  std::size_t size = 0;
  if (EVP_Q_digest(nullptr, "SHA256", nullptr, request.data(), request.size(), digest.data(), &size) != 1 || size != wire::kDigestSize)
    throw std::runtime_error("admission hashing unavailable");
  const std::string key(reinterpret_cast<const char *>(digest.data()), kEnrollmentKeyBytes);
  const auto now = now_();
  std::lock_guard<std::mutex> lock(mutex_);
  if (now - hour_started_ >= std::chrono::hours(1)) { hour_started_ = now; hour_count_ = 0; }
  auto found = networks_.find(network);
  if (found != networks_.end() && now - found->second.started >= kNetworkEnrollmentWindow) {
    networks_.erase(found);
    found = networks_.end();
  }
  if (found == networks_.end()) {
    if (networks_.size() >= kMaximumEnrollmentNetworks) {
      for (auto it = networks_.begin(); it != networks_.end();) {
        if (now - it->second.started >= kNetworkEnrollmentWindow) it = networks_.erase(it);
        else ++it;
      }
      if (networks_.size() >= kMaximumEnrollmentNetworks) return false;
    }
    found = networks_.emplace(network, Network{now, {}}).first;
  }
  auto &seen = found->second.seen;
  if (seen.count(key)) return true;
  if (seen.size() >= limits_.per_network_daily || hour_count_ >= limits_.hourly) return false;
  seen.insert(key);
  ++hour_count_;
  return true;
}

std::unique_ptr<Quota::Permit> ServiceAdmission::Acquire(RequestKind kind) {
  return (kind == RequestKind::Recovery ? recovery_ : submissions_).Acquire();
}

bool ServiceAdmission::Authorize(Quota::Permit &permit, std::string_view identity, std::string_view credential) {
  if (identity.size() != wire::kIdSize || credential.size() != wire::kCredentialSize) return false;
  std::array<unsigned char, 1 + wire::kIdSize + wire::kCredentialSize> input{};
  input[0] = 2;
  std::copy(identity.begin(), identity.end(), input.begin() + 1);
  std::copy(credential.begin(), credential.end(), input.begin() + 1 + wire::kIdSize);
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  std::size_t size = 0;
  const auto result = EVP_Q_digest(nullptr, "SHA256", nullptr, input.data(), input.size(), digest.data(), &size);
  OPENSSL_cleanse(input.data(), input.size());
  if (result != 1 || size != wire::kDigestSize) throw std::runtime_error("admission hashing unavailable");
  const std::string key(reinterpret_cast<const char *>(digest.data()), size);
  OPENSSL_cleanse(digest.data(), digest.size());
  return permit.Bind(key);
}

std::string NetworkKey(const boost::asio::ip::address &address) {
  if (address.is_v4()) {
    const auto bytes = address.to_v4().to_bytes();
    return std::string(1, '\4') + std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  }
  const auto bytes = address.to_v6().to_bytes();
  const bool mapped = std::all_of(bytes.begin(), bytes.begin() + kMappedZeroBytes, [](auto byte) { return byte == 0; }) &&
      bytes[kMappedZeroBytes] == UINT8_MAX && bytes[kMappedZeroBytes + 1] == UINT8_MAX;
  return std::string(1, mapped ? '\4' : '\6') +
      std::string(reinterpret_cast<const char *>(bytes.data() + (mapped ? bytes.size() - kIpv4Bytes : 0)), mapped ? kIpv4Bytes : kIpv6PrefixBytes);
}

} // namespace dswt::server::detail
