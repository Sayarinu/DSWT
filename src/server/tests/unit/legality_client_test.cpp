#include "dswt/server/legality_client.h"
#include "dswt/server/telemetry.h"

#include <atomic>
#include <functional>
#include <future>
#include <thread>

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include "trade.grpc.pb.h"

namespace dswt::server {
namespace {
constexpr char kPolicy[] = "pkhex-26.08.26-74b88906-dswt5";
using namespace std::chrono_literals;

double QueueMetric(std::string name, std::string source) {
  const auto metrics = Telemetry::Global().Render();
  const auto label = "dswt_validator_queue_" + name + "{source=\"" + source + "\"} ";
  const auto pos = metrics.find(label);
  if (pos == std::string::npos) throw std::runtime_error("missing metric " + label);
  return std::stod(metrics.substr(pos + label.size()));
}

bool WaitFor(const std::function<bool()> &ready) {
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (!ready()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

class FakeValidator final : public v1::PokemonLegality::Service {
public:
  std::function<grpc::Status(grpc::ServerContext *, v1::ValidateReply *)> respond;
  std::atomic<int> calls{0};
  std::atomic<int> format{-1}; // Of the last request.
  grpc::Status Validate(grpc::ServerContext *context, const v1::ValidateRequest *request,
                        v1::ValidateReply *reply) override {
    ++calls;
    EXPECT_EQ(request->pokemon().pk4().size(), 136U);
    EXPECT_EQ(request->pokemon().sha256().size(), 32U);
    EXPECT_EQ(request->pokemon().sha256(),
              std::string("\xb7\x07\x24\x15\x45\xa3\x46\x26\x5a\xab\x1f\xfb\x32\xff\x64\xb5"
                          "\x5b\xf8\xf8\xdc\x1b\x56\xa4\x6e\xf3\x3c\xe3\xd1\x5d\xb1\x1d\x33", 32));
    format = request->format();
    reply->set_legal(true);
    reply->set_format(request->format());
    reply->set_destinations(request->format() == v1::FORMAT_PK5 ? kDestinationBW : kGenIVDestinations);
    reply->set_policy_version(kPolicy);
    reply->set_sha256(request->pokemon().sha256());
    return respond ? respond(context, reply) : grpc::Status::OK;
  }
};

class LegalityClientTest : public testing::Test {
protected:
  void SetUp() override {
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&validator);
    server = builder.BuildAndStart();
    ASSERT_TRUE(server);
    address = "127.0.0.1:" + std::to_string(port);
  }
  void TearDown() override { server->Shutdown(); }
  std::future<LegalityVerdict> CheckAsync(LegalityClient &client, LegalitySource source,
                                         PokemonFormat format = PokemonFormat::PK4) {
    return std::async(std::launch::async, [&, source, format] {
      return client.CheckNewSubmission(source, payload, format).verdict;
    });
  }
  FakeValidator validator;
  std::unique_ptr<grpc::Server> server;
  std::string address;
  std::array<unsigned char, 136> payload{};
};

TEST_F(LegalityClientTest, AcceptsOnlyTheExpectedPolicyAndPayload) {
  LegalityClient client(address, kPolicy);
  auto result = client.CheckNewSubmission(LegalitySource::WonderTrade, payload);
  EXPECT_EQ(result.verdict, LegalityVerdict::Legal);
  EXPECT_EQ(result.destinations, kGenIVDestinations);
  EXPECT_EQ(validator.format.load(), v1::FORMAT_PK4);
}

TEST_F(LegalityClientTest, AsksForTheOwnersFormatAndKeepsItsGeneration) {
  LegalityClient client(address, kPolicy);
  auto result = client.CheckNewSubmission(LegalitySource::WonderTrade, payload, PokemonFormat::PK5);
  EXPECT_EQ(validator.format.load(), v1::FORMAT_PK5);
  EXPECT_EQ(result.verdict, LegalityVerdict::Legal);
  EXPECT_EQ(result.destinations, kDestinationBW);
  validator.respond = [](auto *, auto *reply) { reply->set_destinations(kGenVDestinations); return grpc::Status::OK; };
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload, PokemonFormat::PK5).destinations, kGenVDestinations);
  // A Gen V payload never names a Gen IV game, nor a Gen IV payload a Gen V game.
  for (const std::uint32_t set : {kDestinationDP, kDestinationHGSS | kDestinationB2W2, 32U}) {
    validator.respond = [set](auto *, auto *reply) { reply->set_destinations(set); return grpc::Status::OK; };
    EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload, PokemonFormat::PK5).verdict, LegalityVerdict::Unavailable) << set;
  }
  for (const std::uint32_t set : {kDestinationBW, kDestinationB2W2, kDestinationPt | kDestinationBW}) {
    validator.respond = [set](auto *, auto *reply) { reply->set_destinations(set); return grpc::Status::OK; };
    EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Unavailable) << set;
  }
}

