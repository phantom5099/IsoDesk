#pragma once

#include "core/agent_seat_model.hpp"
#include "core/mcp_protocol.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <vector>

namespace isodesk::ui {

// Narrow host port for Picture-in-Picture UI (`src/AGENTS.md` §2.3): decouples `ui/` from `host/` Broker & MXC.
class PipController {
public:
    virtual ~PipController() = default;

    [[nodiscard]] virtual core::AgentSeatStatusSnapshot GetStatusSnapshot() const = 0;
    [[nodiscard]] virtual bool IsAwaitingHumanHelp() const noexcept = 0;
    [[nodiscard]] virtual bool IsAiPausedByHuman() const noexcept = 0;

    virtual void SetAiPausedByHuman(bool paused) noexcept = 0;
    virtual void CompleteHumanHelp(bool cancelled) noexcept = 0;
    virtual void SetPipStreamingActive(bool active) noexcept = 0;
    virtual void RequestImmediateFrameRefreshAsync() = 0;
    virtual void ReleaseSeatAsync() = 0;
    virtual void ForwardHumanInputAsync(const core::JsonValue& input_cmd) = 0;

    [[nodiscard]] virtual bool ReadLatestFrameIfUpdated(
        std::uint64_t& in_out_seq,
        std::uint32_t& out_width,
        std::uint32_t& out_height,
        std::vector<std::uint8_t>& out_bgra,
        core::PxPoint& out_last_action,
        std::uint64_t& out_last_action_seq) const = 0;
};

} // namespace isodesk::ui
