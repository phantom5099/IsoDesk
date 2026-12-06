#pragma once

#include "worker/capture/frame_provider.hpp"

namespace isodesk::worker {

class WgcFrameProvider final : public WindowFrameProvider {
public:
    [[nodiscard]] bool TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept override;

private:
    int fail_streak_{0};
};

} // namespace isodesk::worker
