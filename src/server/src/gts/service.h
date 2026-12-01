#pragma once

#include "dswt/server/gts_store.h"
#include "dswt/server/trade_service.h"
#include "gts.grpc.pb.h"
#include "../admission.h"

namespace dswt::server::gts {

class Service final : public v1::GtsService::Service {
public:
  Service(std::string connection, RecoveryBarrier barrier, SubmissionValidator validate);
  grpc::Status Validate(grpc::ServerContext *, const v1::GtsValidationRequest *, v1::GtsValidationReply *) override;
  grpc::Status Perform(grpc::ServerContext *, const v1::GtsRequest *, v1::GtsReply *) override;

private:
  GtsStore store_;
  SubmissionValidator validate_;
  std::string connection_;
  static constexpr detail::Quota::Limits kValidationPlayerLimits{16, 2, 8, 2};
  detail::Quota validation_players_{kValidationPlayerLimits};
  std::string LoginReceiptKey(const v1::GtsRequest &) const;
};
} // namespace dswt::server::gts
