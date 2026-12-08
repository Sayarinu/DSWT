#include "dswt/server/trade_service.h"

#include "identity_auth.h"
#include "friend_room.h"
#include "admission.h"
#include "game_variant.h"
#include "postgres.h"
#include "recovery_gate.h"
#include "trade_encoding.h"
#include "dswt/server/wire_layout.h"
#include "dswt/server/telemetry.h"

#include <algorithm>
#include <limits>
#include <thread>
#include <stdexcept>
#include <utility>

namespace dswt::server {

namespace {
using detail::Database;
using detail::HexBytes;
using detail::UnhexBytes;
using detail::Unsigned;
constexpr auto kMaximumSequenceValue = std::numeric_limits<std::uint64_t>::max();

constexpr int kAllocationAttempts = 8;

struct BudgetUnavailable : std::exception {};

template <typename Reply, typename Work>
grpc::Status Guard(grpc::ServerContext *context, Reply &reply, detail::ServiceAdmission &admission,
                   detail::RequestKind kind, Work work) {
  reply.Clear();
  if (context && context->IsCancelled())
    return {grpc::StatusCode::CANCELLED, "request cancelled"};
  try {
    auto permit = admission.Acquire(kind);
    if (!permit) {
      Telemetry::Global().Refused();
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "request budget unavailable"};
    }
    work(*permit);
    return grpc::Status::OK;
  } catch (const BudgetUnavailable &) {
    Telemetry::Global().Refused();
    reply.Clear();
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "request budget unavailable"};
  } catch (const std::exception &) {
    reply.Clear();
    return {grpc::StatusCode::UNAVAILABLE, "trade service unavailable"};
  }
}

bool AuthShape(const v1::Credentials &auth) {
  return detail::NonzeroBytes(auth.save_id(), wire::kIdSize) && detail::NonzeroBytes(auth.credential(), wire::kCredentialSize);
}

template <typename Reply>
void Result(Reply &reply, v1::ResultCode code) {
  reply.Clear();
  reply.mutable_context()->set_result(code);
}

// A connection belongs to one request/transaction. The service itself shares
// no libpq connection across concurrent gRPC calls.
class Session {
public:
  Database database;
  detail::Transaction transaction;
  const v1::Credentials &auth;
  detail::RecoveryGate &recovery;
  bool authenticated = false, known = false;
  std::uint64_t next = 0, highwater = 0;

  Session(const std::string &info, const v1::Credentials &credentials,
          detail::RecoveryGate &barrier, bool write, detail::ServiceAdmission &admission, detail::Quota::Permit &permit)
      : database(info), transaction(database, write ? "BEGIN" : "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY"),
        auth(credentials), recovery(barrier) {
    // Authenticate before acquiring a write lock: knowing a SaveID alone must
    // not let a forged credential queue behind or contend with its owner.
    auto row = database.Parameters("SELECT encode(credential_verifier,'hex') "
        "FROM dswt.save_identities WHERE save_id=$1::uuid", {HexBytes(auth.save_id())});
    const bool found = PQntuples(row.get()) == 1;
    const bool matches = detail::CredentialMatches(auth.save_id(), auth.credential(),
        found ? PQgetvalue(row.get(), 0, 0) : "");
    known = found;
    authenticated = found && matches;
    if (authenticated) {
      if (!admission.Authorize(permit, auth.save_id(), auth.credential())) throw BudgetUnavailable();
      auto progress = database.Parameters(write ?
          "SELECT next_counter::text,event_highwater::text FROM dswt.save_identities WHERE save_id=$1::uuid FOR UPDATE" :
          "SELECT next_counter::text,event_highwater::text FROM dswt.save_identities WHERE save_id=$1::uuid",
          {HexBytes(auth.save_id())});
      if (PQntuples(progress.get()) != 1) throw std::runtime_error("identity disappeared");
      next = Unsigned(PQgetvalue(progress.get(), 0, 0));
      highwater = Unsigned(PQgetvalue(progress.get(), 0, 1));
    }
  }

  bool Covered(std::uint64_t event) {
    return recovery.Covers(database, auth.save_id(), event);
  }

  template <typename Reply>
  void Publish(Reply &reply, v1::ResultCode code, grpc::ServerContext *after_commit = nullptr) {
    // After a write commit these reads also cover any newer committed progress.
    // For reads they remain in the same repeatable-read snapshot.
    auto row = database.Parameters("SELECT next_counter::text,event_highwater::text "
        "FROM dswt.save_identities WHERE save_id=$1::uuid", {HexBytes(auth.save_id())});
    if (PQntuples(row.get()) != 1) throw std::runtime_error("identity disappeared");
    const auto event = Unsigned(PQgetvalue(row.get(), 0, 1));
    bool covered = Covered(event);
    // A short archive delay can finish within this response. Only wait after
    // the write transaction committed and released the identity lock.
    constexpr auto interval = std::chrono::milliseconds(150);
    constexpr int kMaxArchiveRechecks = 3;
    for (int i = 0; !covered && after_commit && i < kMaxArchiveRechecks; ++i) {
      if (after_commit->IsCancelled() || std::chrono::system_clock::now() + interval >= after_commit->deadline()) break;
      std::this_thread::sleep_for(interval);
      covered = Covered(event);
    }
    if (!covered) {
      Result(reply, v1::RESULT_PROCESSING);
      return;
    }
    if (code != v1::RESULT_OK) reply.Clear();
    auto *context = reply.mutable_context();
    context->set_result(code);
    context->set_next_counter(Unsigned(PQgetvalue(row.get(), 0, 0)));
    context->set_event_highwater(Unsigned(PQgetvalue(row.get(), 0, 1)));
  }