TEST_F(LegalityClientTest, ValidatorThatIgnoresTheFormatIsUnavailableForGenV) {
  // A validator predating the field reads every payload as PK4 and echoes no format,
  // so neither its legal nor its illegal verdict on a Gen V payload is trusted.
  validator.respond = [](auto *, auto *reply) {
    reply->clear_format();
    reply->set_destinations(kGenIVDestinations);
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload, PokemonFormat::PK5).verdict, LegalityVerdict::Unavailable);
  validator.respond = [](auto *, auto *reply) {
    reply->clear_format();
    reply->set_legal(false);
    reply->clear_destinations();
    reply->add_reason_codes("ILLEGAL_DATA");
    return grpc::Status::OK;
  };
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload, PokemonFormat::PK5).verdict, LegalityVerdict::Unavailable);
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Illegal);
}

TEST_F(LegalityClientTest, ReportsGamesThatCanHoldTheOffer) {
  validator.respond = [](auto *, auto *reply) {
    reply->set_destinations(kDestinationPt | kDestinationHGSS);
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto result = client.CheckNewSubmission(LegalitySource::WonderTrade, payload);
  EXPECT_EQ(result.verdict, LegalityVerdict::Legal);
  EXPECT_EQ(result.destinations, kDestinationPt | kDestinationHGSS);
}

TEST_F(LegalityClientTest, RetainsStableRejectionReasons) {
  validator.respond = [](auto *, auto *reply) {
    reply->set_legal(false);
    reply->clear_destinations();
    reply->add_reason_codes("ILLEGAL_ENCOUNTER");
    reply->add_reason_codes("ILLEGAL_MOVES");
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto result = client.CheckNewSubmission(LegalitySource::WonderTrade, payload);
  EXPECT_EQ(result.verdict, LegalityVerdict::Illegal);
  EXPECT_EQ(result.reasons, (std::vector<std::string>{"ILLEGAL_ENCOUNTER", "ILLEGAL_MOVES"}));
  EXPECT_EQ(result.destinations, 0U);
}

TEST_F(LegalityClientTest, RejectsLegalOfferThatFitsNoGame) {
  validator.respond = [](auto *, auto *reply) {
    reply->set_legal(false);
    reply->clear_destinations();
    reply->add_reason_codes("INCOMPATIBLE_GAME");
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto result = client.CheckNewSubmission(LegalitySource::WonderTrade, payload);
  EXPECT_EQ(result.verdict, LegalityVerdict::Illegal);
  EXPECT_EQ(result.reasons, std::vector<std::string>{"INCOMPATIBLE_GAME"});
}

TEST_F(LegalityClientTest, ReportsInappropriateNameAlongsideLegalityReasons) {
  validator.respond = [](auto *, auto *reply) {
    reply->set_legal(false);
    reply->clear_destinations();
    reply->add_reason_codes("ILLEGAL_RNG");
    reply->add_reason_codes("INAPPROPRIATE_NAME");
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto result = client.CheckNewSubmission(LegalitySource::WonderTrade, payload);
  EXPECT_EQ(result.verdict, LegalityVerdict::Illegal);
  EXPECT_EQ(result.reasons, (std::vector<std::string>{"ILLEGAL_RNG", "INAPPROPRIATE_NAME"}));
}

TEST_F(LegalityClientTest, RejectsMalformedUnboundOrAmbiguousReplies) {
  std::vector<std::function<void(v1::ValidateReply *)>> corruptions = {
      [](auto *r) { r->clear_sha256(); },
      [](auto *r) { r->set_sha256(std::string(32, 'x')); },
      [](auto *r) { r->set_policy_version("new-policy"); },
      [](auto *r) { r->set_legal(false); r->clear_destinations(); },
      [](auto *r) { r->add_reason_codes("ILLEGAL_DATA"); },
      // Legal without destinations, as an older validator replies: never "all games".
      [](auto *r) { r->clear_destinations(); },
      // A PK4 offer never fits the Gen V pool (bit 3 Black/White, bit 4 Black 2/White 2).
      [](auto *r) { r->set_destinations(8); },
      [](auto *r) { r->set_destinations(kGenIVDestinations | 16U); },
      [](auto *r) { r->set_destinations(kGenIVDestinations | 0x80000000U); },
      [](auto *r) { r->set_legal(false); r->add_reason_codes("ILLEGAL_DATA"); },
      [](auto *r) { r->set_legal(false); r->clear_destinations(); r->add_reason_codes("UNKNOWN_REASON"); },
      [](auto *r) { r->set_legal(false); r->clear_destinations(); for (int i = 0; i < 9; ++i) r->add_reason_codes("ILLEGAL_DATA"); },
      [](auto *r) { r->set_legal(false); r->clear_destinations(); r->add_reason_codes("ILLEGAL_RNG"); r->add_reason_codes("ILLEGAL_DATA"); },
      [](auto *r) { r->set_policy_version(std::string(2048, 'x')); },
      [](auto *r) { r->set_format(v1::FORMAT_PK5); }};
  LegalityClient client(address, kPolicy);
  for (const auto &corrupt : corruptions) {
    validator.respond = [&](auto *, auto *reply) { corrupt(reply); return grpc::Status::OK; };
    EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Unavailable);
  }
}

TEST_F(LegalityClientTest, RpcFailuresAreUnavailableRatherThanIllegal) {
  LegalityClient client(address, kPolicy);
  for (auto code : {grpc::StatusCode::INVALID_ARGUMENT, grpc::StatusCode::FAILED_PRECONDITION,
                    grpc::StatusCode::UNAVAILABLE, grpc::StatusCode::RESOURCE_EXHAUSTED}) {
    validator.respond = [code](auto *, auto *) { return grpc::Status(code, "unavailable"); };
    EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Unavailable);
  }
  EXPECT_EQ(validator.calls.load(), 4);
}

TEST_F(LegalityClientTest, BoundsTheDeadlineAndDoesNotRetry) {
  validator.respond = [](auto *context, auto *) {
    while (!context->IsCancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return grpc::Status(grpc::StatusCode::CANCELLED, "cancelled");
  };
  LegalityClient client(address, kPolicy, std::chrono::milliseconds(40));
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Unavailable);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
  EXPECT_EQ(validator.calls.load(), 1);
}

TEST_F(LegalityClientTest, WonderTradeCompletesWithinDeadlineDuringGtsFlood) {
  std::promise<void> release;
  validator.respond = [released = release.get_future().share()](auto *context, auto *reply) {
    if (reply->format() == v1::FORMAT_PK5) released.wait_until(context->deadline());
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  const auto rejected = QueueMetric("rejections_total", "gts");
  const auto waits = QueueMetric("wait_seconds_count", "gts");
  const auto seconds = QueueMetric("wait_seconds_sum", "gts");
  auto active = CheckAsync(client, LegalitySource::Gts, PokemonFormat::PK5);
  ASSERT_TRUE(WaitFor([&] { return validator.calls == 1; }));
  auto first = CheckAsync(client, LegalitySource::Gts, PokemonFormat::PK5);
  auto second = CheckAsync(client, LegalitySource::Gts, PokemonFormat::PK5);
  ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "gts") == 2; }));
  constexpr int excess = 32;
  for (int i = 0; i < excess; ++i)
    ASSERT_EQ(client.CheckNewSubmission(LegalitySource::Gts, payload).verdict, LegalityVerdict::Busy);
  EXPECT_EQ(QueueMetric("rejections_total", "gts"), rejected + excess);
  EXPECT_EQ(validator.calls, 1);

  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Legal);
  EXPECT_LT(std::chrono::steady_clock::now() - start, kMaximumLegalityTimeout);
  EXPECT_EQ(QueueMetric("depth", "gts"), 2);
  release.set_value();
  for (auto *check : {&active, &first, &second}) EXPECT_EQ(check->get(), LegalityVerdict::Legal);
  EXPECT_EQ(QueueMetric("depth", "gts"), 0);
  EXPECT_EQ(QueueMetric("wait_seconds_count", "gts"), waits + 2);
  EXPECT_GT(QueueMetric("wait_seconds_sum", "gts"), seconds);
  EXPECT_EQ(validator.calls, 4);
}

