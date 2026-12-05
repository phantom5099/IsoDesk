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

inline constexpr std::uint32_t kExternalFrameMagic = 0x49444546U; // "IDEF"

// Demand-driven shared memory slot (`gl_frame.bin`) written by OpenGL / LWJGL presenters inside the seat.
// Byte layout is fixed and little-endian so both C++ and Java `MappedByteBuffer` read/write identical offsets:
//   [0..3]   magic (0x49444546)
//   [4..7]   version (1)
//   [8..15]  request_seq (incremented by IsoDeskWorker when a frame is needed)
//   [16..23] captured_seq (set to request_seq by presenter after writing BGRA pixels at offset 64)
//   [24..27] pid
//   [28..31] width
//   [32..35] height
//   [36..39] stride_bytes
//   [40..47] hwnd_id
//   [48..63] reserved
//   [64..]   top-down BGRA8 pixels (up to 1920 * 1080 * 4 bytes)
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

} // namespace peek::core
