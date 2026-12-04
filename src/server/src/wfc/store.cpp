#include "store.h"
#include "wire.h"
#include "../postgres.h"

namespace dswt::server::wfc {
namespace {
constexpr int kPendingLifetimeDays = 30;
constexpr unsigned kExpiryBatch = 1024;
constexpr unsigned kTokenBytes = 24, kSaltBytes = 16, kMaxTokenUses = 3;

std::string Authenticate(detail::Database &db, const std::string &id, const std::string &password,
                         Failure mismatch = Failure::Account) {
  constexpr auto lookup = "SELECT userid,salt,verifier FROM dswt.wfc_users WHERE nas_id=$1";
  auto row = db.Parameters(lookup, {id});
  if (!PQntuples(row.get())) {
    const auto salt = RandomHex(kSaltBytes);
    auto inserted = db.Parameters("INSERT INTO dswt.wfc_users (nas_id,salt,verifier) VALUES ($1,$2,$3) "
                                  "ON CONFLICT (nas_id) DO NOTHING RETURNING userid",
                                  {id, salt, PasswordVerifier(password, salt)});
    if (PQntuples(inserted.get())) return PQgetvalue(inserted.get(), 0, 0);
    // Another first login claimed this ID. Verify against the winning password.
    row = db.Parameters(lookup, {id});
  }
  if (!PQntuples(row.get()) ||
      !Equal(PasswordVerifier(password, PQgetvalue(row.get(), 0, 1)), PQgetvalue(row.get(), 0, 2)))
    throw Rejected(mismatch);
  return PQgetvalue(row.get(), 0, 0);
}

// The GTS accepts requests from this address while the login is current.
void RecordLogin(detail::Database &db, const std::string &profile, const std::string &address, unsigned seconds,
                 const std::string &game) {
  db.Parameters("INSERT INTO dswt.wfc_login_addresses (profileid,address,expires_at,game_code) "
                "VALUES ($1,$2,clock_timestamp()+make_interval(secs => $3::integer),$4) "
                "ON CONFLICT (profileid) DO UPDATE SET address=EXCLUDED.address,expires_at=EXCLUDED.expires_at, "
                "game_code=EXCLUDED.game_code,logged_in_at=EXCLUDED.logged_in_at,service_token_hash=NULL, "
                "receipt_key=EXCLUDED.receipt_key",
                {profile, address, std::to_string(seconds), game});
}
} // namespace

void Store::Create(const std::string &id, const std::string &password) const {
  detail::Database db(database_);
  Authenticate(db, id, password, Failure::Collision);
}

std::string Store::ServiceToken(const std::string &id, const std::string &password, const std::string &address,
                                const std::string &game, bool validation) const {
  detail::Database db(database_);
  const auto user = Authenticate(db, id, password);
  const auto token = RandomHex(kTokenBytes);
  if (validation) {
    // The console requests its service token immediately after NAS or GP login. Heartbeats
    // extend expiry but never change the order in which saves logged in.
    db.Parameters("UPDATE dswt.wfc_login_addresses SET service_token_hash=sha256(convert_to($1,'UTF8')) "
                  "WHERE profileid=(SELECT l.profileid FROM dswt.wfc_login_addresses l "
                  "JOIN dswt.wfc_profiles p USING(profileid) WHERE p.userid=$2 AND l.address=$3::inet "
                  "AND l.game_code=$4 AND l.expires_at>clock_timestamp() "
                  "ORDER BY l.logged_in_at DESC,l.profileid LIMIT 1 FOR UPDATE OF l)",
                  {token, user, address, game});
  }
  return token;
}

Ticket Store::Issue(const std::string &id, const std::string &password, const std::string &save,
                    const std::string &game) const {
  detail::Database db(database_);
  const auto user = Authenticate(db, id, password);
  detail::Transaction tx(db);
  auto profile =
      db.Parameters("SELECT profileid FROM dswt.wfc_profiles WHERE userid=$1 AND gsbrcd=$2", {user, save});
  if (!PQntuples(profile.get())) {
    profile = db.Parameters("INSERT INTO dswt.wfc_profiles (userid,gsbrcd) VALUES ($1,$2) "
                            "ON CONFLICT (userid,gsbrcd) DO UPDATE SET gsbrcd=EXCLUDED.gsbrcd RETURNING profileid",
                            {user, save});
  }
  Ticket ticket{RandomHex(kTokenBytes), NasChallenge(), PQgetvalue(profile.get(), 0, 0)};
  db.Parameters("INSERT INTO dswt.wfc_tokens (token_hash,profileid,challenge,game_code) "
                "VALUES (sha256(convert_to($1,'UTF8')),$2,$3,$4)",
                {ticket.token, PQgetvalue(profile.get(), 0, 0), ticket.challenge, game});
  tx.Commit();
  return ticket;
}

Identity Store::Redeem(const std::string &token, const std::string &client, const std::string &server,
                       const std::string &response, Generation generation, const std::string &address) const {
  detail::Database db(database_);
  detail::Transaction tx(db);
  auto row = db.Parameters(
      "WITH used AS (UPDATE dswt.wfc_tokens SET uses=uses+1 WHERE token_hash=sha256(convert_to($1,'UTF8')) "
      "AND uses < $2::smallint AND expires_at > clock_timestamp() RETURNING profileid,challenge,game_code) "
      "SELECT p.userid,p.profileid,used.challenge,used.game_code FROM used JOIN dswt.wfc_profiles p USING (profileid) "
      "WHERE left(p.gsbrcd,4)=$3",
      {token, std::to_string(kMaxTokenUses), FamilyFor(generation).save_code});
  if (!PQntuples(row.get())) throw Rejected(Failure::Token);
  enum Column { User, Profile, Challenge, GameCode };
  Identity identity{PQgetvalue(row.get(), 0, User), PQgetvalue(row.get(), 0, Profile), PQgetvalue(row.get(), 0, Challenge)};
  if (!Equal(response, Proof(identity.challenge, token, client, server))) throw Rejected(Failure::Proof);
  RecordLogin(db, identity.profile, address, login_seconds_, PQgetvalue(row.get(), 0, GameCode));
  tx.Commit();
  return identity;
}

void Store::RecordNasLogin(const std::string &profile, const std::string &address, const std::string &game) const {
  detail::Database db(database_);
  RecordLogin(db, profile, address, login_seconds_, game);
}

void Store::RefreshLogin(const std::string &profile, const std::string &address) const {
  detail::Database db(database_);
  // An in-flight heartbeat from a replaced session cannot reclaim its old address.
  db.Parameters("UPDATE dswt.wfc_login_addresses SET expires_at=statement_timestamp()+make_interval(secs => $3::integer) "
                "WHERE profileid=$1 AND address=$2::inet", {profile, address, std::to_string(login_seconds_)});
}

void Store::Expire() const {
  detail::Database db(database_);
  db.Execute("DELETE FROM dswt.wfc_tokens WHERE expires_at <= now()");
  db.Parameters("DELETE FROM dswt.wfc_buddies WHERE NOT authorised AND "
                "requested_at <= now() - make_interval(days => $1::integer)", {std::to_string(kPendingLifetimeDays)});
  db.Parameters("DELETE FROM dswt.wfc_login_addresses WHERE expires_at <= now() AND profileid IN "
                "(SELECT profileid FROM dswt.wfc_login_addresses WHERE expires_at <= now() "
                "ORDER BY expires_at LIMIT $1)", {std::to_string(kExpiryBatch)});
}

std::string Store::Lastname(const std::string &profile, Generation generation) const {
  detail::Database db(database_);
  auto row = db.Parameters("SELECT lastname FROM dswt.wfc_profiles WHERE profileid=$1 AND left(gsbrcd,4)=$2",
                           {profile, FamilyFor(generation).save_code});
  if (!PQntuples(row.get())) throw Rejected(Failure::Session);
  return PQgetvalue(row.get(), 0, 0);
}

void Store::Update(const std::string &profile, const std::string &lastname) const {
  detail::Database db(database_);
  db.Parameters("UPDATE dswt.wfc_profiles SET lastname=$2 WHERE profileid=$1", {profile, lastname});
}
} // namespace dswt::server::wfc
