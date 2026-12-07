#pragma once

#include "worker/capture/frame_provider.hpp"

#include <memory>
#include <string>
#include <string_view>

namespace isodesk::worker {

class CdpFrameProvider final : public WindowFrameProvider {
public:
    explicit CdpFrameProvider(std::string_view profile_dir_utf8);
    ~CdpFrameProvider() override;

    [[nodiscard]] bool SupportsDirectViewportCapture(const WindowCaptureContext& ctx) const noexcept override;
    [[nodiscard]] bool TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept override;

private:
    struct ClientImpl;
    std::string profile_dir_utf8_;
    std::unique_ptr<ClientImpl> client_;
};

} // namespace isodesk::worker
