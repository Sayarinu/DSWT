#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace dswt::server::dns {

inline constexpr std::size_t kMaxMessage = 512, kIpv4Bytes = 4;
using Ipv4 = std::array<unsigned char, kIpv4Bytes>;

enum class Result { Answer, NoData, NxDomain, Refused, FormErr, NotImp, RateLimited, Dropped };
struct Response {
  std::string packet;
  Result result;
};

Response Resolve(std::string_view query, const Ipv4 &ipv4);
Response RateLimited(std::string_view query);

} // namespace dswt::server::dns
