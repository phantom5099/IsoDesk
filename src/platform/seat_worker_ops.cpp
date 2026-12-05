#include "platform/seat_worker_ops.hpp"

#include "core/mcp_protocol.hpp"
#include "platform/encoding.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <oleauto.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winhttp.h>

#pragma warning(push, 3)
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#pragma warning(pop)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <unordered_map>

namespace peek::platform {

namespace {

std::string ControlTypeName(CONTROLTYPEID id) {
    switch (id) {
        case UIA_ButtonControlTypeId: return "Button";
        case UIA_EditControlTypeId: return "Edit";
        case UIA_TextControlTypeId: return "Text";
        case UIA_CheckBoxControlTypeId: return "CheckBox";
        case UIA_RadioButtonControlTypeId: return "RadioButton";
        case UIA_ComboBoxControlTypeId: return "ComboBox";
        case UIA_ListItemControlTypeId: return "ListItem";
        case UIA_MenuItemControlTypeId: return "MenuItem";
        case UIA_TabItemControlTypeId: return "TabItem";
        case UIA_HyperlinkControlTypeId: return "Link";
        case UIA_TreeItemControlTypeId: return "TreeItem";
        case UIA_SliderControlTypeId: return "Slider";
        case UIA_DocumentControlTypeId: return "Document";
        case UIA_DataItemControlTypeId: return "DataItem";
        case UIA_WindowControlTypeId: return "Window";
        case UIA_PaneControlTypeId: return "Pane";
        case UIA_GroupControlTypeId: return "Group";
        case UIA_ToolBarControlTypeId: return "ToolBar";
        case UIA_MenuBarControlTypeId: return "MenuBar";
        default: return "Control";
    }
}

bool IsInteractiveControlType(CONTROLTYPEID id) noexcept {
    switch (id) {
        case UIA_ButtonControlTypeId:
        case UIA_EditControlTypeId:
        case UIA_CheckBoxControlTypeId:
        case UIA_RadioButtonControlTypeId:
        case UIA_ComboBoxControlTypeId:
        case UIA_ListItemControlTypeId:
        case UIA_MenuItemControlTypeId:
        case UIA_TabItemControlTypeId:
        case UIA_HyperlinkControlTypeId:
        case UIA_TreeItemControlTypeId:
        case UIA_SliderControlTypeId:
        case UIA_DataItemControlTypeId:
            return true;
        default:
            return false;
    }
}

std::string AsciiLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

WORD LookupVirtualKeyToken(std::string_view tok_raw) noexcept {
    const std::string t = AsciiLower(tok_raw);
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

} // namespace

bool SeatWorkerEngine::Initialize(std::string_view profile_dir_utf8, bool host_fallback_mode) noexcept {
    profile_dir_utf8_.assign(profile_dir_utf8);
    host_fallback_mode_ = host_fallback_mode;

    // Create shared on-demand OpenGL/DXGI framebuffer slot (`gl_frame.bin`) and expose env vars for child apps/JVMs
    if (!profile_dir_utf8_.empty()) {
        std::error_code ec;
        const std::filesystem::path prof_path(Utf8ToWide(profile_dir_utf8_));
        const std::filesystem::path gl_bin = prof_path / L"gl_frame.bin";
        HANDLE hf = CreateFileW(
            gl_bin.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            ext_frame_file_.reset(hf);
            const DWORD total_lo = static_cast<DWORD>(core::kExternalFrameTotalBytes & 0xFFFFFFFFULL);
            const DWORD total_hi = static_cast<DWORD>((core::kExternalFrameTotalBytes >> 32U) & 0xFFFFFFFFULL);
            HANDLE hm = CreateFileMappingW(hf, nullptr, PAGE_READWRITE, total_hi, total_lo, nullptr);
            if (hm != nullptr) {
                ext_frame_map_.reset(hm);
                ext_frame_view_ = static_cast<std::uint8_t*>(
                    MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, core::kExternalFrameTotalBytes));
                if (ext_frame_view_ != nullptr) {
                    auto* hdr = reinterpret_cast<core::AgentExternalFrameHeader*>(ext_frame_view_);
                    *hdr = core::AgentExternalFrameHeader{};
                    SetEnvironmentVariableW(L"ISODESK_GL_FRAME_FILE", gl_bin.c_str());
                }
            }
        }

        const std::filesystem::path tap_jar = prof_path.parent_path() / L"isodesk-lwjgl-tap.jar";
        if (std::filesystem::exists(tap_jar, ec)) {
            std::wstring jar_fwd = tap_jar.wstring();
            std::replace(jar_fwd.begin(), jar_fwd.end(), L'\\', L'/');
            const std::wstring java_opt = L"-javaagent:\"" + jar_fwd + L"\"";
            SetEnvironmentVariableW(L"JDK_JAVA_OPTIONS", java_opt.c_str());
        }
    }

    if (!host_fallback_mode_) {
        // Ensure Electron apps spawned inside headless IsolationSession render via GDI-compatible swapchains
        // instead of occluded DirectComposition surfaces.
        SetEnvironmentVariableW(
            L"ELECTRON_EXTRA_LAUNCH_ARGS",
            L"--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion");
    }

    HANDLE hjob = CreateJobObjectW(nullptr, nullptr);
    if (hjob != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        (void)SetInformationJobObject(hjob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        job_handle_.reset(hjob);
    }

    // In IsolationSession, hide the initial `cmd.exe /c` wrapper console window spawned by MXC
    // so the isolated desktop starts clean and unobstructed for GUI apps!
    if (!host_fallback_mode_) {
        EnumWindows(
            [](HWND hwnd, LPARAM) -> BOOL {
                if (!IsWindowVisible(hwnd)) return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(hwnd, cls, 64);
                if (wcscmp(cls, L"ConsoleWindowClass") == 0) {
                    ShowWindow(hwnd, SW_HIDE);
                }
                return TRUE;
            },
            0);

        // Try upgrading headless display resolution from 1024x768 to 1920x1080 or 1280x800 if supported by display driver
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        for (const auto& [tw, th] : {std::pair{1920, 1080}, std::pair{1280, 800}, std::pair{1280, 720}}) {
            bool switched = false;
            for (DWORD idx = 0; EnumDisplaySettingsW(nullptr, idx, &dm); ++idx) {
                if (static_cast<int>(dm.dmPelsWidth) == tw &&
                    static_cast<int>(dm.dmPelsHeight) == th &&
                    dm.dmBitsPerPel >= 24) {
                    if (ChangeDisplaySettingsW(&dm, 0) == DISP_CHANGE_SUCCESSFUL) {
                        switched = true;
                    }
                    break;
                }
            }
            if (switched) break;
        }
    }

    (void)CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia_));
    (void)CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_));
    return uia_ != nullptr && wic_ != nullptr;
}

core::JsonValue SeatWorkerEngine::ExecuteRpc(
    const core::JsonValue& req,
    FileBackedFrameRing& frame_ring) {
    const std::string op = req.GetString("op");
    if (op == "hello") {
        const std::string res_req = req.GetString("resolution");
        if (!host_fallback_mode_ && !res_req.empty()) {
            int rw = 0;
            int rh = 0;
            if (const auto xpos = res_req.find_first_of("xX"); xpos != std::string::npos) {
                rw = std::atoi(res_req.substr(0, xpos).c_str());
                rh = std::atoi(res_req.substr(xpos + 1U).c_str());
            }
            if (rw >= 640 && rh >= 480) {
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                for (DWORD idx = 0; EnumDisplaySettingsW(nullptr, idx, &dm); ++idx) {
                    if (static_cast<int>(dm.dmPelsWidth) == rw &&
                        static_cast<int>(dm.dmPelsHeight) == rh &&
                        dm.dmBitsPerPel >= 24) {
                        (void)ChangeDisplaySettingsW(&dm, 0);
                        break;
                    }
                }
            }
        }
        DWORD sess_id = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &sess_id);
        const std::string mode_str = std::format(
            "{}x{}",
            GetSystemMetrics(SM_CXSCREEN),
            GetSystemMetrics(SM_CYSCREEN));
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(true)},
            {"session_id", core::JsonValue::MakeInt(static_cast<std::int64_t>(sess_id))},
            {"screen_mode", core::JsonValue::MakeString(mode_str)},
        });
    }
    if (op == "refresh_frame") {
        RefreshPipFrameOnly(frame_ring);
        return core::JsonValue::MakeObject({{"ok", core::JsonValue::MakeBool(true)}});
    }
    if (op == "launch_app") {
        return HandleLaunchApp(req, frame_ring);
    }
    if (op == "run_command") {
        return HandleRunCommand(req);
    }
    if (op == "manage_process") {
        return HandleManageProcess(req);
    }
    if (op == "observe") {
        return HandleObserve(req, frame_ring);
    }
    if (op == "act_element") {
        return HandleActElement(req, frame_ring);
    }
    if (op == "input") {
        return HandleInput(req, frame_ring);
    }
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(false)},
        {"text", core::JsonValue::MakeString("Unsupported worker operation: " + op)},
    });
}

void SeatWorkerEngine::RefreshPipFrameOnly(FileBackedFrameRing& frame_ring) noexcept {
    if (!frame_ring.IsOpen()) return;
    try {
        const auto wins = EnumerateSeatWindows({});
        std::string unused_b64;
        (void)CaptureScreenAndEncode(wins, {}, frame_ring, false, false, unused_b64);
    } catch (...) {
    }
}

namespace {

bool IsConsoleSubsystemBinary(const std::wstring& exe_path) noexcept {
    std::ifstream f(exe_path, std::ios::binary);
    if (!f) return false;
    IMAGE_DOS_HEADER dos{};
    f.read(reinterpret_cast<char*>(&dos), sizeof(dos));
    if (!f || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        return false;
    }
    f.seekg(dos.e_lfanew, std::ios::beg);
    DWORD pe_sig = 0;
    IMAGE_FILE_HEADER fh{};
    WORD magic = 0;
    f.read(reinterpret_cast<char*>(&pe_sig), sizeof(pe_sig));
    f.read(reinterpret_cast<char*>(&fh), sizeof(fh));
    f.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    if (!f || pe_sig != IMAGE_NT_SIGNATURE) {
        return false;
    }
    f.seekg(dos.e_lfanew, std::ios::beg);
    if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        IMAGE_NT_HEADERS64 nt64{};
        f.read(reinterpret_cast<char*>(&nt64), sizeof(nt64));
        return f && nt64.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI;
    }
    if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        IMAGE_NT_HEADERS32 nt32{};
        f.read(reinterpret_cast<char*>(&nt32), sizeof(nt32));
        return f && nt32.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI;
    }
    return false;
}

