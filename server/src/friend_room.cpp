#include "friend_room.h"

#include "game_variant.h"
#include "trade_encoding.h"

#include <utility>

namespace dswt::server::detail {
namespace {
std::string ActiveRoom(Database &db, const std::string &owner) {
  auto row = db.Parameters("SELECT r.code FROM dswt.friend_members m JOIN dswt.friend_rooms r USING(code) "
      "WHERE m.save_id=$1::uuid AND NOT r.closed AND NOT r.sealed AND r.expires_at>clock_timestamp() LIMIT 1", {owner});
  return PQntuples(row.get()) ? PQgetvalue(row.get(), 0, 0) : "";
}

std::string View(Database &db, const std::string &code, const std::string &owner) {
  auto row = db.Parameters("SELECT r.code, p.save_id IS NOT NULL, coalesce(m.slot+1,0),coalesce(p.level,0),"
      "r.allow_custom,encode(p.preview,'hex'),encode(p.trainer,'hex') FROM dswt.friend_rooms r JOIN dswt.friend_members m USING(code) "
      "LEFT JOIN dswt.friend_members p ON p.code=r.code AND p.guest<>m.guest "
      "WHERE r.code=$1 AND m.save_id=$2::uuid AND NOT r.closed AND NOT r.sealed AND r.expires_at>clock_timestamp()",
      {code, owner});
  if (!PQntuples(row.get())) return std::string(wire::kFriendViewSize, 0);
  enum Column { Code, Paired, Slot, Level, Consent, Preview, Trainer };
  std::string view = PQgetvalue(row.get(), 0, Code);
  view += static_cast<char>(*PQgetvalue(row.get(), 0, Paired) == 't');
  view += static_cast<char>(Unsigned(PQgetvalue(row.get(), 0, Slot)));
  view += static_cast<char>(Unsigned(PQgetvalue(row.get(), 0, Level)));
  view += static_cast<char>(*PQgetvalue(row.get(), 0, Consent) == 't');
  view += UnhexBytes(PQgetvalue(row.get(), 0, Preview));
  view.resize(wire::kFriendViewSize - wire::kFriendTrainerSize, 0);
  view += UnhexBytes(PQgetvalue(row.get(), 0, Trainer));
  view.resize(wire::kFriendViewSize, 0);
  return view;
}

unsigned Destination(Database &db, const std::string &code, const std::string &owner) {
  auto row = db.Parameters("SELECT variant FROM dswt.friend_members JOIN dswt.identity_variants USING(save_id) "
      "WHERE code=$1 AND save_id<>$2::uuid", {code, owner});
  if (PQntuples(row.get()) != 1) return 0;
  const auto family = static_cast<unsigned>(VariantFamily(Unsigned(PQgetvalue(row.get(), 0, 0))));
  return family ? 1U << (family - 1) : 0;
}

// The trainer-name encoding and the formats accepted by each game both change
// between generations. A guest from another generation cannot complete a trade.
bool SameGeneration(Database &db, const std::string &code, const std::string &owner) {
  auto pair = db.Parameters("SELECT host.variant, guest.variant FROM dswt.friend_members m "
      "JOIN dswt.identity_variants host ON host.save_id=m.save_id "
      "JOIN dswt.identity_variants guest ON guest.save_id=$2::uuid WHERE m.code=$1 AND NOT m.guest", {code, owner});
  if (!PQntuples(pair.get())) return false;
  auto format = [&](int column) { return FamilyFormat(VariantFamily(Unsigned(PQgetvalue(pair.get(), 0, column)))); };
  return format(0) == format(1);
}

std::string Hash(const v1::FriendRequest &request) {
  auto body = request;
  body.clear_context();
  return MutationHash(wire::kFriend, request.context(), body.SerializeAsString());
}
} // namespace

std::uint64_t FriendCounter(Database &db, const std::string &owner) {
  auto row = db.Parameters("SELECT coalesce((SELECT next_counter FROM dswt.friend_cursors WHERE save_id=$1::uuid),1)", {owner});
  return Unsigned(PQgetvalue(row.get(), 0, 0));
}

bool FriendReplay(Database &db, const v1::FriendRequest &r, v1::FriendReply &reply) {
  const auto owner = HexBytes(r.context().auth().save_id());
  auto row = db.Parameters("SELECT encode(request_hash,'hex'),encode(outcome,'hex') FROM dswt.friend_commands "
      "WHERE save_id=$1::uuid AND operation_id=$2::uuid", {owner, HexBytes(r.context().operation_id())});
  if (!PQntuples(row.get())) return false;
  if (HexBytes(Hash(r)) != PQgetvalue(row.get(), 0, 0)) reply.mutable_context()->set_result(v1::RESULT_CONFLICT);
  else {
    reply.set_view(UnhexBytes(PQgetvalue(row.get(), 0, 1)));
    reply.mutable_context()->set_result(v1::RESULT_OK);
  }
  return true;
}

v1::ResultCode RoomCommand(Database &db, const v1::FriendRequest &r, const LegalityDecision &legality, v1::FriendReply &reply) {
  const auto owner = HexBytes(r.context().auth().save_id());
  auto code = r.code();
  const auto action = r.action();
  if (action == v1::FRIEND_RECOVER) code = ActiveRoom(db, owner);
  if (action == v1::FRIEND_CREATE || action == v1::FRIEND_JOIN) {
    if (!ActiveRoom(db, owner).empty()) return v1::RESULT_CAPACITY;
    if (action == v1::FRIEND_CREATE) {
      code = HexBytes(RandomIdentifier()).substr(0, wire::kFriendCodeSize);
      auto row = db.Parameters("INSERT INTO dswt.friend_rooms(code,allow_custom) SELECT $1,$2::boolean "
          "WHERE NOT EXISTS (SELECT FROM dswt.audit_journal WHERE table_name='friend_rooms' AND before_image IS NULL AND row_key->>'code'=$1) "
          "ON CONFLICT DO NOTHING RETURNING code", {code, r.allow_custom() ? "true" : "false"});
      if (!PQntuples(row.get())) return v1::RESULT_UNAVAILABLE;
    }
    auto room = db.Parameters("SELECT allow_custom FROM dswt.friend_rooms WHERE code=$1 AND NOT closed "
        "AND NOT sealed AND expires_at>clock_timestamp() FOR UPDATE", {code});
    if (!PQntuples(room.get())) return v1::RESULT_NOT_FOUND;
    if ((*PQgetvalue(room.get(), 0, 0) == 't') != r.allow_custom()) return v1::RESULT_NOT_FOUND;
    if (action == v1::FRIEND_JOIN && !SameGeneration(db, code, owner)) return v1::RESULT_NOT_FOUND;
    auto member = db.Parameters("INSERT INTO dswt.friend_members(code,guest,save_id,trainer) VALUES ($1,$2,$3::uuid,decode($4,'hex')) "
        "ON CONFLICT DO NOTHING RETURNING code", {code, action == v1::FRIEND_JOIN ? "true" : "false", owner, HexBytes(r.trainer())});
    if (!PQntuples(member.get())) return v1::RESULT_NOT_FOUND;
  } else if (action == v1::FRIEND_OFFER || action == v1::FRIEND_CANCEL) {
    auto room = db.Parameters("SELECT r.allow_custom FROM dswt.friend_rooms r JOIN dswt.friend_members m USING(code) "
        "WHERE code=$1 AND m.save_id=$2::uuid AND NOT closed AND NOT sealed AND expires_at>clock_timestamp() "
        "FOR UPDATE OF r", {code, owner});
    if (!PQntuples(room.get())) return v1::RESULT_NOT_FOUND;
    if (action == v1::FRIEND_CANCEL) db.Parameters("UPDATE dswt.friend_rooms SET closed=true WHERE code=$1", {code});
    else {
      const auto destination = Destination(db, code, owner);
      if (!destination) return v1::RESULT_CONFLICT;
      if (legality.verdict == LegalityVerdict::Busy || legality.verdict == LegalityVerdict::Unavailable)
        return v1::RESULT_UNAVAILABLE;
      if (legality.verdict == LegalityVerdict::Illegal ||
          (legality.verdict == LegalityVerdict::Custom && *PQgetvalue(room.get(), 0, 0) != 't') ||
          !(legality.destinations & destination)) return v1::RESULT_ILLEGAL_POKEMON;
      auto member = db.Parameters("UPDATE dswt.friend_members SET preview=decode($3,'hex'),slot=$4,level=$5 "
          "WHERE code=$1 AND save_id=$2::uuid AND preview IS NULL RETURNING code",
          {code, owner, HexBytes(r.preview()), std::to_string(r.slot()), std::to_string(r.level())});
      if (!PQntuples(member.get())) return v1::RESULT_CONFLICT;
    }
  }
  auto view = View(db, code, owner);
  if (!view.front() && action != v1::FRIEND_RECOVER && action != v1::FRIEND_CANCEL) return v1::RESULT_NOT_FOUND;
  if (FriendWrites(action)) {
    db.Parameters("INSERT INTO dswt.friend_commands(save_id,counter,operation_id,request_hash,outcome) VALUES ($1::uuid,$2,$3::uuid,decode($4,'hex'),decode($5,'hex'))",
        {owner, std::to_string(r.context().counter()), HexBytes(r.context().operation_id()), HexBytes(Hash(r)), HexBytes(view)});
    db.Parameters("INSERT INTO dswt.friend_cursors VALUES ($1::uuid,$2) "
        "ON CONFLICT (save_id) DO UPDATE SET next_counter=excluded.next_counter",
        {owner, std::to_string(r.context().counter() + 1)});
  }
  reply.set_view(std::move(view));
  return v1::RESULT_OK;
}

bool CanConfirm(Database &db, const v1::SubmitRequest &r, std::uint32_t destinations) {
  const auto owner = HexBytes(r.context().auth().save_id());
  auto room = db.Parameters("SELECT r.code FROM dswt.friend_rooms r JOIN dswt.friend_members m USING(code) "
      "JOIN dswt.friend_members p ON p.code=r.code AND p.guest<>m.guest "
      "WHERE r.code=$1 AND m.save_id=$2::uuid AND m.preview=decode($3,'hex') AND p.preview IS NOT NULL "
      "AND r.allow_custom=$4 AND NOT closed AND NOT sealed AND expires_at>clock_timestamp() FOR UPDATE OF r",
      {r.friend_code(), owner, HexBytes(r.pokemon().pk4()), r.allow_custom() ? "true" : "false"});
  return PQntuples(room.get()) && (destinations & Destination(db, r.friend_code(), owner));
}

void BindConfirmation(Database &db, const v1::SubmitRequest &r, const std::string &trade) {
  db.Parameters("INSERT INTO dswt.friend_offers VALUES ($1::uuid,$2,$3::uuid)",
      {HexBytes(trade), r.friend_code(), HexBytes(r.context().auth().save_id())});
  db.Parameters("UPDATE dswt.friend_rooms SET sealed=true WHERE code=$1 AND "
      "(SELECT count(*) FROM dswt.friend_offers WHERE code=$1)=2", {r.friend_code()});
}

} // namespace dswt::server::detail
