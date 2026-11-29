#pragma once

#include "../http_services.h"
#include "gts.grpc.pb.h"

namespace dswt::server::gts {
std::optional<HttpServices::Address> ForwardedPeer(const HttpServices::Request &, const HttpServices::Address &);
class Gateway {
public:
  explicit Gateway(const GtsConfig &);
  HttpServices::Response Handle(const HttpServices::Request &, grpc::ClientContext &, const HttpServices::Address &address);

private:
  std::string host_, key_;
  std::unique_ptr<v1::GtsService::Stub> backend_;
  static constexpr detail::Quota::Limits kPlayerLimits{32, 4, 80, 16}, kIpLimits{64, 8, 128, 32},
      kSearchLimits{8, 2, 8, 2};
  detail::Quota players_{kPlayerLimits}, ips_{kIpLimits}, searches_{kSearchLimits};
};
} // namespace dswt::server::gts