std::string ResolveExecutablePathUtf8(std::string_view raw_exe_utf8) {
    std::string exe_utf8(raw_exe_utf8);
    if (exe_utf8.find('\\') != std::string::npos || exe_utf8.find('/') != std::string::npos) {
        return exe_utf8;
    }

    std::wstring cand = Utf8ToWide(exe_utf8);
    const std::string low = AsciiLower(exe_utf8);
    if (!low.ends_with(".exe") && !low.ends_with(".cmd") && !low.ends_with(".bat")) {
        cand += L".exe";
    }

    wchar_t found_buf[MAX_PATH * 2]{};
    const DWORD sp_len = SearchPathW(nullptr, cand.c_str(), nullptr, static_cast<DWORD>(std::size(found_buf)), found_buf, nullptr);
    if (sp_len > 0 && sp_len < std::size(found_buf)) {
        return WideToUtf8(found_buf);
    }

    const std::wstring subkey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + cand;
    wchar_t reg_buf[MAX_PATH * 2]{};
    DWORD cb = sizeof(reg_buf);
    std::error_code ec;
    if ((RegGetValueW(HKEY_LOCAL_MACHINE, subkey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, reg_buf, &cb) == ERROR_SUCCESS ||
         (cb = sizeof(reg_buf), RegGetValueW(HKEY_CURRENT_USER, subkey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, reg_buf, &cb) == ERROR_SUCCESS)) &&
        reg_buf[0] != L'\0' && std::filesystem::exists(reg_buf, ec)) {
        return WideToUtf8(reg_buf);
    }

    const std::string lc_low = AsciiLower(WideToUtf8(cand));
    if (lc_low == "msedge.exe") {
        static constexpr const wchar_t* kEdgePaths[] = {
            L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
            L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
        };
        for (const wchar_t* p : kEdgePaths) {
            if (std::filesystem::exists(p, ec)) return WideToUtf8(p);
        }
    } else if (lc_low == "chrome.exe") {
        static constexpr const wchar_t* kChromePaths[] = {
            L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
            L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
        };
        for (const wchar_t* p : kChromePaths) {
            if (std::filesystem::exists(p, ec)) return WideToUtf8(p);
        }
    }
    return exe_utf8;
}

bool ValidateAccessibleWorkingDir(std::string_view cwd_utf8, std::wstring& out_cwd_w, std::string& out_err) {
    out_cwd_w.clear();
    if (cwd_utf8.empty()) {
        return true;
    }
    out_cwd_w = Utf8ToWide(cwd_utf8);
    const DWORD attrs = GetFileAttributesW(out_cwd_w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            out_err = std::format(
                "Working directory '{}' is not accessible to the isolated seat (Access Denied). Pass it in desktop_seat_ensure(mount_paths=[...]) first.",
                cwd_utf8);
        } else {
            out_err = std::format("Working directory '{}' does not exist (Win32 error {}).", cwd_utf8, err);
        }
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        out_err = std::format("Working directory '{}' is not a directory.", cwd_utf8);
        return false;
    }
    std::wstring probe = out_cwd_w;
    if (!probe.ends_with(L'\\') && !probe.ends_with(L'/')) {
        probe.push_back(L'\\');
    }
    probe.push_back(L'*');
    WIN32_FIND_DATAW fd{};
    HANDLE hfind = FindFirstFileW(probe.c_str(), &fd);
    if (hfind == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            out_err = std::format(
                "Directory listing denied on '{}' inside isolated seat. Pass it in desktop_seat_ensure(mount_paths=[...]) first.",
                cwd_utf8);
            return false;
        }
    } else {
        FindClose(hfind);
    }
    return true;
}

} // namespace

core::JsonValue SeatWorkerEngine::HandleLaunchApp(
    const core::JsonValue& req,
    FileBackedFrameRing& frame_ring) {
    std::string exe_utf8 = req.GetString("executable");
    if (exe_utf8.empty()) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Missing required 'executable' parameter.")},
        });
    }
    std::string raw_args = req.GetString("args");
    const std::string cwd_utf8 = req.GetString("cwd");
    const bool isolate_prof = req.GetBool("isolate_profile", true);

    std::wstring cwd_w;
    std::string cwd_err;
    if (!ValidateAccessibleWorkingDir(cwd_utf8, cwd_w, cwd_err)) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(cwd_err)},
        });
    }

    const std::string lower_in = AsciiLower(exe_utf8);
    if (lower_in.starts_with("http://") || lower_in.starts_with("https://")) {
        raw_args = raw_args.empty() ? exe_utf8 : (exe_utf8 + " " + raw_args);
        exe_utf8 = "msedge.exe";
    }

    exe_utf8 = ResolveExecutablePathUtf8(exe_utf8);

    std::unordered_set<std::uint64_t> pre_hwnds;
    for (const auto& w : EnumerateSeatWindows({})) {
        pre_hwnds.insert(w.hwnd_id);
    }

    const std::string final_args = core::AgentSeatModel::BuildIsolatedAppArgs(
        exe_utf8,
        raw_args,
        profile_dir_utf8_,
        isolate_prof);

    const std::wstring wexe = Utf8ToWide(exe_utf8);
    std::wstring cmd_w = std::format(L"\"{}\"", wexe);
    if (!final_args.empty()) {
        cmd_w += L" ";
        cmd_w += Utf8ToWide(final_args);
    }
    std::vector<wchar_t> cmd_mut(cmd_w.begin(), cmd_w.end());
    cmd_mut.push_back(L'\0');

    const bool is_console = IsConsoleSubsystemBinary(wexe);
    const DWORD create_flags = is_console ? CREATE_NEW_CONSOLE : 0U;

    STARTUPINFOW si{.cb = sizeof(si)};
    if (host_fallback_mode_) {
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_SHOWNOACTIVATE;
    }
    PROCESS_INFORMATION pi{};
    BOOL launched = CreateProcessW(
        nullptr,
        cmd_mut.data(),
        nullptr,
        nullptr,
        FALSE,
        create_flags,
        nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(),
        &si,
        &pi);

    DWORD new_pid = 0;
    if (!launched) {
        // Fallback to ShellExecuteExW for AppExecutionAliases / UWP / PATH shims (e.g. calc.exe, wt.exe)
        const std::wstring wargs = Utf8ToWide(final_args);
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"open";
        sei.lpFile = wexe.c_str();
        sei.lpParameters = wargs.empty() ? nullptr : wargs.c_str();
        sei.lpDirectory = cwd_w.empty() ? nullptr : cwd_w.c_str();
        sei.nShow = host_fallback_mode_ ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei) && sei.hProcess != nullptr) {
            pi.hProcess = sei.hProcess;
            launched = TRUE;
        }
    }

    if (!launched) {
        const DWORD err = GetLastError();
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(std::format("Failed to launch '{}' (Win32 error {}).", exe_utf8, err))},
        });
    }

    bool exited_early = false;
    DWORD early_exit_code = 0;
    if (pi.hProcess != nullptr) {
        new_pid = GetProcessId(pi.hProcess);
        if (new_pid != 0) {
            tracked_pids_.insert(new_pid);
        }
        if (job_handle_) {
            (void)AssignProcessToJobObject(job_handle_.get(), pi.hProcess);
        }
        (void)WaitForInputIdle(pi.hProcess, 450);
        if (WaitForSingleObject(pi.hProcess, 250) == WAIT_OBJECT_0) {
            exited_early = true;
            (void)GetExitCodeProcess(pi.hProcess, &early_exit_code);
        }
        CloseHandle(pi.hProcess);
    }
    if (pi.hThread != nullptr) {
        CloseHandle(pi.hThread);
    }

    HWND found_new_hwnd = nullptr;
    if (!exited_early) {
        for (int attempt = 0; attempt < 55 && found_new_hwnd == nullptr; ++attempt) {
            Sleep(50);
            const auto cur_wins = EnumerateSeatWindows({});
            for (const auto& w : cur_wins) {
                if ((new_pid != 0 && w.pid == new_pid) ||
                    (!host_fallback_mode_ && !pre_hwnds.contains(w.hwnd_id))) {
                    found_new_hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
                    if (w.pid != 0) {
                        tracked_pids_.insert(w.pid);
                    }
                    break;
                }
            }
        }
        if (found_new_hwnd != nullptr && !host_fallback_mode_) {
            SetForegroundWindow(found_new_hwnd);
            last_seat_root_hwnd_ = found_new_hwnd;
            Sleep(100);
        }
    }
    RefreshPipFrameOnly(frame_ring);

    wchar_t def_cwd_buf[MAX_PATH * 2]{};
    GetCurrentDirectoryW(static_cast<DWORD>(std::size(def_cwd_buf)), def_cwd_buf);
    const std::string eff_cwd = cwd_w.empty() ? WideToUtf8(def_cwd_buf) : WideToUtf8(cwd_w);
    const std::string state_line = exited_early
        ? std::format("exited_early (exit_code={})", early_exit_code)
        : "running";

    const std::string report = std::format(
        "Launched application in isolated seat:\n"
        "- pid: {}\n"
        "- state: {}\n"
        "- resolved_executable: {}\n"
        "- command_line: {}\n"
        "- effective_cwd: {}\n"
        "- console_window: {}\n"
        "- hwnd: 0x{:X}",
        new_pid,
        state_line,
        exe_utf8,
        WideToUtf8(cmd_w),
        eff_cwd,
        is_console ? "true" : "false",
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(found_new_hwnd)));

    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(report)},
    });
}

core::JsonValue SeatWorkerEngine::HandleRunCommand(const core::JsonValue& req) {
    const std::string command_utf8 = req.GetString("command");
    if (command_utf8.empty()) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Missing required 'command' parameter.")},
        });
    }
    const std::string shell_mode = AsciiLower(req.GetString("shell", "powershell"));
    const std::string cwd_utf8 = req.GetString("cwd");
    const auto timeout_ms = static_cast<DWORD>(
        std::clamp<std::int64_t>(req.GetInt("timeout_ms", 30000), 200, 300000));

    std::wstring cwd_w;
    std::string cwd_err;
    if (!ValidateAccessibleWorkingDir(cwd_utf8, cwd_w, cwd_err)) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(cwd_err)},
        });
    }

    std::wstring cmd_w;
    if (shell_mode == "raw") {
        cmd_w = Utf8ToWide(command_utf8);
    } else if (shell_mode == "cmd") {
        const std::string cmd_exe = ResolveExecutablePathUtf8("cmd.exe");
        cmd_w = std::format(L"\"{}\" /d /s /c \"{}\"", Utf8ToWide(cmd_exe), Utf8ToWide(command_utf8));
    } else {
        const std::string ps_exe = ResolveExecutablePathUtf8("powershell.exe");
        const std::wstring wrapped_ps =
            L"$ProgressPreference = 'SilentlyContinue'; [Console]::OutputEncoding = [System.Text.Encoding]::UTF8; " +
            Utf8ToWide(command_utf8);
        std::vector<std::uint8_t> utf16le_bytes(wrapped_ps.size() * sizeof(wchar_t));
        if (!utf16le_bytes.empty()) {
            std::memcpy(utf16le_bytes.data(), wrapped_ps.data(), utf16le_bytes.size());
        }
        const std::string b64 = core::AgentSeatModel::EncodeBase64(utf16le_bytes);
        cmd_w = std::format(
            L"\"{}\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand {}",
            Utf8ToWide(ps_exe),
            Utf8ToWide(b64));
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE out_r = nullptr;
    HANDLE out_w = nullptr;
    HANDLE err_r = nullptr;
    HANDLE err_w = nullptr;
    if (!CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0)) {
        if (out_r) CloseHandle(out_r);
        if (out_w) CloseHandle(out_w);
        if (err_r) CloseHandle(err_r);
        if (err_w) CloseHandle(err_w);
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Failed to create stdout/stderr capture pipes.")},
        });
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_EXISTING,
        0,
        nullptr);

    STARTUPINFOW si{.cb = sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = (nul_in != INVALID_HANDLE_VALUE) ? nul_in : nullptr;
    si.hStdOutput = out_w;
    si.hStdError = err_w;

    std::vector<wchar_t> cmd_mut(cmd_w.begin(), cmd_w.end());
    cmd_mut.push_back(L'\0');

    const auto t0 = std::chrono::steady_clock::now();
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        nullptr,
        cmd_mut.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(),
        &si,
        &pi);
    if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(out_w);
    CloseHandle(err_w);

    if (!ok) {
        const DWORD err = GetLastError();
        CloseHandle(out_r);
        CloseHandle(err_r);
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(std::format("CreateProcessW failed (Win32 error {}).", err))},
        });
    }

    if (job_handle_) {
        (void)AssignProcessToJobObject(job_handle_.get(), pi.hProcess);
    }

    auto drain_pipe = [](HANDLE h, std::string& dst) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
            if (dst.size() < 65536U) {
                dst.append(buf, std::min<std::size_t>(n, 65536U - dst.size()));
            }
        }
        CloseHandle(h);
    };

    std::string stdout_utf8;
    std::string stderr_utf8;
    std::thread t_out(drain_pipe, out_r, std::ref(stdout_utf8));
    std::thread t_err(drain_pipe, err_r, std::ref(stderr_utf8));

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, timeout_ms);
    bool timed_out = false;
    if (wait_rc == WAIT_TIMEOUT) {
        timed_out = true;
        TerminateProcess(pi.hProcess, 124U);
    }

    DWORD exit_code = 0;
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (t_out.joinable()) t_out.join();
    if (t_err.joinable()) t_err.join();

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    std::string summary = std::format(
        "Command finished (exit_code={}, elapsed_ms={}{}):\n",
        exit_code,
        elapsed_ms,
        timed_out ? ", TIMED_OUT" : "");
    if (!stdout_utf8.empty()) {
        summary += "--- stdout ---\n" + stdout_utf8;
        if (!summary.ends_with('\n')) summary.push_back('\n');
    }
    if (!stderr_utf8.empty()) {
        summary += "--- stderr ---\n" + stderr_utf8;
        if (!summary.ends_with('\n')) summary.push_back('\n');
    }
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(!timed_out && exit_code == 0)},
        {"text", core::JsonValue::MakeString(summary)},
    });
}

