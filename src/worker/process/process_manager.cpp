#include "worker/process/process_manager.hpp"

#include "core/text_codec.hpp"
#include "win32/utf8.hpp"

#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <unordered_map>

namespace isodesk::worker {

namespace {

struct FindCloseDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            FindClose(h);
        }
    }
};
using UniqueFindHandle = std::unique_ptr<void, FindCloseDeleter>;

struct AppIsolationRule {
    std::string_view stem;
    std::string_view profile_subdir;
    std::string_view extra_flags;
};

constexpr std::string_view kChromiumHeadlessFlags =
    "--no-first-run --no-default-browser-check --disable-fre --no-service-autorun "
    "--password-store=basic --no-sandbox --test-type --force-renderer-accessibility "
    "--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion "
    "--disable-backgrounding-occluded-windows --disable-renderer-backgrounding --start-maximized";

constexpr std::string_view kVscodeHeadlessFlags =
    "--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion";

constexpr AppIsolationRule kAppIsolationRules[] = {
    {"chrome", "browser_profile", kChromiumHeadlessFlags},
    {"msedge", "browser_profile", kChromiumHeadlessFlags},
    {"brave", "browser_profile", kChromiumHeadlessFlags},
    {"chromium", "browser_profile", kChromiumHeadlessFlags},
    {"code", "vscode_profile", kVscodeHeadlessFlags},
};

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

    std::wstring cand = win32::Utf8ToWide(exe_utf8);
    const std::string low = core::AsciiLower(exe_utf8);
    if (!low.ends_with(".exe") && !low.ends_with(".cmd") && !low.ends_with(".bat")) {
        cand += L".exe";
    }

    wchar_t found_buf[MAX_PATH * 2]{};
    const DWORD sp_len = SearchPathW(
        nullptr, cand.c_str(), nullptr, static_cast<DWORD>(std::size(found_buf)), found_buf, nullptr);
    if (sp_len > 0 && sp_len < std::size(found_buf)) {
        return win32::WideToUtf8(found_buf);
    }

    const std::wstring subkey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + cand;
    wchar_t reg_buf[MAX_PATH * 2]{};
    DWORD cb = sizeof(reg_buf);
    std::error_code ec;
    if ((RegGetValueW(HKEY_LOCAL_MACHINE, subkey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, reg_buf, &cb) == ERROR_SUCCESS ||
         (cb = sizeof(reg_buf),
          RegGetValueW(HKEY_CURRENT_USER, subkey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, reg_buf, &cb) == ERROR_SUCCESS)) &&
        reg_buf[0] != L'\0' && std::filesystem::exists(reg_buf, ec)) {
        return win32::WideToUtf8(reg_buf);
    }

    const std::string lc_low = core::AsciiLower(win32::WideToUtf8(cand));
    if (lc_low == "msedge.exe") {
        static constexpr const wchar_t* kEdgePaths[] = {
            L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
            L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
        };
        for (const wchar_t* p : kEdgePaths) {
            if (std::filesystem::exists(p, ec)) return win32::WideToUtf8(p);
        }
    } else if (lc_low == "chrome.exe") {
        static constexpr const wchar_t* kChromePaths[] = {
            L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
            L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
        };
        for (const wchar_t* p : kChromePaths) {
            if (std::filesystem::exists(p, ec)) return win32::WideToUtf8(p);
        }
    }
    return exe_utf8;
}

bool ValidateAccessibleWorkingDir(std::string_view cwd_utf8, std::wstring& out_cwd_w, std::string& out_err) {
    out_cwd_w.clear();
    if (cwd_utf8.empty()) {
        return true;
    }
    out_cwd_w = win32::Utf8ToWide(cwd_utf8);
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
    UniqueFindHandle hfind(FindFirstFileW(probe.c_str(), &fd));
    if (!hfind) {
        if (GetLastError() == ERROR_ACCESS_DENIED) {
            out_err = std::format(
                "Directory listing denied on '{}' inside isolated seat. Pass it in desktop_seat_ensure(mount_paths=[...]) first.",
                cwd_utf8);
            return false;
        }
    }
    return true;
}

} // namespace

