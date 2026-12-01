#include "gts/gateway.h"
#include <gtest/gtest.h>

namespace dswt::server::gts {
namespace http = boost::beast::http;
namespace {
class GtsAdmission : public testing::Test {
protected:
  Gateway gateway{GtsConfig{0, 0, "example.test", "127.0.0.1:1", ""}};
  http::status MalformedRequest(unsigned pid, const char *peer) {
    HttpServices::Request request{http::verb::get,
                                  "/pokemondpds/worldexchange/info.asp?pid=" + std::to_string(pid) + "&invalid", 10};
    request.set(http::field::host, "GAMESTATS2.gs.example.test:80");
    request.set("X-DSWT-Peer", peer);
    grpc::ClientContext context;
    const auto address = ForwardedPeer(request, boost::asio::ip::address_v4::loopback());
    if (!address) return http::status::bad_request;
    return gateway.Handle(request, context, *address).result();
  }
};
TEST_F(GtsAdmission, ChangingPeerDoesNotResetPlayerBudget) {
  bool limited = false;
  for (unsigned i = 0; i < 100; ++i)
    limited |= MalformedRequest(1, i % 2 ? "192.0.2.1" : "192.0.2.2") == http::status::too_many_requests;
  EXPECT_TRUE(limited);
  EXPECT_EQ(MalformedRequest(2, "192.0.2.1"), http::status::bad_request);
}
TEST_F(GtsAdmission, ChangingPlayerDoesNotResetForwardedPeerBudget) {
  bool limited = false;
  for (unsigned i = 1; i <= 160; ++i)
    limited |= MalformedRequest(i, "192.0.2.1") == http::status::too_many_requests;
  EXPECT_TRUE(limited);
  EXPECT_EQ(MalformedRequest(200, "192.0.2.2"), http::status::bad_request);
}
TEST_F(GtsAdmission, InvalidValidationBodiesStillSpendThePeerBudget) {
  HttpServices::Request request{http::verb::post, "/pokemon/validate", 10};
  request.set(http::field::host, "vld.example.test");
  const auto send = [&](const char *ip) {
    grpc::ClientContext context;
    return gateway.Handle(request, context, boost::asio::ip::make_address(ip)).result();
  };
  bool limited = false;
  for (unsigned i = 0; i < 64; ++i) limited |= send("192.0.2.1") == http::status::request_timeout;
  EXPECT_TRUE(limited);
  EXPECT_EQ(send("192.0.2.2"), http::status::bad_request);
}
TEST(ForwardedPeerTest, RequiresOneAddressFromLocalProxy) {
  HttpServices::Request request;
  const auto remote = boost::asio::ip::make_address("192.0.2.1");
  const auto local = boost::asio::ip::address_v4::loopback();
  EXPECT_FALSE(ForwardedPeer(request, local));
  request.set("X-DSWT-Peer", "192.0.2.1, 192.0.2.2");
  EXPECT_FALSE(ForwardedPeer(request, local));
  request.set("X-DSWT-Peer", remote.to_string());
  EXPECT_FALSE(ForwardedPeer(request, remote));
  EXPECT_EQ(ForwardedPeer(request, local), remote);
  request.insert("X-DSWT-Peer", "192.0.2.2");
  EXPECT_FALSE(ForwardedPeer(request, local));
}
} // namespace
} // namespace dswt::server::gts
