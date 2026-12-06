#pragma once

#include <cstddef>
#include <cstdint>

namespace isodesk::core {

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

inline constexpr std::uint32_t kAgentFrameRingMagic = 0x49444652U; // "IDFR"
inline constexpr std::uint32_t kAgentFrameRingVersion = 2U;
inline constexpr std::uint32_t kAgentMaxFrameWidth = 1920U;
inline constexpr std::uint32_t kAgentMaxFrameHeight = 1080U;
inline constexpr std::uint32_t kAgentFrameSlotBytes = kAgentMaxFrameWidth * kAgentMaxFrameHeight * 4U;

// Double-buffered file-backed shared memory header (`frame_ring.bin`).
struct alignas(64) AgentFrameRingHeader {
    std::uint32_t magic{kAgentFrameRingMagic};
    std::uint32_t version{kAgentFrameRingVersion};
    volatile std::uint64_t frame_seq{0};
    volatile std::uint32_t active_slot{0};
    std::uint32_t slot_capacity_bytes{kAgentFrameSlotBytes};
    std::uint32_t slot_width[2]{};
    std::uint32_t slot_height[2]{};
    std::uint32_t slot_stride_bytes[2]{};
    volatile std::uint32_t pip_stream_requested{0};
    volatile std::int32_t last_action_x{-1};
    volatile std::int32_t last_action_y{-1};
    volatile std::uint8_t seat_state{0};
    std::uint8_t reserved_pad0[3]{};
    volatile std::uint64_t last_action_seq{0};
    std::uint8_t reserved_pad1[56]{};
    char status_text_utf8[128]{};
};
static_assert(sizeof(AgentFrameRingHeader) == 256, "AgentFrameRingHeader must be 256 bytes");

inline constexpr std::size_t kAgentFrameRingTotalBytes =
    sizeof(AgentFrameRingHeader) + static_cast<std::size_t>(kAgentFrameSlotBytes) * 2U;

inline constexpr std::uint32_t kExternalFrameMagic = 0x49444546U; // "IDEF"

// Demand-driven shared memory slot (`gl_frame.bin`); little-endian offsets are ABI-locked with Java `IsoDeskGlBridge`.
struct alignas(64) AgentExternalFrameHeader {
    std::uint32_t magic{kExternalFrameMagic};
    std::uint32_t version{1U};
    volatile std::uint64_t request_seq{0};
    volatile std::uint64_t captured_seq{0};
    std::uint32_t pid{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t stride_bytes{0};
    std::uint64_t hwnd_id{0};
    std::uint8_t reserved[16]{};
};
static_assert(sizeof(AgentExternalFrameHeader) == 64, "AgentExternalFrameHeader must be 64 bytes");

inline constexpr std::size_t kExternalFrameTotalBytes =
    sizeof(AgentExternalFrameHeader) + static_cast<std::size_t>(kAgentFrameSlotBytes);

} // namespace isodesk::core
