#include "core/log.hpp"
#include "platform/agent_ipc.hpp"
#include "platform/agent_seat_broker.hpp"
#include "platform/encoding.hpp"
#include "platform/mxc_ffi_loader.hpp"
#include "platform/win32_raii.hpp"
#include "render/graphics_device.hpp"
#include "ui/agent_pip_card.hpp"

#include <windows.h>
#include <dwmapi.h>
#include <knownfolders.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

namespace {

constexpr const wchar_t* kHostWndClass = L"IsoDeskTrayHostHiddenWnd";
constexpr UINT kWmTrayCallback = WM_APP + 10;
constexpr UINT kWmAgentSeatUpdated = WM_APP + 11;
constexpr UINT kTrayIconId = 1;
constexpr UINT_PTR kTimerMirrorWatch = 88;

constexpr UINT_PTR kCmdTogglePip = 1001;
constexpr UINT_PTR kCmdExpandTakeover = 1002;
constexpr UINT_PTR kCmdReleaseSeat = 1003;
constexpr UINT_PTR kCmdExitHost = 1004;
constexpr UINT_PTR kCmdTogglePauseAi = 1005;

std::wstring GetIsoDeskAppDataDir() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        peek::platform::UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path p = std::filesystem::path(raw) / L"IsoDesk";
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p.wstring();
    }
    return L".";
}

LONG WINAPI CrashFailSafeFilter(EXCEPTION_POINTERS* /*ex_info*/) noexcept {
    peek::platform::AgentSeatBroker::ShutdownGlobalFailSafe();
    return EXCEPTION_EXECUTE_HANDLER;
}

void SpawnOutOfProcessSeatGuard() noexcept {
    wchar_t self_buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_buf, static_cast<DWORD>(std::size(self_buf)));
    if (len == 0 || len >= std::size(self_buf)) {
        return;
    }
    const std::filesystem::path guard_exe = std::filesystem::path(self_buf).parent_path() / L"IsoDeskGuard.exe";
    std::error_code ec;
    if (!std::filesystem::exists(guard_exe, ec)) {
        return;
    }
    std::wstring cmd = std::format(L"\"{}\" {}", guard_exe.wstring(), GetCurrentProcessId());
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{.cb = sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            guard_exe.c_str(),
            cmd_mut.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        if (pi.hThread != nullptr) CloseHandle(pi.hThread);
        if (pi.hProcess != nullptr) CloseHandle(pi.hProcess);
    }
}