core::JsonValue SeatWorkerEngine::HandleManageProcess(const core::JsonValue& req) {
    const std::string action = AsciiLower(req.GetString("action", "list"));
    const auto target_pid = static_cast<DWORD>(std::max<std::int64_t>(0, req.GetInt("pid", 0)));
    const std::string name_filter = AsciiLower(req.GetString("process_name"));

    DWORD my_sess = 0;
    const DWORD my_pid = GetCurrentProcessId();
    ProcessIdToSessionId(my_pid, &my_sess);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("CreateToolhelp32Snapshot failed.")},
        });
    }

    struct ProcNode {
        DWORD pid{0};
        DWORD ppid{0};
        std::string name;
    };
    std::vector<ProcNode> session_procs;
    PROCESSENTRY32W pe{.dwSize = sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
        do {
            DWORD psess = 0;
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == my_pid) continue;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &psess) || psess != my_sess) continue;
            if (host_fallback_mode_ && !tracked_pids_.contains(pe.th32ProcessID)) continue;

            const std::string pname = WideToUtf8(pe.szExeFile);
            const std::string plow = AsciiLower(pname);
            if (plow == "csrss.exe" || plow == "winlogon.exe" || plow == "dwm.exe" ||
                plow == "fontdrvhost.exe" || plow == "sihost.exe" || plow == "svchost.exe" ||
                plow == "taskhostw.exe" || plow == "ctfmon.exe" || plow == "rdpclip.exe") {
                continue;
            }
            session_procs.push_back({pe.th32ProcessID, pe.th32ParentProcessID, pname});
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    if (action == "list") {
        std::unordered_map<DWORD, std::string> win_titles;
        for (const auto& w : EnumerateSeatWindows({})) {
            if (!w.title_utf8.empty() && !win_titles.contains(w.pid)) {
                win_titles.emplace(w.pid, w.title_utf8);
            }
        }

        std::string out = std::format("Session {} active user processes:\n", my_sess);
        int shown = 0;
        for (const auto& p : session_procs) {
            if (!name_filter.empty() && AsciiLower(p.name).find(name_filter) == std::string::npos) {
                continue;
            }
            std::size_t rss_mib = 0;
            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, p.pid); hp != nullptr) {
                PROCESS_MEMORY_COUNTERS pmc{.cb = sizeof(pmc)};
                if (GetProcessMemoryInfo(hp, &pmc, sizeof(pmc))) {
                    rss_mib = pmc.WorkingSetSize / (1024U * 1024U);
                }
                CloseHandle(hp);
            }
            const auto tit_it = win_titles.find(p.pid);
            const std::string title_note = (tit_it != win_titles.end()) ? std::format(" title=\"{}\"", tit_it->second) : "";
            out += std::format("- pid={} ppid={} name={} rss={}MiB{}\n", p.pid, p.ppid, p.name, rss_mib, title_note);
            ++shown;
        }
        if (shown == 0) {
            out += "(none)\n";
        }
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(true)},
            {"text", core::JsonValue::MakeString(out)},
        });
    }

    if (action == "kill") {
        if (target_pid == 0 && name_filter.empty()) {
            return core::JsonValue::MakeObject({
                {"ok", core::JsonValue::MakeBool(false)},
                {"text", core::JsonValue::MakeString("Specify 'pid' or 'process_name' when action is 'kill'.")},
            });
        }

        std::unordered_set<DWORD> to_stop;
        for (const auto& p : session_procs) {
            if ((target_pid != 0 && p.pid == target_pid) ||
                (!name_filter.empty() && AsciiLower(p.name) == name_filter)) {
                to_stop.insert(p.pid);
            }
        }
        // Expand to include child processes in the same isolated session
        bool added = true;
        while (added) {
            added = false;
            for (const auto& p : session_procs) {
                if (!to_stop.contains(p.pid) && to_stop.contains(p.ppid)) {
                    to_stop.insert(p.pid);
                    added = true;
                }
            }
        }

        int stopped_count = 0;
        for (DWORD pid : to_stop) {
            if (HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid); hp != nullptr) {
                if (TerminateProcess(hp, 1U)) {
                    (void)WaitForSingleObject(hp, 400);
                    ++stopped_count;
                }
                CloseHandle(hp);
            }
            tracked_pids_.erase(pid);
        }

        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(stopped_count > 0)},
            {"text", core::JsonValue::MakeString(std::format("Stopped {} process(es) in session {}.", stopped_count, my_sess))},
        });
    }

    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(false)},
        {"text", core::JsonValue::MakeString("Unsupported manage_process action: " + action)},
    });
}

std::vector<core::AgentWindowSummary> SeatWorkerEngine::EnumerateSeatWindows(
    std::string_view title_filter_utf8) const {
    struct EnumCtx {
        const SeatWorkerEngine* self;
        std::string filter_lower;
        HWND fg_hwnd;
        DWORD self_pid;
        std::vector<core::AgentWindowSummary> out;
    } ctx{
        this,
        AsciiLower(title_filter_utf8),
        GetForegroundWindow(),
        GetCurrentProcessId(),
        {},
    };

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (!IsWindowVisible(hwnd)) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == c->self_pid) {
                return TRUE;
            }
            if (c->self->host_fallback_mode_ && !c->self->tracked_pids_.contains(pid)) {
                return TRUE;
            }

            RECT rc{};
            if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 16 || (rc.bottom - rc.top) < 16) {
                return TRUE;
            }

            wchar_t cls_buf[128]{};
            GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
            if (wcscmp(cls_buf, L"Progman") == 0 || wcscmp(cls_buf, L"WorkerW") == 0) {
                return TRUE;
            }

            wchar_t title_buf[256]{};
            GetWindowTextW(hwnd, title_buf, static_cast<int>(std::size(title_buf)));
            std::string title_utf8 = WideToUtf8(title_buf);
            std::string cls_utf8 = WideToUtf8(cls_buf);
            if (title_utf8.empty() && cls_utf8 == "IME") {
                return TRUE;
            }

            if (!c->filter_lower.empty()) {
                if (AsciiLower(title_utf8).find(c->filter_lower) == std::string::npos &&
                    AsciiLower(cls_utf8).find(c->filter_lower) == std::string::npos) {
                    return TRUE;
                }
            }

            core::AgentWindowSummary s{};
            s.hwnd_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd));
            s.pid = pid;
            s.title_utf8 = std::move(title_utf8);
            s.class_utf8 = std::move(cls_utf8);
            s.bounds_px = {rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top};
            s.is_foreground = (hwnd == c->fg_hwnd);
            c->out.push_back(std::move(s));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (!ctx.out.empty()) {
        const_cast<SeatWorkerEngine*>(this)->last_seat_root_hwnd_ =
            reinterpret_cast<HWND>(static_cast<std::uintptr_t>(ctx.out.front().hwnd_id));
    }
    return ctx.out;
}

void SeatWorkerEngine::CollectUiaNodesForWindow(
    HWND hwnd,
    std::vector<core::RawUiaNode>& out_raw,
    std::vector<ComPtr<IUIAutomationElement>>& out_elements) const {
    if (!uia_ || hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }

    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia_->ElementFromHandle(hwnd, &root)) || !root) {
        return;
    }

    ComPtr<IUIAutomationCondition> true_cond;
    if (FAILED(uia_->CreateTrueCondition(&true_cond)) || !true_cond) {
        return;
    }

    ComPtr<IUIAutomationElementArray> all;
    if (FAILED(root->FindAll(TreeScope_Descendants, true_cond.Get(), &all)) || !all) {
        return;
    }

    int count = 0;
    (void)all->get_Length(&count);
    const int limit = std::min(count, 1200);

    for (int i = 0; i < limit; ++i) {
        ComPtr<IUIAutomationElement> el;
        if (FAILED(all->GetElement(i, &el)) || !el) {
            continue;
        }

        BOOL offscreen = FALSE;
        (void)el->get_CurrentIsOffscreen(&offscreen);
        if (offscreen) {
            continue;
        }

        RECT brc{};
        if (FAILED(el->get_CurrentBoundingRectangle(&brc))) {
            continue;
        }
        if ((brc.right - brc.left) < 2 || (brc.bottom - brc.top) < 2) {
            continue;
        }

        CONTROLTYPEID ctype = 0;
        (void)el->get_CurrentControlType(&ctype);

        BOOL enabled = TRUE;
        (void)el->get_CurrentIsEnabled(&enabled);

        std::string name_utf8;
        if (BSTR bname = nullptr; SUCCEEDED(el->get_CurrentName(&bname)) && bname != nullptr) {
            name_utf8 = WideToUtf8(bname);
            SysFreeString(bname);
        }

        std::string auto_id_utf8;
        if (BSTR bid = nullptr; SUCCEEDED(el->get_CurrentAutomationId(&bid)) && bid != nullptr) {
            auto_id_utf8 = WideToUtf8(bid);
            SysFreeString(bid);
        }

        std::string val_utf8;
        ComPtr<IUIAutomationValuePattern> val_pat;
        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&val_pat))) && val_pat) {
            BSTR bval = nullptr;
            if (SUCCEEDED(val_pat->get_CurrentValue(&bval)) && bval != nullptr) {
                val_utf8 = WideToUtf8(bval);
                SysFreeString(bval);
            }
        }

        const std::uint64_t slot_handle = static_cast<std::uint64_t>(out_elements.size() + 1U);
        out_elements.push_back(el);

        core::RawUiaNode rn{};
        rn.runtime_handle = slot_handle;
        rn.depth = 1;
        rn.control_type = ControlTypeName(ctype);
        rn.name_utf8 = std::move(name_utf8);
        rn.value_utf8 = std::move(val_utf8);
        rn.automation_id = std::move(auto_id_utf8);
        rn.bounds_px = {brc.left, brc.top, brc.right - brc.left, brc.bottom - brc.top};
        rn.is_enabled = (enabled != FALSE);
        rn.is_offscreen = false;
        rn.is_interactive = IsInteractiveControlType(ctype);
        out_raw.push_back(std::move(rn));
    }
}

