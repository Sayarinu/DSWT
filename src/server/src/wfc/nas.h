#pragma once
#include "store.h"
#include "wire.h"

namespace dswt::server::wfc {
inline constexpr char kNasBadPassword[] = "103", kNasIdCollision[] = "104";
Fields Nas(const Store &store, std::string_view path, const Fields &input, const std::string &service_host,
           const std::string &address);
}
