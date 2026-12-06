#include "worker/input/input_injector.hpp"

#include "core/text_codec.hpp"
#include "win32/utf8.hpp"

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <vector>

namespace isodesk::worker {

namespace {

HWND DeepestChildAtScreenPoint(HWND parent, POINT screen_pt) noexcept {
    HWND cur = parent;
    for (int depth = 0; depth < 16 && cur != nullptr; ++depth) {
        POINT client_pt = screen_pt;
        ScreenToClient(cur, &client_pt);
        HWND child = ChildWindowFromPointEx(
            cur,
            client_pt,
            CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (child == nullptr || child == cur) {
            break;
        }
        cur = child;
    }
    return cur;
}

void ActivateWindowSafe(HWND root) noexcept {
    if (root == nullptr || !IsWindow(root)) {
        return;
    }
    HWND fg = GetForegroundWindow();
    // Never `AttachThreadInput` to a hung thread or our worker input queue would synchronize with a stalled loop.
    if (fg != nullptr && fg != root && !IsHungAppWindow(fg) && !IsHungAppWindow(root)) {
        const DWORD fg_tid = GetWindowThreadProcessId(fg, nullptr);
        const DWORD cur_tid = GetCurrentThreadId();
        if (fg_tid != 0 && fg_tid != cur_tid) {
            AttachThreadInput(cur_tid, fg_tid, TRUE);
            SetForegroundWindow(root);
            AttachThreadInput(cur_tid, fg_tid, FALSE);
            return;
        }
    }
    SetForegroundWindow(root);
}

} // namespace

WORD InputInjector::LookupVirtualKeyToken(std::string_view tok_raw) noexcept {
    const std::string t = core::AsciiLower(tok_raw);
    if (t == "ctrl" || t == "control") return VK_CONTROL;
    if (t == "alt" || t == "menu") return VK_MENU;
    if (t == "shift") return VK_SHIFT;
    if (t == "win" || t == "lwin" || t == "meta") return VK_LWIN;
    if (t == "enter" || t == "return") return VK_RETURN;
    if (t == "esc" || t == "escape") return VK_ESCAPE;
    if (t == "tab") return VK_TAB;
    if (t == "space") return VK_SPACE;
    if (t == "backspace" || t == "bs") return VK_BACK;
    if (t == "delete" || t == "del") return VK_DELETE;
    if (t == "home") return VK_HOME;
    if (t == "end") return VK_END;
    if (t == "pageup" || t == "pgup") return VK_PRIOR;
    if (t == "pagedown" || t == "pgdn") return VK_NEXT;
    if (t == "up") return VK_UP;
    if (t == "down") return VK_DOWN;
    if (t == "left") return VK_LEFT;
    if (t == "right") return VK_RIGHT;
    if (t.size() == 1U) {
        const char c = t[0];
        if (c >= 'a' && c <= 'z') return static_cast<WORD>('A' + (c - 'a'));
        if (c >= '0' && c <= '9') return static_cast<WORD>(c);
        if (c == '~' || c == '`') return VK_OEM_3;
        if (c == '-') return VK_OEM_MINUS;
        if (c == '=') return VK_OEM_PLUS;
        if (c == '/') return VK_OEM_2;
        if (c == '.') return VK_OEM_PERIOD;
        if (c == ',') return VK_OEM_COMMA;
    }
    if (t.size() >= 2U && t[0] == 'f') {
        const int fn = std::atoi(t.c_str() + 1);
        if (fn >= 1 && fn <= 12) return static_cast<WORD>(VK_F1 + (fn - 1));
    }
    return 0;
}

HWND InputInjector::ResolveTargetLeafWindow(
    core::PxPoint physical_pt,
    bool host_fallback_mode,
    std::span<const core::AgentWindowSummary> physical_windows,
    HWND& out_root) const noexcept {
    out_root = nullptr;
    const POINT pt{physical_pt.x, physical_pt.y};
    if (!host_fallback_mode) {
        HWND hit = WindowFromPoint(pt);
        if (hit == nullptr) {
            return nullptr;
        }
        HWND root = GetAncestor(hit, GA_ROOT);
        out_root = root != nullptr ? root : hit;
        return DeepestChildAtScreenPoint(hit, pt);
    }

    for (const auto& w : physical_windows) {
        if (physical_pt.x >= w.bounds_px.x && physical_pt.x < w.bounds_px.Right() &&
            physical_pt.y >= w.bounds_px.y && physical_pt.y < w.bounds_px.Bottom()) {
            HWND root = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
            out_root = root;
            return DeepestChildAtScreenPoint(root, pt);
        }
    }
    return nullptr;
}

HWND InputInjector::FindActiveRootWindow(
    bool host_fallback_mode,
    std::span<const core::AgentWindowSummary> physical_windows) const noexcept {
    if (!host_fallback_mode) {
        HWND fg = GetForegroundWindow();
        if (fg != nullptr && IsWindow(fg)) return fg;
    }
    if (last_seat_root_hwnd_ != nullptr && IsWindow(last_seat_root_hwnd_)) {
        return last_seat_root_hwnd_;
    }
    if (!physical_windows.empty()) {
        return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(physical_windows.front().hwnd_id));
    }
    return nullptr;
}

void InputInjector::DispatchMousePoint(
    core::PxPoint physical_pt,
    std::string_view mouse_op,
    int wheel_delta,
    bool host_fallback_mode,
    std::span<const core::AgentWindowSummary> physical_windows) noexcept {
    HWND root = nullptr;
    HWND leaf = ResolveTargetLeafWindow(physical_pt, host_fallback_mode, physical_windows, root);
    if (!host_fallback_mode) {
        if (root != nullptr) {
            ActivateWindowSafe(root);
            last_seat_root_hwnd_ = root;
        }

        const int scr_w = std::max(2, GetSystemMetrics(SM_CXSCREEN));
        const int scr_h = std::max(2, GetSystemMetrics(SM_CYSCREEN));
        // Headless sessions without a virtual mouse driver (`SM_MOUSEPRESENT == 0`) ignore absolute `SendInput`
        // moves, so only use hardware mouse injection when a pointer device is present in the session.
        if (GetSystemMetrics(SM_MOUSEPRESENT) != 0 &&
            physical_pt.x >= 0 && physical_pt.x < scr_w &&
            physical_pt.y >= 0 && physical_pt.y < scr_h) {
            const LONG abs_x = static_cast<LONG>((static_cast<std::int64_t>(physical_pt.x) * 65535LL) / (scr_w - 1));
            const LONG abs_y = static_cast<LONG>((static_cast<std::int64_t>(physical_pt.y) * 65535LL) / (scr_h - 1));

            auto send_mouse = [&](DWORD flags, DWORD mouse_data = 0) {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dx = abs_x;
                in.mi.dy = abs_y;
                in.mi.mouseData = mouse_data;
                in.mi.dwFlags = flags | MOUSEEVENTF_ABSOLUTE;
                SendInput(1, &in, sizeof(INPUT));
            };

            send_mouse(MOUSEEVENTF_MOVE);
            if (mouse_op == "move") return;
            if (mouse_op == "wheel") {
                send_mouse(MOUSEEVENTF_WHEEL, static_cast<DWORD>(static_cast<short>(wheel_delta)));
                return;
            }
            if (mouse_op == "right_click") {
                send_mouse(MOUSEEVENTF_RIGHTDOWN);
                Sleep(18);
                send_mouse(MOUSEEVENTF_RIGHTUP);
                return;
            }
            send_mouse(MOUSEEVENTF_LEFTDOWN);
            Sleep(18);
            send_mouse(MOUSEEVENTF_LEFTUP);
            if (mouse_op == "double_click") {
                Sleep(25);
                send_mouse(MOUSEEVENTF_LEFTDOWN);
                Sleep(18);
                send_mouse(MOUSEEVENTF_LEFTUP);
            }
            return;
        }

        INPUT wake_in{};
        wake_in.type = INPUT_MOUSE;
        wake_in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &wake_in, sizeof(INPUT));
    }