  // Says when the save is unknown here, so the DS can explain it. A wrong
  // credential for a known save stays a plain UNAUTHENTICATED.
  template <typename Reply>
  void Unauthenticated(Reply &reply) const {
    Result(reply, v1::RESULT_UNAUTHENTICATED);
    if (!known) reply.mutable_context()->set_refusal(v1::REFUSAL_UNKNOWN_SAVE);
  }

  bool Begin(const v1::MutationContext &context, const std::string &hash,
             v1::MutationReply &reply) {
    if (!authenticated) {
      Unauthenticated(reply);
      return false;
    }
    auto prior = database.Parameters("SELECT encode(request_sha256,'hex'),result,"
        "encode(outcome,'hex') FROM dswt.operations WHERE save_id=$1::uuid "
        "AND operation_id=$2::uuid", {HexBytes(auth.save_id()), HexBytes(context.operation_id())});
    if (PQntuples(prior.get()) == 1) {
      Telemetry::Global().Replay();
      auto code = static_cast<v1::ResultCode>(std::stoi(PQgetvalue(prior.get(), 0, 1)));
      if (PQgetvalue(prior.get(), 0, 0) != HexBytes(hash)) code = v1::RESULT_CONFLICT;
      else if (code == v1::RESULT_OK)
        detail::DecodeOutcome(UnhexBytes(PQgetvalue(prior.get(), 0, 2)), reply);
      Publish(reply, code);
      if (code == v1::RESULT_ILLEGAL_POKEMON && reply.context().result() == code) {
        auto refusal = database.Parameters("SELECT reason FROM dswt.refusals WHERE save_id=$1::uuid "
            "AND operation_id=$2::uuid", {HexBytes(auth.save_id()), HexBytes(context.operation_id())});
        if (PQntuples(refusal.get()) == 1)
          reply.mutable_context()->set_refusal(static_cast<v1::RefusalReason>(std::stoi(PQgetvalue(refusal.get(), 0, 0))));
      }
      return false;
    }
    if (context.counter() == 0 || context.counter() == kMaximumSequenceValue || context.counter() != next) {
      Publish(reply, v1::RESULT_COUNTER_MISMATCH);
      return false;
    }
    if (highwater == kMaximumSequenceValue) {
      Publish(reply, v1::RESULT_CAPACITY);
      return false;
    }
    if (!Covered(highwater)) {
      Result(reply, v1::RESULT_PROCESSING);
      return false;
    }
    return true;
  }

  v1::TradeSnapshot Snapshot(std::string_view trade = {}) {
    auto row = database.Parameters(
        "SELECT replace(o.trade_id::text,'-',''),o.state,replace(p.asset_id::text,'-',''),"
        "encode(p.sha256,'hex'),coalesce(replace(r.asset_id::text,'-',''),''),"
        "coalesce(encode(q.sha256,'hex'),''),coalesce(replace(r.receipt_id::text,'-',''),''),"
        "o.last_event::text,coalesce(r.delivery_kind,0) FROM dswt.offers o "
        "JOIN dswt.payloads p ON p.asset_id=o.offered_asset_id "
        "LEFT JOIN dswt.receipts r ON r.receipt_id=o.receipt_id "
        "LEFT JOIN dswt.payloads q ON q.asset_id=r.asset_id "
        "WHERE o.save_id=$1::uuid AND (($2='' AND o.state<>4) OR o.trade_id=nullif($2,'')::uuid)",
        {HexBytes(auth.save_id()), HexBytes(trade)});
    v1::TradeSnapshot snapshot;
    if (PQntuples(row.get()) == 0) return snapshot;
    if (PQntuples(row.get()) != 1) throw std::runtime_error("ambiguous owned trade");
    enum Column { Trade, State, OfferedAsset, OfferedDigest, ReceivedAsset, ReceivedDigest, Receipt, LastEvent, Delivery };
    snapshot.set_trade_id(UnhexBytes(PQgetvalue(row.get(), 0, Trade)));
    snapshot.set_state(static_cast<v1::TradeState>(std::stoi(PQgetvalue(row.get(), 0, State))));
    snapshot.set_offered_asset_id(UnhexBytes(PQgetvalue(row.get(), 0, OfferedAsset)));
    snapshot.set_offered_sha256(UnhexBytes(PQgetvalue(row.get(), 0, OfferedDigest)));
    snapshot.set_received_asset_id(UnhexBytes(PQgetvalue(row.get(), 0, ReceivedAsset)));
    snapshot.set_received_sha256(UnhexBytes(PQgetvalue(row.get(), 0, ReceivedDigest)));
    snapshot.set_receipt_id(UnhexBytes(PQgetvalue(row.get(), 0, Receipt)));
    snapshot.set_last_event(Unsigned(PQgetvalue(row.get(), 0, LastEvent)));
    snapshot.set_delivery_kind(static_cast<v1::DeliveryKind>(std::stoi(PQgetvalue(row.get(), 0, Delivery))));
    return snapshot;
  }

