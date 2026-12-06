#pragma once

#include "core/agent_seat_model.hpp"
#include "core/types.hpp"

#include <windows.h>

#include <optional>
#include <span>
#include <string>

namespace isodesk::worker {

// Owns physical virtual-display mode switching AND the logical viewport fallback (`1280x720` on `1920x1080`)
// when Windows's headless session display driver lacks the requested mode in `EnumDisplaySettingsW`.
class DisplayViewport {
public:
    void Initialize(bool host_fallback_mode, std::optional<core::PxSize> initial_resolution) noexcept;
    void ApplyRequestedResolution(std::optional<core::PxSize> requested_resolution) noexcept;

    void SyncOriginFromWindows(std::span<const core::AgentWindowSummary> windows) noexcept;
    void AlignWindowToLogicalViewport(HWND hwnd) const noexcept;

    [[nodiscard]] core::PxSize PhysicalSize() const noexcept { return physical_size_; }
    [[nodiscard]] core::PxSize LogicalSize() const noexcept { return logical_size_; }
    [[nodiscard]] core::PxPoint Origin() const noexcept { return origin_; }
    [[nodiscard]] std::string ScreenModeString() const;

    [[nodiscard]] core::PxRect ToLogicalRect(core::PxRect physical_rc) const noexcept {
        return TranslateToLogicalRect(physical_rc, origin_);
    }

    [[nodiscard]] core::PxPoint ToPhysicalPoint(core::PxPoint logical_pt) const noexcept {
        return TranslateToPhysicalPoint(logical_pt, origin_, physical_size_);
    }

    // Pure geometry helpers exposed for deterministic offline unit tests.
    [[nodiscard]] static core::PxPoint ComputeViewportOrigin(
        core::PxSize physical_size,
        core::PxSize logical_size,
        std::span<const core::PxRect> client_rects,
        std::span<const core::PxRect> window_rects) noexcept;

    [[nodiscard]] static core::PxRect TranslateToLogicalRect(
        core::PxRect physical_rc,
        core::PxPoint origin) noexcept;

    [[nodiscard]] static core::PxPoint TranslateToPhysicalPoint(
        core::PxPoint logical_pt,
        core::PxPoint origin,
        core::PxSize physical_size) noexcept;

private:
    [[nodiscard]] static core::PxSize QueryPhysicalScreenSize() noexcept;
    [[nodiscard]] static bool TrySwitchPhysicalDisplay(int width, int height) noexcept;

    bool host_fallback_mode_{false};
    bool custom_logical_{false};
    core::PxSize physical_size_{1024, 768};
    core::PxSize logical_size_{1024, 768};
    core::PxPoint origin_{0, 0};
};

} // namespace isodesk::worker
