#include "dswt/server/gts_store.h"

#include "admission.h"
#include "gts_record.h"
#include "game_variant.h"
#include "dswt/server/telemetry.h"
#include "postgres.h"
#include "recovery_gate.h"
#include "trade_encoding.h"

#include <algorithm>
#include <ctime>
#include <utility>

namespace dswt::server {
namespace {
using detail::Database;
using detail::HexBytes;
using detail::Result;
using detail::Transaction;
using detail::UnhexBytes;
using std::to_string;

constexpr char kDepositLifetime[] = "7 days";
constexpr char kReservationLifetime[] = "5 minutes";

std::string Gen(GtsProfile p) { return to_string(static_cast<int>(p.generation)); }

struct Listing {
  std::string state, revision, hash, record;
  bool same_generation = true;
  std::uint64_t version = 0;
  unsigned destinations = 0;
};

Listing ReadLocked(Database &db, std::uint32_t pid, GtsGeneration gen) {
  const auto rows =
      db.Parameters("SELECT state,revision,encode(post_hash,'hex'),encode(party||padding||metadata,'hex'),"
                    "version,generation,coalesce((SELECT destinations FROM dswt.gts_listing_destinations d "
                    "WHERE d.owner=l.owner AND d.revision=l.revision),0) "
                    "FROM dswt.gts_listings l WHERE owner=$1 FOR UPDATE",
                    {to_string(pid)});
  if (!PQntuples(rows.get()))
    return {};
  enum Column { State, Revision, Hash, Record, Version, Generation, Destinations };
  const auto value = [&](int col) { return PQgetvalue(rows.get(), 0, col); };
  Listing listing{value(State),
                  value(Revision),
                  value(Hash),
                  UnhexBytes(value(Record)),
                  std::stoi(value(Generation)) == static_cast<int>(gen),
                  detail::Unsigned(value(Version)), static_cast<unsigned>(std::stoul(value(Destinations)))};
  return listing;
}

std::string UploadHash(const GtsUpload &u) { return HexBytes(detail::HashBytes(u.record + u.core)); }

void CheckScreened(GtsGeneration gen, const GtsUpload &u) {
  gts::Check(gen, u);
  const auto allowed = gen == GtsGeneration::Four ? kGenIVDestinations : kGenVDestinations;
  const auto sender = gts::Destination(gen, gts::GameVersion(gen, u.record));
  if ((u.destinations & ~allowed) || (u.destinations & sender) != sender)
    throw std::invalid_argument("invalid GTS screening destinations");
}

void SaveDestinations(Database &db, GtsProfile p, const Result &row, unsigned destinations) {
  db.Parameters("INSERT INTO dswt.gts_listing_destinations(owner,revision,destinations) VALUES ($1,$2,$3) "
                "ON CONFLICT(owner) DO UPDATE SET revision=excluded.revision,destinations=excluded.destinations",
                {to_string(p.pid), PQgetvalue(row.get(), 0, 1), to_string(destinations)});
}

struct Visibility {
  std::string key;
  std::uint64_t version;
};
Visibility ListingVersion(std::uint32_t pid, std::uint64_t version) {
  return {"listing/" + to_string(pid), version};
}
Visibility ExchangeVersion(std::uint32_t pid, std::uint64_t version) {
  return {"exchange/" + to_string(pid), version};
}

// All operations by one profile serialize even before its first row exists.
// Switching targets takes both listing locks in owner order before releasing either.
class Request {
public:
  Request(const std::string &info, detail::RecoveryGate &gate, detail::Quota &admission, GtsProfile actor)
      : permit_(Permit(admission, actor)), db(info), tx(db), gate_(gate) {
    constexpr std::int64_t kProfileLockBase = 0x4754530000000000LL;
    db.Parameters("SELECT pg_advisory_xact_lock($1::bigint)", {to_string(kProfileLockBase + actor.pid)});
  }
  void Refresh(const std::string &owner, const std::string &cancel_attempt = "0") {
    auto row = db.Parameters("SELECT dswt.refresh_gts_listing($1,$2)", {owner, cancel_attempt});
    if (!PQgetisnull(row.get(), 0, 0))
      changes_.push_back({"listing/" + owner, detail::Unsigned(PQgetvalue(row.get(), 0, 0))});
  }
  Listing Load(std::uint32_t owner, GtsGeneration gen) {
    Refresh(to_string(owner));
    return ReadLocked(db, owner, gen);
  }
  void Commit(const Visibility &seen, bool published = false) {
    tx.Commit();
    if (published) Telemetry::Global().GtsDepositPublished();
    for (const auto &change : changes_)
      if (!gate_.Covers(db, change.key, change.version))
        throw std::runtime_error("GTS recovery barrier pending");
    if (!gate_.Covers(db, seen.key, seen.version))
      throw std::runtime_error("GTS recovery barrier pending");
  }
  std::string Reply(gts::Status status, Visibility seen) {
    Commit(seen);
    return gts::Reply(status);
  }

private:
  static std::unique_ptr<detail::Quota::Permit> Permit(detail::Quota &quota, GtsProfile actor) {
    auto permit = quota.Acquire(to_string(actor.pid));
    if (!permit)
      throw std::runtime_error("GTS store busy");
    return permit;
  }
  std::unique_ptr<detail::Quota::Permit> permit_;

public:
  Database db;

private:
  Transaction tx;
  detail::RecoveryGate &gate_;
  std::vector<Visibility> changes_;
};

std::uint64_t Version(const Result &row) {
  if (PQntuples(row.get()) != 1)
    throw std::runtime_error("GTS transition unavailable");
  return detail::Unsigned(PQgetvalue(row.get(), 0, 0));
}

std::string SetState(Request &r, GtsProfile owner, const char *state) {
  auto row =
      r.db.Parameters("UPDATE dswt.gts_listings SET state=$2,version=nextval('dswt.gts_version'),"
                      "expires_at=CASE WHEN $2='listed' THEN clock_timestamp()+$3::interval ELSE expires_at END "
                      "WHERE owner=$1 RETURNING version",
                      {to_string(owner.pid), state, kDepositLifetime});
  r.Commit(ListingVersion(owner.pid, Version(row)), std::string_view(state) == "listed");
  return gts::Reply(gts::Success);
}

enum class OwnerAction { Result, Get, Delete, Return, Publish };
} // namespace

struct GtsStore::Impl {
  std::string info;
  detail::RecoveryGate gate;
  static constexpr unsigned kTotalRequests = 16, kRequestsPerProfile = 2;
  static constexpr unsigned kProfileBurst = 64, kProfileRequestsPerSecond = 16;
  static constexpr detail::Quota::Limits kLimits{kTotalRequests, kRequestsPerProfile, kProfileBurst,
                                                 kProfileRequestsPerSecond};
  detail::Quota admission{kLimits};

