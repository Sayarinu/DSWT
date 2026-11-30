#include "wfc/buddy_wire.h"
#include "wfc/nas.h"
#include "wfc/proxy.h"
#include "wfc/wire.h"

#include <gtest/gtest.h>
#include <random>

namespace dswt::server::wfc {
namespace {
TEST(WfcProxy, TrustsOnlyExplicitlyConfiguredAddresses) {
  const ProxyPeers empty(""), peers("127.0.0.1,::1,192.0.2.1,2001:db8::2");
  for (auto address : {"127.0.0.1", "::1", "192.0.2.1", "2001:db8::2"}) {
    const auto ip = boost::asio::ip::make_address(address);
    EXPECT_FALSE(empty.Trusted(ip)) << address;
    EXPECT_TRUE(peers.Trusted(ip)) << address;
  }
  EXPECT_FALSE(peers.Trusted(boost::asio::ip::make_address("127.0.0.2")));
  EXPECT_FALSE(peers.Trusted(boost::asio::ip::make_address("192.0.2.2")));
  EXPECT_THROW(ProxyPeers("192.0.2.1,"), std::exception);
}

TEST(WfcProxy, ChecksBothAddressesPortsAndHeaderBoundary) {
  auto peer = boost::asio::ip::make_address("127.0.0.1");
  EXPECT_EQ(ProxySource("PROXY TCP6 2001:db8::1 ::1 0 65535\r\n", peer).to_string(), "2001:db8::1");
  EXPECT_EQ(ProxySource("PROXY UNKNOWN unspecified\r\n", peer), peer);
  for (auto line : {"PROXY TCP4 ::1 1.2.3.4 1 2\r\n", "PROXY TCP6 ::1 ::1 00 123\r\n",
                    "PROXY TCP6 ::1 ::1 1 65536\r\n", "PROXY TCP4 1.2.3.4 127.0.0.1 1 2 extra\r\n",
                    "PROXY TCP6 ::1%1 ::1 1 2\r\n", "PROXY UNKNOWN\n", "PROXY UNKNOWN hi\nthere\r\n"})
    EXPECT_THROW(ProxySource(line, peer), Rejected);
}
TEST(WfcWire, UsesSaltedSha256AndAlphanumericNasChallenges) {
  EXPECT_EQ(PasswordVerifier("019", "test-salt"),
            "013ec2aa857a8e8ba1d55bf68787c9b35d89c1d5dda2e0a6252d25048739a5e1");
  for (unsigned i = 0; i < 32; ++i) {
    const auto challenge = NasChallenge();
    EXPECT_EQ(challenge.size(), 8u);
    EXPECT_EQ(challenge.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"),
              challenge.npos);
  }
}
TEST(WfcWire, FriendCodesUseTheSharedGameCodeAndPersistentPid) {
  EXPECT_EQ(FriendCode(12345678, Generation::IV), "0773-2175-7006");
  EXPECT_EQ(FriendCode(12345678, Generation::V), "2834-8018-7214");
}
TEST(WfcWire, NintendoAlphabetPreservesBinaryAndEmptyFields) {
  Fields fields{{"bytes", std::string("\xfb\xff\0\xff", 4)}, {"empty", ""}};
  EXPECT_EQ(Form(fields), "bytes=.-8A-w**&empty=");
  EXPECT_EQ(ParseForm(Form(fields)), fields);
  EXPECT_EQ(ParseForm("wtype=YQ**&wtype=").at("wtype"), "a");
}
TEST(WfcWire, RejectsAmbiguousOrOversizeForms) {
  for (const auto *text : {"", "x", "=YQ**", "x=YQ**&", "x=AA=A", "x=***A", "x=AQ", "x=++++", "x=YR**",
                           "x=YQ**&x=Yg**", "action=YQ**&action="})
    EXPECT_THROW(ParseForm(text), Rejected) << text;
  EXPECT_THROW(ParseForm("x=" + std::string(kBodyLimit, 'A')), Rejected);
}
TEST(WfcWire, CommandsRequireCompleteUniquePrintableFields) {
  const auto cmd = ParseCommand("\\login\\\\challenge\\abc\\id\\1\\final\\");
  EXPECT_EQ(cmd.name, "login");
  EXPECT_EQ(cmd.fields.at("challenge"), "abc");
  for (const auto *text :
       {"\\final\\", "login\\\\final\\", "\\login\\abc\\final\\", "\\ka\\\\final", "\\ka\\\\bad\\final\\",
        "\\login\\\\id\\1\\id\\2\\final\\", "\\login\\\\id\\\n\\final\\"})
    EXPECT_THROW(ParseCommand(text), Rejected) << text;
  EXPECT_THROW(ParseCommand("\\login\\\\x\\" + std::string(kFrameLimit, 'A') + "\\final\\"), Rejected);
}
TEST(WfcBuddyWire, AcceptsOnlyTheMatchOpcodeAsBinary) {
  for (const std::string prefix : {"GPCM3vMAT", "GPCM90vMAT"}) {
    const auto family = prefix == "GPCM3vMAT" ? Generation::IV : Generation::V;
    for (unsigned byte = 1; byte <= 255; ++byte) {
      if (byte == '\\') continue;
      const auto payload = prefix + static_cast<char>(byte) + "123/4";
      const auto cmd = ParseCommand("\\bm\\1\\msg\\" + payload + "\\final\\");
      EXPECT_EQ(cmd.fields.at("msg"), payload);
      EXPECT_NO_THROW(ValidateRoutedMessage(cmd, family));
      EXPECT_THROW(ParseCommand("\\bm\\1\\msg\\" + payload + '\n' + "\\final\\"), Rejected);
      EXPECT_THROW(ParseCommand("\\bm\\1\\msg\\" + prefix + char{} + "\\final\\"), Rejected);
    }
  }
  EXPECT_THROW(ValidateRoutedMessage(ParseCommand("\\bm\\1\\msg\\GPCM3vMAT\\final\\"), Generation::IV), Rejected);
  EXPECT_THROW(ValidateRoutedMessage(ParseCommand("\\bm\\1\\msg\\GPCM90vMAT\x01\\final\\"), Generation::IV), Rejected);
  EXPECT_THROW(ValidateRoutedMessage(ParseCommand("\\bm\\2\\msg\\unsigned\\final\\"), Generation::IV), Rejected);
  EXPECT_THROW(ValidateRoutedMessage(ParseCommand("\\bm\\999\\msg\\other\\final\\"), Generation::V), Rejected);
  EXPECT_THROW(ValidateRoutedMessage(ParseCommand("\\bm\\1\\msg\\" + std::string(3501, 'x') + "\\final\\"), Generation::IV), Rejected);
}

TEST(WfcBuddyWire, RosterAndPresenceFollowRetailFieldBoundaries) {
  EXPECT_EQ(BuddyList({"3", "7"}), "\\bdy\\2\\list\\3,7\\final\\");
  Fields fields{{"numopids", "3"}, {"opids", "3|4|7"}};
  EXPECT_EQ(ReverseList(fields, {"3", "7"}), "\\otherslist\\\\o\\3\\o\\7\\oldone\\\\final\\");
  for (const char *bad : {"", "1|2", "1|2|3|4", "1|2|-3", "1|2|99999999999", "1||3"}) {
    fields["opids"] = bad;
    EXPECT_THROW(ReverseList(fields, {}), Rejected);
  }
  Command status = ParseCommand("\\status\\6\\statstring\\/SCM/2\\locstring\\AP+/AA==\\final\\");
  EXPECT_EQ(StatusMessage(status), "|s|6|ss|/SCM/2|ls|AP+/AA==|p|0");
  status.fields["locstring"] += "|p|1";
  EXPECT_THROW(StatusMessage(status), Rejected);
  status.fields["locstring"] = std::string(256, 'A');
  EXPECT_THROW(StatusMessage(status), Rejected);
  status.fields["locstring"].clear();
  for (const char *bad : {"", "7", "100000000000", "-0", "00", "a"}) {
    status.value = bad;
    EXPECT_THROW(StatusMessage(status), Rejected);
  }
}
TEST(WfcWire, BoundedRandomBinaryInputsAreParsedOrRejected) {
  std::mt19937 random(947);
  for (unsigned i = 0; i < 2000; ++i) {
    std::string data(random() % 256, '\0');
    for (char &c : data)
      c = static_cast<char>(random());
    try {
      ParseForm("action=" + data);
    } catch (const Rejected &) {
    }
    try {
      ParseCommand("\\login\\\\key\\" + data + "\\final\\");
    } catch (const Rejected &) {
    }
    EXPECT_EQ(ParseForm("b=" + Encode64(data)).at("b"), data);
  }
}
TEST(WfcWire, WordFilterCountsAlignedUtf16TabSeparators) {
  Store unused("", 1);
  Fields fields{{"wenc", "UTF-16LE"}, {"words", std::string("\x09\x01\t\0\0\x09", 6)}};
  EXPECT_EQ(Nas(unused, "/pr", fields, "", "").at("prwords"), "00");
  fields["words"] = "x";
  EXPECT_THROW(Nas(unused, "/pr", fields, "", ""), Rejected);
}
} // namespace
} // namespace dswt::server::wfc
