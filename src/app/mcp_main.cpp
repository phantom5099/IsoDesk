#include "core/mcp_protocol.hpp"
#include "platform/agent_ipc.hpp"
#include "platform/agent_seat_broker.hpp"
#include "platform/encoding.hpp"
#include "platform/mxc_ffi_loader.hpp"

#include <windows.h>
#include <exdisp.h>
#include <fcntl.h>
#include <io.h>
#include <objbase.h>
#include <oleauto.h>
#include <shldisp.h>
#include <shlobj.h>

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

void SpawnLocalBrokerSeatGuard() noexcept {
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
    std::wstring cmd = L"\"" + guard_exe.wstring() + L"\" " + std::to_wstring(GetCurrentProcessId());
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

bool TryAutoLaunchIsoDeskHost() noexcept {
    wchar_t self_buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_buf, static_cast<DWORD>(std::size(self_buf)));
    if (len == 0 || len >= std::size(self_buf)) {
        return false;
    }
    const std::filesystem::path dir_path = std::filesystem::path(self_buf).parent_path();
    const std::filesystem::path host_exe = dir_path / L"IsoDesk.exe";
    std::error_code ec;
    if (!std::filesystem::exists(host_exe, ec)) {
        return false;
    }

    // 1. Preferred: Ask interactive desktop Explorer (WinSta0\Default) via out-of-proc CLSID_ShellWindows
    // to spawn IsoDesk.exe directly on the user's visible desktop outside any CLI sandbox Job Object!
    peek::platform::ComPtr<IShellWindows> shell_wins;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&shell_wins))) &&
        shell_wins) {
        VARIANT v_empty{};
        VariantInit(&v_empty);
        long hwnd_desk = 0;
        peek::platform::ComPtr<IDispatch> disp_desk;
        if (SUCCEEDED(shell_wins->FindWindowSW(
                &v_empty, &v_empty, SWC_DESKTOP, &hwnd_desk, SWFO_NEEDDISPATCH, &disp_desk)) &&
            disp_desk) {
            peek::platform::ComPtr<IServiceProvider> sp;
            peek::platform::ComPtr<IShellBrowser> browser;
            peek::platform::ComPtr<IShellView> view;
            peek::platform::ComPtr<IDispatch> disp_view;
            peek::platform::ComPtr<IShellFolderViewDual> folder_view;
            peek::platform::ComPtr<IDispatch> disp_app;
            peek::platform::ComPtr<IShellDispatch2> shell_disp;
            if (SUCCEEDED(disp_desk.As(&sp)) && sp &&
                SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) && browser &&
                SUCCEEDED(browser->QueryActiveShellView(&view)) && view &&
                SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&disp_view))) && disp_view &&
                SUCCEEDED(disp_view.As(&folder_view)) && folder_view &&
                SUCCEEDED(folder_view->get_Application(&disp_app)) && disp_app &&
                SUCCEEDED(disp_app.As(&shell_disp)) && shell_disp) {
                BSTR b_file = SysAllocString(host_exe.c_str());
                VARIANT v_args{};
                VARIANT v_dir{};
                VARIANT v_op{};
                VARIANT v_show{};
                VariantInit(&v_args);
                v_dir.vt = VT_BSTR;
                v_dir.bstrVal = SysAllocString(dir_path.c_str());
                v_op.vt = VT_BSTR;
                v_op.bstrVal = SysAllocString(L"open");
                v_show.vt = VT_I4;
                v_show.lVal = SW_SHOWNORMAL;

                const HRESULT exec_hr = shell_disp->ShellExecute(b_file, v_args, v_dir, v_op, v_show);
                if (b_file) SysFreeString(b_file);
                VariantClear(&v_dir);
                VariantClear(&v_op);
                if (SUCCEEDED(exec_hr)) {
                    return true;
                }
            }
        }
    }

    // 2. Fallback: Direct CreateProcessW targeting WinSta0\Default with job breakaway
    std::wstring cmd = L"\"" + host_exe.wstring() + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{.cb = sizeof(si)};
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            host_exe.c_str(),
            cmd_mut.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
            nullptr,
            dir_path.c_str(),
            &si,
            &pi)) {
        if (pi.hThread != nullptr) CloseHandle(pi.hThread);
        if (pi.hProcess != nullptr) CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

peek::core::McpToolCallResult ForwardToolViaPipe(
    HANDLE pipe,
    std::string_view tool_name,
    const peek::core::JsonValue& arguments) {
    peek::core::McpToolCallResult out{};
    peek::core::JsonValue req = peek::core::JsonValue::MakeObject({
        {"tool", peek::core::JsonValue::MakeString(tool_name)},
        {"arguments", arguments},
    });
    if (!peek::platform::AgentIpc::SendFramedMessage(
            pipe,
            peek::core::McpProtocol::SerializeJson(req))) {
        out.is_error = true;
        out.text_utf8 = "Disconnected from IsoDesk MCP broker pipe.";
        return out;
    }

    std::string reply_raw;
    if (!peek::platform::AgentIpc::RecvFramedMessage(pipe, reply_raw)) {
        out.is_error = true;
        out.text_utf8 = "Failed to receive response from IsoDesk MCP broker.";
        return out;
    }

    const auto doc = peek::core::McpProtocol::ParseJson(reply_raw);
    if (!doc || !doc->IsObject()) {
        out.is_error = true;
        out.text_utf8 = "Invalid JSON response from IsoDesk MCP broker.";
        return out;
    }

    out.is_error = doc->GetBool("is_error", false);
    out.text_utf8 = doc->GetString("text");
    out.image_base64 = doc->GetString("image_base64");
    out.image_mime_type = doc->GetString("mime_type", "image/jpeg");
    return out;
}

void EmitStdioLine(std::string_view json_line) {
    std::cout.write(json_line.data(), static_cast<std::streamsize>(json_line.size()));
    std::cout.put('\n');
    std::cout.flush();
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    bool force_headless = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--headless" || arg == L"--standalone") {
            force_headless = true;
        }
    }

    const std::wstring broker_pipe_name = peek::platform::AgentIpc::BuildDefaultBrokerPipeName();
    peek::platform::UniqueHandle broker_pipe;
    std::unique_ptr<peek::platform::AgentSeatBroker> local_broker;

    auto ensure_broker_connection = [&]() -> bool {
        if (force_headless) {
            if (!local_broker) {
                peek::platform::MxcFfiRuntime::RecoverStaleAgentSeatOnStartup();
                SpawnLocalBrokerSeatGuard();
                local_broker = std::make_unique<peek::platform::AgentSeatBroker>();
            }
            return true;
        }
        if (broker_pipe) {
            return true;
        }
        // If we already fell back to an active local_broker seat (mirrored by IsoDesk.exe via frame_ring.bin),
        // keep using it so we never split-brain mid-session!
        if (local_broker &&
            local_broker->GetStatusSnapshot().state != peek::core::AgentSeatState::Stopped) {
            return true;
        }
        broker_pipe = peek::platform::AgentIpc::ConnectPipeClient(broker_pipe_name, 450);
        if (broker_pipe) {
            return true;
        }
        // Auto-launch lightweight IsoDesk.exe tray + PiP companion host so live preview & HITL takeover work
        if (TryAutoLaunchIsoDeskHost()) {
            broker_pipe = peek::platform::AgentIpc::ConnectPipeClient(broker_pipe_name, 4500);
            if (broker_pipe) {
                return true;
            }
        }
        // Fallback to embedded broker (IsoDesk.exe on WinSta0\Default still mirrors its frame_ring.bin live!)
        if (!local_broker) {
            peek::platform::MxcFfiRuntime::RecoverStaleAgentSeatOnStartup();
            SpawnLocalBrokerSeatGuard();
            local_broker = std::make_unique<peek::platform::AgentSeatBroker>();
        }
        return true;
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        const auto req = peek::core::McpProtocol::ParseJsonRpcLine(line);
        if (!req || !req->has_id) {
            continue;
        }

        if (req->method == "initialize") {
            const std::string client_ver = req->params.GetString("protocolVersion", "2024-11-05");
            EmitStdioLine(peek::core::McpProtocol::BuildInitializeResponse(req->id_raw_json, client_ver));
            continue;
        }

        if (req->method == "ping") {
            EmitStdioLine(peek::core::McpProtocol::BuildPongResponse(req->id_raw_json));
            continue;
        }

        if (req->method == "tools/list") {
            EmitStdioLine(peek::core::McpProtocol::BuildToolsListResponse(req->id_raw_json));
            continue;
        }

        if (req->method == "tools/call") {
            const std::string tool_name = req->params.GetString("name");
            const peek::core::JsonValue* args_ptr = req->params.Find("arguments");
            const peek::core::JsonValue empty_args = peek::core::JsonValue::MakeObject();
            const peek::core::JsonValue& tool_args = args_ptr != nullptr ? *args_ptr : empty_args;

            ensure_broker_connection();

            peek::core::McpToolCallResult res{};
            if (broker_pipe) {
                res = ForwardToolViaPipe(broker_pipe.get(), tool_name, tool_args);
                if (res.is_error && res.text_utf8.starts_with("Disconnected")) {
                    broker_pipe.reset();
                    ensure_broker_connection();
                    if (broker_pipe) {
                        res = ForwardToolViaPipe(broker_pipe.get(), tool_name, tool_args);
                    } else if (local_broker) {
                        res = local_broker->HandleToolCall(tool_name, tool_args);
                    }
                }
            } else if (local_broker) {
                res = local_broker->HandleToolCall(tool_name, tool_args);
            } else {
                res.is_error = true;
                res.text_utf8 = "No desktop seat broker available.";
            }

            EmitStdioLine(peek::core::McpProtocol::BuildToolCallResponse(req->id_raw_json, res));
            continue;
        }

        EmitStdioLine(peek::core::McpProtocol::BuildErrorResponse(
            req->id_raw_json,
            -32601,
            "Method not found: " + req->method));
    }

    local_broker.reset();
    CoUninitialize();
    return 0;
}