namespace {

bool HasNonBlackRegion(
    const std::uint32_t* px,
    int buf_w,
    int buf_h,
    int rx,
    int ry,
    int rw,
    int rh) noexcept {
    if (px == nullptr || buf_w <= 0 || buf_h <= 0 || rw <= 4 || rh <= 4) {
        return false;
    }
    const int x0 = std::clamp(rx, 0, buf_w - 1);
    const int y0 = std::clamp(ry, 0, buf_h - 1);
    const int x1 = std::clamp(rx + rw, x0 + 1, buf_w);
    const int y1 = std::clamp(ry + rh, y0 + 1, buf_h);
    const int step_x = std::max(1, (x1 - x0) / 32);
    const int step_y = std::max(1, (y1 - y0) / 32);

    int non_black = 0;
    for (int y = y0; y < y1; y += step_y) {
        const std::uint32_t* row = px + static_cast<std::size_t>(y) * buf_w;
        for (int x = x0; x < x1; x += step_x) {
            if ((row[x] & 0x00FFFFFFU) != 0U) {
                if (++non_black >= 4) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Distinguishes genuine rendered UI/webpage/3D content from uniform unpainted shells
// (e.g. solid #FFFFFF white or #202020 dark-mode background painted by PrintWindow when DComp is occluded).
bool HasVariedVisualContent(
    const std::uint32_t* px,
    int buf_w,
    int buf_h,
    int rx,
    int ry,
    int rw,
    int rh) noexcept {
    if (px == nullptr || buf_w <= 0 || buf_h <= 0 || rw <= 8 || rh <= 8) {
        return false;
    }
    const int x0 = std::clamp(rx, 0, buf_w - 1);
    const int y0 = std::clamp(ry, 0, buf_h - 1);
    const int x1 = std::clamp(rx + rw, x0 + 1, buf_w);
    const int y1 = std::clamp(ry + rh, y0 + 1, buf_h);
    const int step_x = std::max(1, (x1 - x0) / 24);
    const int step_y = std::max(1, (y1 - y0) / 24);

    int non_black = 0;
    int edge_jumps = 0;
    std::uint16_t buckets[8]{};
    int num_buckets = 0;

    for (int y = y0; y < y1; y += step_y) {
        const std::uint32_t* row = px + static_cast<std::size_t>(y) * buf_w;
        std::uint32_t prev_c = row[x0] & 0x00FFFFFFU;
        for (int x = x0; x < x1; x += step_x) {
            const std::uint32_t c = row[x] & 0x00FFFFFFU;
            if (c != 0U) {
                ++non_black;
            }
            const int r = static_cast<int>((c >> 16U) & 0xFFU);
            const int g = static_cast<int>((c >> 8U) & 0xFFU);
            const int b = static_cast<int>(c & 0xFFU);

            const int pr = static_cast<int>((prev_c >> 16U) & 0xFFU);
            const int pg = static_cast<int>((prev_c >> 8U) & 0xFFU);
            const int pb = static_cast<int>(prev_c & 0xFFU);
            if (std::abs(r - pr) + std::abs(g - pg) + std::abs(b - pb) >= 24) {
                ++edge_jumps;
            }
            prev_c = c;

            const auto q = static_cast<std::uint16_t>(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
            bool known = false;
            for (int bi = 0; bi < num_buckets; ++bi) {
                if (buckets[bi] == q) {
                    known = true;
                    break;
                }
            }
            if (!known && num_buckets < 8) {
                buckets[num_buckets++] = q;
            }
            if (non_black >= 4 && (num_buckets >= 3 || edge_jumps >= 4)) {
                return true;
            }
        }
    }
    return false;
}

bool TryCaptureWindowWgc(
    HWND hwnd,
    std::uint32_t* dst_screen_bgra,
    int scr_w,
    int scr_h,
    int win_x,
    int win_y) noexcept {
    try {
        if (!winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported()) {
            return false;
        }

        ComPtr<ID3D11Device> d3d;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &d3d,
            &fl,
            &ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr,
                0,
                D3D11_SDK_VERSION,
                &d3d,
                &fl,
                &ctx);
            if (FAILED(hr)) {
                return false;
            }
        }

        ComPtr<IDXGIDevice> dxgi_dev;
        if (FAILED(d3d.As(&dxgi_dev)) || !dxgi_dev) {
            return false;
        }
        winrt::com_ptr<::IInspectable> inspectable_dev;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev.Get(), inspectable_dev.put())) || !inspectable_dev) {
            return false;
        }
        auto winrt_dev = inspectable_dev.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
            ::IGraphicsCaptureItemInterop>();
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        if (FAILED(interop->CreateForWindow(
                hwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                winrt::put_abi(item))) ||
            !item) {
            return false;
        }

        const auto sz = item.Size();
        if (sz.Width <= 4 || sz.Height <= 4) {
            return false;
        }

        auto pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrt_dev,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            1,
            sz);
        auto session = pool.CreateCaptureSession(item);
        session.IsCursorCaptureEnabled(false);
        session.StartCapture();

        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
        for (int attempt = 0; attempt < 18 && !frame; ++attempt) {
            Sleep(10);
            frame = pool.TryGetNextFrame();
        }
        if (!frame) {
            session.Close();
            pool.Close();
            return false;
        }

        auto surf = frame.Surface();
        auto access = surf.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> src_tex;
        if (FAILED(access->GetInterface(IID_PPV_ARGS(&src_tex))) || !src_tex) {
            frame.Close();
            session.Close();
            pool.Close();
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        src_tex->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;

        ComPtr<ID3D11Texture2D> stage_tex;
        if (FAILED(d3d->CreateTexture2D(&desc, nullptr, &stage_tex)) || !stage_tex) {
            frame.Close();
            session.Close();
            pool.Close();
            return false;
        }
        ctx->CopyResource(stage_tex.Get(), src_tex.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        bool copied = false;
        if (SUCCEEDED(ctx->Map(stage_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData != nullptr) {
            const int copy_w = static_cast<int>(desc.Width);
            const int copy_h = static_cast<int>(desc.Height);
            for (int row = 0; row < copy_h; ++row) {
                const int dy = win_y + row;
                if (dy < 0 || dy >= scr_h) continue;
                const auto* srow = reinterpret_cast<const std::uint32_t*>(
                    static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(row) * mapped.RowPitch);
                for (int col = 0; col < copy_w; ++col) {
                    const int dx = win_x + col;
                    if (dx < 0 || dx >= scr_w) continue;
                    dst_screen_bgra[static_cast<std::size_t>(dy) * scr_w + dx] = srow[col] | 0xFF000000U;
                }
            }
            ctx->Unmap(stage_tex.Get(), 0);
            copied = HasNonBlackRegion(dst_screen_bgra, scr_w, scr_h, win_x, win_y, copy_w, copy_h);
        }

        frame.Close();
        session.Close();
        pool.Close();
        return copied;
    } catch (...) {
        return false;
    }
}

struct ScopedWinHttp {
    HINTERNET h{nullptr};
    explicit ScopedWinHttp(HINTERNET handle = nullptr) noexcept : h(handle) {}
    ~ScopedWinHttp() { Close(); }
    void Close() noexcept {
        if (h != nullptr) {
            WinHttpCloseHandle(h);
            h = nullptr;
        }
    }
    void Reset(HINTERNET handle = nullptr) noexcept {
        Close();
        h = handle;
    }
    ScopedWinHttp(const ScopedWinHttp&) = delete;
    ScopedWinHttp& operator=(const ScopedWinHttp&) = delete;
    explicit operator bool() const noexcept { return h != nullptr; }
};

bool ReadDevToolsPortFile(
    const std::filesystem::path& port_file,
    int& out_port,
    std::string& out_browser_ws_path) noexcept {
    out_port = 0;
    out_browser_ws_path.clear();
    std::error_code ec;
    if (!std::filesystem::exists(port_file, ec)) {
        return false;
    }
    std::ifstream in(port_file, std::ios::in);
    std::string port_line;
    if (!std::getline(in, port_line)) {
        return false;
    }
    const int p = std::atoi(port_line.c_str());
    if (p <= 0 || p > 65535) {
        return false;
    }
    out_port = p;
    std::string ws_line;
    if (std::getline(in, ws_line)) {
        while (!ws_line.empty() && (ws_line.back() == '\r' || ws_line.back() == '\n' || ws_line.back() == ' ')) {
            ws_line.pop_back();
        }
        if (ws_line.starts_with("/devtools/")) {
            out_browser_ws_path = std::move(ws_line);
        }
    }
    return true;
}

bool DiscoverChromiumDebugEndpoint(
    std::string_view profile_dir_utf8,
    int& out_port,
    std::string& out_browser_ws_path) noexcept {
    std::error_code ec;
    if (!profile_dir_utf8.empty()) {
        const std::filesystem::path base(Utf8ToWide(profile_dir_utf8));
        if (ReadDevToolsPortFile(base / L"browser_profile" / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
            return true;
        }
        if (ReadDevToolsPortFile(base / L"vscode_profile" / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
            return true;
        }
        for (const auto& entry : std::filesystem::directory_iterator(base, ec)) {
            if (entry.is_directory(ec)) {
                if (ReadDevToolsPortFile(entry.path() / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
                    return true;
                }
            }
        }
    }

    // Also discover Playwright / Puppeteer / default browser profiles in the isolated user's %TEMP% and %LOCALAPPDATA%
    wchar_t tmp_buf[MAX_PATH * 2]{};
    const DWORD tmp_len = GetTempPathW(static_cast<DWORD>(std::size(tmp_buf)), tmp_buf);
    if (tmp_len > 0 && tmp_len < std::size(tmp_buf)) {
        for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(tmp_buf), ec)) {
            if (entry.is_directory(ec)) {
                if (ReadDevToolsPortFile(entry.path() / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
                    return true;
                }
            }
        }
    }

    wchar_t lad_buf[MAX_PATH * 2]{};
    const DWORD lad_len = GetEnvironmentVariableW(L"LOCALAPPDATA", lad_buf, static_cast<DWORD>(std::size(lad_buf)));
    if (lad_len > 0 && lad_len < std::size(lad_buf)) {
        const std::filesystem::path lad(lad_buf);
        if (ReadDevToolsPortFile(lad / L"Microsoft" / L"Edge" / L"User Data" / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
            return true;
        }
        if (ReadDevToolsPortFile(lad / L"Google" / L"Chrome" / L"User Data" / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
            return true;
        }
    }
    return false;
}

bool HttpGetLocalJson(HINTERNET conn, const wchar_t* path_w, std::string& out_json) {
    out_json.clear();
    ScopedWinHttp req(WinHttpOpenRequest(
        conn, L"GET", path_w, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
    if (!req) return false;
    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        return false;
    }
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) break;
        const std::size_t old_sz = out_json.size();
        out_json.resize(old_sz + avail);
        DWORD read_n = 0;
        if (!WinHttpReadData(req.h, out_json.data() + old_sz, avail, &read_n) || read_n == 0) {
            out_json.resize(old_sz);
            break;
        }
        out_json.resize(old_sz + read_n);
    }
    return !out_json.empty();
}

bool DecodeWicJpegIntoRect(
    IWICImagingFactory* wic,
    const std::vector<std::uint8_t>& jpg_bytes,
    std::uint32_t* dst_screen_bgra,
    int scr_w,
    int scr_h,
    int dst_x,
    int dst_y,
    int dst_w,
    int dst_h) noexcept {
    if (wic == nullptr || dst_screen_bgra == nullptr || jpg_bytes.size() < 64U || dst_w < 16 || dst_h < 16) {
        return false;
    }
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) {
        return false;
    }
    ULONG written = 0;
    if (FAILED(stream->Write(jpg_bytes.data(), static_cast<ULONG>(jpg_bytes.size()), &written))) {
        return false;
    }
    const LARGE_INTEGER zero{};
    (void)stream->Seek(zero, STREAM_SEEK_SET, nullptr);

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame_dec;
    if (FAILED(decoder->GetFrame(0, &frame_dec)) || !frame_dec) {
        return false;
    }
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) || !scaler) {
        return false;
    }
    if (FAILED(scaler->Initialize(
            frame_dec.Get(),
            static_cast<UINT>(dst_w),
            static_cast<UINT>(dst_h),
            WICBitmapInterpolationModeFant))) {
        return false;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) {
        return false;
    }
    if (FAILED(conv->Initialize(
            scaler.Get(),
            GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return false;
    }

    std::vector<std::uint32_t> page_px(static_cast<std::size_t>(dst_w) * static_cast<std::size_t>(dst_h));
    if (FAILED(conv->CopyPixels(
            nullptr,
            static_cast<UINT>(dst_w * 4),
            static_cast<UINT>(page_px.size() * 4U),
            reinterpret_cast<BYTE*>(page_px.data())))) {
        return false;
    }

    for (int row = 0; row < dst_h; ++row) {
        const int dy = dst_y + row;
        if (dy < 0 || dy >= scr_h) continue;
        const std::uint32_t* srow = page_px.data() + static_cast<std::size_t>(row) * dst_w;
        std::uint32_t* drow = dst_screen_bgra + static_cast<std::size_t>(dy) * scr_w;
        for (int col = 0; col < dst_w; ++col) {
            const int dx = dst_x + col;
            if (dx < 0 || dx >= scr_w) continue;
            drow[dx] = srow[col] | 0xFF000000U;
        }
    }
    return true;
}

} // namespace

// Persistent, non-exclusive Browser-level CDP client (`/devtools/browser/<guid>` + `Target.attachToTarget(flatten:true)`).
// Keeps one reusable WebSocket open across 8fps PiP frames (~8ms latency) and never kicks off Playwright / DevTools!
struct SeatWorkerEngine::CdpPersistentClient {
    ScopedWinHttp session;
    ScopedWinHttp conn;
    ScopedWinHttp ws;
    int connected_port{0};
    std::string connected_path;
    std::string attached_target_id;
    std::string flat_session_id;
    int next_id{1};
    std::vector<char> rx_chunk;

    CdpPersistentClient() : rx_chunk(64 * 1024) {}

    void Reset() noexcept {
        if (ws) {
            (void)WinHttpWebSocketClose(ws.h, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        }
        ws.Close();
        conn.Close();
        session.Close();
        connected_port = 0;
        connected_path.clear();
        attached_target_id.clear();
        flat_session_id.clear();
    }

    bool EnsureConnected(int port, const std::string& ws_path) noexcept {
        if (ws && connected_port == port && connected_path == ws_path) {
            return true;
        }
        Reset();
        if (port <= 0 || ws_path.empty()) {
            return false;
        }
        session.Reset(WinHttpOpen(
            L"IsoDeskWorker/2.0",
            WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
        if (!session) return false;
        WinHttpSetTimeouts(session.h, 120, 120, 400, 900);

        conn.Reset(WinHttpConnect(session.h, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
        if (!conn) {
            Reset();
            return false;
        }

        const std::wstring wpath = Utf8ToWide(ws_path);
        ScopedWinHttp up_req(WinHttpOpenRequest(
            conn.h, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
        if (!up_req ||
            !WinHttpSetOption(up_req.h, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(up_req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(up_req.h, nullptr)) {
            Reset();
            return false;
        }

        ws.Reset(WinHttpWebSocketCompleteUpgrade(up_req.h, 0));
        up_req.Close();
        if (!ws) {
            Reset();
            return false;
        }
        connected_port = port;
        connected_path = ws_path;
        return true;
    }

    std::optional<core::JsonValue> CallRpc(const std::string& req_json, int expected_id) {
        if (!ws) return std::nullopt;
        if (WinHttpWebSocketSend(
                ws.h,
                WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                const_cast<char*>(req_json.data()),
                static_cast<DWORD>(req_json.size())) != NO_ERROR) {
            return std::nullopt;
        }

        // Read messages, skipping async CDP event notifications until `id == expected_id` arrives
        for (int msg_idx = 0; msg_idx < 32; ++msg_idx) {
            std::string msg_buf;
            msg_buf.reserve(64 * 1024);
            for (int frag = 0; frag < 256; ++frag) {
                DWORD got = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE btype = WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
                if (WinHttpWebSocketReceive(
                        ws.h,
                        rx_chunk.data(),
                        static_cast<DWORD>(rx_chunk.size()),
                        &got,
                        &btype) != NO_ERROR) {
                    return std::nullopt;
                }
                if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                    return std::nullopt;
                }
                if (got > 0) {
                    msg_buf.append(rx_chunk.data(), got);
                }
                if (btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                    break;
                }
            }
            const auto doc = core::McpProtocol::ParseJson(msg_buf);
            if (doc && doc->IsObject() && doc->GetInt("id", -1) == expected_id) {
                return doc;
            }
        }
        return std::nullopt;
    }

    bool CaptureViaBrowserWsOnce(int port, const std::string& browser_ws_path, std::vector<std::uint8_t>& out_jpg) {
        if (!EnsureConnected(port, browser_ws_path)) {
            return false;
        }

        const int id_targets = next_id++;
        const auto targets_doc = CallRpc(
            std::format(R"({{"id":{},"method":"Target.getTargets"}})", id_targets),
            id_targets);
        if (!targets_doc) return false;
        const core::JsonValue* t_res = targets_doc->Find("result");
        const core::JsonValue* t_arr = (t_res != nullptr) ? t_res->Find("targetInfos") : nullptr;
        if (t_arr == nullptr || !t_arr->IsArray()) return false;

        std::string chosen_tid;
        for (const auto& item : t_arr->arr_val) {
            if (item.GetString("type") == "page") {
                const std::string u = item.GetString("url");
                const std::string tid = item.GetString("targetId");
                if (tid.empty() || u.starts_with("devtools://")) continue;
                if (chosen_tid.empty() || !u.starts_with("about:blank")) {
                    chosen_tid = tid;
                    if (!u.starts_with("about:blank")) break;
                }
            }
        }
        if (chosen_tid.empty()) return false;

        if (chosen_tid != attached_target_id || flat_session_id.empty()) {
            const int id_att = next_id++;
            const auto att_doc = CallRpc(
                std::format(
                    R"({{"id":{},"method":"Target.attachToTarget","params":{{"targetId":"{}","flatten":true}}}})",
                    id_att,
                    core::McpProtocol::EscapeJsonString(chosen_tid)),
                id_att);
            if (!att_doc) return false;
            const core::JsonValue* a_res = att_doc->Find("result");
            if (a_res == nullptr) return false;
            flat_session_id = a_res->GetString("sessionId");
            if (flat_session_id.empty()) return false;
            attached_target_id = chosen_tid;
        }

        const int id_cap = next_id++;
        const auto cap_doc = CallRpc(
            std::format(
                R"({{"id":{},"sessionId":"{}","method":"Page.captureScreenshot","params":{{"format":"jpeg","quality":82}}}})",
                id_cap,
                core::McpProtocol::EscapeJsonString(flat_session_id)),
            id_cap);
        if (!cap_doc) {
            attached_target_id.clear();
            flat_session_id.clear();
            return false;
        }
        const core::JsonValue* c_res = cap_doc->Find("result");
        if (c_res == nullptr) {
            attached_target_id.clear();
            flat_session_id.clear();
            return false;
        }
        const std::string b64 = c_res->GetString("data");
        if (b64.empty()) return false;
        out_jpg = core::AgentSeatModel::DecodeBase64(b64);
        return out_jpg.size() >= 64U;
    }

    bool CaptureActivePageJpeg(int port, std::string browser_ws_path, std::vector<std::uint8_t>& out_jpg) noexcept {
        try {
            out_jpg.clear();
            if (port <= 0) return false;

            if (browser_ws_path.empty()) {
                ScopedWinHttp s(WinHttpOpen(
                    L"IsoDeskWorker/2.0",
                    WINHTTP_ACCESS_TYPE_NO_PROXY,
                    WINHTTP_NO_PROXY_NAME,
                    WINHTTP_NO_PROXY_BYPASS,
                    0));
                if (s) {
                    WinHttpSetTimeouts(s.h, 120, 120, 350, 700);
                    ScopedWinHttp c(WinHttpConnect(s.h, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
                    std::string ver_json;
                    if (c && HttpGetLocalJson(c.h, L"/json/version", ver_json)) {
                        if (const auto vdoc = core::McpProtocol::ParseJson(ver_json); vdoc && vdoc->IsObject()) {
                            const std::string wsu = vdoc->GetString("webSocketDebuggerUrl");
                            if (const auto sp = wsu.find("/devtools/"); sp != std::string::npos) {
                                browser_ws_path = wsu.substr(sp);
                            }
                        }
                    }
                }
            }

            if (!browser_ws_path.empty()) {
                if (CaptureViaBrowserWsOnce(port, browser_ws_path, out_jpg)) {
                    return true;
                }
                Reset();
                if (CaptureViaBrowserWsOnce(port, browser_ws_path, out_jpg)) {
                    return true;
                }
                Reset();
            }

            // Fallback: direct /json/list -> /devtools/page/<id>
            ScopedWinHttp s(WinHttpOpen(
                L"IsoDeskWorker/2.0",
                WINHTTP_ACCESS_TYPE_NO_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0));
            if (!s) return false;
            WinHttpSetTimeouts(s.h, 120, 120, 400, 900);
            ScopedWinHttp c(WinHttpConnect(s.h, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
            if (!c) return false;

            std::string list_json;
            if (!HttpGetLocalJson(c.h, L"/json/list", list_json)) return false;
            const auto list_doc = core::McpProtocol::ParseJson(list_json);
            if (!list_doc || !list_doc->IsArray()) return false;

            std::string page_ws_path;
            for (const auto& entry : list_doc->arr_val) {
                if (entry.GetString("type") == "page") {
                    const std::string u = entry.GetString("url");
                    const std::string wsu = entry.GetString("webSocketDebuggerUrl");
                    if (!wsu.empty() && !u.starts_with("devtools://")) {
                        if (const auto sp = wsu.find("/devtools/"); sp != std::string::npos) {
                            page_ws_path = wsu.substr(sp);
                            if (!u.starts_with("about:blank")) break;
                        }
                    }
                }
            }
            if (page_ws_path.empty()) return false;

            if (!EnsureConnected(port, page_ws_path)) return false;
            const int id_cap = next_id++;
            const auto cap_doc = CallRpc(
                std::format(
                    R"({{"id":{},"method":"Page.captureScreenshot","params":{{"format":"jpeg","quality":82}}}})",
                    id_cap),
                id_cap);
            Reset();
            if (!cap_doc) return false;
            const core::JsonValue* res_obj = cap_doc->Find("result");
            if (res_obj == nullptr) return false;
            out_jpg = core::AgentSeatModel::DecodeBase64(res_obj->GetString("data"));
            return out_jpg.size() >= 64U;
        } catch (...) {
            Reset();
            return false;
        }
    }
};

SeatWorkerEngine::SeatWorkerEngine()
    : cdp_client_(std::make_unique<CdpPersistentClient>()) {}

SeatWorkerEngine::~SeatWorkerEngine() {
    cdp_client_.reset();
    if (ext_frame_view_ != nullptr) {
        UnmapViewOfFile(ext_frame_view_);
        ext_frame_view_ = nullptr;
    }
}

bool SeatWorkerEngine::CaptureScreenAndEncode(
    const std::vector<core::AgentWindowSummary>& windows,
    const std::vector<core::AnchoredUiaElement>& anchors,
    FileBackedFrameRing& frame_ring,
    bool encode_jpeg,
    bool annotate_som,
    std::string& out_jpeg_base64) {
    out_jpeg_base64.clear();

    const int scr_w = std::clamp(GetSystemMetrics(SM_CXSCREEN), 320, static_cast<int>(core::kAgentMaxFrameWidth));
    const int scr_h = std::clamp(GetSystemMetrics(SM_CYSCREEN), 240, static_cast<int>(core::kAgentMaxFrameHeight));

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = scr_w;
    bmi.bmiHeader.biHeight = -scr_h; // top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    if (dib == nullptr || dib_bits == nullptr) {
        if (dib) DeleteObject(dib);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return false;
    }
    HGDIOBJ old_bmp = SelectObject(mem_dc, dib);

    if (!host_fallback_mode_) {
        (void)BitBlt(mem_dc, 0, 0, scr_w, scr_h, screen_dc, 0, 0, SRCCOPY);
    } else {
        RECT bg_rc{0, 0, scr_w, scr_h};
        HBRUSH dark_bg = CreateSolidBrush(RGB(18, 22, 30));
        FillRect(mem_dc, &bg_rc, dark_bg);
        DeleteObject(dark_bg);
    }

    active_cdp_doc_rect_ = {0, 0, 0, 0};
    auto* screen_px = static_cast<std::uint32_t*>(dib_bits);
    bool any_meaningful_window = false;

    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(it->hwnd_id));
        if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
            continue;
        }
        const int ww = std::clamp(it->bounds_px.width, 16, scr_w);
        const int wh = std::clamp(it->bounds_px.height, 16, scr_h);
        const int local_in_x = std::min(24, ww / 4);
        const int local_in_y = std::min(56, wh / 3);
        const int local_in_w = std::max(8, ww - local_in_x * 2);
        const int local_in_h = std::max(8, wh - local_in_y - local_in_x);

        bool pw_client_varied = false;
        BITMAPINFO wbmi{};
        wbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        wbmi.bmiHeader.biWidth = ww;
        wbmi.bmiHeader.biHeight = -wh;
        wbmi.bmiHeader.biPlanes = 1;
        wbmi.bmiHeader.biBitCount = 32;
        wbmi.bmiHeader.biCompression = BI_RGB;

        void* win_bits = nullptr;
        HDC win_dc = CreateCompatibleDC(screen_dc);
        HBITMAP win_bmp = CreateDIBSection(screen_dc, &wbmi, DIB_RGB_COLORS, &win_bits, nullptr, 0);
        if (win_bmp != nullptr && win_bits != nullptr) {
            HGDIOBJ old_wb = SelectObject(win_dc, win_bmp);
            const auto* wpx = static_cast<const std::uint32_t*>(win_bits);

            bool got_non_black = false;
            if (PrintWindow(hwnd, win_dc, PW_RENDERFULLCONTENT) &&
                HasNonBlackRegion(wpx, ww, wh, 0, 0, ww, wh)) {
                got_non_black = true;
            } else {
                std::memset(win_bits, 0, static_cast<std::size_t>(ww) * wh * 4U);
                if (PrintWindow(hwnd, win_dc, 0) &&
                    HasNonBlackRegion(wpx, ww, wh, 0, 0, ww, wh)) {
                    got_non_black = true;
                }
            }

            if (got_non_black) {
                pw_client_varied = HasVariedVisualContent(wpx, ww, wh, local_in_x, local_in_y, local_in_w, local_in_h);
                (void)BitBlt(mem_dc, it->bounds_px.x, it->bounds_px.y, ww, wh, win_dc, 0, 0, SRCCOPY);
                if (pw_client_varied) {
                    any_meaningful_window = true;
                }
            }
            SelectObject(win_dc, old_wb);
        }
        if (win_bmp != nullptr) DeleteObject(win_bmp);
        DeleteDC(win_dc);

        // Chromium / Edge / Electron: NEVER let a flat white/grey PrintWindow shell skip CDP webpage capture!
        if (it->class_utf8 == "Chrome_WidgetWin_1") {
            int cdp_port = 0;
            std::string browser_ws_path;
            if ((!pw_client_varied || (windows.size() == 1U && !annotate_som)) &&
                cdp_client_ &&
                DiscoverChromiumDebugEndpoint(profile_dir_utf8_, cdp_port, browser_ws_path)) {
                std::vector<std::uint8_t> jpg_bytes;
                if (cdp_client_->CaptureActivePageJpeg(cdp_port, browser_ws_path, jpg_bytes)) {
                    RECT doc_rc{0, 79, scr_w, scr_h};
                    HWND rwh = FindWindowExW(hwnd, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr);
                    RECT rrc{};
                    if (rwh != nullptr && GetWindowRect(rwh, &rrc) &&
                        (rrc.right - rrc.left) > 64 && (rrc.bottom - rrc.top) > 64) {
                        doc_rc = rrc;
                    } else if (GetWindowRect(hwnd, &rrc) && (rrc.bottom - rrc.top) > 120) {
                        doc_rc = {rrc.left, rrc.top + 79, rrc.right, rrc.bottom};
                    }

                    const bool full_bleed_pip = (windows.size() == 1U && !annotate_som);
                    const int dst_x = full_bleed_pip ? 0 : doc_rc.left;
                    const int dst_y = full_bleed_pip ? 0 : doc_rc.top;
                    const int dst_w = full_bleed_pip ? scr_w : std::max(16, static_cast<int>(doc_rc.right - doc_rc.left));
                    const int dst_h = full_bleed_pip ? scr_h : std::max(16, static_cast<int>(doc_rc.bottom - doc_rc.top));

                    if (DecodeWicJpegIntoRect(wic_.Get(), jpg_bytes, screen_px, scr_w, scr_h, dst_x, dst_y, dst_w, dst_h)) {
                        if (full_bleed_pip) {
                            active_cdp_doc_rect_ = doc_rc;
                        }
                        any_meaningful_window = true;
                        pw_client_varied = true;
                    }
                }
            }
        }

        // Non-browser GPU / OpenGL / LWJGL window (where PrintWindow painted only black or uniform #FFFFFF/#202020 shell):
        if (!pw_client_varied && ext_frame_view_ != nullptr) {
            auto* ext_hdr = reinterpret_cast<core::AgentExternalFrameHeader*>(ext_frame_view_);
            const std::uint64_t next_req = ext_hdr->request_seq + 1ULL;
            ext_hdr->request_seq = next_req;
            MemoryBarrier();
            for (int wait_i = 0; wait_i < 16 && ext_hdr->captured_seq != next_req; ++wait_i) {
                Sleep(5);
            }
            if (ext_hdr->captured_seq == next_req &&
                ext_hdr->width >= 8U && ext_hdr->width <= core::kAgentMaxFrameWidth &&
                ext_hdr->height >= 8U && ext_hdr->height <= core::kAgentMaxFrameHeight) {
                const int gw = static_cast<int>(ext_hdr->width);
                const int gh = static_cast<int>(ext_hdr->height);
                const auto* gl_px = reinterpret_cast<const std::uint32_t*>(
                    ext_frame_view_ + sizeof(core::AgentExternalFrameHeader));

                RECT crc{};
                POINT cpt{0, 0};
                GetClientRect(hwnd, &crc);
                ClientToScreen(hwnd, &cpt);

                if (windows.size() == 1U && !annotate_som) {
                    active_cdp_doc_rect_ = {cpt.x, cpt.y, cpt.x + gw, cpt.y + gh};
                    if (frame_ring.IsOpen()) {
                        frame_ring.WriteFrameBgra(
                            gl_px,
                            static_cast<std::uint32_t>(gw),
                            static_cast<std::uint32_t>(gh),
                            static_cast<std::uint32_t>(gw * 4),
                            core::AgentSeatState::AgentActive,
                            "Active");
                    }
                    if (encode_jpeg && wic_) {
                        ComPtr<IWICBitmap> wic_bmp;
                        if (SUCCEEDED(wic_->CreateBitmapFromMemory(
                                static_cast<UINT>(gw),
                                static_cast<UINT>(gh),
                                GUID_WICPixelFormat32bppBGRA,
                                static_cast<UINT>(gw * 4),
                                static_cast<UINT>(gw * gh * 4),
                                const_cast<BYTE*>(reinterpret_cast<const BYTE*>(gl_px)),
                                &wic_bmp)) &&
                            wic_bmp) {
                            ComPtr<IStream> mem_stream;
                            if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) && mem_stream) {
                                ComPtr<IWICBitmapEncoder> encoder;
                                if (SUCCEEDED(wic_->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) &&
                                    SUCCEEDED(encoder->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) {
                                    ComPtr<IWICBitmapFrameEncode> frame;
                                    ComPtr<IPropertyBag2> props;
                                    if (SUCCEEDED(encoder->CreateNewFrame(&frame, &props)) && frame) {
                                        if (props) {
                                            PROPBAG2 opt{};
                                            wchar_t qname[] = L"ImageQuality";
                                            opt.pstrName = qname;
                                            VARIANT var{};
                                            var.vt = VT_R4;
                                            var.fltVal = 0.82f;
                                            (void)props->Write(1, &opt, &var);
                                        }
                                        if (SUCCEEDED(frame->Initialize(props.Get()))) {
                                            (void)frame->SetSize(static_cast<UINT>(gw), static_cast<UINT>(gh));
                                            WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
                                            (void)frame->SetPixelFormat(&fmt);
                                            (void)frame->WriteSource(wic_bmp.Get(), nullptr);
                                            if (SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) {
                                                STATSTG stg{};
                                                if (SUCCEEDED(mem_stream->Stat(&stg, STATFLAG_NONAME)) &&
                                                    stg.cbSize.QuadPart > 0) {
                                                    const auto sz = static_cast<std::size_t>(stg.cbSize.QuadPart);
                                                    std::vector<std::uint8_t> jpg_bytes(sz);
                                                    const LARGE_INTEGER zero{};
                                                    (void)mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                                                    ULONG cb_read = 0;
                                                    if (SUCCEEDED(mem_stream->Read(
                                                            jpg_bytes.data(), static_cast<ULONG>(sz), &cb_read)) &&
                                                        cb_read > 0) {
                                                        jpg_bytes.resize(cb_read);
                                                        out_jpeg_base64 = core::AgentSeatModel::EncodeBase64(jpg_bytes);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    SelectObject(mem_dc, old_bmp);
                    DeleteObject(dib);
                    DeleteDC(mem_dc);
                    ReleaseDC(nullptr, screen_dc);
                    return true;
                }

                for (int row = 0; row < gh; ++row) {
                    const int dy = cpt.y + row;
                    if (dy < 0 || dy >= scr_h) continue;
                    const std::uint32_t* srow = gl_px + static_cast<std::size_t>(row) * gw;
                    std::uint32_t* drow = screen_px + static_cast<std::size_t>(dy) * scr_w;
                    for (int col = 0; col < gw; ++col) {
                        const int dx = cpt.x + col;
                        if (dx < 0 || dx >= scr_w) continue;
                        drow[dx] = srow[col] | 0xFF000000U;
                    }
                }
                any_meaningful_window = true;
                pw_client_varied = true;
            }
        }

        // Try WGC only when host session or before circuit-breaker trips in headless session
        if (!pw_client_varied && (host_fallback_mode_ || wgc_fail_streak_ < 2)) {
            if (TryCaptureWindowWgc(hwnd, screen_px, scr_w, scr_h, it->bounds_px.x, it->bounds_px.y)) {
                wgc_fail_streak_ = 0;
                any_meaningful_window = true;
            } else {
                ++wgc_fail_streak_;
            }
        }
    }

    // Force opaque alpha channel (GDI operations leave alpha=0 on 32bpp DIBs, which D2D premultiplies!)
    auto* px = static_cast<std::uint32_t*>(dib_bits);
    const std::size_t total_px = static_cast<std::size_t>(scr_w) * static_cast<std::size_t>(scr_h);
    for (std::size_t i = 0; i < total_px; ++i) {
        px[i] |= 0xFF000000U;
    }

    // Anti-clobber guard: never overwrite a valid rendered frame in PiP with a transient blank capture!
    if (!windows.empty()) {
        if (any_meaningful_window || HasVariedVisualContent(px, scr_w, scr_h, 0, 0, scr_w, scr_h)) {
            last_valid_frame_bgra_.assign(px, px + total_px);
            last_valid_w_ = scr_w;
            last_valid_h_ = scr_h;
        } else if (last_valid_w_ == scr_w &&
                   last_valid_h_ == scr_h &&
                   last_valid_frame_bgra_.size() == total_px) {
            std::memcpy(px, last_valid_frame_bgra_.data(), total_px * sizeof(std::uint32_t));
        }
    } else {
        last_valid_frame_bgra_.clear();
        last_valid_w_ = 0;
        last_valid_h_ = 0;
    }

    // Push clean un-annotated BGRA frame to PiP shared memory ring!
    if (frame_ring.IsOpen()) {
        frame_ring.WriteFrameBgra(
            dib_bits,
            static_cast<std::uint32_t>(scr_w),
            static_cast<std::uint32_t>(scr_h),
            static_cast<std::uint32_t>(scr_w * 4),
            core::AgentSeatState::AgentActive,
            "Active");
    }

    if (encode_jpeg && wic_) {
        if (annotate_som && !anchors.empty()) {
            HPEN box_pen = CreatePen(PS_SOLID, 2, RGB(0, 210, 255));
            HBRUSH tag_bg = CreateSolidBrush(RGB(12, 32, 48));
            HGDIOBJ old_pen = SelectObject(mem_dc, box_pen);
            HGDIOBJ old_brush = SelectObject(mem_dc, GetStockObject(NULL_BRUSH));
            SetBkMode(mem_dc, TRANSPARENT);
            SetTextColor(mem_dc, RGB(120, 240, 255));

            for (const auto& a : anchors) {
                Rectangle(
                    mem_dc,
                    a.bounds_px.x,
                    a.bounds_px.y,
                    a.bounds_px.x + a.bounds_px.width,
                    a.bounds_px.y + a.bounds_px.height);
                const std::wstring tag = std::format(L"#{}", a.anchor_id);
                RECT tag_rc{
                    a.bounds_px.x,
                    std::max(0, a.bounds_px.y - 18),
                    std::min(scr_w, a.bounds_px.x + 36),
                    std::max(18, a.bounds_px.y),
                };
                FillRect(mem_dc, &tag_rc, tag_bg);
                DrawTextW(mem_dc, tag.c_str(), -1, &tag_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
            }

            SelectObject(mem_dc, old_brush);
            SelectObject(mem_dc, old_pen);
            DeleteObject(tag_bg);
            DeleteObject(box_pen);

            for (std::size_t i = 0; i < total_px; ++i) {
                px[i] |= 0xFF000000U;
            }
        }

        ComPtr<IStream> mem_stream;
        if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) && mem_stream) {
            ComPtr<IWICBitmapEncoder> encoder;
            if (SUCCEEDED(wic_->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) && encoder &&
                SUCCEEDED(encoder->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) {
                ComPtr<IWICBitmapFrameEncode> frame;
                ComPtr<IPropertyBag2> props;
                if (SUCCEEDED(encoder->CreateNewFrame(&frame, &props)) && frame) {
                    if (props) {
                        PROPBAG2 opt{.pstrName = const_cast<LPOLESTR>(L"ImageQuality")};
                        VARIANT var{};
                        var.vt = VT_R4;
                        var.fltVal = 0.80f;
                        (void)props->Write(1, &opt, &var);
                    }
                    if (SUCCEEDED(frame->Initialize(props.Get()))) {
                        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                        (void)frame->SetSize(static_cast<UINT>(scr_w), static_cast<UINT>(scr_h));
                        (void)frame->SetPixelFormat(&fmt);
                        ComPtr<IWICBitmap> wic_bmp;
                        if (SUCCEEDED(wic_->CreateBitmapFromMemory(
                                static_cast<UINT>(scr_w),
                                static_cast<UINT>(scr_h),
                                GUID_WICPixelFormat32bppBGRA,
                                static_cast<UINT>(scr_w * 4),
                                static_cast<UINT>(total_px * 4U),
                                static_cast<BYTE*>(dib_bits),
                                &wic_bmp)) &&
                            wic_bmp) {
                            (void)frame->WriteSource(wic_bmp.Get(), nullptr);
                            if (SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) {
                                STATSTG stg{};
                                if (SUCCEEDED(mem_stream->Stat(&stg, STATFLAG_NONAME)) && stg.cbSize.QuadPart > 0) {
                                    const auto sz = static_cast<std::size_t>(stg.cbSize.QuadPart);
                                    std::vector<std::uint8_t> jpg_bytes(sz);
                                    const LARGE_INTEGER zero{};
                                    (void)mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                                    ULONG cb_read = 0;
                                    if (SUCCEEDED(mem_stream->Read(jpg_bytes.data(), static_cast<ULONG>(sz), &cb_read)) &&
                                        cb_read > 0) {
                                        jpg_bytes.resize(cb_read);
                                        out_jpeg_base64 = core::AgentSeatModel::EncodeBase64(jpg_bytes);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    SelectObject(mem_dc, old_bmp);
    DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return true;
}

core::JsonValue SeatWorkerEngine::HandleObserve(
    const core::JsonValue& req,
    FileBackedFrameRing& frame_ring) {
    const bool include_shot = req.GetBool("include_screenshot", true);
    const bool annotate_som = req.GetBool("annotate_som", false);
    const auto max_elems = static_cast<std::size_t>(std::clamp<std::int64_t>(req.GetInt("max_elements", 100), 1, 300));
    const std::string win_filter = req.GetString("window_filter");

    core::AgentObservation obs{};
    obs.backend = host_fallback_mode_ ? core::AgentBackendKind::HostWindow : core::AgentBackendKind::IsolationSession;
    obs.state = core::AgentSeatState::AgentActive;
    DWORD sess = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sess);
    obs.session_id = sess;
    obs.screen_size = {GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    obs.windows = EnumerateSeatWindows(win_filter);

    std::vector<core::RawUiaNode> raw_nodes;
    std::vector<ComPtr<IUIAutomationElement>> raw_elems;
    for (std::size_t i = 0; i < std::min<std::size_t>(obs.windows.size(), 6U); ++i) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(obs.windows[i].hwnd_id));
        CollectUiaNodesForWindow(hwnd, raw_nodes, raw_elems);
    }

    last_anchors_ = core::AgentSeatModel::PruneAndAnchorUiaTree(raw_nodes, max_elems);
    last_anchor_elements_.clear();
    last_anchor_elements_.reserve(last_anchors_.size());
    for (const auto& a : last_anchors_) {
        if (a.runtime_handle >= 1U && a.runtime_handle <= raw_elems.size()) {
            last_anchor_elements_.push_back(raw_elems[static_cast<std::size_t>(a.runtime_handle - 1U)]);
        } else {
            last_anchor_elements_.emplace_back();
        }
    }
    obs.elements = last_anchors_;

    std::string jpg_b64;
    (void)CaptureScreenAndEncode(obs.windows, last_anchors_, frame_ring, include_shot, annotate_som, jpg_b64);

    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(core::AgentSeatModel::FormatObservationReport(obs))},
        {"image_base64", core::JsonValue::MakeString(jpg_b64)},
        {"mime_type", core::JsonValue::MakeString("image/jpeg")},
    });
}

core::JsonValue SeatWorkerEngine::HandleActElement(
    const core::JsonValue& req,
    FileBackedFrameRing& frame_ring) {
    const std::int64_t id = req.GetInt("element_id", 0);
    const std::string action = req.GetString("action", "click");
    const std::string val_utf8 = req.GetString("value");

    if (id < 1 || static_cast<std::size_t>(id) > last_anchors_.size()) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(std::format("Invalid element_id #{}; run desktop_observe first.", id))},
        });
    }

    const auto idx = static_cast<std::size_t>(id - 1);
    const auto& anchor = last_anchors_[idx];
    ComPtr<IUIAutomationElement> el = last_anchor_elements_[idx];
    const int cx = anchor.bounds_px.x + anchor.bounds_px.width / 2;
    const int cy = anchor.bounds_px.y + anchor.bounds_px.height / 2;

    bool handled = false;
    if (el) {
        if (action == "focus") {
            handled = SUCCEEDED(el->SetFocus());
        } else if (action == "set_value") {
            ComPtr<IUIAutomationValuePattern> vp;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&vp))) && vp) {
                BSTR bval = SysAllocString(Utf8ToWide(val_utf8).c_str());
                if (bval != nullptr) {
                    handled = SUCCEEDED(vp->SetValue(bval));
                    SysFreeString(bval);
                }
            }
            if (!handled) {
                DispatchClientMousePoint(cx, cy, "click", 0, frame_ring);
                DispatchTextTyping(val_utf8);
                handled = true;
            }
        } else if (action == "toggle") {
            ComPtr<IUIAutomationTogglePattern> tp;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(&tp))) && tp) {
                handled = SUCCEEDED(tp->Toggle());
            }
        } else if (action == "scroll_down" || action == "scroll_up") {
            ComPtr<IUIAutomationScrollPattern> sp;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId, IID_PPV_ARGS(&sp))) && sp) {
                handled = SUCCEEDED(sp->Scroll(
                    ScrollAmount_NoAmount,
                    action == "scroll_down" ? ScrollAmount_LargeIncrement : ScrollAmount_LargeDecrement));
            }
            if (!handled) {
                DispatchClientMousePoint(cx, cy, "wheel", action == "scroll_down" ? -120 : 120, frame_ring);
                handled = true;
            }
        } else if (action == "click") {
            ComPtr<IUIAutomationInvokePattern> ip;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&ip))) && ip) {
                handled = SUCCEEDED(ip->Invoke());
            } else {
                ComPtr<IUIAutomationSelectionItemPattern> sip;
                if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(&sip))) && sip) {
                    handled = SUCCEEDED(sip->Select());
                }
            }
        }
    }

    if (!handled) {
        DispatchClientMousePoint(cx, cy, action, 0, frame_ring);
    } else {
        frame_ring.WriteActionMarker(cx, cy);
    }

    Sleep(60);
    RefreshPipFrameOnly(frame_ring);
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(std::format("Executed '{}' on [#{}] ({} \"{}\").", action, id, anchor.control_type, anchor.name_utf8))},
    });
}

HWND SeatWorkerEngine::ResolveTargetLeafWindow(int screen_x, int screen_y, HWND& out_root) const noexcept {
    out_root = nullptr;
    const POINT pt{screen_x, screen_y};
    if (!host_fallback_mode_) {
        HWND hit = WindowFromPoint(pt);
        if (hit == nullptr) {
            return nullptr;
        }
        HWND root = GetAncestor(hit, GA_ROOT);
        out_root = root != nullptr ? root : hit;
        return DeepestChildAtScreenPoint(hit, pt);
    }

    // In host fallback mode, hit-test strictly against seat-owned windows!
    const auto wins = EnumerateSeatWindows({});
    for (const auto& w : wins) {
        if (screen_x >= w.bounds_px.x && screen_x < w.bounds_px.x + w.bounds_px.width &&
            screen_y >= w.bounds_px.y && screen_y < w.bounds_px.y + w.bounds_px.height) {
            HWND root = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
            out_root = root;
            return DeepestChildAtScreenPoint(root, pt);
        }
    }
    return nullptr;
}

HWND SeatWorkerEngine::FindActiveSeatRootWindow() const noexcept {
    if (!host_fallback_mode_) {
        HWND fg = GetForegroundWindow();
        if (fg != nullptr && IsWindow(fg)) return fg;
    }
    if (last_seat_root_hwnd_ != nullptr && IsWindow(last_seat_root_hwnd_)) {
        return last_seat_root_hwnd_;
    }
    const auto wins = EnumerateSeatWindows({});
    if (!wins.empty()) {
        return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(wins.front().hwnd_id));
    }
    return nullptr;
}

