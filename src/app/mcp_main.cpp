#include "app/tool_catalog.hpp"
#include "core/mcp_protocol.hpp"
#include "host/acl_ledger.hpp"
#include "host/seat_broker.hpp"
#include "win32/sddl_pipe.hpp"
#include "win32/utf8.hpp"
#include "win32/win32_raii.hpp"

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

bool TryAutoLaunchIsoDeskHost() noexcept {
    const std::filesystem::path host_exe = isodesk::win32::ResolveSiblingPath(L"IsoDesk.exe");
    std::error_code ec;
    if (!std::filesystem::exists(host_exe, ec)) {
        return false;
    }
    const std::filesystem::path dir_path = host_exe.parent_path();

    // Ask interactive Explorer (`WinSta0\Default`) via `CLSID_ShellWindows` to spawn `IsoDesk.exe`
    // outside any CLI sandbox Job Object so the PiP overlay renders on the user's visible desktop.
    isodesk::win32::ComPtr<IShellWindows> shell_wins;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&shell_wins))) &&
        shell_wins) {
        VARIANT v_empty{};
        VariantInit(&v_empty);
        long hwnd_desk = 0;
        isodesk::win32::ComPtr<IDispatch> disp_desk;
        if (SUCCEEDED(shell_wins->FindWindowSW(
                &v_empty, &v_empty, SWC_DESKTOP, &hwnd_desk, SWFO_NEEDDISPATCH, &disp_desk)) &&
            disp_desk) {
            isodesk::win32::ComPtr<IServiceProvider> sp;
            isodesk::win32::ComPtr<IShellBrowser> browser;
            isodesk::win32::ComPtr<IShellView> view;
            isodesk::win32::ComPtr<IDispatch> disp_view;
            isodesk::win32::ComPtr<IShellFolderViewDual> folder_view;
            isodesk::win32::ComPtr<IDispatch> disp_app;
            isodesk::win32::ComPtr<IShellDispatch2> shell_disp;
            if (SUCCEEDED(disp_desk.As(&sp)) && sp &&
                SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) && browser &&
                SUCCEEDED(browser->QueryActiveShellView(&view)) && view &&
                SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&disp_view))) && disp_view &&
                SUCCEEDED(disp_view.As(&folder_view)) && folder_view &&
                SUCCEEDED(folder_view->get_Application(&disp_app)) && disp_app &&
                SUCCEEDED(disp_app.As(&shell_disp)) && shell_disp) {
                isodesk::win32::UniqueBstr b_file(SysAllocString(host_exe.c_str()));
                isodesk::win32::UniqueBstr b_dir(SysAllocString(dir_path.c_str()));
                isodesk::win32::UniqueBstr b_op(SysAllocString(L"open"));
                VARIANT v_args{};
                VARIANT v_dir{};
                VARIANT v_op{};
                VARIANT v_show{};
                VariantInit(&v_args);
                v_dir.vt = VT_BSTR;
                v_dir.bstrVal = b_dir.get();
                v_op.vt = VT_BSTR;
                v_op.bstrVal = b_op.get();
                v_show.vt = VT_I4;
                v_show.lVal = SW_SHOWNORMAL;

                if (SUCCEEDED(shell_disp->ShellExecute(b_file.get(), v_args, v_dir, v_op, v_show))) {
                    return true;
                }
            }
        }
    }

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
        isodesk::win32::UniqueHandle th(pi.hThread);
        isodesk::win32::UniqueHandle pr(pi.hProcess);
        return true;
    }
    return false;
}

