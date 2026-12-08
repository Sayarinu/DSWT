#include "dswt/server/http_limits.h"
#include "dswt/server/metrics_server.h"

#include "bounded_query.h"
#include "match_queries.h"

#include <boost/asio.hpp>
#include <boost/beast.hpp>

#include <condition_variable>
#include <thread>

namespace dswt::server {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

namespace {
constexpr unsigned kMetricsHeaderBytes = 1024;
constexpr std::size_t kMetricsBufferBytes = 2048;
constexpr unsigned kConcurrentScrapes = 16;
constexpr auto kSampleInterval = std::chrono::seconds(5);
class Scrape : public std::enable_shared_from_this<Scrape> {
public:
  Scrape(tcp::socket socket, std::shared_ptr<std::atomic<unsigned>> active, MetricsRenderer render)
      : stream_(std::move(socket)), active_(std::move(active)), render_(std::move(render)) {
    parser_.header_limit(kMetricsHeaderBytes); parser_.body_limit(0);
  }
  ~Scrape() { active_->fetch_sub(1); }
  void Run() {
    stream_.expires_after(std::chrono::seconds(2));
    http::async_read(stream_, buffer_, parser_, [self = shared_from_this()](beast::error_code error, std::size_t) {
      if (error) return;
      const auto &request = self->parser_.get();
      self->response_.version(kHttp11);
      self->response_.keep_alive(false);
      self->response_.set(http::field::cache_control, "no-store");
      if (request.method() != http::verb::get) self->response_.result(http::status::method_not_allowed);
      else if (request.target() != "/metrics") self->response_.result(http::status::not_found);
      else {
        self->response_.result(http::status::ok);
        self->response_.set(http::field::content_type, "text/plain; version=0.0.4; charset=utf-8");
        self->response_.body() = self->render_();
      }
      self->response_.prepare_payload();
      self->stream_.expires_after(std::chrono::seconds(2));
      http::async_write(self->stream_, self->response_, [self](beast::error_code, std::size_t) {
        beast::error_code ignored;
        self->stream_.socket().shutdown(tcp::socket::shutdown_both, ignored);
      });
    });
  }
private:
  beast::tcp_stream stream_;
  beast::flat_buffer buffer_{kMetricsBufferBytes};
  http::request_parser<http::empty_body> parser_;
  http::response<http::string_body> response_;
  std::shared_ptr<std::atomic<unsigned>> active_;
  MetricsRenderer render_;
};

class Listener : public std::enable_shared_from_this<Listener> {
public:
  Listener(asio::io_context &io, unsigned short port, MetricsRenderer render)
      : acceptor_(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), port)), render_(std::move(render)) {}
  void Run() {
    acceptor_.async_accept([self = shared_from_this()](beast::error_code error, tcp::socket socket) {
      if (!error) {
        if (self->active_->fetch_add(1) < kConcurrentScrapes) std::make_shared<Scrape>(std::move(socket), self->active_, self->render_)->Run();
        else self->active_->fetch_sub(1);
      }
      if (self->acceptor_.is_open()) self->Run();
    });
  }
  void Stop() { beast::error_code ignored; acceptor_.close(ignored); }
private:
  tcp::acceptor acceptor_;
  MetricsRenderer render_;
  std::shared_ptr<std::atomic<unsigned>> active_ = std::make_shared<std::atomic<unsigned>>(0);
};
using Clock = std::chrono::steady_clock;