  std::string Owner(GtsProfile p, OwnerAction action, std::time_t expires = std::numeric_limits<std::time_t>::max()) {
    gts::Check(p);
    Request r(info, gate, admission, p);
    const auto listing = r.Load(p.pid, p.generation);
    const auto seen = ListingVersion(p.pid, listing.version);
    if (!listing.same_generation) {
      const bool read = action == OwnerAction::Result || action == OwnerAction::Get;
      return r.Reply(read ? gts::Empty : gts::Unavailable, seen);
    }
    if (action == OwnerAction::Publish) {
      if (std::time(nullptr) > expires) throw std::invalid_argument("expired GTS finish");
      if (listing.state == "pending")
        return SetState(r, p, "listed");
      return r.Reply(listing.state == "listed" || listing.state == "reserved" || listing.state == "traded"
                         ? gts::Success
                         : gts::Unavailable,
                     seen);
    }
    if (action == OwnerAction::Return || action == OwnerAction::Delete) {
      const bool withdraw = action == OwnerAction::Return;
      const auto terminal = withdraw ? "returned" : "collected";
      if (listing.state == (withdraw ? "listed" : "traded"))
        return SetState(r, p, terminal);
      return r.Reply(listing.state == terminal ? gts::Success : gts::Unavailable, seen);
    }
    if (listing.state == "reserved") {
      if (action == OwnerAction::Result)
        return r.Reply(gts::Listed, seen);
      // A Gen IV cartridge installs the get reply before its return checkpoint.
      throw std::runtime_error("GTS exchange pending");
    }
    if (listing.state == "traded" || (listing.state == "listed" && action == OwnerAction::Get)) {
      r.Commit(seen);
      return listing.record;
    }
    // Empty and expired listings let a cartridge restore its cached outgoing party.
    // Status 3 would discard it, and can hang a cartridge with no local deposit.
    return r.Reply(listing.state == "listed" ? gts::Listed : gts::Empty, seen);
  }

