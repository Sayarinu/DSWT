#pragma once

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace dswt::server::wfc {
inline constexpr std::size_t kBodyLimit = 8192;
inline constexpr std::size_t kFrameLimit = 4096;
inline constexpr std::string_view kFinal = "\\final\\";
using Fields = std::map<std::string, std::string, std::less<>>;
enum class Failure { Malformed, Account, Collision, Token, Proof, Session, Buddy, Rate, Capacity, Internal, Count };
struct Rejected : std::exception {
  explicit Rejected(Failure why) : reason(why) {}
  Failure reason;
};

std::string Encode64(std::string_view bytes);
Fields ParseForm(std::string_view body);
std::string Form(const Fields &fields);
struct Command {
  std::string name;
  Fields fields;
  std::string value;
};
Command ParseCommand(std::string_view frame);
const std::string &Require(const Fields &fields, std::string_view name);
int Decimal(std::string_view text, int minimum, int maximum);
bool Digits(std::string_view text);
std::string RandomHex(unsigned bytes);
std::string NasChallenge();
std::string SessionKey();
std::string PasswordVerifier(std::string_view password, std::string_view salt);
bool Equal(std::string_view left, std::string_view right);
std::string Proof(const std::string &nas_challenge, const std::string &token, const std::string &first,
                  const std::string &second);
enum class Generation { IV, V };
struct GameFamily {
  const char *game, *product, *namespace_id, *partner, *save_code, *match_prefix;
};
inline constexpr GameFamily kGenIV{"pokemondpds", "10727", "0", "", "ADAJ", "GPCM3vMAT"};
inline constexpr GameFamily kGenV{"syachi2ds", "12230", "16", "11", "IRAJ", "GPCM90vMAT"};
constexpr const GameFamily &FamilyFor(Generation generation) {
  return generation == Generation::IV ? kGenIV : kGenV;
}
inline constexpr std::string_view kBuddyMessage = "1";

std::string FriendCode(std::uint32_t pid, Generation generation);
} // namespace dswt::server::wfc
