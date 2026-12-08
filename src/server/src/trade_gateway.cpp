#include <climits>
#include "dswt/server/http_limits.h"
#include "dswt/server/trade_gateway.h"

#include "trade_encoding.h"
#include "dswt/server/wire_layout.h"
#include "trade.grpc.pb.h"
#include "dswt/server/telemetry.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <stdexcept>

namespace dswt::server {
namespace {

class InvalidFrame : public std::runtime_error {
public:
  InvalidFrame() : std::runtime_error("invalid frame") {}
};

void Require(bool condition) {
  if (!condition) throw std::runtime_error("invalid backend reply");
}

std::uint64_t Number(std::string_view bytes, std::size_t offset, std::size_t size) {
  if (size > sizeof(std::uint64_t) || offset > bytes.size() || size > bytes.size() - offset) throw InvalidFrame();
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < size; ++i)
    value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i])) << (CHAR_BIT * i);
  return value;
}

struct Frame {
  unsigned char version;
  unsigned char operation;
  std::string request_id;
  v1::Credentials auth;
  std::uint64_t counter;
  std::string_view body;
  v1::FriendRequest room;

  bool CustomSubmit() const { return operation == wire::kSubmit && version >= wire::kVersionCustom; }
  std::string SubmitDigest() const {
    if (CustomSubmit()) return detail::HashBytes(body.substr(wire::kSubmitPokemon, wire::kPk4Size));
    return std::string(body.substr(wire::kSubmitDigest, wire::kDigestSize));
  }

  v1::MutationContext Mutation() const {
    v1::MutationContext context;
    *context.mutable_auth() = auth;
    context.set_operation_id(request_id);
    context.set_counter(counter);
    return context;
  }
};

v1::FriendRequest FriendCommand(const Frame &f) {
  v1::FriendRequest r;
  *r.mutable_context() = f.Mutation();
  constexpr std::size_t action_size = sizeof(std::uint8_t), mode_size = sizeof(std::uint8_t);
  constexpr std::size_t slot_size = sizeof(std::uint8_t), level_size = sizeof(std::uint8_t);
  constexpr auto prefix = action_size + wire::kFriendCodeSize;
  constexpr auto enrollment = wire::kFriendTrainerSize + mode_size;
  constexpr std::size_t sizes[] = {0, action_size + enrollment, prefix + enrollment,
      prefix + slot_size + level_size + wire::kPk4Size, prefix, prefix, action_size};
  const auto action = Number(f.body, 0, action_size);
  if (action < v1::FRIEND_CREATE || action > v1::FRIEND_RECOVER || f.body.size() != sizes[action]) throw InvalidFrame();
  r.set_action(static_cast<v1::FriendAction>(action));
  if (action != v1::FRIEND_CREATE && action != v1::FRIEND_RECOVER) {
    auto code = f.body.substr(action_size, wire::kFriendCodeSize);
    r.set_code(std::string(code));
  }
  if (action == v1::FRIEND_CREATE || action == v1::FRIEND_JOIN) {
    const auto mode = Number(f.body, f.body.size() - mode_size, mode_size);
    if (mode > 1) throw InvalidFrame();
    r.set_allow_custom(mode != 0);
    r.set_trainer(std::string(f.body.substr(f.body.size() - enrollment, wire::kFriendTrainerSize)));
  } else if (action == v1::FRIEND_OFFER) {
    r.set_slot(Number(f.body, prefix, slot_size));
    r.set_level(Number(f.body, prefix + slot_size, level_size));
    r.set_preview(std::string(f.body.substr(prefix + slot_size + level_size)));
  }
  return r;
}

