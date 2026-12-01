#pragma once
#include "wire.h"
#include <list>

namespace dswt::match {
struct Advertisement {
  const Game *game;
  std::uint32_t instance;
  Fields fields;
  Time expires;
  struct Delivery { std::string packet; Time retry; unsigned attempts; };
  std::map<std::uint32_t, Delivery> deliveries;
};

class Registry {
public:
  explicit Registry(unsigned capacity);
  void Receive(Endpoint from, std::string_view packet, Time now, const Send &send);
  void Forward(const Game &game, Endpoint target, std::string_view data, Time now, const Send &send);
  void Tick(Time now, const Send &send);
  const auto &Sessions() const { return sessions_; }
  std::size_t Advertised() const { return sessions_.size(); }
private:
  struct PendingHeartbeat {
    Endpoint from;
    std::uint32_t instance;
    const Game *game;
    Time expires;
    Fields fields;
  };
  std::list<PendingHeartbeat> heartbeats_; // oldest first
  std::list<PendingHeartbeat>::iterator FindHeartbeat(Endpoint from, std::uint32_t instance);
  void Publish(Endpoint from, std::uint32_t instance, const Game *game, Fields fields, Time now);
  struct Verified { const Game *game; std::uint32_t instance; Time expires; };
  std::map<Endpoint, Verified> awaiting_fields_;
  std::map<Endpoint, Advertisement> sessions_;
  const std::string secret_;
  std::uint32_t next_message_ = 0;
  unsigned capacity_;
};
} // namespace dswt::match