void ProcessManager::Initialize(
    std::string_view profile_dir_utf8,
    std::string_view gl_frame_path_utf8,
    bool host_fallback_mode) noexcept {
    profile_dir_utf8_.assign(profile_dir_utf8);
    host_fallback_mode_ = host_fallback_mode;

    if (!profile_dir_utf8_.empty() && !gl_frame_path_utf8.empty()) {
        std::error_code ec;
        const std::filesystem::path prof_path(win32::Utf8ToWide(profile_dir_utf8_));
        const std::filesystem::path tap_jar = prof_path.parent_path() / L"isodesk-lwjgl-tap.jar";
        if (std::filesystem::exists(tap_jar, ec)) {
            std::wstring jar_fwd = tap_jar.wstring();
            std::replace(jar_fwd.begin(), jar_fwd.end(), L'\\', L'/');
            std::wstring gl_fwd = win32::Utf8ToWide(gl_frame_path_utf8);
            std::replace(gl_fwd.begin(), gl_fwd.end(), L'\\', L'/');
            const std::wstring java_opt = L"-javaagent:\"" + jar_fwd + L"=" + gl_fwd + L"\"";
            SetEnvironmentVariableW(L"JDK_JAVA_OPTIONS", java_opt.c_str());
        }
    }

    if (!host_fallback_mode_) {
        // Force Electron / SDL child apps to render GDI-compatible surfaces and accept focusless clicks.
        SetEnvironmentVariableW(
            L"ELECTRON_EXTRA_LAUNCH_ARGS",
            L"--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion");
        SetEnvironmentVariableW(L"SDL_MOUSE_FOCUS_CLICKTHROUGH", L"1");
    }

    win32::UniqueHandle hjob(CreateJobObjectW(nullptr, nullptr));
    if (hjob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        (void)SetInformationJobObject(hjob.get(), JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        job_handle_ = std::move(hjob);
    }
}

std::string ProcessManager::BuildIsolatedAppArgs(
    std::string_view executable_utf8,
    std::string_view raw_args_utf8,
    std::string_view profile_root_utf8,
    bool isolate_profile) {
    if (!isolate_profile || profile_root_utf8.empty()) {
        return std::string(raw_args_utf8);
    }

    std::string_view filename = executable_utf8;
    if (const auto slash = filename.find_last_of("\\/"); slash != std::string_view::npos) {
        filename = filename.substr(slash + 1U);
    }
    std::string stem = core::AsciiLower(filename);
    if (stem.ends_with(".exe")) {
        stem.resize(stem.size() - 4U);
    }

    const std::string lower_args = core::AsciiLower(raw_args_utf8);
    const bool has_custom_udd = (lower_args.find("--user-data-dir") != std::string::npos);
    const bool has_custom_rdp = (lower_args.find("--remote-debugging-port") != std::string::npos);

    std::string root_clean(profile_root_utf8);
    while (!root_clean.empty() && (root_clean.back() == '\\' || root_clean.back() == '/')) {
        root_clean.pop_back();
    }

    for (const auto& rule : kAppIsolationRules) {
        if (stem == rule.stem) {
            std::string out;
            if (!has_custom_udd) {
                out += std::format("--user-data-dir=\"{}\\{}\" ", root_clean, rule.profile_subdir);
            }
            if (!has_custom_rdp) {
                out += "--remote-debugging-port=0 ";
            }
            out.append(rule.extra_flags);
            if (!raw_args_utf8.empty()) {
                out.push_back(' ');
                out.append(raw_args_utf8);
            }
            return out;
        }
    }

    return std::string(raw_args_utf8);
}

core::JsonValue ProcessManager::LaunchApp(
    const core::JsonValue& req,
    const WindowEnumCallback& enum_windows,
    const WindowAlignCallback& align_window) {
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

    const std::string lower_in = core::AsciiLower(exe_utf8);
    if (lower_in.starts_with("http://") || lower_in.starts_with("https://")) {
        raw_args = raw_args.empty() ? exe_utf8 : (exe_utf8 + " " + raw_args);
        exe_utf8 = "msedge.exe";
    }

    exe_utf8 = ResolveExecutablePathUtf8(exe_utf8);

    std::unordered_set<std::uint64_t> pre_hwnds;
    if (enum_windows) {
        for (const auto& w : enum_windows()) {
            pre_hwnds.insert(w.hwnd_id);
        }
    }

    const std::string final_args = BuildIsolatedAppArgs(exe_utf8, raw_args, profile_dir_utf8_, isolate_prof);
    const std::wstring wexe = win32::Utf8ToWide(exe_utf8);
    std::wstring cmd_w = std::format(L"\"{}\"", wexe);
    if (!final_args.empty()) {
        cmd_w += L" ";
        cmd_w += win32::Utf8ToWide(final_args);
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
        const std::wstring wargs = win32::Utf8ToWide(final_args);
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

    win32::UniqueHandle proc_h(pi.hProcess);
    win32::UniqueHandle thread_h(pi.hThread);

    bool exited_early = false;
    DWORD early_exit_code = 0;
    if (proc_h) {
        new_pid = GetProcessId(proc_h.get());
        if (new_pid != 0) {
            tracked_pids_.insert(new_pid);
        }
        if (job_handle_) {
            (void)AssignProcessToJobObject(job_handle_.get(), proc_h.get());
        }
        (void)WaitForInputIdle(proc_h.get(), 450);
        if (WaitForSingleObject(proc_h.get(), 250) == WAIT_OBJECT_0) {
            exited_early = true;
            (void)GetExitCodeProcess(proc_h.get(), &early_exit_code);
        }
    }

    HWND found_new_hwnd = nullptr;
    if (!exited_early && enum_windows) {
        for (int attempt = 0; attempt < 55 && found_new_hwnd == nullptr; ++attempt) {
            Sleep(50);
            for (const auto& w : enum_windows()) {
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
            if (align_window) {
                align_window(found_new_hwnd);
            }
            SetForegroundWindow(found_new_hwnd);
            last_launched_hwnd_ = found_new_hwnd;
            Sleep(100);
        }
    }

    wchar_t def_cwd_buf[MAX_PATH * 2]{};
    GetCurrentDirectoryW(static_cast<DWORD>(std::size(def_cwd_buf)), def_cwd_buf);
    const std::string eff_cwd = cwd_w.empty() ? win32::WideToUtf8(def_cwd_buf) : win32::WideToUtf8(cwd_w);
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
        win32::WideToUtf8(cmd_w),
        eff_cwd,
        is_console ? "true" : "false",
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(found_new_hwnd)));

    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(report)},
    });
}

