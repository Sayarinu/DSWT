#include "gp_connection.h"

namespace dswt::server::wfc {
namespace {
// A zero-match page advances DWC's roster sync. A GP error stops the friend process.
constexpr char kEmptySearch[] = "\\bsrdone\\\\more\\0\\final\\";
constexpr char kInvalidRequest[] = "\\error\\\\err\\0\\errmsg\\Invalid GPSP request\\final\\";

asio::awaitable<std::string> SearchReply(State &state, const Command &cmd) {
  const auto &fields = cmd.fields;
  const auto &id = PeerId(fields, "profileid");
  auto owner = state.Find(id);
  if (!owner) throw Rejected(Failure::Session);
  owner->Session().CheckKey(fields);
  const auto generation = owner->Session().Family();
  const auto &family = FamilyFor(generation);
  if (!cmd.value.empty() || Require(fields, "namespaceid") != family.namespace_id) throw Rejected(Failure::Session);

  if (cmd.name == "otherslist" && generation == Generation::V) {
    auto result = ReverseList(fields, owner->Buddies());
    ++state.searches;
    co_return result;
  }
  if (cmd.name != "search") throw Rejected(Failure::Malformed);
  constexpr std::size_t kMaxLastname = 30;
  const auto &name = Require(fields, "lastname");
  if (name.empty() || name.size() > kMaxLastname) throw Rejected(Failure::Malformed);
  if (generation == Generation::V && Require(fields, "partnerid") != family.partner) throw Rejected(Failure::Session);
  const int skip = fields.contains("skip") ? Decimal(fields.at("skip"), 0, INT32_MAX) : 0;

  std::string result;
  try {
    if (!state.messages.Acquire(id)) throw Rejected(Failure::Rate);
    result = co_await state.Database([&] { return state.store.Search(generation, name, skip); });
    ++state.searches;
  } catch (const Rejected &e) {
    if (e.reason != Failure::Rate && e.reason != Failure::Capacity && e.reason != Failure::Internal) throw;
    state.Fail(e.reason);
    result = kEmptySearch;
  } catch (const std::exception &) {
    state.Fail(Failure::Internal);
    result = kEmptySearch;
  }
  if (state.Find(id) != owner) throw Rejected(Failure::Session);
  co_return result;
}
} // namespace

Task ServeGpsp(tcp::socket socket, State &state, std::unique_ptr<Quota::Permit> permit) {
  beast::tcp_stream stream(std::move(socket));
  try {
    stream.expires_after(kHandshakeTimeout);
    std::string buffer;
    const auto used = co_await asio::async_read_until(stream, asio::dynamic_buffer(buffer, kFrameLimit),
                                                      std::string(kFinal), use_awaitable);
    std::string result;
    try {
      const auto cmd = ParseCommand(std::string_view(buffer).substr(0, used));
      result = co_await SearchReply(state, cmd);
    } catch (const Rejected &e) {
      state.Fail(e.reason);
      if (e.reason != Failure::Malformed && e.reason != Failure::Session) co_return;
      result = kInvalidRequest;
    }
    stream.expires_after(kHandshakeTimeout);
    co_await asio::async_write(stream, asio::buffer(result), use_awaitable);
  } catch (const boost::system::system_error &) {
    state.Fail(Failure::Malformed);
  } catch (const std::exception &) {
    state.Fail(Failure::Internal);
  }
  permit.reset();
}
} // namespace dswt::server::wfc
