#include "match/admission.h"
#include "match/browser.h"
#include "match/cipher.h"
#include "match/filter.h"
#include "match/nat.h"

#include <gtest/gtest.h>
#include <numeric>
#include <random>

namespace dswt::match {
namespace {
using namespace std::chrono_literals;
using namespace std::string_literals;
const Endpoint host{0x7f000001, 45000}, friend_ep{0x7f000001, 45001};
const Time start{};
const Send discard = [](Endpoint, std::string_view) {};

TEST(MatchFilter, RetailSearchPredicates) {
  Fields fields{{"dwc_pid","42"}, {"dwc_mresv","0"}, {"dwc_mver","90"}, {"dwc_suspend","0"},
                {"dwc_mtype","0"}, {"maxplayers","1"}, {"numplayers","0"}, {"dwc_hoststate","2"},
                {"mod","3"}, {"rul","1"}, {"deb","1"}, {"ty","0"}, {"db","1"}, {"ppw_lobby","lobby 7"}};
  auto common = "dwc_mver=90 and dwc_pid != 41 and maxplayers=1 and numplayers < 1 and dwc_mtype=0 "
                "and dwc_suspend=0 and (dwc_hoststate=0 or dwc_hoststate=2) and "s;
  EXPECT_TRUE(Filter(common + "(mod=3 And rul=1 And deb=1)").Matches(fields));
  EXPECT_TRUE(Filter(common + "(ty=0 And db=1)").Matches(fields));
  EXPECT_FALSE(Filter(common + "(ty=1 And db=1)").Matches(fields));
  EXPECT_TRUE(Filter("dwc_mresv != dwc_pid and ppw_lobby = 'lobby 7'").Matches(fields));
  EXPECT_FALSE(Filter("dwc_pid=41 or dwc_pid=42 and numplayers=1").Matches(fields));
  EXPECT_FALSE(Filter("missing != 1").Matches(fields));
  EXPECT_TRUE(Filter("").Matches(fields));
}

TEST(MatchFilter, RejectsMalformedAndOverBudgetExpressions) {
  for (auto input : {"dwc_pid=", "a=1 or", "((x=1)", "a=1junk", "a = 'unterminated", "a=1 trailing",
                     "a=9999999999999999999999999999999", "(((((((((a=1)))))))))"}) {
    EXPECT_THROW((void)Filter{input}, InvalidPacket) << input;
  }
  EXPECT_THROW((void)Filter{std::string(512, ' ')}, InvalidPacket);
  std::string many = "a=1";
  for (unsigned i = 0; i < 40; ++i) many += " and a=1";
  EXPECT_THROW((void)Filter{many}, InvalidPacket);
}

TEST(MatchCipher, SyntheticClientDecoderVectors) {
  // Client sb_crypt.c decrypted ciphertext 00..17 with this request and salt.
  const std::array<std::string_view, 2> plains{
    "\xfb\x33\xba\x95\xba\xd1\x12\x5c\x6a\xc7\xab\x3f\xac\x68\x9b\xac\xac\x75\x63\x18\x88\x00\x73\xea"sv,
    "\xd4\x3d\x77\x81\x37\xf8\x12\xc6\x5f\x8a\x40\x0e\xfa\x01\x61\x9b\xf3\x83\xcb\xa2\xa1\x59\xf8\xc8"sv};
  std::string salt(kSaltBytes, 0), expected(24, 0);
  std::iota(salt.begin(), salt.end(), 0);
  std::iota(expected.begin(), expected.end(), 0);
  for (unsigned i = 0; i < plains.size(); ++i) {
    auto wire = EncryptList(kGames[i], "Test123!", salt, std::string(plains[i]));
    EXPECT_EQ(wire.substr(0, 4), "\xee\0\0\xfa"sv);
    EXPECT_EQ(wire.substr(4, 16), salt);
    EXPECT_EQ(wire.substr(20), expected);
  }
}

std::string Qr(unsigned type, std::string_view data, unsigned instance = 7) {
  std::string out(1, static_cast<char>(type));
  PutNumber(out, instance, 4);
  return out.append(data);
}

TEST(MatchRegistry, ProofScopeUpdatesCapacityExpiryAndMessageAcknowledgment) {
  Registry registry(1);
  std::vector<std::string> packets;
  Send send = [&](Endpoint, std::string_view bytes) { packets.emplace_back(bytes); };
  auto beat = Qr(3, "gamename\0pokemondpds\0dwc_pid\0" "42\0\0"sv);
  registry.Receive(host, beat, start, send);
  ASSERT_EQ(packets.size(), 1u);
  auto challenge = packets.back().substr(7);
  challenge.pop_back();
  EXPECT_TRUE(challenge.ends_with("007F000001AFC8"));
  std::string proof;
  PutText(proof, QrProof(kGames[0], challenge));
  registry.Receive(friend_ep, beat, start, send);
  registry.Receive(friend_ep, Qr(1, proof), start, send);
  registry.Receive(host, Qr(1, proof, 17), start, send);
  registry.Receive(host, Qr(1, "wrong\0"sv), start, send);
  EXPECT_EQ(registry.Advertised(), 0u);
  registry.Receive(host, Qr(1, proof), start, send);
  EXPECT_EQ(packets.back(), "\xfe\xfd\x0a\0\0\0\7"sv);
  EXPECT_EQ(registry.Advertised(), 1u);
  registry.Receive(host, Qr(3, "statechanged\0" "1\0gamename\0pokemondpds\0dwc_pid\0" "90\0\0"sv), start, send);
  EXPECT_EQ(registry.Sessions().at(host).fields.at("dwc_pid"), "90");
  registry.Receive(host, Qr(3, "gamename\0syachi2ds\0\0"sv, 9), start, send);
  EXPECT_EQ(registry.Sessions().at(host).instance, 7u);
  packets.clear();
  registry.Forward(kGames[1], host, "wrong game", start, send);
  EXPECT_TRUE(packets.empty());
  registry.Forward(kGames[0], host, "hello", start, send);
  ASSERT_EQ(packets.size(), 1u);
  auto first = packets[0];
  registry.Tick(start + 2s, send);
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets.back(), first);
  registry.Receive(host, Qr(7, first.substr(7, 4)), start + 2s, send);
  registry.Tick(start + 4s, send);
  EXPECT_EQ(packets.size(), 2u);
  registry.Receive(host, Qr(8, {}), start + 179s, send);
  registry.Tick(start + 200s, send);
  EXPECT_EQ(registry.Advertised(), 1u);
  registry.Tick(start + 360s, send);
  EXPECT_EQ(registry.Advertised(), 0u);
  registry.Receive(friend_ep, beat, start + 361s, send);
  EXPECT_EQ(packets.back().substr(0, 3), "\xfe\xfd\x01"sv);
  EXPECT_EQ(registry.Advertised(), 0u);
}

TEST(MatchRegistry, RebindsOnlyAfterProofAndRetriesAStartupHeartbeat) {
  Registry registry(1);
  std::string reply;
  Send send = [&](Endpoint, std::string_view p) { reply = p; };
  auto beat = Qr(3, "statechanged\0" "3\0gamename\0pokemondpds\0dwc_pid\0" "42\0\0"sv);
  auto prove = [&](Endpoint ep) {
    auto challenge = reply.substr(7, reply.size() - 8);
    std::string proof;
    PutText(proof, QrProof(kGames[0], challenge));
    registry.Receive(ep, Qr(1, proof), start, send);
  };
  registry.Receive(host, beat, start, send);
  prove(host);
  registry.Receive(host, beat, start, send);
  ASSERT_TRUE(registry.Sessions().contains(host));
  registry.Receive(host, beat, start, send);
  EXPECT_EQ(reply.substr(0, 3), "\xfe\xfd\1"sv);
  registry.Receive(friend_ep, beat, start, send);
  EXPECT_TRUE(registry.Sessions().contains(host));
  prove(friend_ep);
  EXPECT_FALSE(registry.Sessions().contains(host));
  ASSERT_EQ(registry.Advertised(), 1u);
  EXPECT_TRUE(registry.Sessions().contains(friend_ep));
  registry.Receive(host, Qr(3, "gamename\0pokemondpds\0statechanged\0" "2\0\0"sv), start, send);
  EXPECT_TRUE(registry.Sessions().contains(friend_ep));
  registry.Receive(host, Qr(3, "gamename\0pokemondpds\0dwc_pid\0" "99\0\0"sv), start, send);
  prove(host);
  EXPECT_EQ(registry.Advertised(), 1u);
  EXPECT_FALSE(registry.Sessions().contains(host));
}

TEST(MatchRegistry, StatelessChallengeSurvivesChurnAndExpiresAcrossBuckets) {
  Registry registry(1), restarted(1);
  std::string reply;
  Send send = [&](Endpoint, std::string_view p) { reply = p; };
  auto beat = Qr(3, "gamename\0pokemondpds\0dwc_pid\0" "42\0\0"sv);
  registry.Receive(host, beat, start + 29s, send);
  auto original = reply;
  ASSERT_EQ(original.size(), 7 + 30 + 1);
  for (unsigned ip = 1; ip <= 32; ++ip) {
    registry.Receive({ip, host.port}, beat, start + 29s, send);
    EXPECT_NE(reply, original);
  }
  registry.Receive(host, beat, start + 29s, send);
  EXPECT_EQ(reply, original);
  auto challenge = original.substr(7, 30);
  std::string proof;
  PutText(proof, QrProof(kGames[0], challenge));
  auto response = Qr(1, proof);
  reply.clear();
  restarted.Receive(host, response, start + 30s, send);
  registry.Receive(friend_ep, response, start + 30s, send);
  registry.Receive(host, Qr(1, proof, 8), start + 30s, send);
  std::string wrong_game;
  PutText(wrong_game, QrProof(kGames[1], challenge));
  registry.Receive(host, Qr(1, wrong_game), start + 30s, send);
  EXPECT_TRUE(reply.empty());
  EXPECT_TRUE(registry.Sessions().empty());
  registry.Receive(host, response, start + 30s, send);
  EXPECT_FALSE(reply.empty());
  registry.Receive(host, beat, start + 30s, send);
  EXPECT_EQ(registry.Advertised(), 1u);
  reply.clear();
  registry.Receive(host, response, start + 60s, send);
  EXPECT_TRUE(reply.empty());
}

TEST(MatchRegistry, EvictsOldestHeartbeatAndRecoversItsFieldsWithAQuery) {
  Registry registry(2);
  std::string reply;
  Send send = [&](Endpoint, std::string_view p) { reply = p; };
  auto beat = Qr(3, "gamename\0pokemondpds\0localport\0" "51111\0\0"sv);
  auto challenge = [&](Endpoint ep) {
    registry.Receive(ep, beat, start, send);
    std::string proof;
    PutText(proof, QrProof(kGames[0], reply.substr(7, 30)));
    return Qr(1, proof);
  };
  const auto oldest = challenge(host);
  for (unsigned i = 1; i < 64; ++i) registry.Receive({i, host.port}, beat, start, send);
  const auto newest = challenge(friend_ep);
  EXPECT_EQ(registry.Advertised(), 0u);
  registry.Receive(host, oldest, start, send);
  EXPECT_EQ(reply, "\xfe\xfd\0\0\0\0\7\xff\0\0"sv);
  EXPECT_EQ(registry.Advertised(), 0u);
  registry.Receive(host, Qr(0, "dwc_pid\0" "42\0\0"sv), start, send);
  ASSERT_TRUE(registry.Sessions().contains(host));
  EXPECT_EQ(registry.Sessions().at(host).fields.at("dwc_pid"), "42");
  registry.Receive(friend_ep, newest, start, send);
  ASSERT_TRUE(registry.Sessions().contains(friend_ep));
  EXPECT_EQ(registry.Sessions().at(friend_ep).fields.at("localport"), "51111");
}

TEST(MatchRegistry, PublishesOnlyTheMatchingInstanceWithinTheHeartbeatLifetime) {
  Registry registry(2);
  std::string reply;
  Send send = [&](Endpoint, std::string_view p) { reply = p; };
  auto advertise = [&](unsigned instance, std::string_view ip) {
    std::string fields = "gamename\0syachi2ds\0localip0\0"s;
    PutText(fields, ip);
    fields.push_back(0);
    registry.Receive(host, Qr(3, fields, instance), start + 29s, send);
    std::string proof;
    PutText(proof, QrProof(kGames[1], reply.substr(7, 30)));
    return Qr(1, proof, instance);
  };
  auto first = advertise(1, "10.0.0.2");
  auto second = advertise(2, "10.0.0.3");
  registry.Receive(host, first, start + 58s, send);
  ASSERT_TRUE(registry.Sessions().contains(host));
  EXPECT_EQ(registry.Sessions().at(host).fields.at("localip0"), "10.0.0.2");
  registry.Receive(host, second, start + 59s, send); // proof still valid, fields expired
  EXPECT_EQ(reply, "\xfe\xfd\0\0\0\0\2\xff\0\0"sv);
  EXPECT_EQ(registry.Sessions().at(host).instance, 1u);
  registry.Receive(host, Qr(3, "gamename\0syachi2ds\0localip0\0" "10.0.0.4\0\0"sv, 2), start + 59s, send);
  EXPECT_EQ(registry.Sessions().at(host).fields.at("localip0"), "10.0.0.4");
}

TEST(MatchAdmission, NewAddressesGetIndependentBudgetsDuringChurn) {
  Admission admission(2);
  for (unsigned i = 0; i < Admission::kMaxIps * 2; ++i) {
    ASSERT_TRUE(admission.Allow(i, start));
    ASSERT_TRUE(admission.Allow(i, start));
    ASSERT_FALSE(admission.Allow(i, start));
  }
  EXPECT_TRUE(admission.Allow(0, start)); // oldest budget was evicted
  unsigned newest = Admission::kMaxIps * 2 - 1;
  EXPECT_FALSE(admission.Allow(newest, start));
  admission.Tick(start + 1s);
  EXPECT_TRUE(admission.Allow(newest, start + 1s));
}

std::string NatPacket(unsigned version, unsigned type, unsigned cookie, std::string_view body) {
  std::string packet("\xfd\xfc\x1e\x66\x6a\xb2", 6);
  packet.push_back(version);
  packet.push_back(type);
  PutNumber(packet, cookie, 4);
  return packet.append(body);
}
std::string Init(unsigned slot, unsigned index, unsigned version = 2, unsigned cookie = 1) {
  std::string body(9, 0);
  body[0] = slot;
  body[1] = index;
  PutText(body, kGames[version == 4].name);
  return NatPacket(version, 0, cookie, body);
}

TEST(MatchNat, MissingPartnerAndCapacityHaveDistinctReasons) {
  Nat nat(1);
  std::string reply;
  Send send = [&](Endpoint, std::string_view p) { reply = p; };
  nat.Receive(host, Init(1, 0), start, send);
  EXPECT_EQ(reply[7], 1);
  nat.Receive(host, Init(1, 0, 2, 2), start, send);
  EXPECT_EQ(nat.counts.capacity, 1u);
  nat.Tick(start + 61s, send);
  EXPECT_EQ(nat.counts.partner_timeout, 1u);
  EXPECT_EQ(reply[7], 5);
  EXPECT_EQ(reply.back(), 1);
  nat.Tick(start + 100s, send);
  EXPECT_EQ(nat.counts.partner_timeout, 1u);
}

TEST(MatchNat, RetainsFirstEndpointsAndRetriesOnlyUnacknowledgedSide) {
  Nat nat(1);
  std::vector<Endpoint> recipients;
  Send send = [&](Endpoint to, std::string_view p) { if (p[7] == 5) recipients.push_back(to); };
  nat.Receive(host, Init(1, 0), start, send);
  nat.Receive(friend_ep, Init(1, 0), start, send);
  nat.Receive(host, Init(2, 0), start, send);
  nat.Receive(friend_ep, Init(2, 1), start, send);
  nat.Receive(friend_ep, Init(1, 1), start, send);
  EXPECT_EQ(recipients, (std::vector{host, friend_ep}));
  auto ack = NatPacket(2, 6, 1, std::string(9, 0));
  nat.Receive(friend_ep, ack, start, send);
  nat.Receive(host, ack, start, send);
  recipients.clear();
  nat.Tick(start + 2s, send);
  EXPECT_EQ(recipients, (std::vector{friend_ep}));
  nat.Tick(start + 61s, send);
  EXPECT_EQ(nat.counts.ack_timeout, 1u);
  EXPECT_EQ(nat.counts.success, 0u);
}

TEST(MatchNat, UnacknowledgedNegotiationHasBoundedReplyBytes) {
  for (unsigned version : {2, 4}) {
    Nat nat(1);
    std::map<Endpoint, std::size_t> requests, replies;
    std::map<Endpoint, unsigned> probes, connects;
    Send send = [&](Endpoint ep, std::string_view p) {
      replies[ep] += p.size();
      probes[ep] += p[7] == 2;
      connects[ep] += p[7] == 5;
    };
    for (unsigned index = 0; index < 2; ++index) {
      auto ep = index ? friend_ep : host;
      for (unsigned slot = 1; slot <= (version == 2 ? 2u : 3u); ++slot) {
        auto packet = Init(slot, index, version);
        for (unsigned repeat = 0; repeat < (slot == 1 ? 2u : 1u); ++repeat) {
          requests[ep] += packet.size();
          nat.Receive(ep, packet, start, send, send);
        }
      }
    }
    for (unsigned t = 1; t <= 61; ++t) {
      nat.Tick(start + t * 1s, send);
      if (t == 3) { EXPECT_EQ(nat.counts.ack_timeout, 1u); }
    }
    for (auto ep : {host, friend_ep}) {
      EXPECT_EQ(probes[ep], 1u);
      EXPECT_EQ(connects[ep], 3u);
      EXPECT_LE(replies[ep], 2 * requests[ep]);
    }
    EXPECT_EQ(nat.counts.ack_timeout, 1u);
  }
}

TEST(MatchNat, EvictsOldestUnverifiedCookieAndKeepsAcknowledgedPair) {
  Nat nat(2);
  std::vector<unsigned> connects;
  Send send = [&](Endpoint, std::string_view p) {
    if (p[7] == 5) connects.push_back(Reader(p.substr(8)).Number(4));
  };
  for (unsigned cookie : {9, 3, 7}) nat.Receive(host, Init(1, 0, 2, cookie), start, send);
  EXPECT_EQ(nat.counts.capacity, 1u);
  for (unsigned cookie : {3, 7}) {
    nat.Receive(host, Init(2, 0, 2, cookie), start, send);
    nat.Receive(friend_ep, Init(1, 1, 2, cookie), start, send);
    nat.Receive(friend_ep, Init(2, 1, 2, cookie), start, send);
  }
  EXPECT_EQ(connects, (std::vector<unsigned>{3, 3, 7, 7}));
  auto ack = std::string(9, 0);
  nat.Receive(host, NatPacket(2, 6, 3, ack), start, send);
  nat.Receive(host, Init(1, 0, 2, 11), start, send);
  ack[1] = 1;
  nat.Receive(friend_ep, NatPacket(2, 6, 3, ack), start, send);
  EXPECT_EQ(nat.counts.success, 1u);
}

TEST(MatchNat, DistinguishesPartialInitFromMissingResultReport) {
  Nat nat(2);
  for (unsigned i = 0; i < 2; ++i) {
    auto ep = i ? friend_ep : host;
    nat.Receive(ep, Init(1, i, 2), start, discard);
    for (unsigned slot = 1; slot <= 3; ++slot) nat.Receive(ep, Init(slot, i, 4), start, discard);
  }
  for (unsigned i = 0; i < 2; ++i) {
    std::string body(9, 0);
    body[1] = i;
    nat.Receive(i ? friend_ep : host, NatPacket(4, 6, 1, body), start, discard);
  }
  nat.Tick(start + 61s, discard);
  EXPECT_EQ(nat.counts.init_timeout, 1u);
  EXPECT_EQ(nat.counts.report_timeout, 1u);
  EXPECT_EQ(nat.counts.success, 0u);
}

TEST(MatchProtocol, TruncationsAndRandomInputLeaveServiceUsable) {
  Registry registry(4);
  Nat nat(4);
  Browser browser;
  std::uint64_t queries = 0;
  auto feed = [&](std::string_view p) {
    try { registry.Receive(host, p, start, discard); } catch (const InvalidPacket &) {}
    try { nat.Receive(host, p, start, discard); } catch (const InvalidPacket &) {}
    try { browser.Request(p, host.ip, registry, start, discard, queries); } catch (const InvalidPacket &) {}
  };
  const std::string heartbeat = Qr(3, "gamename\0syachi2ds\0\0"sv);
  for (auto p : {heartbeat, Init(1, 0), Init(2, 1, 4)}) {
    for (unsigned i = 0; i < p.size(); ++i) feed(std::string_view(p).substr(0, i));
  }
  std::mt19937 random(949);
  for (unsigned i = 0; i < 4000; ++i) {
    std::string data(random() % 1600, '\0');
    for (auto &byte : data) byte = static_cast<char>(random());
    feed(data);
    if (data.size() > 2) {
      data[0] = static_cast<char>(data.size() >> 8);
      data[1] = static_cast<char>(data.size());
      feed(data);
    }
  }
  EXPECT_EQ(queries, 0u);
  EXPECT_EQ(registry.Advertised(), 0u);
  std::string response;
  registry.Receive(host, Qr(9, "syachi2ds\0"sv), start, [&](Endpoint, std::string_view p) { response = p; });
  EXPECT_EQ(response, "\xfe\xfd\x09\0\0\0\0"sv);
}
} // namespace
} // namespace dswt::match