void SeatWorkerEngine::DispatchClientMousePoint(
    int screen_x,
    int screen_y,
    std::string_view mouse_op,
    int wheel_delta,
    FileBackedFrameRing& frame_ring) noexcept {
    frame_ring.WriteActionMarker(screen_x, screen_y);

    HWND root = nullptr;
    HWND leaf = ResolveTargetLeafWindow(screen_x, screen_y, root);
    if (!host_fallback_mode_) {
        if (root != nullptr) {
            const DWORD fg_tid = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
            const DWORD cur_tid = GetCurrentThreadId();
            if (fg_tid != 0 && fg_tid != cur_tid) {
                AttachThreadInput(cur_tid, fg_tid, TRUE);
                SetForegroundWindow(root);
                AttachThreadInput(cur_tid, fg_tid, FALSE);
            } else {
                SetForegroundWindow(root);
            }
            last_seat_root_hwnd_ = root;
        }

        const int scr_w = std::max(2, GetSystemMetrics(SM_CXSCREEN));
        const int scr_h = std::max(2, GetSystemMetrics(SM_CYSCREEN));
        if (screen_x >= 0 && screen_x < scr_w && screen_y >= 0 && screen_y < scr_h) {
            const LONG abs_x = static_cast<LONG>((static_cast<std::int64_t>(screen_x) * 65535LL) / (scr_w - 1));
            const LONG abs_y = static_cast<LONG>((static_cast<std::int64_t>(screen_y) * 65535LL) / (scr_h - 1));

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
            if (mouse_op == "move") {
                return;
            }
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

        // Keep hardware input timer awake even if coordinates fall in oversized off-desktop client region
        INPUT wake_in{};
        wake_in.type = INPUT_MOUSE;
        wake_in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &wake_in, sizeof(INPUT));
    }

    if (leaf == nullptr) {
        return;
    }
    last_seat_root_hwnd_ = root;

    POINT client_pt{screen_x, screen_y};
    ScreenToClient(leaf, &client_pt);
    const LPARAM lp = MAKELPARAM(client_pt.x, client_pt.y);

    PostMessageW(leaf, WM_MOUSEMOVE, 0, lp);
    if (mouse_op == "move") {
        return;
    }
    if (mouse_op == "wheel") {
        const LPARAM screen_lp = MAKELPARAM(screen_x, screen_y);
        PostMessageW(leaf, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<short>(wheel_delta)), screen_lp);
        return;
    }
    if (mouse_op == "right_click") {
        PostMessageW(leaf, WM_RBUTTONDOWN, MK_RBUTTON, lp);
        Sleep(18);
        PostMessageW(leaf, WM_RBUTTONUP, 0, lp);
        return;
    }

    // Standard click or double_click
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

