#include "browser.h"
#include "cipher.h"
#include "filter.h"

#include <arpa/inet.h>
#include <charconv>

namespace dswt::match {
namespace {
constexpr unsigned kListRequest = 0, kForwardRequest = 2;
constexpr std::uint16_t kDefaultPort = 0; // all records include an explicit port
constexpr auto kEndOfList = "\0\xff\xff\xff\xff"sv;
constexpr unsigned kEncodingVersion = 3;
constexpr unsigned kNoList = 2, kAlternateSource = 8, kLimitCount = 128;
constexpr unsigned kMaxResults = 128, kMaxFieldList = 256, kMaxRequestedKeys = 40;
constexpr unsigned kMaxResponse = 64 * 1024;
constexpr unsigned kPublicPort = 16, kPrivateIp = 2, kPrivatePort = 32, kNegotiate = 4, kHasKeys = 64;
constexpr unsigned kInlineString = 255;

std::vector<std::string_view> FieldList(std::string_view text) {
  std::vector<std::string_view> names;
  while (!text.empty()) {
    if (text.front() != '\\') throw InvalidPacket{};
    text.remove_prefix(1);
    auto end = text.find('\\');
    auto name = text.substr(0, end);
    if (names.size() == kMaxRequestedKeys || !FieldName(name) ||
        std::find(names.begin(), names.end(), name) != names.end()) throw InvalidPacket{};
    names.push_back(name);
    text.remove_prefix(name.size());
  }
  return names;
}

std::optional<Endpoint> PrivateAddress(const Fields &fields) {
  auto ip = fields.find("localip0"), port = fields.find("localport");
  if (ip == fields.end() || port == fields.end()) return {};
  in_addr addr{};
  std::uint16_t n = 0;
  const auto &s = port->second;
  auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (error != std::errc{} || end != s.data() + s.size() || !n ||
      inet_pton(AF_INET, ip->second.c_str(), &addr) != 1 || !addr.s_addr) return {};
  return Endpoint{ntohl(addr.s_addr), n};
}

std::string Record(Endpoint ep, const Advertisement &ad, const std::vector<std::string_view> &names) {
  auto local = PrivateAddress(ad.fields);
  unsigned flags = kPublicPort | kHasKeys;
  if (local) flags |= kPrivateIp | kPrivatePort;
  auto nat = ad.fields.find("natneg");
  if (nat != ad.fields.end() && nat->second == "1") flags |= kNegotiate;
  std::string out(1, static_cast<char>(flags));
  ep.Append(out);
  if (local) local->Append(out);
  for (auto name : names) {
    auto it = ad.fields.find(name);
    out.push_back(static_cast<char>(kInlineString));
    PutText(out, it == ad.fields.end() ? ""sv : std::string_view(it->second));
  }
  return out;
}
} // namespace

std::string Browser::Request(std::string_view frame, std::uint32_t source_ip, Registry &registry,
                             Time now, const Send &send, std::uint64_t &query_count) {
  Reader r(frame);
  if (frame.size() > kMaxBrowserFrame || r.Number(2) != frame.size()) throw InvalidPacket{};
  auto command = r.Byte();
  if (command == kForwardRequest) {
    if (!game) throw InvalidPacket{};
    Endpoint ep{r.Number(kWordBytes), static_cast<std::uint16_t>(r.Number(2))};
    registry.Forward(*game, ep, r.Rest(), now, send);
    return {};
  }
  if (command != kListRequest || r.Byte() != 1 || r.Byte() != kEncodingVersion) throw InvalidPacket{};
  r.Take(kWordBytes); // little-endian game revision
  auto query_game = FindGame(r.Text(kMaxIdentifierBytes));
  if (!query_game || FindGame(r.Text(kMaxIdentifierBytes)) != query_game) throw InvalidPacket{};
  std::string challenge(r.Take(kChallengeBytes));
  Filter filter(r.Text(kMaxFilterBytes));
  auto names = FieldList(r.Text(kMaxFieldList));
  auto options = r.Number(kWordBytes);
  if (options & kAlternateSource) r.Take(kWordBytes); // the observed address is authoritative
  auto limit = options & kLimitCount ? std::min(kMaxResults, r.Number(kWordBytes, true)) : kMaxResults;
  r.End();
  game = query_game;
  ++query_count;
  std::string body;
  PutNumber(body, source_ip, kWordBytes);
  PutNumber(body, kDefaultPort, sizeof(kDefaultPort));
  if (!(options & kNoList)) {
    body.push_back(static_cast<char>(names.size()));
    for (auto name : names) {
      body.push_back(0); // string key
      PutText(body, name);
    }
    body.push_back(0); // no common values
    for (const auto &[ep, ad] : registry.Sessions()) {
      if (!limit) break;
      if (ad.game != game || ad.expires <= now || !filter.Matches(ad.fields)) continue;
      auto record = Record(ep, ad, names);
      if (body.size() + record.size() > kMaxResponse) break;
      body += record;
      --limit;
    }
    body.append(kEndOfList);
  }
  return EncryptList(*game, challenge, RandomBytes(kSaltBytes), std::move(body));
}
} // namespace dswt::match
