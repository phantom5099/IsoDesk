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

    [[nodiscard]] std::string Initialize(std::string_view profile_dir_utf8) noexcept;
    [[nodiscard]] bool ForbidsGdiPrint(const WindowCaptureContext& ctx) const noexcept override;
    [[nodiscard]] bool TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept override;

private:
    win32::UniqueHandle file_;
    win32::UniqueHandle mapping_;
    win32::UniqueMappedView view_;
};

} // namespace isodesk::worker
