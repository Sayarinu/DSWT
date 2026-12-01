#include "store.h"
#include "../postgres.h"

#include <algorithm>

namespace dswt::server::wfc {
namespace {
constexpr unsigned kSignatureBytes = 16;
constexpr int kSearchPage = 16;
} // namespace
Roster Store::GetRoster(const std::string &profile) const {
  detail::Database db(database_);
  auto rows = db.Parameters("SELECT requester,recipient,reason,signature,authorised,notice_pending "
                            "FROM dswt.wfc_buddies WHERE requester=$1 OR recipient=$1 ORDER BY requester,recipient",
                            {profile});
  Roster result;
  for (int i = 0; i < PQntuples(rows.get()); ++i) {
    auto field = [&](const char *name) { return PQgetvalue(rows.get(), i, PQfnumber(rows.get(), name)); };
    const bool incoming = profile == field("recipient");
    std::string peer = incoming ? field("requester") : field("recipient");
    const bool authorised = *field("authorised") == 't';
    if (authorised) result.buddies.insert(peer);
    if ((incoming && !authorised) || (!incoming && *field("notice_pending") == 't'))
      result.notices.push_back({peer, field("signature"), field("reason"), authorised});
  }
  return result;
}

std::optional<BuddyNotice> Store::Request(const std::string &from, const std::string &to,
                                          const std::string &reason) const {
  detail::Database db(database_);
  detail::Transaction tx(db);
  // Reserve both roster slots in PID order, including when both consoles request at once.
  auto pair = db.Parameters("SELECT left(gsbrcd,4) FROM dswt.wfc_profiles WHERE profileid IN ($1,$2) "
                            "ORDER BY profileid FOR UPDATE",
                            {from, to});
  if (PQntuples(pair.get()) != 2 || std::string_view(PQgetvalue(pair.get(), 0, 0)) != PQgetvalue(pair.get(), 1, 0))
    throw Rejected(Failure::Buddy);
  auto existing = db.Parameters("SELECT 1 FROM dswt.wfc_buddies WHERE requester=$1 AND recipient=$2", {from, to});
  if (PQntuples(existing.get())) return {};
  for (const auto &profile : {from, to}) {
    const auto &peer = profile == from ? to : from;
    auto limit = db.Parameters("SELECT count(DISTINCT CASE WHEN requester=$1 THEN recipient ELSE requester END) FILTER "
                               "(WHERE requester<>$2 AND recipient<>$2) >= $3::integer, "
                               "count(*) FILTER (WHERE recipient=$1 AND NOT authorised) >= $4::integer "
                               "FROM dswt.wfc_buddies WHERE requester=$1 OR recipient=$1",
                               {profile, peer, std::to_string(kMaxBuddies), std::to_string(kMaxPendingRequests)});
    if (*PQgetvalue(limit.get(), 0, 0) == 't' || (profile == to && *PQgetvalue(limit.get(), 0, 1) == 't'))
      throw Rejected(Failure::Capacity);
  }
  BuddyNotice notice{from, RandomHex(kSignatureBytes), reason, false};
  db.Parameters("INSERT INTO dswt.wfc_buddies (requester,recipient,reason,signature) VALUES ($1,$2,$3,$4)",
                {from, to, reason, notice.signature});
  tx.Commit();
  return notice;
}

bool Store::Authorise(const std::string &from, const std::string &to, const std::string &signature) const {
  detail::Database db(database_);
  auto row = db.Parameters("UPDATE dswt.wfc_buddies SET authorised=true,notice_pending=true "
                           "WHERE requester=$1 AND recipient=$2 AND signature=$3 AND NOT authorised RETURNING 1",
                           {from, to, signature});
  return PQntuples(row.get()) != 0;
}

void Store::Delivered(const std::string &requester, const BuddyNotice &notice) const {
  detail::Database db(database_);
  try {
    db.Parameters("UPDATE dswt.wfc_buddies SET notice_pending=false WHERE requester=$1 AND recipient=$2 "
                  "AND signature=$3 AND notice_pending", {requester, notice.peer, notice.signature});
  } catch (const detail::DatabaseError &e) {
    if (e.SqlState() == "55P03") throw Rejected(Failure::Capacity); // lock_not_available
    throw;
  }
}

void Store::RemoveBuddy(const std::string &from, const std::string &to) const {
  detail::Database db(database_);
  db.Parameters("DELETE FROM dswt.wfc_buddies WHERE (requester=$1 AND recipient=$2) OR "
                "(requester=$2 AND recipient=$1)",
                {from, to});
}

std::string Store::Search(Generation generation, const std::string &lastname, int skip) const {
  detail::Database db(database_);
  auto rows = db.Parameters("SELECT profileid FROM dswt.wfc_profiles WHERE lastname=$1 AND left(gsbrcd,4)=$2 "
                            "ORDER BY profileid LIMIT $3 OFFSET $4",
                            {lastname, FamilyFor(generation).save_code, std::to_string(kSearchPage + 1),
                             std::to_string(skip)});
  std::string reply;
  const auto count = PQntuples(rows.get());
  for (int i = 0; i < std::min(count, kSearchPage); ++i)
    reply += "\\bsr\\" + std::string(PQgetvalue(rows.get(), i, 0)) + "\\lastname\\" + lastname;
  return reply + "\\bsrdone\\\\more\\" + (count > kSearchPage ? "1" : "0") + std::string(kFinal);
}
} // namespace dswt::server::wfc