TEST_F(LegalityClientTest, WaitingWonderTradeTakesTheNextWorkerBeforeWaitingGts) {
  std::promise<void> free_one, free_other;
  std::atomic<unsigned> order{0};
  validator.respond = [&, first = free_one.get_future().share(), second = free_other.get_future().share()]
      (auto *context, auto *reply) {
    switch (++order) {
      case 1: first.wait_until(context->deadline()); break;
      case 2: second.wait_until(context->deadline()); break;
      case 3: EXPECT_EQ(reply->format(), v1::FORMAT_PK5); break;
    }
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto active = CheckAsync(client, LegalitySource::WonderTrade);
  auto other = CheckAsync(client, LegalitySource::WonderTrade);
  ASSERT_TRUE(WaitFor([&] { return order == 2; }));
  auto gts = CheckAsync(client, LegalitySource::Gts);
  ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "gts") == 1; }));
  auto wonder = CheckAsync(client, LegalitySource::WonderTrade, PokemonFormat::PK5);
  ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "wonder_trade") == 1; }));
  free_one.set_value();
  EXPECT_EQ(wonder.get(), LegalityVerdict::Legal);
  EXPECT_EQ(gts.get(), LegalityVerdict::Legal);
  free_other.set_value();
  EXPECT_EQ(active.get(), LegalityVerdict::Legal);
  EXPECT_EQ(other.get(), LegalityVerdict::Legal);
}