void SampleOfferModes(const std::string &database, const std::atomic<bool> &stopped, LedgerMetrics &metrics) {
  const auto rows = detail::BoundedQuery(database,
      "SELECT (d.destinations & 24) <> 0, p.allow_custom, "
      "count(*) FILTER (WHERE o.state=1), count(*) FILTER (WHERE o.state IN (2,3)), "
      "CASE WHEN bool_or(a.recorded_at IS NULL) FILTER (WHERE o.state=1) THEN 'NaN'::double precision "
      "ELSE coalesce(max(greatest(extract(epoch FROM now()-a.recorded_at),0)) FILTER (WHERE o.state=1),0) END, "
      "CASE WHEN bool_or(a.recorded_at IS NULL) FILTER (WHERE o.state IN (2,3)) THEN 'NaN'::double precision "
      "ELSE coalesce(max(greatest(extract(epoch FROM now()-a.recorded_at),0)) FILTER (WHERE o.state IN (2,3)),0) END "
      "FROM dswt.offers o JOIN dswt.offer_preferences p USING(trade_id) JOIN dswt.offer_destinations d USING(trade_id) "
      "LEFT JOIN dswt.audit_journal a ON a.table_name='offers' AND a.row_key->>'trade_id'=o.trade_id::text "
      "AND (a.after_image->>'last_event')::numeric=o.last_event "
      "WHERE o.state IN (1,2,3) GROUP BY 1,2",
      "dswt-metrics", stopped);
  if (!rows) return;
  enum Column { Gen5, AllowCustom, Queued, Pending, OldestQueue, OldestDelivery };
  for (int row = 0; row < PQntuples(rows.get()); ++row) {
    const bool gen5 = std::string_view(PQgetvalue(rows.get(), row, Gen5)) == "t";
    const bool custom = std::string_view(PQgetvalue(rows.get(), row, AllowCustom)) == "t";
    auto &mode = metrics.modes[gen5][custom];
    mode.queued = std::stoull(PQgetvalue(rows.get(), row, Queued));
    mode.pending = std::stoull(PQgetvalue(rows.get(), row, Pending));
    mode.oldest_queue_seconds = std::stod(PQgetvalue(rows.get(), row, OldestQueue));
    mode.oldest_delivery_seconds = std::stod(PQgetvalue(rows.get(), row, OldestDelivery));
  }
  metrics.mode_metrics_up = true;
}

// Pairs the matcher would accept, each aged by its newer offer's queue time.
void SampleMatchablePairs(const std::string &database, const std::atomic<bool> &stopped, LedgerMetrics &metrics) {
  const auto row = detail::BoundedQuery(database,
      ("WITH q AS (SELECT q.*,greatest(extract(epoch FROM clock_timestamp()-j.recorded_at),0) AS age FROM " +
       detail::kCandidates + " q LEFT JOIN dswt.audit_journal j ON j.table_name='offers' "
       "AND j.row_key->>'trade_id'=q.trade_id::text AND (j.after_image->>'last_event')::numeric=q.last_event), "
       "p AS (SELECT a.trade_id AS first,b.trade_id AS second,"
       "CASE WHEN a.age IS NULL OR b.age IS NULL THEN NULL ELSE least(a.age,b.age) END AS age "
       "FROM q a JOIN q b ON " + detail::kCompatiblePair + ") "
       "SELECT (SELECT count(DISTINCT t) FROM p,unnest(ARRAY[p.first,p.second]) t), "
       "CASE WHEN bool_or(age IS NULL) THEN 'NaN'::double precision ELSE coalesce(max(age),0) END FROM p").c_str(),
      "dswt-metrics", stopped);
  if (!row || PQntuples(row.get()) != 1) return;
  metrics.matchable_offers = std::stoull(PQgetvalue(row.get(), 0, 0));
  metrics.oldest_matchable_pair_seconds = std::stod(PQgetvalue(row.get(), 0, 1));
  metrics.matchable_up = true;
}

