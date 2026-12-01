#include "gateway.h"
#include "../gts_record.h"
#include "codec.h"
#include "validation.h"
#include "dswt/server/telemetry.h"
#include "trade.pb.h"

#include <boost/beast/core/string.hpp>
#include <charconv>
#include <ctime>

namespace dswt::server::gts {
namespace http = boost::beast::http;
namespace {
constexpr std::string_view kGen4 = "/pokemondpds/", kGen5 = "/syachi2ds/web/";
constexpr std::size_t kMaxTarget = 768;
struct Route {
  std::string_view path;
  v1::GtsOperation rpc;
  Operation metric;
};
constexpr Route routes[] = {
    {"worldexchange/info.asp", v1::GTS_INFO, Operation::GtsInfo},
    {"common/setProfile.asp", v1::GTS_PROFILE, Operation::GtsProfile},
    {"worldexchange/post.asp", v1::GTS_POST, Operation::GtsPost},
    {"worldexchange/post_finish.asp", v1::GTS_POST_FINISH, Operation::GtsPostFinish},
    {"worldexchange/search.asp", v1::GTS_SEARCH, Operation::GtsSearch},
    {"worldexchange/result.asp", v1::GTS_RESULT, Operation::GtsResult},
    {"worldexchange/get.asp", v1::GTS_GET, Operation::GtsGet},
    {"worldexchange/delete.asp", v1::GTS_DELETE, Operation::GtsDelete},
    {"worldexchange/return.asp", v1::GTS_RETURN, Operation::GtsReturn},
    {"worldexchange/exchange.asp", v1::GTS_EXCHANGE, Operation::GtsExchange},
    {"worldexchange/exchange_finish.asp", v1::GTS_EXCHANGE_FINISH, Operation::GtsExchangeFinish},
};
unsigned Outcome(std::string_view body) {
  if (body.size() == 2 && body[1] == 0) {
    if (body[0] == CannotBeOffered)
      return v1::RESULT_ILLEGAL_POKEMON;
    if (body[0] == Unavailable)
      return v1::RESULT_CONFLICT;
    if (body[0] == Empty)
      return v1::RESULT_NOT_FOUND;
  }
  return v1::RESULT_OK;
}
} // namespace

std::optional<HttpServices::Address> ForwardedPeer(const HttpServices::Request &req, const HttpServices::Address &peer) {
  constexpr char header[] = "X-DSWT-Peer";
  if (!peer.is_loopback() || req.count(header) != 1 || req[header].find('%') != req[header].npos)
    return {};
  boost::system::error_code error;
  const auto address = boost::asio::ip::make_address(std::string(req[header]), error);
  if (error) return {};
  return address;
}

Gateway::Gateway(const GtsConfig &config) : host_("gamestats2.gs." + config.domain),
    validation_host_("vld." + config.domain), key_(NewChallengeKey(config.challenge_key)) {
  grpc::ChannelArguments limits;
  limits.SetMaxSendMessageSize(kGrpcMessageLimit);
  limits.SetMaxReceiveMessageSize(kGrpcMessageLimit);
  backend_ = v1::GtsService::NewStub(
      grpc::CreateCustomChannel(config.target, grpc::InsecureChannelCredentials(), limits));
}

HttpServices::Response Gateway::Handle(const HttpServices::Request &req, grpc::ClientContext &context,
                                       const HttpServices::Address &address) {
  const auto start = std::chrono::steady_clock::now();
  auto metric = Operation::Invalid;
  auto respond = [&](http::status status, unsigned outcome, std::string body = {}) {
    Telemetry::Global().Record(
        metric, outcome,
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start));
    HttpServices::Response response{status, req.version()};
    response.set(http::field::cache_control, "no-store");
    response.set(http::field::content_type, "application/octet-stream");
    response.keep_alive(false);
    response.body() = std::move(body);
    response.prepare_payload();
    return response;
  };
  const auto invalid = [&] { return respond(http::status::bad_request, v1::RESULT_INVALID_REQUEST); };
  const auto limited = [&] { return respond(http::status::too_many_requests, v1::RESULT_CAPACITY); };
  try {
    const auto host = req[http::field::host];
    const auto matches = [&](const std::string &name) {
      return req.count(http::field::host) == 1 &&
             (boost::beast::iequals(host, name) || boost::beast::iequals(host, name + ":80"));
    };
    if (matches(validation_host_)) {
      metric = Operation::GtsValidate;
      auto ip = validation_ips_.Acquire(detail::NetworkKey(address));
      if (!ip) return respond(http::status::request_timeout, v1::RESULT_CAPACITY);
      if (req.target() != kValidationPath)
        return respond(http::status::not_found, v1::RESULT_NOT_FOUND);
      if (req.method() != http::verb::post || !IsCheckBody(req.body())) return invalid();
      v1::GtsValidationRequest check;
      check.set_client_address(address.to_string());
      check.set_service_token(req.body().data(), kServiceTokenBytes);
      check.set_party(req.body().data() + kCheckHeader, kPk5Party);
      v1::GtsValidationReply checked;
      const auto status = backend_->Validate(&context, check, &checked);
      if (status.error_code() == grpc::StatusCode::INVALID_ARGUMENT) return invalid();
      if (status.error_code() == grpc::StatusCode::PERMISSION_DENIED)
        return respond(http::status::unauthorized, v1::RESULT_UNAUTHENTICATED);
      // Both clients record a timeout for HTTP 408 and follow the same
      // error-screen and cleanup path as for other HTTP errors.
      if (status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED)
        return respond(http::status::request_timeout, v1::RESULT_CAPACITY);
      if (!status.ok()) return respond(http::status::service_unavailable, v1::RESULT_UNAVAILABLE);
      return respond(http::status::ok, checked.receipt().empty() ? v1::RESULT_ILLEGAL_POKEMON : v1::RESULT_OK,
                     CheckResponse(checked.receipt()));
    }
    if (!matches(host_))
      return respond(http::status::not_found, v1::RESULT_NOT_FOUND);
    if (req.method() != http::verb::get || !req.body().empty() || req.target().size() > kMaxTarget)
      return invalid();
    const std::string_view target(req.target().data(), req.target().size());
    const auto split = target.find('?');
    const auto path = target.substr(0, split);
    const auto prefix = path.starts_with(kGen4) ? kGen4 : kGen5;
    if (!path.starts_with(prefix))
      return respond(http::status::not_found, v1::RESULT_NOT_FOUND);
    const auto name = path.substr(prefix.size());
    const auto route = std::find_if(std::begin(routes), std::end(routes), [&](auto r) { return r.path == name; });
    if (route == std::end(routes))
      return respond(http::status::not_found, v1::RESULT_NOT_FOUND);
    metric = route->metric;
    if (split == target.npos || !target.substr(split + 1).starts_with("pid="))
      return invalid();
    auto query = target.substr(split + 1 + std::string_view("pid=").size());
    auto sep = query.find('&');
    const auto id = query.substr(0, sep);
    GtsProfile player{0, prefix == kGen4 ? GtsGeneration::Four : GtsGeneration::Five};
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), player.pid);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() || !player.pid)
      return invalid();
    auto ip = ips_.Acquire(detail::NetworkKey(address));
    auto pid = ip ? players_.Acquire(std::to_string(player.pid)) : nullptr;
    if (!pid)
      return limited();
    const auto now = static_cast<std::uint32_t>(std::time(nullptr));
    v1::GtsRequest request;
    request.set_pid(player.pid);
    request.set_generation(static_cast<unsigned>(player.generation));
    request.set_client_address(address.to_string());
    std::unique_ptr<detail::Quota::Permit> search;
    if (sep == query.npos) {
      metric = Operation::GtsChallenge;
      request.set_operation(v1::GTS_CHALLENGE);
    } else {
      query.remove_prefix(sep + 1);
      constexpr std::string_view hash_prefix = "hash=", data_prefix = "&data=";
      sep = query.find(data_prefix);
      if (!query.starts_with(hash_prefix) || sep == query.npos || sep < hash_prefix.size())
        return invalid();
      const auto issued =
          Verify(key_, player, path, query.substr(hash_prefix.size(), sep - hash_prefix.size()), now);
      if (!issued)
        return respond(http::status::forbidden, v1::RESULT_UNAUTHENTICATED);
      request.set_operation(route->rpc);
      request.set_challenge_unix_seconds(*issued);
      request.set_payload(Decode(player, std::string(query.substr(sep + data_prefix.size()))));
      if (route->rpc == v1::GTS_SEARCH) {
        search = searches_.Acquire(std::to_string(player.pid));
        if (!search)
          return limited();
      }
    }
    v1::GtsReply reply;
    const auto status = backend_->Perform(&context, request, &reply);
    if (status.error_code() == grpc::StatusCode::INVALID_ARGUMENT)
      return invalid();
    if (status.error_code() == grpc::StatusCode::PERMISSION_DENIED)
      return respond(http::status::forbidden, v1::RESULT_UNAUTHENTICATED);
    if (!status.ok())
      return respond(http::status::service_unavailable, status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED
                                                            ? v1::RESULT_CAPACITY
                                                            : v1::RESULT_UNAVAILABLE);
    if (request.operation() == v1::GTS_CHALLENGE)
      return respond(http::status::ok, v1::RESULT_OK, Challenge(key_, player, path, now));
    if (reply.body().size() == 2 && reply.body()[0] == Lost)
      return respond(http::status::bad_gateway, v1::RESULT_UNAVAILABLE);
    return respond(http::status::ok, Outcome(reply.body()), Frame(player.generation, reply.body()));
  } catch (const std::invalid_argument &) {
    return invalid();
  } catch (const std::exception &) {
    return respond(http::status::service_unavailable, v1::RESULT_UNAVAILABLE);
  }
}
} // namespace dswt::server::gts
