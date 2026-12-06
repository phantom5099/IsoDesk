#pragma once

#include "core/agent_seat_model.hpp"
#include "core/types.hpp"

#include <windows.h>

#include <span>
#include <string_view>

namespace isodesk::worker {

class InputInjector {
public:
    void SetLastRootWindow(HWND hwnd) noexcept { last_seat_root_hwnd_ = hwnd; }

    void DispatchMousePoint(
        core::PxPoint physical_pt,
        std::string_view mouse_op,
        int wheel_delta,
        bool host_fallback_mode,
        std::span<const core::AgentWindowSummary> physical_windows) noexcept;

    void DispatchDrag(
        core::PxPoint physical_start,
        core::PxPoint physical_end,
        bool host_fallback_mode,
        std::span<const core::AgentWindowSummary> physical_windows) noexcept;

    void DispatchTextTyping(
        std::string_view text_utf8,
        bool host_fallback_mode,
        std::span<const core::AgentWindowSummary> physical_windows) noexcept;

    void DispatchKeyChord(
        std::string_view chord_utf8,
        bool host_fallback_mode,
        std::span<const core::AgentWindowSummary> physical_windows) noexcept;

    [[nodiscard]] static WORD LookupVirtualKeyToken(std::string_view tok_raw) noexcept;

private:
    [[nodiscard]] HWND ResolveTargetLeafWindow(
        core::PxPoint physical_pt,
        bool host_fallback_mode,
        std::span<const core::AgentWindowSummary> physical_windows,
        HWND& out_root) const noexcept;

    [[nodiscard]] HWND FindActiveRootWindow(
        bool host_fallback_mode,
        std::span<const core::AgentWindowSummary> physical_windows) const noexcept;

    HWND last_seat_root_hwnd_{nullptr};
};

} // namespace isodesk::worker
