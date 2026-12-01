#include "dswt/server/gts_store.h"
#include "postgres.h"
#include "dswt/server/legality_client.h"

#include <gtest/gtest.h>

#include <future>

namespace dswt::server {
namespace {
constexpr auto four = GtsGeneration::Four, five = GtsGeneration::Five;
const std::string ok("\1\0", 2), taken("\2\0", 2), listed("\4\0", 2), empty("\5\0", 2);
bool Covered(std::uint64_t pos) { return pos > 0; }

GtsUpload Upload(GtsGeneration gen, unsigned species = 25, unsigned want = 26, unsigned gender = 1,
                 unsigned level = 50, unsigned country = 7, char marker = 'A') {
  GtsUpload u{std::string(gen == four ? 292 : 296, marker), std::string(136, 0),
              gen == four ? kGenIVDestinations : kGenVDestinations};
  u.core[8] = static_cast<char>(species);
  u.core[0x40] = static_cast<char>((gender - 1) << 1);
  u.record[0xec] = static_cast<char>(species);
  u.record[0xed] = 0;
  u.record[0xee] = static_cast<char>(gender);
  u.record[0xef] = static_cast<char>(level);
  u.record[0xf0] = static_cast<char>(want);
  u.record[0xf1] = 0;
  u.record[0xf2] = 3;
  u.record[0xf3] = 0;
  u.record[0xf4] = 0;
  u.record[gen == four ? 0x11e : 0x120] = static_cast<char>(country);
  return u;
}
void Publish(GtsStore &store, GtsProfile owner, const GtsUpload &upload) {
  ASSERT_EQ(store.Post(owner, upload), ok);
  ASSERT_EQ(store.PostFinish(owner), ok);
}
auto Search(GtsStore &store, GtsProfile actor, unsigned species = 25) {
  return store.Search(actor, {static_cast<std::uint16_t>(species), 3, 0, 0}, 0, 7);
}
std::string Scalar(const char *sql) {
  detail::Database db("");
  auto row = db.Execute(sql);
  return PQgetvalue(row.get(), 0, 0);
}

TEST(GtsStore, PostReplayWithdrawalAndGenerationIsolation) {
  GtsStore store("", Covered);
  const GtsProfile owner{100, four}, peer{101, four};
  auto u = Upload(four);
  EXPECT_EQ(store.Result(owner), empty);
  EXPECT_EQ(store.Get(owner), empty);
  EXPECT_EQ(store.Post(owner, u), ok);
  EXPECT_EQ(store.Post(owner, u), ok);
  EXPECT_TRUE(Search(store, peer).empty());

  u.record[0] = 'X';
  EXPECT_EQ(store.Post(owner, u), ok);
  EXPECT_EQ(store.PostFinish(owner), ok);
  EXPECT_EQ(store.PostFinish(owner), ok);
  EXPECT_EQ(store.Result(owner), listed);
  EXPECT_EQ(store.Post({owner.pid, five}, Upload(five)), taken);
  EXPECT_EQ(store.Delete(owner), taken);
  EXPECT_TRUE(Search(store, owner).empty());
  EXPECT_TRUE(Search(store, {peer.pid, five}).empty());
  ASSERT_EQ(Search(store, peer).size(), 1U);
  EXPECT_EQ(Search(store, peer).front(), store.Get(owner));
  EXPECT_EQ(store.Return(owner), ok);
  EXPECT_EQ(store.Return(owner), ok);
  EXPECT_EQ(store.Get(owner), empty);
  // Reposting the very same image still creates a new revision.
  Publish(store, owner, u);
  EXPECT_EQ(store.Exchange(peer, owner.pid, Upload(four, 26, 25)), taken);
  EXPECT_EQ(store.Return(owner), ok);
}

TEST(GtsStore, SimultaneousDistinctPostsShareOneProfileSlot) {
  GtsStore store("", Covered);
  const GtsProfile owner{150, four};
  std::promise<void> start;
  const auto ready = start.get_future().share();
  auto post = [&](unsigned species) {
    ready.wait();
    return store.Post(owner, Upload(four, species));
  };
  auto first = std::async(std::launch::async, post, 31);
  auto second = std::async(std::launch::async, post, 32);
  start.set_value();
  const auto one = first.get(), two = second.get();
  ASSERT_EQ(one, ok);
  ASSERT_EQ(two, ok);
  ASSERT_EQ(store.PostFinish(owner), ok);
  const auto record = store.Get(owner);
  ASSERT_EQ(record.size(), 292U);
  EXPECT_TRUE(record[0xec] == 31 || record[0xec] == 32);
  EXPECT_EQ(Scalar("SELECT count(*) FROM dswt.gts_listings WHERE owner=150"), "1");
}

TEST(GtsStore, SearchBoundsOrderingCountryAndGenderless) {
  GtsStore store("", Covered);
  for (unsigned i = 0; i < 10; ++i)
    Publish(store, {200 + i, five}, Upload(five, 60, 61, i == 8 ? 3 : 1, 10 + i, i == 9 ? 9 : 7));
  const GtsProfile p{300, five};
  auto all = store.Search(p, {60, 3, 0, 0}, 0, 255);
  ASSERT_EQ(all.size(), 7U);
  for (unsigned i = 0; i < all.size(); ++i)
    EXPECT_EQ(all[i][0xef], 19 - i);
  EXPECT_EQ(store.Search(p, {60, 3, 0, 0}, 0, 3).size(), 3U);
  EXPECT_TRUE(store.Search(p, {60, 3, 0, 0}, 0, 0).empty());
  auto genderless = store.Search(p, {60, 2, 18, 18}, 7, 7);
  ASSERT_EQ(genderless.size(), 1U);
  EXPECT_EQ(genderless[0][0xee], 3);
  EXPECT_TRUE(store.Search(p, {60, 2, 10, 17}, 7, 7).empty());
  EXPECT_TRUE(store.Search(p, {60, 3, 19, 0}, 7, 7).empty());
  EXPECT_EQ(store.Search(p, {60, 3, 0, 10}, 0, 7).size(), 1U);
}

TEST(GtsStore, RechecksBothRequestsAndSerializesConcurrentExchanges) {
  GtsStore store("", Covered);
  const GtsProfile owner{401, five}, a{402, five}, b{403, five};
  auto deposit = Upload(five, 69, 70);
  deposit.record[0xf2] = 2;
  deposit.record[0xf3] = 49;
  deposit.record[0xf4] = 51;
  Publish(store, owner, deposit);
  auto target = store.Get(owner);
  auto offered = Upload(five, 70, 69, 2, 50, 7, 'Z');
  EXPECT_EQ(store.Exchange(a, owner.pid, offered), taken);
  ASSERT_EQ(Search(store, a, 69).size(), 1U);
  ASSERT_EQ(Search(store, b, 69).size(), 1U);
  for (const auto &wrong :
       {Upload(five, 70, 68, 2), Upload(five, 71, 69, 2), Upload(five, 70, 69, 1), Upload(five, 70, 69, 2, 52)})
    EXPECT_EQ(store.Exchange(a, owner.pid, wrong), taken);
  std::promise<void> start;
  auto ready = start.get_future().share();
  auto race = [&](GtsProfile p) {
    ready.wait();
    return store.Exchange(p, owner.pid, offered);
  };
  auto first = std::async(std::launch::async, race, a);
  auto second = std::async(std::launch::async, race, b);
  start.set_value();
  auto one = first.get(), two = second.get();
  ASSERT_TRUE((one == target && two == taken) || (two == target && one == taken));
  auto winner = one == target ? a : b;
  EXPECT_EQ(store.Exchange(winner, owner.pid, offered), target);
  EXPECT_EQ(store.Result(owner), listed);
  EXPECT_THROW(store.Get(owner), std::runtime_error);
  EXPECT_TRUE(Search(store, {405, five}, 69).empty());
  EXPECT_EQ(store.Return(owner), taken);
  EXPECT_EQ(store.Delete(owner), taken);
  EXPECT_EQ(store.ExchangeFinish(winner), ok);
  EXPECT_EQ(store.ExchangeFinish(winner), ok);
  auto arrival = store.Result(owner);
  ASSERT_EQ(arrival.size(), 296U);
  EXPECT_EQ(arrival.substr(0, 236), offered.record.substr(0, 236));
  EXPECT_EQ(arrival.substr(0xec, 10), target.substr(0xec, 10));
  EXPECT_EQ(arrival[0x123], 1);
  EXPECT_EQ(arrival.substr(0x10c, 20), offered.record.substr(0x10c, 20));
  EXPECT_EQ(store.Result(owner), arrival);
  EXPECT_EQ(store.Get(owner), arrival);
  EXPECT_TRUE(Search(store, {405, five}, 69).empty());
  EXPECT_EQ(store.Return(owner), taken);
  EXPECT_EQ(store.Delete(owner), ok);
  EXPECT_EQ(store.Delete(owner), ok);
  EXPECT_EQ(store.Result(owner), empty);
  EXPECT_EQ(store.Exchange(winner, owner.pid, offered), target);
}

TEST(GtsStore, ExpiryFreesPublishedAndPendingSlotsButPreservesDeliveries) {
  GtsStore store("", Covered);
  GtsProfile owner{501, four}, peer{502, four};
  auto u = Upload(four, 80, 81);
  Publish(store, owner, u);
  ASSERT_EQ(Search(store, peer, 80).size(), 1U);
  detail::Database db("");
  const char *expire = "UPDATE dswt.gts_listings SET expires_at=now()-interval '1 second' WHERE owner=501";
  db.Execute(expire);
  EXPECT_EQ(store.Exchange(peer, owner.pid, Upload(four, 81, 80)), taken);
  EXPECT_TRUE(Search(store, peer, 80).empty());
  EXPECT_EQ(store.Result(owner), empty);
  EXPECT_EQ(Scalar("SELECT state FROM dswt.gts_listings WHERE owner=501"), "expired");
  db.Execute("UPDATE dswt.gts_listings SET expires_at=now()+interval '1 day' WHERE owner=501");
  EXPECT_EQ(store.Result(owner), empty);
  EXPECT_TRUE(Search(store, peer, 80).empty());
  EXPECT_EQ(store.Post(owner, u), ok);
  db.Execute(expire);
  EXPECT_EQ(store.PostFinish(owner), taken);
  Publish(store, owner, u);
  ASSERT_EQ(Search(store, peer, 80).size(), 1U);
  auto reserved = store.Exchange(peer, owner.pid, Upload(four, 81, 80));
  ASSERT_EQ(reserved.size(), 292U);
  db.Execute(expire);
  EXPECT_EQ(store.Post(owner, Upload(four, 82, 81)), taken);
  EXPECT_EQ(store.ExchangeFinish(peer), ok);
  EXPECT_EQ(store.Result(owner).size(), 292U);
}

TEST(GtsStore, CommittedButUnarchivedOutcomesAndDatabaseFailuresAreRetryable) {
  bool covered = false;
  GtsStore store("", [&](std::uint64_t pos) { return covered && pos; });
  GtsProfile owner{601, four};
  auto u = Upload(four, 90, 91);
  EXPECT_THROW(store.Post(owner, u), std::runtime_error);
  covered = true;
  EXPECT_EQ(store.Post(owner, u), ok);
  covered = false;
  EXPECT_THROW(store.PostFinish(owner), std::runtime_error);
  EXPECT_THROW(store.Result(owner), std::runtime_error);
  covered = true;
  EXPECT_EQ(store.PostFinish(owner), ok);
  EXPECT_EQ(store.Result(owner), listed);
  covered = false;
  EXPECT_THROW(store.Return(owner), std::runtime_error);
  EXPECT_THROW(store.Result(owner), std::runtime_error);
  covered = true;
  EXPECT_EQ(store.Return(owner), ok);
  GtsStore offline("host=/no/such/socket", Covered);
  EXPECT_THROW(offline.Get(owner), std::runtime_error);
  EXPECT_THROW(offline.Result(owner), std::runtime_error);
}

TEST(GtsStore, LostRepliesAtEachExchangeCheckpointReplayTheDurableBytes) {
  bool archived = true;
  std::uint64_t position = 0;
  GtsStore store("", [&](std::uint64_t lsn) {
    position = lsn;
    return archived;
  });
  const GtsProfile owner{710, five}, peer{711, five};
  Publish(store, owner, Upload(five, 99, 100));
  const auto original = store.Get(owner);
  const auto offer = Upload(five, 100, 99);
  archived = false;
  EXPECT_THROW(Search(store, peer, 99), std::runtime_error);
  const auto search_lsn = position;
  archived = true;
  ASSERT_EQ(Search(store, peer, 99), std::vector<std::string>{original});
  EXPECT_EQ(position, search_lsn);
  archived = false;
  EXPECT_THROW(store.Exchange(peer, owner.pid, offer), std::runtime_error);
  const auto reserved_lsn = position;
  archived = true;
  const auto reserved = store.Exchange(peer, owner.pid, offer);
  EXPECT_EQ(reserved, original);
  EXPECT_EQ(position, reserved_lsn);
  archived = false;
  EXPECT_THROW(store.ExchangeFinish(peer), std::runtime_error);
  EXPECT_THROW(store.Result(owner), std::runtime_error);
  archived = true;
  EXPECT_EQ(store.ExchangeFinish(peer), ok);
  ASSERT_EQ(store.Result(owner).size(), 296U);
  archived = false;
  EXPECT_THROW(store.Delete(owner), std::runtime_error);
  EXPECT_THROW(store.Get(owner), std::runtime_error);
  archived = true;
  EXPECT_EQ(store.Delete(owner), ok);
  EXPECT_EQ(store.Result(owner), empty);
}

TEST(GtsStore, FinishAfterLostReplyDeliversOnlyTheReplacement) {
  bool archived = true;
  GtsStore store("", [&](std::uint64_t pos) { return archived && pos; });
  const GtsProfile first{810, four}, other{811, four}, peer{812, four};
  Publish(store, first, Upload(four, 120, 121));
  Publish(store, other, Upload(four, 120, 121));
  const auto original = store.Get(first);
  ASSERT_EQ(Search(store, peer, 120).size(), 2U);
  const auto offer = Upload(four, 121, 120, 1, 50, 7, 'Z');
  archived = false;
  EXPECT_THROW(store.Exchange(peer, first.pid, offer), std::runtime_error);
  archived = true;
  const auto replacement = store.Get(other);
  ASSERT_EQ(store.Exchange(peer, other.pid, offer), replacement);
  EXPECT_EQ(store.Exchange(peer, other.pid, offer), replacement);
  EXPECT_EQ(store.Return(other), taken);
  EXPECT_EQ(store.ExchangeFinish({peer.pid, five}), taken);
  ASSERT_EQ(store.ExchangeFinish(peer), ok);
  EXPECT_EQ(store.Get(other).substr(0, 236), offer.record.substr(0, 236));
  EXPECT_EQ(store.Get(first), original);
  EXPECT_EQ(store.Return(first), ok);
}

TEST(GtsStore, ReleasedReservationWithoutReplacementCannotFinish) {
  std::uint64_t position = 0;
  GtsStore store("", [&](std::uint64_t lsn) {
    position = lsn;
    return Covered(lsn);
  });
  const GtsProfile owner{850, four}, peer{851, four};
  ASSERT_EQ(store.ExchangeFinish(peer), taken);
  const auto before_reservation = position;
  Publish(store, owner, Upload(four, 154, 155));
  const auto original = store.Get(owner);
  ASSERT_EQ(Search(store, peer, 154), std::vector<std::string>{original});
  ASSERT_EQ(store.Exchange(peer, owner.pid, Upload(four, 155, 154)), original);
  // Switching offers releases the first reservation even if the new offer is refused.
  ASSERT_EQ(store.Exchange(peer, owner.pid, Upload(four, 156, 154)), taken);
  EXPECT_EQ(store.ExchangeFinish(peer), taken);
  EXPECT_GT(position, before_reservation);
  EXPECT_EQ(store.Get(owner), original);
  EXPECT_EQ(store.Return(owner), ok);
}

TEST(GtsStore, TimeoutReleasesOnSearchGetReturnAndLateFinish) {
  GtsStore store("", Covered);
  const GtsProfile peer{820, four};
  const auto offer = Upload(four, 131, 130);
  enum class Observe { Search, Get, Finish, Return, ExpiredResult };
  std::uint32_t next_owner = 821;
  for (auto first : {Observe::Search, Observe::Get, Observe::Finish, Observe::Return, Observe::ExpiredResult}) {
    GtsProfile owner{next_owner++, four};
    Publish(store, owner, Upload(four, 130, 131));
    const auto original = store.Get(owner);
    ASSERT_EQ(Search(store, peer, 130).size(), 1U);
    auto reservation = store.Exchange(peer, owner.pid, offer);
    ASSERT_EQ(reservation, original);
    detail::Database db("");
    db.Execute("UPDATE dswt.gts_exchanges SET reserved_until=now()-interval '1 second' WHERE searcher=820");
    switch (first) {
    case Observe::Search:
      EXPECT_EQ(Search(store, peer, 130), std::vector<std::string>{original});
      break;
    case Observe::Get:
      EXPECT_EQ(store.Get(owner), original);
      break;
    case Observe::Finish:
      EXPECT_EQ(store.ExchangeFinish(peer), taken);
      break;
    case Observe::ExpiredResult:
      db.Parameters("UPDATE dswt.gts_listings SET expires_at=now()-interval '1 second' WHERE owner=$1",
                    {std::to_string(owner.pid)});
      EXPECT_EQ(store.Result(owner), empty);
      break;
    case Observe::Return:
      break;
    }
    if (first != Observe::ExpiredResult) {
      EXPECT_EQ(store.Return(owner), ok);
    }
    EXPECT_EQ(store.ExchangeFinish(peer), taken);
    EXPECT_EQ(Scalar("SELECT count(*) FROM dswt.gts_exchanges WHERE searcher=820"), "0");
  }
}

TEST(GtsStore, DifferentPendingDepositReplacesOnlyTheUnpublishedRevision) {
  GtsStore store("", Covered);
  const GtsProfile owner{830, five}, peer{831, five};
  auto first = Upload(five, 140, 141), second = Upload(five, 142, 141);
  ASSERT_EQ(store.Post(owner, first), ok);
  const char *revision = "SELECT revision FROM dswt.gts_listings WHERE owner=830";
  auto before = Scalar(revision);
  EXPECT_EQ(store.Post(owner, first), ok);
  EXPECT_EQ(Scalar(revision), before);
  EXPECT_EQ(store.Result(owner), empty);
  ASSERT_EQ(store.Post(owner, second), ok);
  EXPECT_NE(Scalar(revision), before);
  EXPECT_TRUE(Search(store, peer, 142).empty());
  ASSERT_EQ(store.PostFinish(owner), ok);
  EXPECT_EQ(store.Post(owner, first), taken);
  ASSERT_TRUE(Search(store, peer, 140).empty());
  ASSERT_EQ(Search(store, peer, 142).size(), 1U);
}

TEST(GtsStore, GenFourGenderlessMatchesBothGendersAndCountryExcludesOtherTrainer) {
  GtsStore store("", Covered);
  const GtsProfile owner{840, four}, peer{841, four};
  Publish(store, owner, Upload(four, 150, 151, 3, 50, 7));
  Publish(store, {842, four}, Upload(four, 150, 151, 3, 50, 8));
  const auto local = store.Get(owner);
  for (std::uint8_t gender : {1, 2}) {
    EXPECT_EQ(store.Search(peer, {150, gender, 0, 0}, 0, 7).size(), 2U);
    EXPECT_EQ(store.Search(peer, {150, gender, 0, 0}, 7, 7), std::vector<std::string>{local});
  }
}
TEST(GtsRestart, Reserve) {
  GtsStore store("", Covered);
  GtsProfile owner{950, four}, peer{951, four};
  Publish(store, owner, Upload(four, 95, 96));
  auto hits = Search(store, peer, 95);
  ASSERT_EQ(hits.size(), 1U);
  EXPECT_EQ(store.Exchange(peer, owner.pid, Upload(four, 96, 95, 1, 50, 7, 'R')), hits.front());
}
TEST(GtsRestart, FinishAndReplay) {
  GtsStore store("", Covered);
  GtsProfile owner{950, four}, peer{951, four};
  ASSERT_EQ(store.ExchangeFinish(peer), ok);
  EXPECT_EQ(store.ExchangeFinish(peer), ok);
  const auto arrived = store.Get(owner);
  ASSERT_EQ(arrived.size(), 292U);
  EXPECT_EQ(arrived.substr(0, 236), std::string(236, 'R'));
  EXPECT_EQ(arrived[0x121], 1);
  EXPECT_EQ(store.Delete(owner), ok);
}
} // namespace
} // namespace dswt::server
