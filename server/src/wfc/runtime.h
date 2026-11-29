#pragma once

#include "proxy.h"
#include "store.h"
#include "wire.h"
#include "../admission.h"

#include <utility>
#include <boost/asio.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <atomic>
#include <array>

namespace dswt::server::wfc {
namespace asio = boost::asio;
namespace beast = boost::beast;
using tcp = asio::ip::tcp;
using Task = asio::awaitable<void>;
using asio::use_awaitable;
using detail::Quota;
inline constexpr auto kHandshakeTimeout = std::chrono::seconds(10);

enum class HttpRoute { Nas, Conntest, Gamestats, Unknown, Count };
class GpConnection;
struct State {
  explicit State(const WfcConfig &config);
  void LoginBudget(const std::string &peer);
  void Fail(Failure reason) { ++failures[static_cast<unsigned>(reason)]; }
  void Ignored(std::string_view name);
  std::string Metrics() const;

  // One outstanding command per socket, plus a fixed bound on running and queued DB operations.
  template <class F> asio::awaitable<std::invoke_result_t<F>> Database(F work) {
    auto permit = db_jobs.Acquire();
    if (!permit) throw Rejected(Failure::Capacity);
    co_return co_await asio::co_spawn(workers, DoWork(std::move(work)), use_awaitable);
  }

  Store store;
  std::string host, domain;
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(HttpRoute::Count)> http_requests{};
  bool proxy_v1;
  ProxyPeers proxies;
  std::chrono::milliseconds keepalive;
  Quota nas_connections, gp_connections, logins, global, commands;
  // Only the network event loop mutates live sessions.
  std::map<std::string, std::weak_ptr<GpConnection>> sessions;
  std::atomic<std::uint64_t> success{0}, online{0};
  void JoinDatabase() {
    stopping = true;
    workers.join();
  }

private:
  template <class F> asio::awaitable<std::invoke_result_t<F>> DoWork(F work) {
    if (stopping) throw Rejected(Failure::Capacity);
    co_return work();
  }
  std::atomic<bool> stopping{false};
  asio::thread_pool workers;
  Quota db_jobs;
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(Failure::Count)> failures{};
  static constexpr std::array<std::string_view, 6> ignored_names{"addbuddy", "authadd",  "bm",
                                                                 "status",   "delbuddy", "other"};
  std::array<std::atomic<std::uint64_t>, ignored_names.size()> ignored{};
};
Task ServeHttp(tcp::socket socket, State &state, Address address, std::unique_ptr<Quota::Permit> permit);
Task ServeGp(tcp::socket socket, State &state, std::string peer, std::unique_ptr<Quota::Permit> permit);
} // namespace dswt::server::wfc