LedgerMetrics SampleLedgerMetrics(const std::string &database, const std::atomic<bool> &stopped) {
  LedgerMetrics metrics;
  auto row = detail::BoundedQuery(database,
      "SELECT count(*) FILTER (WHERE o.state=1), count(*) FILTER (WHERE o.state IN (2,3)), "
      "coalesce(max(greatest(extract(epoch FROM clock_timestamp()-a.recorded_at),0)) FILTER (WHERE o.state=1),0), "
      "coalesce(max(greatest(extract(epoch FROM clock_timestamp()-a.recorded_at),0)) FILTER (WHERE o.state IN (2,3)),0), "
      "count(*) FILTER (WHERE o.state=1 AND a.recorded_at IS NULL), "
      "count(*) FILTER (WHERE o.state IN (2,3) AND a.recorded_at IS NULL), "
      "(SELECT count(*) FROM dswt.matches), "
      "(SELECT count(*) FROM dswt.matches m JOIN dswt.offers x ON x.trade_id=m.first_trade_id "
      "JOIN dswt.offers y ON y.trade_id=m.second_trade_id WHERE x.state=4 AND y.state=4), "
      "(SELECT count(*) FROM dswt.offers WHERE state=4), "
      "(NOT pg_is_in_recovery() AND current_setting('fsync')='on' AND current_setting('full_page_writes')='on') "
      "FROM dswt.offers o LEFT JOIN dswt.audit_journal a ON a.table_name='offers' "
      "AND a.row_key->>'trade_id'=o.trade_id::text AND (a.after_image->>'last_event')::numeric=o.last_event "
      "WHERE o.state IN (1,2,3)",
      "dswt-metrics", stopped);
  if (!row || PQntuples(row.get()) != 1) return metrics;
  try {
    enum Column { Queued, Pending, OldestQueue, OldestDelivery, UnknownQueue, UnknownDelivery, Matched, Completed, Acknowledged, Up };
    metrics.queued = std::stoull(PQgetvalue(row.get(), 0, Queued));
    metrics.pending = std::stoull(PQgetvalue(row.get(), 0, Pending));
    metrics.oldest_queue_seconds = std::stod(PQgetvalue(row.get(), 0, OldestQueue));
    metrics.oldest_delivery_seconds = std::stod(PQgetvalue(row.get(), 0, OldestDelivery));
    metrics.unknown_queue_ages = std::stoull(PQgetvalue(row.get(), 0, UnknownQueue));
    metrics.unknown_delivery_ages = std::stoull(PQgetvalue(row.get(), 0, UnknownDelivery));
    metrics.matched = std::stoull(PQgetvalue(row.get(), 0, Matched));
    metrics.completed = std::stoull(PQgetvalue(row.get(), 0, Completed));
    metrics.acknowledged = std::stoull(PQgetvalue(row.get(), 0, Acknowledged));
    metrics.up = std::string_view(PQgetvalue(row.get(), 0, Up)) == "t";
  } catch (const std::exception &) { return {}; }
  if (metrics.up) {
    try { SampleOfferModes(database, stopped, metrics); }
    catch (const std::exception &) { metrics.mode_metrics_up = false; }
    try { SampleMatchablePairs(database, stopped, metrics); }
    catch (const std::exception &) { metrics.matchable_up = false; }
  }
  return metrics;
}
} // namespace

struct MetricsServer::Impl {
  asio::io_context io;
  std::shared_ptr<Listener> listener;
  std::mutex mutex;
  std::condition_variable changed;
  std::atomic<bool> stopped{false};
  std::thread sampler, network;
  Impl(unsigned short port, std::string database, MetricsRenderer render) : listener(std::make_shared<Listener>(io, port, std::move(render))) {
    listener->Run();
    try {
      network = std::thread([this] { try { io.run(); } catch (...) {} });
      if (!database.empty()) sampler = std::thread([this, database = std::move(database)] {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopped) {
          lock.unlock();
          Telemetry::Global().SetLedger(SampleLedgerMetrics(database, stopped));
          lock.lock();
          changed.wait_for(lock, kSampleInterval, [this] { return stopped.load(); });
        }
      });
    } catch (...) { Stop(); throw; }
  }
  void Stop() {
    { std::lock_guard<std::mutex> lock(mutex); stopped = true; }
    changed.notify_all();
    io.stop();
    if (network.joinable()) network.join();
    listener->Stop();
    if (sampler.joinable()) sampler.join();
  }
  ~Impl() { Stop(); }
};

MetricsServer::MetricsServer(unsigned short port, std::string database, MetricsRenderer render) {
  if (!render) render = [] { return Telemetry::Global().Render(); };
  if (port) impl_ = std::make_unique<Impl>(port, std::move(database), std::move(render));
}
MetricsServer::~MetricsServer() = default;

} // namespace dswt::server