    if (leaf == nullptr) {
        return;
    }
    last_seat_root_hwnd_ = root;

    POINT client_pt{physical_pt.x, physical_pt.y};
    ScreenToClient(leaf, &client_pt);
    const LPARAM lp = MAKELPARAM(client_pt.x, client_pt.y);

    PostMessageW(leaf, WM_MOUSEMOVE, 0, lp);
    if (mouse_op == "move") return;
    if (mouse_op == "wheel") {
        const LPARAM screen_lp = MAKELPARAM(physical_pt.x, physical_pt.y);
        PostMessageW(leaf, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<short>(wheel_delta)), screen_lp);
        return;
    }
    if (mouse_op == "right_click") {
        PostMessageW(leaf, WM_RBUTTONDOWN, MK_RBUTTON, lp);
        Sleep(18);
        PostMessageW(leaf, WM_RBUTTONUP, 0, lp);
        return;
    }

    PostMessageW(leaf, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    Sleep(18);
    PostMessageW(leaf, WM_LBUTTONUP, 0, lp);
    if (mouse_op == "double_click") {
        Sleep(25);
        PostMessageW(leaf, WM_LBUTTONDBLCLK, MK_LBUTTON, lp);
        Sleep(18);
        PostMessageW(leaf, WM_LBUTTONUP, 0, lp);
    }
}

