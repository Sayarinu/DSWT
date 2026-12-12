#include "server.h"

#include "../admission.h"
#include "dswt/server/metrics_server.h"

#include <boost/asio.hpp>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

namespace dswt::server::dns {
namespace {
namespace asio = boost::asio;
using asio::ip::tcp;
using asio::ip::udp;
using Error = boost::system::error_code;
constexpr unsigned kGlobalNetworks = 64, kInflight = 64, kByteBits = 8;
constexpr unsigned kMaxConnections = 64, kConnectionsPerNetwork = 8;
constexpr auto kConnectionTimeout = std::chrono::seconds(5);
constexpr auto kAcceptRetry = std::chrono::milliseconds(100);
enum class Transport : std::size_t { Udp, Tcp, Count };
constexpr std::size_t kResultCount = static_cast<std::size_t>(Result::Dropped) + 1;

std::string_view ResultName(Result result) {
  switch (result) {
    case Result::Answer: return "answer";
    case Result::NoData: return "no_data";
    case Result::NxDomain: return "nxdomain";
    case Result::Refused: return "refused";
    case Result::FormErr: return "formerr";
    case Result::NotImp: return "notimp";
    case Result::RateLimited: return "rate_limited";
    case Result::Dropped: return "dropped";
  }
  return "dropped";
}

class State {
public:
  State(const Ipv4 &ipv4, unsigned rate)
      : ipv4_(ipv4),
        global_{{kInflight, kInflight, rate * kGlobalNetworks, rate * kGlobalNetworks}},
        networks_{{kInflight, kInflight, rate, rate}} {}

  Response Handle(const std::string &network, std::string_view query, Transport transport) {
    auto global = global_.Acquire("all");
    std::unique_ptr<detail::Quota::Permit> local;
    if (global) local = networks_.Acquire(network);
    auto response = global && local ? Resolve(query, ipv4_) : RateLimited(query);
    const auto result = static_cast<std::size_t>(response.result);
    ++queries_[static_cast<std::size_t>(transport)][result];
    if (response.result == Result::RateLimited) ++limited_[static_cast<std::size_t>(transport)];
    return response;
  }

  bool OpenConnection(const std::string &network) {
    if (connections_ == kMaxConnections) return false;
    auto found = connections_by_network_.find(network);
    if (found != connections_by_network_.end() && found->second == kConnectionsPerNetwork) return false;
    if (found == connections_by_network_.end()) found = connections_by_network_.emplace(network, 0).first;
    ++found->second;
    ++connections_;
    return true;
  }

  void CloseConnection(const std::string &network) {
    auto found = connections_by_network_.find(network);
    if (--found->second == 0) connections_by_network_.erase(found);
    --connections_;
  }

  std::string Metrics() const {
    std::ostringstream out;
    out << "# TYPE dswt_dns_queries_total counter\n";
    for (std::size_t transport = 0; transport < static_cast<std::size_t>(Transport::Count); ++transport) {
      const std::string_view name = transport == static_cast<std::size_t>(Transport::Udp) ? "udp" : "tcp";
      for (std::size_t result = 0; result < kResultCount; ++result)
        out << "dswt_dns_queries_total{transport=\"" << name << "\",result=\"" << ResultName(static_cast<Result>(result))
            << "\"} " << queries_[transport][result].load() << '\n';
    }
    out << "# TYPE dswt_dns_rate_limited_total counter\n";
    for (std::size_t transport = 0; transport < static_cast<std::size_t>(Transport::Count); ++transport) {
      const std::string_view name = transport == static_cast<std::size_t>(Transport::Udp) ? "udp" : "tcp";
      out << "dswt_dns_rate_limited_total{transport=\"" << name << "\"} " << limited_[transport].load() << '\n';
    }
    return out.str();
  }

private:
  Ipv4 ipv4_;
  detail::Quota global_, networks_;
  unsigned connections_ = 0;
  std::map<std::string, unsigned, std::less<>> connections_by_network_;
  std::array<std::array<std::atomic<std::uint64_t>, kResultCount>, static_cast<std::size_t>(Transport::Count)> queries_{};
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Transport::Count)> limited_{};
};

class UdpReceiver {
public:
  UdpReceiver(udp::socket socket, State &state) : socket_(std::move(socket)), state_(state) {}
  void Run() { Receive(); }

private:
  void Receive() {
    socket_.async_receive_from(asio::buffer(buffer_), peer_, [this](Error error, std::size_t size) {
      if (error) {
        if (socket_.is_open()) Receive();
        return;
      }
      response_ = state_.Handle(detail::NetworkKey(peer_.address()), std::string_view(buffer_.data(), size), Transport::Udp);
      if (response_.packet.empty()) {
        Receive();
        return;
      }
      socket_.async_send_to(asio::buffer(response_.packet), peer_, [this](Error, std::size_t) { Receive(); });
    });
  }

