#include "dns/protocol.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace dswt::server::dns {
namespace {
using namespace std::string_view_literals;
constexpr Ipv4 kAddress{192, 0, 2, 45};

void Put16(std::string &packet, unsigned value) {
  packet.push_back(static_cast<char>(value >> 8));
  packet.push_back(static_cast<char>(value));
}
unsigned Byte(std::string_view packet, std::size_t offset) { return static_cast<unsigned char>(packet[offset]); }
unsigned Number(std::string_view packet, std::size_t offset) { return (Byte(packet, offset) << 8) | Byte(packet, offset + 1); }

std::string Name(std::string_view name) {
  std::string wire;
  std::size_t start = 0;
  while (start < name.size()) {
    const auto end = name.find('.', start);
    const auto label = name.substr(start, end - start);
    wire.push_back(static_cast<char>(label.size()));
    wire.append(label);
    if (end == name.npos) break;
    start = end + 1;
  }
  wire.push_back('\0');
  return wire;
}

std::string Query(unsigned id, std::string_view name, unsigned type = 1, unsigned klass = 1) {
  std::string packet;
  Put16(packet, id);
  Put16(packet, 0x0100);
  Put16(packet, 1);
  Put16(packet, 0);
  Put16(packet, 0);
  Put16(packet, 0);
  packet.append(Name(name));
  Put16(packet, type);
  Put16(packet, klass);
  return packet;
}

void ExpectError(const Response &response, Result result, unsigned rcode, unsigned id) {
  EXPECT_EQ(response.result, result);
  ASSERT_GE(response.packet.size(), 12u);
  EXPECT_EQ(response.packet.size(), 12u);
  EXPECT_EQ(Number(response.packet, 0), id);
  EXPECT_EQ(Number(response.packet, 2) & 0x800f, 0x8000 | rcode);
  EXPECT_EQ(Number(response.packet, 4), 0u);
  EXPECT_EQ(Number(response.packet, 6), 0u);
}

TEST(DnsProtocol, EveryRetailNameResolvesCaseInsensitively) {
  const std::vector<std::string> names{
      "conntest.nintendowifi.net", "nas.nintendowifi.net", "gamestats2.gs.nintendowifi.net",
      "gpcm.gs.nintendowifi.net", "gpsp.gs.nintendowifi.net", "pkvldtprod.nintendo.co.jp",
      "pokemondpds.available.gs.nintendowifi.net", "pokemondpds.master.gs.nintendowifi.net",
      "pokemondpds.ms4.gs.nintendowifi.net", "pokemondpds.natneg1.gs.nintendowifi.net",
      "pokemondpds.natneg2.gs.nintendowifi.net", "syachi2ds.available.gs.nintendowifi.net",
      "syachi2ds.master.gs.nintendowifi.net", "syachi2ds.ms10.gs.nintendowifi.net",
      "syachi2ds.natneg1.gs.nintendowifi.net", "syachi2ds.natneg2.gs.nintendowifi.net",
      "syachi2ds.natneg3.gs.nintendowifi.net"};
  for (std::size_t index = 0; index < names.size(); ++index) {
    auto name = names[index];
    for (std::size_t i = 0; i < name.size(); ++i)
      if ((i + index) % 2 && name[i] >= 'a' && name[i] <= 'z') name[i] = static_cast<char>(name[i] - 'a' + 'A');
    const auto query = Query(static_cast<unsigned>(0x1142 + index), name);
    const auto response = Resolve(query, kAddress);
    ASSERT_EQ(response.result, Result::Answer) << names[index];
    ASSERT_LE(response.packet.size(), kMaxMessage);
    ASSERT_EQ(response.packet.size(), query.size() + 16u);
    EXPECT_EQ(Number(response.packet, 0), 0x1142 + index);
    EXPECT_EQ(Number(response.packet, 2) & 0x840f, 0x8400u);
    EXPECT_EQ(Number(response.packet, 4), 1u);
    EXPECT_EQ(Number(response.packet, 6), 1u);
    EXPECT_EQ(response.packet.substr(12, query.size() - 12), query.substr(12));
    const auto answer = std::string_view(response.packet).substr(query.size());
    EXPECT_EQ(Number(answer, 0), 0xc00c);
    EXPECT_EQ(Number(answer, 2), 1u);
    EXPECT_EQ(Number(answer, 4), 1u);
    EXPECT_EQ(Number(answer, 10), 4u);
    EXPECT_EQ(answer.substr(answer.size() - 4), "\xc0\x00\x02\x2d"sv);
  }
}

TEST(DnsProtocol, ListedNamesReturnNoDataForOtherTypesAndClasses) {
  for (const auto &query : {Query(0x1201, "nas.nintendowifi.net", 28), Query(0x1202, "nas.nintendowifi.net", 1, 3)}) {
    const auto response = Resolve(query, kAddress);
    EXPECT_EQ(response.result, Result::NoData);
    EXPECT_EQ(Number(response.packet, 2) & 0x840f, 0x8400u);
    EXPECT_EQ(Number(response.packet, 4), 1u);
    EXPECT_EQ(Number(response.packet, 6), 0u);
    EXPECT_EQ(Number(response.packet, 8), 0u);
    EXPECT_EQ(Number(response.packet, 10), 0u);
    EXPECT_EQ(Number(response.packet, 0), Number(query, 0));
    EXPECT_EQ(response.packet.substr(12), query.substr(12));
  }
}

TEST(DnsProtocol, OnlyUnknownNamesInsideRetailZonesGetNxDomain) {
  for (unsigned id = 0; const auto *name : {"unknown.nintendowifi.net", "nintendowifi.net", "unknown.nintendo.co.jp",
                                            "nintendo.co.jp", "pokemondpds.natneg3.gs.nintendowifi.net"}) {
    const auto response = Resolve(Query(0x1300 + id++, name), kAddress);
    ASSERT_EQ(response.result, Result::NxDomain) << name;
    EXPECT_EQ(Number(response.packet, 2) & 0x840f, 0x8403u);
    EXPECT_EQ(Number(response.packet, 6), 0u);
  }
  for (unsigned id = 0; const auto *name : {"example.com", "nintendowifi.net.example", "prefixnintendowifi.net"}) {
    const auto response = Resolve(Query(0x1310 + id++, name), kAddress);
    ASSERT_EQ(response.result, Result::Refused) << name;
    EXPECT_EQ(Number(response.packet, 2) & 0x840f, 0x8005u);
  }
  auto query = Query(0x1320, "x");
  const std::string_view label = "x.nintendowifi.net";
  std::string wire;
  wire.push_back(static_cast<char>(label.size()));
  wire.append(label).push_back('\0');
  query.replace(12, query.size() - 16, wire);
  EXPECT_EQ(Resolve(query, kAddress).result, Result::Refused);
}

TEST(DnsProtocol, MalformedQueriesGetBoundedFormErrors) {
  EXPECT_EQ(Resolve({}, kAddress).result, Result::Dropped);
  EXPECT_EQ(Resolve("\x12", kAddress).result, Result::Dropped);
  ExpectError(Resolve("\x12\x34", kAddress), Result::FormErr, 1, 0x1234);
  ExpectError(Resolve(std::string(11, '\0'), kAddress), Result::FormErr, 1, 0);
  ExpectError(Resolve(std::string(kMaxMessage + 1, '\0'), kAddress), Result::FormErr, 1, 0);

  auto query = Query(0x1401, "nas.nintendowifi.net");
  ExpectError(Resolve(query + '\0', kAddress), Result::FormErr, 1, 0x1401);
  query[5] = 2;
  ExpectError(Resolve(query, kAddress), Result::FormErr, 1, 0x1401);
  query = Query(0x1402, "nas.nintendowifi.net");
  query[5] = 0;
  ExpectError(Resolve(query, kAddress), Result::FormErr, 1, 0x1402);
  query = Query(0x1403, "nas.nintendowifi.net");
  query[7] = 1;
  ExpectError(Resolve(query, kAddress), Result::FormErr, 1, 0x1403);
  query = Query(0x1404, "nas.nintendowifi.net");
  query[2] = static_cast<char>(0x80);
  ExpectError(Resolve(query, kAddress), Result::FormErr, 1, 0x1404);
}

TEST(DnsProtocol, UnsupportedOpcodesGetNotImp) {
  auto query = Query(0x1501, "nas.nintendowifi.net");
  query[2] = 0x10;
  ExpectError(Resolve(query, kAddress), Result::NotImp, 4, 0x1501);
}

TEST(DnsProtocol, CompressionPointersCannotLoopOrEscapeThePacket) {
  auto query = Query(0x1601, "nas.nintendowifi.net");
  query.replace(12, query.size() - 16, "\xc0\x0c");
  ExpectError(Resolve(query, kAddress), Result::FormErr, 1, 0x1601);
  query.replace(12, 2, "\xc0\xff");
  ExpectError(Resolve(query, kAddress), Result::FormErr, 1, 0x1601);

  // ID 0x0178 is also the wire name "x" at offset zero; the question points to it.
  query = Query(0x0178, "unused.example");
  query[2] = query[3] = 0;
  query.replace(12, query.size() - 16, "\xc0\x00"sv);
  const auto response = Resolve(query, kAddress);
  EXPECT_EQ(response.result, Result::Refused);
  EXPECT_EQ(Number(response.packet, 0), 0x0178u);
  EXPECT_EQ(response.packet.substr(12), query.substr(12));
}

TEST(DnsProtocol, TruncationAndFuzzingStayBoundedAndPreserveAvailableIds) {
  const auto valid = Query(0x1701, "syachi2ds.natneg3.gs.nintendowifi.net");
  for (std::size_t size = 0; size < valid.size(); ++size) {
    const auto response = Resolve(std::string_view(valid).substr(0, size), kAddress);
    ASSERT_LE(response.packet.size(), kMaxMessage);
    if (size < 2) EXPECT_TRUE(response.packet.empty());
    else if (size < valid.size() - 4) {
      ASSERT_FALSE(response.packet.empty());
      EXPECT_EQ(Number(response.packet, 0), 0x1701u);
    }
  }
  std::mt19937 random(1142);
  for (unsigned iteration = 0; iteration < 2000; ++iteration) {
    std::string packet(random() % 550, '\0');
    for (auto &byte : packet) byte = static_cast<char>(random());
    const auto id = packet.size() < 2 ? 0 : Number(packet, 0);
    const auto response = Resolve(packet, kAddress);
    ASSERT_LE(response.packet.size(), kMaxMessage);
    if (packet.size() < 2) EXPECT_TRUE(response.packet.empty());
    else {
      ASSERT_GE(response.packet.size(), 12u);
      EXPECT_EQ(Number(response.packet, 0), id);
    }
  }
}

TEST(DnsProtocol, RateLimitResponsesAreRefusedWithoutEchoingWork) {
  const auto response = RateLimited(Query(0x1801, "nas.nintendowifi.net"));
  ExpectError(response, Result::RateLimited, 5, 0x1801);
  EXPECT_EQ(RateLimited("\x18").result, Result::Dropped);
  EXPECT_TRUE(RateLimited({}).packet.empty());
}

} // namespace
} // namespace dswt::server::dns