TEST_F(LegalityClientTest, FriendTradeWaitUsesTheOriginalRpcDeadline) {
  std::promise<void> release;
  std::promise<std::chrono::system_clock::time_point> friend_deadline;
  validator.respond = [&, released = release.get_future().share()](auto *context, auto *reply) {
    if (reply->format() == v1::FORMAT_PK4) released.wait_until(context->deadline());
    else friend_deadline.set_value(context->deadline());
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto gts = CheckAsync(client, LegalitySource::Gts);
  ASSERT_TRUE(WaitFor([&] { return validator.calls == 1; }));
  auto companion = CheckAsync(client, LegalitySource::CompanionFriendTrade, PokemonFormat::PK5);
  ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "companion_friend_trade") == 1; }));
  // Allow for gRPC rounding the propagated timeout, then keep the slot occupied past that margin.
  const auto latest_deadline = std::chrono::system_clock::now() + kMaximumLegalityTimeout + 25ms;
  std::this_thread::sleep_for(100ms);
  release.set_value();
  EXPECT_EQ(gts.get(), LegalityVerdict::Legal);
  ASSERT_EQ(companion.get(), LegalityVerdict::Legal);
  EXPECT_LT(friend_deadline.get_future().get(), latest_deadline);
  EXPECT_EQ(QueueMetric("depth", "companion_friend_trade"), 0);
}

TEST_F(LegalityClientTest, SingleWorkerRemainsAvailableForWonderTrade) {
  LegalityClient client(address, kPolicy, kMaximumLegalityTimeout, 1);
  for (auto source : {LegalitySource::Gts, LegalitySource::CompanionFriendTrade})
    EXPECT_EQ(client.CheckNewSubmission(source, payload).verdict, LegalityVerdict::Busy);
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Legal);
  EXPECT_EQ(validator.calls, 1);
}

