#include "config.h"

#include "dswt/server/config.h"

#include <boost/asio/ip/address_v4.hpp>

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace dswt::server::dns {
namespace {
constexpr unsigned kDefaultRate = 8, kMaximumRate = 1024, kDefaultPort = 5353;

unsigned Setting(const char *name, unsigned fallback, unsigned maximum, unsigned minimum = 1) {
  const char *text = std::getenv(name);
  if (!text) return fallback;
  const std::string_view view(text);
  unsigned value = 0;
  const auto [end, error] = std::from_chars(view.data(), view.data() + view.size(), value);
  if (error != std::errc{} || end != view.data() + view.size() || value < minimum || value > maximum)
    throw std::invalid_argument(std::string("invalid ") + name);
  return value;
}

std::uint16_t Port(const char *name, unsigned fallback) {
  return static_cast<std::uint16_t>(Setting(name, fallback, UINT16_MAX, 0));
}

Ipv4 TargetAddress() {
  const char *text = std::getenv("WT_DNS_IPV4");
  if (!text || !*text) throw std::invalid_argument("WT_DNS_IPV4 is required");
  boost::system::error_code error;
  const auto address = boost::asio::ip::make_address_v4(text, error);
  if (error) throw std::invalid_argument("invalid WT_DNS_IPV4");
  return address.to_bytes();
}
} // namespace

Config LoadConfig() {
  const char *address = std::getenv("WT_DNS_ADDRESS");
  return {address ? address : "127.0.0.1", Port("WT_DNS_PORT", kDefaultPort), server::LoadMetricsPort(), TargetAddress(),
          Setting("WT_DNS_QUERIES_PER_SECOND", kDefaultRate, kMaximumRate)};
}

} // namespace dswt::server::dns
