#pragma once

#include "dswt/server/http_request_handler.h"
#include "admission.h"

#include <boost/asio/ssl/context.hpp>
#include <boost/asio/thread_pool.hpp>

#include <functional>
#include <optional>

namespace dswt::server {

struct HttpConnection {
  boost::asio::ip::address peer;
  std::unique_ptr<detail::Quota::Permit> permit;
};

class HttpServices : public std::enable_shared_from_this<HttpServices> {
public:
  using Request = boost::beast::http::request<boost::beast::http::string_body>;
  using Response = boost::beast::http::response<boost::beast::http::string_body>;
  using Address = boost::asio::ip::address;
  using ResolvePeer = std::function<std::optional<Address>(const Request &, const Address &)>;
  using Handler = std::function<Response(const Request &, grpc::ClientContext &, bool, const Address &)>;
  HttpServices(Handler handler, boost::asio::thread_pool &submissions,
                boost::asio::thread_pool &recovery,
                std::shared_ptr<boost::asio::ssl::context> tls, unsigned submission_workers = kDefaultSubmissionWorkers,
                unsigned enrollments_per_hour = kDefaultEnrollmentsPerHour,
                unsigned enrollments_per_network = kDefaultEnrollmentsPerNetwork, ResolvePeer resolve_peer = {});
  std::unique_ptr<HttpConnection> Connect(const boost::asio::ip::address &peer);
  bool Dispatch(Request request, std::shared_ptr<grpc::ClientContext> context, bool secure, HttpConnection &connection,
                std::function<void(Response)> complete);
  const std::shared_ptr<boost::asio::ssl::context> &Tls() const { return tls_; }

private:
  Handler handler_;
  ResolvePeer resolve_peer_;
  boost::asio::thread_pool &submissions_, &recovery_;
  std::shared_ptr<boost::asio::ssl::context> tls_;
  static constexpr detail::Quota::Limits kConnectionLimits{1024, 64, 128, 64};
  detail::Quota connections_{kConnectionLimits};
  detail::Quota submission_jobs_;
  detail::EnrollmentBudget enrollments_;
  static constexpr detail::Quota::Limits kRecoveryJobLimits{16, 8, 256, 128};
  detail::Quota recovery_jobs_{kRecoveryJobLimits};
};

} // namespace dswt::server
