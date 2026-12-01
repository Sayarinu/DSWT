#include "dswt/server/match_worker.h"
#include "dswt/server/matcher_service.h"
#include "dswt/server/offer_screener.h"
#include "dswt/server/trade_service.h"
#include "dswt/server/identity_store.h"

#include "game_variant.h"
#include "postgres.h"
#include "trade_encoding.h"

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <future>
#include <limits>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char **environ;

namespace dswt::server {
namespace {

std::string Identifier() {
  static std::atomic<unsigned> serial{1};
  const auto value = serial++;
  std::string id(16, '\0');
  id[0] = '\xD6'; id[1] = static_cast<char>(value >> 8); id[2] = static_cast<char>(value);
  return id;
}

constexpr unsigned kCustomSpecies = 99;

struct Client {
  v1::Credentials auth;
  v1::SubmitRequest submission;
  v1::TradeSnapshot offer;
};

class MatcherTest : public testing::Test {
protected:
  detail::Database database{""};
  // The validator's destination set for the next submission.
  std::atomic<std::uint32_t> destinations{kGenIVDestinations};
  TradeService trades{"", [this](const auto &data, auto) {
    if (data[8] == kCustomSpecies) return LegalityDecision{LegalityVerdict::Custom, {"ILLEGAL_ENCOUNTER"}, destinations.load()};
    return LegalityDecision{LegalityVerdict::Legal, {}, destinations.load()};
  },
      [](auto) { return true; }};
  MatcherService matcher{"", [](auto) { return true; }};
  std::vector<v1::Credentials> owners;

  Client Queue(unsigned species = 1, std::uint32_t variant = detail::kLegacyPlatinum,
               std::uint32_t holds = kGenIVDestinations, bool allows_custom = false,
               v1::ResultCode expected = v1::RESULT_OK) {
    IdentityId nonce{};
    const auto random = Identifier();
    std::copy(random.begin(), random.end(), nonce.begin());
    SaveCredential credential{};
    credential.fill(0x51);
    const auto identity = IdentityStore("").Enroll(nonce, credential, variant);
    if (!identity) throw std::runtime_error("enrollment fixture failed");
    Client client;
    client.auth.set_save_id(identity->data(), identity->size());
    client.auth.set_credential(credential.data(), credential.size());
    owners.push_back(client.auth);
    *client.submission.mutable_context()->mutable_auth() = client.auth;
    client.submission.mutable_context()->set_operation_id(Identifier());
    client.submission.mutable_context()->set_counter(1);
    client.submission.set_escrow_generation(1);
    client.submission.set_allow_custom(allows_custom);
    std::string data(136, '\0');
    data[8] = static_cast<char>(species); data[6] = static_cast<char>(species);
    client.submission.mutable_pokemon()->set_pk4(data);
    client.submission.mutable_pokemon()->set_sha256(detail::HashBytes(data));
    v1::MutationReply reply;
    destinations = holds;
    const auto status = trades.Submit(nullptr, &client.submission, &reply);
    if (!status.ok() || reply.context().result() != expected) throw std::runtime_error("submission fixture failed");
    client.offer = reply.outcome();
    return client;
  }

  v1::MatchReply Match(std::string operation = Identifier(), MatcherService *service = nullptr) {
    v1::MatchRequest request;
    request.set_operation_id(operation);
    v1::MatchReply reply;
    EXPECT_TRUE((service ? service : &matcher)->MatchNext(nullptr, &request, &reply).ok());
    return reply;
  }

