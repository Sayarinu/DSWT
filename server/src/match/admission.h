#pragma once
#include "wire.h"
#include <deque>

namespace dswt::match {
class Admission {
public:
  explicit Admission(unsigned rate) : limit_(rate) {}
  static constexpr unsigned kMaxIps = 4096;
  bool Allow(std::uint32_t ip, Time now) {
    Tick(now);
    auto it = ips_.find(ip);
    if (it == ips_.end()) {
      if (ips_.size() == kMaxIps) RemoveOldest();
      it = ips_.emplace(ip, Budget{now + kRateWindow, 0}).first;
      order_.push_back(ip);
    }
    if (it->second.used >= limit_) return false;
    ++it->second.used;
    return true;
  }
  void Tick(Time now) {
    while (!order_.empty() && ips_.at(order_.front()).until <= now) RemoveOldest();
  }
private:
  static constexpr auto kRateWindow = std::chrono::seconds(1);
  struct Budget { Time until; unsigned used; };
  unsigned limit_;
  std::map<std::uint32_t, Budget> ips_;
  std::deque<std::uint32_t> order_; // fixed windows expire in insertion order
  void RemoveOldest() {
    ips_.erase(order_.front());
    order_.pop_front();
  }
};
} // namespace dswt::match
