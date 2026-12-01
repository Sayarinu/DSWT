#include "nas.h"

#include <algorithm>
#include <array>
#include <ctime>

namespace dswt::server::wfc {
namespace {
constexpr unsigned kNasIdLength = 13, kPasswordMax = 6, kSaveLength = 11, kServiceLength = 4;
constexpr unsigned kMaxWords = 50, kGameCodeBytes = 4;
constexpr std::string_view kGtsServiceCode = "0000";
constexpr auto kGen5GameCodePrefixes = std::to_array<std::string_view>({"IRA", "IRB", "IRD", "IRE"});
constexpr char kWordFilterOk[] = "000", kLoginOk[] = "001", kCreated[] = "002", kLocated[] = "007";
std::string Datetime() {
  const auto now = std::time(nullptr);
  std::tm utc{};
  constexpr unsigned kDatetimeBuffer = 15;
  std::array<char, kDatetimeBuffer> text{};
  if (!gmtime_r(&now, &utc) || !std::strftime(text.data(), text.size(), "%Y%m%d%H%M%S", &utc))
    throw std::runtime_error("WFC time unavailable");
  return text.data();
}

Fields WordFilter(const Fields &input) {
  const auto &words = Require(input, "words");
  if (Require(input, "wenc") != "UTF-16LE" || words.size() % 2) throw Rejected(Failure::Malformed);
  unsigned count = 1;
  for (std::size_t i = 0; i < words.size(); i += 2)
    if (words[i] == '\t' && words[i + 1] == '\0') ++count;
  if (count > kMaxWords) throw Rejected(Failure::Malformed);
  return {{"returncd", kWordFilterOk}, {"prwords", std::string(count, '0')}};
}
} // namespace

Fields Nas(const Store &store, std::string_view path, const Fields &input, const std::string &service_host,
           const std::string &address) {
  if (path == "/pr") return WordFilter(input);
  const auto &action = Require(input, "action");
  const auto &id = Require(input, "userid");
  const auto &password = Require(input, "passwd");
  if (!Digits(id) || id.size() != kNasIdLength || !Digits(password) || password.size() > kPasswordMax)
    throw Rejected(Failure::Malformed);
  if (action == "acctcreate") {
    store.Create(id, password);
    return {{"returncd", kCreated}, {"retry", "0"}, {"datetime", Datetime()}, {"userid", id}};
  }
  const auto cartridge = input.find("gamecd");
  const std::string game = cartridge != input.end() && cartridge->second.size() == kGameCodeBytes
                             ? cartridge->second : "";
  if (action == "SVCLOC") {
    const auto &svc = Require(input, "svc");
    if (svc.size() != kServiceLength || !Digits(svc)) throw Rejected(Failure::Malformed);
    const bool gen5 = std::ranges::any_of(kGen5GameCodePrefixes, [&](auto prefix) { return game.starts_with(prefix); });
    return {{"returncd", kLocated},
            {"svchost", service_host},
            {"servicetoken", store.ServiceToken(id, password, address, game, gen5 && svc == kGtsServiceCode)},
            {"statusdata", "Y"}};
  }
  if (action != "login") throw Rejected(Failure::Malformed);
  const auto &save = Require(input, "gsbrcd");
  if (save.size() != kSaveLength ||
      save.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != save.npos)
    throw Rejected(Failure::Malformed);
  auto ticket = store.Issue(id, password, save, game);
  return {{"returncd", kLoginOk},          {"retry", "0"},
          {"locator", "gamespy.com"},      {"datetime", Datetime()},
          {"challenge", ticket.challenge}, {"token", ticket.token}};
}
} // namespace dswt::server::wfc
