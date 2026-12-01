#pragma once
#include "gpcm.h"
#include "runtime.h"

#include <deque>

namespace dswt::server::wfc {
class GpConnection : public std::enable_shared_from_this<GpConnection> {
public:
  GpConnection(tcp::socket socket, State &state);
  Task Run(const std::string &peer);
  void Close();
  const GpSession &Session() const { return session_; }
  const auto &Buddies() const { return buddies_; }

private:
  Task Send(std::string data);
  bool Push(std::string frame, std::optional<BuddyNotice> receipt = {});
  void Notice(const BuddyNotice &notice, bool new_buddy = true);
  void ProfileReply(const std::string &id, const std::string &reply);
  void BuddyStatus(const std::string &id, const std::string &status);
  static Task Drain(std::shared_ptr<GpConnection> self);
  static Task Keepalive(std::shared_ptr<GpConnection> self);
  Task RosterCommand(const Command &cmd, const std::string &login);
  void Activate(Roster roster, const std::string &login);
  Task Edit(const Command &cmd);
  void Publish(const std::string &status);
  void Route(const Command &cmd);

  State &state_;
  beast::tcp_stream stream_;
  asio::steady_timer heartbeat_;
  asio::experimental::channel<void(boost::system::error_code, bool)> writer_;
  std::atomic<bool> closed_{false};
  GpSession session_;
  std::string address_, profile_, status_{kOnline};
  std::set<std::string> buddies_;
  // Gen V resolves a roster login name in its type-4 callback before it can accept status for that PID.
  std::map<std::string, BuddyNotice> awaiting_profile_;
  struct Delivery {
    std::string frame;
    std::optional<BuddyNotice> receipt;
  };
  std::deque<Delivery> outbox_;
  std::size_t queued_bytes_ = 0;
  bool draining_ = false;
};
} // namespace dswt::server::wfc
