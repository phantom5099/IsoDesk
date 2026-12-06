#pragma once

#include "core/types.hpp"

#include <windows.h>

namespace isodesk::win32 {

class DpiHelpers {
public:
    [[nodiscard]] static float GetWindowDpiScale(HWND hwnd) noexcept {
        if (hwnd != nullptr) {
            const UINT dpi = GetDpiForWindow(hwnd);
            if (dpi > 0) {
                return static_cast<float>(dpi) / 96.0f;
            }
        }
        HDC screen = GetDC(nullptr);
        float scale = 1.0f;
        if (screen != nullptr) {
            const int dpi_x = GetDeviceCaps(screen, LOGPIXELSX);
            if (dpi_x > 0) {
                scale = static_cast<float>(dpi_x) / 96.0f;
            }
            ReleaseDC(nullptr, screen);
        }
        return scale;
    }

    [[nodiscard]] static core::PxRect GetPrimaryMonitorRectPx() noexcept {
        const POINT origin{0, 0};
        HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon != nullptr && GetMonitorInfoW(mon, &mi)) {
            return {
                mi.rcMonitor.left,
                mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
            };
        }
        return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
};

} // namespace isodesk::win32
