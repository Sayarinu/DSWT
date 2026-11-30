#include "nat.h"

namespace dswt::match {
namespace {
constexpr auto kMagic = "\xfd\xfc\x1e\x66\x6a\xb2"sv;
enum Packet { InitRequest, InitAck, Ert, ErtAck, ConnectRequest = 5, ConnectAck,
              AddressCheck = 10, AddressReply, Detect, Report, ReportAck, PreinitRequest, PreinitAck };
constexpr unsigned kV2 = 2, kV4 = 4, kThirdServer = 3;
constexpr unsigned kInitBody = 9, kReportBody = 61, kPreinitBody = 6;
constexpr unsigned kPortGame = 0, kPortControl = 1, kAlternateAddress = 2;
constexpr unsigned kPreinitWaiting = 1, kPreinitReady = 2;
constexpr unsigned kConnectAttempts = 3;
constexpr unsigned kV2Ports = 0b0110, kV4Ports = 0b1110;
constexpr auto kPairLife = std::chrono::seconds(60);
constexpr auto kRetry = std::chrono::seconds(1);
constexpr auto kDuplicateWindow = std::chrono::seconds(5);

std::string Header(unsigned version, unsigned type, std::uint32_t cookie) {
  std::string out(kMagic);
  out.push_back(static_cast<char>(version));
  out.push_back(static_cast<char>(type));
  PutNumber(out, cookie, kWordBytes);
  return out;
}

std::string InitBody(unsigned port, unsigned index) {
  std::string body(kInitBody, '\0');
  body[0] = static_cast<char>(port);
  body[1] = static_cast<char>(index);
  return body;
}
} // namespace

Nat::Pair *Nat::Get(Key key, Time now) {
  auto it = pairs_.find(key);
  if (it != pairs_.end()) return &it->second;
  if (pairs_.size() >= capacity_) {
    ++counts.capacity;
    if (unverified_.empty()) return nullptr;
    pairs_.erase(unverified_.front());
    unverified_.pop_front();
  }
  auto &pair = pairs_[key];
  pair.expires = now + kPairLife;
  pair.unverified = unverified_.insert(unverified_.end(), key);
  return &pair;
}

void Nat::Connect(Key key, Pair &pair, Time now, const Send &send, unsigned failure) {
  for (unsigned index = 0; index < pair.sides.size(); ++index) {
    const auto &side = pair.sides[index];
    if (!side.control || (!failure && side.ack)) continue;
    auto out = Header(key.first, ConnectRequest, key.second);
    auto peer = pair.sides[1 - index].game.value_or(Endpoint{});
    peer.Append(out);
    out.push_back(0);
    out.push_back(static_cast<char>(failure));
    send(*side.control, out);
  }
  ++pair.connect_attempts;
  pair.retry = now + kRetry;
}

void Nat::Preinit(Key key, Reader &r, Endpoint from, Time now, const Send &send) {
  std::string body(r.Take(kPreinitBody));
  r.End();
  auto index = static_cast<unsigned char>(body[0]);
  if (index > 1) return;
  auto *pair = Get(key, now);
  if (!pair || pair->finished || pair->connecting) return;
  auto &side = pair->sides[index];
  if (side.control && side.control != from) return;
  side.control = from;
  const bool first = side.preinit.empty();
  side.preinit = body;
  const bool ready = pair->sides[1 - index].control.has_value();
  for (auto &p : pair->sides) {
    if (p.preinit.empty() || (&p != &side && !first)) continue;
    p.preinit[1] = ready ? kPreinitReady : kPreinitWaiting;
    send(*p.control, Header(key.first, PreinitAck, key.second) + p.preinit);
  }
}

void Nat::Init(Key key, Reader &r, Endpoint from, Time now, const Send &send, const Send &probe) {
  auto port = r.Byte(), index = r.Byte(), shared = r.Byte();
  r.Take(kEndpointBytes); // never use a self-reported endpoint as a destination
  auto game = FindGame(r.Text(kMaxIdentifierBytes));
  r.End();
  if (!game || game->nat_version != key.first || index > 1 || shared > 1 ||
      port > (key.first == kV2 ? 2 : kThirdServer) || (!port && !shared)) return;
  auto *pair = Get(key, now);
  if (!pair || pair->finished) return;
  auto &side = pair->sides[index];
  if ((side.shared && *side.shared != bool(shared)) ||
      (side.control && side.control->ip != from.ip) || (side.game && side.game->ip != from.ip)) return;
  // Ports 1..3 are probes to the rendezvous names. Only NN1's mapping is the
  // control endpoint. Other servers can see a different mapping for this socket.
  if (port == kPortControl) {
    if (side.control && side.control != from) return;
    side.control = from;
  }
  if (port == kPortGame || (!shared && port == kPortControl)) {
    if (side.game && side.game != from) return;
    side.game = from;
  }
  side.shared = bool(shared);
  side.ports |= 1u << port;
  send(from, Header(key.first, InitAck, key.second) + InitBody(port, index));
  if (port == kPortControl && !side.probed && probe) {
    side.probed = true;
    probe(from, Header(key.first, Ert, key.second) + InitBody(port, index));
  }
  unsigned required = key.first == kV2 ? kV2Ports : kV4Ports;
  bool ready = std::all_of(pair->sides.begin(), pair->sides.end(), [required](const Side &p) {
    return p.game && p.control && (p.ports & required) == required;
  });
  if (ready && !pair->connecting) {
    pair->connecting = true;
    pair->expires = now + kPairLife;
    Connect(key, *pair, now, send);
  }
}

void Nat::Receive(Endpoint from, std::string_view packet, Time now, const Send &send,
                  const Send &other_port, const Send &other_address) {
  Reader r(packet);
  if (packet.size() > kMaxDatagram || r.Take(kMagic.size()) != kMagic) return;
  auto version = r.Byte(), type = r.Byte();
  if (version != kV2 && version != kV4) return;
  Key key{version, r.Number(kWordBytes)};
  if (type == InitRequest) { Init(key, r, from, now, send, other_port); return; }
  if (version == kV4 && type == PreinitRequest) { Preinit(key, r, from, now, send); return; }
  if (version == kV4 && (type == AddressCheck || type == Detect)) {
    if (r.Rest().size() != kInitBody) return;
    if (type == AddressCheck) {
      // The detection client indexes a four-entry address mapping table with the cookie.
      if (key.second > kThirdServer) return;
      auto reply = Header(version, AddressReply, key.second);
      reply.append(r.Take(kInitBody - kEndpointBytes));
      from.Append(reply);
      send(from, reply);
    } else {
      const auto slot = r.Byte();
      auto header = Header(version, Ert, key.second);
      if (slot == kAlternateAddress && other_address) other_address(from, header + InitBody(slot, 0));
      else if (slot == kThirdServer && other_port) other_port(from, header + InitBody(slot, 0));
      else if (slot <= kPortControl) send(from, header + InitBody(kPortControl, 0));
    }
    return;
  }
  if (type != ErtAck && type != ConnectAck && !(version == kV4 && type == Report)) return;
  if (r.Rest().size() != (type == Report ? kReportBody : kInitBody)) return;
  r.Byte(); // porttype is unspecified in CONNECT_ACK and REPORT
  auto index = r.Byte();
  auto it = pairs_.find(key);
  if (index > 1 || it == pairs_.end()) return;
  auto &pair = it->second;
  auto &side = pair.sides[index];
  if (side.control != from) return;
  if (type == ErtAck) return;
  if (!pair.connecting) return;
  if (type == Report) {
    auto success = r.Byte();
    if (success > 1) return;
    send(from, Header(version, ReportAck, key.second) + InitBody(0, index));
    if (pair.finished || side.reported) return;
    if (!success) { ++counts.peer_failure; pair.finished = true; }
    side.reported = true;
    side.ack = true; // a report also proves that CONNECT reached this console
  } else {
    side.ack = true;
  }
  // Only an acknowledged pair holds a protected slot under capacity pressure.
  if (pair.unverified) {
    unverified_.erase(*pair.unverified);
    pair.unverified.reset();
  }
  if (!pair.finished && std::all_of(pair.sides.begin(), pair.sides.end(), [version](const Side &s) {
        return version == kV2 ? s.ack : s.reported;
      })) {
    ++counts.success;
    pair.finished = true;
  }
  if (pair.finished && pair.expires > now + kDuplicateWindow) pair.expires = now + kDuplicateWindow;
}

void Nat::Tick(Time now, const Send &send) {
  for (auto it = pairs_.begin(); it != pairs_.end();) {
    auto &[key, pair] = *it;
    bool missing_ack = !pair.sides[0].ack || !pair.sides[1].ack;
    bool retry_due = pair.connecting && !pair.finished && missing_ack && pair.retry <= now;
    if (pair.expires <= now || (retry_due && pair.connect_attempts >= kConnectAttempts)) {
      if (!pair.finished) {
        if (!pair.connecting) {
          bool both_present = std::all_of(pair.sides.begin(), pair.sides.end(), [](const Side &side) {
            return side.control || side.ports;
          });
          if (both_present) ++counts.init_timeout;
          else ++counts.partner_timeout;
          Connect(key, pair, now, send, both_present ? 2 : 1);
        } else if (missing_ack) {
          ++counts.ack_timeout;
        } else ++counts.report_timeout;
      }
      if (pair.unverified) unverified_.erase(*pair.unverified);
      it = pairs_.erase(it);
    } else {
      if (retry_due) Connect(key, pair, now, send);
      ++it;
    }
  }
}
} // namespace dswt::match
