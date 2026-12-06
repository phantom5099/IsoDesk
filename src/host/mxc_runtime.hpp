#pragma once

#include "core/error.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace isodesk::host {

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
    void Reset() noexcept;

private:
    void* raw_{nullptr};
    void (*free_fn_)(void*){nullptr};
    int (*kill_fn_)(void*){nullptr};
    int (*try_wait_fn_)(void*, std::int32_t*, std::int32_t*, std::int32_t*){nullptr};
};

class MxcRuntime {
public:
    MxcRuntime() = default;
    ~MxcRuntime() = default;

    MxcRuntime(const MxcRuntime&) = delete;
    MxcRuntime& operator=(const MxcRuntime&) = delete;

    [[nodiscard]] bool EnsureLoaded() noexcept;
    [[nodiscard]] bool IsIsolationSessionAvailable() noexcept;

    [[nodiscard]] core::Result<MxcProvisionInfo> ProvisionIsolationSession();
    [[nodiscard]] core::Status StartSession(std::string_view sandbox_id);
    [[nodiscard]] core::Result<MxcProcessHandle> SpawnWorkerInSession(
        std::string_view sandbox_id,
        std::string_view command_line_utf8);
    void StopAndDeprovisionSession(std::string_view sandbox_id) noexcept;

private:
    win32::UniqueModule dll_;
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

} // namespace isodesk::host
