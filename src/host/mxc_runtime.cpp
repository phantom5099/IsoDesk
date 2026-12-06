#include "host/mxc_runtime.hpp"

#include "core/mcp_protocol.hpp"
#include "win32/utf8.hpp"

#include <filesystem>
#include <format>
#include <utility>

namespace isodesk::host {

namespace {

struct AbiErrorDetail {
    const char* message{nullptr};
    const char* operation{nullptr};
    const char* native_code{nullptr};
    const char* remediation{nullptr};
};

struct AbiStateAwareResult {
    std::int32_t status{0};
    char* response_json_utf8{nullptr};
    AbiErrorDetail error{};
};

struct AbiNativeStdio {
    std::intptr_t stdin_handle{0};
    std::intptr_t stdout_handle{0};
    std::intptr_t stderr_handle{0};
};

} // namespace

MxcProcessHandle::MxcProcessHandle(
    void* raw_sandbox,
    void (*free_fn)(void*),
    int (*kill_fn)(void*),
    int (*try_wait_fn)(void*, std::int32_t*, std::int32_t*, std::int32_t*)) noexcept
    : raw_(raw_sandbox)
    , free_fn_(free_fn)
    , kill_fn_(kill_fn)
    , try_wait_fn_(try_wait_fn) {}

MxcProcessHandle::~MxcProcessHandle() {
    Reset();
}

MxcProcessHandle::MxcProcessHandle(MxcProcessHandle&& other) noexcept
    : raw_(std::exchange(other.raw_, nullptr))
    , free_fn_(std::exchange(other.free_fn_, nullptr))
    , kill_fn_(std::exchange(other.kill_fn_, nullptr))
    , try_wait_fn_(std::exchange(other.try_wait_fn_, nullptr)) {}

MxcProcessHandle& MxcProcessHandle::operator=(MxcProcessHandle&& other) noexcept {
    if (this != &other) {
        Reset();
        raw_ = std::exchange(other.raw_, nullptr);
        free_fn_ = std::exchange(other.free_fn_, nullptr);
        kill_fn_ = std::exchange(other.kill_fn_, nullptr);
        try_wait_fn_ = std::exchange(other.try_wait_fn_, nullptr);
    }
    return *this;
}

bool MxcProcessHandle::IsRunning() const noexcept {
    if (raw_ == nullptr || try_wait_fn_ == nullptr) {
        return false;
    }
    std::int32_t exit_code = 0;
    std::int32_t running = 0;
    std::int32_t timed_out = 0;
    if (try_wait_fn_(raw_, &exit_code, &running, &timed_out) != 0) {
        return false;
    }
    return running != 0;
}

void MxcProcessHandle::Reset() noexcept {
    if (raw_ != nullptr) {
        if (IsRunning() && kill_fn_ != nullptr) {
            (void)kill_fn_(raw_);
        }
        if (free_fn_ != nullptr) {
            free_fn_(raw_);
        }
        raw_ = nullptr;
    }
}

bool MxcRuntime::EnsureLoaded() noexcept {
    if (dll_) {
        return true;
    }
    const std::filesystem::path dll_path = win32::ResolveSiblingPath(L"mxc_ffi.dll");
    std::error_code ec;
    if (!std::filesystem::exists(dll_path, ec)) {
        return false;
    }

    dll_.reset(LoadLibraryW(dll_path.c_str()));
    if (!dll_) {
        return false;
    }

    HMODULE m = dll_.get();
    fn_avail_backends_ = reinterpret_cast<decltype(fn_avail_backends_)>(GetProcAddress(m, "mxc_available_backends_json"));
    fn_str_free_ = reinterpret_cast<decltype(fn_str_free_)>(GetProcAddress(m, "mxc_string_free"));
    fn_err_free_ = reinterpret_cast<decltype(fn_err_free_)>(GetProcAddress(m, "mxc_error_detail_free"));
    fn_run_state_aware_ = reinterpret_cast<decltype(fn_run_state_aware_)>(GetProcAddress(m, "mxc_run_state_aware_json"));
    fn_state_result_free_ = reinterpret_cast<decltype(fn_state_result_free_)>(GetProcAddress(m, "mxc_state_aware_result_free"));
    fn_exec_state_aware_ = reinterpret_cast<decltype(fn_exec_state_aware_)>(GetProcAddress(m, "mxc_exec_state_aware_json"));
    fn_take_stdio_ = reinterpret_cast<decltype(fn_take_stdio_)>(GetProcAddress(m, "mxc_sandbox_take_native_stdio"));
    fn_close_pipe_ = reinterpret_cast<decltype(fn_close_pipe_)>(GetProcAddress(m, "mxc_native_pipe_close"));
    fn_try_wait_ = reinterpret_cast<decltype(fn_try_wait_)>(GetProcAddress(m, "mxc_sandbox_try_wait"));
    fn_kill_ = reinterpret_cast<decltype(fn_kill_)>(GetProcAddress(m, "mxc_sandbox_kill"));
    fn_sandbox_free_ = reinterpret_cast<decltype(fn_sandbox_free_)>(GetProcAddress(m, "mxc_sandbox_free"));

    if (fn_avail_backends_ == nullptr || fn_str_free_ == nullptr ||
        fn_run_state_aware_ == nullptr || fn_state_result_free_ == nullptr ||
        fn_exec_state_aware_ == nullptr || fn_sandbox_free_ == nullptr) {
        dll_.reset();
        return false;
    }
    return true;
}

bool MxcRuntime::IsIsolationSessionAvailable() noexcept {
    if (!EnsureLoaded()) {
        return false;
    }
    char* raw_json = fn_avail_backends_();
    if (raw_json == nullptr) {
        return false;
    }
    const std::string json_copy(raw_json);
    fn_str_free_(raw_json);

    const auto parsed = core::McpProtocol::ParseJson(json_copy);
    if (!parsed || !parsed->IsArray()) {
        return false;
    }
    for (const auto& item : parsed->arr_val) {
        if (item.GetString("backend") == "isolation_session") {
            return true;
        }
    }
    return false;
}

core::Result<MxcProvisionInfo> MxcRuntime::ProvisionIsolationSession() {
    if (!EnsureLoaded()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "mxc_ffi.dll is not available"));
    }

    static constexpr const char* kProvisionReq =
        R"({"version":"1.0.0","phase":"provision","containment":"isolation_session","network":{"egress":{"default":"allow"},"ingress":{"default":"allow","hostLoopback":"allow"}}})";

    AbiStateAwareResult res{};
    const std::int32_t st = fn_run_state_aware_(kProvisionReq, 0, 0, &res);
    std::string resp_str;
    std::string err_msg;
    if (st == 0 && res.status == 0 && res.response_json_utf8 != nullptr) {
        resp_str = res.response_json_utf8;
    } else {
        err_msg = res.error.message != nullptr ? res.error.message : "mxc provision failed";
        if (res.error.remediation != nullptr && res.error.remediation[0] != '\0') {
            err_msg += " (";
            err_msg += res.error.remediation;
            err_msg += ")";
        }
    }
    fn_state_result_free_(&res);

    if (resp_str.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            std::move(err_msg)));
    }

    const auto doc = core::McpProtocol::ParseJson(resp_str);
    if (!doc) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::ParseFailed,
            "Malformed JSON from mxc provision"));
    }
    const core::JsonValue* result_obj = doc->Find("result");
    if (result_obj == nullptr) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Missing result object in mxc provision response"));
    }

    MxcProvisionInfo info{};
    info.sandbox_id = result_obj->GetString("sandboxId");
    if (const core::JsonValue* meta = result_obj->Find("metadata"); meta != nullptr) {
        info.agent_user_name = meta->GetString("agentUserName");
        info.agent_user_sid = meta->GetString("agentUserSid");
        info.ephemeral_workspace_path = meta->GetString("ephemeralWorkspacePath");
    }
    if (info.sandbox_id.empty() || info.agent_user_sid.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::ParseFailed,
            "Incomplete IsolationSession metadata returned by mxc"));
    }
    return info;
}