core::JsonValue ProcessManager::RunCommand(const core::JsonValue& req) {
    const std::string command_utf8 = req.GetString("command");
    if (command_utf8.empty()) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Missing required 'command' parameter.")},
        });
    }
    const std::string shell_mode = core::AsciiLower(req.GetString("shell", "powershell"));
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
        cmd_w = win32::Utf8ToWide(command_utf8);
    } else if (shell_mode == "cmd") {
        const std::string cmd_exe = ResolveExecutablePathUtf8("cmd.exe");
        cmd_w = std::format(L"\"{}\" /d /s /c \"{}\"", win32::Utf8ToWide(cmd_exe), win32::Utf8ToWide(command_utf8));
    } else {
        const std::string ps_exe = ResolveExecutablePathUtf8("powershell.exe");
        const std::wstring wrapped_ps =
            L"$ProgressPreference = 'SilentlyContinue'; [Console]::OutputEncoding = [System.Text.Encoding]::UTF8; " +
            win32::Utf8ToWide(command_utf8);
        std::vector<std::uint8_t> utf16le_bytes(wrapped_ps.size() * sizeof(wchar_t));
        if (!utf16le_bytes.empty()) {
            std::memcpy(utf16le_bytes.data(), wrapped_ps.data(), utf16le_bytes.size());
        }
        const std::string b64 = core::EncodeBase64(utf16le_bytes);
        cmd_w = std::format(
            L"\"{}\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand {}",
            win32::Utf8ToWide(ps_exe),
            win32::Utf8ToWide(b64));
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE raw_out_r = nullptr;
    HANDLE raw_out_w = nullptr;
    HANDLE raw_err_r = nullptr;
    HANDLE raw_err_w = nullptr;
    const bool p1 = CreatePipe(&raw_out_r, &raw_out_w, &sa, 0) != FALSE;
    win32::UniqueHandle out_r(raw_out_r);
    win32::UniqueHandle out_w(raw_out_w);
    const bool p2 = p1 && (CreatePipe(&raw_err_r, &raw_err_w, &sa, 0) != FALSE);
    win32::UniqueHandle err_r(raw_err_r);
    win32::UniqueHandle err_w(raw_err_w);
    if (!p1 || !p2) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Failed to create stdout/stderr capture pipes.")},
        });
    }
    SetHandleInformation(out_r.get(), HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r.get(), HANDLE_FLAG_INHERIT, 0);

    win32::UniqueHandle nul_in(CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_EXISTING,
        0,
        nullptr));

    STARTUPINFOW si{.cb = sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul_in ? nul_in.get() : nullptr;
    si.hStdOutput = out_w.get();
    si.hStdError = err_w.get();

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
    nul_in.reset();
    out_w.reset();
    err_w.reset();

    if (!ok) {
        const DWORD err = GetLastError();
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(std::format("CreateProcessW failed (Win32 error {}).", err))},
        });
    }

    win32::UniqueHandle proc_h(pi.hProcess);
    win32::UniqueHandle thread_h(pi.hThread);
    if (job_handle_) {
        (void)AssignProcessToJobObject(job_handle_.get(), proc_h.get());
    }

    auto drain_pipe = [](win32::UniqueHandle h, std::string& dst) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(h.get(), buf, sizeof(buf), &n, nullptr) && n > 0) {
            if (dst.size() < 65536U) {
                dst.append(buf, std::min<std::size_t>(n, 65536U - dst.size()));
            }
        }
    };

    std::string stdout_utf8;
    std::string stderr_utf8;
    std::thread t_out(drain_pipe, std::move(out_r), std::ref(stdout_utf8));
    std::thread t_err(drain_pipe, std::move(err_r), std::ref(stderr_utf8));

    const DWORD wait_rc = WaitForSingleObject(proc_h.get(), timeout_ms);
    bool timed_out = false;
    if (wait_rc == WAIT_TIMEOUT) {
        timed_out = true;
        TerminateProcess(proc_h.get(), 124U);
    }

    DWORD exit_code = 0;
    (void)GetExitCodeProcess(proc_h.get(), &exit_code);
    thread_h.reset();
    proc_h.reset();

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

