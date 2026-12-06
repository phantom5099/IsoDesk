#pragma once

#include <charconv>
#include <cmath>
#include <compare>
#include <cstdint>
#include <optional>
#include <string_view>

namespace isodesk::core {

struct DipTag {};
struct PxTag {};

template <typename T, typename UnitTag>
struct Point2D {
    T x{};
    T y{};

    constexpr auto operator<=>(const Point2D&) const = default;
};

template <typename T, typename UnitTag>
struct Size2D {
    T width{};
    T height{};

    constexpr auto operator<=>(const Size2D&) const = default;
    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return width <= T{0} || height <= T{0};
    }
};

template <typename T, typename UnitTag>
struct Rect2D {
    T x{};
    T y{};
    T width{};
    T height{};

    constexpr auto operator<=>(const Rect2D&) const = default;

    [[nodiscard]] constexpr T Right() const noexcept { return x + width; }
    [[nodiscard]] constexpr T Bottom() const noexcept { return y + height; }

    [[nodiscard]] constexpr bool Contains(Point2D<T, UnitTag> pt) const noexcept {
        return pt.x >= x && pt.x <= (x + width) && pt.y >= y && pt.y <= (y + height);
    }

    [[nodiscard]] constexpr Point2D<T, UnitTag> Center() const noexcept {
        return {x + width / T{2}, y + height / T{2}};
    }
};

using DipPoint = Point2D<float, DipTag>;
using DipSize = Size2D<float, DipTag>;
using DipRect = Rect2D<float, DipTag>;

using PxPoint = Point2D<std::int32_t, PxTag>;
using PxSize = Size2D<std::int32_t, PxTag>;
using PxRect = Rect2D<std::int32_t, PxTag>;

[[nodiscard]] constexpr DipPoint ToDip(PxPoint p, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {static_cast<float>(p.x) / safe_scale, static_cast<float>(p.y) / safe_scale};
}

[[nodiscard]] inline PxSize ToPx(DipSize s, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {
        static_cast<std::int32_t>(std::lround(s.width * safe_scale)),
        static_cast<std::int32_t>(std::lround(s.height * safe_scale)),
    };
}

// Boundary parser (`S-C01`): parses "1280x720" / "1920X1080" into validated pixel dimensions.
[[nodiscard]] inline std::optional<PxSize> ParseResolutionSpec(
    std::string_view spec,
    std::int32_t min_w = 640,
    std::int32_t min_h = 480,
    std::int32_t max_w = 1920,
    std::int32_t max_h = 1080) noexcept {
    while (!spec.empty() && spec.front() == ' ') spec.remove_prefix(1);
    while (!spec.empty() && spec.back() == ' ') spec.remove_suffix(1);
    const auto xpos = spec.find_first_of("xX");
    if (xpos == std::string_view::npos || xpos == 0 || xpos + 1U >= spec.size()) {
        return std::nullopt;
    }
    const std::string_view w_str = spec.substr(0, xpos);
    const std::string_view h_str = spec.substr(xpos + 1U);
    std::int32_t w = 0;
    std::int32_t h = 0;
    const auto [wp, wec] = std::from_chars(w_str.data(), w_str.data() + w_str.size(), w);
    const auto [hp, hec] = std::from_chars(h_str.data(), h_str.data() + h_str.size(), h);
    if (wec != std::errc{} || wp != w_str.data() + w_str.size() ||
        hec != std::errc{} || hp != h_str.data() + h_str.size()) {
        return std::nullopt;
    }
    if (w < min_w || h < min_h || w > max_w || h > max_h) {
        return std::nullopt;
    }
    return PxSize{w, h};
}

} // namespace isodesk::core