  void Record(const v1::MutationContext &context, unsigned char opcode,
              const std::string &hash, v1::ResultCode code, v1::EventKind kind,
              const v1::TradeSnapshot &snapshot = {}, std::string_view rejected_digest = {},
              v1::RefusalReason refusal = v1::REFUSAL_UNSPECIFIED) {
    const auto sequence = std::to_string(highwater + 1);
    const bool success = code == v1::RESULT_OK;
    const auto asset = kind == v1::EVENT_SUBMITTED ? snapshot.offered_asset_id() : snapshot.received_asset_id();
    const auto digest = kind == v1::EVENT_SUBMITTED ? snapshot.offered_sha256() : snapshot.received_sha256();
    database.Parameters("INSERT INTO dswt.operations VALUES ($1::uuid,$2::uuid,$3::numeric,"
        "$4::smallint,decode($5,'hex'),$6::smallint,$7::numeric,decode($8,'hex'))",
        {HexBytes(auth.save_id()), HexBytes(context.operation_id()), std::to_string(context.counter()),
         std::to_string(opcode), HexBytes(hash), std::to_string(code), sequence,
         success ? HexBytes(detail::EncodeOutcome(highwater + 1, snapshot)) : ""});
    if (refusal != v1::REFUSAL_UNSPECIFIED)
      database.Parameters("INSERT INTO dswt.refusals VALUES ($1::uuid,$2::uuid,$3::smallint)",
          {HexBytes(auth.save_id()), HexBytes(context.operation_id()), std::to_string(refusal)});
    database.Parameters("INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,operation_id,"
        "asset_id,payload_sha256,receipt_id,state) VALUES ($1::uuid,$2::numeric,$3::smallint,"
        "nullif($4,'')::uuid,$5::uuid,nullif($6,'')::uuid,CASE WHEN $7='' THEN NULL ELSE decode($7,'hex') END,"
        "nullif($8,'')::uuid,$9::smallint)",
        {HexBytes(auth.save_id()), sequence, std::to_string(kind), HexBytes(snapshot.trade_id()),
         HexBytes(context.operation_id()), success ? HexBytes(asset) : "",
         HexBytes(success ? std::string_view(digest) : rejected_digest),
         success && kind != v1::EVENT_SUBMITTED ? HexBytes(snapshot.receipt_id()) : "",
         std::to_string(snapshot.state())});
    transaction.Commit();
  }
};

bool MutationShape(const v1::MutationContext &context) {
  return AuthShape(context.auth()) && detail::NonzeroBytes(context.operation_id(), wire::kIdSize);
}

template <typename Reply>
bool CheckAuthShape(const v1::Credentials &auth, Reply &reply) {
  if (AuthShape(auth)) return true;
  Result(reply, v1::RESULT_UNAUTHENTICATED);
  return false;
}

void Rejected(Session &session, const v1::MutationContext &context, unsigned char opcode,
              const std::string &hash, v1::ResultCode code, v1::MutationReply &reply,
              const v1::TradeSnapshot &snapshot = {}, std::string_view digest = {},
              v1::RefusalReason refusal = v1::REFUSAL_UNSPECIFIED) {
  session.Record(context, opcode, hash, code, v1::EVENT_REJECTED, snapshot, digest, refusal);
  session.Publish(reply, code);
  if (reply.context().result() == code) reply.mutable_context()->set_refusal(refusal);
}

bool RetryAllocation(const detail::DatabaseError &error) {
  return error.SqlState() == "23505" && (error.Constraint() == "payloads_pkey" ||
      error.Constraint() == "offers_pkey" || error.Constraint() == "receipts_pkey");
}

template <typename Work>
void Allocate(Work work) {
  for (int attempt = 0; attempt < kAllocationAttempts; ++attempt) {
    try { work(); return; }
    catch (const detail::DatabaseError &error) { if (!RetryAllocation(error)) throw; }
  }
  throw std::runtime_error("trade allocation unavailable");
}

