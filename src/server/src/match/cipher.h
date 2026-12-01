#pragma once
#include "wire.h"

namespace dswt::match {
inline constexpr std::size_t kChallengeBytes = 8;
inline constexpr std::size_t kSaltBytes = 16;
std::string RandomBytes(std::size_t count);
std::string QrProof(const Game &game, std::string challenge);
std::string EncryptList(const Game &game, std::string challenge, std::string_view salt, std::string body);
} // namespace dswt::match