  v1::MatchReply Final(const std::string &operation, MatcherService &service) {
    v1::MatchReply reply;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    do {
      reply = Match(operation, &service);
      if (reply.result() != v1::RESULT_PROCESSING) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return reply;
  }

  v1::StatusReply Status(const v1::Credentials &auth) {
    v1::StatusRequest request;
    *request.mutable_auth() = auth;
    v1::StatusReply reply;
    EXPECT_TRUE(trades.Status(nullptr, &request, &reply).ok());
    return reply;
  }

  v1::MutationReply Cancel(const Client &client) {
    v1::CancelRequest request;
    *request.mutable_context()->mutable_auth() = client.auth;
    request.mutable_context()->set_operation_id(Identifier());
    request.mutable_context()->set_counter(2);
    request.set_trade_id(client.offer.trade_id());
    v1::MutationReply reply;
    EXPECT_TRUE(trades.Cancel(nullptr, &request, &reply).ok());
    return reply;
  }

  v1::CollectReply Collect(const Client &client) {
    v1::CollectRequest request;
    *request.mutable_auth() = client.auth;
    request.set_trade_id(client.offer.trade_id());
    v1::CollectReply reply;
    EXPECT_TRUE(trades.Collect(nullptr, &request, &reply).ok());
    return reply;
  }

  // How many retained matches include this offer.
  int Matches(const Client &client) {
    auto row = database.Parameters("SELECT count(*) FROM dswt.matches WHERE $1::uuid IN (first_trade_id, second_trade_id)",
        {detail::HexBytes(client.offer.trade_id())});
    return std::stoi(PQgetvalue(row.get(), 0, 0));
  }

  std::string Scalar(const char *sql) {
    auto row = database.Execute(sql);
    return PQgetvalue(row.get(), 0, 0);
  }

  void TearDown() override {
    // Retain all evidence. Finish these synthetic offers through the real
    // lifecycle so later fixtures start with an empty eligible queue.
    for (const auto &auth : owners) {
      auto current = Status(auth);
      if (current.trade().state() == v1::TRADE_NONE) continue;
      v1::MutationReply reply;
      if (current.trade().state() == v1::TRADE_QUEUED) {
        v1::CancelRequest request;
        *request.mutable_context()->mutable_auth() = auth;
        request.mutable_context()->set_operation_id(Identifier());
        request.mutable_context()->set_counter(current.context().next_counter());
        request.set_trade_id(current.trade().trade_id());
        EXPECT_TRUE(trades.Cancel(nullptr, &request, &reply).ok());
        current = Status(auth);
      }
      v1::AcknowledgeRequest request;
      *request.mutable_context()->mutable_auth() = auth;
      request.mutable_context()->set_operation_id(Identifier());
      request.mutable_context()->set_counter(current.context().next_counter());
      request.set_trade_id(current.trade().trade_id());
      request.set_receipt_id(current.trade().receipt_id());
      request.set_delivered_sha256(current.trade().received_sha256());
      request.set_applied_sha256(detail::HashBytes("synthetic applied image"));
      request.set_applied_generation(4);
      EXPECT_TRUE(trades.Acknowledge(nullptr, &request, &reply).ok());
      EXPECT_EQ(reply.context().result(), v1::RESULT_OK);
    }
  }
};

TEST_F(MatcherTest, CustomOffersRequireConsentFromBothSaves) {
  const auto refused = Queue(kCustomSpecies, detail::kLegacyPlatinum, kGenIVDestinations, false, v1::RESULT_ILLEGAL_POKEMON);
  EXPECT_EQ(Status(refused.auth).trade().state(), v1::TRADE_NONE);
  const auto custom = Queue(kCustomSpecies, detail::kLegacyPlatinum, kGenIVDestinations, true);
  const auto strict = Queue(25);
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  const auto flexible = Queue(26, detail::kLegacyPlatinum, kGenIVDestinations, true);
  EXPECT_EQ(Match().result(), v1::RESULT_OK);
  EXPECT_EQ(Status(strict.auth).trade().state(), v1::TRADE_QUEUED);
  auto received = Collect(flexible);
  ASSERT_EQ(received.context().result(), v1::RESULT_OK);
  EXPECT_EQ(received.pokemon().pk4(), custom.submission.pokemon().pk4());
  received = Collect(custom);
  ASSERT_EQ(received.context().result(), v1::RESULT_OK);
  EXPECT_EQ(received.pokemon().pk4(), flexible.submission.pokemon().pk4());
  auto different = flexible.submission;
  different.set_allow_custom(false);
  v1::MutationReply reply;
  ASSERT_TRUE(trades.Submit(nullptr, &different, &reply).ok());
  EXPECT_EQ(reply.context().result(), v1::RESULT_CONFLICT);
}

TEST_F(MatcherTest, TwoCustomOffersCanMatch) {
  const auto first = Queue(kCustomSpecies, detail::kLegacyPlatinum, kGenIVDestinations, true);
  const auto second = Queue(kCustomSpecies, detail::kLegacyPlatinum, kGenIVDestinations, true);
  EXPECT_EQ(Match().result(), v1::RESULT_OK);
  EXPECT_EQ(Status(first.auth).trade().state(), v1::TRADE_MATCHED);
  EXPECT_EQ(Status(second.auth).trade().state(), v1::TRADE_MATCHED);
}

TEST_F(MatcherTest, NeverPairsAnOfferWhoseNameScreeningRefusedIt) {
  const auto refused = Queue(201);
  const auto other = Queue(202);
  // A later rule screens both queued offers again and refuses the first one's name.
  OfferScreener screener("", [](const auto &data, auto) {
    return data[8] == 201 ? LegalityDecision{LegalityVerdict::Illegal, {kInappropriateName}, 0}
                          : LegalityDecision{LegalityVerdict::Legal, {}, kGenIVDestinations};
  }, kNameRule + 1);
  while (screener.Poll(64) != 0) {}
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  const auto third = Queue(203);
  const auto reply = Match();
  ASSERT_EQ(reply.result(), v1::RESULT_OK);
  EXPECT_EQ((std::set<std::string>{reply.first_trade_id(), reply.second_trade_id()}),
            (std::set<std::string>{other.offer.trade_id(), third.offer.trade_id()}));
  EXPECT_EQ(Status(refused.auth).trade().state(), v1::TRADE_QUEUED);
}

TEST_F(MatcherTest, PairAvailabilityNeedsTwoQueuedOwnersAndWritesNothing) {
  const auto attempts = Scalar("SELECT count(*) FROM dswt.matcher_attempts");
  const auto position = Scalar("SELECT pg_current_wal_insert_lsn()");
  EXPECT_FALSE(matcher.PairAvailable());
  Queue();
  EXPECT_FALSE(matcher.PairAvailable());
  Queue();
  const auto queued = Scalar("SELECT pg_current_wal_insert_lsn()");
  EXPECT_NE(position, queued);
  EXPECT_TRUE(matcher.PairAvailable());
  EXPECT_EQ(Scalar("SELECT count(*) FROM dswt.matcher_attempts"), attempts);
  EXPECT_EQ(Scalar("SELECT pg_current_wal_insert_lsn()"), queued);
}

TEST_F(MatcherTest, PairAvailabilityFailsClosedWithoutADatabase) {
  EXPECT_FALSE(MatcherService("host=/nonexistent port=1 dbname=none").PairAvailable());
}

TEST_F(MatcherTest, InProcessWorkerPairsQueuedOffersWithoutANetworkEndpoint) {
  const auto first = Queue(), second = Queue();
  MatchWorker worker([this](const auto &request, auto *reply) { return matcher.MatchNext(nullptr, &request, reply); },
                     [this] { return matcher.PairAvailable(); });
  EXPECT_EQ(worker.Poll().count(), 0);
  EXPECT_EQ(Collect(first).context().result(), v1::RESULT_OK);
  EXPECT_EQ(Collect(second).context().result(), v1::RESULT_OK);
  EXPECT_FALSE(worker.Pending());
  EXPECT_GT(worker.Poll().count(), 0) << "nothing further to pair";
}

TEST_F(MatcherTest, InvalidRequestsAndMissingRecoveryDoNotCreateAttempts) {
  for (auto operation : {std::string{}, std::string(16, '\0'), std::string(17, 'x')})
    EXPECT_EQ(Match(operation).result(), v1::RESULT_INVALID_REQUEST);
  const auto before = Scalar("SELECT count(*) FROM dswt.audit_journal");
  MatcherService closed("");
  const auto reply = Match(Identifier(), &closed);
  EXPECT_EQ(reply.result(), v1::RESULT_PROCESSING);
  EXPECT_TRUE(reply.first_trade_id().empty());
  EXPECT_EQ(Scalar("SELECT count(*) FROM dswt.audit_journal"), before);
}

TEST_F(MatcherTest, EmptyAndSingleQueuesRetainNoPairWithoutExpiry) {
  const auto empty = Identifier();
  EXPECT_EQ(Match(empty).result(), v1::RESULT_NOT_FOUND);
  const auto first = Queue();
  EXPECT_EQ(Match(empty).result(), v1::RESULT_NOT_FOUND);
  const auto single = Identifier();
  EXPECT_EQ(Match(single).result(), v1::RESULT_NOT_FOUND);
  EXPECT_EQ(Status(first.auth).trade().state(), v1::TRADE_QUEUED);
  const auto second = Queue(2);
  EXPECT_EQ(Match(single).result(), v1::RESULT_NOT_FOUND);
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ((std::set<std::string>{pair.first_trade_id(), pair.second_trade_id()}),
            (std::set<std::string>{first.offer.trade_id(), second.offer.trade_id()}));
}

TEST_F(MatcherTest, PairPreservesBothCanonicalPayloadsAndOriginalRetryOutcome) {
  const auto first = Queue(), second = Queue(2);
  const auto operation = Identifier();
  const auto pair = Match(operation);
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  const auto one = Collect(first), two = Collect(second);
  ASSERT_EQ(one.context().result(), v1::RESULT_OK);
  ASSERT_EQ(two.context().result(), v1::RESULT_OK);
  EXPECT_EQ(one.pokemon().SerializeAsString(), second.submission.pokemon().SerializeAsString());
  EXPECT_EQ(two.pokemon().SerializeAsString(), first.submission.pokemon().SerializeAsString());
  EXPECT_EQ(one.trade().delivery_kind(), v1::DELIVERY_MATCH);
  EXPECT_NE(one.trade().received_asset_id(), two.trade().received_asset_id());
  EXPECT_EQ(Match(operation).SerializeAsString(), pair.SerializeAsString());
  EXPECT_EQ(Cancel(first).context().result(), v1::RESULT_CONFLICT);
  EXPECT_EQ(Match(operation).SerializeAsString(), pair.SerializeAsString());
}

TEST_F(MatcherTest, OldestEligibleOfferAnchorsEachPair) {
  std::vector<Client> clients;
  for (int i = 0; i < 6; ++i) clients.push_back(Queue(i + 1));
  // One operation pairs the whole queue; the reply names its first pair, which the oldest anchored.
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_TRUE(pair.first_trade_id() == clients[0].offer.trade_id() || pair.second_trade_id() == clients[0].offer.trade_id());
  for (const auto &client : clients) {
    EXPECT_EQ(Matches(client), 1);
    EXPECT_EQ(Status(client.auth).trade().state(), v1::TRADE_MATCHED);
  }
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
}

TEST_F(MatcherTest, OneOperationPairsAtMostABatch) {
  std::vector<Client> clients;
  for (int i = 0; i < 18; ++i) clients.push_back(Queue(i + 1));
  const auto operation = Identifier();
  const auto first = Match(operation);
  ASSERT_EQ(first.result(), v1::RESULT_OK);
  const auto matched = [&] {
    int count = 0;
    for (const auto &client : clients) count += Matches(client);
    return count;
  };
  EXPECT_EQ(matched(), 16) << "eight pairs share one operation";
  EXPECT_EQ(Scalar("SELECT count(DISTINCT operation_id) FROM dswt.matches m JOIN dswt.matcher_attempts a USING(match_id, operation_id)"),
            Scalar("SELECT count(*) FROM dswt.matches"));
  EXPECT_EQ(Match(operation).SerializeAsString(), first.SerializeAsString());
  EXPECT_EQ(matched(), 16) << "a replay pairs nothing more";
  ASSERT_EQ(Match().result(), v1::RESULT_OK);
  EXPECT_EQ(matched(), 18);
  for (const auto &client : clients) EXPECT_EQ(Matches(client), 1);
}

TEST_F(MatcherTest, BusyOldestIdentityIsSkippedAndServedAfterRelease) {
  const auto first = Queue();
  Queue(); Queue(); Queue();
  {
    detail::Transaction transaction(database);
    database.Parameters("SELECT save_id FROM dswt.save_identities WHERE save_id=$1::uuid FOR UPDATE",
        {detail::HexBytes(first.auth.save_id())});
    const auto pair = Match();
    ASSERT_EQ(pair.result(), v1::RESULT_OK);
    EXPECT_NE(pair.first_trade_id(), first.offer.trade_id());
    EXPECT_NE(pair.second_trade_id(), first.offer.trade_id());
    transaction.Commit();
  }
  const auto pair = Match();
  EXPECT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_TRUE(pair.first_trade_id() == first.offer.trade_id() || pair.second_trade_id() == first.offer.trade_id());
}

constexpr auto kDiamond = detail::GameVariant(detail::GameFamily::DiamondPearl, 10, 2, 0);
constexpr auto kPlatinum = detail::GameVariant(detail::GameFamily::Platinum, 12, 2, 0);
constexpr auto kSoulSilver = detail::GameVariant(detail::GameFamily::HeartGoldSoulSilver, 8, 2, 0);
constexpr auto kBlack = detail::GameVariant(detail::GameFamily::BlackWhite, 21, 2, 0);
constexpr auto kWhite2 = detail::GameVariant(detail::GameFamily::Black2White2, 22, 2, 0);

std::set<std::string> Traded(const v1::MatchReply &reply) { return {reply.first_trade_id(), reply.second_trade_id()}; }

TEST_F(MatcherTest, IdleWorkerRecordsNoAttemptsUntilACompatiblePairQueues) {
  int calls = 0;
  MatchWorker worker([&](const auto &request, auto *reply) { ++calls; return matcher.MatchNext(nullptr, &request, reply); },
                     [this] { return matcher.PairAvailable(); });
  const auto attempts = Scalar("SELECT count(*) FROM dswt.matcher_attempts");
  const auto Idle = [&] {
    for (int tick = 0; tick < 5; ++tick) EXPECT_EQ(worker.Poll(), MatchWorker::kIdleDelay);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(Scalar("SELECT count(*) FROM dswt.matcher_attempts"), attempts);
  };
  Idle();
  const auto form = Queue(1, kPlatinum, kDestinationPt);
  Idle();
  Queue(2, kDiamond, kGenIVDestinations);
  Idle();
  const auto platinum = Queue(3, kPlatinum, kDestinationPt);
  EXPECT_EQ(worker.Poll().count(), 0);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(Collect(form).context().result(), v1::RESULT_OK);
  EXPECT_EQ(Collect(platinum).context().result(), v1::RESULT_OK);
  EXPECT_EQ(worker.Poll(), MatchWorker::kIdleDelay) << "only the incompatible Diamond offer remains";
  EXPECT_EQ(calls, 1);
}

TEST_F(MatcherTest, PlatinumOnlyOfferNeverMatchesIntoDiamondPearl) {
  // Diamond's offer could go to Platinum, but a Platinum-only form cannot go to Diamond.
  const auto form = Queue(1, kPlatinum, kDestinationPt), diamond = Queue(2, kDiamond, kGenIVDestinations);
  EXPECT_FALSE(matcher.PairAvailable());
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  EXPECT_EQ(Status(form.auth).trade().state(), v1::TRADE_QUEUED);
  EXPECT_EQ(Status(diamond.auth).trade().state(), v1::TRADE_QUEUED);
  const auto platinum = Queue(3, kPlatinum, kDestinationPt);
  EXPECT_TRUE(matcher.PairAvailable());
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{form.offer.trade_id(), platinum.offer.trade_id()}));
  EXPECT_EQ(Status(diamond.auth).trade().state(), v1::TRADE_QUEUED);
}

TEST_F(MatcherTest, CompatibleCrossGamePairMatches) {
  const auto diamond = Queue(1, kDiamond, kDestinationDP | kDestinationHGSS);
  const auto soulsilver = Queue(2, kSoulSilver, kDestinationDP | kDestinationPt);
  EXPECT_TRUE(matcher.PairAvailable());
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{diamond.offer.trade_id(), soulsilver.offer.trade_id()}));
  EXPECT_EQ(Collect(diamond).pokemon().pk4(), soulsilver.submission.pokemon().pk4());
}

