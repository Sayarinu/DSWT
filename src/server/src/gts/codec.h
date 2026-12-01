#pragma once

#include "dswt/server/gts_store.h"
#include <optional>
#include <string_view>

namespace dswt::server::gts {
inline constexpr unsigned kMaxAgeSeconds = 120;
inline constexpr std::size_t kWorkSize = 432;
std::string NewChallengeKey(std::string_view configured);
std::string Challenge(std::string_view key, GtsProfile, std::string_view path, std::uint32_t now);
std::optional<std::uint32_t> Verify(std::string_view key, GtsProfile, std::string_view path, std::string_view hash,
                                    std::uint32_t now);
std::string Decode(GtsProfile, std::string encoded);
std::string Frame(GtsGeneration, std::string body);
} // namespace dswt::server::gts