core::JsonValue ProcessManager::ManageProcess(
    const core::JsonValue& req,
    std::span<const core::AgentWindowSummary> current_windows) {
    const std::string action = core::AsciiLower(req.GetString("action", "list"));
    const auto target_pid = static_cast<DWORD>(std::max<std::int64_t>(0, req.GetInt("pid", 0)));
    const std::string name_filter = core::AsciiLower(req.GetString("process_name"));

    DWORD my_sess = 0;
    const DWORD my_pid = GetCurrentProcessId();
    ProcessIdToSessionId(my_pid, &my_sess);

    win32::UniqueHandle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap) {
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
    if (Process32FirstW(snap.get(), &pe)) {
        do {
            DWORD psess = 0;
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == my_pid) continue;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &psess) || psess != my_sess) continue;
            if (host_fallback_mode_ && !tracked_pids_.contains(pe.th32ProcessID)) continue;

            const std::string pname = win32::WideToUtf8(pe.szExeFile);
            const std::string plow = core::AsciiLower(pname);
            if (plow == "csrss.exe" || plow == "winlogon.exe" || plow == "dwm.exe" ||
                plow == "fontdrvhost.exe" || plow == "sihost.exe" || plow == "svchost.exe" ||
                plow == "taskhostw.exe" || plow == "ctfmon.exe" || plow == "rdpclip.exe") {
                continue;
            }
            session_procs.push_back({pe.th32ProcessID, pe.th32ParentProcessID, pname});
        } while (Process32NextW(snap.get(), &pe));
    }
    snap.reset();

    if (action == "list") {
        std::unordered_map<DWORD, std::string> win_titles;
        for (const auto& w : current_windows) {
            if (!w.title_utf8.empty() && !win_titles.contains(w.pid)) {
                win_titles.emplace(w.pid, w.title_utf8);
            }
        }

        std::string out = std::format("Session {} active user processes:\n", my_sess);
        int shown = 0;
        for (const auto& p : session_procs) {
            if (!name_filter.empty() && core::AsciiLower(p.name).find(name_filter) == std::string::npos) {
                continue;
            }
            std::size_t rss_mib = 0;
            if (win32::UniqueHandle hp(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, p.pid)); hp) {
                PROCESS_MEMORY_COUNTERS pmc{.cb = sizeof(pmc)};
                if (GetProcessMemoryInfo(hp.get(), &pmc, sizeof(pmc))) {
                    rss_mib = pmc.WorkingSetSize / (1024U * 1024U);
                }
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
                (!name_filter.empty() && core::AsciiLower(p.name) == name_filter)) {
                to_stop.insert(p.pid);
            }
        }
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
            if (win32::UniqueHandle hp(OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)); hp) {
                if (TerminateProcess(hp.get(), 1U)) {
                    (void)WaitForSingleObject(hp.get(), 400);
                    ++stopped_count;
                }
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

} // namespace isodesk::worker
