#include "gts_record.h"
#include "game_variant.h"

#include <climits>
#include <stdexcept>

namespace dswt::server::gts {
namespace {
constexpr std::size_t kPk5Party = 220;
constexpr std::size_t kOffer = 0xec, kRequest = 0xf0, kTrainer = 0xf6, kDeposit = 0xf8, kExchange = 0x100,
                      kPid = 0x108, kFlag4 = 0x121, kFlag5 = 0x123;
constexpr std::size_t kOfferLevel = 0xef, kRequestMinimum = 0xf3, kRequestMaximum = 0xf4;
constexpr unsigned kMaxSpecies4 = 493, kMaxSpecies5 = 649, kMaxLevel = 100;
constexpr std::size_t kCoreSpecies = 8, kCoreGender = 0x40;
constexpr unsigned kGenderMask = 3;
unsigned Byte(std::string_view s, std::size_t at) { return static_cast<unsigned char>(s[at]); }
unsigned Word(std::string_view s, std::size_t at) { return Byte(s, at) | (Byte(s, at + 1) << CHAR_BIT); }
void Timestamp(std::string &s, std::size_t at, std::time_t seconds) {
  std::tm utc{};
  if (!gmtime_r(&seconds, &utc))
    throw std::runtime_error("invalid GTS timestamp");
  constexpr unsigned kYearBase = 1900;
  const unsigned year = utc.tm_year + kYearBase;
  const char stamp[] = {0,
                        static_cast<char>(utc.tm_sec),
                        static_cast<char>(utc.tm_min),
                        static_cast<char>(utc.tm_hour),
                        static_cast<char>(utc.tm_mday),
                        static_cast<char>(utc.tm_mon + 1),
                        static_cast<char>(year & UCHAR_MAX),
                        static_cast<char>(year >> CHAR_BIT)};
  s.replace(at, sizeof(stamp), stamp, sizeof(stamp));
}
void SetOwner(std::string &s, std::uint32_t pid) {
  for (std::size_t i = 0; i < sizeof(pid); ++i) {
    s[kPid + i] = static_cast<char>(pid & UCHAR_MAX);
    pid >>= CHAR_BIT;
  }
}
} // namespace

std::string Reply(Status status) { return {static_cast<char>(status), '\0'}; }

std::size_t PartySize(GtsGeneration gen) { return gen == GtsGeneration::Four ? kPartySlot : kPk5Party; }

void Check(GtsProfile p) {
  if (!p.pid || (p.generation != GtsGeneration::Four && p.generation != GtsGeneration::Five))
    throw std::invalid_argument("invalid GTS profile");
}
void Check(GtsGeneration gen, GtsCriteria c) {
  if (!c.species || c.species > (gen == GtsGeneration::Four ? kMaxSpecies4 : kMaxSpecies5) || !c.gender ||
      c.gender > kEither || c.minimum > kMaxLevel || c.maximum > kMaxLevel || (c.maximum && c.minimum > c.maximum))
    throw std::invalid_argument("invalid GTS criteria");
}
void Check(GtsGeneration gen, const GtsUpload &u) {
  if (u.record.size() != (gen == GtsGeneration::Four ? kRecord4Size : kRecord5Size) || u.core.size() != kCore)
    throw std::invalid_argument("invalid GTS upload size");
  const auto *raw = reinterpret_cast<const unsigned char *>(u.record.data());
  const auto level = raw[kOfferLevel];
  Check(gen, {static_cast<std::uint16_t>(Word(u.record, kOffer)), raw[kOffer + 2], level, level});
  Check(gen, {static_cast<std::uint16_t>(Word(u.record, kRequest)), raw[kRequest + 2], raw[kRequestMinimum],
              raw[kRequestMaximum]});
  if (!level || Word(u.core, kCoreSpecies) != Word(u.record, kOffer) ||
      ((Byte(u.core, kCoreGender) >> 1) & kGenderMask) + 1 != raw[kOffer + 2])
    throw std::invalid_argument("invalid GTS offered summary");
}
std::uint32_t Destination(GtsGeneration gen, unsigned version) {
  if (gen == GtsGeneration::Five) {
    if (version == detail::Black || version == detail::White) return kDestinationBW;
    if (version == detail::Black2 || version == detail::White2) return kDestinationB2W2;
    return kGenVDestinations;
  }
  if (version == detail::Diamond || version == detail::Pearl) return kDestinationDP;
  if (version == detail::HeartGold || version == detail::SoulSilver) return kDestinationHGSS;
  if (version == detail::Platinum) return kDestinationPt;
  // An unidentified game can receive only a core that fits its entire generation.
  return kGenIVDestinations;
}

unsigned GameVersion(GtsGeneration gen, std::string_view record) {
  constexpr std::size_t kGameVersion4 = 0x122, kGameVersion5 = 0x124;
  return Byte(record, gen == GtsGeneration::Four ? kGameVersion4 : kGameVersion5);
}

bool Accepts(std::string_view request, std::string_view offer) {
  const auto gender = Byte(request, kRequest + 2), level = Byte(offer, kOfferLevel);
  const auto maximum = Byte(request, kRequestMaximum);
  return Word(request, kRequest) == Word(offer, kOffer) &&
         (gender == kEither || gender == Byte(offer, kOffer + 2)) && Byte(request, kRequestMinimum) <= level &&
         (!maximum || level <= maximum);
}
std::string Deposit(GtsProfile owner, std::string record, std::time_t now) {
  SetOwner(record, owner.pid);
  Timestamp(record, kDeposit, now);
  record.replace(kExchange, kPid - kExchange, kPid - kExchange, '\0');
  record[owner.generation == GtsGeneration::Four ? kFlag4 : kFlag5] = 0;
  return record;
}
std::string Arrival(GtsProfile owner, std::string partner, std::string_view original, std::time_t now) {
  partner.replace(kOffer, kTrainer - kOffer, original.substr(kOffer, kTrainer - kOffer));
  partner.replace(kDeposit, kExchange - kDeposit, original.substr(kDeposit, kExchange - kDeposit));
  SetOwner(partner, owner.pid);
  Timestamp(partner, kExchange, now);
  partner[owner.generation == GtsGeneration::Four ? kFlag4 : kFlag5] = 1;
  return partner;
}
} // namespace dswt::server::gts