core::Status MxcRuntime::StartSession(std::string_view sandbox_id) {
    if (!EnsureLoaded()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "mxc_ffi.dll not loaded"));
    }

    const std::string req = std::format(
        R"({{"version":"1.0.0","phase":"start","sandboxId":"{}"}})",
        core::McpProtocol::EscapeJsonString(sandbox_id));

    AbiStateAwareResult res{};
    const std::int32_t st = fn_run_state_aware_(req.c_str(), 0, 0, &res);
    std::string err_msg;
    const bool ok = (st == 0 && res.status == 0);
    if (!ok) {
        err_msg = res.error.message != nullptr ? res.error.message : "mxc start failed";
    }
    fn_state_result_free_(&res);

    if (!ok) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            std::move(err_msg)));
    }
    return {};
}

core::Result<MxcProcessHandle> MxcRuntime::SpawnWorkerInSession(
    std::string_view sandbox_id,
    std::string_view command_line_utf8) {
    if (!EnsureLoaded()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "mxc_ffi.dll not loaded"));
    }

    const std::string req = std::format(
        R"({{"version":"1.0.0","phase":"exec","sandboxId":"{}","process":{{"commandLine":"{}","timeout":0}}}})",
        core::McpProtocol::EscapeJsonString(sandbox_id),
        core::McpProtocol::EscapeJsonString(command_line_utf8));

    void* raw_sb = nullptr;
    AbiErrorDetail err{};
    const std::int32_t st = fn_exec_state_aware_(req.c_str(), 0, &raw_sb, &err);
    if (st != 0 || raw_sb == nullptr) {
        std::string msg = err.message != nullptr ? err.message : "mxc exec worker spawn failed";
        if (fn_err_free_ != nullptr) {
            fn_err_free_(&err);
        }
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            std::move(msg)));
    }

    // Close unused stdio pipes immediately so the worker never stalls on full pipe buffers.
    if (fn_take_stdio_ != nullptr && fn_close_pipe_ != nullptr) {
        AbiNativeStdio stdio_h{};
        if (fn_take_stdio_(raw_sb, &stdio_h) == 0) {
            if (stdio_h.stdin_handle != 0) fn_close_pipe_(stdio_h.stdin_handle);
            if (stdio_h.stdout_handle != 0) fn_close_pipe_(stdio_h.stdout_handle);
            if (stdio_h.stderr_handle != 0) fn_close_pipe_(stdio_h.stderr_handle);
        }
    }

    return MxcProcessHandle(raw_sb, fn_sandbox_free_, fn_kill_, fn_try_wait_);
}

void MxcRuntime::StopAndDeprovisionSession(std::string_view sandbox_id) noexcept {
    if (sandbox_id.empty() || !EnsureLoaded()) {
        return;
    }

    const std::string stop_req = std::format(
        R"({{"version":"1.0.0","phase":"stop","sandboxId":"{}"}})",
        core::McpProtocol::EscapeJsonString(sandbox_id));
    AbiStateAwareResult r1{};
    (void)fn_run_state_aware_(stop_req.c_str(), 0, 0, &r1);
    fn_state_result_free_(&r1);

    const std::string deprov_req = std::format(
        R"({{"version":"1.0.0","phase":"deprovision","sandboxId":"{}"}})",
        core::McpProtocol::EscapeJsonString(sandbox_id));
    AbiStateAwareResult r2{};
    (void)fn_run_state_aware_(deprov_req.c_str(), 0, 0, &r2);
    fn_state_result_free_(&r2);
}

} // namespace isodesk::host