  Impl(std::string connection, RecoveryBarrier barrier, std::chrono::milliseconds wait)
      : info(std::move(connection)), gate(std::move(barrier), wait) {}
};

GtsStore::GtsStore(std::string info, RecoveryBarrier barrier, std::chrono::milliseconds wait)
    : impl_(std::make_unique<Impl>(std::move(info), std::move(barrier), wait)) {}
GtsStore::~GtsStore() = default;

void GtsStore::SetProfile(GtsProfile p, const std::string &profile) {
  gts::Check(p);
  if (profile.size() != gts::kProfileSize) throw std::invalid_argument("invalid GTS profile length");
  Request r(impl_->info, impl_->gate, impl_->admission, p);
  const auto pid = to_string(p.pid);
  r.db.Parameters("INSERT INTO dswt.gts_profiles AS current(owner,profile) VALUES ($1,decode($2,'hex')) "
                  "ON CONFLICT(owner) DO UPDATE SET profile=excluded.profile,version=excluded.version "
                  "WHERE current.profile <> excluded.profile", {pid, HexBytes(profile)});
  auto row = r.db.Parameters("SELECT version FROM dswt.gts_profiles WHERE owner=$1", {pid});
  r.Commit({"profile/" + pid, Version(row)});
}

std::string GtsStore::Post(GtsProfile p, const GtsUpload &u) {
  gts::Check(p);
  CheckScreened(p.generation, u);
  Request r(impl_->info, impl_->gate, impl_->admission, p);
  const auto old = r.Load(p.pid, p.generation);
  const auto hash = UploadHash(u);
  // A retry can screen a deposit staged by a caller predating stored eligibility.
  if (old.same_generation && old.hash == hash && !old.destinations &&
      (old.state == "pending" || old.state == "listed")) {
    auto row = r.db.Parameters("UPDATE dswt.gts_listings SET version=nextval('dswt.gts_version') "
                               "WHERE owner=$1 RETURNING version,revision", {to_string(p.pid)});
    SaveDestinations(r.db, p, row, u.destinations);
    return r.Reply(gts::Success, ListingVersion(p.pid, Version(row)));
  }
  if (old.same_generation && old.hash == hash && old.state == "pending")
    return r.Reply(gts::Success, ListingVersion(p.pid, old.version));
  if (old.state != "pending" && !old.state.empty() && old.state != "expired" && old.state != "returned" &&
      old.state != "collected")
    return r.Reply(old.same_generation && old.hash == hash ? gts::Success : gts::Unavailable,
                   ListingVersion(p.pid, old.version));
  const auto record = gts::Deposit(p, u.record, std::time(nullptr));
  const auto party = gts::PartySize(p.generation);
  auto row = r.db.Parameters(
      "INSERT INTO dswt.gts_listings(owner,generation,state,expires_at,post_hash,core,party,padding,metadata) "
      "VALUES ($1,$2,'pending',clock_timestamp()+$8::interval,decode($3,'hex'),decode($4,'hex'),"
      "decode($5,'hex'),decode($6,'hex'),decode($7,'hex')) ON CONFLICT(owner) DO UPDATE SET "
      "revision=excluded.revision,version=excluded.version,generation=excluded.generation,state=excluded.state,"
      "posted_at=excluded.posted_at,expires_at=excluded.expires_at,post_hash=excluded.post_hash,core=excluded."
      "core,"
      "party=excluded.party,padding=excluded.padding,metadata=excluded.metadata RETURNING version,revision",
      {to_string(p.pid), Gen(p), hash, HexBytes(u.core), HexBytes(record.substr(0, party)),
       HexBytes(record.substr(party, gts::kPartySlot - party)), HexBytes(record.substr(gts::kPartySlot)),
       kDepositLifetime});
  SaveDestinations(r.db, p, row, u.destinations);
  return r.Reply(gts::Success, ListingVersion(p.pid, Version(row)));
}

std::vector<std::string> GtsStore::Search(GtsProfile p, GtsCriteria c, std::uint8_t country, std::uint8_t count) {
  gts::Check(p);
  gts::Check(p.generation, c);
  Request r(impl_->info, impl_->gate, impl_->admission, p);
  auto profile = r.db.Parameters("SELECT get_byte(profile,0) FROM dswt.gts_profiles WHERE owner=$1", {to_string(p.pid)});
  // D/P skip setProfile at entry; other families supply their version there.
  const auto fallback = p.generation == GtsGeneration::Four ? detail::Diamond : 0U;
  const auto game = PQntuples(profile.get()) ? std::stoul(PQgetvalue(profile.get(), 0, 0)) : fallback;
  const auto destination = gts::Destination(p.generation, game);
  auto rows = r.db.Parameters(R"sql(
    WITH hits AS MATERIALIZED (
        SELECT l.owner, l.revision, l.posted_at, e.attempt, l.party || l.padding || l.metadata AS record
        FROM dswt.gts_listings l LEFT JOIN dswt.gts_exchanges e ON e.revision=l.revision AND NOT e.finished
        JOIN dswt.gts_listing_destinations d ON d.owner=l.owner AND d.revision=l.revision
        WHERE l.generation=$2 AND l.owner<>$1 AND (d.destinations & $10::int)=$10
          AND (l.state='listed' OR (l.state='reserved' AND e.reserved_until <= statement_timestamp()))
          AND expires_at > clock_timestamp() AND species=$3 AND ($4::int=$9::int OR gender IN ($4,$9))
          AND level >= $5 AND ($6=0 OR level <= $6) AND ($7=0 OR country=$7)
        ORDER BY l.posted_at DESC, l.revision DESC LIMIT $8
    ), saved AS (
        INSERT INTO dswt.gts_searches AS s (requester,generation,targets,revisions)
        SELECT $1,$2,ARRAY(SELECT owner FROM hits ORDER BY owner),ARRAY(SELECT revision FROM hits ORDER BY owner)
        ON CONFLICT (requester,generation) DO UPDATE SET targets=excluded.targets,
            revisions=excluded.revisions, version=excluded.version
        WHERE (s.targets,s.revisions) IS DISTINCT FROM (excluded.targets,excluded.revisions)
    )
    SELECT encode(record,'hex'),owner,attempt FROM hits ORDER BY posted_at DESC,revision DESC
    )sql",
                              {to_string(p.pid), Gen(p), to_string(c.species), to_string(c.gender),
                               to_string(c.minimum), to_string(c.maximum), to_string(country),
                               to_string(std::min<unsigned>(count, gts::kMaxResults)), to_string(gts::kEither),
                               to_string(destination)});
  std::vector<std::string> records;
  std::vector<std::pair<std::uint32_t, std::string>> elapsed;
  for (int i = 0; i < PQntuples(rows.get()); ++i) {
    records.push_back(UnhexBytes(PQgetvalue(rows.get(), i, 0)));
    if (!PQgetisnull(rows.get(), i, 2))
      elapsed.emplace_back(std::stoul(PQgetvalue(rows.get(), i, 1)), PQgetvalue(rows.get(), i, 2));
  }
  std::sort(elapsed.begin(), elapsed.end());
  for (const auto &[owner, attempt] : elapsed)
    r.Refresh(to_string(owner), attempt);
  const auto snapshot = r.db.Parameters(
      "SELECT version FROM dswt.gts_searches WHERE requester=$1 AND generation=$2", {to_string(p.pid), Gen(p)});
  r.Commit({"search/" + Gen(p) + "/" + to_string(p.pid), Version(snapshot)});
  return records;
}

