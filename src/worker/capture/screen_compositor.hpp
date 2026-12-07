#pragma once

#include "core/agent_seat_model.hpp"
#include "core/types.hpp"
#include "win32/frame_ring.hpp"
#include "win32/win32_raii.hpp"
#include "worker/capture/frame_provider.hpp"

#include <wincodec.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::worker {

class ScreenCompositor {
public:
    static constexpr int kMaxBlackFallbackStreak = 15;

    ScreenCompositor();
    ~ScreenCompositor();

    ScreenCompositor(const ScreenCompositor&) = delete;
    ScreenCompositor& operator=(const ScreenCompositor&) = delete;

    [[nodiscard]] bool Initialize(
        std::string_view profile_dir_utf8,
        bool host_fallback_mode,
        std::string& out_gl_frame_path) noexcept;

    void SyncStreamTargetFps(std::uint32_t target_fps) noexcept;

    [[nodiscard]] bool CaptureAndEncode(
        core::PxSize physical_size,
        core::PxRect logical_viewport,
        std::span<const core::AgentWindowSummary> physical_windows,
        std::span<const core::AnchoredUiaElement> logical_anchors,
        win32::FileBackedFrameRing& frame_ring,
        bool encode_jpeg,
        bool annotate_som,
        std::string& out_jpeg_base64);

    [[nodiscard]] core::PxRect ActiveFullBleedDocRect() const noexcept { return active_cdp_doc_rect_; }

    // Pure policy helper exposed for deterministic unit testing of window-scoped anti-flicker (`S-T01`).
    [[nodiscard]] static bool EvaluateFrameCachePolicy(
        std::uint64_t top_hwnd_id,
        bool frame_visually_valid,
        std::uint64_t& in_out_cached_hwnd_id,
        int& in_out_black_streak,
        bool& out_should_store_cache) noexcept;

private:
    struct PersistentDibSurface;

    bool host_fallback_mode_{false};
    win32::ComPtr<IWICImagingFactory> wic_;
    std::vector<std::unique_ptr<WindowFrameProvider>> providers_;
    std::unique_ptr<PersistentDibSurface> phys_surface_;
    std::unique_ptr<PersistentDibSurface> win_surface_;
    std::unique_ptr<PersistentDibSurface> out_surface_;

    core::PxRect active_cdp_doc_rect_{};
    std::vector<std::uint32_t> last_valid_frame_bgra_;
    int last_valid_w_{0};
    int last_valid_h_{0};
    std::uint64_t last_valid_hwnd_id_{0};
    std::uint64_t ring_valid_hwnd_id_{0};
    int black_fallback_streak_{0};
    std::uint32_t fast_push_counter_{0};
};

} // namespace isodesk::worker