// A refused screening or closed invitation returns the queued asset on the
// owner's next visit. Older clients cannot consume a server-initiated return.
void ReturnRefusedOffer(const std::string &info, detail::RecoveryGate &recovery, detail::ServiceAdmission &admission,
                        const v1::Credentials &auth, detail::Quota::Permit &permit) {
  if (!auth.server_returns()) return;
  Allocate([&] {
    Session session(info, auth, recovery, true, admission, permit);
    if (!session.authenticated || session.highwater == kMaximumSequenceValue) return;
    // Serialize timeout with the peer sealing the room at the deadline.
    session.database.Parameters("SELECT r.code FROM dswt.friend_offers f JOIN dswt.friend_rooms r USING(code) "
        "JOIN dswt.offers o USING(trade_id,save_id) WHERE f.save_id=$1::uuid AND o.state=1 FOR UPDATE OF r",
        {HexBytes(auth.save_id())});
    auto refused = session.database.Parameters("SELECT replace(o.trade_id::text,'-','') FROM dswt.offers o "
        "WHERE o.save_id=$1::uuid AND o.state=1 AND (dswt.friend_return(o.trade_id) OR EXISTS (SELECT 1 FROM dswt.offer_screenings s "
        "WHERE s.trade_id=o.trade_id AND s.refused))",
        {HexBytes(auth.save_id())});
    // Like any mutation, wait until the history it extends is archived.
    if (PQntuples(refused.get()) != 1 || !session.Covered(session.highwater)) return;
    const auto trade = UnhexBytes(PQgetvalue(refused.get(), 0, 0));
    auto snapshot = session.Snapshot(trade);
    const auto receipt = detail::RandomIdentifier();
    const auto sequence = std::to_string(session.highwater + 1);
    session.database.Parameters("INSERT INTO dswt.receipts(receipt_id,trade_id,save_id,asset_id,delivery_kind) "
        "VALUES ($1::uuid,$2::uuid,$3::uuid,$4::uuid,2)",
        {HexBytes(receipt), HexBytes(trade), HexBytes(auth.save_id()), HexBytes(snapshot.offered_asset_id())});
    session.database.Parameters("UPDATE dswt.offers SET state=3,receipt_id=$3::uuid,last_event=$4::numeric "
        "WHERE trade_id=$1::uuid AND save_id=$2::uuid AND state=1",
        {HexBytes(trade), HexBytes(auth.save_id()), HexBytes(receipt), sequence});
    session.database.Parameters("UPDATE dswt.ownership SET location=2,last_event=$4::numeric "
        "WHERE asset_id=$1::uuid AND save_id=$2::uuid AND trade_id=$3::uuid",
        {HexBytes(snapshot.offered_asset_id()), HexBytes(auth.save_id()), HexBytes(trade), sequence});
    // As the owner's Cancel would record it, without an operation: they used no counter.
    session.database.Parameters("INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,asset_id,"
        "payload_sha256,receipt_id,state) VALUES ($1::uuid,$2::numeric,4,$3::uuid,$4::uuid,decode($5,'hex'),$6::uuid,3)",
        {HexBytes(auth.save_id()), sequence, HexBytes(trade), HexBytes(snapshot.offered_asset_id()),
         HexBytes(snapshot.offered_sha256()), HexBytes(receipt)});
    session.transaction.Commit();
  });
}

} // namespace

TradeService::TradeService(std::string connection_info, SubmissionValidator validator, RecoveryBarrier recovery,
                           std::shared_ptr<detail::ServiceAdmission> admission, SubmissionValidator friend_validator)
    : connection_info_(std::move(connection_info)), validator_(std::move(validator)),
      friend_validator_(std::move(friend_validator)),
      recovery_(std::make_shared<detail::RecoveryGate>(std::move(recovery))),
      admission_(admission ? std::move(admission) : std::make_shared<detail::ServiceAdmission>()) {}

grpc::Status TradeService::Friend(grpc::ServerContext *context, const v1::FriendRequest *r, v1::FriendReply *reply) {
  RpcTelemetry trace(Operation::Friend, context, [reply] { return reply->context().result(); },
                     detail::FriendWrites(r->action()) ? r->context().operation_id() : std::string{});
  return Guard(context, *reply, *admission_, detail::RequestKind::Submission, [&](auto &permit) {
    if (!CheckAuthShape(r->context().auth(), *reply)) return;
    if (!MutationShape(r->context()) || !detail::FriendShape(*r)) { Result(*reply, v1::RESULT_INVALID_REQUEST); return; }
    const auto &auth = r->context().auth();
    const auto owner = HexBytes(auth.save_id());
    auto publish = [&](Session &session) {
      // The guest can change the host's view without consuming a host counter.
      // Cover the exact view and command generation before showing it on the DS.
      auto key = "room" + owner + detail::HashBytes(reply->view());
      if (!recovery_->Covers(session.database, key, reply->context().next_counter())) Result(*reply, v1::RESULT_PROCESSING);
    };
    auto check = [&](Session &session) {
      if (!session.authenticated) { session.Unauthenticated(*reply); return false; }
      auto next = detail::FriendCounter(session.database, owner);
      reply->mutable_context()->set_next_counter(next);
      reply->mutable_context()->set_event_highwater(session.highwater);
      if (!detail::FriendWrites(r->action())) return true;
      if (detail::FriendReplay(session.database, *r, *reply)) {
        if (reply->context().result() == v1::RESULT_OK) publish(session);
        return false;
      }
      if (next == r->context().counter()) return true;
      reply->mutable_context()->set_result(v1::RESULT_COUNTER_MISMATCH);
      return false;
    };
    LegalityDecision legality;
    if (r->action() == v1::FRIEND_OFFER) {
      PokemonFormat format;
      {
        Session session(connection_info_, auth, *recovery_, false, *admission_, permit);
        if (!check(session)) return;
        auto row = session.database.Parameters("SELECT v.variant FROM dswt.identity_variants v "
            "JOIN dswt.friend_members m USING(save_id) JOIN dswt.friend_rooms r USING(code) "
            "WHERE m.save_id=$1::uuid AND m.code=$2 AND NOT closed AND NOT sealed AND expires_at>clock_timestamp()",
            {owner, r->code()});
        if (!PQntuples(row.get())) { reply->mutable_context()->set_result(v1::RESULT_NOT_FOUND); return; }
        format = detail::FamilyFormat(detail::VariantFamily(Unsigned(PQgetvalue(row.get(), 0, 0))));
      }
      std::array<unsigned char, wire::kPk4Size> data{};
      std::copy(r->preview().begin(), r->preview().end(), data.begin());
      if (friend_validator_) legality = friend_validator_(data, format);
    }
    Session session(connection_info_, auth, *recovery_, detail::FriendWrites(r->action()), *admission_, permit);
    if (!check(session)) return;
    if ((r->action() == v1::FRIEND_CREATE || r->action() == v1::FRIEND_JOIN) && session.Snapshot().state() != v1::TRADE_NONE) {
      reply->mutable_context()->set_result(v1::RESULT_CAPACITY);
      return;
    }
    detail::ServiceAdmission::JoinAttempt attempt;
    if (r->action() == v1::FRIEND_JOIN) {
      std::string_view network = "private";
      if (context) {
        const auto &metadata = context->client_metadata();
        auto it = metadata.find(detail::kPeerNetworkMetadata);
        if (it != metadata.end()) network = {it->second.data(), it->second.size()};
      }
      attempt = admission_->ReserveJoin(owner, network);
      if (!attempt) { reply->mutable_context()->set_result(v1::RESULT_UNAVAILABLE); return; }
    }
    const auto code = detail::RoomCommand(session.database, *r, legality, *reply);
    reply->mutable_context()->set_result(code);
    if (code != v1::RESULT_OK) return;
    reply->mutable_context()->set_next_counter(detail::FriendCounter(session.database, owner));
    session.transaction.Commit();
    if (attempt) attempt.Refund();
    publish(session);
  });
}

