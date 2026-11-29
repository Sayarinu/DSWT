#include "gpcm.h"
#include "runtime.h"

#include <boost/asio/experimental/channel.hpp>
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

class GpConnection : public std::enable_shared_from_this<GpConnection> {
public:
  GpConnection(tcp::socket socket, State &state)
      : state_(state), stream_(std::move(socket)), heartbeat_(stream_.get_executor()),
        writer_(stream_.get_executor(), 1) {
    stream_.socket().set_option(tcp::socket::keep_alive(true));
    writer_.try_send(boost::system::error_code{}, true);
  }

  Task Run(const std::string &peer) {
    GpSession session;
    co_await Send(session.Greeting());
    std::string pending;
    for (;;) {
      boost::system::error_code ec;
      auto buffer = asio::dynamic_buffer(pending, kFrameLimit);
      std::size_t used;
      if (session.Online()) {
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
        if (session.Online()) {
          if (!state_.commands.Acquire(peer)) throw Rejected(Failure::Rate);
        } else
          state_.LoginBudget(peer);
        if (cmd.name == "login" || cmd.name == "getprofile" || cmd.name == "updatepro") {
          reply = co_await state_.Database([&] {
            // A replacement login can revoke this connection while its command waits for a worker.
            if (closed_) throw Rejected(Failure::Session);
            return session.Handle(state_.store, cmd);
          });
        } else
          reply = session.Handle(state_.store, cmd);
        if (closed_) co_return;
        if (!session.Online()) co_return;
        if (profile_.empty()) Activate(session.Profile());
        if (!reply) state_.Ignored(cmd.name);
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
        if (fatal || !session.Online()) co_return;
        if (*error == Failure::Rate) {
          asio::steady_timer retry(stream_.get_executor(), std::chrono::seconds(1));
          co_await retry.async_wait(use_awaitable);
        }
      } else if (reply && !reply->empty())
        co_await Send(*reply);
    }
  }

  void Close() {
    if (closed_.exchange(true)) return;
    if (!profile_.empty()) {
      auto it = state_.sessions.find(profile_);
      if (it != state_.sessions.end() && it->second.lock().get() == this) state_.sessions.erase(it);
      state_.online = state_.sessions.size();
      profile_.clear();
    }
    heartbeat_.cancel();
    writer_.close();
    boost::system::error_code ignored;
    stream_.socket().close(ignored);
  }

private:
  Task Send(std::string data) {
    co_await writer_.async_receive(use_awaitable);
    stream_.expires_after(kHandshakeTimeout);
    boost::system::error_code ec;
    co_await asio::async_write(stream_, asio::buffer(data), asio::redirect_error(use_awaitable, ec));
    writer_.try_send(boost::system::error_code{}, true);
    if (ec) throw boost::system::system_error(ec);
  }

  void Activate(const std::string &profile) {
    profile_ = profile;
    auto &entry = state_.sessions[profile];
    auto older = entry.lock();
    entry = shared_from_this();
    if (older) older->Close();
    state_.online = state_.sessions.size();
    ++state_.success;
    asio::co_spawn(stream_.get_executor(), Keepalive(shared_from_this()), asio::detached);
  }

  static Task Keepalive(std::shared_ptr<GpConnection> connection) {
    try {
      while (connection->stream_.socket().is_open()) {
        connection->heartbeat_.expires_after(connection->state_.keepalive);
        co_await connection->heartbeat_.async_wait(use_awaitable);
        co_await connection->Send(std::string(kKeepaliveFrame));
      }
    } catch (const boost::system::system_error &) {
      connection->Close();
    }
  }

  State &state_;
  beast::tcp_stream stream_;
  asio::steady_timer heartbeat_;
  // The heartbeat and command coroutines share one ordered socket writer.
  asio::experimental::channel<void(boost::system::error_code, bool)> writer_;
  std::atomic<bool> closed_{false};
  std::string profile_;
};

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