Frame Decode(std::string_view packet) {
  if (packet.size() < wire::kRequestHeaderSize || packet.size() > wire::kMaxPacket ||
      packet.substr(0, wire::kMagic.size() - 1) != wire::kMagic.substr(0, wire::kMagic.size() - 1) ||
      packet[wire::kMagic.size() - 1] < wire::kMagic.back() || packet[wire::kMagic.size() - 1] > wire::kVersionFriend ||
      Number(packet, wire::kRequestBodyLength, 2) != packet.size() - wire::kRequestHeaderSize) throw InvalidFrame();
  Frame frame{static_cast<unsigned char>(packet[wire::kMagic.size() - 1]), static_cast<unsigned char>(packet[wire::kRequestOperation]),
              std::string(packet.substr(wire::kRequestId, wire::kIdSize)), {}, Number(packet, wire::kRequestCounter, sizeof(std::uint64_t)),
              packet.substr(wire::kRequestHeaderSize), {}};
  frame.auth.set_save_id(std::string(packet.substr(wire::kRequestSaveId, wire::kIdSize)));
  frame.auth.set_credential(std::string(packet.substr(wire::kRequestCredential, wire::kCredentialSize)));
  frame.auth.set_server_returns(frame.version >= wire::kVersionServerReturns);
  const bool enroll = frame.operation == wire::kEnroll;
  bool room_write = false;
  if (frame.operation == wire::kFriend) {
    if (frame.version != wire::kVersionFriend) throw InvalidFrame();
    frame.room = FriendCommand(frame);
    if (!detail::FriendShape(frame.room)) throw InvalidFrame();
    room_write = detail::FriendWrites(frame.room.action());
  } else if (frame.version >= wire::kVersionCustom && frame.operation != wire::kSubmit) throw InvalidFrame();
  const bool mutation = room_write || frame.operation == wire::kSubmit || frame.operation == wire::kCancel || frame.operation == wire::kAcknowledge;
  if (frame.operation < wire::kEnroll || frame.operation > wire::kFriend || !detail::NonzeroBytes(frame.request_id, wire::kIdSize) ||
      !detail::NonzeroBytes(frame.auth.credential(), wire::kCredentialSize) ||
      enroll == detail::NonzeroBytes(frame.auth.save_id(), wire::kIdSize) ||
      mutation != (frame.counter != 0) || frame.counter == std::numeric_limits<std::uint64_t>::max()) throw InvalidFrame();
  constexpr std::size_t sizes[] = {0, 0, wire::kSubmitSize, wire::kTradeRequestSize, wire::kTradeRequestSize,
                                   wire::kTradeRequestSize, wire::kAckSize, wire::kReconcileSize};
  if (frame.operation == wire::kFriend) return frame;
  if (frame.CustomSubmit()) {
    if (frame.operation != wire::kSubmit || frame.body.size() != (frame.version == wire::kVersionFriend ? wire::kSubmitFriendSize : wire::kSubmitCustomSize) ||
        (frame.version == wire::kVersionFriend && !detail::FriendCode(frame.body.substr(wire::kSubmitCustomSize))) ||
        Number(frame.body, wire::kSubmitAllowCustom, 1) > 1) throw InvalidFrame();
  } else if (enroll) {
    if (frame.body.size() < wire::kEnrollHints || frame.body.size() > wire::kEnrollHints + wire::kEnrollHintsMax ||
        Number(frame.body, wire::kEnrollHintLength, 1) != frame.body.size() - wire::kEnrollHints) throw InvalidFrame();
  } else if (frame.body.size() != sizes[frame.operation]) throw InvalidFrame();
  // Cancel, Collect and Acknowledge bodies all start with the trade ID.
  if ((frame.operation == wire::kCancel || frame.operation == wire::kCollect || frame.operation == wire::kAcknowledge) &&
      !detail::NonzeroBytes(frame.body.substr(wire::kAckTrade, wire::kIdSize), wire::kIdSize)) throw InvalidFrame();
  if (frame.operation == wire::kSubmit && Number(frame.body, wire::kSubmitGeneration, sizeof(std::uint64_t)) == 0) throw InvalidFrame();
  if (frame.operation == wire::kAcknowledge && (!detail::NonzeroBytes(frame.body.substr(wire::kAckReceipt, wire::kIdSize), wire::kIdSize) ||
      Number(frame.body, wire::kAckGeneration, sizeof(std::uint64_t)) == 0)) throw InvalidFrame();
  if (frame.operation == wire::kReconcile && (Number(frame.body, wire::kReconcileLimit, 1) < 1 ||
      Number(frame.body, wire::kReconcileLimit, 1) > wire::kReconcileLimitMax)) throw InvalidFrame();
  return frame;
}

bool Known(const google::protobuf::Message &message) {
  return message.GetReflection()->GetUnknownFields(message).empty();
}

