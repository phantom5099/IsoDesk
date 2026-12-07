#pragma once

#include "win32/win32_raii.hpp"
#include "worker/capture/frame_provider.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace isodesk::worker {

class GlShmFrameProvider final : public WindowFrameProvider {
public:
    GlShmFrameProvider() = default;
    ~GlShmFrameProvider() override = default;

    [[nodiscard]] std::string Initialize(
        std::string_view profile_dir_utf8,
        bool host_fallback_mode = false) noexcept;
    void SetStreamTargetFps(std::uint32_t target_fps) noexcept override;
    [[nodiscard]] bool ForbidsGdiPrint(const WindowCaptureContext& ctx) const noexcept override;
    [[nodiscard]] bool SupportsDirectViewportCapture(const WindowCaptureContext& ctx) const noexcept override;
    [[nodiscard]] bool TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept override;

private:
    win32::UniqueHandle file_;
    win32::UniqueHandle mapping_;
    win32::UniqueMappedView view_;
    std::uint64_t last_pushed_seq_{0};
    std::uint64_t last_pushed_hwnd_id_{0};
    core::PxRect last_pushed_viewport_{};
};

} // namespace isodesk::worker
