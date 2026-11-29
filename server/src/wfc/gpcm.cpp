#include "gpcm.h"

#include <charconv>

namespace dswt::server::wfc {
namespace {
constexpr unsigned kChallengeBytes = 8, kClientChallengeMax = 32, kTokenMax = 300, kDigestLength = 32;
constexpr unsigned kLastnameMax = 30, kSignatureBytes = 16;
const std::string &Number(const Fields &fields, std::string_view key) {
  const auto &text = Require(fields, key);
  int value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (!Digits(text) || result.ec != std::errc{} || value <= 0) throw Rejected(Failure::Malformed);
  return text;
}
} // namespace
GpSession::GpSession() : challenge_(RandomHex(kChallengeBytes)) {}
std::string GpSession::Greeting() const { return "\\lc\\1\\challenge\\" + challenge_ + "\\id\\1\\final\\"; }

void GpSession::CheckKey(const Fields &fields) const {
  if (!Online() || !Equal(Require(fields, "sesskey"), key_)) throw Rejected(Failure::Session);
}

std::optional<std::string> GpSession::Handle(const Store &store, const Command &cmd, const std::string &address) {
  const auto &f = cmd.fields;
  if (!Online()) {
    if (cmd.name != "login") throw Rejected(Failure::Session);
    const auto &id = Number(f, "id");
    const auto &token = Require(f, "authtoken");
    const auto &client = Require(f, "challenge");
    const auto &response = Require(f, "response");
    if (token.empty() || token.size() > kTokenMax || client.empty() || client.size() > kClientChallengeMax ||
        response.size() != kDigestLength)
      throw Rejected(Failure::Malformed);
    const auto &game = Require(f, "gamename");
    generation_ = game == kGenIV.game ? Generation::IV : Generation::V;
    const auto &family = FamilyFor(generation_);
    if (game != family.game || Require(f, "productid") != family.product ||
        Require(f, "namespaceid") != family.namespace_id ||
        (generation_ == Generation::V && Require(f, "partnerid") != family.partner))
      throw Rejected(Failure::Session);
    Decimal(Require(f, "port"), 0, UINT16_MAX);
    const auto identity = store.Redeem(token, client, challenge_, response, generation_, address);
    profile_ = identity.profile;
    key_ = SessionKey();
    return "\\lc\\2\\sesskey\\" + key_ + "\\userid\\" + identity.user + "\\profileid\\" + profile_ + "\\proof\\" +
           Proof(identity.challenge, token, challenge_, client) + "\\id\\" + id + "\\final\\";
  }
  if (cmd.name == "ka") return "\\ka\\\\final\\";
  if (cmd.name == "login") throw Rejected(Failure::Session);
  if (cmd.name != "logout" && cmd.name != "getprofile" && cmd.name != "updatepro") {
    if (f.contains("sesskey") && f.at("sesskey") != key_) throw Rejected(Failure::Session);
    return std::nullopt;
  }
  CheckKey(f);
  if (cmd.name == "logout") {
    key_.clear();
    return "";
  }
  if (cmd.name == "getprofile") {
    const auto &profile = Number(f, "profileid");
    const auto &id = Number(f, "id");
    return "\\pi\\\\profileid\\" + profile + "\\lastname\\" + store.Lastname(profile, generation_) + "\\sig\\" +
           RandomHex(kSignatureBytes) + "\\id\\" + id + "\\final\\";
  }
  // Only the lastname in a retail updatepro is needed for login read-back.
  if (!f.contains("lastname")) return "";
  const auto &name = Require(f, "lastname");
  if (name.size() > kLastnameMax) throw Rejected(Failure::Malformed);
  store.Update(profile_, name);
  return "";
}
} // namespace dswt::server::wfc
