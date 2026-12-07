#pragma once

#include "core/agent_seat_model.hpp"
#include "core/agent_seat_shared.hpp"
#include "core/mcp_protocol.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <functional>

namespace isodesk::ui {

using PipFrameViewConsumerFn = std::move_only_function<void(const core::FrameViewDescriptor& view)>;

// Narrow host port for Picture-in-Picture UI (`src/AGENTS.md` §2.3): decouples `ui/` from `host/` Broker & MXC.
class PipController {
public:
    virtual ~PipController() = default;

    [[nodiscard]] virtual core::AgentSeatStatusSnapshot GetStatusSnapshot() const = 0;
    [[nodiscard]] virtual bool IsAwaitingHumanHelp() const noexcept = 0;
    [[nodiscard]] virtual bool IsAiPausedByHuman() const noexcept = 0;

    virtual void SetAiPausedByHuman(bool paused) noexcept = 0;
    virtual void CompleteHumanHelp(bool cancelled) noexcept = 0;
    virtual void SetPipStreamingFps(std::uint32_t target_fps) noexcept = 0;
    virtual void RequestImmediateFrameRefreshAsync() = 0;
    virtual void ReleaseSeatAsync() = 0;
    virtual void ForwardHumanInputAsync(const core::JsonValue& input_cmd) = 0;

    [[nodiscard]] virtual bool ViewLatestFrameIfUpdated(
        std::uint64_t& in_out_epoch,
        std::uint64_t& in_out_seq,
        core::PxPoint& out_last_action,
        std::uint64_t& out_last_action_seq,
        PipFrameViewConsumerFn consumer) = 0;
};

} // namespace isodesk::ui