TEST_F(MatcherTest, GenIVAndGenVOffersNeverPair) {
  const auto platinum = Queue(1, kPlatinum, kGenIVDestinations), black = Queue(2, kBlack, kGenVDestinations);
  const auto diamond = Queue(3, kDiamond, kGenIVDestinations);
  // Only the two Gen IV offers pair; the Black offer waits for a Gen V peer.
  EXPECT_EQ(Traded(Match()), (std::set<std::string>{platinum.offer.trade_id(), diamond.offer.trade_id()}));
  Queue(4, kSoulSilver, kGenIVDestinations);
  EXPECT_FALSE(matcher.PairAvailable());
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  EXPECT_EQ(Status(black.auth).trade().state(), v1::TRADE_QUEUED);
  const auto white2 = Queue(5, kWhite2, kGenVDestinations);
  EXPECT_TRUE(matcher.PairAvailable());
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{black.offer.trade_id(), white2.offer.trade_id()}));
  EXPECT_EQ(Collect(black).pokemon().pk4(), white2.submission.pokemon().pk4());
}

TEST_F(MatcherTest, BlackWhiteAndBlack2White2PairWhenEachCanHoldTheOther) {
  // A Black 2/White 2-only Pokémon cannot go to Black/White.
  const auto sequel = Queue(1, kWhite2, kDestinationB2W2), black = Queue(2, kBlack, kGenVDestinations);
  EXPECT_FALSE(matcher.PairAvailable());
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  const auto white2 = Queue(3, kWhite2, kDestinationBW | kDestinationB2W2);
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{sequel.offer.trade_id(), white2.offer.trade_id()}));
  EXPECT_EQ(Status(black.auth).trade().state(), v1::TRADE_QUEUED);
  const auto white = Queue(4, kBlack, kDestinationB2W2);
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND) << "Black cannot hold the Black 2/White 2-only offer";
  const auto other = Queue(5, kWhite2, kDestinationBW);
  const auto cross = Match();
  ASSERT_EQ(cross.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(cross), (std::set<std::string>{black.offer.trade_id(), other.offer.trade_id()}));
  EXPECT_EQ(Status(white.auth).trade().state(), v1::TRADE_QUEUED);
}