grpc::Status TradeService::Submit(grpc::ServerContext *context, const v1::SubmitRequest *request,
                                  v1::MutationReply *reply) {
  RpcTelemetry trace(Operation::Submit, context, [reply] { return reply->context().result(); }, request->context().operation_id());
  return Guard(context, *reply, *admission_, detail::RequestKind::Submission, [&](auto &permit) {
    if (!CheckAuthShape(request->context().auth(), *reply)) return;
    if (!MutationShape(request->context())) { Result(*reply, v1::RESULT_INVALID_REQUEST); return; }
    if ((!request->friend_code().empty() && !detail::FriendCode(request->friend_code())) ||
        request->escrow_generation() == 0 || !detail::CanonicalShape(request->pokemon().pk4()) ||
        request->pokemon().sha256().size() != wire::kDigestSize ||
        detail::HashBytes(request->pokemon().pk4()) != request->pokemon().sha256()) {
      Result(*reply, v1::RESULT_INVALID_REQUEST); return;
    }
    std::string body;
    detail::AppendUnsigned(body, request->escrow_generation(), sizeof(std::uint64_t));
    body += request->pokemon().pk4();
    body += request->pokemon().sha256();
    if (request->allow_custom()) body.push_back(1);
    body += request->friend_code();
    const auto hash = detail::MutationHash(wire::kSubmit, request->context(), body);
    // The owner's game family decides how the payload is read and which pool it joins.
    auto family = detail::GameFamily::None;
    {
      Session session(connection_info_, request->context().auth(), *recovery_, true, *admission_, permit);
      if (!session.Begin(request->context(), hash, *reply)) return;
      if (session.Snapshot().state() != v1::TRADE_NONE) { session.Publish(*reply, v1::RESULT_CAPACITY); return; }
      auto variant = session.database.Parameters("SELECT variant::text FROM dswt.identity_variants "
          "WHERE save_id=$1::uuid", {HexBytes(request->context().auth().save_id())});
      if (PQntuples(variant.get()) != 1) throw std::runtime_error("identity has no variant");
      family = detail::VariantFamily(static_cast<std::uint32_t>(Unsigned(PQgetvalue(variant.get(), 0, 0))));
      if (family == detail::GameFamily::None) throw std::runtime_error("identity has an unknown variant");
      session.transaction.Commit();
    }
    const auto format = detail::FamilyFormat(family);
    // Never hold an identity/database lock while waiting on the validator.
    std::array<unsigned char, wire::kPk4Size> data{};
    std::copy(request->pokemon().pk4().begin(), request->pokemon().pk4().end(), data.begin());
    const auto &validate = request->friend_code().empty() ? validator_ : friend_validator_;
    const auto legality = validate ? validate(data, format) : LegalityDecision{};
    const bool custom = legality.verdict == LegalityVerdict::Custom;
    Allocate([&] {
      Session session(connection_info_, request->context().auth(), *recovery_, true, *admission_, permit);
      if (!session.Begin(request->context(), hash, *reply)) return;
      if (session.Snapshot().state() != v1::TRADE_NONE) { session.Publish(*reply, v1::RESULT_CAPACITY); return; }
      // A legal verdict must name the games able to hold the Pokémon; the matcher
      // pairs by them, so an empty set, or one outside the owner's generation,
      // fails closed. Gen IV and Gen V offers never share a pool.
      const bool destinations = legality.destinations != 0 &&
          (legality.destinations & ~FormatDestinations(format)) == 0;
      if (legality.verdict == LegalityVerdict::Busy || legality.verdict == LegalityVerdict::Unavailable ||
          ((legality.verdict == LegalityVerdict::Legal || custom) && !destinations)) {
        session.Publish(*reply, v1::RESULT_UNAVAILABLE); return;
      }
      if (legality.verdict == LegalityVerdict::Illegal || (custom && !request->allow_custom())) {
        Rejected(session, request->context(), wire::kSubmit, hash, v1::RESULT_ILLEGAL_POKEMON, *reply, {}, request->pokemon().sha256(),
                 static_cast<v1::RefusalReason>(RefusalFor(legality.reasons)));
        Telemetry::Global().SubmissionRefused(format == PokemonFormat::PK5, request->allow_custom());
        return;
      }
      if (!request->friend_code().empty() && !detail::CanConfirm(session.database, *request, legality.destinations)) {
        // A stale preview, cancellation or expiry must retire the escrow through
        // the same durable refusal that restores any other rejected submission.
        Rejected(session, request->context(), wire::kSubmit, hash, v1::RESULT_ILLEGAL_POKEMON, *reply, {},
                 request->pokemon().sha256(), v1::REFUSAL_INCOMPATIBLE);
        return;
      }
      const auto asset = detail::RandomIdentifier(), trade = detail::RandomIdentifier();
      const auto sequence = std::to_string(session.highwater + 1);
      session.database.Parameters("INSERT INTO dswt.payloads VALUES ($1::uuid,decode($2,'hex'),decode($3,'hex'))",
          {HexBytes(asset), HexBytes(request->pokemon().pk4()), HexBytes(request->pokemon().sha256())});
      session.database.Parameters("INSERT INTO dswt.offers(trade_id,save_id,offered_asset_id,state,last_event) "
          "VALUES ($1::uuid,$2::uuid,$3::uuid,1,$4::numeric)",
          {HexBytes(trade), HexBytes(session.auth.save_id()), HexBytes(asset), sequence});
      session.database.Parameters("INSERT INTO dswt.offer_destinations VALUES ($1::uuid,$2::smallint)",
          {HexBytes(trade), std::to_string(legality.destinations)});
      session.database.Parameters("INSERT INTO dswt.offer_preferences VALUES ($1::uuid,$2::boolean,$3::boolean)",
          {HexBytes(trade), request->allow_custom() ? "true" : "false", custom ? "true" : "false"});
      // Both accepted verdicts cover the names, so the offer passes the current screening.
      session.database.Parameters("INSERT INTO dswt.offer_screenings VALUES ($1::uuid,$2::smallint,false)",
          {HexBytes(trade), std::to_string(kNameRule)});
      session.database.Parameters("INSERT INTO dswt.ownership VALUES ($1::uuid,$2::uuid,$3::uuid,1,$4::numeric)",
          {HexBytes(asset), HexBytes(session.auth.save_id()), HexBytes(trade), sequence});
      if (!request->friend_code().empty()) detail::BindConfirmation(session.database, *request, trade);
      const auto snapshot = session.Snapshot(trade);
      session.Record(request->context(), wire::kSubmit, hash, v1::RESULT_OK, v1::EVENT_SUBMITTED, snapshot);
      trace.Trade(trade);
      reply->set_operation_event(session.highwater + 1);
      *reply->mutable_outcome() = snapshot;
      session.Publish(*reply, v1::RESULT_OK, context);
    });
  });
}