void InputInjector::DispatchDrag(
    core::PxPoint physical_start,
    core::PxPoint physical_end,
    bool host_fallback_mode,
    std::span<const core::AgentWindowSummary> physical_windows) noexcept {
    HWND root = nullptr;
    HWND leaf = ResolveTargetLeafWindow(physical_start, host_fallback_mode, physical_windows, root);
    if (!host_fallback_mode) {
        if (root != nullptr) ActivateWindowSafe(root);
        const int scr_w = std::max(2, GetSystemMetrics(SM_CXSCREEN));
        const int scr_h = std::max(2, GetSystemMetrics(SM_CYSCREEN));
        if (GetSystemMetrics(SM_MOUSEPRESENT) != 0 &&
            physical_start.x >= 0 && physical_start.x < scr_w &&
            physical_start.y >= 0 && physical_start.y < scr_h &&
            physical_end.x >= 0 && physical_end.x < scr_w &&
            physical_end.y >= 0 && physical_end.y < scr_h) {
            auto send_abs = [&](int x, int y, DWORD flags) {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dx = static_cast<LONG>((static_cast<std::int64_t>(x) * 65535LL) / (scr_w - 1));
                in.mi.dy = static_cast<LONG>((static_cast<std::int64_t>(y) * 65535LL) / (scr_h - 1));
                in.mi.dwFlags = flags | MOUSEEVENTF_ABSOLUTE;
                SendInput(1, &in, sizeof(INPUT));
            };
            send_abs(physical_start.x, physical_start.y, MOUSEEVENTF_MOVE);
            send_abs(physical_start.x, physical_start.y, MOUSEEVENTF_LEFTDOWN);
            constexpr int kSteps = 8;
            for (int i = 1; i <= kSteps; ++i) {
                const int ix = physical_start.x + ((physical_end.x - physical_start.x) * i) / kSteps;
                const int iy = physical_start.y + ((physical_end.y - physical_start.y) * i) / kSteps;
                send_abs(ix, iy, MOUSEEVENTF_MOVE);
                Sleep(12);
            }
            send_abs(physical_end.x, physical_end.y, MOUSEEVENTF_LEFTUP);
            return;
        }
    }

    if (leaf == nullptr) return;
    POINT p0{physical_start.x, physical_start.y};
    ScreenToClient(leaf, &p0);
    PostMessageW(leaf, WM_MOUSEMOVE, 0, MAKELPARAM(p0.x, p0.y));
    PostMessageW(leaf, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(p0.x, p0.y));

    constexpr int kSteps = 8;
    for (int i = 1; i <= kSteps; ++i) {
        const int ix = physical_start.x + ((physical_end.x - physical_start.x) * i) / kSteps;
        const int iy = physical_start.y + ((physical_end.y - physical_start.y) * i) / kSteps;
        POINT pi{ix, iy};
        ScreenToClient(leaf, &pi);
        PostMessageW(leaf, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(pi.x, pi.y));
        Sleep(12);
    }

    POINT p1{physical_end.x, physical_end.y};
    ScreenToClient(leaf, &p1);
    PostMessageW(leaf, WM_LBUTTONUP, 0, MAKELPARAM(p1.x, p1.y));
}

