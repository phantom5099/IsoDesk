#pragma once

#include "core/mcp_protocol.hpp"
#include "core/types.hpp"
#include "win32/frame_ring.hpp"
#include "worker/capture/screen_compositor.hpp"
#include "worker/display/display_viewport.hpp"
#include "worker/input/input_injector.hpp"
#include "worker/process/process_manager.hpp"
#include "worker/uia/uia_inspector.hpp"

#include <optional>
#include <string_view>

namespace isodesk::worker {

class WorkerRpcEngine {
public:
    [[nodiscard]] bool Initialize(
        std::string_view profile_dir_utf8,
        bool host_fallback_mode,
        std::optional<core::PxSize> initial_resolution = std::nullopt) noexcept;

    [[nodiscard]] core::JsonValue ExecuteRpc(
        const core::JsonValue& req,
        win32::FileBackedFrameRing& frame_ring);

    void RefreshPipFrameOnly(win32::FileBackedFrameRing& frame_ring) noexcept;
    void SyncPipStreamTargetFps(std::uint32_t target_fps) noexcept;

private:
    void SyncForegroundFocusInIsolationSession(std::span<const core::AgentWindowSummary> phys_wins) noexcept;

    [[nodiscard]] core::JsonValue HandleHello(const core::JsonValue& req);
    [[nodiscard]] core::JsonValue HandleLaunchApp(
        const core::JsonValue& req,
        win32::FileBackedFrameRing& frame_ring);
    [[nodiscard]] core::JsonValue HandleObserve(
        const core::JsonValue& req,
        win32::FileBackedFrameRing& frame_ring);
    [[nodiscard]] core::JsonValue HandleActElement(
        const core::JsonValue& req,
        win32::FileBackedFrameRing& frame_ring);
    [[nodiscard]] core::JsonValue HandleInput(
        const core::JsonValue& req,
        win32::FileBackedFrameRing& frame_ring);

    bool host_fallback_mode_{false};
    std::uint64_t last_activated_hwnd_id_{0};
    DisplayViewport viewport_;
    ProcessManager process_;
    UiaInspector uia_;
    ScreenCompositor compositor_;
    InputInjector input_;
};

} // namespace isodesk::worker