class IsoDeskTrayHost {
public:
    ~IsoDeskTrayHost() {
        RemoveTrayIcon();
        broker_.StopServer();
        if (hwnd_ != nullptr && IsWindow(hwnd_)) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    bool Initialize(HINSTANCE instance) {
        instance_ = instance;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &IsoDeskTrayHost::WndProcStatic;
        wc.hInstance = instance_;
        wc.lpszClassName = kHostWndClass;
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(
            WS_EX_TOOLWINDOW,
            kHostWndClass,
            L"IsoDesk Host",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr,
            nullptr,
            instance_,
            this);
        if (hwnd_ == nullptr) {
            return false;
        }

        // Start Named Pipe MCP Broker IMMEDIATELY (< 1 ms) before GPU/WinRT initialization
        // so auto-launched IsoDeskMcp clients never race or time out!
        if (!broker_.StartServer(hwnd_, kWmAgentSeatUpdated)) {
            return false;
        }

        if (auto st = gfx_.Initialize(); !st) {
            peek::core::LogError("GraphicsDevice init failed: " + st.error().Format());
            return false;
        }

        taskbar_created_msg_ = RegisterWindowMessageW(L"TaskbarCreated");

        if (auto st = pip_.Create(instance_, gfx_, broker_); !st) {
            peek::core::LogError("AgentPipCard init failed: " + st.error().Format());
            return false;
        }
        pip_ready_ = true;

        AddOrUpdateTrayIcon();
        SetTimer(hwnd_, kTimerMirrorWatch, 450, nullptr);
        broker_.PollExternalSeatMirror();
        pip_.OnBrokerStateUpdated();
        return true;
    }

    bool IsAnimating() const noexcept { return pip_.IsAnimating(); }
    void TickAnimation(float dt_sec) { (void)pip_.TickAnimation(dt_sec); }

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        IsoDeskTrayHost* self = nullptr;
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            self = static_cast<IsoDeskTrayHost*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        } else {
            self = reinterpret_cast<IsoDeskTrayHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self != nullptr ? self->HandleMessage(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (taskbar_created_msg_ != 0 && msg == taskbar_created_msg_) {
            tray_added_ = false;
            AddOrUpdateTrayIcon();
            return 0;
        }

        switch (msg) {
            case WM_TIMER:
                if (wp == kTimerMirrorWatch) {
                    broker_.PollExternalSeatMirror();
                }
                return 0;

            case kWmAgentSeatUpdated:
                if (pip_ready_) {
                    pip_.OnBrokerStateUpdated();
                }
                AddOrUpdateTrayIcon();
                return 0;

            case kWmTrayCallback: {
                const UINT ev = LOWORD(lp);
                if (ev == WM_LBUTTONUP) {
                    const auto snap = broker_.GetStatusSnapshot();
                    if (snap.state != peek::core::AgentSeatState::Stopped) {
                        pip_.ToggleVisible();
                    } else {
                        ShowTrayContextMenu();
                    }
                } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                    ShowTrayContextMenu();
                }
                return 0;
            }

            case WM_DESTROY:
                RemoveTrayIcon();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    void AddOrUpdateTrayIcon() noexcept {
        if (hwnd_ == nullptr) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = kWmTrayCallback;
        nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);

        const auto snap = broker_.GetStatusSnapshot();
        std::wstring tip = snap.state == peek::core::AgentSeatState::Stopped
            ? L"IsoDesk · 隔离桌面待命"
            : peek::platform::Utf8ToWide(std::format(
                  "IsoDesk · {} (S{})",
                  peek::core::AgentSeatModel::StateLabelZh(snap.state),
                  snap.session_id));
        wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);

        if (!tray_added_) {
            tray_added_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
        } else {
            (void)Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }

    void RemoveTrayIcon() noexcept {
        if (!tray_added_ || hwnd_ == nullptr) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        (void)Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_added_ = false;
    }

    void ShowTrayContextMenu() noexcept {
        HMENU menu = CreatePopupMenu();
        if (menu == nullptr) return;

        const auto snap = broker_.GetStatusSnapshot();
        const bool active = (snap.state != peek::core::AgentSeatState::Stopped);

        const std::wstring status_line = active
            ? peek::platform::Utf8ToWide(std::format(
                  "状态: {} · 会话 S{}",
                  peek::core::AgentSeatModel::StateLabelZh(snap.state),
                  snap.session_id))
            : L"状态: 空闲待命 (0% CPU)";
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, status_line.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(
            menu,
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdTogglePip,
            pip_.IsVisible() ? L"隐藏画中画小窗" : L"显示画中画小窗");
        AppendMenuW(
            menu,
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdExpandTakeover,
            L"放大查看 / 操作窗口");
        AppendMenuW(
            menu,
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdTogglePauseAi,
            broker_.IsAiPausedByHuman() ? L"▶ 恢复 AI 自动操作" : L"⏸ 暂停 AI 操作（人工独占）");
        AppendMenuW(
            menu,
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdReleaseSeat,
            L"立即销毁隔离会话");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdExitHost, L"退出 IsoDesk");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd_);
        const UINT cmd = TrackPopupMenu(
            menu,
            TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
            pt.x,
            pt.y,
            0,
            hwnd_,
            nullptr);
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);

        if (cmd == kCmdTogglePip) {
            pip_.ToggleVisible();
        } else if (cmd == kCmdExpandTakeover) {
            pip_.PopupForHumanHelp();
        } else if (cmd == kCmdTogglePauseAi) {
            broker_.SetAiPausedByHuman(!broker_.IsAiPausedByHuman());
            pip_.OnBrokerStateUpdated();
        } else if (cmd == kCmdReleaseSeat) {
            pip_.Hide();
            broker_.ReleaseSeatAsync();
        } else if (cmd == kCmdExitHost) {
            DestroyWindow(hwnd_);
        }
    }

    HINSTANCE instance_{nullptr};
    HWND hwnd_{nullptr};
    UINT taskbar_created_msg_{0};
    bool tray_added_{false};
    bool pip_ready_{false};

    peek::render::GraphicsDevice gfx_;
    peek::platform::AgentSeatBroker broker_;
    peek::ui::AgentPipCard pip_;
};

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE instance,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR /*cmd_line*/,
    _In_ int /*cmd_show*/) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Prevent recursion if ever invoked inside a non-console isolated Agent Session
    DWORD my_sess = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &my_sess)) {
        const DWORD console_sess = WTSGetActiveConsoleSessionId();
        if (console_sess != 0xFFFFFFFFUL && my_sess != console_sess &&
            FindWindowW(L"Shell_TrayWnd", nullptr) == nullptr) {
            return 0;
        }
    }

    // Ensure IsoDesk UI host ONLY runs on the interactive user window station (WinSta0),
    // never on an invisible background service window station!
    HWINSTA winsta = GetProcessWindowStation();
    if (winsta != nullptr) {
        wchar_t ws_name[64]{};
        DWORD needed = 0;
        if (GetUserObjectInformationW(winsta, UOI_NAME, ws_name, sizeof(ws_name), &needed)) {
            if (_wcsicmp(ws_name, L"WinSta0") != 0) {
                return 0;
            }
        }
    }

    SetUnhandledExceptionFilter(&CrashFailSafeFilter);
    std::atexit(&peek::platform::AgentSeatBroker::ShutdownGlobalFailSafe);
    (void)OleInitialize(nullptr);

    const std::wstring mutex_name = peek::platform::Utf8ToWide(
        std::format("Local\\IsoDesk_SingleHost_{}", peek::platform::AgentIpc::QueryCurrentUserSidUtf8()));
    peek::platform::UniqueHandle single_mutex(CreateMutexW(nullptr, TRUE, mutex_name.c_str()));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        OleUninitialize();
        return 0;
    }

    peek::platform::MxcFfiRuntime::RecoverStaleAgentSeatOnStartup();
    const std::wstring app_dir = GetIsoDeskAppDataDir();
    peek::core::Logger::Instance().SetLogFile(peek::platform::WideToUtf8(app_dir + L"\\isodesk.log"));
    peek::core::LogInfo("IsoDesk lightweight Tray + PiP host starting...");

    SpawnOutOfProcessSeatGuard();

    IsoDeskTrayHost host;
    if (!host.Initialize(instance)) {
        OleUninitialize();
        return 1;
    }

    MSG msg{};
    auto prev_tick = std::chrono::steady_clock::now();
    for (;;) {
        if (!host.IsAnimating()) {
            const BOOL ret = GetMessageW(&msg, nullptr, 0, 0);
            if (ret <= 0) {
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            prev_tick = std::chrono::steady_clock::now();
            if (host.IsAnimating()) {
                host.TickAnimation(1.0f / 60.0f);
            }
        } else {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    goto exit_loop;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::min(0.05f, std::chrono::duration<float>(now - prev_tick).count());
            prev_tick = now;
            host.TickAnimation(dt > 0.0f ? dt : (1.0f / 60.0f));
            DwmFlush();
        }
    }

exit_loop:
    OleUninitialize();
    return 0;
}
