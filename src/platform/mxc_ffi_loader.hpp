#pragma once

#include "core/error.hpp"
#include "platform/win32_raii.hpp"

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace peek::platform {

struct MxcProvisionInfo {
    std::string sandbox_id;
    std::string agent_user_name;
    std::string agent_user_sid;
    std::string ephemeral_workspace_path;
};

class MxcProcessHandle {
public:
    MxcProcessHandle() = default;
    MxcProcessHandle(
        void* raw_sandbox,
        void (*free_fn)(void*),
        int (*kill_fn)(void*),
        int (*try_wait_fn)(void*, std::int32_t*, std::int32_t*, std::int32_t*)) noexcept;
    ~MxcProcessHandle();

    MxcProcessHandle(const MxcProcessHandle&) = delete;
    MxcProcessHandle& operator=(const MxcProcessHandle&) = delete;
    MxcProcessHandle(MxcProcessHandle&& other) noexcept;
    MxcProcessHandle& operator=(MxcProcessHandle&& other) noexcept;

    [[nodiscard]] explicit operator bool() const noexcept { return raw_ != nullptr; }
    [[nodiscard]] bool IsRunning() const noexcept;
    void Terminate() noexcept;
    void Reset() noexcept;

private:
    void* raw_{nullptr};
    void (*free_fn_)(void*){nullptr};
    int (*kill_fn_)(void*){nullptr};
    int (*try_wait_fn_)(void*, std::int32_t*, std::int32_t*, std::int32_t*){nullptr};
};

struct ExternalSeatMirrorInfo {
    std::uint32_t owner_pid{0};
    std::uint32_t session_id{0};
    std::string sandbox_id;
    std::string agent_sid;
    std::string exchange_dir_utf8;
};

class MxcFfiRuntime {
public:
    MxcFfiRuntime() = default;
    ~MxcFfiRuntime();

    MxcFfiRuntime(const MxcFfiRuntime&) = delete;
    MxcFfiRuntime& operator=(const MxcFfiRuntime&) = delete;

    // Attempts to load sibling `mxc_ffi.dll` next to the current executable.
    [[nodiscard]] bool EnsureLoaded() noexcept;
    [[nodiscard]] bool IsLoaded() const noexcept { return dll_ != nullptr; }
    [[nodiscard]] bool IsIsolationSessionAvailable() noexcept;

    [[nodiscard]] core::Result<MxcProvisionInfo> ProvisionIsolationSession();
    [[nodiscard]] core::Status StartSession(std::string_view sandbox_id);
    [[nodiscard]] core::Result<MxcProcessHandle> SpawnWorkerInSession(
        std::string_view sandbox_id,
        std::string_view command_line_utf8);
    void StopAndDeprovisionSession(std::string_view sandbox_id) noexcept;

    // Grants or revokes explicit NTFS Modify/ReadExecute permissions for `sid_utf8` on `dir_utf8`,
    // plus non-inheriting ("this folder only") traverse/read-attributes ACEs on strict ancestor folders
    // so Java NIO `Path.toRealPath()`, `WatchService`, Node `realpath`, and Rust `canonicalize` succeed.
    static bool GrantDirectoryAccessToSid(
        std::string_view dir_utf8,
        std::string_view sid_utf8,
        bool allow_write,
        std::vector<std::string>* out_ancestor_dirs_utf8 = nullptr) noexcept;
    static bool GrantSingleFolderTraverseToSid(std::string_view dir_utf8, std::string_view sid_utf8) noexcept;
    static void RevokeSingleFolderAccessForSid(std::string_view dir_utf8, std::string_view sid_utf8) noexcept;
    static void RevokeDirectoryAccessForSid(std::string_view dir_utf8, std::string_view sid_utf8) noexcept;

    // Crash / hard-kill persistence for IsoDeskGuard.exe, startup recovery & cross-process PiP mirroring.
    static void PersistActiveSeatForFailSafe(
        std::string_view sandbox_id,
        std::string_view agent_sid,
        std::string_view exchange_dir_utf8,
        const std::vector<std::string>& mounted_dirs_utf8,
        const std::vector<std::string>& ancestor_dirs_utf8 = {},
        std::uint32_t session_id = 0) noexcept;
    static void ClearPersistedSeatFailSafe() noexcept;
    static void RecoverStaleAgentSeatOnStartup() noexcept;
    [[nodiscard]] static bool QueryLiveExternalSeat(ExternalSeatMirrorInfo& out_info) noexcept;

private:
    HMODULE dll_{nullptr};
    const char* (*fn_version_)(){nullptr};
    char* (*fn_avail_backends_)(){nullptr};
    void (*fn_str_free_)(void*){nullptr};
    void (*fn_err_free_)(void*){nullptr};
    std::int32_t (*fn_run_state_aware_)(const char*, std::int32_t, std::int32_t, void*){nullptr};
    void (*fn_state_result_free_)(void*){nullptr};
    std::int32_t (*fn_exec_state_aware_)(const char*, std::int32_t, void**, void*){nullptr};
    std::int32_t (*fn_take_stdio_)(void*, void*){nullptr};
    void (*fn_close_pipe_)(std::intptr_t){nullptr};
    std::int32_t (*fn_try_wait_)(void*, std::int32_t*, std::int32_t*, std::int32_t*){nullptr};
    std::int32_t (*fn_kill_)(void*){nullptr};
    void (*fn_sandbox_free_)(void*){nullptr};
};

} // namespace peek::platform
