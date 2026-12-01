#include "gts_record.h"

#include <gtest/gtest.h>
#include <random>

namespace dswt::server {
namespace {
TEST(GtsRecord, RejectsMalformedUploadsBeforeOpeningADatabaseConnection) {
  GtsStore store("host=/no/such/socket", {});
  std::mt19937 random(954);
  for (auto gen : {GtsGeneration::Four, GtsGeneration::Five}) {
    for (unsigned size = 0; size <= 432; ++size) {
      GtsUpload upload{std::string(size, 0), std::string(136, 0), 0};
      for (char &c : upload.record)
        c = static_cast<char>(random());
      EXPECT_THROW(store.Post({1, gen}, upload), std::invalid_argument);
      EXPECT_THROW(store.Exchange({1, gen}, 2, upload), std::invalid_argument);
    }
    EXPECT_THROW(store.Search({0, gen}, {1, 3, 0, 0}, 0, 7), std::invalid_argument);
    EXPECT_THROW(store.Search({1, gen}, {1, 3, 50, 49}, 0, 7), std::invalid_argument);
  }
}
TEST(GtsRecord, WritesUtcLittleEndianTimestampAndOwnerWithoutChangingPartyBytes) {
  std::string record(296, '\x5a');
  const auto posted = gts::Deposit({0x12345678, GtsGeneration::Five}, record, 0);
  EXPECT_EQ(posted.substr(0, 236), record.substr(0, 236));
  EXPECT_EQ(posted.substr(0xf8, 8), std::string("\0\0\0\0\1\1\xb2\x07", 8));
  EXPECT_EQ(posted.substr(0x100, 8), std::string(8, 0));
  EXPECT_EQ(posted.substr(0x108, 4), "\x78\x56\x34\x12");
  EXPECT_EQ(posted[0x123], 0);
}
} // namespace
} // namespace dswt::server
