#pragma once
#include "registry.h"

namespace dswt::match {
// One browser connection retains its game namespace for subsequent forwards.
struct Browser {
  const Game *game = nullptr;
  std::string Request(std::string_view frame, std::uint32_t source_ip, Registry &registry,
                      Time now, const Send &send, std::uint64_t &query_count);
};
} // namespace dswt::match