grpc::Status TradeService::Status(grpc::ServerContext *context, const v1::StatusRequest *request,
                                  v1::StatusReply *reply) {
  RpcTelemetry trace(Operation::Status, context, [reply] { return reply->context().result(); }, {}, request->trade_id());
  return Guard(context, *reply, *admission_, detail::RequestKind::Recovery, [&](auto &permit) {
    if (!CheckAuthShape(request->auth(), *reply)) return;
    if (!request->trade_id().empty() && !detail::NonzeroBytes(request->trade_id(), wire::kIdSize)) {
      Result(*reply, v1::RESULT_INVALID_REQUEST); return;
    }
    ReturnRefusedOffer(connection_info_, *recovery_, *admission_, request->auth(), permit);
    Session session(connection_info_, request->auth(), *recovery_, false, *admission_, permit);
    if (!session.authenticated) { session.Unauthenticated(*reply); return; }
    *reply->mutable_trade() = session.Snapshot(request->trade_id());
    session.Publish(*reply, !request->trade_id().empty() && reply->trade().state() == v1::TRADE_NONE ?
        v1::RESULT_NOT_FOUND : v1::RESULT_OK);
    session.transaction.Commit();
  });
}

grpc::Status TradeService::Cancel(grpc::ServerContext *context, const v1::CancelRequest *request,
                                  v1::MutationReply *reply) {
  RpcTelemetry trace(Operation::Cancel, context, [reply] { return reply->context().result(); }, request->context().operation_id(), request->trade_id());
  return Guard(context, *reply, *admission_, detail::RequestKind::Recovery, [&](auto &permit) {
    if (!CheckAuthShape(request->context().auth(), *reply)) return;
    if (!MutationShape(request->context()) || !detail::NonzeroBytes(request->trade_id(), wire::kIdSize)) {
      Result(*reply, v1::RESULT_INVALID_REQUEST); return;
    }
    const auto hash = detail::MutationHash(wire::kCancel, request->context(), request->trade_id());
    Allocate([&] {
      Session session(connection_info_, request->context().auth(), *recovery_, true, *admission_, permit);
      if (!session.Begin(request->context(), hash, *reply)) return;
      auto snapshot = session.Snapshot(request->trade_id());
      if (snapshot.state() != v1::TRADE_QUEUED) {
        Rejected(session, request->context(), wire::kCancel, hash, snapshot.state() == v1::TRADE_NONE ?
            v1::RESULT_NOT_FOUND : v1::RESULT_CONFLICT, *reply, snapshot); return;
      }
      const auto receipt = detail::RandomIdentifier();
      const auto sequence = std::to_string(session.highwater + 1);
      session.database.Parameters("INSERT INTO dswt.receipts(receipt_id,trade_id,save_id,asset_id,delivery_kind) "
          "VALUES ($1::uuid,$2::uuid,$3::uuid,$4::uuid,2)",
          {HexBytes(receipt), HexBytes(request->trade_id()), HexBytes(session.auth.save_id()), HexBytes(snapshot.offered_asset_id())});
      session.database.Parameters("UPDATE dswt.offers SET state=3,receipt_id=$3::uuid,last_event=$4::numeric "
          "WHERE trade_id=$1::uuid AND save_id=$2::uuid",
          {HexBytes(request->trade_id()), HexBytes(session.auth.save_id()), HexBytes(receipt), sequence});
      session.database.Parameters("UPDATE dswt.ownership SET location=2,last_event=$4::numeric "
          "WHERE asset_id=$1::uuid AND save_id=$2::uuid AND trade_id=$3::uuid",
          {HexBytes(snapshot.offered_asset_id()), HexBytes(session.auth.save_id()), HexBytes(request->trade_id()), sequence});
      snapshot = session.Snapshot(request->trade_id());
      session.Record(request->context(), wire::kCancel, hash, v1::RESULT_OK, v1::EVENT_CANCELLED, snapshot);
      reply->set_operation_event(session.highwater + 1);
      *reply->mutable_outcome() = snapshot;
      session.Publish(*reply, v1::RESULT_OK);
    });
  });
}

