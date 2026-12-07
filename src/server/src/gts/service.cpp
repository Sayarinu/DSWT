#include "service.h"
#include "../gts_record.h"
#include "../postgres.h"
#include "codec.h"
#include "validation.h"
#include "dswt/server/http_limits.h"

extern "C" {
#include "wonder_trade/pokemon_codec.h"
}
#include <climits>
#include <ctime>
#include <stdexcept>

namespace dswt::server::gts {
namespace {
constexpr std::size_t kOfferLevel = 0xef, kPartyLevel = 0x8c;
constexpr std::size_t kValidationSignature = kRecord5Size + sizeof(std::uint32_t);
constexpr std::size_t kValidationLength = kValidationSignature + kReceiptBytes;
static_assert(kValidationLength + sizeof(std::uint32_t) == kWorkSize);
constexpr unsigned kWordBits = 16;
constexpr std::uint32_t kPartyMultiplier = 0x41c64e6d, kPartyIncrement = 0x6073;
constexpr std::size_t kSearchBytes = 7, kSearchMin = 3, kSearchMax = 4, kSearchCount = 6;
// Leave the gateway a second of its backend deadline for the rest of the request.
constexpr auto kArchiveWait = kBackendTimeout - std::chrono::seconds(1);
constexpr std::size_t kFriendKeyBytes = 8;
unsigned Byte(std::string_view s, std::size_t offset) { return static_cast<unsigned char>(s[offset]); }
std::uint32_t Little32(std::string_view s, std::size_t offset) {
  std::uint32_t value = 0;
  for (std::size_t i = 0; i < sizeof(value); ++i)
    value |= Byte(s, offset + i) << (i * CHAR_BIT);
  return value;
}
void Size(std::string_view payload, std::size_t expected) {
  if (payload.size() != expected)
    throw std::invalid_argument("wrong GTS operation length");
}
unsigned PartyLevel(std::string_view record) {
  // The party extension uses the personality as its own stream seed. Level
  // follows the four-byte battle status in both PK4 and PK5.
  auto state = Little32(record, 0);
  for (std::size_t i = kCore; i <= kPartyLevel; i += 2)
    state = kPartyMultiplier * state + kPartyIncrement;
  return Byte(record, kPartyLevel) ^ ((state >> kWordBits) & UCHAR_MAX);
}

grpc::Status Upload(GtsStore &store, const SubmissionValidator &validate, GtsProfile owner,
                    const v1::GtsRequest &request, v1::GtsReply &reply, std::string_view receipt_key) {
  const auto &payload = request.payload();
  const bool post = request.operation() == v1::GTS_POST, four = owner.generation == GtsGeneration::Four;
  const auto record_size = four ? kRecord4Size : kRecord5Size;
  Size(payload, four ? record_size + (post ? 0 : sizeof(owner.pid)) : kWorkSize);
  const auto target = post && four ? 0 : Little32(payload, record_size);
  if ((post && target) || (!post && !target) ||
      (!four && Little32(payload, kValidationLength) != kReceiptBytes))
    throw std::invalid_argument("invalid GTS upload fields");
  std::array<unsigned char, WT_POKEMON_SIZE> core{};
  if (WtPokemon_Decode(reinterpret_cast<const unsigned char *>(payload.data()), core.data()) ||
      PartyLevel(payload) != Byte(payload, kOfferLevel))
    throw std::invalid_argument("invalid GTS party");
  GtsUpload upload{payload.substr(0, record_size), {reinterpret_cast<const char *>(core.data()), core.size()}, 0};
  Check(owner.generation, upload);
  if (!four && !MatchesReceipt(receipt_key, upload.core, std::string_view(payload).substr(kValidationSignature, kReceiptBytes))) {
    reply.set_body(Reply(CannotBeOffered));
    return grpc::Status::OK;
  }
  const auto format = four ? PokemonFormat::PK4 : PokemonFormat::PK5;
  const auto decision = validate(core, format);
  if (decision.verdict == LegalityVerdict::Busy)
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "validator busy"};
  if (decision.verdict == LegalityVerdict::Unavailable)
    return {grpc::StatusCode::UNAVAILABLE, "validator unavailable"};
  const auto sender = Destination(owner.generation, GameVersion(owner.generation, upload.record));
  if (decision.verdict != LegalityVerdict::Legal || (decision.destinations & sender) != sender) {
    reply.set_body(Reply(CannotBeOffered));
  } else {
    upload.destinations = decision.destinations;
    reply.set_body(post ? store.Post(owner, upload) : store.Exchange(owner, target, upload));
  }
  return grpc::Status::OK;
}
} // namespace

Service::Service(std::string connection, RecoveryBarrier barrier, SubmissionValidator validate)
    : store_(connection, std::move(barrier), kArchiveWait), validate_(std::move(validate)),
      connection_(std::move(connection)) {}

std::string Service::LoginReceiptKey(const v1::GtsRequest &request) const {
  detail::Database db(connection_);
  // A GTS login names the console and family but not the save. It is stored on the
  // console's profile for the family code, which stands for each of its saves here.
  // Black and White ask for their service token before a last login with no save
  // code, so the receipt key is the one on the newest login holding a token.
  auto row = db.Parameters("SELECT l.receipt_key FROM dswt.wfc_profiles p JOIN dswt.wfc_profiles s "
                           "ON s.userid=p.userid AND (s.profileid=p.profileid OR s.gsbrcd=left(p.gsbrcd,4)) "
                           "JOIN dswt.wfc_login_addresses l ON l.profileid=s.profileid "
                           "WHERE p.profileid=$1::bigint AND l.address=$2::inet AND l.expires_at > clock_timestamp() "
                           "ORDER BY l.service_token_hash IS NULL,l.logged_in_at DESC,l.profileid LIMIT 1",
                           {std::to_string(request.pid()), request.client_address()});
  return PQntuples(row.get()) ? PQgetvalue(row.get(), 0, 0) : "";
}