std::string Snapshot(const v1::TradeSnapshot &snapshot, std::uint64_t highwater) {
  Require(Known(snapshot));
  const auto state = snapshot.state();
  const auto kind = snapshot.delivery_kind();
  Require(state >= v1::TRADE_NONE && state <= v1::TRADE_ACKNOWLEDGED && kind >= v1::DELIVERY_NONE && kind <= v1::DELIVERY_RETURN);
  const bool no_delivery = snapshot.received_asset_id().empty() && snapshot.received_sha256().empty() && snapshot.receipt_id().empty();
  if (state == v1::TRADE_NONE) {
    Require(snapshot.trade_id().empty() && snapshot.offered_asset_id().empty() && snapshot.offered_sha256().empty() &&
        snapshot.last_event() == 0 && kind == v1::DELIVERY_NONE && no_delivery);
  } else {
    Require(detail::NonzeroBytes(snapshot.trade_id(), wire::kIdSize) && detail::NonzeroBytes(snapshot.offered_asset_id(), wire::kIdSize) &&
        snapshot.offered_sha256().size() == wire::kDigestSize && snapshot.last_event() > 0 && snapshot.last_event() <= highwater);
    if (state == v1::TRADE_QUEUED) Require(kind == v1::DELIVERY_NONE && no_delivery);
    else {
      Require(detail::NonzeroBytes(snapshot.received_asset_id(), wire::kIdSize) && snapshot.received_sha256().size() == wire::kDigestSize &&
          detail::NonzeroBytes(snapshot.receipt_id(), wire::kIdSize) && kind != v1::DELIVERY_NONE);
      Require(state != v1::TRADE_MATCHED || kind == v1::DELIVERY_MATCH);
      Require(state != v1::TRADE_RETURN_READY || kind == v1::DELIVERY_RETURN);
      if (kind == v1::DELIVERY_RETURN) Require(snapshot.received_asset_id() == snapshot.offered_asset_id() &&
          snapshot.received_sha256() == snapshot.offered_sha256());
      else Require(snapshot.received_asset_id() != snapshot.offered_asset_id());
    }
  }
  return detail::EncodeOutcome(0, snapshot).substr(wire::kOutcomeSnapshot);
}

// Only a client that accepts server returns gets a CANCELLED event without an operation.
std::string Event(const v1::TradeEvent &event, bool server_returns) {
  Require(Known(event) && event.kind() >= v1::EVENT_ENROLLED && event.kind() <= v1::EVENT_REJECTED);
  const auto kind = event.kind();
  Require(event.state() >= v1::TRADE_NONE && event.state() <= v1::TRADE_ACKNOWLEDGED);
  if (kind == v1::EVENT_ENROLLED) {
    Require(event.sequence() == 1 && event.state() == v1::TRADE_NONE && event.trade_id().empty() && event.operation_id().empty() &&
        event.asset_id().empty() && event.payload_sha256().empty() && event.receipt_id().empty());
  } else {
    Require(event.sequence() > 1);
    if (kind == v1::EVENT_REJECTED) {
      Require(detail::NonzeroBytes(event.operation_id(), wire::kIdSize) && event.asset_id().empty() && event.receipt_id().empty() &&
          (event.payload_sha256().empty() || event.payload_sha256().size() == wire::kDigestSize));
      Require(event.trade_id().empty() ? event.state() == v1::TRADE_NONE :
          detail::NonzeroBytes(event.trade_id(), wire::kIdSize) && event.state() != v1::TRADE_NONE);
    } else {
      Require(detail::NonzeroBytes(event.trade_id(), wire::kIdSize) && detail::NonzeroBytes(event.asset_id(), wire::kIdSize) && event.payload_sha256().size() == wire::kDigestSize);
      Require(kind == v1::EVENT_MATCHED || (kind == v1::EVENT_CANCELLED && server_returns && event.operation_id().empty()) ?
          event.operation_id().empty() : detail::NonzeroBytes(event.operation_id(), wire::kIdSize));
      Require(kind == v1::EVENT_SUBMITTED ? event.receipt_id().empty() : detail::NonzeroBytes(event.receipt_id(), wire::kIdSize));
      Require(event.state() == static_cast<v1::TradeState>(kind - 1));
    }
  }
  std::string bytes;
  detail::AppendUnsigned(bytes, event.sequence(), sizeof(std::uint64_t));
  bytes += static_cast<char>(kind);
  for (const auto &field : {std::pair{&event.trade_id(), wire::kIdSize}, std::pair{&event.operation_id(), wire::kIdSize},
       std::pair{&event.asset_id(), wire::kIdSize}, std::pair{&event.payload_sha256(), wire::kDigestSize},
       std::pair{&event.receipt_id(), wire::kIdSize}})
    bytes += field.first->empty() ? std::string(field.second, '\0') : *field.first;
  bytes += static_cast<char>(event.state());
  Require(bytes.size() == wire::kEventSize);
  return bytes;
}

