#include "worker/display/display_viewport.hpp"

#include "core/agent_seat_shared.hpp"

#include <algorithm>
#include <cwchar>
#include <format>
#include <utility>
#include <vector>

namespace isodesk::worker {

core::PxSize DisplayViewport::QueryPhysicalScreenSize() noexcept {
    const int w = std::clamp(GetSystemMetrics(SM_CXSCREEN), 320, static_cast<int>(core::kAgentMaxFrameWidth));
    const int h = std::clamp(GetSystemMetrics(SM_CYSCREEN), 240, static_cast<int>(core::kAgentMaxFrameHeight));
    return {w, h};
}

bool DisplayViewport::TrySwitchPhysicalDisplay(int width, int height) noexcept {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD idx = 0; EnumDisplaySettingsW(nullptr, idx, &dm); ++idx) {
        if (static_cast<int>(dm.dmPelsWidth) == width &&
            static_cast<int>(dm.dmPelsHeight) == height &&
            dm.dmBitsPerPel >= 24) {
            if (ChangeDisplaySettingsW(&dm, 0) == DISP_CHANGE_SUCCESSFUL) {
                return true;
            }
            break;
        }
    }

    // Headless display adapters sometimes accept minimal Pels dimensions even if omitted from mode enumeration.
    DEVMODEW custom{};
    custom.dmSize = sizeof(custom);
    custom.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    custom.dmPelsWidth = static_cast<DWORD>(width);
    custom.dmPelsHeight = static_cast<DWORD>(height);
    return ChangeDisplaySettingsW(&custom, 0) == DISP_CHANGE_SUCCESSFUL;
}

void DisplayViewport::Initialize(
    bool host_fallback_mode,
    std::optional<core::PxSize> initial_resolution) noexcept {
    host_fallback_mode_ = host_fallback_mode;

    if (!host_fallback_mode_) {
        // Hide MXC's initial `cmd.exe /c` wrapper console so GUI apps start on an unobstructed desktop.
        EnumWindows(
            [](HWND hwnd, LPARAM) -> BOOL {
                if (!IsWindowVisible(hwnd)) return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(hwnd, cls, 64);
                if (wcscmp(cls, L"ConsoleWindowClass") == 0) {
                    ShowWindowAsync(hwnd, SW_HIDE);
                }
                return TRUE;
            },
            0);
    }

    ApplyRequestedResolution(initial_resolution);
}

void DisplayViewport::ApplyRequestedResolution(std::optional<core::PxSize> requested_resolution) noexcept {
    if (host_fallback_mode_) {
        physical_size_ = QueryPhysicalScreenSize();
        logical_size_ = physical_size_;
        origin_ = {0, 0};
        custom_logical_ = false;
        return;
    }

    if (requested_resolution.has_value()) {
        const core::PxSize req = *requested_resolution;
        if (!TrySwitchPhysicalDisplay(req.width, req.height)) {
            const core::PxSize cur = QueryPhysicalScreenSize();
            if (cur.width < req.width || cur.height < req.height) {
                for (const auto& [tw, th] : {std::pair{1920, 1080}, std::pair{1600, 900}, std::pair{1280, 800}}) {
                    if (tw >= req.width && th >= req.height && TrySwitchPhysicalDisplay(tw, th)) {
                        break;
                    }
                }
            }
        }
        physical_size_ = QueryPhysicalScreenSize();
        logical_size_ = {
            std::min(req.width, physical_size_.width),
            std::min(req.height, physical_size_.height),
        };
        custom_logical_ = (logical_size_ != physical_size_);
        origin_ = {0, 0};
        return;
    }

    if (!custom_logical_) {
        for (const auto& [tw, th] : {std::pair{1920, 1080}, std::pair{1280, 800}, std::pair{1280, 720}}) {
            const core::PxSize cur = QueryPhysicalScreenSize();
            if (cur.width == tw && cur.height == th) {
                break;
            }
            if (TrySwitchPhysicalDisplay(tw, th)) {
                break;
            }
        }
        physical_size_ = QueryPhysicalScreenSize();
        logical_size_ = physical_size_;
        origin_ = {0, 0};
    }
}

