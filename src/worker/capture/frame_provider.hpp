#pragma once

#include "core/agent_seat_model.hpp"
#include "core/types.hpp"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace isodesk::worker {

struct WindowCaptureContext {
    HWND hwnd{nullptr};
    const core::AgentWindowSummary* window{nullptr};
    std::size_t total_windows{0};
    bool host_fallback_mode{false};
    bool is_responsive{true};
    bool content_captured{false};
    bool unchanged_since_last_push{false};
    bool allow_unchanged_skip{false};
    bool annotate_som{false};
    bool high_priority_capture{false};
    IWICImagingFactory* wic{nullptr};
    std::uint32_t* canvas_bgra{nullptr};
    int canvas_w{0};
    int canvas_h{0};
    core::PxPoint canvas_origin{0, 0};
    core::PxRect viewport_rect{};
    core::PxRect* out_full_bleed_doc_rect{nullptr};
};

enum class CaptureStage : std::uint8_t {
    PreGdi,
    PostGdi,
};

class WindowFrameProvider {
public:
    virtual ~WindowFrameProvider() = default;
    virtual void SetStreamTargetFps(std::uint32_t target_fps) noexcept {
        (void)target_fps;
    }
    [[nodiscard]] virtual bool ForbidsGdiPrint(const WindowCaptureContext& ctx) const noexcept {
        (void)ctx;
        return false;
    }
    [[nodiscard]] virtual bool SupportsDirectViewportCapture(const WindowCaptureContext& ctx) const noexcept {
        (void)ctx;
        return false;
    }
    [[nodiscard]] virtual bool TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept = 0;
};

[[nodiscard]] inline bool HasNonBlackRegion(
    const std::uint32_t* px,
    int buf_w,
    int buf_h,
    int rx,
    int ry,
    int rw,
    int rh) noexcept {
    if (px == nullptr || buf_w <= 0 || buf_h <= 0 || rw <= 4 || rh <= 4) {
        return false;
    }
    const int x0 = std::clamp(rx, 0, buf_w - 1);
    const int y0 = std::clamp(ry, 0, buf_h - 1);
    const int x1 = std::clamp(rx + rw, x0 + 1, buf_w);
    const int y1 = std::clamp(ry + rh, y0 + 1, buf_h);
    const int step_x = std::max(1, (x1 - x0) / 32);
    const int step_y = std::max(1, (y1 - y0) / 32);

    int non_black = 0;
    for (int y = y0; y < y1; y += step_y) {
        const std::uint32_t* row = px + static_cast<std::size_t>(y) * buf_w;
        for (int x = x0; x < x1; x += step_x) {
            if ((row[x] & 0x00FFFFFFU) != 0U && ++non_black >= 4) {
                return true;
            }
        }
    }
    return false;
}

// Distinguishes rendered UI / 3D content from uniform unpainted shells (`#FFFFFF` / `#202020`) returned by `PrintWindow`
// when DirectComposition swapchains are occluded in headless sessions.
[[nodiscard]] inline bool HasVariedVisualContent(
    const std::uint32_t* px,
    int buf_w,
    int buf_h,
    int rx,
    int ry,
    int rw,
    int rh) noexcept {
    if (px == nullptr || buf_w <= 0 || buf_h <= 0 || rw <= 8 || rh <= 8) {
        return false;
    }
    const int x0 = std::clamp(rx, 0, buf_w - 1);
    const int y0 = std::clamp(ry, 0, buf_h - 1);
    const int x1 = std::clamp(rx + rw, x0 + 1, buf_w);
    const int y1 = std::clamp(ry + rh, y0 + 1, buf_h);
    const int step_x = std::max(1, (x1 - x0) / 24);
    const int step_y = std::max(1, (y1 - y0) / 24);

    int non_black = 0;
    int edge_jumps = 0;
    std::uint16_t buckets[8]{};
    int num_buckets = 0;

    for (int y = y0; y < y1; y += step_y) {
        const std::uint32_t* row = px + static_cast<std::size_t>(y) * buf_w;
        std::uint32_t prev_c = row[x0] & 0x00FFFFFFU;
        for (int x = x0; x < x1; x += step_x) {
            const std::uint32_t c = row[x] & 0x00FFFFFFU;
            if (c != 0U) ++non_black;

            const int r = static_cast<int>((c >> 16U) & 0xFFU);
            const int g = static_cast<int>((c >> 8U) & 0xFFU);
            const int b = static_cast<int>(c & 0xFFU);

            const int pr = static_cast<int>((prev_c >> 16U) & 0xFFU);
            const int pg = static_cast<int>((prev_c >> 8U) & 0xFFU);
            const int pb = static_cast<int>(prev_c & 0xFFU);
            if (std::abs(r - pr) + std::abs(g - pg) + std::abs(b - pb) >= 24) {
                ++edge_jumps;
            }
            prev_c = c;

            const auto q = static_cast<std::uint16_t>(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
            bool known = false;
            for (int bi = 0; bi < num_buckets; ++bi) {
                if (buckets[bi] == q) {
                    known = true;
                    break;
                }
            }
            if (!known && num_buckets < 8) {
                buckets[num_buckets++] = q;
            }
            if (non_black >= 4 && (num_buckets >= 3 || edge_jumps >= 4)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace isodesk::worker
