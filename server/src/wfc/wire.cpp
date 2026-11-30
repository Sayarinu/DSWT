#include "wire.h"
#include "../hex_digits.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <charconv>

namespace dswt::server::wfc {
namespace {
constexpr std::size_t kMaxFields = 40, kMaxKey = 32;
constexpr unsigned kBase64Block = 4, kDecodedBlock = 3;
constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-";
constexpr std::string_view kHex = "0123456789abcdef";
constexpr unsigned kMd5Bytes = 16, kProofSpaces = 48, kRandomMax = 32;
constexpr unsigned kVerifierBytes = 32;

bool Key(std::string_view text) {
  return !text.empty() && text.size() <= kMaxKey &&
         text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == text.npos;
}

std::string Decode64(std::string_view encoded) {
  if (encoded.size() % kBase64Block) throw Rejected(Failure::Malformed);
  std::string data(encoded);
  for (auto &c : data) {
    if (c == '.')
      c = '+';
    else if (c == '-')
      c = '/';
    else if (c == '*')
      c = '=';
    else if (kAlphabet.find(c) == kAlphabet.npos)
      throw Rejected(Failure::Malformed);
  }
  std::string decoded(data.size(), '\0');
  if (data.empty()) return decoded;
  const int size =
      EVP_DecodeBlock(reinterpret_cast<unsigned char *>(decoded.data()),
                      reinterpret_cast<const unsigned char *>(data.data()), static_cast<int>(data.size()));
  const auto padding = std::count(data.begin(), data.end(), '=');
  if (size < padding || padding > 2) throw Rejected(Failure::Malformed);
  decoded.resize(size - padding);
  if (Encode64(decoded) != encoded) throw Rejected(Failure::Malformed);
  return decoded;
}

std::string Hex(const unsigned char *data, std::size_t size) {
  std::string result(size * 2, '0');
  for (std::size_t i = 0; i < size; ++i) {
    result[2 * i] = kHex[data[i] >> kNibbleBits];
    result[2 * i + 1] = kHex[data[i] & kNibbleMask];
  }
  return result;
}

auto Md5(std::string_view input) {
  std::array<unsigned char, kMd5Bytes> digest{};
  std::size_t len = 0;
  if (!EVP_Q_digest(nullptr, "MD5", nullptr, input.data(), input.size(), digest.data(), &len) ||
      len != digest.size())
    throw std::runtime_error("WFC MD5 unavailable");
  return digest;
}
} // namespace

bool Digits(std::string_view text) { return !text.empty() && text.find_first_not_of("0123456789") == text.npos; }

int Decimal(std::string_view text, int minimum, int maximum) {
  int value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (!Digits(text) || result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < minimum || value > maximum ||
      (text.size() > 1 && text.front() == '0'))
    throw Rejected(Failure::Malformed);
  return value;
}

std::string Encode64(std::string_view bytes) {
  if (bytes.size() > kBodyLimit) throw Rejected(Failure::Malformed);
  std::string encoded(kBase64Block * ((bytes.size() + 2) / kDecodedBlock) + 1, '\0');
  const auto size =
      EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()),
                      reinterpret_cast<const unsigned char *>(bytes.data()), static_cast<int>(bytes.size()));
  encoded.resize(size);
  for (auto &c : encoded) {
    if (c == '+')
      c = '.';
    else if (c == '/')
      c = '-';
    else if (c == '=')
      c = '*';
  }
  return encoded;
}

Fields ParseForm(std::string_view body) {
  if (body.empty() || body.size() > kBodyLimit) throw Rejected(Failure::Malformed);
  Fields fields;
  for (;;) {
    const auto end = body.find('&');
    const auto pair = body.substr(0, end);
    const auto eq = pair.find('=');
    const auto key = pair.substr(0, eq);
    if (eq == pair.npos || !Key(key) || fields.size() >= kMaxFields) throw Rejected(Failure::Malformed);
    auto value = Decode64(pair.substr(eq + 1));
    // The profanity client appends an empty wtype after its optional typed value.
    if (!(key == "wtype" && value.empty() && fields.contains(key)) && !fields.emplace(key, std::move(value)).second)
      throw Rejected(Failure::Malformed);
    if (end == body.npos) return fields;
    body.remove_prefix(end + 1);
  }
}

std::string Form(const Fields &fields) {
  std::string result;
  for (const auto &[key, value] : fields) {
    if (!result.empty()) result += '&';
    result += key + '=' + Encode64(value);
  }
  return result;
}

