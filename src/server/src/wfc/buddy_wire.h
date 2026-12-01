#pragma once
#include "store.h"


namespace dswt::server::wfc {
inline constexpr std::size_t kReasonLimit = 1024, kSignatureLength = 32;
inline constexpr std::string_view kBuddyRevoked = "6", kBuddyStatus = "100";
inline constexpr char kOffline[] = "|s|0|ss||ls||p|0", kOnline[] = "|s|1|ss||ls||p|0";
std::string BuddyFrame(std::string_view type, const std::string &sender, const std::string &message);
std::string NoticeFrame(Generation generation, const BuddyNotice &notice);
std::string StatusMessage(const Command &cmd);
void ValidateRoutedMessage(const Command &cmd, Generation generation);
std::string BuddyList(const std::set<std::string> &buddies);
std::string ReverseList(const Fields &fields, const std::set<std::string> &buddies);
const std::string &PeerId(const Fields &fields, std::string_view key);
} // namespace dswt::server::wfc
