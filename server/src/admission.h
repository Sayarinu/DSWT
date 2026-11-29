#pragma once

#include "dswt/server/config.h"

#include <boost/asio/ip/address.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

namespace dswt::server::detail {

class ServiceAdmission;

// A bounded token bucket and concurrency lease. Idle entries expire only after
// their complete burst has replenished; rotating keys cannot reset a budget.
class Quota {
  struct State;
public:
  using Clock = std::chrono::steady_clock;
  using Now = std::function<Clock::time_point()>;
  struct Limits { unsigned total, per_key, burst, per_second; };
  class Permit {
  public:
    ~Permit();
    // Charge the client network once a trusted frontend has identified the peer.
    bool Bind(std::string_view key);
    Permit(const Permit &) = delete;
    Permit &operator=(const Permit &) = delete;
  private:
    friend class Quota;
    friend class ServiceAdmission;
    Permit(std::shared_ptr<State>, std::string key);
    std::shared_ptr<State> state_;
    std::string key_;
  };
  explicit Quota(Limits, Now now = Clock::now);
  std::unique_ptr<Permit> Acquire();
  std::unique_ptr<Permit> Acquire(std::string_view key);
private:
  std::shared_ptr<State> state_;
};

// Enrollment writes a permanent ledger row and can force WAL out, so the per-second budgets
// above do not bound its cost. This counts distinct requests per network per day and overall
// per hour. Repeating a request, as a client waiting on PROCESSING does, costs nothing more.
class EnrollmentBudget {
public:
  struct Limits { unsigned per_network_daily, hourly; };
  explicit EnrollmentBudget(Limits, Quota::Now now = Quota::Clock::now);
  bool Allow(const std::string &network, std::string_view request);
private:
  struct Network { std::chrono::steady_clock::time_point started; std::set<std::string> seen; };
  Limits limits_;
  Quota::Now now_;
  std::mutex mutex_;
  std::map<std::string, Network, std::less<>> networks_;
  Quota::Clock::time_point hour_started_;
  unsigned hour_count_ = 0;
};

enum class RequestKind { Enrollment, Submission, Recovery };

// Shared by enrollment and trading within a backend process. Credentials stay
// out of the cache; a forged credential cannot consume the owner's key budget.
class ServiceAdmission {
public:
  explicit ServiceAdmission(unsigned submissions = kDefaultSubmissionWorkers) : submissions_({submissions, 2, kSubmissionBurst, kSubmissionsPerSecond}) {}
  std::unique_ptr<Quota::Permit> Acquire(RequestKind);
  // Call only after verifying the credential. One permit spans all transaction
  // phases/retries, so binding it again does not spend another identity token.
  bool Authorize(Quota::Permit &, std::string_view identity, std::string_view credential);
private:
  Quota submissions_;
  static constexpr unsigned kSubmissionBurst = 16, kSubmissionsPerSecond = 4;
  static constexpr Quota::Limits kRecoveryLimits{8, 2, 64, 16};
  Quota recovery_{kRecoveryLimits};
};

// Direct peer only: IPv4 addresses and IPv6 /64s, including IPv4-mapped peers.
std::string NetworkKey(const boost::asio::ip::address &);

} // namespace dswt::server::detail
