#include "dswt/server/http_listener.h"
#include "dswt/server/metrics_server.h"
#include "gts/gateway.h"

#include <csignal>
#include <iostream>

int main() {
  using namespace dswt::server;
  namespace asio = boost::asio;
  try {
    const auto config = LoadGtsConfig();
    Telemetry::Global().Initialize(TelemetryRole::Gts);
    MetricsServer metrics(config.metrics_port);
    gts::Gateway gateway(config);
    constexpr unsigned kWorkers = 8;
    asio::thread_pool workers(kWorkers);
    asio::io_context io;
    auto services = std::make_shared<HttpServices>(
        [&](const auto &request, auto &context, bool, const auto &address) {
          return gateway.Handle(request, context, address);
        },
        workers, workers, nullptr, kWorkers, kDefaultEnrollmentsPerHour, kDefaultEnrollmentsPerNetwork,
        gts::ForwardedPeer);
    asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](boost::system::error_code, int) { io.stop(); });
    std::make_shared<HttpListener>(io, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), config.port),
                                   services)
        ->Run();
    io.run();
    workers.join();
    return 0;
  } catch (const std::exception &) {
    std::cerr << "GTS unavailable; check private configuration\n";
    return 1;
  }
}
