#include "runtime.h"

namespace dswt::server::wfc {
namespace {
constexpr unsigned kNasConnectionsPerNetwork = 4, kPeerConnections = 16, kPeerConnectionsPerSecond = 32;
constexpr unsigned kBurstSeconds = 4, kGlobalMultiplier = 4, kCommandsPerSecond = 64;
constexpr auto kGtsLoginRefresh = std::chrono::minutes(5);
constexpr unsigned kDatabaseWorkers = 4, kDatabaseJobs = 32;
constexpr std::array<std::string_view, static_cast<unsigned>(Failure::Count)> kReasons{
    "malformed", "account", "collision", "token", "proof", "session", "buddy", "rate", "capacity", "internal"};
} // namespace

State::State(const WfcConfig &config, asio::io_context &io)
    : store(config.database, config.gts_login_seconds), host(config.service_host), domain(config.domain), gts_port(config.gts_port),
      proxy_v1(config.proxy_v1), proxies(config.proxy_peers),
      keepalive(config.keepalive_ms),
      login_refresh(std::min<std::chrono::milliseconds>(kGtsLoginRefresh,
          std::chrono::milliseconds(std::chrono::seconds(config.gts_login_seconds)) / 2)),
      nas_connections({config.nas_connections, kNasConnectionsPerNetwork, kPeerConnectionsPerSecond * kBurstSeconds,
                       kPeerConnectionsPerSecond}),
      gp_connections({config.gp_connections, kPeerConnections, kPeerConnectionsPerSecond * kBurstSeconds,
                      kPeerConnectionsPerSecond}),
      gpsp_connections({config.gpsp_connections, kPeerConnections, kPeerConnectionsPerSecond * kBurstSeconds,
                        kPeerConnectionsPerSecond}),
      messages({config.gp_connections + config.gpsp_connections, 1, config.message_rate * kBurstSeconds,
                config.message_rate}),
      logins({config.gp_connections + config.nas_connections, kPeerConnections, config.login_rate * kBurstSeconds,
              config.login_rate}),
      global({config.gp_connections + config.nas_connections, config.gp_connections + config.nas_connections,
              config.login_rate * kGlobalMultiplier * kBurstSeconds, config.login_rate * kGlobalMultiplier}),
      commands({config.gp_connections, kPeerConnections, kCommandsPerSecond * kBurstSeconds, kCommandsPerSecond}),
      roster_turn(io, 1), workers(kDatabaseWorkers), db_jobs({kDatabaseJobs, 1, 1, 1}) {
  roster_turn.try_send(boost::system::error_code{}, true);
}

void State::LoginBudget(const std::string &peer) {
  if (!logins.Acquire(peer) || !global.Acquire("all")) throw Rejected(Failure::Rate);
}
std::shared_ptr<GpConnection> State::Find(const std::string &id) const {
  const auto it = sessions.find(id);
  return it == sessions.end() ? nullptr : it->second.lock();
}

std::string State::Metrics() const {
  std::string text = "# TYPE dswt_wfc_logins_total counter\ndswt_wfc_logins_total " + std::to_string(success.load()) +
                     "\n# TYPE dswt_wfc_online_connections gauge\ndswt_wfc_online_connections " +
                     std::to_string(online.load()) + "\n# TYPE dswt_wfc_failures_total counter\n";
  for (std::size_t i = 0; i < kReasons.size(); ++i)
    text += "dswt_wfc_failures_total{reason=\"" + std::string(kReasons[i]) + "\"} " +
            std::to_string(failures[i].load()) + "\n";
  text += "# TYPE dswt_wfc_ignored_commands_total counter\n";
  text += "dswt_wfc_ignored_commands_total{command=\"other\"} " + std::to_string(ignored.load()) + "\n";
  auto counter = [&](const std::string &name, std::uint64_t count) {
    text += "# TYPE " + name + " counter\n" + name + " " + std::to_string(count) + "\n";
  };
  counter("dswt_wfc_buddy_requests_total", requests.load());
  counter("dswt_wfc_buddy_authorisations_total", authorisations.load());
  counter("dswt_wfc_status_updates_total", statuses.load());
  counter("dswt_wfc_gpsp_searches_total", searches.load());
  text += "# TYPE dswt_wfc_forwarded_messages_total counter\n";
  text += "dswt_wfc_forwarded_messages_total{type=\"" + std::string(kBuddyMessage) + "\"} " +
          std::to_string(forwarded.load()) + "\n";
  static constexpr std::array<std::string_view, static_cast<unsigned>(HttpRoute::Count)> routes{
      "nas", "conntest", "gamestats2", "vld", "unknown"};
  text += "# TYPE dswt_wfc_http_requests_total counter\n";
  for (std::size_t i = 0; i < routes.size(); ++i)
    text += "dswt_wfc_http_requests_total{route=\"" + std::string(routes[i]) + "\"} " +
            std::to_string(http_requests[i].load()) + "\n";
  return text;
}
} // namespace dswt::server::wfc
