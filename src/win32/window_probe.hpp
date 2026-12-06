#pragma once

#include <windows.h>

namespace isodesk::win32 {

// Fast non-blocking responsiveness probe (`S-W01`) before synchronous `PrintWindow` or UIA calls.
// Prevents 20–40s stalls when a game or Electron window is compiling shaders / loading assets at startup.
[[nodiscard]] inline bool IsWindowResponsive(HWND hwnd, UINT timeout_ms = 80U) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return false;
    }
    if (IsHungAppWindow(hwnd)) {
        return false;
    }
    DWORD_PTR dummy_res = 0;
    return SendMessageTimeoutW(
               hwnd,
               WM_NULL,
               0,
               0,
               SMTO_ABORTIFHUNG | SMTO_BLOCK,
               timeout_ms,
               &dummy_res) != 0;
}

} // namespace isodesk::win32
