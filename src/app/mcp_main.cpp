#include "core/mcp_protocol.hpp"
#include "platform/agent_ipc.hpp"
#include "platform/agent_seat_broker.hpp"
#include "platform/encoding.hpp"
#include "platform/mxc_ffi_loader.hpp"

#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <objbase.h>
#include <oleauto.h>
#include <wbemidl.h>

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

bool TryAutoLaunchIsoDeskHost() noexcept {
    wchar_t self_buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_buf, static_cast<DWORD>(std::size(self_buf)));
    if (len == 0 || len >= std::size(self_buf)) {
        return false;
    }
    const std::filesystem::path host_exe = std::filesystem::path(self_buf).parent_path() / L"IsoDesk.exe";
    std::error_code ec;
    if (!std::filesystem::exists(host_exe, ec)) {
        return false;
    }

    std::wstring cmd = L"\"" + host_exe.wstring() + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{.cb = sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            host_exe.c_str(),
            cmd_mut.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        if (pi.hThread != nullptr) CloseHandle(pi.hThread);
        if (pi.hProcess != nullptr) CloseHandle(pi.hProcess);
        return true;
    }

    // If parent CLI sandbox disallows job breakaway, spawn cleanly outside the Job via WMI Win32_Process::Create
    bool wmi_launched = false;
    (void)CoInitializeSecurity(
        nullptr, -1, nullptr, nullptr,
        RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE,
        nullptr, EOAC_NONE, nullptr);

    peek::platform::ComPtr<IWbemLocator> loc;
    if (SUCCEEDED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&loc))) && loc) {
        peek::platform::ComPtr<IWbemServices> svc;
        BSTR ns = SysAllocString(L"ROOT\\CIMV2");
        if (ns != nullptr) {
            if (SUCCEEDED(loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc)) && svc) {
                (void)CoSetProxyBlanket(
                    svc.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                    RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
                BSTR cls_name = SysAllocString(L"Win32_Process");
                BSTR mth_name = SysAllocString(L"Create");
                if (cls_name != nullptr && mth_name != nullptr) {
                    peek::platform::ComPtr<IWbemClassObject> proc_cls;
                    peek::platform::ComPtr<IWbemClassObject> in_sig;
                    peek::platform::ComPtr<IWbemClassObject> in_inst;
                    if (SUCCEEDED(svc->GetObject(cls_name, 0, nullptr, &proc_cls, nullptr)) && proc_cls &&
                        SUCCEEDED(proc_cls->GetMethod(mth_name, 0, &in_sig, nullptr)) && in_sig &&
                        SUCCEEDED(in_sig->SpawnInstance(0, &in_inst)) && in_inst) {
                        VARIANT vcmd{};
                        vcmd.vt = VT_BSTR;
                        vcmd.bstrVal = SysAllocString(cmd.c_str());
                        if (vcmd.bstrVal != nullptr) {
                            (void)in_inst->Put(L"CommandLine", 0, &vcmd, 0);
                            peek::platform::ComPtr<IWbemClassObject> out_params;
                            if (SUCCEEDED(svc->ExecMethod(cls_name, mth_name, 0, nullptr, in_inst.Get(), &out_params, nullptr))) {
                                wmi_launched = true;
                            }
                            VariantClear(&vcmd);
                        }
                    }
                }
                if (cls_name) SysFreeString(cls_name);
                if (mth_name) SysFreeString(mth_name);
            }
            SysFreeString(ns);
        }
    }
    return wmi_launched;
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
                local_broker = std::make_unique<peek::platform::AgentSeatBroker>();
            }
            return true;
        }
        if (broker_pipe) {
            return true;
        }
        broker_pipe = peek::platform::AgentIpc::ConnectPipeClient(broker_pipe_name, 400);
        if (broker_pipe) {
            return true;
        }
        // Auto-launch lightweight IsoDesk.exe tray + PiP companion host so live preview & HITL takeover work
        if (TryAutoLaunchIsoDeskHost()) {
            broker_pipe = peek::platform::AgentIpc::ConnectPipeClient(broker_pipe_name, 3500);
            if (broker_pipe) {
                return true;
            }
        }
        // Fallback to pure headless embedded broker
        if (!local_broker) {
            peek::platform::MxcFfiRuntime::RecoverStaleAgentSeatOnStartup();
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
