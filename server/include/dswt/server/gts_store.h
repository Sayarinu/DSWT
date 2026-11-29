#pragma once

#include "dswt/server/recovery_barrier.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dswt::server {

enum class GtsGeneration { Four = 4, Five = 5 };
struct GtsProfile {
  std::uint32_t pid;
  GtsGeneration generation;
};

struct GtsCriteria {
  std::uint16_t species;
  std::uint8_t gender, minimum, maximum;
};

// The backend supplies a screened listing and the canonical core decoded from
// its party image. It verifies the party level and destination eligibility
// during screening. The store preserves the complete original party image.
struct GtsUpload {
  std::string record, core;
};

// Application reply bytes (before HTTP framing). Database and WAL-coverage
// failures throw std::runtime_error and must be surfaced as retryable errors.
// Malformed inputs throw std::invalid_argument. All methods are thread-safe.
class GtsStore {
public:
  GtsStore(std::string connection_info, RecoveryBarrier barrier);
  ~GtsStore();
  std::string Post(GtsProfile owner, const GtsUpload &);
  // Callers must reject requests older than the cartridge's two-minute timeout.
  std::string PostFinish(GtsProfile owner);
  std::vector<std::string> Search(GtsProfile requester, GtsCriteria, std::uint8_t country, std::uint8_t count);
  std::string Exchange(GtsProfile searcher, std::uint32_t target, const GtsUpload &);
  // Callers must reject requests older than two minutes because finish names only the searcher.
  std::string ExchangeFinish(GtsProfile searcher);
  std::string Result(GtsProfile owner);
  std::string Get(GtsProfile owner);
  std::string Delete(GtsProfile owner);
  std::string Return(GtsProfile owner);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace dswt::server