TEST_F(MatcherTest, LegacyOffersArePlatinumOnly) {
  // Migration 0005 stores Platinum only for offers queued before destination sets.
  const auto legacy = Queue(1, detail::kLegacyPlatinum, kDestinationPt);
  const auto soulsilver = Queue(2, kSoulSilver, kGenIVDestinations);
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  const auto platinum = Queue(3, kPlatinum, kGenIVDestinations);
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{legacy.offer.trade_id(), platinum.offer.trade_id()}));
  EXPECT_EQ(Status(soulsilver.auth).trade().state(), v1::TRADE_QUEUED);
}

TEST_F(MatcherTest, IncompatibleOldestOfferDoesNotStallTheQueue) {
  const auto stranded = Queue(1, kPlatinum, kDestinationPt);
  const auto first = Queue(2, kDiamond), second = Queue(3, kSoulSilver);
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{first.offer.trade_id(), second.offer.trade_id()}));
  EXPECT_EQ(Status(stranded.auth).trade().state(), v1::TRADE_QUEUED);
  EXPECT_FALSE(matcher.PairAvailable());
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
  // The waiting offer keeps its age and anchors once a compatible peer queues.
  Queue(4, kSoulSilver); Queue(5, kSoulSilver);
  const auto late = Queue(6, kPlatinum);
  const auto served = Match();
  ASSERT_EQ(served.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(served), (std::set<std::string>{stranded.offer.trade_id(), late.offer.trade_id()}));
}

