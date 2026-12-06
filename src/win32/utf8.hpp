#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace isodesk::win32 {

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8);
[[nodiscard]] std::string WideToUtf8(std::wstring_view wide);

// Resolves a sibling binary or asset located in the same directory as the running executable (`S-C03`).
[[nodiscard]] std::filesystem::path ResolveSiblingPath(std::wstring_view filename);

} // namespace isodesk::win32
