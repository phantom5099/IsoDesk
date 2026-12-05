#include "platform/mxc_ffi_loader.hpp"

#include "core/log.hpp"
#include "core/mcp_protocol.hpp"
#include "platform/encoding.hpp"

#include <aclapi.h>
#include <knownfolders.h>
#include <sddl.h>
#include <shlobj.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <utility>

namespace peek::platform {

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

std::filesystem::path GetActiveSeatBackupPath() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"IsoDesk";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"active_agent_seat.bak";
    }
    return L"active_agent_seat.bak";
}

std::filesystem::path ResolveSiblingDllPath() {
    wchar_t self_buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_buf, static_cast<DWORD>(std::size(self_buf)));
    if (len == 0 || len >= std::size(self_buf)) {
        return L"mxc_ffi.dll";
    }
    return std::filesystem::path(self_buf).parent_path() / L"mxc_ffi.dll";
}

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

void MxcProcessHandle::Terminate() noexcept {
    if (raw_ != nullptr && kill_fn_ != nullptr) {
        (void)kill_fn_(raw_);
    }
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

MxcFfiRuntime::~MxcFfiRuntime() {
    // Keep mxc_ffi.dll loaded until process exit if any Rust worker threads touched TLS,
    // or unload cleanly when idle.
    if (dll_ != nullptr) {
        FreeLibrary(dll_);
        dll_ = nullptr;
    }
}

bool MxcFfiRuntime::EnsureLoaded() noexcept {
    if (dll_ != nullptr) {
        return true;
    }
    const std::filesystem::path dll_path = ResolveSiblingDllPath();
    std::error_code ec;
    if (!std::filesystem::exists(dll_path, ec)) {
        return false;
    }

    dll_ = LoadLibraryW(dll_path.c_str());
    if (dll_ == nullptr) {
        return false;
    }

    fn_version_ = reinterpret_cast<decltype(fn_version_)>(GetProcAddress(dll_, "mxc_version"));
    fn_avail_backends_ = reinterpret_cast<decltype(fn_avail_backends_)>(GetProcAddress(dll_, "mxc_available_backends_json"));
    fn_str_free_ = reinterpret_cast<decltype(fn_str_free_)>(GetProcAddress(dll_, "mxc_string_free"));
    fn_err_free_ = reinterpret_cast<decltype(fn_err_free_)>(GetProcAddress(dll_, "mxc_error_detail_free"));
    fn_run_state_aware_ = reinterpret_cast<decltype(fn_run_state_aware_)>(GetProcAddress(dll_, "mxc_run_state_aware_json"));
    fn_state_result_free_ = reinterpret_cast<decltype(fn_state_result_free_)>(GetProcAddress(dll_, "mxc_state_aware_result_free"));
    fn_exec_state_aware_ = reinterpret_cast<decltype(fn_exec_state_aware_)>(GetProcAddress(dll_, "mxc_exec_state_aware_json"));
    fn_take_stdio_ = reinterpret_cast<decltype(fn_take_stdio_)>(GetProcAddress(dll_, "mxc_sandbox_take_native_stdio"));
    fn_close_pipe_ = reinterpret_cast<decltype(fn_close_pipe_)>(GetProcAddress(dll_, "mxc_native_pipe_close"));
    fn_try_wait_ = reinterpret_cast<decltype(fn_try_wait_)>(GetProcAddress(dll_, "mxc_sandbox_try_wait"));
    fn_kill_ = reinterpret_cast<decltype(fn_kill_)>(GetProcAddress(dll_, "mxc_sandbox_kill"));
    fn_sandbox_free_ = reinterpret_cast<decltype(fn_sandbox_free_)>(GetProcAddress(dll_, "mxc_sandbox_free"));

    if (fn_avail_backends_ == nullptr || fn_str_free_ == nullptr ||
        fn_run_state_aware_ == nullptr || fn_state_result_free_ == nullptr ||
        fn_exec_state_aware_ == nullptr || fn_sandbox_free_ == nullptr) {
        FreeLibrary(dll_);
        dll_ = nullptr;
        return false;
    }
    return true;
}

bool MxcFfiRuntime::IsIsolationSessionAvailable() noexcept {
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

core::Result<MxcProvisionInfo> MxcFfiRuntime::ProvisionIsolationSession() {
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

core::Status MxcFfiRuntime::StartSession(std::string_view sandbox_id) {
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

core::Result<MxcProcessHandle> MxcFfiRuntime::SpawnWorkerInSession(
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

    // Drain/close unused stdio pipes immediately so worker never blocks on full pipe buffers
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

void MxcFfiRuntime::StopAndDeprovisionSession(std::string_view sandbox_id) noexcept {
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

bool MxcFfiRuntime::GrantSingleFolderTraverseToSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return false;
    }

    PSID psid = nullptr;
    const std::wstring wsid = Utf8ToWide(sid_utf8);
    if (!ConvertStringSidToSidW(wsid.c_str(), &psid) || psid == nullptr) {
        return false;
    }

    const std::wstring wdir = Utf8ToWide(dir_utf8);
    HANDLE hdir = CreateFileW(
        wdir.c_str(),
        READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (hdir == INVALID_HANDLE_VALUE) {
        LocalFree(psid);
        return false;
    }

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR psd = nullptr;
    DWORD rc = GetSecurityInfo(
        hdir,
        SE_KERNEL_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        &old_dacl,
        nullptr,
        &psd);
    if (rc != ERROR_SUCCESS) {
        CloseHandle(hdir);
        LocalFree(psid);
        return false;
    }

    // Never overwrite an existing explicit ACE for `psid` (e.g. if an ancestor was itself mounted RW).
    if (old_dacl != nullptr) {
        ACL_SIZE_INFORMATION acl_info{};
        if (GetAclInformation(old_dacl, &acl_info, sizeof(acl_info), AclSizeInformation)) {
            for (DWORD i = 0; i < acl_info.AceCount; ++i) {
                void* ace_ptr = nullptr;
                if (GetAce(old_dacl, i, &ace_ptr) && ace_ptr != nullptr) {
                    const auto* hdr = static_cast<const ACE_HEADER*>(ace_ptr);
                    if ((hdr->AceFlags & INHERITED_ACE) == 0 && hdr->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                        const auto* allow_ace = static_cast<const ACCESS_ALLOWED_ACE*>(ace_ptr);
                        if (EqualSid(psid, const_cast<SID*>(reinterpret_cast<const SID*>(&allow_ace->SidStart)))) {
                            if (psd != nullptr) LocalFree(psd);
                            CloseHandle(hdir);
                            LocalFree(psid);
                            return false;
                        }
                    }
                }
            }
        }
    }

    // O(1) single-inode DACL write via SetKernelObjectSecurity (never walks C:\Users\<user> subtree!).
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions =
        FILE_TRAVERSE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(psid);

    BOOL ok = FALSE;
    PACL new_dacl = nullptr;
    rc = SetEntriesInAclW(1, &ea, old_dacl, &new_dacl);
    if (rc == ERROR_SUCCESS && new_dacl != nullptr) {
        SECURITY_DESCRIPTOR new_sd{};
        if (InitializeSecurityDescriptor(&new_sd, SECURITY_DESCRIPTOR_REVISION) &&
            SetSecurityDescriptorDacl(&new_sd, TRUE, new_dacl, FALSE)) {
            SECURITY_DESCRIPTOR_CONTROL ctrl{};
            DWORD rev = 0;
            if (psd != nullptr && GetSecurityDescriptorControl(psd, &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
                SetSecurityDescriptorControl(&new_sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
            }
            ok = SetKernelObjectSecurity(hdir, DACL_SECURITY_INFORMATION, &new_sd);
        }
        LocalFree(new_dacl);
    }

    if (psd != nullptr) LocalFree(psd);
    CloseHandle(hdir);
    LocalFree(psid);
    return ok != FALSE;
}

void MxcFfiRuntime::RevokeSingleFolderAccessForSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return;
    }

    PSID psid = nullptr;
    const std::wstring wsid = Utf8ToWide(sid_utf8);
    if (!ConvertStringSidToSidW(wsid.c_str(), &psid) || psid == nullptr) {
        return;
    }

    const std::wstring wdir = Utf8ToWide(dir_utf8);
    HANDLE hdir = CreateFileW(
        wdir.c_str(),
        READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (hdir == INVALID_HANDLE_VALUE) {
        LocalFree(psid);
        return;
    }

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR psd = nullptr;
    if (GetSecurityInfo(
            hdir,
            SE_KERNEL_OBJECT,
            DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            &old_dacl,
            nullptr,
            &psd) == ERROR_SUCCESS) {
        EXPLICIT_ACCESSW ea{};
        ea.grfAccessPermissions = GENERIC_ALL;
        ea.grfAccessMode = REVOKE_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = static_cast<LPWSTR>(psid);

        PACL new_dacl = nullptr;
        if (SetEntriesInAclW(1, &ea, old_dacl, &new_dacl) == ERROR_SUCCESS && new_dacl != nullptr) {
            SECURITY_DESCRIPTOR new_sd{};
            if (InitializeSecurityDescriptor(&new_sd, SECURITY_DESCRIPTOR_REVISION) &&
                SetSecurityDescriptorDacl(&new_sd, TRUE, new_dacl, FALSE)) {
                SECURITY_DESCRIPTOR_CONTROL ctrl{};
                DWORD rev = 0;
                if (psd != nullptr && GetSecurityDescriptorControl(psd, &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
                    SetSecurityDescriptorControl(&new_sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
                }
                (void)SetKernelObjectSecurity(hdir, DACL_SECURITY_INFORMATION, &new_sd);
            }
            LocalFree(new_dacl);
        }
        if (psd != nullptr) LocalFree(psd);
    }
    CloseHandle(hdir);
    LocalFree(psid);
}

bool MxcFfiRuntime::GrantDirectoryAccessToSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8,
    bool allow_write,
    std::vector<std::string>* out_ancestor_dirs_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return false;
    }

    auto grant_leaf = [&](const std::filesystem::path& leaf_path) -> bool {
        PSID psid = nullptr;
        const std::wstring wsid = Utf8ToWide(sid_utf8);
        if (!ConvertStringSidToSidW(wsid.c_str(), &psid) || psid == nullptr) {
            return false;
        }

        std::wstring wdir = leaf_path.wstring();
        PACL old_dacl = nullptr;
        PSECURITY_DESCRIPTOR psd = nullptr;
        DWORD rc = GetNamedSecurityInfoW(
            wdir.c_str(),
            SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            &old_dacl,
            nullptr,
            &psd);
        if (rc != ERROR_SUCCESS) {
            LocalFree(psid);
            return false;
        }

        EXPLICIT_ACCESSW ea{};
        ea.grfAccessPermissions = allow_write
            ? (FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE)
            : (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE);
        ea.grfAccessMode = GRANT_ACCESS;
        ea.grfInheritance = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = static_cast<LPWSTR>(psid);

        PACL new_dacl = nullptr;
        rc = SetEntriesInAclW(1, &ea, old_dacl, &new_dacl);
        if (rc == ERROR_SUCCESS && new_dacl != nullptr) {
            SECURITY_INFORMATION sec_info = DACL_SECURITY_INFORMATION;
            SECURITY_DESCRIPTOR_CONTROL ctrl{};
            DWORD rev = 0;
            if (psd != nullptr && GetSecurityDescriptorControl(psd, &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
                sec_info |= PROTECTED_DACL_SECURITY_INFORMATION;
            }
            rc = SetNamedSecurityInfoW(
                wdir.data(),
                SE_FILE_OBJECT,
                sec_info,
                nullptr,
                nullptr,
                new_dacl,
                nullptr);
            LocalFree(new_dacl);
        }

        if (psd != nullptr) LocalFree(psd);
        LocalFree(psid);
        return rc == ERROR_SUCCESS;
    };

    auto grant_ancestors = [&](const std::filesystem::path& start_leaf) {
        std::error_code ec;
        std::filesystem::path cur = start_leaf.parent_path();
        const std::filesystem::path root = start_leaf.root_path();
        while (!cur.empty() && cur != root && cur != cur.parent_path()) {
            if (std::filesystem::exists(cur, ec)) {
                const std::string anc_utf8 = WideToUtf8(cur.wstring());
                if (GrantSingleFolderTraverseToSid(anc_utf8, sid_utf8) && out_ancestor_dirs_utf8 != nullptr) {
                    if (std::find(out_ancestor_dirs_utf8->begin(), out_ancestor_dirs_utf8->end(), anc_utf8) ==
                        out_ancestor_dirs_utf8->end()) {
                        out_ancestor_dirs_utf8->push_back(anc_utf8);
                    }
                }
            }
            cur = cur.parent_path();
        }
    };

    std::error_code ec;
    const std::filesystem::path raw_p = std::filesystem::path(Utf8ToWide(dir_utf8)).lexically_normal();
    if (!grant_leaf(raw_p)) {
        return false;
    }
    grant_ancestors(raw_p);

    const std::filesystem::path canon_p = std::filesystem::weakly_canonical(raw_p, ec);
    if (!ec && !canon_p.empty() && canon_p != raw_p) {
        if (grant_leaf(canon_p) && out_ancestor_dirs_utf8 != nullptr) {
            const std::string canon_utf8 = WideToUtf8(canon_p.wstring());
            if (std::find(out_ancestor_dirs_utf8->begin(), out_ancestor_dirs_utf8->end(), canon_utf8) ==
                out_ancestor_dirs_utf8->end()) {
                out_ancestor_dirs_utf8->push_back(canon_utf8);
            }
        }
        grant_ancestors(canon_p);
    }
    return true;
}

void MxcFfiRuntime::RevokeDirectoryAccessForSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return;
    }

    PSID psid = nullptr;
    const std::wstring wsid = Utf8ToWide(sid_utf8);
    if (!ConvertStringSidToSidW(wsid.c_str(), &psid) || psid == nullptr) {
        return;
    }

    std::wstring wdir = Utf8ToWide(dir_utf8);
    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR psd = nullptr;
    if (GetNamedSecurityInfoW(
            wdir.c_str(),
            SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            &old_dacl,
            nullptr,
            &psd) == ERROR_SUCCESS) {
        EXPLICIT_ACCESSW ea{};
        ea.grfAccessPermissions = GENERIC_ALL;
        ea.grfAccessMode = REVOKE_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = static_cast<LPWSTR>(psid);

        PACL new_dacl = nullptr;
        if (SetEntriesInAclW(1, &ea, old_dacl, &new_dacl) == ERROR_SUCCESS && new_dacl != nullptr) {
            SECURITY_INFORMATION sec_info = DACL_SECURITY_INFORMATION;
            SECURITY_DESCRIPTOR_CONTROL ctrl{};
            DWORD rev = 0;
            if (psd != nullptr && GetSecurityDescriptorControl(psd, &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
                sec_info |= PROTECTED_DACL_SECURITY_INFORMATION;
            }
            (void)SetNamedSecurityInfoW(
                wdir.data(),
                SE_FILE_OBJECT,
                sec_info,
                nullptr,
                nullptr,
                new_dacl,
                nullptr);
            LocalFree(new_dacl);
        }
        if (psd != nullptr) LocalFree(psd);
    }
    LocalFree(psid);
}

void MxcFfiRuntime::PersistActiveSeatForFailSafe(
    std::string_view sandbox_id,
    std::string_view agent_sid,
    std::string_view exchange_dir_utf8,
    const std::vector<std::string>& mounted_dirs_utf8,
    const std::vector<std::string>& ancestor_dirs_utf8,
    std::uint32_t session_id) noexcept {
    try {
        std::vector<core::JsonValue> mounts;
        mounts.reserve(mounted_dirs_utf8.size());
        for (const auto& m : mounted_dirs_utf8) {
            mounts.push_back(core::JsonValue::MakeString(m));
        }
        std::vector<core::JsonValue> ancestors;
        ancestors.reserve(ancestor_dirs_utf8.size());
        for (const auto& a : ancestor_dirs_utf8) {
            ancestors.push_back(core::JsonValue::MakeString(a));
        }
        core::JsonValue obj = core::JsonValue::MakeObject({
            {"owner_pid", core::JsonValue::MakeInt(static_cast<std::int64_t>(GetCurrentProcessId()))},
            {"session_id", core::JsonValue::MakeInt(static_cast<std::int64_t>(session_id))},
            {"sandbox_id", core::JsonValue::MakeString(sandbox_id)},
            {"agent_sid", core::JsonValue::MakeString(agent_sid)},
            {"exchange_dir", core::JsonValue::MakeString(exchange_dir_utf8)},
            {"mounts", core::JsonValue::MakeArray(std::move(mounts))},
            {"ancestors", core::JsonValue::MakeArray(std::move(ancestors))},
        });
        std::ofstream out(GetActiveSeatBackupPath(), std::ios::out | std::ios::trunc);
        if (out) {
            out << core::McpProtocol::SerializeJson(obj) << '\n';
        }
    } catch (...) {
    }
}

namespace {

bool IsOwnerProcessAlive(DWORD pid) noexcept {
    if (pid == 0) {
        return false;
    }
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (h != nullptr) {
        const bool alive = (WaitForSingleObject(h, 0) == WAIT_TIMEOUT);
        CloseHandle(h);
        return alive;
    }
    if (GetLastError() == ERROR_ACCESS_DENIED) {
        HANDLE hq = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hq != nullptr) {
            DWORD code = 0;
            const bool alive = GetExitCodeProcess(hq, &code) && code == STILL_ACTIVE;
            CloseHandle(hq);
            return alive;
        }
        return true;
    }
    return false;
}

DWORD ResolveSeatOwnerPid(const core::JsonValue& doc) noexcept {
    const auto explicit_pid = static_cast<DWORD>(std::max<std::int64_t>(0, doc.GetInt("owner_pid", 0)));
    if (explicit_pid != 0) {
        return explicit_pid;
    }
    // Also support legacy active_agent_seat.bak files where exchange_dir ends with `seat_<pid>_<tick>`
    const std::string ex = doc.GetString("exchange_dir");
    if (const auto pos = ex.rfind("seat_"); pos != std::string::npos) {
        const std::string rest = ex.substr(pos + 5U);
        if (const auto us = rest.find('_'); us != std::string::npos && us > 0) {
            const unsigned long parsed = std::strtoul(rest.substr(0, us).c_str(), nullptr, 10);
            if (parsed > 0 && parsed <= 0xFFFFFFFFUL) {
                return static_cast<DWORD>(parsed);
            }
        }
    }
    return 0;
}

} // namespace

void MxcFfiRuntime::ClearPersistedSeatFailSafe() noexcept {
    std::error_code ec;
    const auto bak = GetActiveSeatBackupPath();
    if (!std::filesystem::exists(bak, ec)) {
        return;
    }
    std::string content;
    {
        std::ifstream in(bak, std::ios::in);
        std::getline(in, content);
    }
    if (const auto doc = core::McpProtocol::ParseJson(content); doc && doc->IsObject()) {
        const DWORD owner_pid = ResolveSeatOwnerPid(*doc);
        if (owner_pid != 0 && owner_pid != GetCurrentProcessId() && IsOwnerProcessAlive(owner_pid)) {
            return;
        }
    }
    std::filesystem::remove(bak, ec);
}

void MxcFfiRuntime::RecoverStaleAgentSeatOnStartup() noexcept {
    std::error_code ec;
    const auto bak = GetActiveSeatBackupPath();
    if (!std::filesystem::exists(bak, ec)) {
        return;
    }

    std::string content;
    {
        std::ifstream in(bak, std::ios::in);
        std::getline(in, content);
    }
    const auto doc = core::McpProtocol::ParseJson(content);
    if (doc && doc->IsObject()) {
        const DWORD owner_pid = ResolveSeatOwnerPid(*doc);
        if (owner_pid != 0 && owner_pid != GetCurrentProcessId() && IsOwnerProcessAlive(owner_pid)) {
            // Another live broker currently owns this active seat — NEVER tear it down!
            return;
        }

        const std::string sandbox_id = doc->GetString("sandbox_id");
        const std::string agent_sid = doc->GetString("agent_sid");
        const std::string exchange_dir = doc->GetString("exchange_dir");
        const auto mounts = doc->GetStringArray("mounts");
        const auto ancestors = doc->GetStringArray("ancestors");

        if (!sandbox_id.empty()) {
            MxcFfiRuntime mxc;
            mxc.StopAndDeprovisionSession(sandbox_id);
        }
        for (const auto& m : mounts) {
            RevokeDirectoryAccessForSid(m, agent_sid);
        }
        for (const auto& a : ancestors) {
            RevokeSingleFolderAccessForSid(a, agent_sid);
        }
        if (!exchange_dir.empty()) {
            std::filesystem::remove_all(Utf8ToWide(exchange_dir), ec);
        }
    }
    std::filesystem::remove(bak, ec);
}

bool MxcFfiRuntime::QueryLiveExternalSeat(ExternalSeatMirrorInfo& out_info) noexcept {
    out_info = {};
    std::error_code ec;
    const auto bak = GetActiveSeatBackupPath();
    if (!std::filesystem::exists(bak, ec)) {
        return false;
    }

    std::string content;
    {
        std::ifstream in(bak, std::ios::in);
        std::getline(in, content);
    }
    const auto doc = core::McpProtocol::ParseJson(content);
    if (!doc || !doc->IsObject()) {
        return false;
    }

    const DWORD owner_pid = ResolveSeatOwnerPid(*doc);
    if (owner_pid == 0 || owner_pid == GetCurrentProcessId() || !IsOwnerProcessAlive(owner_pid)) {
        return false;
    }

    const std::string exchange_dir = doc->GetString("exchange_dir");
    if (exchange_dir.empty() || !std::filesystem::exists(Utf8ToWide(exchange_dir), ec)) {
        return false;
    }

    out_info.owner_pid = owner_pid;
    out_info.session_id = static_cast<std::uint32_t>(std::max<std::int64_t>(0, doc->GetInt("session_id", 0)));
    out_info.sandbox_id = doc->GetString("sandbox_id");
    out_info.agent_sid = doc->GetString("agent_sid");
    out_info.exchange_dir_utf8 = exchange_dir;
    return true;
}

} // namespace peek::platform