grpc::Status TradeService::Collect(grpc::ServerContext *context, const v1::CollectRequest *request,
                                   v1::CollectReply *reply) {
  RpcTelemetry trace(Operation::Collect, context, [reply] { return reply->context().result(); }, {}, request->trade_id());
  return Guard(context, *reply, *admission_, detail::RequestKind::Recovery, [&](auto &permit) {
    if (!CheckAuthShape(request->auth(), *reply)) return;
    if (!detail::NonzeroBytes(request->trade_id(), wire::kIdSize)) { Result(*reply, v1::RESULT_INVALID_REQUEST); return; }
    ReturnRefusedOffer(connection_info_, *recovery_, *admission_, request->auth(), permit);
    Session session(connection_info_, request->auth(), *recovery_, false, *admission_, permit);
    if (!session.authenticated) { session.Unauthenticated(*reply); return; }
    const auto snapshot = session.Snapshot(request->trade_id());
    if (snapshot.state() == v1::TRADE_NONE || snapshot.state() == v1::TRADE_QUEUED) {
      session.Publish(*reply, snapshot.state() == v1::TRADE_NONE ? v1::RESULT_NOT_FOUND : v1::RESULT_CONFLICT); return;
    }
    auto row = session.database.Parameters("SELECT encode(pk4,'hex'),encode(sha256,'hex') "
        "FROM dswt.payloads WHERE asset_id=$1::uuid", {HexBytes(snapshot.received_asset_id())});
    if (PQntuples(row.get()) != 1) throw std::runtime_error("delivery payload missing");
    *reply->mutable_trade() = snapshot;
    reply->mutable_pokemon()->set_pk4(UnhexBytes(PQgetvalue(row.get(), 0, 0)));
    reply->mutable_pokemon()->set_sha256(UnhexBytes(PQgetvalue(row.get(), 0, 1)));
    // Only a refused screening carries the name refusal. A room timeout also returns its asset.
    auto server_return = session.database.Parameters("SELECT 1 FROM dswt.trade_events WHERE save_id=$1::uuid "
        "AND trade_id=$2::uuid AND kind=4 AND operation_id IS NULL AND EXISTS "
        "(SELECT 1 FROM dswt.offer_screenings WHERE trade_id=$2::uuid AND refused)",
        {HexBytes(request->auth().save_id()), HexBytes(request->trade_id())});
    session.Publish(*reply, v1::RESULT_OK);
    if (reply->context().result() == v1::RESULT_OK && snapshot.delivery_kind() == v1::DELIVERY_RETURN &&
        PQntuples(server_return.get()) == 1)
      reply->mutable_context()->set_refusal(v1::REFUSAL_NAME);
    session.transaction.Commit();
  });
}

