#include "dswt/server/wire_layout.h"
#include "http_services.h"
#include "dswt/server/telemetry.h"

#include <boost/asio/post.hpp>

#include <stdexcept>

namespace dswt::server {

namespace {
constexpr unsigned kSubmissionBurst = 64;
constexpr unsigned kSubmissionsPerSecond = 32;
} // namespace


HttpServices::HttpServices(Handler handler, boost::asio::thread_pool &submissions,
                           boost::asio::thread_pool &recovery,
                           std::shared_ptr<boost::asio::ssl::context> tls, unsigned submission_workers,
                           unsigned enrollments_per_hour, unsigned enrollments_per_network, ResolvePeer resolve_peer)
    : handler_(std::move(handler)), resolve_peer_(std::move(resolve_peer)), submissions_(submissions), recovery_(recovery), tls_(std::move(tls)),
      // One network can hold half of the jobs, so it cannot starve everyone else.
      submission_jobs_({2 * submission_workers, submission_workers, kSubmissionBurst, kSubmissionsPerSecond}),
      enrollments_({enrollments_per_network, enrollments_per_hour}) {}

std::unique_ptr<HttpConnection> HttpServices::Connect(const boost::asio::ip::address &peer) {
  auto permit = resolve_peer_ ? connections_.Acquire() : connections_.Acquire(detail::NetworkKey(peer));
  if (!permit) { Telemetry::Global().Refused(); return {}; }
  return std::make_unique<HttpConnection>(HttpConnection{peer, std::move(permit)});
}

bool HttpServices::Dispatch(Request request, std::shared_ptr<grpc::ClientContext> context, bool secure,
                            HttpConnection &connection, std::function<void(Response)> complete) {
  auto address = connection.peer;
  if (resolve_peer_) {
    auto client = resolve_peer_(request, connection.peer);
    if (!client || !connection.permit->Bind(detail::NetworkKey(*client))) {
      Telemetry::Global().Refused();
      return false;
    }
    address = *client;
  }
  const auto network = detail::NetworkKey(address);
  const auto &body = request.body();
  // Classification reserves workers, never grants authentication or ownership.
  const bool recovering = secure && request.target() == "/wt/v1" && body.size() >= wire::kRequestHeaderSize &&
      body.compare(0, wire::kMagic.size(), wire::kMagic) == 0 && body[wire::kRequestOperation] >= wire::kStatus && body[wire::kRequestOperation] <= wire::kReconcile;
  const bool enrolling = secure && request.target() == "/wt/v1" && body.size() > wire::kRequestOperation &&
      body.compare(0, wire::kMagic.size(), wire::kMagic) == 0 && body[wire::kRequestOperation] == wire::kEnroll;
  if (enrolling && !enrollments_.Allow(std::string(network), body)) { Telemetry::Global().Refused(); return false; }
  auto permit = (recovering ? recovery_jobs_ : submission_jobs_).Acquire(network);
  if (!permit) { Telemetry::Global().Refused(); return false; }
  // Derived from the socket peer. HTTP headers never supply the budget key.
  if (secure && request.target() == "/wt/v1" && body.size() > wire::kRequestOperation &&
      body[wire::kRequestOperation] == wire::kFriend)
    context->AddMetadata(detail::kPeerNetworkMetadata, std::string(network));
  boost::asio::post(recovering ? recovery_ : submissions_,
      [self = shared_from_this(), request = std::move(request), context = std::move(context), secure, address,
       permit = std::move(permit), complete = std::move(complete)]() mutable {
      Response response;
      try {
        if (std::chrono::system_clock::now() >= context->deadline()) throw std::runtime_error("request expired in queue");
        response = self->handler_(request, *context, secure, address);
      }
      catch (const std::exception &) {
        response.version(request.version());
        response.result(boost::beast::http::status::service_unavailable);
        response.keep_alive(false);
        response.set(boost::beast::http::field::cache_control, "no-store");
        response.prepare_payload();
      }
      permit.reset();
      complete(std::move(response));
    });
  return true;
}

} // namespace dswt::server