std::string GtsStore::Exchange(GtsProfile p, std::uint32_t target, const GtsUpload &u) {
  gts::Check(p);
  gts::Check({target, p.generation});
  CheckScreened(p.generation, u);
  Request r(impl_->info, impl_->gate, impl_->admission, p);
  const auto pid = to_string(p.pid), dest = to_string(target), hash = UploadHash(u);
  auto hit = r.db.Parameters("SELECT revisions[array_position(targets,$3::bigint)] FROM dswt.gts_searches WHERE "
                             "requester=$1 AND generation=$2",
                             {pid, Gen(p), dest});
  const std::string revision = PQntuples(hit.get()) ? PQgetvalue(hit.get(), 0, 0) : "";
  auto pending =
      r.db.Parameters("SELECT target,CASE WHEN target=$2 AND generation=$3 AND request_hash=decode($4,'hex') "
                      "THEN 0 ELSE attempt END FROM dswt.gts_exchanges WHERE searcher=$1 AND NOT finished",
                      {pid, dest, Gen(p), hash});
  if (PQntuples(pending.get())) {
    const std::string previous = PQgetvalue(pending.get(), 0, 0);
    r.db.Parameters("SELECT owner FROM dswt.gts_listings WHERE owner IN ($1,$2) ORDER BY owner FOR UPDATE",
                    {previous, dest});
    r.Refresh(previous, PQgetvalue(pending.get(), 0, 1));
  }
  auto prior = r.db.Parameters(
      "SELECT encode(reply,'hex'),version FROM dswt.gts_exchanges WHERE searcher=$1 AND target=$2 "
      "AND generation=$3 AND request_hash=decode($4,'hex') AND (NOT finished OR $5='' OR revision::text=$5)",
      {pid, dest, Gen(p), hash, revision});
  if (PQntuples(prior.get())) {
    r.Commit(ExchangeVersion(p.pid, detail::Unsigned(PQgetvalue(prior.get(), 0, 1))));
    return UnhexBytes(PQgetvalue(prior.get(), 0, 0));
  }
  const auto listing = r.Load(target, p.generation);
  if (p.pid == target || !listing.same_generation || listing.state != "listed" || revision != listing.revision ||
      !gts::Accepts(listing.record, u.record) || !gts::Accepts(u.record, listing.record))
    return r.Reply(gts::Unavailable, ListingVersion(target, listing.version));
  const auto sender = gts::Destination(p.generation, gts::GameVersion(p.generation, u.record));
  const auto receiver = gts::Destination(p.generation, gts::GameVersion(p.generation, listing.record));
  if ((listing.destinations & sender) != sender || (u.destinations & receiver) != receiver)
    return r.Reply(gts::CannotBeOffered, ListingVersion(target, listing.version));
  const auto arrival = gts::Arrival(p, u.record, listing.record, std::time(nullptr));
  r.db.Parameters(
      "UPDATE dswt.gts_listings SET state='reserved',version=nextval('dswt.gts_version') WHERE owner=$1", {dest});
  auto row = r.db.Parameters(
      "INSERT INTO "
      "dswt.gts_exchanges(searcher,generation,target,revision,request_hash,reply,arrival,core,reserved_until) "
      "VALUES "
      "($1,$2,$3,$4,decode($5,'hex'),decode($6,'hex'),decode($7,'hex'),decode($8,'hex'),clock_timestamp()+$9::"
      "interval) "
      "ON CONFLICT(searcher) DO UPDATE SET "
      "generation=excluded.generation,target=excluded.target,revision=excluded.revision,"
      "version=excluded.version,attempt=excluded.attempt,reserved_until=excluded.reserved_until,finished=false,"
      "request_hash=excluded.request_hash,reply=excluded.reply,"
      "arrival=excluded.arrival,core=excluded.core RETURNING version",
      {pid, Gen(p), dest, revision, hash, HexBytes(listing.record), HexBytes(arrival), HexBytes(u.core),
       kReservationLifetime});
  r.Commit(ExchangeVersion(p.pid, Version(row)));
  return listing.record;
}

