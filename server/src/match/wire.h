#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace dswt::match {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Fields = std::map<std::string, std::string, std::less<>>;
using namespace std::string_view_literals;

struct Game {
  std::string_view name, key;
  unsigned nat_version;
};

// Friend-room namespaces from pokeplatinum/src/nintendo_wfc/main.c and
// pokebw2/src/ov011/{dwc_rapcommon.c,dwc_rap.c} (DWC_InitForProduction and DWC_InitFriendsMatch).
inline constexpr std::array kGames{
    Game{"pokemondpds", "1vTlwb", 2}, Game{"syachi2ds", "tXH2sN", 4}};
inline const Game *FindGame(std::string_view name) {
  for (const auto &game : kGames) if (game.name == name) return &game;
  return nullptr;
}

inline constexpr unsigned kByteBits = 8;
inline constexpr unsigned kWordBytes = 4;
inline constexpr unsigned kEndpointBytes = 6;
inline constexpr unsigned kMaxDatagram = 1400;
inline constexpr unsigned kMaxBrowserFrame = 2048;
inline constexpr unsigned kMaxIdentifierBytes = 32;
inline constexpr unsigned kMaxFieldValue = 255;
inline constexpr unsigned kMaxFields = 64;
struct InvalidPacket {};

class Reader {
public:
  explicit Reader(std::string_view bytes) : rest_(bytes) {}
  std::string_view Take(std::size_t n) {
    if (n > rest_.size()) throw InvalidPacket{};
    auto s = rest_.substr(0, n);
    rest_.remove_prefix(n);
    return s;
  }
  unsigned Byte() { return static_cast<unsigned char>(Take(1).front()); }
  std::uint32_t Number(unsigned width, bool little = false) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i) {
      const unsigned shift = kByteBits * (little ? i : width - i - 1);
      value |= static_cast<std::uint32_t>(Byte()) << shift;
    }
    return value;
  }
  std::string_view Text(std::size_t limit) {
    auto n = rest_.find('\0');
    if (n > limit) throw InvalidPacket{};
    auto s = Take(n);
    Take(1);
    return s;
  }
  std::string_view Rest() const { return rest_; }
  void End() const { if (!rest_.empty()) throw InvalidPacket{}; }
private:
  std::string_view rest_;
};

inline void PutNumber(std::string &out, std::uint32_t value, unsigned width) {
  while (width) out.push_back(static_cast<char>(value >> (--width * kByteBits)));
}
inline void PutText(std::string &out, std::string_view value) {
  out.append(value).push_back('\0');
}
inline bool FieldName(std::string_view name) {
  return !name.empty() && name.size() <= kMaxFieldValue &&
         name.find_first_of("\0\\"sv) == std::string_view::npos;
}
struct Endpoint {
  std::uint32_t ip;
  std::uint16_t port;
  auto operator<=>(const Endpoint &) const = default;
  void Append(std::string &out) const {
    PutNumber(out, ip, kWordBytes);
    PutNumber(out, port, sizeof(port));
  }
};
using Send = std::function<void(Endpoint, std::string_view)>;
} // namespace dswt::match