grpc::Status Service::Validate(grpc::ServerContext *, const v1::GtsValidationRequest *request,
                               v1::GtsValidationReply *reply) {
  if (!ValidServiceToken(request->service_token()) || request->party().size() != kPk5Party)
    return {grpc::StatusCode::INVALID_ARGUMENT, "invalid validation request"};
  try {
    detail::Database db(connection_);
    auto login = db.Parameters("SELECT profileid,receipt_key FROM dswt.wfc_login_addresses "
                               "WHERE service_token_hash=sha256(convert_to($1,'UTF8')) AND address=$2::inet "
                               "AND expires_at>clock_timestamp()", {request->service_token(), request->client_address()});
    if (!PQntuples(login.get()))
      return {grpc::StatusCode::PERMISSION_DENIED, "active service login required"};
    auto player = validation_players_.Acquire(PQgetvalue(login.get(), 0, 0));
    if (!player)
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "validation rate limit"};
    std::array<unsigned char, WT_POKEMON_SIZE> core{};
    if (WtPokemon_Decode(reinterpret_cast<const unsigned char *>(request->party().data()), core.data()))
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid PK5 checksum"};
    const auto decision = validate_(core, PokemonFormat::PK5);
    if (decision.verdict == LegalityVerdict::Busy)
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "validator busy"};
    if (decision.verdict == LegalityVerdict::Unavailable)
      return {grpc::StatusCode::UNAVAILABLE, "validator unavailable"};
    if (decision.verdict == LegalityVerdict::Legal)
      reply->set_receipt(SignCore(PQgetvalue(login.get(), 0, 1),
                                  {reinterpret_cast<const char *>(core.data()), core.size()}));
    return grpc::Status::OK;
  } catch (const std::exception &) {
    return {grpc::StatusCode::UNAVAILABLE, "validation unavailable"};
  }
}

grpc::Status Service::Perform(grpc::ServerContext *, const v1::GtsRequest *request, v1::GtsReply *reply) {
  try {
    GtsProfile owner{request->pid(), static_cast<GtsGeneration>(request->generation())};
    Check(owner);
    const auto receipt_key = LoginReceiptKey(*request);
    if (receipt_key.empty())
      return {grpc::StatusCode::PERMISSION_DENIED, "WFC login required"};
    if (request->operation() == v1::GTS_CHALLENGE)
      return grpc::Status::OK;
    const auto now = std::time(nullptr);
    const auto issued = request->challenge_unix_seconds();
    if (issued <= 0 || issued > now || now - issued > kMaxAgeSeconds)
      throw std::invalid_argument("expired GTS request");
    const bool five = owner.generation == GtsGeneration::Five;
    const auto &data = request->payload();
    switch (request->operation()) {
    case v1::GTS_INFO:
      Size(data, 0);
      reply->set_body(Reply(Success));
      break;
    case v1::GTS_PROFILE:
      Size(data, kProfileSize);
      store_.SetProfile(owner, data);
      reply->set_body(std::string(2 * sizeof(std::uint32_t), '\0'));
      break;
    case v1::GTS_POST:
    case v1::GTS_EXCHANGE:
      return Upload(store_, validate_, owner, *request, *reply, receipt_key);
    case v1::GTS_POST_FINISH:
    case v1::GTS_EXCHANGE_FINISH:
      Size(data, kFriendKeyBytes);
      reply->set_body(request->operation() == v1::GTS_POST_FINISH
                          ? store_.PostFinish(owner, issued + kMaxAgeSeconds)
                          : store_.ExchangeFinish(owner, issued + kMaxAgeSeconds));
      break;
    case v1::GTS_SEARCH: {
      if (data.size() != kSearchBytes + 1)
        Size(data, kSearchBytes);
      const auto *p = reinterpret_cast<const unsigned char *>(data.data());
      GtsCriteria criteria{static_cast<std::uint16_t>(p[0] | (p[1] << CHAR_BIT)), p[2], p[kSearchMin],
                           p[kSearchMax]};
      std::string body = five ? Reply(Success) : "";
      for (const auto &record :
           store_.Search(owner, criteria, data.size() > kSearchBytes ? p[kSearchBytes] : 0, p[kSearchCount]))
        body += record;
      reply->set_body(std::move(body));
      break;
    }
    case v1::GTS_RESULT:
      Size(data, five ? kWorkSize : 0);
      reply->set_body(store_.Result(owner));
      break;
    case v1::GTS_GET:
      Size(data, five ? kWorkSize : 0);
      reply->set_body(store_.Get(owner));
      break;
    case v1::GTS_DELETE:
      Size(data, five ? kWorkSize : 0);
      reply->set_body(store_.Delete(owner));
      break;
    case v1::GTS_RETURN:
      Size(data, 0);
      reply->set_body(store_.Return(owner));
      break;
    default:
      throw std::invalid_argument("unknown GTS operation");
    }
    return grpc::Status::OK;
  } catch (const std::invalid_argument &) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "invalid GTS request"};
  } catch (const std::exception &) {
    return {grpc::StatusCode::UNAVAILABLE, "GTS service unavailable"};
  }
}
} // namespace dswt::server::gts
