#pragma once

#include <cstdint>
#include <expected>
#include <format>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>

namespace isodesk::core {

enum class ErrorDomain : std::uint8_t {
    Core = 0,
    PlatformWin32,
    GraphicsD3D,
};

enum class ErrorCode : std::uint16_t {
    InvalidArgument = 1,
    NotFound,
    AccessDenied,
    ParseFailed,
    DeviceLost,
    SystemCallFailed,
};

[[nodiscard]] constexpr std::string_view ToString(ErrorDomain domain) noexcept {
    switch (domain) {
        case ErrorDomain::Core: return "Core";
        case ErrorDomain::PlatformWin32: return "PlatformWin32";
        case ErrorDomain::GraphicsD3D: return "GraphicsD3D";
    }
    return "Unknown";
}

[[nodiscard]] constexpr std::string_view ToString(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::InvalidArgument: return "InvalidArgument";
        case ErrorCode::NotFound: return "NotFound";
        case ErrorCode::AccessDenied: return "AccessDenied";
        case ErrorCode::ParseFailed: return "ParseFailed";
        case ErrorCode::DeviceLost: return "DeviceLost";
        case ErrorCode::SystemCallFailed: return "SystemCallFailed";
    }
    return "Unknown";
}

struct Error {
    ErrorDomain domain{ErrorDomain::Core};
    ErrorCode code{ErrorCode::SystemCallFailed};
    std::int32_t native_code{0};
    std::string message;
    std::source_location location{std::source_location::current()};

    [[nodiscard]] static Error Make(
        ErrorDomain domain,
        ErrorCode code,
        std::string message,
        std::int32_t native_code = 0,
        std::source_location loc = std::source_location::current()) {
        return Error{domain, code, native_code, std::move(message), loc};
    }

    [[nodiscard]] std::string Format() const {
        return std::format(
            "[{}:{}] {} (native=0x{:08X}) @ {}:{}",
            ToString(domain),
            ToString(code),
            message,
            static_cast<std::uint32_t>(native_code),
            location.file_name(),
            location.line());
    }
};

template <typename T>
using Result = std::expected<T, Error>;

using Status = std::expected<void, Error>;

} // namespace isodesk::core

#define ISODESK_TRY(expr)                                                \
    do {                                                                 \
        if (auto&& isodesk_try_res_ = (expr); !isodesk_try_res_) {       \
            return std::unexpected(std::move(isodesk_try_res_.error())); \
        }                                                                \
    } while (false)
