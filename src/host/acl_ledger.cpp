#include "host/acl_ledger.hpp"

#include "core/mcp_protocol.hpp"
#include "host/mxc_runtime.hpp"
#include "win32/utf8.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>
#include <aclapi.h>
#include <knownfolders.h>
#include <sddl.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <utility>

namespace isodesk::host {

namespace {

std::filesystem::path GetActiveSeatBackupPath() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        win32::UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"IsoDesk";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"active_agent_seat.bak";
    }
    return L"active_agent_seat.bak";
}

void AppendUnique(std::vector<std::string>& vec, std::string val) {
    if (!val.empty() && std::find(vec.begin(), vec.end(), val) == vec.end()) {
        vec.push_back(std::move(val));
    }
}

bool IsOwnerProcessAlive(DWORD pid) noexcept {
    if (pid == 0) {
        return false;
    }
    win32::UniqueHandle h(OpenProcess(SYNCHRONIZE, FALSE, pid));
    if (h) {
        return WaitForSingleObject(h.get(), 0) == WAIT_TIMEOUT;
    }
    if (GetLastError() == ERROR_ACCESS_DENIED) {
        win32::UniqueHandle hq(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
        if (hq) {
            DWORD code = 0;
            return GetExitCodeProcess(hq.get(), &code) && code == STILL_ACTIVE;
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

void AclLedger::CollectMountAndAncestorTargets(
    std::string_view dir_utf8,
    std::vector<std::string>& in_out_mounts,
    std::vector<std::string>& in_out_ancestors) {
    if (dir_utf8.empty()) {
        return;
    }
    auto collect_ancestors = [&](const std::filesystem::path& leaf) {
        std::error_code ec;
        std::filesystem::path cur = leaf.parent_path();
        const std::filesystem::path root = leaf.root_path();
        while (!cur.empty() && cur != root && cur != cur.parent_path()) {
            if (std::filesystem::exists(cur, ec)) {
                AppendUnique(in_out_ancestors, win32::WideToUtf8(cur.wstring()));
            }
            cur = cur.parent_path();
        }
    };

    std::error_code ec;
    const std::filesystem::path raw_p = std::filesystem::path(win32::Utf8ToWide(dir_utf8)).lexically_normal();
    AppendUnique(in_out_mounts, win32::WideToUtf8(raw_p.wstring()));
    collect_ancestors(raw_p);

    const std::filesystem::path canon_p = std::filesystem::weakly_canonical(raw_p, ec);
    if (!ec && !canon_p.empty() && canon_p != raw_p) {
        AppendUnique(in_out_mounts, win32::WideToUtf8(canon_p.wstring()));
        collect_ancestors(canon_p);
    }
}

bool AclLedger::GrantSingleFolderTraverseToSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return false;
    }

    PSID raw_sid = nullptr;
    const std::wstring wsid = win32::Utf8ToWide(sid_utf8);
    if (!ConvertStringSidToSidW(wsid.c_str(), &raw_sid) || raw_sid == nullptr) {
        return false;
    }
    win32::UniqueLocalMem<void> psid(raw_sid);

    const std::wstring wdir = win32::Utf8ToWide(dir_utf8);
    win32::UniqueHandle hdir(CreateFileW(
        wdir.c_str(),
        READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr));
    if (!hdir) {
        return false;
    }

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR raw_sd = nullptr;
    if (GetSecurityInfo(
            hdir.get(),
            SE_KERNEL_OBJECT,
            DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            &old_dacl,
            nullptr,
            &raw_sd) != ERROR_SUCCESS) {
        return false;
    }
    win32::UniqueLocalMem<void> psd(raw_sd);

    // Do not overwrite an existing explicit ACE for `psid` (e.g., if an ancestor was itself mounted RW).
    if (old_dacl != nullptr) {
        ACL_SIZE_INFORMATION acl_info{};
        if (GetAclInformation(old_dacl, &acl_info, sizeof(acl_info), AclSizeInformation)) {
            for (DWORD i = 0; i < acl_info.AceCount; ++i) {
                void* ace_ptr = nullptr;
                if (GetAce(old_dacl, i, &ace_ptr) && ace_ptr != nullptr) {
                    const auto* hdr = static_cast<const ACE_HEADER*>(ace_ptr);
                    if ((hdr->AceFlags & INHERITED_ACE) == 0 && hdr->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                        const auto* allow_ace = static_cast<const ACCESS_ALLOWED_ACE*>(ace_ptr);
                        if (EqualSid(psid.get(), const_cast<SID*>(reinterpret_cast<const SID*>(&allow_ace->SidStart)))) {
                            return false;
                        }
                    }
                }
            }
        }
    }

    // Write a non-inheriting single-inode DACL via `SetKernelObjectSecurity` to avoid O(N) subtree walks.
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions =
        FILE_TRAVERSE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(psid.get());

    PACL raw_new_dacl = nullptr;
    if (SetEntriesInAclW(1, &ea, old_dacl, &raw_new_dacl) != ERROR_SUCCESS || raw_new_dacl == nullptr) {
        return false;
    }
    win32::UniqueLocalMem<ACL> new_dacl(raw_new_dacl);

    SECURITY_DESCRIPTOR new_sd{};
    if (!InitializeSecurityDescriptor(&new_sd, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&new_sd, TRUE, new_dacl.get(), FALSE)) {
        return false;
    }
    SECURITY_DESCRIPTOR_CONTROL ctrl{};
    DWORD rev = 0;
    if (psd && GetSecurityDescriptorControl(psd.get(), &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
        SetSecurityDescriptorControl(&new_sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
    }
    return SetKernelObjectSecurity(hdir.get(), DACL_SECURITY_INFORMATION, &new_sd) != FALSE;
}

void AclLedger::RevokeSingleFolderAccessForSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return;
    }

    PSID raw_sid = nullptr;
    const std::wstring wsid = win32::Utf8ToWide(sid_utf8);
    if (!ConvertStringSidToSidW(wsid.c_str(), &raw_sid) || raw_sid == nullptr) {
        return;
    }
    win32::UniqueLocalMem<void> psid(raw_sid);

    const std::wstring wdir = win32::Utf8ToWide(dir_utf8);
    win32::UniqueHandle hdir(CreateFileW(
        wdir.c_str(),
        READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr));
    if (!hdir) {
        return;
    }

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR raw_sd = nullptr;
    if (GetSecurityInfo(
            hdir.get(),
            SE_KERNEL_OBJECT,
            DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            &old_dacl,
            nullptr,
            &raw_sd) != ERROR_SUCCESS) {
        return;
    }
    win32::UniqueLocalMem<void> psd(raw_sd);

    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = REVOKE_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(psid.get());

    PACL raw_new_dacl = nullptr;
    if (SetEntriesInAclW(1, &ea, old_dacl, &raw_new_dacl) == ERROR_SUCCESS && raw_new_dacl != nullptr) {
        win32::UniqueLocalMem<ACL> new_dacl(raw_new_dacl);
        SECURITY_DESCRIPTOR new_sd{};
        if (InitializeSecurityDescriptor(&new_sd, SECURITY_DESCRIPTOR_REVISION) &&
            SetSecurityDescriptorDacl(&new_sd, TRUE, new_dacl.get(), FALSE)) {
            SECURITY_DESCRIPTOR_CONTROL ctrl{};
            DWORD rev = 0;
            if (psd && GetSecurityDescriptorControl(psd.get(), &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
                SetSecurityDescriptorControl(&new_sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
            }
            (void)SetKernelObjectSecurity(hdir.get(), DACL_SECURITY_INFORMATION, &new_sd);
        }
    }
}

bool AclLedger::GrantDirectoryAccessToSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8,
    bool allow_write,
    std::vector<std::string>* out_mounted_dirs_utf8,
    std::vector<std::string>* out_ancestor_dirs_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return false;
    }

    auto grant_leaf = [&](const std::filesystem::path& leaf_path) -> bool {
        PSID raw_sid = nullptr;
        const std::wstring wsid = win32::Utf8ToWide(sid_utf8);
        if (!ConvertStringSidToSidW(wsid.c_str(), &raw_sid) || raw_sid == nullptr) {
            return false;
        }
        win32::UniqueLocalMem<void> psid(raw_sid);

        std::wstring wdir = leaf_path.wstring();
        PACL old_dacl = nullptr;
        PSECURITY_DESCRIPTOR raw_sd = nullptr;
        if (GetNamedSecurityInfoW(
                wdir.c_str(),
                SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION,
                nullptr,
                nullptr,
                &old_dacl,
                nullptr,
                &raw_sd) != ERROR_SUCCESS) {
            return false;
        }
        win32::UniqueLocalMem<void> psd(raw_sd);

        EXPLICIT_ACCESSW ea{};
        ea.grfAccessPermissions = allow_write
            ? (FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE)
            : (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE);
        ea.grfAccessMode = GRANT_ACCESS;
        ea.grfInheritance = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = static_cast<LPWSTR>(psid.get());

        PACL raw_new_dacl = nullptr;
        if (SetEntriesInAclW(1, &ea, old_dacl, &raw_new_dacl) != ERROR_SUCCESS || raw_new_dacl == nullptr) {
            return false;
        }
        win32::UniqueLocalMem<ACL> new_dacl(raw_new_dacl);

        SECURITY_INFORMATION sec_info = DACL_SECURITY_INFORMATION;
        SECURITY_DESCRIPTOR_CONTROL ctrl{};
        DWORD rev = 0;
        if (psd && GetSecurityDescriptorControl(psd.get(), &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
            sec_info |= PROTECTED_DACL_SECURITY_INFORMATION;
        }
        return SetNamedSecurityInfoW(
                   wdir.data(),
                   SE_FILE_OBJECT,
                   sec_info,
                   nullptr,
                   nullptr,
                   new_dacl.get(),
                   nullptr) == ERROR_SUCCESS;
    };

    auto grant_ancestors = [&](const std::filesystem::path& start_leaf) {
        std::error_code ec;
        std::filesystem::path cur = start_leaf.parent_path();
        const std::filesystem::path root = start_leaf.root_path();
        while (!cur.empty() && cur != root && cur != cur.parent_path()) {
            if (std::filesystem::exists(cur, ec)) {
                const std::string anc_utf8 = win32::WideToUtf8(cur.wstring());
                if (GrantSingleFolderTraverseToSid(anc_utf8, sid_utf8) && out_ancestor_dirs_utf8 != nullptr) {
                    AppendUnique(*out_ancestor_dirs_utf8, anc_utf8);
                }
            }
            cur = cur.parent_path();
        }
    };

    std::error_code ec;
    const std::filesystem::path raw_p = std::filesystem::path(win32::Utf8ToWide(dir_utf8)).lexically_normal();
    if (!grant_leaf(raw_p)) {
        return false;
    }
    if (out_mounted_dirs_utf8 != nullptr) {
        AppendUnique(*out_mounted_dirs_utf8, win32::WideToUtf8(raw_p.wstring()));
    }
    grant_ancestors(raw_p);

    const std::filesystem::path canon_p = std::filesystem::weakly_canonical(raw_p, ec);
    if (!ec && !canon_p.empty() && canon_p != raw_p) {
        if (grant_leaf(canon_p) && out_mounted_dirs_utf8 != nullptr) {
            AppendUnique(*out_mounted_dirs_utf8, win32::WideToUtf8(canon_p.wstring()));
        }
        grant_ancestors(canon_p);
    }
    return true;
}

void AclLedger::RevokeDirectoryAccessForSid(
    std::string_view dir_utf8,
    std::string_view sid_utf8) noexcept {
    if (dir_utf8.empty() || sid_utf8.empty()) {
        return;
    }

    PSID raw_sid = nullptr;
    const std::wstring wsid = win32::Utf8ToWide(sid_utf8);
    if (!ConvertStringSidToSidW(wsid.c_str(), &raw_sid) || raw_sid == nullptr) {
        return;
    }
    win32::UniqueLocalMem<void> psid(raw_sid);

    std::wstring wdir = win32::Utf8ToWide(dir_utf8);
    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR raw_sd = nullptr;
    if (GetNamedSecurityInfoW(
            wdir.c_str(),
            SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            &old_dacl,
            nullptr,
            &raw_sd) != ERROR_SUCCESS) {
        return;
    }
    win32::UniqueLocalMem<void> psd(raw_sd);

    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = REVOKE_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(psid.get());

    PACL raw_new_dacl = nullptr;
    if (SetEntriesInAclW(1, &ea, old_dacl, &raw_new_dacl) == ERROR_SUCCESS && raw_new_dacl != nullptr) {
        win32::UniqueLocalMem<ACL> new_dacl(raw_new_dacl);
        SECURITY_INFORMATION sec_info = DACL_SECURITY_INFORMATION;
        SECURITY_DESCRIPTOR_CONTROL ctrl{};
        DWORD rev = 0;
        if (psd && GetSecurityDescriptorControl(psd.get(), &ctrl, &rev) && (ctrl & SE_DACL_PROTECTED)) {
            sec_info |= PROTECTED_DACL_SECURITY_INFORMATION;
        }
        (void)SetNamedSecurityInfoW(
            wdir.data(),
            SE_FILE_OBJECT,
            sec_info,
            nullptr,
            nullptr,
            new_dacl.get(),
            nullptr);
    }
}

void AclLedger::SpawnProcessSeatGuard() noexcept {
    const std::filesystem::path guard_exe = win32::ResolveSiblingPath(L"IsoDeskGuard.exe");
    std::error_code ec;
    if (!std::filesystem::exists(guard_exe, ec)) {
        return;
    }
    const std::wstring cmd = std::format(L"\"{}\" {}", guard_exe.wstring(), GetCurrentProcessId());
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
        win32::UniqueHandle th(pi.hThread);
        win32::UniqueHandle pr(pi.hProcess);
    }
}

void AclLedger::PersistActiveSeatForFailSafe(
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
            out.flush();
        }
    } catch (...) {
    }
}

