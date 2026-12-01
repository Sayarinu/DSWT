#include "service.h"
#include "browser.h"
#include "admission.h"
#include "nat.h"
#include "dswt/server/metrics_server.h"

#include <utility>
#include <boost/asio.hpp>

#include <csignal>
#include <iostream>
#include <mutex>
#include <sstream>

namespace dswt::match {
namespace {
namespace asio = boost::asio;
using asio::ip::tcp;
using asio::ip::udp;
using Address = asio::ip::address_v4;
using Error = boost::system::error_code;
constexpr auto kBrowserTimeout = std::chrono::seconds(60);
constexpr auto kTick = std::chrono::milliseconds(250);
constexpr unsigned kConnectionsPerIp = 4;
constexpr unsigned kFrameHeader = 2;

class Datagram {
public:
  Datagram(asio::io_context &io, Address address, std::uint16_t port)
      : socket_(io, udp::endpoint(address, port)) { socket_.non_blocking(true); }
  std::uint16_t Port() const { return socket_.local_endpoint().port(); }
  Send Sender() {
    return [this](Endpoint ep, std::string_view packet) {
      Error error;
      socket_.send_to(asio::buffer(packet.data(), packet.size()), udp::endpoint(Address(ep.ip), ep.port), 0, error);
    };
  }
  using Handler = std::function<void(Endpoint, std::string_view)>;
  void Listen(Handler handler) {
    handler_ = std::move(handler);
    Read();
  }
private:
  void Read() {
    socket_.async_receive_from(asio::buffer(buffer_), peer_, [this](Error error, std::size_t n) {
      if (!error && n <= kMaxDatagram) {
        try { handler_({peer_.address().to_v4().to_uint(), peer_.port()}, {buffer_.data(), n}); }
        catch (const InvalidPacket &) {} // UDP has no error response for malformed packets.
      }
      Read();
    });
  }
  udp::socket socket_;
  udp::endpoint peer_;
  std::array<char, kMaxDatagram + 1> buffer_{};
  Handler handler_;
};

struct State {
  Admission admission;
  Registry registry;
  Send forward;
  unsigned connections = 0;
  std::uint64_t queries = 0;
  std::map<std::uint32_t, unsigned> connections_by_ip;
};

class Connection : public std::enable_shared_from_this<Connection> {
public:
  Connection(tcp::socket socket, State &state, std::uint32_t ip)
      : socket_(std::move(socket)), timer_(socket_.get_executor()), state_(state), ip_(ip) {
    ++state_.connections_by_ip[ip];
    ++state_.connections;
  }
  ~Connection() {
    auto it = state_.connections_by_ip.find(ip_);
    if (--it->second == 0) state_.connections_by_ip.erase(it);
    --state_.connections;
  }
  void Read() {
    timer_.expires_after(kBrowserTimeout);
    timer_.async_wait([self = shared_from_this()](Error e) { if (!e) self->Close(); });
    asio::async_read(socket_, asio::buffer(frame_.data(), kFrameHeader), [self = shared_from_this()](Error e, std::size_t) {
      if (e) { self->Close(); return; }
      auto size = Reader({self->frame_.data(), kFrameHeader}).Number(kFrameHeader);
      if (size <= kFrameHeader || size > kMaxBrowserFrame || !self->state_.admission.Allow(self->ip_, Clock::now())) {
        self->Close();
        return;
      }
      self->Body(size);
    });
  }
private:
  void Body(unsigned size) {
    asio::async_read(socket_, asio::buffer(frame_.data() + kFrameHeader, size - kFrameHeader),
        [self = shared_from_this(), size](Error e, std::size_t) {
      if (e) { self->Close(); return; }
      auto &s = self->state_;
      try {
        self->reply_ = self->browser_.Request({self->frame_.data(), size}, self->ip_, s.registry,
                                               Clock::now(), s.forward, s.queries);
      } catch (const InvalidPacket &) { self->Close(); return; }
      if (self->reply_.empty()) { self->Read(); return; }
      asio::async_write(self->socket_, asio::buffer(self->reply_), [self](Error error, std::size_t) {
        if (error) self->Close(); else self->Read();
      });
    });
  }
  void Close() {
    Error ignored;
    timer_.cancel();
    socket_.close(ignored);
  }
  tcp::socket socket_;
  asio::steady_timer timer_;
  State &state_;
  std::uint32_t ip_;
  Browser browser_;
  std::array<char, kMaxBrowserFrame> frame_{};
  std::string reply_;
};

class Listener {
public:
  Listener(asio::io_context &io, tcp::endpoint bind, unsigned limit, State &state)
      : acceptor_(io, bind), limit_(limit), state_(state) { Accept(); }
  std::uint16_t Port() const { return acceptor_.local_endpoint().port(); }
private:
  void Accept() {
    acceptor_.async_accept([this](Error e, tcp::socket socket) {
      if (!e) {
        auto peer = socket.remote_endpoint(e);
        if (!e && state_.connections < limit_) {
          auto ip = peer.address().to_v4().to_uint();
          auto it = state_.connections_by_ip.find(ip);
          if ((it == state_.connections_by_ip.end() || it->second < kConnectionsPerIp) &&
              state_.admission.Allow(ip, Clock::now()))
            std::make_shared<Connection>(std::move(socket), state_, ip)->Read();
        }
      }
      Accept();
    });
  }
  tcp::acceptor acceptor_;
  unsigned limit_;
  State &state_;
};

struct Snapshot {
  std::mutex mutex;
  std::size_t sessions = 0;
  std::uint64_t queries = 0;
  NatCounts nat;
  std::string Render() {
    std::lock_guard lock(mutex);
    std::ostringstream out;
    out << "# TYPE dswt_match_sessions_advertised gauge\ndswt_match_sessions_advertised " << sessions
        << "\n# TYPE dswt_match_browser_queries_total counter\ndswt_match_browser_queries_total " << queries
        << "\n# TYPE dswt_match_nat_success_total counter\ndswt_match_nat_success_total " << nat.success
        << "\n# TYPE dswt_match_nat_failures_total counter\n";
    for (auto [reason, n] : {std::pair{"partner_timeout", nat.partner_timeout}, {"init_timeout", nat.init_timeout},
                             {"ack_timeout", nat.ack_timeout},
                             {"report_timeout", nat.report_timeout}, {"peer_failure", nat.peer_failure},
                             {"capacity", nat.capacity}})
      out << "dswt_match_nat_failures_total{reason=\"" << reason << "\"} " << n << '\n';
    return out.str();
  }
};
} // namespace

void Run(const Config &config) {
  // Pending browser handlers release their connection slots when io is destroyed.
  State state{Admission(config.rate), Registry(config.sessions), {}, 0, 0, {}};
  asio::io_context io;
  asio::signal_set stop(io, SIGINT, SIGTERM);
  stop.async_wait([&](Error error, int) { if (!error) io.stop(); });
  auto address = Address::from_string(config.address);
  Datagram qr(io, address, config.qr_port), negotiation(io, address, config.nat_port), probe_port(io, address, 0);
  std::optional<Datagram> probe_address;
  if (!config.probe_address.empty()) {
    auto alternate = Address::from_string(config.probe_address);
    if (alternate == address || alternate.is_unspecified()) throw std::invalid_argument("distinct probe address required");
    probe_address.emplace(io, alternate, negotiation.Port());
  }
  auto send = negotiation.Sender(), other_port = probe_port.Sender();
  auto other_ip = probe_address ? probe_address->Sender() : Send{};
  state.forward = qr.Sender();
  Nat nat(config.sessions);
  Listener browser(io, {address, config.browser_port}, config.connections, state);
  qr.Listen([&](Endpoint from, std::string_view packet) {
    auto now = Clock::now();
    if (state.admission.Allow(from.ip, now)) state.registry.Receive(from, packet, now, state.forward);
  });
  auto receive_nat = [&](Datagram &socket, Send reply, Send alternate) {
    socket.Listen([&, reply, alternate](Endpoint from, std::string_view packet) {
      auto now = Clock::now();
      if (state.admission.Allow(from.ip, now)) nat.Receive(from, packet, now, reply, other_port, alternate);
    });
  };
  receive_nat(negotiation, send, other_ip);
  if (probe_address) receive_nat(*probe_address, other_ip, send);

  // Only ERT acknowledgments are meaningful at a probe source port.
  auto acknowledge_probe = [&](Endpoint from, std::string_view packet) {
    constexpr std::size_t kTypeOffset = 7;
    constexpr char kErtAck = 3;
    if (packet.size() > kTypeOffset && packet[kTypeOffset] == kErtAck && state.admission.Allow(from.ip, Clock::now()))
      nat.Receive(from, packet, Clock::now(), send);
  };
  probe_port.Listen(acknowledge_probe);

  Snapshot snapshot;
  server::MetricsServer metrics(config.metrics_port, {}, [&] { return snapshot.Render(); });
  asio::steady_timer tick(io);
  std::function<void()> maintain = [&] {
    auto now = Clock::now();
    state.admission.Tick(now);
    state.registry.Tick(now, state.forward);
    nat.Tick(now, send);
    {
      std::lock_guard lock(snapshot.mutex);
      snapshot.sessions = state.registry.Advertised();
      snapshot.queries = state.queries;
      snapshot.nat = nat.counts;
    }
    tick.expires_after(kTick);
    tick.async_wait([&](Error error) { if (!error) maintain(); });
  };
  maintain();
  std::cout << "QR2 " << qr.Port() << " NATNEG " << negotiation.Port() << " browser " << browser.Port() << std::endl;
  io.run();
}
} // namespace dswt::match
