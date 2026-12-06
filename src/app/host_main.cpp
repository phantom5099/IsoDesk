#include "app/tool_catalog.hpp"
#include "core/log.hpp"
#include "host/acl_ledger.hpp"
#include "host/seat_broker.hpp"
#include "render/graphics_device.hpp"
#include "ui/agent_pip_card.hpp"
#include "ui/pip_controller.hpp"
#include "win32/sddl_pipe.hpp"
#include "win32/utf8.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>
#include <dwmapi.h>
#include <knownfolders.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <algorithm>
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

class BrokerPipAdapter final : public isodesk::ui::PipController {
public:
    explicit BrokerPipAdapter(isodesk::host::SeatBroker& broker) noexcept : broker_(broker) {}

    [[nodiscard]] isodesk::core::AgentSeatStatusSnapshot GetStatusSnapshot() const override {
        return broker_.GetStatusSnapshot();
    }
    [[nodiscard]] bool IsAwaitingHumanHelp() const noexcept override {
        return broker_.IsAwaitingHumanHelp();
    }
    [[nodiscard]] bool IsAiPausedByHuman() const noexcept override {
        return broker_.IsAiPausedByHuman();
    }
    void SetAiPausedByHuman(bool paused) noexcept override {
        broker_.SetAiPausedByHuman(paused);
    }
    void CompleteHumanHelp(bool cancelled) noexcept override {
        broker_.CompleteHumanHelp(cancelled);
    }
    void SetPipStreamingActive(bool active) noexcept override {
        broker_.SetPipStreamingActive(active);
    }
    void RequestImmediateFrameRefreshAsync() override {
        broker_.RequestImmediateFrameRefreshAsync();
    }
    void ReleaseSeatAsync() override {
        broker_.ReleaseSeatAsync();
    }
    void ForwardHumanInputAsync(const isodesk::core::JsonValue& input_cmd) override {
        broker_.ForwardHumanInputAsync(input_cmd);
    }
    [[nodiscard]] bool ReadLatestFrameIfUpdated(
        std::uint64_t& in_out_seq,
        std::uint32_t& out_width,
        std::uint32_t& out_height,
        std::vector<std::uint8_t>& out_bgra,
        isodesk::core::PxPoint& out_last_action,
        std::uint64_t& out_last_action_seq) const override {
        return broker_.FrameRing().ReadLatestFrameIfUpdated(
            in_out_seq, out_width, out_height, out_bgra, out_last_action, out_last_action_seq);
    }

private:
    isodesk::host::SeatBroker& broker_;
};

std::wstring GetIsoDeskAppDataDir() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        isodesk::win32::UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path p = std::filesystem::path(raw) / L"IsoDesk";
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p.wstring();
    }
    return L".";
}

LONG WINAPI CrashFailSafeFilter(EXCEPTION_POINTERS* /*ex_info*/) noexcept {
    isodesk::host::SeatBroker::ShutdownGlobalFailSafe();
    return EXCEPTION_EXECUTE_HANDLER;
}

class IsoDeskTrayHost {
public:
    IsoDeskTrayHost() : broker_(&isodesk::app::BuildDesktopToolRegistry), pip_adapter_(broker_) {}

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

        // Start Named Pipe Broker before GPU/WinRT init so auto-launched `IsoDeskMcp` clients connect in < 1 ms.
        if (!broker_.StartServer(hwnd_, kWmAgentSeatUpdated)) {
            return false;
        }

        if (auto st = gfx_.Initialize(); !st) {
            isodesk::core::LogError("GraphicsDevice init failed: " + st.error().Format());
            return false;
        }

        taskbar_created_msg_ = RegisterWindowMessageW(L"TaskbarCreated");

