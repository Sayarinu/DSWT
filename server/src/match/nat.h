#pragma once
#include "wire.h"
#include <list>

namespace dswt::match {
struct NatCounts {
  std::uint64_t success = 0, partner_timeout = 0, init_timeout = 0, ack_timeout = 0, report_timeout = 0, peer_failure = 0, capacity = 0;
};
class Nat {
public:
  explicit Nat(unsigned capacity) : capacity_(capacity) {}
  Nat(const Nat &) = delete;
  Nat &operator=(const Nat &) = delete;
  void Receive(Endpoint from, std::string_view packet, Time now, const Send &send,
               const Send &other_port = {}, const Send &other_address = {});
  void Tick(Time now, const Send &send);
  NatCounts counts;
private:
  using Key = std::pair<unsigned, std::uint32_t>; // version and cookie
  struct Side {
    std::optional<Endpoint> control, game;
    std::optional<bool> shared;
    std::string preinit;
    unsigned ports = 0;
    bool probed = false, ack = false, reported = false;
  };
  struct Pair {
    std::array<Side, 2> sides;
    Time expires, retry{};
    unsigned connect_attempts = 0;
    std::optional<std::list<Key>::iterator> unverified;
    bool connecting = false, finished = false;
  };
  std::map<Key, Pair> pairs_;
  std::list<Key> unverified_;
  unsigned capacity_;
  Pair *Get(Key key, Time now);
  void Init(Key key, Reader &r, Endpoint from, Time now, const Send &send, const Send &probe);
  void Preinit(Key key, Reader &r, Endpoint from, Time now, const Send &send);
  static void Connect(Key key, Pair &pair, Time now, const Send &send, unsigned failure = 0);
};
} // namespace dswt::match