TEST_F(MatcherTest, AnchorWithOnlyBusyPeersGivesWayToTheNextAnchor) {
  // The oldest Diamond-only offer pairs only with the other Diamond owner, whose
  // offer SoulSilver-only players cannot take; they pair with each other.
  const auto oldest = Queue(1, kDiamond, kDestinationDP);
  const auto busy = Queue(2, kDiamond, kGenIVDestinations);
  const auto first = Queue(3, kSoulSilver, kDestinationHGSS), second = Queue(4, kSoulSilver, kDestinationHGSS);
  {
    detail::Transaction transaction(database);
    database.Parameters("SELECT save_id FROM dswt.save_identities WHERE save_id=$1::uuid FOR UPDATE",
        {detail::HexBytes(busy.auth.save_id())});
    const auto pair = Match();
    ASSERT_EQ(pair.result(), v1::RESULT_OK);
    EXPECT_EQ(Traded(pair), (std::set<std::string>{first.offer.trade_id(), second.offer.trade_id()}));
    transaction.Commit();
  }
  const auto pair = Match();
  ASSERT_EQ(pair.result(), v1::RESULT_OK);
  EXPECT_EQ(Traded(pair), (std::set<std::string>{oldest.offer.trade_id(), busy.offer.trade_id()}));
}

TEST_F(MatcherTest, IndependentReplicasMatchEveryOfferOnce) {
  std::vector<Client> clients;
  for (int i = 0; i < 24; ++i) clients.push_back(Queue(i + 1));
  std::vector<std::future<v1::MatchReply>> workers;
  for (int i = 0; i < 12; ++i) workers.push_back(std::async(std::launch::async, [&] {
    MatcherService replica("", [](auto) { return true; });
    const auto operation = Identifier();
    const auto reply = Final(operation, replica);
    EXPECT_EQ(Final(operation, replica).SerializeAsString(), reply.SerializeAsString());
    return reply;
  }));
  // A batch can take several pairs, so some workers find nothing left.
  for (auto &worker : workers) {
    const auto reply = worker.get();
    EXPECT_TRUE(reply.result() == v1::RESULT_OK || reply.result() == v1::RESULT_NOT_FOUND);
  }
  for (const auto &client : clients) EXPECT_EQ(Matches(client), 1);
}

