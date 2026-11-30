#include "buddy_wire.h"

#include <limits>

namespace dswt::server::wfc {
namespace {
constexpr std::size_t kStatusLimit = 255, kMessageLimit = 3500, kMatchLimit = 511;
constexpr int kLastDwcStatus = 6;
constexpr char kAuthText[] = "I have authorized your request to add me to your list";
} // namespace
const std::string &PeerId(const Fields &fields, std::string_view key) {
  const auto &id = Require(fields, key);
  Decimal(id, 1, std::numeric_limits<int>::max());
  return id;
}

std::string BuddyFrame(std::string_view type, const std::string &sender, const std::string &message) {
  return "\\bm\\" + std::string(type) + "\\f\\" + sender + "\\msg\\" + message + std::string(kFinal);
}

std::string NoticeFrame(Generation generation, const BuddyNotice &notice) {
  if (!notice.authorised) return BuddyFrame("2", notice.peer, notice.reason + "|signed|" + notice.signature);
  if (generation == Generation::V) return BuddyFrame("4", notice.peer, "");
  return BuddyFrame(kBuddyMessage, notice.peer, kAuthText);
}

std::string StatusMessage(const Command &cmd) {
  Decimal(cmd.value, 0, kLastDwcStatus);
  const auto &status = Require(cmd.fields, "statstring"), &location = Require(cmd.fields, "locstring");
  if (status.size() > kStatusLimit || location.size() > kStatusLimit || status.find('|') != status.npos ||
      location.find('|') != location.npos)
    throw Rejected(Failure::Malformed);
  return "|s|" + cmd.value + "|ss|" + status + "|ls|" + location + "|p|0";
}

void ValidateRoutedMessage(const Command &cmd, Generation generation) {
  const auto &msg = Require(cmd.fields, "msg");
  if (cmd.value != kBuddyMessage || msg == kAuthText) throw Rejected(Failure::Buddy);
  if (msg.size() > kMessageLimit) throw Rejected(Failure::Malformed);
  if (msg.starts_with(kGenIV.match_prefix) || msg.starts_with(kGenV.match_prefix)) {
    const std::string_view prefix = FamilyFor(generation).match_prefix;
    if (!msg.starts_with(prefix) || msg.size() <= prefix.size() || msg.size() > kMatchLimit)
      throw Rejected(Failure::Malformed);
  }
}

std::string BuddyList(const std::set<std::string> &buddies) {
  std::string list;
  for (const auto &id : buddies) {
    if (!list.empty()) list += ',';
    list += id;
  }
  return "\\bdy\\" + std::to_string(buddies.size()) + "\\list\\" + list + std::string(kFinal);
}

std::string ReverseList(const Fields &fields, const std::set<std::string> &buddies) {
  const auto count = Decimal(Require(fields, "numopids"), 1, kMaxBuddies);
  std::string_view ids = Require(fields, "opids");
  std::string result = "\\otherslist\\";
  for (int i = 0; i < count; ++i) {
    const auto end = ids.find('|');
    if ((end == ids.npos) != (i + 1 == count)) throw Rejected(Failure::Malformed);
    const std::string id(ids.substr(0, end));
    Decimal(id, 1, std::numeric_limits<int>::max());
    if (buddies.contains(id)) result += "\\o\\" + id;
    if (end != ids.npos) ids.remove_prefix(end + 1);
  }
  return result + "\\oldone\\" + std::string(kFinal);
}
} // namespace dswt::server::wfc
