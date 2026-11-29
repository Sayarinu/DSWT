#pragma once
#include <optional>
#include "store.h"
#include "wire.h"

namespace dswt::server::wfc {
class GpSession {
public:
  GpSession();
  std::string Greeting() const;
  bool Online() const { return !key_.empty(); }
  const std::string &Profile() const { return profile_; }
  std::optional<std::string> Handle(const Store &store, const Command &cmd);

private:
  std::string challenge_, key_, profile_;
};
} // namespace dswt::server::wfc