TEST_F(MatcherTest, RepeatedConcurrentOperationRetainsExactlyOneBatch) {
  std::vector<Client> clients;
  for (int i = 0; i < 4; ++i) clients.push_back(Queue());
  const auto operation = Identifier();
  auto worker = [&] {
    MatcherService replica("", [](auto) { return true; });
    return Final(operation, replica);
  };
  auto first = std::async(std::launch::async, worker), second = std::async(std::launch::async, worker);
  const auto a = first.get(), b = second.get();
  EXPECT_EQ(a.result(), v1::RESULT_OK);
  EXPECT_EQ(a.SerializeAsString(), b.SerializeAsString());
  for (const auto &client : clients) EXPECT_EQ(Matches(client), 1);
  EXPECT_EQ(Match().result(), v1::RESULT_NOT_FOUND);
}

TEST_F(MatcherTest, CancellationAndMatchingHaveOneCommittedWinner) {
  const auto first = Queue(), second = Queue(2);
  auto worker = std::async(std::launch::async, [&] { return Match(); });
  auto cancellation = std::async(std::launch::async, [&] { return Cancel(first); });
  const auto pair = worker.get();
  const auto cancelled = cancellation.get();
  const auto current = Status(first.auth);
  if (cancelled.context().result() == v1::RESULT_OK) {
    EXPECT_EQ(pair.result(), v1::RESULT_NOT_FOUND);
    EXPECT_EQ(current.trade().state(), v1::TRADE_RETURN_READY);
    EXPECT_EQ(current.trade().received_asset_id(), first.offer.offered_asset_id());
    EXPECT_EQ(Status(second.auth).trade().state(), v1::TRADE_QUEUED);
  } else {
    EXPECT_EQ(cancelled.context().result(), v1::RESULT_CONFLICT);
    EXPECT_EQ(pair.result(), v1::RESULT_OK);
    EXPECT_EQ(current.trade().state(), v1::TRADE_MATCHED);
    EXPECT_EQ(current.trade().received_asset_id(), second.offer.offered_asset_id());
    EXPECT_EQ(Status(second.auth).trade().state(), v1::TRADE_MATCHED);
  }
}

TEST_F(MatcherTest, UncoveredDepositsCannotMatchAndCommittedPairWaitsForRecovery) {
  const auto first = Queue(), second = Queue();
  std::atomic<unsigned> checks{0};
  MatcherService pending("", [&](auto) { return ++checks <= 1; });
  const auto operation = Identifier();
  EXPECT_EQ(Match(operation, &pending).result(), v1::RESULT_PROCESSING);
  EXPECT_EQ(Status(first.auth).trade().state(), v1::TRADE_QUEUED);
  checks = 0;
  MatcherService delayed("", [&](auto) { return ++checks <= 3; });
  const auto reply = Match(operation, &delayed);
  EXPECT_EQ(reply.result(), v1::RESULT_PROCESSING);
  EXPECT_TRUE(reply.first_trade_id().empty());
  EXPECT_TRUE(reply.second_trade_id().empty());
  EXPECT_EQ(Status(first.auth).trade().state(), v1::TRADE_MATCHED);
  EXPECT_EQ(Status(second.auth).trade().state(), v1::TRADE_MATCHED);
  const auto recovered = Match(operation);
  EXPECT_EQ(recovered.result(), v1::RESULT_OK);
  EXPECT_EQ(Match(operation).SerializeAsString(), recovered.SerializeAsString());
}

TEST_F(MatcherTest, PairChosenWhileWaitingMatchesOnceThatWaitIsArchived) {
  std::vector<Client> clients;
  for (int index = 0; index < 4; ++index) clients.push_back(Queue());
  // The archive covers exactly what was written by the end of the first attempt.
  std::atomic<bool> recording{true};
  std::atomic<std::uint64_t> seen{0}, archived{0};
  MatcherService waiting("", [&](std::uint64_t position) {
    if (recording) { seen = std::max<std::uint64_t>(seen, position); return false; }
    return position <= archived;
  });
  const auto operation = Identifier();
  EXPECT_EQ(Match(operation, &waiting).result(), v1::RESULT_PROCESSING);
  recording = false;
  archived = seen.load();
  clients.push_back(Queue());  // Later WAL, which the archive does not cover yet.
  const auto matched = [&] {
    unsigned count = 0;
    for (const auto &client : clients) count += Status(client.auth).trade().state() == v1::TRADE_MATCHED;
    return count;
  };
  EXPECT_EQ(matched(), 0u);
  // The retry matches the pairs whose owners were observed during the first wait,
  // and still withholds the outcome until the matches themselves are archived.
  const auto pending = Match(operation, &waiting);
  EXPECT_EQ(pending.result(), v1::RESULT_PROCESSING);
  EXPECT_TRUE(pending.first_trade_id().empty());
  EXPECT_EQ(matched(), 4u);
  EXPECT_EQ(Status(clients.back().auth).trade().state(), v1::TRADE_QUEUED) << "queued after the wait began";
  archived = std::numeric_limits<std::uint64_t>::max();
  const auto reply = Match(operation, &waiting);
  EXPECT_EQ(reply.result(), v1::RESULT_OK);
  EXPECT_EQ(Match(operation, &waiting).SerializeAsString(), reply.SerializeAsString());
  EXPECT_EQ(matched(), 4u);
}

