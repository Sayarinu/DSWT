#include "protocol.h"

#include <algorithm>
#include <cstdint>

namespace dswt::server::dns {
namespace {
constexpr std::size_t kHeaderBytes = 12, kQuestionBytes = 4;
constexpr std::size_t kQuestionCount = 4, kAnswerCount = 6, kAuthorityCount = 8, kAdditionalCount = 10;
constexpr std::size_t kMaxNameBytes = 255, kMaxLabelBytes = 63;
constexpr unsigned kByteBits = 8;
constexpr std::uint16_t kResponse = 0x8000, kAuthoritative = 0x0400, kOpcode = 0x7800;
constexpr std::uint16_t kRecursionDesired = 0x0100, kCheckingDisabled = 0x0010;
constexpr unsigned kCompression = 0xc0, kPointerOffsetMask = 0x3f;
constexpr std::uint16_t kAnswerName = 0xc00c;
constexpr std::uint16_t kTypeA = 1, kClassIn = 1;
constexpr std::uint32_t kTtl = 60;
enum Rcode : std::uint16_t { NoError = 0, FormErr = 1, NotImp = 4, NxDomain = 3, Refused = 5 };

constexpr std::array kNames{
    std::string_view{"conntest.nintendowifi.net"},
    std::string_view{"nas.nintendowifi.net"},
    std::string_view{"gamestats2.gs.nintendowifi.net"},
    std::string_view{"gpcm.gs.nintendowifi.net"},
    std::string_view{"gpsp.gs.nintendowifi.net"},
    std::string_view{"pkvldtprod.nintendo.co.jp"},
    std::string_view{"pokemondpds.available.gs.nintendowifi.net"},
    std::string_view{"pokemondpds.master.gs.nintendowifi.net"},
    std::string_view{"pokemondpds.ms4.gs.nintendowifi.net"},
    std::string_view{"pokemondpds.natneg1.gs.nintendowifi.net"},
    std::string_view{"pokemondpds.natneg2.gs.nintendowifi.net"},
    std::string_view{"syachi2ds.available.gs.nintendowifi.net"},
    std::string_view{"syachi2ds.master.gs.nintendowifi.net"},
    std::string_view{"syachi2ds.ms10.gs.nintendowifi.net"},
    std::string_view{"syachi2ds.natneg1.gs.nintendowifi.net"},
    std::string_view{"syachi2ds.natneg2.gs.nintendowifi.net"},
    std::string_view{"syachi2ds.natneg3.gs.nintendowifi.net"},
};

unsigned Byte(std::string_view packet, std::size_t offset) { return static_cast<unsigned char>(packet[offset]); }
std::uint16_t Number(std::string_view packet, std::size_t offset) {
  return static_cast<std::uint16_t>((Byte(packet, offset) << kByteBits) | Byte(packet, offset + 1));
}
void Put16(std::string &packet, std::uint16_t value) {
  packet.push_back(static_cast<char>(value >> kByteBits));
  packet.push_back(static_cast<char>(value));
}
void Put32(std::string &packet, std::uint32_t value) {
  Put16(packet, static_cast<std::uint16_t>(value >> (2 * kByteBits)));
  Put16(packet, static_cast<std::uint16_t>(value));
}

std::string Header(std::string_view query, std::uint16_t rcode, bool authoritative) {
  std::string packet;
  packet.reserve(kHeaderBytes);
  packet.append(query.substr(0, 2));
  const auto request = query.size() >= 4 ? Number(query, 2) : 0;
  Put16(packet, kResponse | (request & (kOpcode | kRecursionDesired | kCheckingDisabled)) |
                    (authoritative ? kAuthoritative : 0) | rcode);
  packet.append(kHeaderBytes - 2 * sizeof(std::uint16_t), '\0');
  return packet;
}

Response Error(std::string_view query, std::uint16_t rcode, Result result) {
  if (query.size() < 2) return {{}, Result::Dropped};
  return {Header(query, rcode, false), result};
}

bool ReadName(std::string_view packet, std::size_t &offset, std::string &name) {
  std::array<bool, kMaxMessage> pointed{};
  std::size_t cursor = offset, next = 0, expanded = 1;
  bool jumped = false;
  for (;;) {
    if (cursor >= packet.size()) return false;
    const auto length = Byte(packet, cursor);
    if ((length & kCompression) == kCompression) {
      if (cursor + 1 >= packet.size()) return false;
      const auto target = ((length & kPointerOffsetMask) << kByteBits) | Byte(packet, cursor + 1);
      if (target >= packet.size() || pointed[target]) return false;
      pointed[target] = true;
      if (!jumped) next = cursor + 2;
      jumped = true;
      cursor = target;
      continue;
    }
    if (length & kCompression) return false;
    ++cursor;
    if (length == 0) {
      offset = jumped ? next : cursor;
      return true;
    }
    if (length > kMaxLabelBytes || cursor + length > packet.size()) return false;
    expanded += length + 1;
    if (expanded > kMaxNameBytes) return false;
    if (!name.empty()) name.push_back('.');
    for (std::size_t end = cursor + length; cursor < end; ++cursor) {
      auto byte = Byte(packet, cursor);
      if (byte == '.' || byte == '\\') name.push_back('\\');
      if (byte >= 'A' && byte <= 'Z') byte += 'a' - 'A';
      name.push_back(static_cast<char>(byte));
    }
  }
}

bool Listed(std::string_view name) { return std::find(kNames.begin(), kNames.end(), name) != kNames.end(); }
bool InZone(std::string_view name, std::string_view zone) {
  if (name == zone) return true;
  if (name.size() <= zone.size() + 1 || !name.ends_with(zone)) return false;
  const auto separator = name.size() - zone.size() - 1;
  std::size_t escapes = 0;
  while (separator > escapes && name[separator - escapes - 1] == '\\') ++escapes;
  return name[separator] == '.' && escapes % 2 == 0;
}

Response QuestionResponse(std::string_view query, std::uint16_t rcode, Result result, bool authoritative) {
  auto packet = Header(query, rcode, authoritative);
  packet[kQuestionCount] = 0;
  packet[kQuestionCount + 1] = 1;
  packet.append(query.substr(kHeaderBytes));
  return {std::move(packet), result};
}
} // namespace

Response Resolve(std::string_view query, const Ipv4 &ipv4) {
  if (query.size() < 2) return {{}, Result::Dropped};
  if (query.size() < kHeaderBytes || query.size() > kMaxMessage) return Error(query, FormErr, Result::FormErr);
  const auto flags = Number(query, 2);
  if (flags & kResponse) return Error(query, FormErr, Result::FormErr);
  if (flags & kOpcode) return Error(query, NotImp, Result::NotImp);
  if (Number(query, kQuestionCount) != 1 || Number(query, kAnswerCount) || Number(query, kAuthorityCount) ||
      Number(query, kAdditionalCount))
    return Error(query, FormErr, Result::FormErr);

  std::size_t offset = kHeaderBytes;
  std::string name;
  if (!ReadName(query, offset, name) || offset > query.size() || query.size() - offset != kQuestionBytes)
    return Error(query, FormErr, Result::FormErr);
  const auto type = Number(query, offset), klass = Number(query, offset + 2);
  if (Listed(name)) {
    if (type != kTypeA || klass != kClassIn) return QuestionResponse(query, NoError, Result::NoData, true);
    auto response = QuestionResponse(query, NoError, Result::Answer, true);
    response.packet[kAnswerCount + 1] = 1;
    Put16(response.packet, kAnswerName);
    Put16(response.packet, kTypeA);
    Put16(response.packet, kClassIn);
    Put32(response.packet, kTtl);
    Put16(response.packet, ipv4.size());
    response.packet.append(reinterpret_cast<const char *>(ipv4.data()), ipv4.size());
    return response;
  }
  if (InZone(name, "nintendowifi.net") || InZone(name, "nintendo.co.jp"))
    return QuestionResponse(query, NxDomain, Result::NxDomain, true);
  return QuestionResponse(query, Refused, Result::Refused, false);
}

Response RateLimited(std::string_view query) { return Error(query, Refused, Result::RateLimited); }

} // namespace dswt::server::dns
