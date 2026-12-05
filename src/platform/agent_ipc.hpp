#pragma once

#include "core/agent_seat_shared.hpp"
#include "core/error.hpp"
#include "core/types.hpp"
#include "platform/win32_raii.hpp"

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace peek::platform {

class AgentIpc {
public:
    static constexpr std::uint32_t kMaxFramePayloadBytes = 32U * 1024U * 1024U;

    [[nodiscard]] static std::string QueryCurrentUserSidUtf8();
    [[nodiscard]] static std::wstring BuildDefaultBrokerPipeName();

    [[nodiscard]] static UniqueHandle CreateSecurePipeServer(
        std::wstring_view pipe_name,
        std::string_view extra_allowed_sid_utf8 = {},
        DWORD max_instances = PIPE_UNLIMITED_INSTANCES);

    [[nodiscard]] static UniqueHandle ConnectPipeClient(
        std::wstring_view pipe_name,
        DWORD timeout_ms = 3000);

    [[nodiscard]] static bool SendFramedMessage(HANDLE pipe, std::string_view json_utf8) noexcept;
    [[nodiscard]] static bool RecvFramedMessage(HANDLE pipe, std::string& out_json_utf8) noexcept;
};

class FileBackedFrameRing {
public:
    FileBackedFrameRing() = default;
    ~FileBackedFrameRing();

    FileBackedFrameRing(const FileBackedFrameRing&) = delete;
    FileBackedFrameRing& operator=(const FileBackedFrameRing&) = delete;

    [[nodiscard]] bool OpenOrCreate(const std::wstring& file_path, bool create_new) noexcept;
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return view_ != nullptr; }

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

    // Copies the newest frame into `out_bgra` only if `frame_seq > in_out_seq`.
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
    std::uint8_t* view_{nullptr};
};

} // namespace peek::platform
