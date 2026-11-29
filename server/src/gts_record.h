#pragma once

#include "dswt/server/gts_store.h"
#include <ctime>
#include <string_view>

namespace dswt::server::gts {

inline constexpr std::size_t kPartySlot = 236, kCore = 136;
inline constexpr unsigned kEither = 3, kMaxResults = 7;
enum Status { Success = 1, Unavailable = 2, Lost = 3, Listed = 4, Empty = 5 };
std::string Reply(Status);
void Check(GtsProfile);
void Check(GtsGeneration, GtsCriteria);
void Check(GtsGeneration, const GtsUpload &);
std::size_t PartySize(GtsGeneration);
bool Accepts(std::string_view request, std::string_view offer);
std::string Deposit(GtsProfile, std::string record, std::time_t);
std::string Arrival(GtsProfile, std::string partner, std::string_view original, std::time_t);
} // namespace dswt::server::gts
