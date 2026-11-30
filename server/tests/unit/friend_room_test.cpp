#include "trade_encoding.h"
#include "dswt/server/trade_gateway.h"
#include "dswt/server/wire_layout.h"

#include <gtest/gtest.h>

namespace dswt::server::detail {
namespace {

TEST(FriendRoomTest, CodesAcceptOnlyTenLowercaseHexDigits) {
  EXPECT_TRUE(FriendCode("01234abcde"));
  for (const auto &code : {"", "01234abcd", "01234abcdef", "01234ABcde", "01234abcd ", "01234abcdg"})
    EXPECT_FALSE(FriendCode(code));
  EXPECT_FALSE(FriendCode(std::string("01234\0bcde", 10)));
}

TEST(FriendRoomTest, GatewayRejectsMalformedVersionFiveBeforeCallingBackend) {
  TradeGateway gateway(grpc::CreateChannel("127.0.0.1:1", grpc::InsecureChannelCredentials()));
  auto rejects = [&](std::string body, unsigned counter = 1) {
    std::string packet(wire::kRequestHeaderSize, 0);
    packet.replace(0, wire::kMagic.size(), wire::kMagic);
    packet[wire::kMagic.size()-1] = wire::kVersionFriend;
    packet[wire::kRequestOperation] = wire::kFriend;
    packet[wire::kRequestBodyLength] = static_cast<char>(body.size());
    packet[wire::kRequestId] = packet[wire::kRequestSaveId] = packet[wire::kRequestCredential] = 1;
    packet[wire::kRequestCounter] = static_cast<char>(counter);
    grpc::ClientContext context;
    EXPECT_EQ(gateway.Exchange(packet + body, context).status, GatewayReply::Status::Invalid);
  };
  std::string join(1, v1::FRIEND_JOIN);
  join += "012345abcd";
  join.append(wire::kFriendTrainerSize + 1, 0);
  for (std::size_t length = 0; length < join.size(); ++length) rejects(join.substr(0, length));
  rejects(join + "x");
  rejects(join, 0);
  join.back() = 2;
  rejects(join);
  join.back() = 0;
  join[1] = 'g';
  rejects(join);
  rejects(std::string(1, static_cast<char>(255)));
}

TEST(FriendRoomTest, RejectsUnknownActionsAndExtraFields) {
  v1::FriendRequest request;
  request.set_action(v1::FRIEND_RECOVER);
  EXPECT_TRUE(FriendShape(request));
  request.mutable_context()->set_counter(1);
  EXPECT_FALSE(FriendShape(request));
  request.set_action(v1::FRIEND_JOIN);
  request.set_trainer(std::string(wire::kFriendTrainerSize, 0));
  request.set_code("01234abcde");
  EXPECT_TRUE(FriendShape(request));
  request.set_level(1);
  EXPECT_FALSE(FriendShape(request));
  request.clear_level();
  request.clear_trainer();
  request.set_action(v1::FRIEND_OFFER);
  request.set_preview(std::string(wire::kPk4Size, 0));
  EXPECT_FALSE(FriendShape(request));
  request.set_level(100);
  EXPECT_TRUE(FriendShape(request));
  request.set_slot(6);
  EXPECT_FALSE(FriendShape(request));
  request.set_action(static_cast<v1::FriendAction>(255));
  EXPECT_FALSE(FriendShape(request));
}

} // namespace
} // namespace dswt::server::detail