void AclLedger::ClearPersistedSeatFailSafe() noexcept {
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

void AclLedger::RecoverStaleAgentSeatOnStartup() noexcept {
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
            // Another live broker owns this active seat; never tear down a running sibling session.
            return;
        }

        const std::string sandbox_id = doc->GetString("sandbox_id");
        const std::string agent_sid = doc->GetString("agent_sid");
        const std::string exchange_dir = doc->GetString("exchange_dir");
        const auto mounts = doc->GetStringArray("mounts");
        const auto ancestors = doc->GetStringArray("ancestors");

        if (!sandbox_id.empty()) {
            MxcRuntime mxc;
            mxc.StopAndDeprovisionSession(sandbox_id);
        }
        for (const auto& m : mounts) {
            RevokeDirectoryAccessForSid(m, agent_sid);
        }
        for (const auto& a : ancestors) {
            RevokeSingleFolderAccessForSid(a, agent_sid);
        }
        if (!exchange_dir.empty()) {
            RemoveExchangeDirectoryCleanly(exchange_dir);
        }
    }
    std::filesystem::remove(bak, ec);
}

void AclLedger::RemoveExchangeDirectoryCleanly(std::string_view dir_utf8) noexcept {
    if (dir_utf8.empty()) {
        return;
    }
    const std::filesystem::path dir_path(win32::Utf8ToWide(dir_utf8));
    std::error_code ec;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (!std::filesystem::exists(dir_path, ec)) {
            return;
        }
        std::filesystem::remove_all(dir_path, ec);
        if (!std::filesystem::exists(dir_path, ec)) {
            return;
        }
        Sleep(35);
    }
}

bool AclLedger::QueryLiveExternalSeat(ExternalSeatMirrorInfo& out_info) noexcept {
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
    if (exchange_dir.empty() || !std::filesystem::exists(win32::Utf8ToWide(exchange_dir), ec)) {
        return false;
    }

    out_info.owner_pid = owner_pid;
    out_info.session_id = static_cast<std::uint32_t>(std::max<std::int64_t>(0, doc->GetInt("session_id", 0)));
    out_info.sandbox_id = doc->GetString("sandbox_id");
    out_info.agent_sid = doc->GetString("agent_sid");
    out_info.exchange_dir_utf8 = exchange_dir;
    return true;
}

} // namespace isodesk::host
