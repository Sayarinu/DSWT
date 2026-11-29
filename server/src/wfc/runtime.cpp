#include "runtime.h"

#include <algorithm>

namespace dswt::server::wfc {
namespace {
constexpr unsigned kNasConnectionsPerNetwork = 4, kPeerConnections = 16, kPeerConnectionsPerSecond = 32;
constexpr unsigned kBurstSeconds = 4, kGlobalMultiplier = 4, kCommandsPerSecond = 64;
constexpr unsigned kDatabaseWorkers = 4, kDatabaseJobs = 32;
constexpr std::array<std::string_view, static_cast<unsigned>(Failure::Count)> kReasons{
    "malformed", "account", "collision", "token", "proof", "session", "rate", "capacity", "internal"};
} // namespace

State::State(const WfcConfig &config)
    : store(config.database), host(config.service_host), domain(config.domain), proxy_v1(config.proxy_v1), proxies(config.proxy_peers),
      keepalive(config.keepalive_ms),
      nas_connections({config.nas_connections, kNasConnectionsPerNetwork, kPeerConnectionsPerSecond * kBurstSeconds,
                       kPeerConnectionsPerSecond}),
      gp_connections({config.gp_connections, kPeerConnections, kPeerConnectionsPerSecond * kBurstSeconds,
                      kPeerConnectionsPerSecond}),
      logins({config.gp_connections + config.nas_connections, kPeerConnections, config.login_rate * kBurstSeconds,
              config.login_rate}),
      global({config.gp_connections + config.nas_connections, config.gp_connections + config.nas_connections,
              config.login_rate * kGlobalMultiplier * kBurstSeconds, config.login_rate * kGlobalMultiplier}),
      commands({config.gp_connections, kPeerConnections, kCommandsPerSecond * kBurstSeconds, kCommandsPerSecond}),
      workers(kDatabaseWorkers), db_jobs({kDatabaseJobs, 1, 1, 1}) {}

void State::LoginBudget(const std::string &peer) {
  if (!logins.Acquire(peer) || !global.Acquire("all")) throw Rejected(Failure::Rate);
}
void State::Ignored(std::string_view name) {
  auto it = std::find(ignored_names.begin(), ignored_names.end() - 1, name);
  ++ignored[it - ignored_names.begin()];
}

std::string State::Metrics() const {
  std::string text = "# TYPE dswt_wfc_logins_total counter\ndswt_wfc_logins_total " +
                     std::to_string(success.load()) +
                     "\n# TYPE dswt_wfc_online_connections gauge\ndswt_wfc_online_connections " +
                     std::to_string(online.load()) + "\n# TYPE dswt_wfc_failures_total counter\n";
  for (std::size_t i = 0; i < kReasons.size(); ++i)
    text += "dswt_wfc_failures_total{reason=\"" + std::string(kReasons[i]) + "\"} " +
            std::to_string(failures[i].load()) + "\n";
  text += "# TYPE dswt_wfc_ignored_commands_total counter\n";
  for (std::size_t i = 0; i < ignored_names.size(); ++i)
    text += "dswt_wfc_ignored_commands_total{command=\"" + std::string(ignored_names[i]) + "\"} " +
            std::to_string(ignored[i].load()) + "\n";
  static constexpr std::array<std::string_view, static_cast<unsigned>(HttpRoute::Count)> routes{
      "nas", "conntest", "gamestats2", "unknown"};
  text += "# TYPE dswt_wfc_http_requests_total counter\n";
  for (std::size_t i = 0; i < routes.size(); ++i)
    text += "dswt_wfc_http_requests_total{route=\"" + std::string(routes[i]) + "\"} " +
            std::to_string(http_requests[i].load()) + "\n";
  return text;
}
} // namespace dswt::server::wfc