void SeatWorkerEngine::DispatchClientDrag(
    int start_x,
    int start_y,
    int end_x,
    int end_y,
    FileBackedFrameRing& frame_ring) noexcept {
    HWND root = nullptr;
    HWND leaf = ResolveTargetLeafWindow(start_x, start_y, root);
    if (!host_fallback_mode_) {
        if (root != nullptr) SetForegroundWindow(root);
        const int scr_w = std::max(2, GetSystemMetrics(SM_CXSCREEN));
        const int scr_h = std::max(2, GetSystemMetrics(SM_CYSCREEN));
        if (start_x >= 0 && start_x < scr_w && start_y >= 0 && start_y < scr_h &&
            end_x >= 0 && end_x < scr_w && end_y >= 0 && end_y < scr_h) {
            auto send_abs = [&](int x, int y, DWORD flags) {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dx = static_cast<LONG>((static_cast<std::int64_t>(x) * 65535LL) / (scr_w - 1));
                in.mi.dy = static_cast<LONG>((static_cast<std::int64_t>(y) * 65535LL) / (scr_h - 1));
                in.mi.dwFlags = flags | MOUSEEVENTF_ABSOLUTE;
                SendInput(1, &in, sizeof(INPUT));
            };
            send_abs(start_x, start_y, MOUSEEVENTF_MOVE);
            send_abs(start_x, start_y, MOUSEEVENTF_LEFTDOWN);
            constexpr int kSteps = 8;
            for (int i = 1; i <= kSteps; ++i) {
                const int ix = start_x + ((end_x - start_x) * i) / kSteps;
                const int iy = start_y + ((end_y - start_y) * i) / kSteps;
                send_abs(ix, iy, MOUSEEVENTF_MOVE);
                Sleep(12);
            }
            send_abs(end_x, end_y, MOUSEEVENTF_LEFTUP);
            frame_ring.WriteActionMarker(end_x, end_y);
            return;
        }
    }

    if (leaf == nullptr) return;
    POINT p0{start_x, start_y};
    ScreenToClient(leaf, &p0);
    PostMessageW(leaf, WM_MOUSEMOVE, 0, MAKELPARAM(p0.x, p0.y));
    PostMessageW(leaf, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(p0.x, p0.y));

    constexpr int kSteps = 8;
    for (int i = 1; i <= kSteps; ++i) {
        const int ix = start_x + ((end_x - start_x) * i) / kSteps;
        const int iy = start_y + ((end_y - start_y) * i) / kSteps;
        POINT pi{ix, iy};
        ScreenToClient(leaf, &pi);
        PostMessageW(leaf, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(pi.x, pi.y));
        Sleep(12);
    }

    POINT p1{end_x, end_y};
    ScreenToClient(leaf, &p1);
    PostMessageW(leaf, WM_LBUTTONUP, 0, MAKELPARAM(p1.x, p1.y));
    frame_ring.WriteActionMarker(end_x, end_y);
}

