#include "nas.h"

#include <algorithm>
#include <array>
#include <ctime>
#include <span>

namespace dswt::server::wfc {
namespace {
constexpr unsigned kNasIdLength = 13, kPasswordMax = 6, kSaveLength = 11, kServiceLength = 4;
constexpr unsigned kMaxWords = 50, kGameCodeBytes = 4;
constexpr std::string_view kGtsServiceCode = "0000";
constexpr auto kGen4GameCodePrefixes = std::to_array<std::string_view>({"ADA", "APA", "CPU", "IPK", "IPG"});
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

bool Matches(std::span<const std::string_view> prefixes, std::string_view game) {
  return std::ranges::any_of(prefixes, [&](auto prefix) { return game.starts_with(prefix); });
}

// A game's first login has no save code yet. Its profile takes the family's shared
// code instead, which keeps it apart from saved codes and from the other family.
std::string SaveCode(const std::string &save, std::string_view game) {
  if (save.empty()) {
    if (Matches(kGen4GameCodePrefixes, game)) return kGenIV.save_code;
    if (Matches(kGen5GameCodePrefixes, game)) return kGenV.save_code;
    throw Rejected(Failure::Malformed);
  }
  if (save.size() != kSaveLength ||
      save.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != save.npos)
    throw Rejected(Failure::Malformed);
  return save;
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
    const bool gen5 = Matches(kGen5GameCodePrefixes, game);
    return {{"returncd", kLocated},
            {"svchost", service_host},
            {"servicetoken", store.ServiceToken(id, password, address, game, gen5 && svc == kGtsServiceCode)},
            {"statusdata", "Y"}};
  }
  if (action != "login") throw Rejected(Failure::Malformed);
  const auto &save = Require(input, "gsbrcd");
  auto ticket = store.Issue(id, password, SaveCode(save, game), game);
  // DWC_NASLoginAsync sends no save code. The GTS screens use it and never log in to GP.
  if (save.empty()) store.RecordNasLogin(ticket.profile, address, game);
  return {{"returncd", kLoginOk},          {"retry", "0"},
          {"locator", "gamespy.com"},      {"datetime", Datetime()},
          {"challenge", ticket.challenge}, {"token", ticket.token}};
}
} // namespace dswt::server::wfc
