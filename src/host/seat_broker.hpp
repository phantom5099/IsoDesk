#pragma once

#include "core/agent_seat_model.hpp"
#include "core/error.hpp"
#include "core/mcp_protocol.hpp"
#include "core/tool_registry.hpp"
#include "host/host_tools.hpp"
#include "host/mxc_runtime.hpp"
#include "win32/frame_ring.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace isodesk::host {

class SeatBroker final : public core::ToolExecutionSink, public HostSeatController {
public:
    explicit SeatBroker(ToolRegistryBuilderFn registry_builder);
    ~SeatBroker() override;

    SeatBroker(const SeatBroker&) = delete;
    SeatBroker& operator=(const SeatBroker&) = delete;

    [[nodiscard]] bool StartServer(HWND notify_hwnd, UINT notify_msg) noexcept;
    void StopServer() noexcept;

    [[nodiscard]] core::McpToolCallResult HandleToolCall(
        std::string_view tool_name,
        const core::JsonValue& arguments);

    [[nodiscard]] core::Result<core::JsonValue> InvokeWorkerOp(
        std::string_view op_name,
        core::JsonValue req) override;

    [[nodiscard]] core::McpToolCallResult EnsureSeatTool(
        std::string_view preferred_backend,
        const std::vector<std::string>& mount_paths,
        std::string_view resolution) override;
    [[nodiscard]] core::McpToolCallResult ReleaseSeatTool() override;
    [[nodiscard]] core::McpToolCallResult RequestHumanHelpTool(
        std::string_view reason,
        std::int64_t timeout_sec) override;

    [[nodiscard]] core::AgentSeatStatusSnapshot GetStatusSnapshot() const;
    [[nodiscard]] std::uint32_t ActiveMirrorOwnerPid() const noexcept {
        return mirror_owner_pid_.load(std::memory_order_acquire);
    }

    void SetPipStreamingFps(std::uint32_t target_fps) noexcept;
    [[nodiscard]] bool ViewLatestFrameIfUpdated(
        std::uint64_t& in_out_epoch,
        std::uint64_t& in_out_seq,
        core::PxPoint& out_last_action,
        std::uint64_t& out_last_action_seq,
        win32::FrameViewConsumerFn consumer) const;

    void SetAiPausedByHuman(bool paused) noexcept;
    [[nodiscard]] bool IsAiPausedByHuman() const noexcept;
    [[nodiscard]] bool IsAwaitingHumanHelp() const noexcept;
    void CompleteHumanHelp(bool cancelled = false) noexcept;
    void ForwardHumanInputAsync(const core::JsonValue& input_cmd);
    void RequestImmediateFrameRefreshAsync();
    void ReleaseSeatAsync();
    void PollExternalSeatMirror() noexcept;

private:
    struct ManagedTask {
        std::atomic<bool> done{false};
        std::thread worker;
    };

    void LaunchBackgroundTask(std::move_only_function<void()> fn);
    void ReapFinishedTasksLocked();
    void AcceptLoop();
    void HandleClientPipe(win32::UniqueHandle client_pipe);
    void NotifyUi() const noexcept;

    [[nodiscard]] bool IsWorkerProcessAliveLocked() const noexcept;
    [[nodiscard]] core::Status EnsureSeatLocked(
        std::string_view preferred_backend,
        const std::vector<std::string>& mount_paths,
        std::string_view resolution = {});
    void TeardownSeatLocked() noexcept;
    [[nodiscard]] core::Result<core::JsonValue> CallWorkerRpcLocked(const core::JsonValue& req);

    core::ToolRegistry tool_registry_;

    HWND notify_hwnd_{nullptr};
    UINT notify_msg_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> accepting_tasks_{true};
    std::wstring broker_pipe_name_;
    std::thread accept_thread_;

    std::mutex bg_tasks_mutex_;
    std::vector<std::unique_ptr<ManagedTask>> bg_tasks_;
    std::vector<HANDLE> active_client_pipes_;

    mutable std::mutex status_mutex_;
    core::AgentSeatStatusSnapshot status_{};

    std::mutex worker_rpc_mutex_;
    MxcRuntime mxc_;
    MxcProvisionInfo prov_info_{};
    MxcProcessHandle mxc_worker_proc_;
    win32::UniqueHandle fallback_worker_proc_;
    win32::UniqueHandle worker_pipe_;
    win32::FileBackedFrameRing frame_ring_;
    std::string exchange_dir_utf8_;
    std::string screen_mode_utf8_{"unknown"};
    std::vector<std::string> granted_mount_dirs_;
    std::vector<std::string> granted_ancestor_dirs_;
    std::vector<std::string> user_mounted_dirs_;
    bool seat_live_{false};
    bool mirror_mode_{false};
    std::atomic<std::uint32_t> mirror_owner_pid_{0};
    std::atomic<std::uint32_t> desired_pip_fps_{0};

    mutable std::mutex human_mutex_;
    std::condition_variable human_cv_;
    bool awaiting_human_{false};
    bool ai_paused_by_human_{false};
    bool human_completed_{false};
    bool human_cancelled_{false};
};

} // namespace isodesk::host
