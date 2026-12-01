// Synthetic peer for the real backend legality client. The generation marker
// sits in block D, and the fixture personality shuffles the core on the wire.
#include "dswt/server/legality_client.h"
#include "trade.grpc.pb.h"
#include <grpcpp/grpcpp.h>
#include <iostream>

namespace {
class Validator final : public dswt::v1::PokemonLegality::Service {
  grpc::Status Validate(grpc::ServerContext *, const dswt::v1::ValidateRequest *r,
                        dswt::v1::ValidateReply *out) override {
    using namespace dswt;
    const auto &core = r->pokemon().pk4();
    bool five = r->format() == v1::FORMAT_PK5;
    if (core.size() != 136 || core[0x78] != (five ? 5 : 4))
      return {grpc::StatusCode::INVALID_ARGUMENT, "wrong canonical core"};
    out->set_policy_version("gts-fixture");
    out->set_sha256(r->pokemon().sha256());
    out->set_format(r->format());
    if (core[8] == 3)
      out->add_reason_codes("ILLEGAL_ENCOUNTER");
    else {
      out->set_destinations(five ? server::kGenVDestinations : server::kGenIVDestinations);
      if (core[8] == 5) out->set_destinations(five ? server::kDestinationB2W2 : server::kDestinationPt);
      if (core[8] == 4) {
        out->set_custom_compatible(true);
        out->add_reason_codes("ILLEGAL_ENCOUNTER");
      } else
        out->set_legal(true);
    }
    return grpc::Status::OK;
  }
};
} // namespace
int main() {
  Validator validator;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&validator);
  auto server = builder.BuildAndStart();
  if (!server || !port)
    return 1;
  std::cout << "Validator " << port << std::endl;
  server->Wait();
}
