#include "runtime.h"
#include "nas.h"
#include "../gts/validation.h"
#include "dswt/server/http_limits.h"

#include <boost/beast/http.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <charconv>

namespace dswt::server::wfc {
namespace {
namespace http = beast::http;
using Request = http::request<http::string_body>;
using Reply = http::response<http::string_body>;
constexpr unsigned kHttp10 = 10;
// DNS presentation limit, plus a colon and five decimal port digits.
constexpr std::size_t kMaxPortDigits = 5, kMaxHostHeader = 253 + 1 + kMaxPortDigits;

HttpRoute MatchHost(const Request &request, const std::string &domain) {
  if (request.count(http::field::host) != 1) return HttpRoute::Unknown;
  auto host = request[http::field::host];
  if (host.size() > kMaxHostHeader) return HttpRoute::Unknown;
  const auto colon = host.find(':');
  if (colon != host.npos) {
    const auto port = host.substr(colon + 1);
    unsigned short number = 0;
    if (port.empty() || port.size() > kMaxPortDigits) return HttpRoute::Unknown;
    const auto parsed = std::from_chars(port.data(), port.data() + port.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size()) return HttpRoute::Unknown;
    host = host.substr(0, colon);
  }
  struct Route {
    const char *service;
    const char *cartridge_host;
    HttpRoute route;
  };
  static constexpr Route routes[] = {
      {"nas", "nas.nintendowifi.net", HttpRoute::Nas},
      {"conntest", "conntest.nintendowifi.net", HttpRoute::Conntest},
      {"gamestats2.gs", "gamestats2.gs.nintendowifi.net", HttpRoute::Gamestats},
      {"vld", "pkvldtprod.nintendo.co.jp", HttpRoute::Validation},
  };
  beast::string_view service;
  if (host.size() > domain.size()) {
    const auto suffix = host.size() - domain.size();
    if (host[suffix - 1] == '.' && beast::iequals(host.substr(suffix), domain))
      service = host.substr(0, suffix - 1);
  }
  for (const auto &entry : routes) {
    if (beast::iequals(host, entry.cartridge_host) || beast::iequals(service, entry.service))
      return entry.route;
  }
  return HttpRoute::Unknown;
}

Task HandleNas(State &state, const Address &address, const Request &request, Reply &reply) {
  reply.set(http::field::content_type, "application/x-www-form-urlencoded");
  auto target = request.target();
  if (target != "/ac" && target != "/pr")
    reply.result(http::status::not_found);
  else if (request.method() != http::verb::post)
    reply.result(http::status::method_not_allowed);
  else {
    try {
      state.LoginBudget(detail::NetworkKey(address));
      auto fields = ParseForm(request.body());
      auto process = [&] { return Form(Nas(state.store, {target.data(), target.size()}, fields, state.host, ClientAddress(address))); };
      if (target == "/pr")
        reply.body() = process();
      else
        reply.body() = co_await state.Database(process);
    } catch (const Rejected &e) {
      state.Fail(e.reason);
      if (e.reason == Failure::Rate)
        reply.result(http::status::too_many_requests);
      else if (e.reason == Failure::Capacity)
        reply.result(http::status::service_unavailable);
      else if (e.reason == Failure::Account || e.reason == Failure::Collision)
        reply.body() = Form(
            {{"returncd", e.reason == Failure::Collision ? kNasIdCollision : kNasBadPassword}, {"retry", "0"}});
      else
        reply.result(http::status::bad_request);
    } catch (const std::exception &) {
      state.Fail(Failure::Internal);
      reply.result(http::status::service_unavailable);
    }
  }
}

Task ForwardGts(const State &state, const Address &address, const Request &request, Reply &reply, HttpRoute route) {
  const bool validation = route == HttpRoute::Validation;
  if (validation && request.target() != gts::kValidationPath) {
    reply.result(http::status::not_found);
    co_return;
  }
  if (validation ? (request.method() != http::verb::post || request.body().size() > gts::kCheckBodySize)
                 : (request.method() != http::verb::get || !request.body().empty())) {
    reply.result(http::status::bad_request);
    co_return;
  }
  // Rebuild the headers at the trust boundary. The original request may have
  // multiple peer headers, or a Connection field naming other headers.
  Request forwarded{request.method(), request.target(), kHttp10};
  forwarded.set(http::field::host, (validation ? "vld." : "gamestats2.gs.") + state.domain);
  if (validation) {
    forwarded.body() = request.body();
    forwarded.prepare_payload();
  }
  forwarded.set("X-DSWT-Peer", ClientAddress(address));
  forwarded.keep_alive(false);
  beast::tcp_stream upstream(co_await asio::this_coro::executor);
  constexpr auto kConnectTimeout = std::chrono::seconds(1);
  constexpr auto kReplyTimeout = kBackendTimeout + std::chrono::seconds(2);
  try {
    upstream.expires_after(kConnectTimeout);
    co_await upstream.async_connect(tcp::endpoint(asio::ip::address_v4::loopback(), state.gts_port), use_awaitable);
    upstream.expires_after(kReplyTimeout);
    co_await http::async_write(upstream, forwarded, use_awaitable);
    http::response_parser<http::string_body> parser;
    parser.header_limit(kHeaderLimitBytes);
    parser.body_limit(kGrpcMessageLimit);
    beast::flat_buffer buffer(kHeaderLimitBytes + kGrpcMessageLimit);
    co_await http::async_read(upstream, buffer, parser, use_awaitable);
    reply.result(parser.get().result_int());
    reply.set(http::field::content_type, "application/octet-stream");
    reply.body() = std::move(parser.get().body());
  } catch (const boost::system::system_error &error) {
    reply.result(error.code() == beast::error::timeout ? http::status::gateway_timeout : http::status::bad_gateway);
  }
}

void HandleConntest(const Request &request, Reply &reply) {
  if (request.target() != "/")
    reply.result(http::status::not_found);
  else if (request.method() != http::verb::get)
    reply.result(http::status::method_not_allowed);
  else {
    reply.set(http::field::content_type, "text/plain");
    reply.body() = "OK\n";
  }
}
} // namespace

Task ServeHttp(tcp::socket socket, State &state, Address address, std::unique_ptr<Quota::Permit> permit) {
  beast::tcp_stream stream(std::move(socket));
  beast::flat_buffer buffer(kHeaderLimitBytes + kBodyLimit);
  stream.expires_after(kHandshakeTimeout);
  if (state.proxy_v1) {
    std::string prefix;
    const auto n = co_await asio::async_read_until(stream, asio::dynamic_buffer(prefix, kProxyLineLimit), "\r\n",
                                                   use_awaitable);
    address = ProxySource(std::string_view(prefix).substr(0, n), address);
    // read_until can also receive the beginning of the HTTP request.
    const auto rest = asio::buffer(prefix.data() + n, prefix.size() - n);
    buffer.commit(asio::buffer_copy(buffer.prepare(rest.size()), rest));
  }
  auto peer = detail::NetworkKey(address);
  if (!permit->Bind(peer)) {
    state.Fail(Failure::Capacity);
    co_return;
  }
  http::request_parser<http::string_body> parser;
  parser.header_limit(kHeaderLimitBytes);
  parser.body_limit(kBodyLimit);
  stream.expires_after(kHandshakeTimeout);
  beast::error_code error;
  co_await http::async_read(stream, buffer, parser, asio::redirect_error(use_awaitable, error));
  Reply reply{http::status::ok, kHttp10};
  if (error) {
    state.Fail(Failure::Malformed);
    reply.result(http::status::bad_request);
  } else {
    const auto &request = parser.get();
    const auto route = MatchHost(request, state.domain);
    ++state.http_requests[static_cast<unsigned>(route)];
    switch (route) {
    case HttpRoute::Nas:
      co_await HandleNas(state, address, request, reply);
      break;
    case HttpRoute::Conntest:
      HandleConntest(request, reply);
      break;
    case HttpRoute::Gamestats:
    case HttpRoute::Validation:
      co_await ForwardGts(state, address, request, reply, route);
      break;
    default:
      reply.result(http::status::not_found);
    }
  }
  reply.set(http::field::cache_control, "no-store");
  reply.keep_alive(false);
  reply.prepare_payload();
  stream.expires_after(kHandshakeTimeout);
  co_await http::async_write(stream, reply, use_awaitable);
}
} // namespace dswt::server::wfc