TEST_F(LegalityClientTest, LateWaitersFromEverySourceAreBusyWithoutAnRpc) {
  std::promise<void> release;
  validator.respond = [released = release.get_future().share()](auto *context, auto *) {
    released.wait_until(context->deadline());
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  auto first = CheckAsync(client, LegalitySource::WonderTrade);
  auto second = CheckAsync(client, LegalitySource::WonderTrade);
  ASSERT_TRUE(WaitFor([&] { return validator.calls == 2; }));
  auto gts = CheckAsync(client, LegalitySource::Gts);
  auto friend_trade = CheckAsync(client, LegalitySource::CompanionFriendTrade);
  auto wonder = CheckAsync(client, LegalitySource::WonderTrade);
  ASSERT_TRUE(WaitFor([] {
    return QueueMetric("depth", "gts") == 1 && QueueMetric("depth", "companion_friend_trade") == 1 &&
           QueueMetric("depth", "wonder_trade") == 1;
  }));
  // Release before the 1.5-second RPC deadline, with less than one second left for analysis.
  std::this_thread::sleep_for(650ms);
  release.set_value();
  EXPECT_EQ(first.get(), LegalityVerdict::Legal);
  EXPECT_EQ(second.get(), LegalityVerdict::Legal);
  for (auto *waiter : {&gts, &friend_trade, &wonder}) EXPECT_EQ(waiter->get(), LegalityVerdict::Busy);
  EXPECT_EQ(validator.calls, 2);
}

TEST_F(LegalityClientTest, CancelledAndTimedOutRpcsHoldOnlyTheirOwnSlotThroughCleanup) {
  using Clock = std::chrono::steady_clock;
  for (auto code : {grpc::StatusCode::CANCELLED, grpc::StatusCode::DEADLINE_EXCEEDED}) {
    SCOPED_TRACE(code);
    LegalityClient client(address, kPolicy);
    std::promise<void> release;
    const auto before = validator.calls.load();
    validator.respond = [&, code, released = release.get_future().share()](auto *ctx, auto *reply) {
      if (validator.calls == before + 1) return grpc::Status(code, "interrupted");
      if (reply->format() == v1::FORMAT_PK5) released.wait_until(ctx->deadline());
      return grpc::Status::OK;
    };
    const auto start = Clock::now();
    ASSERT_EQ(client.CheckNewSubmission(LegalitySource::Gts, payload).verdict, LegalityVerdict::Unavailable);
    auto low = CheckAsync(client, LegalitySource::Gts);
    ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "gts") == 1; }));
    auto reserved = CheckAsync(client, LegalitySource::WonderTrade, PokemonFormat::PK5);
    ASSERT_TRUE(WaitFor([&] { return validator.calls == before + 2; }));
    auto wonder = CheckAsync(client, LegalitySource::WonderTrade);
    EXPECT_EQ(low.get(), LegalityVerdict::Busy);
    EXPECT_EQ(wonder.get(), LegalityVerdict::Busy);
    EXPECT_EQ(validator.calls, before + 2);

    // This waiter has enough budget to dispatch when cleanup ends, with no intervening RPC release.
    std::this_thread::sleep_until(start + 750ms);
    EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Legal);
    EXPECT_GE(Clock::now() - start, 1s);
    release.set_value();
    EXPECT_EQ(reserved.get(), LegalityVerdict::Legal);
    EXPECT_EQ(validator.calls, before + 3);
  }
}

TEST_F(LegalityClientTest, ExpiredGtsWaitIsRetryableAndNeverReachesTheValidator) {
  std::promise<void> release_initial, release_next;
  std::atomic<unsigned> calls{0};
  validator.respond = [&, initial = release_initial.get_future().share(), next = release_next.get_future().share()]
      (auto *context, auto *) {
    (++calls <= 2 ? initial : next).wait_until(context->deadline());
    return grpc::Status::OK;
  };
  LegalityClient client(address, kPolicy);
  const auto rejected = QueueMetric("rejections_total", "gts");
  auto first = CheckAsync(client, LegalitySource::WonderTrade);
  auto second = CheckAsync(client, LegalitySource::WonderTrade);
  ASSERT_TRUE(WaitFor([&] { return calls == 2; }));
  auto gts = CheckAsync(client, LegalitySource::Gts);
  ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "gts") == 1; }));
  // The replacement RPCs need deadlines later than the GTS wait they keep queued.
  std::this_thread::sleep_for(100ms);
  auto third = CheckAsync(client, LegalitySource::WonderTrade);
  auto fourth = CheckAsync(client, LegalitySource::WonderTrade);
  ASSERT_TRUE(WaitFor([] { return QueueMetric("depth", "wonder_trade") == 2; }));
  release_initial.set_value();
  EXPECT_EQ(first.get(), LegalityVerdict::Legal);
  EXPECT_EQ(second.get(), LegalityVerdict::Legal);
  EXPECT_EQ(gts.get(), LegalityVerdict::Busy);
  release_next.set_value();
  EXPECT_EQ(third.get(), LegalityVerdict::Legal);
  EXPECT_EQ(fourth.get(), LegalityVerdict::Legal);
  EXPECT_EQ(calls, 4);
  EXPECT_EQ(QueueMetric("depth", "gts"), 0);
  EXPECT_EQ(QueueMetric("rejections_total", "gts"), rejected + 1);
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::Gts, payload).verdict, LegalityVerdict::Legal);
}

