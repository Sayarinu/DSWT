#pragma once

#include <boost/asio/ip/address.hpp>
#include <string_view>
#include <vector>

namespace dswt::server::wfc {
inline constexpr std::size_t kProxyLineLimit = 107;
using Address = boost::asio::ip::address;
class ProxyPeers {
public:
  explicit ProxyPeers(std::string_view addresses);
  bool Trusted(const Address &address) const;

private:
  std::vector<Address> peers_;
};
std::string ClientAddress(const Address &address);
Address ProxySource(std::string_view line, const Address &peer);
} // namespace dswt::server::wfc
