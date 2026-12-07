#include "gts/codec.h"
#include "gts/validation.h"
#include <gtest/gtest.h>

namespace dswt::server::gts {
TEST(GtsValidation, RejectsTruncationAndCorruptFraming) {
  const std::string token(kServiceTokenBytes, 'a');
  const auto body = token + std::string("\0\0\1", 3) + std::string(kPk5Party, 'x');
  ASSERT_TRUE(IsCheckBody(body));
  for (std::size_t n = 0; n < body.size(); ++n) EXPECT_FALSE(IsCheckBody(body.substr(0, n)));
  EXPECT_FALSE(IsCheckBody(body + "x"));
  for (std::size_t i = 0; i < kCheckHeader; ++i) {
    auto corrupted = body;
    corrupted[i] = static_cast<char>(0xff);
    EXPECT_FALSE(IsCheckBody(corrupted));
  }
}
TEST(GtsValidation, ReceiptBindsCoreAndLoginAndTravelsAfterBigEndianResult) {
  const auto tag = SignCore("session", "core");
  ASSERT_EQ(tag.size(), 128u);
  EXPECT_TRUE(MatchesReceipt("session", "core", tag));
  EXPECT_FALSE(MatchesReceipt("other", "core", tag));
  EXPECT_FALSE(MatchesReceipt("session", "changed", tag));
  EXPECT_FALSE(MatchesReceipt("session", "core", tag.substr(0, 32)));
  EXPECT_EQ(CheckResponse(tag), std::string(5, '\0') + tag);
  EXPECT_EQ(CheckResponse(""), std::string("\0\0\0\0\1", 5) + std::string(128, '\0'));
}
TEST(GtsCodec, RetailSyntheticVectors) {
  EXPECT_EQ(Decode({1, GtsGeneration::Four}, "SjssHESdhJk="), "");
  EXPECT_EQ(Decode({1, GtsGeneration::Five}, "LbhCswEAAAAAAAAA"), "");
  EXPECT_EQ(Frame(GtsGeneration::Four, std::string("\1\0", 2)), std::string("\1\0", 2));
  EXPECT_EQ(Frame(GtsGeneration::Five, std::string("\1\0", 2)),
            std::string("\1\0", 2) + "729abc61b2d89c9b4ed122265c827524a032cb42");
}
TEST(GtsCodec, AcceptsNonZeroBase64PaddingBits) {
  EXPECT_EQ(Decode({9, GtsGeneration::Four}, "SjssFGRmlPA="), "");
  EXPECT_EQ(Decode({9, GtsGeneration::Four}, "SjssFGRmlPB="), "");
  EXPECT_EQ(Decode({9, GtsGeneration::Four}, "SjssFGRmlPD="), "");
  EXPECT_THROW(Decode({9, GtsGeneration::Four}, "SjssFGRmlPE="), std::invalid_argument);
}
TEST(GtsCodec, RejectsCorruptBase64ChecksumPidAndGeneration) {
  for (auto gen : {GtsGeneration::Four, GtsGeneration::Five}) {
    std::string data = gen == GtsGeneration::Four ? "SjssHESdhJk=" : "LbhCswEAAAAAAAAA";
    for (std::size_t i = 0; i < data.size(); ++i) {
      auto mutated = data;
      mutated[i] = data[i] == 'A' ? 'B' : 'A';
      EXPECT_THROW(Decode((GtsProfile{1, gen}), mutated), std::invalid_argument);
    }
    for (std::size_t i = 0; i < data.size(); ++i)
      EXPECT_THROW(Decode((GtsProfile{1, gen}), data.substr(0, i)), std::invalid_argument);
    EXPECT_THROW(Decode((GtsProfile{2, gen}), data), std::invalid_argument);
    EXPECT_THROW(Decode((GtsProfile{1, gen}), std::string(1024, 'A')), std::invalid_argument);
  }
}
TEST(GtsCodec, ChallengeBindsEveryFieldAndExpiresAfterTwoMinutes) {
  const auto key = NewChallengeKey(std::string(64, 'a'));
  const GtsProfile p{7, GtsGeneration::Four};
  const char path[] = "/pokemondpds/worldexchange/post_finish.asp";
  constexpr unsigned issued = 123456;
  // Computed independently using Python hmac and hashlib.
  const auto hash = "92bfba92706764caf63084ce70bb3d4f33630225";
  EXPECT_EQ(Challenge(key, p, path, issued), "40e201003fd782f4a7834872e107d6d3");
  EXPECT_EQ(Verify(key, p, path, hash, issued + 120), issued);
  EXPECT_FALSE(Verify(key, p, path, hash, issued - 1));
  EXPECT_FALSE(Verify(key, p, path, hash, issued + 121));
  EXPECT_FALSE(Verify(key, {8, p.generation}, path, hash, issued));
  EXPECT_FALSE(Verify(key, {7, GtsGeneration::Five}, path, hash, issued));
  EXPECT_FALSE(Verify(key, p, "/other", hash, issued));
  EXPECT_FALSE(Verify(NewChallengeKey(""), p, path, hash, issued));
  EXPECT_NE(NewChallengeKey(""), NewChallengeKey(""));
  EXPECT_THROW(NewChallengeKey("short"), std::invalid_argument);
}
} // namespace dswt::server::gts
