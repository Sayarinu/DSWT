#include "registry.h"
#include "cipher.h"

#include <bit>
#include <openssl/hmac.h>
#include <stdexcept>

namespace dswt::match {
namespace {
enum Packet { Query = 0, Challenge = 1, Heartbeat = 3, ClientMessage = 6, MessageAck, KeepAlive, Available, Registered };
constexpr auto kSessionLife = std::chrono::seconds(180);
constexpr auto kProofLife = std::chrono::seconds(30);
constexpr unsigned kMaxPendingHeartbeats = 64;
constexpr auto kHeartbeatCacheLife = std::chrono::seconds(30);
constexpr auto kRetry = std::chrono::seconds(1);
constexpr unsigned kAttempts = 3, kQueuedPerConsole = 8;
constexpr unsigned kProofBytes = 40; // QR2 encodes the 30-byte ASCII challenge in base64
constexpr unsigned kSecretBytes = 32;
constexpr unsigned kExtraSections = 2;
constexpr auto kServerKeysQuery = "\xff\0\0"sv;
constexpr unsigned kMaxForward = 512;
constexpr unsigned kNibbleBits = 4, kNibbleMask = 15;
constexpr unsigned kNonceBytes = 8;

std::string Header(unsigned type, std::uint32_t id) {
  std::string header("\xfe\xfd", 2);
  header.push_back(static_cast<char>(type));
  PutNumber(header, id, kWordBytes);
  return header;
}

std::string MakeChallenge(const std::string &secret, Endpoint from, std::uint32_t instance,
                          std::uint64_t bucket, const Game &game) {
  std::string message;
  from.Append(message);
  PutNumber(message, instance, sizeof(instance));
  PutNumber(message, bucket >> (kByteBits * kWordBytes), kWordBytes);
  PutNumber(message, static_cast<std::uint32_t>(bucket), kWordBytes);
  message.append(game.name);
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
            reinterpret_cast<const unsigned char *>(message.data()), message.size(), digest.data(), nullptr))
    throw std::runtime_error("QR2 challenge HMAC failed");
  std::string bytes(reinterpret_cast<const char *>(digest.data()), kNonceBytes);
  bytes.push_back(0); // QR2 backend options precede the hexadecimal public endpoint.
  from.Append(bytes);
  constexpr char digits[] = "0123456789ABCDEF";
  std::string result;
  for (unsigned char b : bytes) {
    result.push_back(digits[b >> kNibbleBits]);
    result.push_back(digits[b & kNibbleMask]);
  }
  return result;
}

const Game *Verify(const std::string &secret, Endpoint from, std::uint32_t instance,
                   std::uint64_t bucket, std::string_view proof) {
  if (proof.size() != kProofBytes) return nullptr;
  for (auto period : {bucket, bucket - 1}) {
    for (const auto &game : kGames) {
      const auto expected = QrProof(game, MakeChallenge(secret, from, instance, period, game));
      if (CRYPTO_memcmp(proof.data(), expected.data(), kProofBytes) == 0) return &game;
    }
  }
  return nullptr;
}

bool SameConsole(const Advertisement &a, const Advertisement &b) {
  if (a.game != b.game || a.instance != b.instance) return false;
  auto pid = a.fields.find("dwc_pid"), other = b.fields.find("dwc_pid");
  return pid != a.fields.end() && other != b.fields.end() && !pid->second.empty() && pid->second == other->second;
}

Fields ReadFields(Reader &r) {
  Fields fields;
  for (;;) {
    auto name = r.Text(kMaxFieldValue);
    if (name.empty()) break;
    if (fields.size() == kMaxFields || !FieldName(name) ||
        !fields.emplace(name, r.Text(kMaxFieldValue)).second) throw InvalidPacket{};
  }
  // The optional player and team sections each have a count, column names,
  // then rows of NUL-terminated values. Only server fields are searchable.
  if (!r.Rest().empty()) {
    for (unsigned section = 0; section < kExtraSections; ++section) {
      auto rows = r.Number(sizeof(std::uint16_t));
      unsigned columns = 0;
      for (;;) {
        auto column = r.Text(kMaxFieldValue);
        if (column.empty()) break;
        if (!FieldName(column) || ++columns > kMaxFields) throw InvalidPacket{};
      }
      if (rows * columns > r.Rest().size()) throw InvalidPacket{};
      for (unsigned i = 0; i < rows * columns; ++i) r.Text(kMaxFieldValue);
    }
    r.End();
  }
  return fields;
}
} // namespace

Registry::Registry(unsigned capacity) : secret_(RandomBytes(kSecretBytes)), capacity_(capacity) {}

std::list<Registry::PendingHeartbeat>::iterator Registry::FindHeartbeat(Endpoint from, std::uint32_t instance) {
  return std::find_if(heartbeats_.begin(), heartbeats_.end(), [&](const PendingHeartbeat &entry) {
    return entry.from == from && entry.instance == instance;
  });
}

void Registry::Publish(Endpoint from, std::uint32_t instance, const Game *game, Fields fields, Time now) {
  std::string address;
  PutNumber(address, from.ip, kWordBytes);
  fields["publicip"] = std::to_string(std::bit_cast<std::int32_t>(Reader(address).Number(kWordBytes, true)));
  fields["publicport"] = std::to_string(from.port);
  auto current = sessions_.find(from);
  if (current != sessions_.end() && current->second.game == game &&
      current->second.instance == instance && current->second.expires > now) {
    current->second.fields = std::move(fields);
    current->second.expires = now + kSessionLife;
    return;
  }
  Advertisement fresh{game, instance, std::move(fields), now + kSessionLife, {}};
  std::erase_if(sessions_, [&](const auto &entry) {
    return entry.first != from && SameConsole(entry.second, fresh);
  });
  if (current != sessions_.end() || sessions_.size() < capacity_)
    sessions_.insert_or_assign(from, std::move(fresh));
}