TEST_F(MatcherTest, BatchMemberCancelledDuringTheWaitLeavesTheRestToMatch) {
  std::vector<Client> clients;
  for (int index = 0; index < 4; ++index) clients.push_back(Queue());
  std::atomic<bool> covered{false};
  MatcherService waiting("", [&](std::uint64_t) { return covered.load(); });
  const auto operation = Identifier();
  EXPECT_EQ(Match(operation, &waiting).result(), v1::RESULT_PROCESSING);
  ASSERT_EQ(Cancel(clients[0]).context().result(), v1::RESULT_OK);
  covered = true;
  ASSERT_EQ(Match(operation, &waiting).result(), v1::RESULT_OK);
  EXPECT_EQ(Status(clients[0].auth).trade().state(), v1::TRADE_RETURN_READY);
  int matched = 0, queued = 0;
  for (std::size_t index = 1; index < clients.size(); ++index) {
    const auto state = Status(clients[index].auth).trade().state();
    matched += state == v1::TRADE_MATCHED;
    queued += state == v1::TRADE_QUEUED;
  }
  EXPECT_EQ(matched, 2) << "the other chosen pair still matches";
  EXPECT_EQ(queued, 1) << "the cancelled offer's partner goes back to the queue";
}

TEST_F(MatcherTest, MidTransactionFailureRollsBackBothOwnersAndRedactsDiagnostics) {
  const auto first = Queue(), second = Queue();
  const auto before = Scalar("SELECT count(*) FROM dswt.audit_journal");
  database.Execute("CREATE FUNCTION dswt.fail_match_test() RETURNS trigger LANGUAGE plpgsql AS $$ "
      "BEGIN RAISE EXCEPTION 'PRIVATE_SENTINEL'; END $$; CREATE TRIGGER fail_match_test AFTER INSERT ON dswt.receipts "
      "FOR EACH ROW EXECUTE FUNCTION dswt.fail_match_test()");
  v1::MatchRequest request;
  request.set_operation_id(Identifier());
  v1::MatchReply reply;
  const auto status = matcher.MatchNext(nullptr, &request, &reply);
  database.Execute("DROP TRIGGER fail_match_test ON dswt.receipts; DROP FUNCTION dswt.fail_match_test()");
  EXPECT_EQ(status.error_code(), grpc::StatusCode::UNAVAILABLE);
  EXPECT_EQ(status.error_message().find("PRIVATE_SENTINEL"), std::string::npos);
  EXPECT_EQ(reply.ByteSizeLong(), 0U);
  EXPECT_EQ(Status(first.auth).trade().state(), v1::TRADE_QUEUED);
  EXPECT_EQ(Status(second.auth).trade().state(), v1::TRADE_QUEUED);
  EXPECT_EQ(Scalar("SELECT count(*) FROM dswt.audit_journal"), before);
  EXPECT_EQ(Match(request.operation_id()).result(), v1::RESULT_OK);
}

TEST_F(MatcherTest, SerializationFailureRetriesWithoutDuplicatingThePair) {
  Queue(); Queue();
  database.Execute("CREATE SEQUENCE dswt.match_retry_test; "
      "CREATE FUNCTION dswt.retry_match_test() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
      "IF nextval('dswt.match_retry_test')=1 THEN RAISE EXCEPTION 'retry' USING ERRCODE='40001'; END IF; "
      "RETURN NULL; END $$; CREATE TRIGGER retry_match_test AFTER INSERT ON dswt.receipts "
      "FOR EACH ROW EXECUTE FUNCTION dswt.retry_match_test()");
  const auto operation = Identifier();
  const auto reply = Match(operation);
  database.Execute("DROP TRIGGER retry_match_test ON dswt.receipts; DROP FUNCTION dswt.retry_match_test(); "
      "DROP SEQUENCE dswt.match_retry_test");
  EXPECT_EQ(reply.result(), v1::RESULT_OK);
  EXPECT_EQ(Match(operation).SerializeAsString(), reply.SerializeAsString());
}

int RunWorker(const std::string &operation) {
  MatcherService matcher("", [](auto) { return true; });
  v1::MatchRequest request;
  request.set_operation_id(operation);
  v1::MatchReply reply;
  const auto status = matcher.MatchNext(nullptr, &request, &reply);
  return status.ok() && reply.result() == v1::RESULT_OK && reply.first_trade_id().size() == 16 &&
      reply.second_trade_id().size() == 16 ? 0 : 1;
}