Command ParseCommand(std::string_view frame) {
  if (frame.size() > kFrameLimit || !frame.ends_with(kFinal) || !frame.starts_with('\\'))
    throw Rejected(Failure::Malformed);
  frame.remove_suffix(kFinal.size());
  Command cmd;
  while (!frame.empty()) {
    frame.remove_prefix(1);
    const auto separator = frame.find('\\');
    const auto key = frame.substr(0, separator);
    if (!Key(key) || separator == frame.npos) throw Rejected(Failure::Malformed);
    frame.remove_prefix(separator + 1);
    const auto end = frame.find('\\');
    const auto value = frame.substr(0, end);
    auto printable = value;
    // DWC appends a single raw command octet after MAT and ASCII arguments after it.
    if (cmd.name == "bm" && cmd.value == kBuddyMessage && key == "msg") {
      for (std::string_view prefix : {kGenIV.match_prefix, kGenV.match_prefix}) {
        if (value.starts_with(prefix) && value.size() > prefix.size() && value[prefix.size()] != 0)
          printable.remove_prefix(prefix.size() + 1);
      }
    }
    if (std::any_of(printable.begin(), printable.end(), [](unsigned char c) { return c < ' ' || c > '~'; }))
      throw Rejected(Failure::Malformed);
    if (cmd.name.empty()) {
      if ((key == "status" && !Digits(value)) ||
          ((key == "login" || key == "logout" || key == "getprofile" || key == "updatepro" || key == "ka") &&
           !value.empty()))
        throw Rejected(Failure::Malformed);
      cmd.name = key;
      cmd.value = value;
    } else if (key == cmd.name || cmd.fields.size() >= kMaxFields || !cmd.fields.emplace(key, value).second) {
      throw Rejected(Failure::Malformed);
    }
    if (end == frame.npos) break;
    frame.remove_prefix(end);
  }
  if (cmd.name.empty()) throw Rejected(Failure::Malformed);
  return cmd;
}

const std::string &Require(const Fields &fields, std::string_view name) {
  auto it = fields.find(name);
  if (it == fields.end()) throw Rejected(Failure::Malformed);
  return it->second;
}

std::string RandomHex(unsigned bytes) {
  std::array<unsigned char, kRandomMax> data{};
  if (bytes > data.size() || RAND_bytes(data.data(), bytes) != 1)
    throw std::runtime_error("WFC randomness unavailable");
  return Hex(data.data(), bytes);
}

std::string NasChallenge() {
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  constexpr unsigned kLength = 8;
  constexpr unsigned kUniformRange = (UINT8_MAX + 1) / alphabet.size() * alphabet.size();
  std::array<unsigned char, kLength> bytes{};
  std::string result;
  while (result.size() < kLength) {
    if (RAND_bytes(bytes.data(), bytes.size()) != 1) throw std::runtime_error("WFC randomness unavailable");
    for (auto byte : bytes) {
      if (byte < kUniformRange) result += alphabet[byte % alphabet.size()];
      if (result.size() == kLength) break;
    }
  }
  return result;
}

std::string SessionKey() {
  std::uint32_t key = 0;
  while (key == 0) {
    if (RAND_bytes(reinterpret_cast<unsigned char *>(&key), sizeof(key)) != 1)
      throw std::runtime_error("WFC randomness unavailable");
    key &= INT32_MAX;
  }
  return std::to_string(key);
}

std::string PasswordVerifier(std::string_view password, std::string_view salt) {
  std::array<unsigned char, kVerifierBytes> data{};
  std::string salted(salt);
  salted.append(password);
  std::size_t length = 0;
  if (!EVP_Q_digest(nullptr, "SHA256", nullptr, salted.data(), salted.size(), data.data(), &length) ||
      length != data.size())
    throw std::runtime_error("WFC credential verifier unavailable");
  return Hex(data.data(), data.size());
}

bool Equal(std::string_view left, std::string_view right) {
  return left.size() == right.size() && CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0;
}

std::string Proof(const std::string &nas_challenge, const std::string &token, const std::string &first,
                  const std::string &second) {
  const auto password = Md5(nas_challenge);
  const auto hash = Hex(password.data(), password.size());
  const auto response = Md5(hash + std::string(kProofSpaces, ' ') + token + first + second + hash);
  return Hex(response.data(), response.size());
}

std::string FriendCode(std::uint32_t pid, Generation generation) {
  constexpr unsigned kBitsPerByte = 8, kCrcHighBit = 0x80, kCrcPolynomial = 0x07, kChecksumMask = 0x7f;
  constexpr unsigned kProfileBits = 32, kDecimalGroup = 4;
  std::string input;
  for (unsigned i = 0; i < sizeof(pid); ++i)
    input += static_cast<char>(pid >> (kBitsPerByte * i));
  const std::string_view code = FamilyFor(generation).save_code;
  input.append(code.rbegin(), code.rend());
  std::uint8_t checksum = 0;
  if (generation == Generation::IV) {
    for (unsigned char byte : input) {
      checksum ^= byte;
      for (unsigned bit = 0; bit < kBitsPerByte; ++bit)
        checksum = (checksum << 1) ^ ((checksum & kCrcHighBit) ? kCrcPolynomial : 0);
    }
    checksum &= kChecksumMask;
  } else {
    checksum = Md5(input).front() >> 1;
  }
  const auto number = (static_cast<std::uint64_t>(checksum) << kProfileBits) | pid;
  auto digits = std::to_string(number);
  constexpr auto kDigits = 3 * kDecimalGroup;
  digits.insert(0, kDigits - digits.size(), '0');
  return digits.substr(0, kDecimalGroup) + '-' + digits.substr(kDecimalGroup, kDecimalGroup) + '-' +
         digits.substr(2 * kDecimalGroup);
}
} // namespace dswt::server::wfc
