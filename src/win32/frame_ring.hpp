#pragma once

#include "core/agent_seat_shared.hpp"
#include "core/types.hpp"
#include "win32/win32_raii.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace isodesk::win32 {

using FrameSlotWriterFn = std::move_only_function<bool(std::uint8_t* dst_bgra, std::uint32_t dst_stride_bytes)>;
using FrameViewConsumerFn = std::move_only_function<void(const core::FrameViewDescriptor& view)>;

class FileBackedFrameRing {
public:
    FileBackedFrameRing() = default;
    ~FileBackedFrameRing();

    FileBackedFrameRing(const FileBackedFrameRing&) = delete;
    FileBackedFrameRing& operator=(const FileBackedFrameRing&) = delete;

    [[nodiscard]] bool OpenOrCreate(const std::wstring& file_path, bool create_new) noexcept;
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return static_cast<bool>(view_); }

    void SetPipTargetFps(std::uint32_t target_fps) noexcept;
    [[nodiscard]] std::uint32_t PipTargetFps() const noexcept;

    void SetSessionId(std::uint32_t session_id) noexcept;
    [[nodiscard]] std::uint32_t SessionId() const noexcept;
    [[nodiscard]] std::uint64_t LatestFrameSeq() const noexcept;

    void WriteActionMarker(std::int32_t x, std::int32_t y) noexcept;

    [[nodiscard]] bool WriteFrameDirect(
        std::uint32_t width,
        std::uint32_t height,
        core::AgentSeatState state,
        std::string_view status_utf8,
        FrameSlotWriterFn writer) noexcept;

    void WriteFrameBgra(
        const void* src_bgra,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t src_stride_bytes,
        core::AgentSeatState state,
        std::string_view status_utf8) noexcept;

    [[nodiscard]] bool ViewLatestFrameIfUpdated(
        std::uint64_t& in_out_epoch,
        std::uint64_t& in_out_seq,
        core::PxPoint& out_last_action,
        std::uint64_t& out_last_action_seq,
        FrameViewConsumerFn consumer) const;

private:
    mutable std::mutex mutex_;
    UniqueHandle file_;
    UniqueHandle mapping_;
    UniqueMappedView view_;
};

} // namespace isodesk::win32
