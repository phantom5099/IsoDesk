#pragma once

#include "win32/win32_raii.hpp"

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace isodesk::win32 {

enum class PipeRole : std::uint8_t {
    HostBroker = 0,
    SessionWorker = 1,
};

class SddlPipe {
public:
    static constexpr std::uint32_t kMaxFramePayloadBytes = 32U * 1024U * 1024U;

    [[nodiscard]] static std::string QueryCurrentUserSidUtf8();
    [[nodiscard]] static std::wstring BuildDefaultBrokerPipeName();

    [[nodiscard]] static UniqueHandle CreateSecurePipeServer(
        std::wstring_view pipe_name,
        PipeRole role,
        std::string_view worker_sid_utf8 = {},
        DWORD max_instances = PIPE_UNLIMITED_INSTANCES);

    [[nodiscard]] static UniqueHandle ConnectPipeClient(
        std::wstring_view pipe_name,
        DWORD timeout_ms = 3000);

    [[nodiscard]] static bool SendFramedMessage(HANDLE pipe, std::string_view json_utf8) noexcept;
    [[nodiscard]] static bool RecvFramedMessage(HANDLE pipe, std::string& out_json_utf8) noexcept;
};

} // namespace isodesk::win32
