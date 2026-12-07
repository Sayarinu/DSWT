#include "gp_connection.h"

#include <limits>

namespace dswt::server::wfc {
namespace {
constexpr std::string_view kKeepaliveFrame = "\\ka\\\\final\\";
constexpr std::size_t kMaxRequestIdDigits = std::numeric_limits<int>::digits10 + 1;
constexpr std::string_view kGpBadPreauth = "266", kGpGeneralError = "0";

bool SessionFailure(Failure reason) {
  return reason == Failure::Malformed || reason == Failure::Session || reason == Failure::Token ||
         reason == Failure::Proof;
}
std::string ErrorFrame(bool fatal, std::string_view id) {
  std::string frame = "\\error\\\\err\\";
  frame += fatal ? kGpBadPreauth : kGpGeneralError;
  if (fatal) frame += "\\fatal\\";
  frame += "\\errmsg\\Request rejected\\id\\";
  frame += id;
  return frame + std::string(kFinal);
}
} // namespace

GpConnection::GpConnection(tcp::socket socket, State &state)
    : state_(state), stream_(std::move(socket)), heartbeat_(stream_.get_executor()),
      writer_(stream_.get_executor(), 1) {
  stream_.socket().set_option(tcp::socket::keep_alive(true));
  writer_.try_send(boost::system::error_code{}, true);
}

Task GpConnection::Run(const std::string &peer) {
  address_ = ClientAddress(stream_.socket().remote_endpoint().address());
  co_await Send(session_.Greeting());
  std::string pending;
  bool early_keepalive = false;
  for (;;) {
    boost::system::error_code ec;
    auto buffer = asio::dynamic_buffer(pending, kFrameLimit);
    std::size_t used;
    if (session_.Online()) {
      // Retail Gen IV can stay silent indefinitely. Only the writes have a deadline.
      used = co_await asio::async_read_until(stream_.socket(), buffer, std::string(kFinal),
                                             asio::redirect_error(use_awaitable, ec));
    } else {
      stream_.expires_after(kHandshakeTimeout);
      used = co_await asio::async_read_until(stream_, buffer, std::string(kFinal),
                                             asio::redirect_error(use_awaitable, ec));
    }
    if (closed_) co_return;
    if (ec) {
      if (ec == asio::error::not_found || !pending.empty()) state_.Fail(Failure::Malformed);
      co_return;
    }

    auto frame = pending.substr(0, used);
    pending.erase(0, used);
    std::optional<std::string> reply;
    std::optional<Failure> error;
    std::string id = "1";
    try {
      auto cmd = ParseCommand(frame);
      if (auto it = cmd.fields.find("id");
          it != cmd.fields.end() && it->second.size() <= kMaxRequestIdDigits && Digits(it->second))
        id = it->second;
      // Retail B2/W2 sends one keepalive before login when it waited at a prompt.
      if (!session_.Online() && cmd.name == "ka" && !early_keepalive) {
        early_keepalive = true;
        continue;
      }
      if (session_.Online()) {
        if (!state_.commands.Acquire(peer)) throw Rejected(Failure::Rate);
      } else
        state_.LoginBudget(peer);
      const bool edit = cmd.name == "addbuddy" || cmd.name == "authadd" || cmd.name == "delbuddy";
      if (edit || cmd.name == "bm" || cmd.name == "status") {
        session_.CheckKey(cmd.fields);
        if (!state_.messages.Acquire(profile_)) throw Rejected(Failure::Rate);
        if (edit)
          co_await RosterCommand(cmd, "");
        else
          Route(cmd);
        continue;
      }
      if (cmd.name == "login" || cmd.name == "getprofile" || cmd.name == "updatepro") {
        reply = co_await state_.Database([&] {
          // A replacement login can revoke this connection while its command waits for a worker.
          if (closed_) throw Rejected(Failure::Session);
          return session_.Handle(state_.store, cmd, address_);
        });
      } else
        reply = session_.Handle(state_.store, cmd, address_);
      if (closed_) co_return;
      if (!session_.Online()) co_return;
      if (profile_.empty()) {
        co_await RosterCommand(cmd, *reply);
        continue;
      }
      if (cmd.name == "getprofile") {
        ProfileReply(Require(cmd.fields, "profileid"), *reply);
        continue;
      }
      if (!reply) ++state_.ignored;
    } catch (const Rejected &e) {
      error = e.reason;
    } catch (const std::exception &) {
      error = Failure::Internal;
    }
    if (closed_) co_return;
    if (error) {
      state_.Fail(*error);
      const bool fatal = SessionFailure(*error);
      co_await Send(ErrorFrame(fatal, id));
      if (fatal || profile_.empty()) co_return;
      if (*error == Failure::Rate) {
        asio::steady_timer retry(stream_.get_executor(), kRetryDelay);
        co_await retry.async_wait(use_awaitable);
      }
    } else if (reply && !reply->empty())
      Push(*reply);
  }
}

void GpConnection::Close() {
  if (closed_.exchange(true)) return;
  if (!profile_.empty()) {
    auto it = state_.sessions.find(profile_);
    if (it != state_.sessions.end() && it->second.lock().get() == this) {
      state_.sessions.erase(it);
      Publish(kOffline);
    }
    state_.online = state_.sessions.size();
  }
  heartbeat_.cancel();
  writer_.close();
  boost::system::error_code ignored;
  stream_.socket().close(ignored);
}

Task GpConnection::Send(std::string data) {
  co_await writer_.async_receive(use_awaitable);
  stream_.expires_after(kHandshakeTimeout);
  boost::system::error_code ec;
  co_await asio::async_write(stream_, asio::buffer(data), asio::redirect_error(use_awaitable, ec));
  writer_.try_send(boost::system::error_code{}, true);
  if (ec) throw boost::system::system_error(ec);
}

bool GpConnection::Push(std::string frame, std::optional<BuddyNotice> receipt) {
  constexpr std::size_t kMaxQueuedFrames = 4 * kMaxBuddies;
  if (closed_) return false;
  constexpr std::size_t kMaxQueuedBytes = 128 * 1024;
  if (outbox_.size() >= kMaxQueuedFrames || queued_bytes_ + frame.size() > kMaxQueuedBytes) {
    state_.Fail(Failure::Capacity);
    Close();
    return false;
  }
  queued_bytes_ += frame.size();
  outbox_.push_back({std::move(frame), std::move(receipt)});
  if (!draining_) {
    draining_ = true;
    asio::co_spawn(stream_.get_executor(), Drain(shared_from_this()), asio::detached);
  }
  return true;
}

Task GpConnection::Drain(std::shared_ptr<GpConnection> self) {
  try {
    while (!self->closed_ && !self->outbox_.empty()) {
      auto item = std::move(self->outbox_.front());
      self->outbox_.pop_front();
      self->queued_bytes_ -= item.frame.size();
      co_await self->Send(std::move(item.frame));
      if (item.receipt) {
        // Mark this signature only after a successful write. A failed write replays on login.
        try {
          co_await self->state_.Database([&] { self->state_.store.Delivered(self->profile_, *item.receipt); });
        } catch (const Rejected &e) {
          self->state_.Fail(e.reason);
        } catch (const std::exception &) {
          self->state_.Fail(Failure::Internal);
        }
      }
    }
  } catch (const std::exception &) {
    self->Close();
  }
  self->draining_ = false;
}

Task GpConnection::Keepalive(std::shared_ptr<GpConnection> connection) {
  auto &state = connection->state_;
  auto refresh_at = std::chrono::steady_clock::now() + state.login_refresh;
  try {
    while (connection->stream_.socket().is_open()) {
      connection->heartbeat_.expires_after(state.keepalive);
      co_await connection->heartbeat_.async_wait(use_awaitable);
      co_await connection->Send(std::string(kKeepaliveFrame));
      if (std::chrono::steady_clock::now() < refresh_at) continue;
      try {
        co_await state.Database([&] {
          if (!connection->closed_) state.store.RefreshLogin(connection->profile_, connection->address_);
        });
      } catch (const Rejected &error) {
        state.Fail(error.reason);
      } catch (const std::exception &) {
        state.Fail(Failure::Internal);
      }
      refresh_at = std::chrono::steady_clock::now() + state.login_refresh;
    }
  } catch (const boost::system::system_error &) {
    connection->Close();
  }
}

Task ServeGp(tcp::socket socket, State &state, std::string peer, std::unique_ptr<Quota::Permit> permit) {
  auto connection = std::make_shared<GpConnection>(std::move(socket), state);
  try {
    co_await connection->Run(peer);
  } catch (const boost::system::system_error &) {
  } catch (const std::exception &) {
    state.Fail(Failure::Internal);
  }
  connection->Close();
  permit.reset();
}
} // namespace dswt::server::wfc
