#include <climits>
#include "hex_digits.h"
#include "trade_encoding.h"
#include "dswt/server/wire_layout.h"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace dswt::server::detail {
namespace {
constexpr unsigned kPartySize = 6, kMaxLevel = 100;
constexpr int kRandomIdentifierAttempts = 8;
} // namespace

bool NonzeroBytes(std::string_view bytes, std::size_t size) {
  return bytes.size() == size && std::any_of(bytes.begin(), bytes.end(), [](char c) { return c != 0; });
}

bool CanonicalShape(std::string_view bytes) {
  if (bytes.size() != wire::kPk4Size || bytes[wire::kPk4Sanity] != 0 || bytes[wire::kPk4Sanity + 1] != 0 ||
      bytes.substr(wire::kPk4Unused, wire::kPk4UnusedSize).find_first_not_of('\0') != std::string_view::npos)
    return false;
  auto word = [&](std::size_t offset) {
    return static_cast<unsigned char>(bytes[offset]) |
           (static_cast<unsigned char>(bytes[offset + 1]) << CHAR_BIT);
  };
  unsigned sum = 0;
  for (std::size_t offset = wire::kPk4Blocks; offset < bytes.size(); offset += 2) sum += word(offset);
  return (sum & UINT16_MAX) == static_cast<unsigned>(word(wire::kPk4Checksum));
}

bool FriendCode(std::string_view code) {
  return code.size() == wire::kFriendCodeSize && code.find_first_not_of("0123456789abcdef") == code.npos;
}

bool FriendWrites(v1::FriendAction action) {
  return action != v1::FRIEND_INSPECT && action != v1::FRIEND_RECOVER;
}

bool FriendShape(const v1::FriendRequest &r) {
  const auto action = r.action();
  const bool no_code = action == v1::FRIEND_CREATE || action == v1::FRIEND_RECOVER;
  if (action < v1::FRIEND_CREATE || action > v1::FRIEND_RECOVER ||
      (no_code ? !r.code().empty() : !FriendCode(r.code())) ||
      FriendWrites(action) != (r.context().counter() != 0) || r.context().counter() == UINT64_MAX) return false;
  if (r.trainer().size() != ((action == v1::FRIEND_CREATE || action == v1::FRIEND_JOIN) ? wire::kFriendTrainerSize : 0)) return false;
  if (action == v1::FRIEND_OFFER)
    return !r.allow_custom() && r.slot() < kPartySize && r.level() && r.level() <= kMaxLevel && CanonicalShape(r.preview());
  return r.preview().empty() && !r.slot() && !r.level() &&
      (!r.allow_custom() || action == v1::FRIEND_CREATE || action == v1::FRIEND_JOIN);
}

bool FriendViewShape(std::string_view view, const v1::FriendRequest &request) {
  if (view.size() != wire::kFriendViewSize) return false;
  if (view.find_first_not_of('\0') == view.npos)
    return request.action() == v1::FRIEND_CANCEL || request.action() == v1::FRIEND_RECOVER;
  const auto code = view.substr(0, wire::kFriendCodeSize);
  enum Field { Paired = wire::kFriendCodeSize, Slot, Level, Mode, Pokemon };
  const auto slot = static_cast<unsigned char>(view[Slot]), level = static_cast<unsigned char>(view[Level]);
  const auto peer = view.substr(Pokemon, wire::kPk4Size);
  return request.action() != v1::FRIEND_CANCEL && FriendCode(code) && (request.code().empty() || request.code() == code)
      && static_cast<unsigned char>(view[Paired]) <= 1 && static_cast<unsigned char>(view[Mode]) <= 1
      && (view[Paired] || view.substr(Pokemon + wire::kPk4Size).find_first_not_of('\0') == view.npos)
      && slot <= kPartySize && level <= kMaxLevel && (!slot || view[Paired])
      && (level ? view[Paired] && CanonicalShape(peer) : peer.find_first_not_of('\0') == peer.npos);
}

std::string HexBytes(std::string_view bytes) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes.size() * 2);
  for (unsigned char value : bytes) {
    result += digits[value >> kNibbleBits];
    result += digits[value & kNibbleMask];
  }
  return result;
}

std::string UnhexBytes(std::string_view hex) {
  auto nibble = [](char c) -> unsigned char {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + kHexLetterBase;
    throw std::runtime_error("invalid stored binary value");
  };
  if (hex.size() % 2 != 0) throw std::runtime_error("invalid stored binary size");
  std::string result;
  result.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2)
    result += static_cast<char>(nibble(hex[i]) * kHexRadix + nibble(hex[i + 1]));
  return result;
}

