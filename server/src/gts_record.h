#pragma once

#include "dswt/server/gts_store.h"
#include <ctime>
#include <string_view>

namespace dswt::server::gts {

inline constexpr std::size_t kProfileSize = 100, kRecord4Size = 292, kRecord5Size = 296;
inline constexpr std::size_t kPartySlot = 236, kCore = 136;
inline constexpr unsigned kEither = 3, kMaxResults = 7;
enum Status { Success = 1, Unavailable = 2, Lost = 3, Listed = 4, Empty = 5, CannotBeOffered = 8 };
std::string Reply(Status);
void Check(GtsProfile);
void Check(GtsGeneration, GtsCriteria);
void Check(GtsGeneration, const GtsUpload &);
std::size_t PartySize(GtsGeneration);
std::uint32_t Destination(GtsGeneration, unsigned game_version);
unsigned GameVersion(GtsGeneration, std::string_view record);
bool Accepts(std::string_view request, std::string_view offer);
std::string Deposit(GtsProfile, std::string record, std::time_t);
std::string Arrival(GtsProfile, std::string partner, std::string_view original, std::time_t);
} // namespace dswt::server::gts