core::PxPoint DisplayViewport::ComputeViewportOrigin(
    core::PxSize physical_size,
    core::PxSize logical_size,
    std::span<const core::PxRect> client_rects,
    std::span<const core::PxRect> window_rects) noexcept {
    if (physical_size.IsEmpty() || logical_size.IsEmpty() ||
        (logical_size.width >= physical_size.width && logical_size.height >= physical_size.height)) {
        return {0, 0};
    }

    const int max_ox = std::max(0, physical_size.width - logical_size.width);
    const int max_oy = std::max(0, physical_size.height - logical_size.height);

    // Exact client-size match (e.g. a 1280x720 SDL/GLFW game centered on a 1920x1080 backing desktop)
    // locks the viewport 1:1 onto the client area so screenshots have zero borders and zero scaling blur.
    for (const auto& cr : client_rects) {
        if (cr.width == logical_size.width && cr.height == logical_size.height) {
            return {
                std::clamp(cr.x, 0, max_ox),
                std::clamp(cr.y, 0, max_oy),
            };
        }
    }

    if (window_rects.empty()) {
        return {0, 0};
    }

    bool all_inside_top_left = true;
    for (const auto& wr : window_rects) {
        if (wr.x < 0 || wr.y < 0 || wr.Right() > logical_size.width || wr.Bottom() > logical_size.height) {
            all_inside_top_left = false;
            break;
        }
    }
    if (all_inside_top_left) {
        return {0, 0};
    }

    const core::PxPoint c = window_rects.front().Center();
    return {
        std::clamp(c.x - logical_size.width / 2, 0, max_ox),
        std::clamp(c.y - logical_size.height / 2, 0, max_oy),
    };
}

core::PxRect DisplayViewport::TranslateToLogicalRect(
    core::PxRect physical_rc,
    core::PxPoint origin) noexcept {
    return {
        physical_rc.x - origin.x,
        physical_rc.y - origin.y,
        physical_rc.width,
        physical_rc.height,
    };
}

core::PxPoint DisplayViewport::TranslateToPhysicalPoint(
    core::PxPoint logical_pt,
    core::PxPoint origin,
    core::PxSize physical_size) noexcept {
    const int max_x = std::max(0, physical_size.width - 1);
    const int max_y = std::max(0, physical_size.height - 1);
    return {
        std::clamp(origin.x + logical_pt.x, 0, max_x),
        std::clamp(origin.y + logical_pt.y, 0, max_y),
    };
}

void DisplayViewport::SyncOriginFromWindows(std::span<const core::AgentWindowSummary> windows) noexcept {
    physical_size_ = QueryPhysicalScreenSize();
    if (!custom_logical_) {
        logical_size_ = physical_size_;
        origin_ = {0, 0};
        return;
    }

    logical_size_ = {
        std::min(logical_size_.width, physical_size_.width),
        std::min(logical_size_.height, physical_size_.height),
    };
    if (logical_size_ == physical_size_) {
        custom_logical_ = false;
        origin_ = {0, 0};
        return;
    }

    std::vector<core::PxRect> client_rects;
    std::vector<core::PxRect> window_rects;
    client_rects.reserve(windows.size());
    window_rects.reserve(windows.size());

    for (const auto& w : windows) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
        if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
            continue;
        }
        window_rects.push_back(w.bounds_px);
        RECT crc{};
        POINT cpt{0, 0};
        if (GetClientRect(hwnd, &crc) && ClientToScreen(hwnd, &cpt)) {
            const int cw = crc.right - crc.left;
            const int ch = crc.bottom - crc.top;
            if (cw >= 16 && ch >= 16) {
                client_rects.push_back({cpt.x, cpt.y, cw, ch});
            }
        }
    }

    origin_ = ComputeViewportOrigin(physical_size_, logical_size_, client_rects, window_rects);
}

void DisplayViewport::AlignWindowToLogicalViewport(HWND hwnd) const noexcept {
    if (host_fallback_mode_ || !custom_logical_ || hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }

    RECT crc{};
    if (GetClientRect(hwnd, &crc) &&
        (crc.right - crc.left) == logical_size_.width &&
        (crc.bottom - crc.top) == logical_size_.height) {
        return;
    }

    RECT wrc{};
    if (!GetWindowRect(hwnd, &wrc)) {
        return;
    }
    const int ww = wrc.right - wrc.left;
    const int wh = wrc.bottom - wrc.top;
    // Use async window positioning (`ShowWindowAsync` / `SWP_ASYNCWINDOWPOS`) so newly created windows whose
    // main thread immediately enters shader/asset loading never stall the worker RPC thread (`S-W01`).
    if (IsZoomed(hwnd) || ww > logical_size_.width + 24 || wh > logical_size_.height + 48) {
        if (IsZoomed(hwnd)) {
            ShowWindowAsync(hwnd, SW_RESTORE);
        }
        SetWindowPos(
            hwnd,
            nullptr,
            0,
            0,
            logical_size_.width,
            logical_size_.height,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        return;
    }

    if (wrc.left < 0 || wrc.top < 0 || wrc.right > logical_size_.width || wrc.bottom > logical_size_.height) {
        const int nx = std::clamp<int>(wrc.left, 0, std::max(0, logical_size_.width - ww));
        const int ny = std::clamp<int>(wrc.top, 0, std::max(0, logical_size_.height - wh));
        SetWindowPos(
            hwnd,
            nullptr,
            nx,
            ny,
            0,
            0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
}

std::string DisplayViewport::ScreenModeString() const {
    return std::format("{}x{}", logical_size_.width, logical_size_.height);
}

} // namespace isodesk::worker