TEST_F(LegalityClientTest, StoppedValidatorIsUnavailable) {
  server->Shutdown();
  LegalityClient client(address, kPolicy);
  EXPECT_EQ(client.CheckNewSubmission(LegalitySource::WonderTrade, payload).verdict, LegalityVerdict::Unavailable);
}

TEST_F(LegalityClientTest, RejectsInvalidPolicyAndDeadlineConfiguration) {
  EXPECT_THROW(LegalityClient(address, ""), std::invalid_argument);
  EXPECT_THROW(LegalityClient(address, std::string(65, 'x')), std::invalid_argument);
  EXPECT_THROW(LegalityClient(address, "invalid policy"), std::invalid_argument);
  EXPECT_THROW(LegalityClient(address, kPolicy, std::chrono::milliseconds(0)), std::invalid_argument);
  EXPECT_THROW(LegalityClient(address, kPolicy, std::chrono::milliseconds(1501)), std::invalid_argument);
  EXPECT_THROW(LegalityClient(address, kPolicy, kMaximumLegalityTimeout, 0), std::invalid_argument);
  EXPECT_THROW(LegalityClient(address, kPolicy, kMaximumLegalityTimeout, 9), std::invalid_argument);
}

TEST(RefusalFor, TellsThePlayerTheReasonTheyCanActOn) {
  EXPECT_EQ(RefusalFor({}), v1::REFUSAL_UNSPECIFIED);
  EXPECT_EQ(RefusalFor({"EGG_NOT_ALLOWED"}), v1::REFUSAL_EGG);
  EXPECT_EQ(RefusalFor({"MAIL_NOT_ALLOWED"}), v1::REFUSAL_MAIL);
  EXPECT_EQ(RefusalFor({"INCOMPATIBLE_FORM"}), v1::REFUSAL_INCOMPATIBLE);
  EXPECT_EQ(RefusalFor({"INCOMPATIBLE_GAME"}), v1::REFUSAL_INCOMPATIBLE);
  for (const char *reason : {"ILLEGAL_ENCOUNTER", "ILLEGAL_RNG", "ILLEGAL_MOVES", "ILLEGAL_DATA",
                             "INVALID_SPECIES", "INVALID_STRUCTURE"})
    EXPECT_EQ(RefusalFor({reason}), v1::REFUSAL_ILLEGAL) << reason;
  EXPECT_EQ(RefusalFor({"INAPPROPRIATE_NAME"}), v1::REFUSAL_NAME);
  // Renaming would not make an illegal Pokémon legal.
  EXPECT_EQ(RefusalFor({"ILLEGAL_RNG", "INAPPROPRIATE_NAME"}), v1::REFUSAL_ILLEGAL);
  EXPECT_EQ(RefusalFor({"ILLEGAL_DATA", "INCOMPATIBLE_FORM"}), v1::REFUSAL_INCOMPATIBLE);
  EXPECT_EQ(RefusalFor({"MAIL_NOT_ALLOWED", "EGG_NOT_ALLOWED"}), v1::REFUSAL_EGG);
  EXPECT_EQ(RefusalFor({"SOMETHING_NEW"}), v1::REFUSAL_UNSPECIFIED);
}
} // namespace
} // namespace dswt::server
