#include <cstdint>
#include "dswt/server/config.h"

#include <chrono>
#include <cstdlib>
#include <charconv>
#include <stdexcept>
#include <string_view>

namespace dswt::server {
namespace {
constexpr unsigned short kDefaultNasPort = 8081;
constexpr unsigned short kDefaultGpPort = 29900;
constexpr unsigned short kDefaultGpspPort = 29901;
constexpr unsigned kMaximumEnrollments = 1000000;
constexpr unsigned kMaximumSubmissionWorkers = 16;
constexpr unsigned kMaximumMatcherWorkers = 8;

std::string Environment(const char *name, const char *fallback) {
  const char *value = std::getenv(name);
  return value ? value : fallback;
}

unsigned short HttpPort() {
  const auto value = Environment("WT_HTTP_PORT", "8080");
  std::size_t parsed = 0;
  const auto port = std::stoul(value, &parsed);
  if (parsed != value.size() || port > UINT16_MAX) {
    throw std::invalid_argument("WT_HTTP_PORT must be between 0 and 65535");
  }
  return static_cast<unsigned short>(port);
}

void PrivateAddress(const std::string &address, bool listener) {
  const auto separator = address.rfind(':');
  if (separator == std::string::npos ||
      (address.substr(0, separator) != "127.0.0.1" && address.substr(0, separator) != "[::1]"))
    throw std::invalid_argument("internal gRPC address must use loopback");
  const std::string_view port(address.data() + separator + 1, address.size() - separator - 1);
  unsigned value = 0;
  const auto parsed = std::from_chars(port.data(), port.data() + port.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() || value > UINT16_MAX || (!listener && value == 0))
    throw std::invalid_argument("invalid internal gRPC port");
}

std::string Required(const char *name) {
  const auto value = Environment(name, "");
  if (value.empty()) throw std::invalid_argument(std::string(name) + " is required");
  return value;
}

} // namespace

static unsigned short Port(const char *name, unsigned short fallback) {
  const auto port = Environment(name, std::to_string(fallback).c_str());
  unsigned value = 0;
  const auto parsed = std::from_chars(port.data(), port.data() + port.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() || value > UINT16_MAX)
    throw std::invalid_argument(std::string(name) + " must be between 0 and 65535");
  return static_cast<unsigned short>(value);
}

unsigned short LoadMetricsPort() { return Port("WT_METRICS_PORT", 0); }

GtsConfig LoadGtsConfig() {
  GtsConfig config{Port("WT_GTS_PORT", kDefaultGtsPort), LoadMetricsPort(),
                   "gamestats2.gs." + Environment("WT_WFC_DOMAIN", "dswt.sayarin.xyz"),
                   Environment("WT_TRADE_TARGET", "127.0.0.1:50053"), Environment("WT_GTS_CHALLENGE_KEY", "")};
  PrivateAddress(config.target, false);
  return config;
}

static unsigned UnsignedLimit(const char *name, unsigned fallback, unsigned maximum = kMaximumEnrollments) {
  const char *text = std::getenv(name);
  if (!text) return fallback;
  const std::string_view view(text);
  unsigned value = 0;
  const auto parsed = std::from_chars(view.data(), view.data() + view.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != view.data() + view.size() || value < 1 || value > maximum)
    throw std::invalid_argument(std::string(name) + " must be between 1 and " + std::to_string(maximum));
  return value;
}

WfcConfig LoadWfcConfig() {
  constexpr unsigned kDefaultConnections = 128, kMaximumConnections = 512;
  constexpr unsigned kDefaultMessageRate = 16, kMaximumMessageRate = 128;
  constexpr unsigned kDefaultLoginsPerSecond = 4, kMaximumLoginsPerSecond = 64, kMaxHostLength = 63;
  constexpr char kDefaultDomain[] = "dswt.sayarin.xyz";
  constexpr unsigned kDefaultKeepaliveMs = 60000, kMaxKeepaliveMs = 300000;
  constexpr unsigned kGtsLoginWindowSeconds = 3600;
  const auto proxy = Environment("WT_WFC_PROXY_V1", "0");
  if (proxy != "0" && proxy != "1") throw std::invalid_argument("WT_WFC_PROXY_V1 must be 0 or 1");
  const auto connections = UnsignedLimit("WT_WFC_CONNECTIONS", kDefaultConnections, kMaximumConnections);
  const auto domain = Environment("WT_WFC_DOMAIN", kDefaultDomain);
  // Leave room for the longest routed hostname, gamestats2.gs.<domain>.
  constexpr std::size_t kMaxDomain = 253 - std::string_view("gamestats2.gs.").size();
  if (domain.empty() || domain.size() > kMaxDomain || domain.back() == '.')
    throw std::invalid_argument("invalid WT_WFC_DOMAIN");
  std::string_view remaining(domain);
  while (!remaining.empty()) {
    const auto dot = remaining.find('.');
    const auto label = remaining.substr(0, dot);
    if (label.empty() || label.size() > kMaxHostLength || label.front() == '-' || label.back() == '-' ||
        label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != label.npos)
      throw std::invalid_argument("invalid WT_WFC_DOMAIN");
    if (dot == remaining.npos) break;
    remaining.remove_prefix(dot + 1);
  }
  const auto address = Environment("WT_WFC_ADDRESS", "127.0.0.1");
  const auto default_service_host = "nas." + domain;
  WfcConfig config{Required("DSWT_DATABASE_URL"), address, Environment("WT_WFC_HTTP_ADDRESS", address.c_str()), domain,
      Environment("WT_WFC_SERVICE_HOST", default_service_host.c_str()), Port("WT_WFC_NAS_PORT", kDefaultNasPort),
      Port("WT_WFC_GP_PORT", kDefaultGpPort), Port("WT_WFC_GPSP_PORT", kDefaultGpspPort), Port("WT_GTS_PORT", kDefaultGtsPort), LoadMetricsPort(),
      UnsignedLimit("WT_WFC_NAS_CONNECTIONS", connections, kMaximumConnections),
      UnsignedLimit("WT_WFC_GP_CONNECTIONS", connections, kMaximumConnections),
      UnsignedLimit("WT_WFC_GPSP_CONNECTIONS", connections, kMaximumConnections),
      UnsignedLimit("WT_WFC_MESSAGES_PER_SECOND", kDefaultMessageRate, kMaximumMessageRate),
      UnsignedLimit("WT_WFC_LOGINS_PER_SECOND", kDefaultLoginsPerSecond, kMaximumLoginsPerSecond),
      UnsignedLimit("WT_WFC_KEEPALIVE_MS", kDefaultKeepaliveMs, kMaxKeepaliveMs),
      UnsignedLimit("WT_WFC_GTS_LOGIN_SECONDS", kGtsLoginWindowSeconds, kGtsLoginWindowSeconds),
      proxy == "1", Environment("WT_WFC_PROXY_PEERS", "")};
  if (std::chrono::milliseconds(config.keepalive_ms) * 2 > std::chrono::seconds(config.gts_login_seconds))
    throw std::invalid_argument("WFC keepalive must fit twice within the GTS login window");
  if (config.service_host.empty() || config.service_host.size() > kMaxHostLength ||
      config.service_host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
    throw std::invalid_argument("invalid WFC service host");
  return config;
}

unsigned LoadSubmissionWorkers() {
  const auto workers = Environment("WT_SUBMISSION_WORKERS", "");
  if (workers.empty() && !std::getenv("WT_SUBMISSION_WORKERS")) return kDefaultSubmissionWorkers;
  unsigned value = 0;
  const auto parsed = std::from_chars(workers.data(), workers.data() + workers.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != workers.data() + workers.size() || value < 1 || value > kMaximumSubmissionWorkers)
    throw std::invalid_argument("WT_SUBMISSION_WORKERS must be between 1 and 16");
  return value;
}

unsigned LoadValidatorWorkers() {
  // WorkerRunner accepts a single digit, and treats an empty value as its default.
  const auto workers = Environment("WT_VALIDATOR_WORKERS", "");
  if (workers.empty()) return kDefaultValidatorWorkers;
  if (workers.size() != 1 || workers.front() < '1' || workers.front() > '0' + static_cast<int>(kMaximumValidatorWorkers))
    throw std::invalid_argument("WT_VALIDATOR_WORKERS must be between 1 and 8");
  return static_cast<unsigned>(workers.front() - '0');
}

ServerConfig LoadServerConfig() {
  ServerConfig config{Environment("WT_HTTP_ADDRESS", "0.0.0.0"), HttpPort(),
                      Environment("WT_GRPC_ADDRESS", "127.0.0.1:50051"),
                      std::nullopt, std::nullopt, std::nullopt};
  PrivateAddress(config.grpc_address, true);
  if (const char *target = std::getenv("WT_GRPC_TARGET")) {
    config.grpc_target = target;
  }
  if (const char *target = std::getenv("WT_TRADE_TARGET")) {
    PrivateAddress(target, false);
    config.trade_target = target;
  }
  const char *certificate = std::getenv("WT_TLS_CERTIFICATE");
  const char *key = std::getenv("WT_TLS_PRIVATE_KEY");
  config.enrollments_per_hour = UnsignedLimit("WT_ENROLLMENTS_PER_HOUR", kDefaultEnrollmentsPerHour);
  config.enrollments_per_network = UnsignedLimit("WT_ENROLLMENTS_PER_NETWORK", kDefaultEnrollmentsPerNetwork);
  if (certificate || key) {
    if (!certificate || !key || !*certificate || !*key) throw std::invalid_argument("both TLS credential files are required");
    config.tls = TlsFiles{certificate, key};
  }
  config.metrics_port = LoadMetricsPort();
  config.submission_workers = LoadSubmissionWorkers();
  return config;
}

BackendConfig LoadBackendConfig() {
  BackendConfig config{Environment("WT_BACKEND_ADDRESS", "127.0.0.1:50053"), Required("DSWT_DATABASE_URL"),
      Environment("WT_LEGALITY_TARGET", "127.0.0.1:50052"), Required("WT_LEGALITY_POLICY")};
  PrivateAddress(config.address, true);
  PrivateAddress(config.legality_address, false);
  config.validator_workers = LoadValidatorWorkers();
  config.metrics_port = LoadMetricsPort();
  config.submission_workers = LoadSubmissionWorkers();
  return config;
}

MatcherConfig LoadMatcherConfig() {
  MatcherConfig config{Required("DSWT_DATABASE_URL")};
  config.metrics_port = LoadMetricsPort();
  const auto workers = Environment("WT_MATCHER_WORKERS", "1");
  const auto parsed = std::from_chars(workers.data(), workers.data() + workers.size(), config.workers);
  if (parsed.ec != std::errc{} || parsed.ptr != workers.data() + workers.size() || config.workers < 1 || config.workers > kMaximumMatcherWorkers)
    throw std::invalid_argument("WT_MATCHER_WORKERS must be between 1 and 8");
  return config;
}

} // namespace dswt::server