void Registry::Receive(Endpoint from, std::string_view packet, Time now, const Send &send) {
  if (packet.size() > kMaxDatagram) return;
  Reader r(packet);
  unsigned type = r.Byte();
  auto instance = r.Number(kWordBytes);
  if (type == Available) {
    auto game = FindGame(r.Text(kMaxIdentifierBytes));
    r.End();
    if (game) send(from, Header(Available, 0));
    return;
  }
  auto current = sessions_.find(from);
  auto waiting = awaiting_fields_.find(from);
  const bool registered = current != sessions_.end() && current->second.instance == instance && current->second.expires > now;
  const bool verified = waiting != awaiting_fields_.end() && waiting->second.instance == instance && waiting->second.expires > now;
  const auto bucket = static_cast<std::uint64_t>(now.time_since_epoch() / kProofLife);
  if (type == Challenge) {
    auto proof = r.Text(kProofBytes);
    r.End();
    auto game = Verify(secret_, from, instance, bucket, proof);
    if (!game) return;
    if (registered && current->second.game == game) {
      send(from, Header(Registered, instance));
      return;
    }
    auto cached = FindHeartbeat(from, instance);
    if (cached != heartbeats_.end() && cached->game == game && cached->expires > now) {
      Publish(from, instance, game, std::move(cached->fields), now);
      heartbeats_.erase(cached);
      awaiting_fields_.erase(from);
      send(from, Header(Registered, instance));
      return;
    }
    if (waiting == awaiting_fields_.end() && awaiting_fields_.size() >= capacity_) return;
    awaiting_fields_.insert_or_assign(from, Verified{game, instance, now + kProofLife});
    send(from, Header(Registered, instance));
    // A proof still works after cache eviction. Both SDKs answer this query.
    send(from, Header(Query, instance).append(kServerKeysQuery));
    return;
  }
  if (type == Heartbeat || type == Query) {
    if (type == Query && !verified) return;
    auto fields = ReadFields(r);
    const Game *game = type == Query ? waiting->second.game : FindGame(fields["gamename"]);
    if (!game) return;
    if (type == Heartbeat && fields["statechanged"] == "2") {
      auto cached = FindHeartbeat(from, instance);
      if (cached != heartbeats_.end() && cached->game == game) heartbeats_.erase(cached);
      if (registered && current->second.game == game) sessions_.erase(current);
      if (verified && waiting->second.game == game) awaiting_fields_.erase(waiting);
      return;
    }
    bool active = registered && current->second.game == game;
    bool can_publish = verified && waiting->second.game == game;
    if ((!active && !can_publish) || (active && type == Heartbeat && fields["statechanged"] == "3")) {
      if (!active) {
        auto cached = FindHeartbeat(from, instance);
        if (cached != heartbeats_.end()) heartbeats_.erase(cached);
        if (heartbeats_.size() == kMaxPendingHeartbeats) heartbeats_.pop_front();
        heartbeats_.push_back({from, instance, game, now + kHeartbeatCacheLife, std::move(fields)});
      }
      auto reply = Header(Challenge, instance);
      PutText(reply, MakeChallenge(secret_, from, instance, bucket, *game));
      send(from, reply);
      if (!active) return;
    }
    if (type == Query) {
      // These two DWC games register the NAT callback. The query returns game
      // keys only. The next heartbeat also supplies the local socket fields.
      fields["gamename"] = game->name;
      fields.try_emplace("natneg", "1");
    }
    Publish(from, instance, game, std::move(fields), now);
    if (can_publish) awaiting_fields_.erase(waiting);
  } else if (type == MessageAck && registered) {
    auto id = r.Number(kWordBytes);
    r.End();
    current->second.deliveries.erase(id);
  } else if (type == KeepAlive && registered) {
    r.End();
    current->second.expires = now + kSessionLife;
  }
}

void Registry::Forward(const Game &game, Endpoint target, std::string_view data, Time now, const Send &send) {
  auto it = sessions_.find(target);
  if (it == sessions_.end() || data.empty() || data.size() > kMaxForward) return;
  auto &ad = it->second;
  if (ad.expires <= now || ad.game != &game || ad.deliveries.size() >= kQueuedPerConsole) return;
  auto packet = Header(ClientMessage, ad.instance);
  auto id = ++next_message_;
  PutNumber(packet, id, kWordBytes);
  packet.append(data);
  ad.deliveries.emplace(id, Advertisement::Delivery{packet, now + kRetry, 1});
  send(target, packet);
}

void Registry::Tick(Time now, const Send &send) {
  while (!heartbeats_.empty() && heartbeats_.front().expires <= now) heartbeats_.pop_front();
  auto expired = [now](const auto &entry) { return entry.second.expires <= now; };
  std::erase_if(awaiting_fields_, expired);
  std::erase_if(sessions_, expired);
  for (auto &[endpoint, ad] : sessions_) {
    for (auto it = ad.deliveries.begin(); it != ad.deliveries.end();) {
      auto &d = it->second;
      if (d.retry <= now) {
        if (d.attempts >= kAttempts) { it = ad.deliveries.erase(it); continue; }
        send(endpoint, d.packet);
        ++d.attempts;
        d.retry = now + kRetry;
      }
      ++it;
    }
  }
}
} // namespace dswt::match
