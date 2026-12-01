#include "config.h"
#include "dswt/server/config.h"

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace dswt::match {
namespace {
constexpr unsigned kQrPort = 27900, kNatPort = 27901, kBrowserPort = 28910;
constexpr unsigned kSessions = 1024, kConnections = 64, kRate = 128;
constexpr unsigned kMaxSessions = 4096, kMaxConnections = 256, kMaxRate = 1024;

unsigned Setting(const char *name, unsigned fallback, unsigned maximum, unsigned minimum = 1) {
  const char *text = std::getenv(name);
  if (!text) return fallback;
  std::string_view s(text);
  unsigned n = 0;
  auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (error != std::errc{} || end != s.data() + s.size() || n < minimum || n > maximum)
    throw std::invalid_argument(std::string("invalid ") + name);
  return n;
}
std::uint16_t Port(const char *name, unsigned fallback) {
  return static_cast<std::uint16_t>(Setting(name, fallback, UINT16_MAX, 0));
}
} // namespace

Config LoadConfig() {
  const char *address = std::getenv("WT_MATCH_ADDRESS");
  const char *probe = std::getenv("WT_MATCH_PROBE_ADDRESS");
  return {address ? address : "127.0.0.1", probe ? probe : "",
          Port("WT_MATCH_QR_PORT", kQrPort), Port("WT_MATCH_NAT_PORT", kNatPort),
          Port("WT_MATCH_BROWSER_PORT", kBrowserPort), server::LoadMetricsPort(),
          Setting("WT_MATCH_SESSIONS", kSessions, kMaxSessions),
          Setting("WT_MATCH_CONNECTIONS", kConnections, kMaxConnections),
          Setting("WT_MATCH_RATE", kRate, kMaxRate)};
}
} // namespace dswt::match
