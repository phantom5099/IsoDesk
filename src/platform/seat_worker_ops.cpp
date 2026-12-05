#include "platform/seat_worker_ops.hpp"

#include "core/mcp_protocol.hpp"
#include "platform/encoding.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <winhttp.h>

#pragma warning(push, 3)
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#pragma warning(pop)

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>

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
        DWORD sess_id = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &sess_id);
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(true)},
            {"session_id", core::JsonValue::MakeInt(static_cast<std::int64_t>(sess_id))},
        });
    }
    if (op == "refresh_frame") {
        RefreshPipFrameOnly(frame_ring);
        return core::JsonValue::MakeObject({{"ok", core::JsonValue::MakeBool(true)}});
    }
    if (op == "launch_app") {
        return HandleLaunchApp(req, frame_ring);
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

    const std::string lower_in = AsciiLower(exe_utf8);
    if (lower_in.starts_with("http://") || lower_in.starts_with("https://")) {
        raw_args = raw_args.empty() ? exe_utf8 : (exe_utf8 + " " + raw_args);
        exe_utf8 = "msedge.exe";
    }

    // Resolve bare executable names via Windows App Paths registry & standard browser locations
    if (exe_utf8.find('\\') == std::string::npos && exe_utf8.find('/') == std::string::npos) {
        std::wstring cand = Utf8ToWide(exe_utf8);
        if (!AsciiLower(exe_utf8).ends_with(".exe")) {
            cand += L".exe";
        }
        const std::wstring subkey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + cand;
        wchar_t reg_buf[MAX_PATH * 2]{};
        DWORD cb = sizeof(reg_buf);
        std::error_code ec;
        if ((RegGetValueW(HKEY_LOCAL_MACHINE, subkey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, reg_buf, &cb) == ERROR_SUCCESS ||
             (cb = sizeof(reg_buf), RegGetValueW(HKEY_CURRENT_USER, subkey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, reg_buf, &cb) == ERROR_SUCCESS)) &&
            reg_buf[0] != L'\0' && std::filesystem::exists(reg_buf, ec)) {
            exe_utf8 = WideToUtf8(reg_buf);
        } else {
            const std::string lc = WideToUtf8(cand);
            const std::string lc_low = AsciiLower(lc);
            if (lc_low == "msedge.exe") {
                static constexpr const wchar_t* kEdgePaths[] = {
                    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                    L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
                };
                for (const wchar_t* p : kEdgePaths) {
                    if (std::filesystem::exists(p, ec)) {
                        exe_utf8 = WideToUtf8(p);
                        break;
                    }
                }
            } else if (lc_low == "chrome.exe") {
                static constexpr const wchar_t* kChromePaths[] = {
                    L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
                    L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
                };
                for (const wchar_t* p : kChromePaths) {
                    if (std::filesystem::exists(p, ec)) {
                        exe_utf8 = WideToUtf8(p);
                        break;
                    }
                }
            }
        }
    }

    std::unordered_set<std::uint64_t> pre_hwnds;
    for (const auto& w : EnumerateSeatWindows({})) {
        pre_hwnds.insert(w.hwnd_id);
    }

    const std::string final_args = core::AgentSeatModel::BuildIsolatedAppArgs(
        exe_utf8,
        raw_args,
        profile_dir_utf8_,
        isolate_prof);

    std::wstring cmd_w = std::format(L"\"{}\"", Utf8ToWide(exe_utf8));
    if (!final_args.empty()) {
        cmd_w += L" ";
        cmd_w += Utf8ToWide(final_args);
    }
    std::vector<wchar_t> cmd_mut(cmd_w.begin(), cmd_w.end());
    cmd_mut.push_back(L'\0');

    const std::wstring cwd_w = cwd_utf8.empty() ? std::wstring{} : Utf8ToWide(cwd_utf8);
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
        0,
        nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(),
        &si,
        &pi);

    DWORD new_pid = 0;
    if (!launched) {
        // Fallback to ShellExecuteExW for AppExecutionAliases / UWP / PATH shims (e.g. calc.exe, wt.exe)
        const std::wstring wexe = Utf8ToWide(exe_utf8);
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

    if (pi.hProcess != nullptr) {
        new_pid = GetProcessId(pi.hProcess);
        if (new_pid != 0) {
            tracked_pids_.insert(new_pid);
        }
        if (job_handle_) {
            (void)AssignProcessToJobObject(job_handle_.get(), pi.hProcess);
        }
        (void)WaitForInputIdle(pi.hProcess, 450);
        CloseHandle(pi.hProcess);
    }
    if (pi.hThread != nullptr) {
        CloseHandle(pi.hThread);
    }

    // Wait up to 3500ms for the newly launched GUI window to materialize and bring it to front in isolated seat
    HWND found_new_hwnd = nullptr;
    for (int attempt = 0; attempt < 70 && found_new_hwnd == nullptr; ++attempt) {
        Sleep(50);
        const auto cur_wins = EnumerateSeatWindows({});
        for (const auto& w : cur_wins) {
            if ((new_pid != 0 && w.pid == new_pid) ||
                (!host_fallback_mode_ && !pre_hwnds.contains(w.hwnd_id))) {
                found_new_hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
                break;
            }
        }
    }
    if (found_new_hwnd != nullptr && !host_fallback_mode_) {
        SetForegroundWindow(found_new_hwnd);
        Sleep(120);
    }
    RefreshPipFrameOnly(frame_ring);

    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(std::format("Launched '{}' (pid={}).", exe_utf8, new_pid))},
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
    ScopedWinHttp(const ScopedWinHttp&) = delete;
    ScopedWinHttp& operator=(const ScopedWinHttp&) = delete;
    explicit operator bool() const noexcept { return h != nullptr; }
};