TEST_F(MatcherTest, KilledWorkerBetweenReceiptsCannotCommitAHalfMatch) {
  const auto first = Queue(), second = Queue(2);
  const auto operation = Identifier();
  database.Execute("SELECT pg_advisory_lock(578892145199); "
      "CREATE FUNCTION dswt.pause_match_test() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
      "PERFORM pg_advisory_xact_lock(578892145199); RETURN NULL; END $$; "
      "CREATE TRIGGER pause_match_test AFTER INSERT ON dswt.receipts "
      "FOR EACH ROW EXECUTE FUNCTION dswt.pause_match_test()");
  std::string executable = "/proc/self/exe", mode = "--match", argument = detail::HexBytes(operation);
  char *arguments[] = {executable.data(), mode.data(), argument.data(), nullptr};
  pid_t child = 0;
  const auto spawned = posix_spawn(&child, executable.c_str(), nullptr, nullptr, arguments, environ);
  bool paused = false;
  if (spawned == 0) {
    for (int poll = 0; poll < 300; ++poll) {
      paused = Scalar("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datname=current_database() "
          "AND wait_event='advisory' AND query LIKE 'INSERT INTO dswt.receipts VALUES%')") == "t";
      if (paused) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(kill(child, SIGKILL), 0);
    int status = 0;
    EXPECT_EQ(waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFSIGNALED(status));
  }
  database.Execute("SELECT pg_advisory_unlock(578892145199); DROP TRIGGER pause_match_test ON dswt.receipts; "
      "DROP FUNCTION dswt.pause_match_test()");
  ASSERT_EQ(spawned, 0);
  EXPECT_TRUE(paused);
  EXPECT_EQ(Status(first.auth).trade().state(), v1::TRADE_QUEUED);
  EXPECT_EQ(Status(second.auth).trade().state(), v1::TRADE_QUEUED);
  EXPECT_EQ(Match(operation).result(), v1::RESULT_OK);
}

TEST_F(MatcherTest, KilledWorkerMidBatchCommitsNoPairOfTheBatch) {
  std::vector<Client> clients;
  for (int i = 0; i < 4; ++i) clients.push_back(Queue(i + 1));
  const auto operation = Identifier();
  // Pause at the second pair's first receipt, after the first pair is written.
  database.Execute("SELECT pg_advisory_lock(578892145199); "
      "CREATE FUNCTION dswt.pause_match_test() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
      "PERFORM set_config('dswt.receipts_seen', (coalesce(nullif(current_setting('dswt.receipts_seen', true), ''), '0')::integer + 1)::text, true); "
      "IF current_setting('dswt.receipts_seen')::integer = 3 THEN PERFORM pg_advisory_xact_lock(578892145199); END IF; "
      "RETURN NULL; END $$; "
      "CREATE TRIGGER pause_match_test AFTER INSERT ON dswt.receipts "
      "FOR EACH ROW EXECUTE FUNCTION dswt.pause_match_test()");
  std::string executable = "/proc/self/exe", mode = "--match", argument = detail::HexBytes(operation);
  char *arguments[] = {executable.data(), mode.data(), argument.data(), nullptr};
  pid_t child = 0;
  const auto spawned = posix_spawn(&child, executable.c_str(), nullptr, nullptr, arguments, environ);
  bool paused = false;
  if (spawned == 0) {
    for (int poll = 0; poll < 300; ++poll) {
      paused = Scalar("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datname=current_database() "
          "AND wait_event='advisory' AND query LIKE 'INSERT INTO dswt.receipts VALUES%')") == "t";
      if (paused) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(kill(child, SIGKILL), 0);
    int status = 0;
    EXPECT_EQ(waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFSIGNALED(status));
  }
  database.Execute("SELECT pg_advisory_unlock(578892145199); DROP TRIGGER pause_match_test ON dswt.receipts; "
      "DROP FUNCTION dswt.pause_match_test()");
  ASSERT_EQ(spawned, 0);
  EXPECT_TRUE(paused);
  for (const auto &client : clients) {
    EXPECT_EQ(Status(client.auth).trade().state(), v1::TRADE_QUEUED);
    EXPECT_EQ(Matches(client), 0);
  }
  EXPECT_EQ(Match(operation).result(), v1::RESULT_OK);
  for (const auto &client : clients) EXPECT_EQ(Matches(client), 1);
}

TEST_F(MatcherTest, GrpcAndNewProcessReplayTheCommittedPair) {
  Queue(); Queue();
  const std::string operation(16, '\xD7');
  std::string executable = "/proc/self/exe", mode = "--match", argument = detail::HexBytes(operation);
  char *arguments[] = {executable.data(), mode.data(), argument.data(), nullptr};
  pid_t child = 0;
  ASSERT_EQ(posix_spawn(&child, executable.c_str(), nullptr, nullptr, arguments, environ), 0);
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  const auto prior = Match(operation);
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&matcher);
  auto server = builder.BuildAndStart();
  ASSERT_TRUE(server);
  auto stub = v1::TradeMatcher::NewStub(grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
  v1::MatchRequest request;
  request.set_operation_id(operation);
  v1::MatchReply reply;
  const auto result = stub->MatchNext(&context, request, &reply);
  server->Shutdown();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(reply.SerializeAsString(), prior.SerializeAsString());
}

} // namespace
} // namespace dswt::server

int main(int argc, char **argv) {
  if (argc == 3 && std::string(argv[1]) == "--match")
    std::_Exit(dswt::server::RunWorker(dswt::server::detail::UnhexBytes(argv[2])));
  if (argc == 2 && std::string(argv[1]) == "--verify-restart")
    return dswt::server::RunWorker(std::string(16, '\xD7'));
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
