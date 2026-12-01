#include "cipher.h"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <bit>
#include <numeric>
#include <stdexcept>

namespace dswt::match {
namespace {
using Byte = std::uint8_t;
constexpr unsigned kDeckSize = 256;
using Deck = std::array<Byte, kDeckSize>;
Deck Identity() {
  Deck d{};
  std::iota(d.begin(), d.end(), 0u);
  return d;
}
constexpr unsigned kBase64Input = 3, kBase64Output = 4;
constexpr int kDrawLimit = 11;
constexpr int kRatchetSeed = 3, kAvalancheSeed = 5, kPlainSeed = 7;
constexpr Byte kHeaderMask = 0xec, kSaltMask = 0xea;
constexpr unsigned kFlagBytes = 2;

void EncryptBody(std::string_view key, std::string &body) {
  auto deck = Identity();
  Byte sum = 0;
  std::size_t cursor = 0;
  for (unsigned top = deck.size() - 1; top > 0; --top) {
    unsigned slot;
    unsigned mask = std::bit_ceil(top + 1) - 1;
    unsigned draws = 0;
    do {
      sum = deck[sum] + static_cast<Byte>(key[cursor]);
      if (++cursor == key.size()) {
        cursor = 0;
        sum += key.size();
      }
      slot = sum & mask;
      if (++draws > kDrawLimit) slot %= top;
    } while (slot > top);
    std::swap(deck[top], deck[slot]);
  }

  Byte rotor = deck[1], ratchet = deck[kRatchetSeed], avalanche = deck[kAvalancheSeed];
  Byte plain = deck[kPlainSeed], cipher = deck[sum];
  for (char &octet : body) {
    ratchet += deck[rotor++];
    const Byte saved = deck[cipher];
    deck[cipher] = deck[ratchet];
    deck[ratchet] = deck[plain];
    deck[plain] = deck[rotor];
    deck[rotor] = saved;
    avalanche += deck[saved];
    const Byte first = deck[avalanche] + deck[rotor];
    const Byte second = deck[plain] + deck[cipher] + deck[ratchet];
    plain = static_cast<Byte>(octet);
    cipher = plain ^ deck[first] ^ deck[deck[second]];
    octet = static_cast<char>(cipher);
  }
}
} // namespace

std::string RandomBytes(std::size_t count) {
  std::string bytes(count, '\0');
  if (RAND_bytes(reinterpret_cast<unsigned char *>(bytes.data()), static_cast<int>(count)) != 1)
    throw std::runtime_error("random generator unavailable");
  return bytes;
}

std::string QrProof(const Game &game, std::string challenge) {
  auto deck = Identity();
  Byte j = 0;
  for (unsigned i = 0; i < deck.size(); ++i) {
    j += deck[i] + game.key[i % game.key.size()];
    std::swap(deck[i], deck[j]);
  }
  Byte index = 0;
  j = 0;
  for (char &octet : challenge) {
    index += static_cast<Byte>(octet) + 1;
    j += deck[index];
    std::swap(deck[index], deck[j]);
    octet ^= deck[static_cast<Byte>(deck[index] + deck[j])];
  }
  // QR2 encodes complete triples, including zero bytes in the final triple.
  while (challenge.size() % kBase64Input) challenge.push_back('\0');
  std::string result(challenge.size() / kBase64Input * kBase64Output + 1, '\0');
  EVP_EncodeBlock(reinterpret_cast<unsigned char *>(result.data()),
                  reinterpret_cast<const unsigned char *>(challenge.data()), static_cast<int>(challenge.size()));
  result.pop_back();
  return result;
}

std::string EncryptList(const Game &game, std::string challenge, std::string_view salt, std::string body) {
  if (challenge.size() != kChallengeBytes || salt.size() != kSaltBytes) throw InvalidPacket{};
  for (std::size_t i = 0; i < salt.size(); ++i) {
    const auto target = i * game.key[i % game.key.size()] % challenge.size();
    challenge[target] ^= challenge[i % challenge.size()] ^ salt[i];
  }
  EncryptBody(challenge, body);
  std::string header{static_cast<char>(kFlagBytes ^ kHeaderMask), 0, 0, static_cast<char>(salt.size() ^ kSaltMask)};
  return header.append(salt).append(body);
}
} // namespace dswt::match
