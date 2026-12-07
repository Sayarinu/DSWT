#include "codec.h"
#include "../trade_encoding.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <climits>
#include <numeric>
#include <stdexcept>

namespace dswt::server::gts {
namespace {
constexpr std::size_t kKeyBytes = 32, kTagBytes = 12, kSha1Bytes = 20;
constexpr unsigned kBase64Chars = 4, kBase64Bytes = 3, kHalfWord = 16;
constexpr unsigned kChecksum4 = 0x4a3b2c1d, kChecksum5 = 0x2db842b2;
constexpr unsigned kMultiplier = 69, kIncrement = 4369, kStateMask = 0x7fffffff;
constexpr unsigned kGen5HeaderWords = 3;
constexpr std::size_t kMaxEncoded =
    kBase64Chars * ((kWorkSize + kGen5HeaderWords * sizeof(std::uint32_t) + 2) / kBase64Bytes);
const char *Salt(GtsGeneration gen) {
  return gen == GtsGeneration::Four ? "sAdeqWo3voLeC5r16DYv" : "HZEdGCzcGGLvguqUEKQN";
}
std::string Sha1(std::string_view bytes) {
  std::array<unsigned char, kSha1Bytes> digest{};
  std::size_t size = 0;
  if (!EVP_Q_digest(nullptr, "SHA1", nullptr, bytes.data(), bytes.size(), digest.data(), &size) ||
      size != digest.size())
    throw std::runtime_error("GTS digest unavailable");
  return detail::HexBytes({reinterpret_cast<const char *>(digest.data()), size});
}
std::string Base64(std::string_view bytes) {
  std::string result(kBase64Chars * ((bytes.size() + 2) / kBase64Bytes) + 1, '\0');
  const auto size = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(result.data()),
                                    reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
  result.resize(size);
  std::replace(result.begin(), result.end(), '+', '-');
  std::replace(result.begin(), result.end(), '/', '_');
  return result;
}
std::uint32_t Word(std::string_view bytes, bool big) {
  std::uint32_t value = 0;
  for (std::size_t i = 0; i < sizeof(value); ++i)
    value = (value << CHAR_BIT) | static_cast<unsigned char>(bytes[big ? i : sizeof(value) - 1 - i]);
  return value;
}
} // namespace

std::string NewChallengeKey(std::string_view configured) {
  if (!configured.empty()) {
    if (configured.size() != 2 * kKeyBytes || configured.find_first_not_of("0123456789abcdef") != configured.npos)
      throw std::invalid_argument("invalid GTS challenge key");
    return detail::UnhexBytes(configured);
  }
  std::string key(kKeyBytes, '\0');
  if (RAND_bytes(reinterpret_cast<unsigned char *>(key.data()), key.size()) != 1)
    throw std::runtime_error("GTS random key unavailable");
  return key;
}

std::string Challenge(std::string_view key, GtsProfile player, std::string_view path, std::uint32_t now) {
  std::string stamp;
  detail::AppendUnsigned(stamp, now, sizeof(now));
  std::string message = stamp;
  detail::AppendUnsigned(message, player.pid, sizeof(player.pid));
  message.push_back(static_cast<char>(player.generation));
  message.append(path);
  std::array<unsigned char, EVP_MAX_MD_SIZE> tag{};
  unsigned size = 0;
  if (!HMAC(EVP_sha256(), key.data(), key.size(), reinterpret_cast<const unsigned char *>(message.data()),
            message.size(), tag.data(), &size) ||
      size < kTagBytes)
    throw std::runtime_error("GTS challenge unavailable");
  return detail::HexBytes(stamp.append(reinterpret_cast<const char *>(tag.data()), kTagBytes));
}

std::optional<std::uint32_t> Verify(std::string_view key, GtsProfile player, std::string_view path,
                                    std::string_view hash, std::uint32_t now) {
  if (hash.size() != 2 * kSha1Bytes || hash.find_first_not_of("0123456789abcdef") != hash.npos)
    return {};
  // Retail echoes only SHA1(salt || challenge). Reconstruct the bounded set of
  // possible issue times.
  for (unsigned age = 0; age <= std::min(now, kMaxAgeSeconds); ++age) {
    const auto expected = Sha1(Salt(player.generation) + Challenge(key, player, path, now - age));
    if (CRYPTO_memcmp(expected.data(), hash.data(), expected.size()) == 0)
      return now - age;
  }
  return {};
}

std::string Decode(GtsProfile player, std::string encoded) {
  if (encoded.empty() || encoded.size() > kMaxEncoded || encoded.size() % kBase64Chars)
    throw std::invalid_argument("invalid GTS data size");
  std::string standard = encoded;
  std::replace(standard.begin(), standard.end(), '-', '+');
  std::replace(standard.begin(), standard.end(), '_', '/');
  std::string bytes(standard.size(), '\0');
  const auto decoded = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(bytes.data()),
                                       reinterpret_cast<const unsigned char *>(standard.data()), standard.size());
  constexpr auto word = sizeof(std::uint32_t);
  if (decoded < static_cast<int>(2 * word))
    throw std::invalid_argument("invalid GTS data");
  bytes.resize(decoded - (standard.back() == '=') - (standard[standard.size() - 2] == '='));
  const bool four = player.generation == GtsGeneration::Four;
  auto canonical = Base64(bytes);
  // Retail Diamond and Pearl leave the unused low bits of the character before the '=' padding set.
  if (const auto last = encoded.find_last_not_of('='); last + 1 < encoded.size() && canonical.size() == encoded.size())
    canonical[last] = encoded[last];
  if (bytes.size() < (four ? 2 : kGen5HeaderWords) * word || canonical != encoded)
    throw std::invalid_argument("invalid GTS envelope");
  const auto sum = Word(bytes, true) ^ (four ? kChecksum4 : kChecksum5);
  bytes.erase(0, word);
  if (four) {
    auto state = sum | (sum << kHalfWord);
    for (char &c : bytes) {
      state = (kMultiplier * state + kIncrement) & kStateMask;
      c ^= static_cast<char>(state >> kHalfWord);
    }
  }
  if (std::accumulate(bytes.begin(), bytes.end(), 0U, [](unsigned a, unsigned char b) { return a + b; }) != sum ||
      Word(bytes, false) != player.pid)
    throw std::invalid_argument("invalid GTS checksum or player");
  bytes.erase(0, word);
  if (!four) {
    if (Word(bytes, false) != bytes.size() - word)
      throw std::invalid_argument("invalid GTS payload length");
    bytes.erase(0, word);
  }
  if (bytes.size() > kWorkSize)
    throw std::invalid_argument("oversized GTS payload");
  return bytes;
}
std::string Frame(GtsGeneration gen, std::string body) {
  if (gen == GtsGeneration::Five)
    body += Sha1(Salt(gen) + Base64(body) + Salt(gen));
  return body;
}
} // namespace dswt::server::gts
