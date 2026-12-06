#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::core {

[[nodiscard]] std::string AsciiLower(std::string_view s);
[[nodiscard]] std::string TruncateUtf8Safe(std::string_view s, std::size_t max_bytes);
[[nodiscard]] std::string SanitizeSingleLine(std::string_view s, std::size_t max_bytes);

// Standard RFC 4648 Base64 codec for binary screenshot payloads and encoded scripts.
[[nodiscard]] std::string EncodeBase64(std::span<const std::uint8_t> data);
[[nodiscard]] std::vector<std::uint8_t> DecodeBase64(std::string_view base64);

} // namespace isodesk::core
