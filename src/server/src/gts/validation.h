#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace dswt::server::gts {
inline constexpr char kValidationPath[] = "/pokemon/validate";
inline constexpr std::size_t kServiceTokenBytes = 48, kPk5Party = 220, kReceiptBytes = 128;
inline constexpr char kCheckType[] = {'\0', '\1'};
inline constexpr std::size_t kCheckHeader = kServiceTokenBytes + 1 + sizeof(kCheckType);
inline constexpr std::size_t kCheckBodySize = kCheckHeader + kPk5Party;

bool ValidServiceToken(std::string_view token);
bool IsCheckBody(std::string_view body);
std::string CheckResponse(std::string_view receipt);
std::string SignCore(std::string_view key, std::string_view core);
bool MatchesReceipt(std::string_view key, std::string_view core, std::string_view receipt);
} // namespace dswt::server::gts