grpc::Status TradeService::Acknowledge(grpc::ServerContext *context, const v1::AcknowledgeRequest *request,
                                       v1::MutationReply *reply) {
  RpcTelemetry trace(Operation::Acknowledge, context, [reply] { return reply->context().result(); }, request->context().operation_id(), request->trade_id());
  return Guard(context, *reply, *admission_, detail::RequestKind::Recovery, [&](auto &permit) {
    if (!CheckAuthShape(request->context().auth(), *reply)) return;
    if (!MutationShape(request->context()) || !detail::NonzeroBytes(request->trade_id(), wire::kIdSize) ||
        !detail::NonzeroBytes(request->receipt_id(), wire::kIdSize) || request->delivered_sha256().size() != wire::kDigestSize ||
        request->applied_sha256().size() != wire::kDigestSize || request->applied_generation() == 0) {
      Result(*reply, v1::RESULT_INVALID_REQUEST); return;
    }
    std::string body = request->trade_id() + request->receipt_id() + request->delivered_sha256() + request->applied_sha256();
    detail::AppendUnsigned(body, request->applied_generation(), sizeof(std::uint64_t));
    const auto hash = detail::MutationHash(wire::kAcknowledge, request->context(), body);
    Session session(connection_info_, request->context().auth(), *recovery_, true, *admission_, permit);
    if (!session.Begin(request->context(), hash, *reply)) return;
    auto snapshot = session.Snapshot(request->trade_id());
    if ((snapshot.state() != v1::TRADE_MATCHED && snapshot.state() != v1::TRADE_RETURN_READY) ||
        snapshot.receipt_id() != request->receipt_id() || snapshot.received_sha256() != request->delivered_sha256()) {
      Rejected(session, request->context(), wire::kAcknowledge, hash, snapshot.state() == v1::TRADE_NONE ?
          v1::RESULT_NOT_FOUND : v1::RESULT_CONFLICT, *reply, snapshot); return;
    }
    const auto sequence = std::to_string(session.highwater + 1);
    session.database.Parameters("INSERT INTO dswt.acknowledgements VALUES "
        "($1::uuid,$2::uuid,$3::uuid,decode($4,'hex'),$5::numeric)",
        {HexBytes(request->receipt_id()), HexBytes(session.auth.save_id()), HexBytes(request->context().operation_id()),
         HexBytes(request->applied_sha256()), std::to_string(request->applied_generation())});
    session.database.Parameters("UPDATE dswt.offers SET state=4,last_event=$3::numeric "
        "WHERE trade_id=$1::uuid AND save_id=$2::uuid",
        {HexBytes(request->trade_id()), HexBytes(session.auth.save_id()), sequence});
    session.database.Parameters("UPDATE dswt.ownership SET location=3,last_event=$4::numeric "
        "WHERE asset_id=$1::uuid AND save_id=$2::uuid AND trade_id=$3::uuid",
        {HexBytes(snapshot.received_asset_id()), HexBytes(session.auth.save_id()), HexBytes(request->trade_id()), sequence});
    snapshot = session.Snapshot(request->trade_id());
    session.Record(request->context(), wire::kAcknowledge, hash, v1::RESULT_OK, v1::EVENT_ACKNOWLEDGED, snapshot);
    reply->set_operation_event(session.highwater + 1);
    *reply->mutable_outcome() = snapshot;
    session.Publish(*reply, v1::RESULT_OK, context);
  });
}

grpc::Status TradeService::Reconcile(grpc::ServerContext *context, const v1::ReconcileRequest *request,
                                     v1::ReconcileReply *reply) {
  RpcTelemetry trace(Operation::Reconcile, context, [reply] { return reply->context().result(); });
  return Guard(context, *reply, *admission_, detail::RequestKind::Recovery, [&](auto &permit) {
    if (!CheckAuthShape(request->auth(), *reply)) return;
    if (request->limit() == 0 || request->limit() > wire::kReconcileLimitMax) { Result(*reply, v1::RESULT_INVALID_REQUEST); return; }
    ReturnRefusedOffer(connection_info_, *recovery_, *admission_, request->auth(), permit);
    Session session(connection_info_, request->auth(), *recovery_, false, *admission_, permit);
    if (!session.authenticated) { session.Unauthenticated(*reply); return; }
    if (request->after_event() > session.highwater) { session.Publish(*reply, v1::RESULT_CURSOR_AHEAD); return; }
    auto rows = session.database.Parameters("SELECT sequence::text,kind,coalesce(replace(trade_id::text,'-',''),''),"
        "coalesce(replace(operation_id::text,'-',''),''),coalesce(replace(asset_id::text,'-',''),''),"
        "coalesce(encode(payload_sha256,'hex'),''),coalesce(replace(receipt_id::text,'-',''),''),state "
        "FROM dswt.trade_events AS events WHERE save_id=$1::uuid AND sequence>$2::numeric "
        "ORDER BY events.sequence LIMIT $3::integer",
        {HexBytes(session.auth.save_id()), std::to_string(request->after_event()), std::to_string(request->limit() + 1)});
    const auto expected = std::min<std::uint64_t>(request->limit() + 1, session.highwater - request->after_event());
    if (PQntuples(rows.get()) != static_cast<int>(expected)) throw std::runtime_error("event history incomplete");
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
      if (Unsigned(PQgetvalue(rows.get(), row, 0)) != request->after_event() + row + 1)
        throw std::runtime_error("event history gap");
    }
    reply->set_page_end(request->after_event());
    reply->set_has_more(PQntuples(rows.get()) > static_cast<int>(request->limit()));
    enum Column { Sequence, Kind, Trade, OperationId, Asset, Digest, Receipt, State };
    for (int row = 0; row < std::min(PQntuples(rows.get()), static_cast<int>(request->limit())); ++row) {
      auto *event = reply->add_events();
      event->set_sequence(Unsigned(PQgetvalue(rows.get(), row, Sequence)));
      event->set_kind(static_cast<v1::EventKind>(std::stoi(PQgetvalue(rows.get(), row, Kind))));
      event->set_trade_id(UnhexBytes(PQgetvalue(rows.get(), row, Trade)));
      event->set_operation_id(UnhexBytes(PQgetvalue(rows.get(), row, OperationId)));
      event->set_asset_id(UnhexBytes(PQgetvalue(rows.get(), row, Asset)));
      event->set_payload_sha256(UnhexBytes(PQgetvalue(rows.get(), row, Digest)));
      event->set_receipt_id(UnhexBytes(PQgetvalue(rows.get(), row, Receipt)));
      event->set_state(static_cast<v1::TradeState>(std::stoi(PQgetvalue(rows.get(), row, State))));
      reply->set_page_end(event->sequence());
    }
    session.Publish(*reply, v1::RESULT_OK);
    session.transaction.Commit();
  });
}

} // namespace dswt::server