        if (auto st = pip_.Create(instance_, gfx_, pip_adapter_); !st) {
            isodesk::core::LogError("AgentPipCard init failed: " + st.error().Format());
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
                    if (snap.state != isodesk::core::AgentSeatState::Stopped) {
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
        std::wstring tip = snap.state == isodesk::core::AgentSeatState::Stopped
            ? L"IsoDesk · 隔离桌面待命"
            : isodesk::win32::Utf8ToWide(std::format(
                  "IsoDesk · {} (S{})",
                  isodesk::core::AgentSeatModel::StateLabelZh(snap.state),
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
        isodesk::win32::UniqueHmenu menu(CreatePopupMenu());
        if (!menu) return;

        const auto snap = broker_.GetStatusSnapshot();
        const bool active = (snap.state != isodesk::core::AgentSeatState::Stopped);

        const std::wstring status_line = active
            ? isodesk::win32::Utf8ToWide(std::format(
                  "状态: {} · 会话 S{}",
                  isodesk::core::AgentSeatModel::StateLabelZh(snap.state),
                  snap.session_id))
            : L"状态: 空闲待命 (0% CPU)";
        AppendMenuW(menu.get(), MF_STRING | MF_DISABLED | MF_GRAYED, 0, status_line.c_str());
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);

        AppendMenuW(
            menu.get(),
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdTogglePip,
            pip_.IsVisible() ? L"隐藏画中画小窗" : L"显示画中画小窗");
        AppendMenuW(
            menu.get(),
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdExpandTakeover,
            L"放大查看 / 操作窗口");
        AppendMenuW(
            menu.get(),
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdTogglePauseAi,
            broker_.IsAiPausedByHuman() ? L"▶ 恢复 AI 自动操作" : L"⏸ 暂停 AI 操作（人工独占）");
        AppendMenuW(
            menu.get(),
            MF_STRING | (active ? 0U : (MF_DISABLED | MF_GRAYED)),
            kCmdReleaseSeat,
            L"立即销毁隔离会话");
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu.get(), MF_STRING, kCmdExitHost, L"退出 IsoDesk");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd_);
        const UINT cmd = TrackPopupMenu(
            menu.get(),
            TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
            pt.x,
            pt.y,
            0,
            hwnd_,
            nullptr);
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        menu.reset();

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

    isodesk::render::GraphicsDevice gfx_;
    isodesk::host::SeatBroker broker_;
    BrokerPipAdapter pip_adapter_;
    isodesk::ui::AgentPipCard pip_;
};

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE instance,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR /*cmd_line*/,
    _In_ int /*cmd_show*/) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Prevent recursion if ever invoked inside a non-console isolated Agent Session.
    DWORD my_sess = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &my_sess)) {
        const DWORD console_sess = WTSGetActiveConsoleSessionId();
        if (console_sess != 0xFFFFFFFFUL && my_sess != console_sess &&
            FindWindowW(L"Shell_TrayWnd", nullptr) == nullptr) {
            return 0;
        }
    }

    // Ensure the UI host only runs on the interactive user window station (`WinSta0`).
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
    std::atexit(&isodesk::host::SeatBroker::ShutdownGlobalFailSafe);
    (void)OleInitialize(nullptr);

    const std::wstring mutex_name = isodesk::win32::Utf8ToWide(
        std::format("Local\\IsoDesk_SingleHost_{}", isodesk::win32::SddlPipe::QueryCurrentUserSidUtf8()));
    isodesk::win32::UniqueHandle single_mutex(CreateMutexW(nullptr, TRUE, mutex_name.c_str()));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        OleUninitialize();
        return 0;
    }

    isodesk::host::AclLedger::RecoverStaleAgentSeatOnStartup();
    const std::wstring app_dir = GetIsoDeskAppDataDir();
    isodesk::core::Logger::Instance().SetLogFile(isodesk::win32::WideToUtf8(app_dir + L"\\isodesk.log"));
    isodesk::core::LogInfo("IsoDesk lightweight Tray + PiP host starting...");

    isodesk::host::AclLedger::SpawnProcessSeatGuard();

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
