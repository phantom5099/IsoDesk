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
inline constexpr std::uint32_t kAgentFrameRingVersion = 3U;
inline constexpr std::uint32_t kAgentMaxFrameWidth = 1920U;
inline constexpr std::uint32_t kAgentMaxFrameHeight = 1080U;
inline constexpr std::uint32_t kAgentFrameSlotBytes = kAgentMaxFrameWidth * kAgentMaxFrameHeight * 4U;

inline constexpr std::uint32_t kPipFpsHidden = 0U;
inline constexpr std::uint32_t kPipFpsCompact = 30U;
inline constexpr std::uint32_t kPipFpsExpanded = 60U;

// Zero-copy read view into an active `frame_ring.bin` slot (`S-A04`).
struct FrameViewDescriptor {
    std::uint64_t seat_epoch_id{0};
    std::uint64_t frame_seq{0};
    std::uint32_t session_id{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t stride_bytes{0};
    const std::uint8_t* pixels_bgra{nullptr};
};

// Double-buffered file-backed shared memory header (`frame_ring.bin`, 256 bytes).
struct alignas(64) AgentFrameRingHeader {
    std::uint32_t magic{kAgentFrameRingMagic};
    std::uint32_t version{kAgentFrameRingVersion};
    std::uint64_t seat_epoch_id{0};
    volatile std::uint64_t frame_seq{0};
    volatile std::uint32_t active_slot{0};
    std::uint32_t slot_capacity_bytes{kAgentFrameSlotBytes};
    std::uint32_t slot_width[2]{};
    std::uint32_t slot_height[2]{};
    std::uint32_t slot_stride_bytes[2]{};
    volatile std::uint32_t pip_target_fps{0};
    volatile std::uint32_t session_id{0};
    volatile std::int32_t last_action_x{-1};
    volatile std::int32_t last_action_y{-1};
    volatile std::uint8_t seat_state{0};
    std::uint8_t reserved_pad0[7]{};
    volatile std::uint64_t last_action_seq{0};
    std::uint8_t reserved_pad1[40]{};
    char status_text_utf8[128]{};
};
static_assert(sizeof(AgentFrameRingHeader) == 256, "AgentFrameRingHeader must be 256 bytes");

inline constexpr std::size_t kAgentFrameRingTotalBytes =
    sizeof(AgentFrameRingHeader) + static_cast<std::size_t>(kAgentFrameSlotBytes) * 2U;

inline constexpr std::uint32_t kExternalFrameMagic = 0x49444546U; // "IDEF"
inline constexpr std::uint32_t kExternalFrameVersion = 2U;
inline constexpr std::uint16_t kExtFrameFlagBottomUp = 1U << 0U;
inline constexpr std::uint16_t kExtSessionFlagHeadless = 1U << 0U;

// Double-buffered shared memory header (`gl_frame.bin`); little-endian offsets are ABI-locked with Java `IsoDeskGlBridge`.
struct alignas(64) AgentExternalFrameHeader {
    std::uint32_t magic{kExternalFrameMagic};      // 0..3
    std::uint32_t version{kExternalFrameVersion};  // 4..7
    volatile std::uint64_t request_seq{0};         // 8..15
    volatile std::uint64_t captured_seq{0};        // 16..23
    std::uint32_t pid{0};                          // 24..27
    volatile std::uint16_t active_slot{0};         // 28..29
    std::uint16_t session_flags{0};                // 30..31
    std::uint64_t hwnd_id{0};                      // 32..39
    volatile std::uint32_t stream_target_fps{0};   // 40..43
    std::uint16_t slot_width[2]{};                 // 44..47
    std::uint16_t slot_height[2]{};                // 48..51
    std::uint32_t slot_stride_bytes[2]{};          // 52..59
    std::uint16_t slot_flags[2]{};                 // 60..63
};
static_assert(sizeof(AgentExternalFrameHeader) == 64, "AgentExternalFrameHeader must be 64 bytes");

inline constexpr std::size_t kExternalFrameTotalBytes =
    sizeof(AgentExternalFrameHeader) + static_cast<std::size_t>(kAgentFrameSlotBytes) * 2U;

} // namespace isodesk::core
