#pragma once

#include <cstddef>
#include <cstdint>

namespace peek::core {

enum class AgentSeatState : std::uint8_t {
    Stopped = 0,
    Starting = 1,
    Idle = 2,
    AgentActive = 3,
    AwaitingHuman = 4,
    HumanTakeover = 5,
    Faulted = 6,
};

enum class AgentBackendKind : std::uint8_t {
    None = 0,
    IsolationSession = 1,
    HostWindow = 2,
};

inline constexpr std::uint32_t kAgentFrameRingMagic = 0x50444652U; // "PDFR"
inline constexpr std::uint32_t kAgentFrameRingVersion = 1U;
inline constexpr std::uint32_t kAgentMaxFrameWidth = 1920U;
inline constexpr std::uint32_t kAgentMaxFrameHeight = 1080U;
inline constexpr std::uint32_t kAgentFrameSlotBytes = kAgentMaxFrameWidth * kAgentMaxFrameHeight * 4U;

// Shared POD header at offset 0 of file-backed `frame_ring.bin`.
// Slot 0 starts at offset sizeof(AgentFrameRingHeader);
// Slot 1 starts at offset sizeof(AgentFrameRingHeader) + kAgentFrameSlotBytes.
struct alignas(64) AgentFrameRingHeader {
    std::uint32_t magic{kAgentFrameRingMagic};
    std::uint32_t version{kAgentFrameRingVersion};
    volatile std::uint64_t frame_seq{0};
    volatile std::uint32_t active_slot{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t stride_bytes{0};
    std::uint32_t slot_capacity_bytes{kAgentFrameSlotBytes};
    volatile std::uint32_t pip_stream_requested{0};
    volatile std::int32_t last_action_x{-1};
    volatile std::int32_t last_action_y{-1};
    volatile std::uint64_t last_action_seq{0};
    volatile std::uint8_t seat_state{0};
    std::uint8_t reserved_pad[7]{};
    char status_text_utf8[128]{};
};

inline constexpr std::size_t kAgentFrameRingTotalBytes =
    sizeof(AgentFrameRingHeader) + static_cast<std::size_t>(kAgentFrameSlotBytes) * 2U;

} // namespace peek::core
