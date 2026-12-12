#pragma once

#include "protocol.h"

#include <cstdint>
#include <string>

namespace dswt::server::dns {

struct Config {
  std::string address;
  std::uint16_t port, metrics_port;
  Ipv4 ipv4;
  unsigned queries_per_second;
};

Config LoadConfig();

} // namespace dswt::server::dns