void SeatWorkerEngine::DispatchTextTyping(std::string_view text_utf8) noexcept {
    const std::wstring wtext = Utf8ToWide(text_utf8);
    if (wtext.empty()) return;

    HWND root = FindActiveSeatRootWindow();
    if (!host_fallback_mode_) {
        bool is_console_wnd = false;
        if (root != nullptr) {
            const DWORD fg_tid = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
            const DWORD cur_tid = GetCurrentThreadId();
            if (fg_tid != 0 && fg_tid != cur_tid) {
                AttachThreadInput(cur_tid, fg_tid, TRUE);
                SetForegroundWindow(root);
                AttachThreadInput(cur_tid, fg_tid, FALSE);
            } else {
                SetForegroundWindow(root);
            }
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

void SeatWorkerEngine::DispatchKeyChord(std::string_view chord_utf8) noexcept {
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

    HWND root = FindActiveSeatRootWindow();
    if (!host_fallback_mode_) {
        if (root != nullptr) SetForegroundWindow(root);
        std::vector<INPUT> seq;
        seq.reserve(vks.size() * 2U);
        for (WORD vk : vks) {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wVk = vk;
            seq.push_back(down);
        }
        for (auto it = vks.rbegin(); it != vks.rend(); ++it) {
            INPUT up{};
            up.type = INPUT_KEYBOARD;
            up.ki.wVk = *it;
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

core::JsonValue SeatWorkerEngine::HandleInput(
    const core::JsonValue& req,
    FileBackedFrameRing& frame_ring) {
    const std::string action = req.GetString("action", "click");
    int x = static_cast<int>(req.GetInt("x", 0));
    int y = static_cast<int>(req.GetInt("y", 0));

    // Map full-bleed PiP client coordinates into Chromium's actual RootWebArea screen rect when active
    const bool from_pip = req.GetBool("from_human_pip", false);
    if (from_pip &&
        active_cdp_doc_rect_.right > active_cdp_doc_rect_.left &&
        active_cdp_doc_rect_.bottom > active_cdp_doc_rect_.top) {
        const int scr_w = std::max(1, GetSystemMetrics(SM_CXSCREEN));
        const int scr_h = std::max(1, GetSystemMetrics(SM_CYSCREEN));
        const double ux = static_cast<double>(x) / static_cast<double>(scr_w);
        const double uy = static_cast<double>(y) / static_cast<double>(scr_h);
        x = active_cdp_doc_rect_.left +
            static_cast<int>(std::round(ux * (active_cdp_doc_rect_.right - active_cdp_doc_rect_.left)));
        y = active_cdp_doc_rect_.top +
            static_cast<int>(std::round(uy * (active_cdp_doc_rect_.bottom - active_cdp_doc_rect_.top)));
    }

    if (action == "click" || action == "double_click" || action == "right_click" || action == "move") {
        DispatchClientMousePoint(x, y, action, 0, frame_ring);
    } else if (action == "wheel") {
        const int dy = static_cast<int>(req.GetInt("delta_y", -120));
        DispatchClientMousePoint(x, y, "wheel", dy, frame_ring);
    } else if (action == "drag") {
        const int ex = static_cast<int>(req.GetInt("end_x", x));
        const int ey = static_cast<int>(req.GetInt("end_y", y));
        DispatchClientDrag(x, y, ex, ey, frame_ring);
    } else if (action == "type") {
        DispatchTextTyping(req.GetString("text"));
    } else if (action == "key_chord") {
        DispatchKeyChord(req.GetString("keys"));
    } else {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Unknown input action: " + action)},
        });
    }

    Sleep(35);
    RefreshPipFrameOnly(frame_ring);
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(std::format("Executed input '{}'.", action))},
    });
}

} // namespace peek::platform