std::string GtsStore::ExchangeFinish(GtsProfile p, std::time_t expires) {
  gts::Check(p);
  Request r(impl_->info, impl_->gate, impl_->admission, p);
  if (std::time(nullptr) > expires) throw std::invalid_argument("expired GTS finish");
  const auto pid = to_string(p.pid);
  auto old = r.db.Parameters("SELECT finished,version,target FROM dswt.gts_exchanges "
                             "WHERE searcher=$1 AND generation=$2",
                             {pid, Gen(p)});
  const auto unavailable = [&] {
    // A released receipt has no row version. A later release must pass its own WAL barrier.
    const auto watermark = Version(r.db.Execute("SELECT last_value FROM dswt.gts_version"));
    return r.Reply(gts::Unavailable, {"released/" + pid + "/" + Gen(p), watermark});
  };
  if (!PQntuples(old.get()))
    return unavailable();
  if (*PQgetvalue(old.get(), 0, 0) == 't')
    return r.Reply(gts::Success, ExchangeVersion(p.pid, detail::Unsigned(PQgetvalue(old.get(), 0, 1))));
  r.Refresh(PQgetvalue(old.get(), 0, 2));
  if (std::time(nullptr) > expires) throw std::invalid_argument("expired GTS finish");
  auto updated = r.db.Parameters(
      "UPDATE dswt.gts_listings l SET state='traded',version=nextval('dswt.gts_version'),core=e.core,"
      "party=substr(e.arrival,1,$2),padding=substr(e.arrival,$2+1,$3-$2),metadata=substr(e.arrival,$3+1) "
      "FROM dswt.gts_exchanges e WHERE e.searcher=$1 AND l.owner=e.target AND l.revision=e.revision "
      "AND NOT e.finished AND l.state='reserved' RETURNING l.version",
      {pid, to_string(gts::PartySize(p.generation)), to_string(gts::kPartySlot)});
  if (!PQntuples(updated.get()))
    return unavailable();
  auto row = r.db.Parameters("UPDATE dswt.gts_exchanges SET finished=true,version=nextval('dswt.gts_version') "
                             "WHERE searcher=$1 RETURNING version",
                             {pid});
  return r.Reply(gts::Success, ExchangeVersion(p.pid, Version(row)));
}

std::string GtsStore::PostFinish(GtsProfile p, std::time_t expires) { return impl_->Owner(p, OwnerAction::Publish, expires); }
std::string GtsStore::Result(GtsProfile p) { return impl_->Owner(p, OwnerAction::Result); }
std::string GtsStore::Get(GtsProfile p) { return impl_->Owner(p, OwnerAction::Get); }
std::string GtsStore::Delete(GtsProfile p) { return impl_->Owner(p, OwnerAction::Delete); }
std::string GtsStore::Return(GtsProfile p) { return impl_->Owner(p, OwnerAction::Return); }
} // namespace dswt::server
