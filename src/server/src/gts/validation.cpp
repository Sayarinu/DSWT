#include "validation.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <cstdint>
#include <stdexcept>

namespace dswt::server::gts {
bool ValidServiceToken(std::string_view token) {
  return token.size() == kServiceTokenBytes && token.find_first_not_of("0123456789abcdef") == token.npos;
}

bool IsCheckBody(std::string_view body) {
  return body.size() == kCheckBodySize && ValidServiceToken(body.substr(0, kServiceTokenBytes)) &&
         body[kServiceTokenBytes] == '\0' &&
         body.substr(kServiceTokenBytes + 1, sizeof(kCheckType)) == std::string_view(kCheckType, sizeof(kCheckType));
}

std::string CheckResponse(std::string_view receipt) {
  // On a completed check the overall status is zero. A BE32 result of one
  // invokes the game's rename/recheck and then its ordinary refusal.
  constexpr std::size_t kResultEnd = 1 + sizeof(std::uint32_t);
  constexpr char kCheckRefused = 1;
  std::string body(kResultEnd, '\0');
  if (receipt.empty()) {
    body.back() = kCheckRefused;
    body.resize(kResultEnd + kReceiptBytes, '\0');
  } else {
    if (receipt.size() != kReceiptBytes) throw std::runtime_error("invalid validation receipt");
    body.append(receipt);
  }
  return body;
}

std::string SignCore(std::string_view key, std::string_view core) {
  // Each authenticated GP login owns an independent secret. The client
  // transports the full 128-byte field verbatim between the two services.
  std::string receipt(kReceiptBytes, '\0');
  unsigned size = 0;
  if (!HMAC(EVP_sha256(), key.data(), key.size(), reinterpret_cast<const unsigned char *>(core.data()), core.size(),
            reinterpret_cast<unsigned char *>(receipt.data()), &size) || size != SHA256_DIGEST_LENGTH)
    throw std::runtime_error("validation signature unavailable");
  return receipt;
}

bool MatchesReceipt(std::string_view key, std::string_view core, std::string_view receipt) {
  return receipt.size() == kReceiptBytes && CRYPTO_memcmp(receipt.data(), SignCore(key, core).data(), kReceiptBytes) == 0;
}
} // namespace dswt::server::gts
