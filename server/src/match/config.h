#pragma once
#include <cstdint>
#include <string>

namespace dswt::match {
struct Config {
  std::string address, probe_address;
  std::uint16_t qr_port, nat_port, browser_port, metrics_port;
  unsigned sessions, connections, rate;
};
Config LoadConfig();
} // namespace dswt::match