isodesk::core::McpToolCallResult ForwardToolViaPipe(
    HANDLE pipe,
    std::string_view tool_name,
    const isodesk::core::JsonValue& arguments) {
    isodesk::core::McpToolCallResult out{};
    isodesk::core::JsonValue req = isodesk::core::JsonValue::MakeObject({
        {"tool", isodesk::core::JsonValue::MakeString(tool_name)},
        {"arguments", arguments},
    });
    if (!isodesk::win32::SddlPipe::SendFramedMessage(
            pipe,
            isodesk::core::McpProtocol::SerializeJson(req))) {
        out.is_error = true;
        out.text_utf8 = "Disconnected from IsoDesk MCP broker pipe.";
        return out;
    }

    std::string reply_raw;
    if (!isodesk::win32::SddlPipe::RecvFramedMessage(pipe, reply_raw)) {
        out.is_error = true;
        out.text_utf8 = "Failed to receive response from IsoDesk MCP broker.";
        return out;
    }

    const auto doc = isodesk::core::McpProtocol::ParseJson(reply_raw);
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
    isodesk::win32::ScopedCoInit coinit(COINIT_MULTITHREADED);

    bool force_headless = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--headless" || arg == L"--standalone") {
            force_headless = true;
        }
    }

    const isodesk::core::ToolRegistry tool_catalog = isodesk::app::BuildDesktopToolRegistry(nullptr);
    const std::wstring broker_pipe_name = isodesk::win32::SddlPipe::BuildDefaultBrokerPipeName();
    isodesk::win32::UniqueHandle broker_pipe;
    std::unique_ptr<isodesk::host::SeatBroker> local_broker;

    auto ensure_broker_connection = [&]() -> bool {
        if (force_headless) {
            if (!local_broker) {
                isodesk::host::AclLedger::RecoverStaleAgentSeatOnStartup();
                isodesk::host::AclLedger::SpawnProcessSeatGuard();
                local_broker = std::make_unique<isodesk::host::SeatBroker>(&isodesk::app::BuildDesktopToolRegistry);
            }
            return true;
        }
        if (broker_pipe) {
            return true;
        }
        // Keep using an already-active `local_broker` (mirrored by `IsoDesk.exe`) to prevent mid-session split-brain.
        if (local_broker &&
            local_broker->GetStatusSnapshot().state != isodesk::core::AgentSeatState::Stopped) {
            return true;
        }
        broker_pipe = isodesk::win32::SddlPipe::ConnectPipeClient(broker_pipe_name, 450);
        if (broker_pipe) {
            return true;
        }
        if (TryAutoLaunchIsoDeskHost()) {
            broker_pipe = isodesk::win32::SddlPipe::ConnectPipeClient(broker_pipe_name, 4500);
            if (broker_pipe) {
                return true;
            }
        }
        if (!local_broker) {
            isodesk::host::AclLedger::RecoverStaleAgentSeatOnStartup();
            isodesk::host::AclLedger::SpawnProcessSeatGuard();
            local_broker = std::make_unique<isodesk::host::SeatBroker>(&isodesk::app::BuildDesktopToolRegistry);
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

        const auto req = isodesk::core::McpProtocol::ParseJsonRpcLine(line);
        if (!req || !req->has_id) {
            continue;
        }

        if (req->method == "initialize") {
            const std::string client_ver = req->params.GetString("protocolVersion", "2024-11-05");
            EmitStdioLine(isodesk::core::McpProtocol::BuildInitializeResponse(req->id_raw_json, client_ver));
            continue;
        }

        if (req->method == "ping") {
            EmitStdioLine(isodesk::core::McpProtocol::BuildPongResponse(req->id_raw_json));
            continue;
        }

        if (req->method == "tools/list") {
            EmitStdioLine(tool_catalog.BuildToolsListResponse(req->id_raw_json));
            continue;
        }

        if (req->method == "tools/call") {
            const std::string tool_name = req->params.GetString("name");
            const isodesk::core::JsonValue* args_ptr = req->params.Find("arguments");
            const isodesk::core::JsonValue empty_args = isodesk::core::JsonValue::MakeObject();
            const isodesk::core::JsonValue& tool_args = args_ptr != nullptr ? *args_ptr : empty_args;

            ensure_broker_connection();

            isodesk::core::McpToolCallResult res{};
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

            EmitStdioLine(isodesk::core::McpProtocol::BuildToolCallResponse(req->id_raw_json, res));
            continue;
        }

        EmitStdioLine(isodesk::core::McpProtocol::BuildErrorResponse(
            req->id_raw_json,
            -32601,
            "Method not found: " + req->method));
    }

    local_broker.reset();
    return 0;
}