std::uint64_t Unsigned(std::string_view decimal) {
  std::uint64_t result = 0;
  auto parsed = std::from_chars(decimal.data(), decimal.data() + decimal.size(), result);
  if (parsed.ec != std::errc{} || parsed.ptr != decimal.data() + decimal.size())
    throw std::runtime_error("invalid stored counter");
  return result;
}

std::string HashBytes(std::string_view bytes) {
  std::string digest(wire::kDigestSize, '\0');
  std::size_t length = 0;
  if (EVP_Q_digest(nullptr, "SHA256", nullptr, bytes.data(), bytes.size(),
                   reinterpret_cast<unsigned char *>(digest.data()), &length) != 1 || length != wire::kDigestSize)
    throw std::runtime_error("digest unavailable");
  return digest;
}

std::string RandomIdentifier() {
  for (int attempt = 0; attempt < kRandomIdentifierAttempts; ++attempt) {
    std::string id(wire::kIdSize, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(id.data()), wire::kIdSize) != 1)
      throw std::runtime_error("identifier randomness unavailable");
    if (NonzeroBytes(id, wire::kIdSize)) return id;
  }
  throw std::runtime_error("identifier allocation unavailable");
}

void AppendUnsigned(std::string &bytes, std::uint64_t value, std::size_t width) {
  for (std::size_t i = 0; i < width; ++i) {
    bytes += static_cast<char>(value & UCHAR_MAX);
    value >>= CHAR_BIT;
  }
}

std::string MutationHash(unsigned char opcode, const v1::MutationContext &context,
                          std::string_view body) {
  std::string frame = "WTDS";
  frame += '\1';
  frame += static_cast<char>(opcode);
  AppendUnsigned(frame, body.size(), 2);
  frame += context.operation_id();
  frame += context.auth().save_id();
  AppendUnsigned(frame, context.counter(), sizeof(std::uint64_t));
  frame += body;
  return HashBytes(frame);
}

std::string EncodeOutcome(std::uint64_t sequence, const v1::TradeSnapshot &snapshot) {
  auto fixed = [](std::string_view field, std::size_t size) {
    if (field.empty()) return std::string(size, '\0');
    if (field.size() != size) throw std::runtime_error("invalid stored snapshot");
    return std::string(field);
  };
  std::string bytes;
  AppendUnsigned(bytes, sequence, sizeof(std::uint64_t));
  bytes += fixed(snapshot.trade_id(), wire::kIdSize);
  bytes += static_cast<char>(snapshot.state());
  bytes += static_cast<char>(snapshot.delivery_kind());
  bytes += fixed(snapshot.offered_asset_id(), wire::kIdSize);
  bytes += fixed(snapshot.offered_sha256(), wire::kDigestSize);
  bytes += fixed(snapshot.received_asset_id(), wire::kIdSize);
  bytes += fixed(snapshot.received_sha256(), wire::kDigestSize);
  bytes += fixed(snapshot.receipt_id(), wire::kIdSize);
  AppendUnsigned(bytes, snapshot.last_event(), sizeof(std::uint64_t));
  return bytes;
}

void DecodeOutcome(std::string_view bytes, v1::MutationReply &reply) {
  if (bytes.size() != wire::kOutcomeSize) throw std::runtime_error("invalid stored outcome");
  auto take = [&](std::size_t count) {
    auto value = bytes.substr(0, count);
    bytes.remove_prefix(count);
    return std::string(value);
  };
  auto number = [&](std::size_t count) {
    std::uint64_t value = 0;
    auto part = take(count);
    for (std::size_t i = 0; i < count; ++i)
      value |= static_cast<std::uint64_t>(static_cast<unsigned char>(part[i])) << (CHAR_BIT * i);
    return value;
  };
  auto field = [&](std::size_t size) {
    auto value = take(size);
    return NonzeroBytes(value, size) ? value : std::string{};
  };
  reply.set_operation_event(number(sizeof(std::uint64_t)));
  auto *snapshot = reply.mutable_outcome();
  snapshot->set_trade_id(field(wire::kIdSize));
  snapshot->set_state(static_cast<v1::TradeState>(number(1)));
  snapshot->set_delivery_kind(static_cast<v1::DeliveryKind>(number(1)));
  snapshot->set_offered_asset_id(field(wire::kIdSize));
  snapshot->set_offered_sha256(take(wire::kDigestSize));
  snapshot->set_received_asset_id(field(wire::kIdSize));
  auto received_hash = take(wire::kDigestSize);
  if (!snapshot->received_asset_id().empty()) snapshot->set_received_sha256(received_hash);
  snapshot->set_receipt_id(field(wire::kIdSize));
  snapshot->set_last_event(number(sizeof(std::uint64_t)));
}

} // namespace dswt::server::detail
