#pragma once

#include "core/agent_seat_shared.hpp"
#include "core/types.hpp"
#include "win32/win32_raii.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::win32 {

class FileBackedFrameRing {
public:
    FileBackedFrameRing() = default;
    ~FileBackedFrameRing();

    FileBackedFrameRing(const FileBackedFrameRing&) = delete;
    FileBackedFrameRing& operator=(const FileBackedFrameRing&) = delete;

    [[nodiscard]] bool OpenOrCreate(const std::wstring& file_path, bool create_new) noexcept;
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return static_cast<bool>(view_); }

    void SetPipStreamingRequested(bool requested) noexcept;
    [[nodiscard]] bool IsPipStreamingRequested() const noexcept;

    void WriteActionMarker(std::int32_t x, std::int32_t y) noexcept;

    void WriteFrameBgra(
        const void* src_bgra,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t src_stride_bytes,
        core::AgentSeatState state,
        std::string_view status_utf8) noexcept;

    [[nodiscard]] bool ReadLatestFrameIfUpdated(
        std::uint64_t& in_out_seq,
        std::uint32_t& out_width,
        std::uint32_t& out_height,
        std::vector<std::uint8_t>& out_bgra,
        core::PxPoint& out_last_action,
        std::uint64_t& out_last_action_seq) const;

private:
    mutable std::mutex mutex_;
    UniqueHandle file_;
    UniqueHandle mapping_;
    UniqueMappedView view_;
};

} // namespace isodesk::win32