bool TryCaptureChromiumCdpIntoScreen(
    HWND browser_hwnd,
    IWICImagingFactory* wic,
    std::string_view profile_dir_utf8,
    std::uint32_t* dst_screen_bgra,
    int scr_w,
    int scr_h,
    RECT& out_doc_rect) noexcept {
    if (wic == nullptr || dst_screen_bgra == nullptr || profile_dir_utf8.empty()) {
        return false;
    }
    try {
        const std::filesystem::path port_file =
            std::filesystem::path(Utf8ToWide(profile_dir_utf8)) / L"browser_profile" / L"DevToolsActivePort";
        std::error_code ec;
        if (!std::filesystem::exists(port_file, ec)) {
            return false;
        }

        int port = 0;
        {
            std::ifstream in(port_file, std::ios::in);
            std::string port_line;
            if (!std::getline(in, port_line)) {
                return false;
            }
            port = std::atoi(port_line.c_str());
        }
        if (port <= 0 || port > 65535) {
            return false;
        }

        ScopedWinHttp session(WinHttpOpen(
            L"PeekDeckWorker/1.0",
            WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
        if (!session) return false;
        WinHttpSetTimeouts(session.h, 150, 150, 500, 1200);

        ScopedWinHttp conn(WinHttpConnect(session.h, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
        if (!conn) return false;

        // 1. Query /json/list to locate the active page target & URL
        std::string list_json;
        {
            ScopedWinHttp req(WinHttpOpenRequest(
                conn.h, L"GET", L"/json/list", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
            if (!req) return false;
            if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(req.h, nullptr)) {
                return false;
            }
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) break;
                const std::size_t old_sz = list_json.size();
                list_json.resize(old_sz + avail);
                DWORD read_n = 0;
                if (!WinHttpReadData(req.h, list_json.data() + old_sz, avail, &read_n) || read_n == 0) {
                    list_json.resize(old_sz);
                    break;
                }
                list_json.resize(old_sz + read_n);
            }
        }

        const auto list_doc = core::McpProtocol::ParseJson(list_json);
        if (!list_doc || !list_doc->IsArray()) {
            return false;
        }

        std::string ws_url;
        for (const auto& entry : list_doc->arr_val) {
            if (entry.GetString("type") == "page") {
                const std::string u = entry.GetString("url");
                const std::string wsu = entry.GetString("webSocketDebuggerUrl");
                if (!wsu.empty() && !u.starts_with("devtools://")) {
                    ws_url = wsu;
                    break;
                }
            }
        }
        if (ws_url.empty()) {
            return false;
        }

        // Extract path component from ws://127.0.0.1:<port>/devtools/page/<id>
        std::string ws_path = "/devtools/page";
        if (const auto slash_pos = ws_url.find("/devtools/"); slash_pos != std::string::npos) {
            ws_path = ws_url.substr(slash_pos);
        }
        const std::wstring w_ws_path = Utf8ToWide(ws_path);

        // 2. Upgrade to WebSocket & call Page.captureScreenshot
        ScopedWinHttp up_req(WinHttpOpenRequest(
            conn.h, L"GET", w_ws_path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
        if (!up_req) return false;
        if (!WinHttpSetOption(up_req.h, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
            return false;
        }
        if (!WinHttpSendRequest(up_req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(up_req.h, nullptr)) {
            return false;
        }

        ScopedWinHttp ws(WinHttpWebSocketCompleteUpgrade(up_req.h, 0));
        if (!ws) return false;
        up_req.Close();

        static constexpr const char kCaptureCmd[] =
            R"({"id":1,"method":"Page.captureScreenshot","params":{"format":"jpeg","quality":82}})";
        if (WinHttpWebSocketSend(
                ws.h,
                WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                const_cast<char*>(kCaptureCmd),
                static_cast<DWORD>(sizeof(kCaptureCmd) - 1U)) != NO_ERROR) {
            return false;
        }

        std::string ws_reply;
        ws_reply.reserve(128 * 1024);
        std::vector<char> chunk(64 * 1024);
        for (int iter = 0; iter < 128; ++iter) {
            DWORD got = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE btype = WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
            if (WinHttpWebSocketReceive(ws.h, chunk.data(), static_cast<DWORD>(chunk.size()), &got, &btype) != NO_ERROR) {
                return false;
            }
            if (got > 0) {
                ws_reply.append(chunk.data(), got);
            }
            if (btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                break;
            }
            if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                break;
            }
        }
        (void)WinHttpWebSocketClose(ws.h, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);

        const auto ws_doc = core::McpProtocol::ParseJson(ws_reply);
        if (!ws_doc || !ws_doc->IsObject()) {
            return false;
        }
        const core::JsonValue* res_obj = ws_doc->Find("result");
        if (res_obj == nullptr) {
            return false;
        }
        const std::string data_b64 = res_obj->GetString("data");
        if (data_b64.empty()) {
            return false;
        }
        const std::vector<std::uint8_t> jpg_bytes = core::AgentSeatModel::DecodeBase64(data_b64);
        if (jpg_bytes.size() < 64U) {
            return false;
        }

        // 3. Locate actual Blink render widget screen bounds for exact human input mapping,
        // and render the webpage 100% full-bleed edge-to-edge across (0, 0, scr_w, scr_h) with ZERO black bars!
        RECT doc_rc{0, 79, scr_w, scr_h};
        if (browser_hwnd != nullptr && IsWindow(browser_hwnd)) {
            HWND rwh = FindWindowExW(browser_hwnd, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr);
            RECT rrc{};
            if (rwh != nullptr && GetWindowRect(rwh, &rrc) &&
                (rrc.right - rrc.left) > 64 && (rrc.bottom - rrc.top) > 64) {
                doc_rc = rrc;
            } else if (GetWindowRect(browser_hwnd, &rrc) && (rrc.bottom - rrc.top) > 120) {
                doc_rc = {rrc.left, rrc.top + 79, rrc.right, rrc.bottom};
            }
        }
        out_doc_rect = doc_rc;

        const int content_x = 0;
        const int content_y = 0;
        const int content_w = std::max(16, scr_w);
        const int content_h = std::max(16, scr_h);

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
                static_cast<UINT>(content_w),
                static_cast<UINT>(content_h),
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

        std::vector<std::uint32_t> page_px(static_cast<std::size_t>(content_w) * content_h);
        if (FAILED(conv->CopyPixels(
                nullptr,
                static_cast<UINT>(content_w * 4),
                static_cast<UINT>(page_px.size() * 4U),
                reinterpret_cast<BYTE*>(page_px.data())))) {
            return false;
        }

        for (int row = 0; row < content_h; ++row) {
            const int dy = content_y + row;
            if (dy < 0 || dy >= scr_h) continue;
            const std::uint32_t* srow = page_px.data() + static_cast<std::size_t>(row) * content_w;
            std::uint32_t* drow = dst_screen_bgra + static_cast<std::size_t>(dy) * scr_w;
            for (int col = 0; col < content_w; ++col) {
                const int dx = content_x + col;
                if (dx < 0 || dx >= scr_w) continue;
                drow[dx] = srow[col] | 0xFF000000U;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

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

    // Composite top-level seat windows in back-to-front Z-order:
    // 1) PrintWindow(PW_RENDERFULLCONTENT) -> PrintWindow(0), ONLY blitting if non-black (never clobbering screen_dc with black!)
    // 2) Windows.Graphics.Capture (CreateForWindow) fallback if both PrintWindow and screen_dc are black (e.g. DComp in headless session)
    active_cdp_doc_rect_ = {0, 0, 0, 0};
    auto* screen_px = static_cast<std::uint32_t*>(dib_bits);
    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(it->hwnd_id));
        if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
            continue;
        }
        const int ww = std::clamp(it->bounds_px.width, 16, scr_w);
        const int wh = std::clamp(it->bounds_px.height, 16, scr_h);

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

            const int in_x = std::min(24, ww / 4);
            const int in_y = std::min(48, wh / 3);
            const int in_w = std::max(8, ww - in_x * 2);
            const int in_h = std::max(8, wh - in_y - in_x);

            bool got_valid = false;
            if (PrintWindow(hwnd, win_dc, PW_RENDERFULLCONTENT) &&
                HasNonBlackRegion(wpx, ww, wh, in_x, in_y, in_w, in_h)) {
                got_valid = true;
            } else {
                std::memset(win_bits, 0, static_cast<std::size_t>(ww) * wh * 4U);
                if (PrintWindow(hwnd, win_dc, 0) &&
                    HasNonBlackRegion(wpx, ww, wh, in_x, in_y, in_w, in_h)) {
                    got_valid = true;
                }
            }

            if (got_valid) {
                (void)BitBlt(mem_dc, it->bounds_px.x, it->bounds_px.y, ww, wh, win_dc, 0, 0, SRCCOPY);
            }
            SelectObject(win_dc, old_wb);
        }
        if (win_bmp != nullptr) DeleteObject(win_bmp);
        DeleteDC(win_dc);

        const int cin_x = it->bounds_px.x + std::min(24, ww / 4);
        const int cin_y = it->bounds_px.y + std::min(48, wh / 3);
        const int cin_w = std::max(8, ww - std::min(24, ww / 4) * 2);
        const int cin_h = std::max(8, wh - std::min(48, wh / 3) - std::min(24, ww / 4));
        if (!HasNonBlackRegion(screen_px, scr_w, scr_h, cin_x, cin_y, cin_w, cin_h)) {
            bool captured = TryCaptureWindowWgc(hwnd, screen_px, scr_w, scr_h, it->bounds_px.x, it->bounds_px.y);
            if (!captured && it->class_utf8 == "Chrome_WidgetWin_1") {
                RECT doc_rc{};
                if (TryCaptureChromiumCdpIntoScreen(
                        hwnd,
                        wic_.Get(),
                        profile_dir_utf8_,
                        screen_px,
                        scr_w,
                        scr_h,
                        doc_rc)) {
                    active_cdp_doc_rect_ = doc_rc;
                }
            }
        }
    }

    // Force opaque alpha channel (GDI operations leave alpha=0 on 32bpp DIBs, which D2D premultiplies!)
    auto* px = static_cast<std::uint32_t*>(dib_bits);
    const std::size_t total_px = static_cast<std::size_t>(scr_w) * static_cast<std::size_t>(scr_h);
    for (std::size_t i = 0; i < total_px; ++i) {
        px[i] |= 0xFF000000U;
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
    if (leaf == nullptr) {
        return;
    }
    if (!host_fallback_mode_ && root != nullptr) {
        SetForegroundWindow(root);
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
    if (leaf == nullptr) return;
    if (!host_fallback_mode_ && root != nullptr) {
        SetForegroundWindow(root);
    }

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
        if (root != nullptr) SetForegroundWindow(root);
        for (wchar_t ch : wtext) {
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
