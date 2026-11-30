#include "proxy.h"
#include "wire.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace dswt::server::wfc {
namespace {
bool Port(std::string_view text) {
  unsigned short port = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), port);
  return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() &&
         (text.size() == 1 || text.front() != '0');
}
} // namespace

ProxyPeers::ProxyPeers(std::string_view addresses) {
  constexpr unsigned kMaxPeers = 32, kMaxConfigLength = 2048;
  if (addresses.empty()) return;
  if (addresses.size() > kMaxConfigLength) throw std::invalid_argument("too many proxy addresses");
  for (;;) {
    const auto end = addresses.find(',');
    if (peers_.size() == kMaxPeers) throw std::invalid_argument("too many proxy addresses");
    peers_.push_back(boost::asio::ip::make_address(std::string(addresses.substr(0, end))));
    if (end == addresses.npos) return;
    addresses.remove_prefix(end + 1);
  }
}

bool ProxyPeers::Trusted(const Address &address) const {
  return std::find(peers_.begin(), peers_.end(), address) != peers_.end();
}

std::string ClientAddress(const Address &address) {
  if (address.is_v6() && address.to_v6().is_v4_mapped())
    return boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6()).to_string();
  return address.to_string();
}

Address ProxySource(std::string_view line, const Address &peer) {
  if (line.size() > kProxyLineLimit || !line.ends_with("\r\n")) throw Rejected(Failure::Malformed);
  line.remove_suffix(2);
  if (std::any_of(line.begin(), line.end(), [](unsigned char c) { return c < ' ' || c > '~'; }))
    throw Rejected(Failure::Malformed);
  if (line == "PROXY UNKNOWN" || line.starts_with("PROXY UNKNOWN ")) return peer;
  enum Field { Signature, Family, Source, Destination, SourcePort, DestinationPort, Count };
  std::array<std::string_view, Count> fields;
  for (auto &field : fields) {
    const auto end = line.find(' ');
    field = line.substr(0, end);
    if (field.empty() || (end == line.npos) != (&field == &fields.back())) throw Rejected(Failure::Malformed);
    if (end != line.npos) line.remove_prefix(end + 1);
  }
  const bool ipv4 = fields[Family] == "TCP4";
  if (fields[Signature] != "PROXY" || (!ipv4 && fields[Family] != "TCP6") || !Port(fields[SourcePort]) ||
      !Port(fields[DestinationPort]))
    throw Rejected(Failure::Malformed);
  if (fields[Source].find('%') != line.npos || fields[Destination].find('%') != line.npos)
    throw Rejected(Failure::Malformed);
  boost::system::error_code ec;
  auto source = boost::asio::ip::make_address(std::string(fields[Source]), ec);
  if (ec || source.is_v4() != ipv4) throw Rejected(Failure::Malformed);
  auto dest = boost::asio::ip::make_address(std::string(fields[Destination]), ec);
  if (ec || dest.is_v4() != ipv4) throw Rejected(Failure::Malformed);
  return source;
}
} // namespace dswt::server::wfc
