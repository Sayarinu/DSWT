#include "runtime.h"
#include "dswt/server/metrics_server.h"

#include <csignal>
#include <iostream>

namespace dswt::server::wfc {
namespace {
constexpr auto kExpirySweep = std::chrono::minutes(1);

Task Accept(asio::io_context &io, tcp::acceptor &acceptor, State &state, bool is_http) {
  for (;;) {
    beast::error_code error;
    auto socket = co_await acceptor.async_accept(asio::redirect_error(use_awaitable, error));
    if (error) {
      // Avoid a retry spin if the process runs out of file descriptors.
      asio::steady_timer retry(co_await asio::this_coro::executor, std::chrono::seconds(1));
      co_await retry.async_wait(use_awaitable);
      continue;
    }
    auto endpoint = socket.remote_endpoint(error);
    if (error) continue;
    const auto address = endpoint.address();
    if (is_http && state.proxy_v1 && !state.proxies.Trusted(address)) {
      state.Fail(Failure::Session);
      continue;
    }
    auto peer = detail::NetworkKey(address);
    auto permit = is_http ? state.nas_connections.Acquire() : state.gp_connections.Acquire(peer);
    if (!permit) {
      state.Fail(Failure::Capacity);
      continue;
    }
    if (is_http) {
      asio::co_spawn(io, ServeHttp(std::move(socket), state, address, std::move(permit)),
                     [&state](std::exception_ptr error) {
                       if (!error) return;
                       try {
                         std::rethrow_exception(error);
                       } catch (const Rejected &e) {
                         state.Fail(e.reason);
                       } catch (const boost::system::system_error &) {
                         state.Fail(Failure::Malformed);
                       } catch (const std::exception &) {
                         state.Fail(Failure::Internal);
                       }
                     });
    } else
      asio::co_spawn(io, ServeGp(std::move(socket), state, std::move(peer), std::move(permit)), asio::detached);
  }
}

Task Expire(State &state) {
  asio::steady_timer timer(co_await asio::this_coro::executor);
  for (;;) {
    try {
      co_await state.Database([&] { state.store.Expire(); });
    } catch (const std::exception &) {
      state.Fail(Failure::Internal);
    }
    timer.expires_after(kExpirySweep);
    co_await timer.async_wait(use_awaitable);
  }
}

void Run(const WfcConfig &config) {
  State state(config);
  MetricsServer metrics(config.metrics_port, {}, [&] { return state.Metrics(); });
  asio::io_context io;
  auto address = asio::ip::make_address(config.address);
  tcp::acceptor http(io, {asio::ip::make_address(config.http_address), config.nas_port});
  tcp::acceptor gp(io, {address, config.gp_port});
  asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait([&](beast::error_code, int) { io.stop(); });
  asio::co_spawn(io, Accept(io, http, state, true), asio::detached);
  asio::co_spawn(io, Accept(io, gp, state, false), asio::detached);
  asio::co_spawn(io, Expire(state), asio::detached);
  std::cout << "WFC listening on " << http.local_endpoint().port() << ' ' << gp.local_endpoint().port() << std::endl;
  io.run();
  state.JoinDatabase();
}
} // namespace
} // namespace dswt::server::wfc

int main() {
  try {
    dswt::server::wfc::Run(dswt::server::LoadWfcConfig());
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
