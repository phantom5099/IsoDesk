#pragma once

#include "core/agent_seat_model.hpp"
#include "core/error.hpp"
#include "core/mcp_protocol.hpp"
#include "platform/agent_ipc.hpp"
#include "platform/mxc_ffi_loader.hpp"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace peek::platform {

class AgentSeatBroker {
public:
    AgentSeatBroker() = default;
    ~AgentSeatBroker();

    AgentSeatBroker(const AgentSeatBroker&) = delete;
    AgentSeatBroker& operator=(const AgentSeatBroker&) = delete;

    // Starts the Named Pipe MCP Broker listener (0% idle CPU, zero session created until requested).
    [[nodiscard]] bool StartServer(HWND notify_hwnd, UINT notify_msg) noexcept;
    void StopServer() noexcept;

    // Executes one MCP tool call (`desktop_seat_ensure`, `desktop_observe`, etc.). Thread-safe.
    [[nodiscard]] core::McpToolCallResult HandleToolCall(
        std::string_view tool_name,
        const core::JsonValue& arguments);

    // UI Thread accessors for BottomDock status pill & AgentPipCard
    [[nodiscard]] core::AgentSeatStatusSnapshot GetStatusSnapshot() const;
    [[nodiscard]] FileBackedFrameRing& FrameRing() noexcept { return frame_ring_; }
    [[nodiscard]] const FileBackedFrameRing& FrameRing() const noexcept { return frame_ring_; }

    // Human-in-the-Loop & PiP controls invoked from AgentPipCard UI
    void SetPipStreamingActive(bool active) noexcept;
    void SetAiPausedByHuman(bool paused) noexcept;
    [[nodiscard]] bool IsAiPausedByHuman() const noexcept;
    [[nodiscard]] bool IsAwaitingHumanHelp() const noexcept;
    void CompleteHumanHelp(bool cancelled = false) noexcept;
    void ForwardHumanInputAsync(const core::JsonValue& input_cmd);
    void RequestImmediateFrameRefreshAsync();
    void ReleaseSeatAsync();
    void PollExternalSeatMirror() noexcept;

    // Crash / exit fail-safe
    static void ShutdownGlobalFailSafe() noexcept;

private:
    void AcceptLoop();
    void HandleClientPipe(UniqueHandle client_pipe);
    void NotifyUi() const noexcept;

    [[nodiscard]] core::Status EnsureSeatLocked(
        std::string_view preferred_backend,
        const std::vector<std::string>& mount_paths,
        std::string_view resolution = {});
    void TeardownSeatLocked() noexcept;
    [[nodiscard]] core::Result<core::JsonValue> CallWorkerRpcLocked(const core::JsonValue& req);

    HWND notify_hwnd_{nullptr};
    UINT notify_msg_{0};
    std::atomic<bool> running_{false};
    std::wstring broker_pipe_name_;
    std::thread accept_thread_;

    mutable std::mutex status_mutex_;
    core::AgentSeatStatusSnapshot status_{};

    std::mutex worker_rpc_mutex_;
    MxcFfiRuntime mxc_;
    MxcProvisionInfo prov_info_{};
    MxcProcessHandle mxc_worker_proc_;
    UniqueHandle fallback_worker_proc_;
    UniqueHandle worker_pipe_;
    FileBackedFrameRing frame_ring_;
    std::string exchange_dir_utf8_;
    std::vector<std::string> granted_mount_dirs_;
    std::vector<std::string> granted_ancestor_dirs_;
    bool seat_live_{false};
    bool mirror_mode_{false};
    std::uint32_t mirror_owner_pid_{0};

    mutable std::mutex human_mutex_;
    std::condition_variable human_cv_;
    bool awaiting_human_{false};
    bool ai_paused_by_human_{false};
    bool human_completed_{false};
    bool human_cancelled_{false};
};

} // namespace peek::platform