std::string Envelope(const Frame &frame, const v1::ReplyContext &context, const std::string &body) {
  Require(Known(context) && context.result() >= v1::RESULT_OK && context.result() <= v1::RESULT_UNAVAILABLE);
  Require((context.next_counter() == 0) == (context.event_highwater() == 0));
  if (context.result() == v1::RESULT_OK) Require(context.next_counter() > 0 && context.event_highwater() > 0);
  else Require(body.empty());
  if (context.result() == v1::RESULT_UNAUTHENTICATED || context.result() == v1::RESULT_PROCESSING)
    Require(context.next_counter() == 0 && context.event_highwater() == 0);
  std::string bytes(wire::kMagic.substr(0, wire::kMagic.size() - 1));
  bytes += static_cast<char>(frame.version);
  bytes += static_cast<char>(frame.operation);
  detail::AppendUnsigned(bytes, body.size(), 2);
  bytes += frame.request_id;
  detail::AppendUnsigned(bytes, context.result(), 2);
  // Only a refused Submit or a server return's Collect says why, and an
  // UNAUTHENTICATED reply says when the save is unknown here. Earlier clients
  // require zero here and show their generic message.
  Require(context.refusal() >= v1::REFUSAL_UNSPECIFIED && context.refusal() <= v1::REFUSAL_UNKNOWN_SAVE);
  const bool unknown = context.refusal() == v1::REFUSAL_UNKNOWN_SAVE;
  Require(!unknown || context.result() == v1::RESULT_UNAUTHENTICATED);
  const bool refusal = frame.version >= wire::kVersionRefusalReason &&
      (unknown ||
       (frame.operation == wire::kSubmit && context.result() == v1::RESULT_ILLEGAL_POKEMON) ||
       (frame.operation == wire::kCollect && context.result() == v1::RESULT_OK));
  Require(refusal || context.refusal() == v1::REFUSAL_UNSPECIFIED || frame.version < wire::kVersionRefusalReason);
  detail::AppendUnsigned(bytes, refusal ? context.refusal() : 0, 2);
  detail::AppendUnsigned(bytes, context.next_counter(), sizeof(std::uint64_t));
  detail::AppendUnsigned(bytes, context.event_highwater(), sizeof(std::uint64_t));
  Require(bytes.size() == wire::kReplyHeaderSize);
  bytes += body;
  Require(bytes.size() <= wire::kMaxPacket);
  return bytes;
}

template <typename Reply, typename Encode>
GatewayReply Finish(const Frame &frame, const grpc::Status &status, const Reply &reply, unsigned &observed, Encode encode) {
  if (!status.ok()) return {};
  Require(reply.ByteSizeLong() <= wire::kMaxPacket && Known(reply) && reply.has_context());
  std::string body;
  if (reply.context().result() == v1::RESULT_OK) body = encode(reply);
  else {
    auto extra = reply;
    extra.clear_context();
    Require(extra.ByteSizeLong() == 0);
  }
  auto packet = Envelope(frame, reply.context(), body);
  observed = reply.context().result();
  return {GatewayReply::Status::Ok, std::move(packet)};
}

std::string Outcome(const Frame &frame, const v1::MutationReply &reply) {
  Require(reply.has_outcome() && reply.operation_event() > 0 && reply.operation_event() <= reply.context().event_highwater() &&
      reply.operation_event() == reply.outcome().last_event() && reply.context().next_counter() > frame.counter);
  const auto expected = frame.operation == wire::kSubmit ? v1::TRADE_QUEUED
      : frame.operation == wire::kCancel ? v1::TRADE_RETURN_READY : v1::TRADE_ACKNOWLEDGED;
  Require(reply.outcome().state() == expected);
  if (frame.operation == wire::kSubmit) Require(reply.outcome().offered_sha256() == frame.SubmitDigest());
  else Require(reply.outcome().trade_id() == frame.body.substr(wire::kAckTrade, wire::kIdSize));
  if (frame.operation == wire::kAcknowledge) Require(reply.outcome().receipt_id() == frame.body.substr(wire::kAckReceipt, wire::kIdSize) &&
      reply.outcome().received_sha256() == frame.body.substr(wire::kAckDeliveredDigest, wire::kDigestSize));
  std::string bytes;
  detail::AppendUnsigned(bytes, reply.operation_event(), sizeof(std::uint64_t));
  return bytes + Snapshot(reply.outcome(), reply.context().event_highwater());
}

} // namespace

