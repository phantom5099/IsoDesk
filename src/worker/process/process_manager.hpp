#pragma once

#include "core/agent_seat_model.hpp"
#include "core/mcp_protocol.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace isodesk::worker {

using WindowEnumCallback = std::function<std::vector<core::AgentWindowSummary>()>;
using WindowAlignCallback = std::function<void(HWND)>;

class ProcessManager {
public:
    void Initialize(
        std::string_view profile_dir_utf8,
        std::string_view gl_frame_path_utf8,
        bool host_fallback_mode) noexcept;

    [[nodiscard]] static std::string BuildIsolatedAppArgs(
        std::string_view executable_utf8,
        std::string_view raw_args_utf8,
        std::string_view profile_root_utf8,
        bool isolate_profile);

    [[nodiscard]] core::JsonValue LaunchApp(
        const core::JsonValue& req,
        const WindowEnumCallback& enum_windows,
        const WindowAlignCallback& align_window);

    [[nodiscard]] core::JsonValue RunCommand(const core::JsonValue& req);

    [[nodiscard]] core::JsonValue ManageProcess(
        const core::JsonValue& req,
        std::span<const core::AgentWindowSummary> current_windows);

    [[nodiscard]] const std::unordered_set<DWORD>& TrackedPids() const noexcept { return tracked_pids_; }
    [[nodiscard]] HWND LastLaunchedHwnd() const noexcept { return last_launched_hwnd_; }

private:
    bool host_fallback_mode_{false};
    std::string profile_dir_utf8_;
    win32::UniqueHandle job_handle_;
    std::unordered_set<DWORD> tracked_pids_;
    HWND last_launched_hwnd_{nullptr};
};

} // namespace isodesk::worker