  udp::socket socket_;
  udp::endpoint peer_;
  State &state_;
  std::array<char, kMaxMessage + 1> buffer_{};
  Response response_{{}, Result::Dropped};
};

class Connection : public std::enable_shared_from_this<Connection> {
public:
  Connection(tcp::socket socket, State &state, std::string network)
      : socket_(std::move(socket)), timer_(socket_.get_executor()), state_(state), network_(std::move(network)) {}
  ~Connection() { state_.CloseConnection(network_); }

  void Run() {
    timer_.expires_after(kConnectionTimeout);
    timer_.async_wait([self = shared_from_this()](Error error) { if (!error) self->Close(); });
    asio::async_read(socket_, asio::buffer(header_), [self = shared_from_this()](Error error, std::size_t) {
      if (error) {
        self->Close();
        return;
      }
      const auto size = (static_cast<std::size_t>(static_cast<unsigned char>(self->header_[0])) << kByteBits) |
                        static_cast<unsigned char>(self->header_[1]);
      if (size < 2 || size > kMaxMessage) {
        self->Close();
        return;
      }
      self->Read(size);
    });
  }

private:
  void Read(unsigned size) {
    asio::async_read(socket_, asio::buffer(body_.data(), size), [self = shared_from_this(), size](Error error, std::size_t) {
      if (error) {
        self->Close();
        return;
      }
      self->response_ = self->state_.Handle(self->network_, std::string_view(self->body_.data(), size), Transport::Tcp);
      if (self->response_.packet.empty()) {
        self->Close();
        return;
      }
      self->response_header_[0] = static_cast<char>(self->response_.packet.size() >> kByteBits);
      self->response_header_[1] = static_cast<char>(self->response_.packet.size());
      const std::array buffers{asio::buffer(self->response_header_), asio::buffer(self->response_.packet)};
      asio::async_write(self->socket_, buffers, [self](Error, std::size_t) { self->Close(); });
    });
  }

  void Close() {
    Error ignored;
    timer_.cancel(ignored);
    socket_.close(ignored);
  }

  tcp::socket socket_;
  asio::steady_timer timer_;
  State &state_;
  std::string network_;
  std::array<char, 2> header_{}, response_header_{};
  std::array<char, kMaxMessage> body_{};
  Response response_{{}, Result::Dropped};
};

class TcpListener {
public:
  TcpListener(asio::io_context &io, tcp::acceptor acceptor, State &state)
      : acceptor_(std::move(acceptor)), retry_(io), state_(state) {}
  void Run() { Accept(); }

private:
  void Accept() {
    acceptor_.async_accept([this](Error error, tcp::socket socket) {
      if (error) {
        if (!acceptor_.is_open()) return;
        retry_.expires_after(kAcceptRetry);
        retry_.async_wait([this](Error retry_error) { if (!retry_error) Accept(); });
        return;
      }
      Error peer_error;
      const auto peer = socket.remote_endpoint(peer_error);
      if (!peer_error) {
        auto network = detail::NetworkKey(peer.address());
        if (state_.OpenConnection(network)) {
          std::shared_ptr<Connection> connection;
          try {
            connection = std::make_shared<Connection>(std::move(socket), state_, network);
          } catch (...) {
            state_.CloseConnection(network);
            throw;
          }
          connection->Run();
        }
      }
      Accept();
    });
  }

  tcp::acceptor acceptor_;
  asio::steady_timer retry_;
  State &state_;
};
} // namespace

void Run(const Config &config) {
  State state(config.ipv4, config.queries_per_second);
  asio::io_context io;
  const auto address = asio::ip::make_address(config.address);
  udp::socket udp_socket(io, udp::endpoint(address, config.port));
  const auto port = udp_socket.local_endpoint().port();
  tcp::acceptor tcp_acceptor(io, tcp::endpoint(address, port));
  asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait([&](Error error, int) { if (!error) io.stop(); });
  MetricsServer metrics(config.metrics_port, {}, [&] { return state.Metrics(); });
  UdpReceiver receiver(std::move(udp_socket), state);
  TcpListener listener(io, std::move(tcp_acceptor), state);
  receiver.Run();
  listener.Run();
  std::cout << "DNS listening on " << port << std::endl;
  io.run();
}

} // namespace dswt::server::dns
