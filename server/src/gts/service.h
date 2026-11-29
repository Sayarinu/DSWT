#pragma once

#include "dswt/server/gts_store.h"
#include "dswt/server/trade_service.h"
#include "gts.grpc.pb.h"

namespace dswt::server::gts {

class Service final : public v1::GtsService::Service {
public:
  Service(std::string connection, RecoveryBarrier barrier, SubmissionValidator validate);
  grpc::Status Perform(grpc::ServerContext *, const v1::GtsRequest *, v1::GtsReply *) override;

private:
  GtsStore store_;
  SubmissionValidator validate_;
  std::string connection_;
  bool WfcProfileLookup(const v1::GtsRequest &) const;
};
} // namespace dswt::server::gts