void InputInjector::DispatchTextTyping(
    std::string_view text_utf8,
    bool host_fallback_mode,
    std::span<const core::AgentWindowSummary> physical_windows) noexcept {
    const std::wstring wtext = win32::Utf8ToWide(text_utf8);
    if (wtext.empty()) return;

    HWND root = FindActiveRootWindow(host_fallback_mode, physical_windows);
    if (!host_fallback_mode) {
        bool is_console_wnd = false;
        if (root != nullptr) {
            ActivateWindowSafe(root);
            wchar_t cls[64]{};
            GetClassNameW(root, cls, 64);
            is_console_wnd = (wcscmp(cls, L"ConsoleWindowClass") == 0);
        }
        for (wchar_t ch : wtext) {
            if (is_console_wnd && ch <= 0x7F) {
                const SHORT vk_res = VkKeyScanW(ch == L'\n' ? L'\r' : ch);
                if (vk_res != -1) {
                    const WORD vk = static_cast<WORD>(LOBYTE(vk_res));
                    const bool shift = (HIBYTE(vk_res) & 1) != 0;
                    std::vector<INPUT> seq;
                    if (shift) {
                        INPUT sd{};
                        sd.type = INPUT_KEYBOARD;
                        sd.ki.wVk = VK_SHIFT;
                        sd.ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_SHIFT, MAPVK_VK_TO_VSC));
                        seq.push_back(sd);
                    }
                    INPUT kd{};
                    kd.type = INPUT_KEYBOARD;
                    kd.ki.wVk = vk;
                    kd.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
                    seq.push_back(kd);
                    INPUT ku = kd;
                    ku.ki.dwFlags = KEYEVENTF_KEYUP;
                    seq.push_back(ku);
                    if (shift) {
                        INPUT su{};
                        su.type = INPUT_KEYBOARD;
                        su.ki.wVk = VK_SHIFT;
                        su.ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_SHIFT, MAPVK_VK_TO_VSC));
                        su.ki.dwFlags = KEYEVENTF_KEYUP;
                        seq.push_back(su);
                    }
                    SendInput(static_cast<UINT>(seq.size()), seq.data(), sizeof(INPUT));
                    continue;
                }
            }
            INPUT ki[2]{};
            ki[0].type = INPUT_KEYBOARD;
            ki[0].ki.wScan = ch;
            ki[0].ki.dwFlags = KEYEVENTF_UNICODE;
            ki[1] = ki[0];
            ki[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            SendInput(2, ki, sizeof(INPUT));
        }
        return;
    }

    if (root != nullptr) {
        for (wchar_t ch : wtext) {
            PostMessageW(root, WM_CHAR, static_cast<WPARAM>(ch), 1);
        }
    }
}

void InputInjector::DispatchKeyChord(
    std::string_view chord_utf8,
    bool host_fallback_mode,
    std::span<const core::AgentWindowSummary> physical_windows) noexcept {
    std::vector<WORD> vks;
    std::size_t start = 0;
    while (start <= chord_utf8.size()) {
        const std::size_t plus = chord_utf8.find('+', start);
        const std::string_view tok = (plus == std::string_view::npos)
            ? chord_utf8.substr(start)
            : chord_utf8.substr(start, plus - start);
        if (const WORD vk = LookupVirtualKeyToken(tok); vk != 0) {
            vks.push_back(vk);
        }
        if (plus == std::string_view::npos) break;
        start = plus + 1U;
    }
    if (vks.empty()) return;

    HWND root = FindActiveRootWindow(host_fallback_mode, physical_windows);
    if (!host_fallback_mode) {
        if (root != nullptr) ActivateWindowSafe(root);
        std::vector<INPUT> seq;
        seq.reserve(vks.size() * 2U);
        for (WORD vk : vks) {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wVk = vk;
            down.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
            seq.push_back(down);
        }
        for (auto it = vks.rbegin(); it != vks.rend(); ++it) {
            INPUT up{};
            up.type = INPUT_KEYBOARD;
            up.ki.wVk = *it;
            up.ki.wScan = static_cast<WORD>(MapVirtualKeyW(*it, MAPVK_VK_TO_VSC));
            up.ki.dwFlags = KEYEVENTF_KEYUP;
            seq.push_back(up);
        }
        SendInput(static_cast<UINT>(seq.size()), seq.data(), sizeof(INPUT));
        return;
    }

    if (root != nullptr) {
        for (WORD vk : vks) {
            PostMessageW(root, WM_KEYDOWN, vk, 0);
        }
        for (auto it = vks.rbegin(); it != vks.rend(); ++it) {
            PostMessageW(root, WM_KEYUP, *it, 0);
        }
    }
}

} // namespace isodesk::worker