struct TradeGateway::Impl {
  std::unique_ptr<v1::SaveIdentity::Stub> identities;
  std::unique_ptr<v1::WonderTrade::Stub> trades;
  explicit Impl(const std::shared_ptr<grpc::Channel> &channel)
      : identities(v1::SaveIdentity::NewStub(channel)), trades(v1::WonderTrade::NewStub(channel)) {}
};

TradeGateway::TradeGateway(std::shared_ptr<grpc::Channel> channel) : impl_(std::make_unique<Impl>(channel)) {}
TradeGateway::~TradeGateway() = default;

GatewayReply TradeGateway::Exchange(std::string_view packet, grpc::ClientContext &context) {
  try {
    const auto frame = Decode(packet);
    unsigned observed = 0;
    const bool mutation = frame.operation == wire::kEnroll || frame.operation == wire::kSubmit ||
        frame.operation == wire::kCancel || frame.operation == wire::kAcknowledge ||
        (frame.operation == wire::kFriend && detail::FriendWrites(frame.room.action()));
    const auto trade = frame.operation >= wire::kStatus && frame.operation <= wire::kAcknowledge
        ? frame.body.substr(wire::kAckTrade, wire::kIdSize) : std::string_view{};
    RpcTelemetry trace(static_cast<Operation>(frame.operation), nullptr, [&] { return observed; },
                       mutation ? std::string_view(frame.request_id) : std::string_view{}, trade, frame.request_id);
    context.AddMetadata("x-dswt-request-id-bin", frame.request_id);
    context.set_deadline(std::min(context.deadline(), std::chrono::system_clock::now() + kBackendTimeout));
    if (frame.operation == wire::kEnroll) {
      v1::EnrollRequest request;
      request.set_enrollment_id(frame.request_id);
      request.set_credential(frame.auth.credential());
      request.set_client_build(Number(frame.body, wire::kEnrollBuild, sizeof(std::uint32_t)));
      request.set_hints(std::string(frame.body.substr(wire::kEnrollHints)));
      v1::EnrollReply reply;
      const auto status = impl_->identities->Enroll(&context, request, &reply);
      return Finish(frame, status, reply, observed, [](const auto &value) {
        Require(detail::NonzeroBytes(value.save_id(), wire::kIdSize));
        return value.save_id();
      });
    }
    if (frame.operation == wire::kFriend) {
      v1::FriendReply reply;
      const auto status = impl_->trades->Friend(&context, frame.room, &reply);
      return Finish(frame, status, reply, observed, [&](const auto &value) {
        Require(detail::FriendViewShape(value.view(), frame.room));
        return value.view();
      });
    }
    if (frame.operation == wire::kSubmit) {
      v1::SubmitRequest request;
      *request.mutable_context() = frame.Mutation();
      request.set_escrow_generation(Number(frame.body, wire::kSubmitGeneration, sizeof(std::uint64_t)));
      request.mutable_pokemon()->set_pk4(std::string(frame.body.substr(wire::kSubmitPokemon, wire::kPk4Size)));
      request.mutable_pokemon()->set_sha256(frame.SubmitDigest());
      if (frame.version == wire::kVersionFriend) request.set_friend_code(std::string(frame.body.substr(wire::kSubmitCustomSize)));
      request.set_allow_custom(frame.CustomSubmit() && frame.body[wire::kSubmitAllowCustom] != 0);
      v1::MutationReply reply;
      const auto status = impl_->trades->Submit(&context, request, &reply);
      return Finish(frame, status, reply, observed, [&](const auto &value) { return Outcome(frame, value); });
    }
    if (frame.operation == wire::kStatus) {
      v1::StatusRequest request;
      *request.mutable_auth() = frame.auth;
      if (detail::NonzeroBytes(frame.body, wire::kIdSize)) request.set_trade_id(std::string(frame.body));
      v1::StatusReply reply;
      const auto status = impl_->trades->Status(&context, request, &reply);
      return Finish(frame, status, reply, observed, [&](const auto &value) {
        Require(value.has_trade());
        if (detail::NonzeroBytes(frame.body, wire::kIdSize)) Require(value.trade().trade_id() == frame.body);
        return Snapshot(value.trade(), value.context().event_highwater());
      });
    }
    if (frame.operation == wire::kCancel) {
      v1::CancelRequest request;
      *request.mutable_context() = frame.Mutation();
      request.set_trade_id(std::string(frame.body));
      v1::MutationReply reply;
      const auto status = impl_->trades->Cancel(&context, request, &reply);
      return Finish(frame, status, reply, observed, [&](const auto &value) { return Outcome(frame, value); });
    }
    if (frame.operation == wire::kCollect) {
      v1::CollectRequest request;
      *request.mutable_auth() = frame.auth;
      request.set_trade_id(std::string(frame.body));
      v1::CollectReply reply;
      const auto status = impl_->trades->Collect(&context, request, &reply);
      return Finish(frame, status, reply, observed, [&](const auto &value) {
        Require(value.has_trade() && value.trade().state() >= v1::TRADE_MATCHED && value.has_pokemon() && Known(value.pokemon()) &&
            detail::CanonicalShape(value.pokemon().pk4()) && detail::HashBytes(value.pokemon().pk4()) == value.pokemon().sha256() &&
            value.pokemon().sha256() == value.trade().received_sha256());
        Require(value.trade().trade_id() == frame.body);
        return Snapshot(value.trade(), value.context().event_highwater()) + value.pokemon().pk4();
      });
    }
    if (frame.operation == wire::kAcknowledge) {
      v1::AcknowledgeRequest request;
      *request.mutable_context() = frame.Mutation();
      request.set_trade_id(std::string(frame.body.substr(wire::kAckTrade, wire::kIdSize)));
      request.set_receipt_id(std::string(frame.body.substr(wire::kAckReceipt, wire::kIdSize)));
      request.set_delivered_sha256(std::string(frame.body.substr(wire::kAckDeliveredDigest, wire::kDigestSize)));
      request.set_applied_sha256(std::string(frame.body.substr(wire::kAckAppliedDigest, wire::kDigestSize)));
      request.set_applied_generation(Number(frame.body, wire::kAckGeneration, sizeof(std::uint64_t)));
      v1::MutationReply reply;
      const auto status = impl_->trades->Acknowledge(&context, request, &reply);
      return Finish(frame, status, reply, observed, [&](const auto &value) { return Outcome(frame, value); });
    }
    v1::ReconcileRequest request;
    *request.mutable_auth() = frame.auth;
    request.set_after_event(Number(frame.body, wire::kReconcileAfter, sizeof(std::uint64_t)));
    request.set_limit(Number(frame.body, wire::kReconcileLimit, 1));
    v1::ReconcileReply reply;
    const auto status = impl_->trades->Reconcile(&context, request, &reply);
    return Finish(frame, status, reply, observed, [&](const auto &value) {
      Require(value.events_size() <= static_cast<int>(request.limit()) && value.context().event_highwater() >= request.after_event() &&
          static_cast<std::uint64_t>(value.events_size()) <= value.context().event_highwater() - request.after_event());
      auto sequence = request.after_event();
      std::string events;
      for (const auto &event : value.events()) { Require(event.sequence() == ++sequence); events += Event(event, frame.auth.server_returns()); }
      Require(value.page_end() == sequence && value.has_more() == (sequence < value.context().event_highwater()) &&
          (!value.has_more() || value.events_size() == static_cast<int>(request.limit())));
      std::string bytes;
      bytes += static_cast<char>(value.events_size()); bytes += static_cast<char>(value.has_more());
      detail::AppendUnsigned(bytes, sequence, sizeof(std::uint64_t));
      return bytes + events;
    });
  } catch (const InvalidFrame &) {
    Telemetry::Global().Record(Operation::Invalid, v1::RESULT_INVALID_REQUEST, std::chrono::microseconds(0));
    return {GatewayReply::Status::Invalid, {}};
  } catch (const std::exception &) {
    return {};
  }
}

} // namespace dswt::server
