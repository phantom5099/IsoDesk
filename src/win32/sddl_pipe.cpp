#include "win32/sddl_pipe.hpp"

#include "win32/utf8.hpp"

#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <vector>

namespace isodesk::win32 {

std::string SddlPipe::QueryCurrentUserSidUtf8() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return "default";
    }
    UniqueHandle tok_guard(token);

    DWORD needed = 0;
    (void)GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        return "default";
    }

    std::vector<std::uint8_t> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        return "default";
    }

    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPWSTR raw_sid = nullptr;
    if (!ConvertSidToStringSidW(tu->User.Sid, &raw_sid) || raw_sid == nullptr) {
        return "default";
    }
    UniqueLocalMem<wchar_t> sid_guard(raw_sid);
    return WideToUtf8(sid_guard.get());
}

std::wstring SddlPipe::BuildDefaultBrokerPipeName() {
    const std::string sid = QueryCurrentUserSidUtf8();
    return Utf8ToWide(std::format("\\\\.\\pipe\\IsoDesk_McpBroker_{}", sid));
}

UniqueHandle SddlPipe::CreateSecurePipeServer(
    std::wstring_view pipe_name,
    PipeRole role,
    std::string_view worker_sid_utf8,
    DWORD max_instances) {
    const std::string owner_sid = QueryCurrentUserSidUtf8();
    if (owner_sid == "default") {
        return {};
    }

    std::string dacl_sddl = std::format("D:(A;;GA;;;SY)(A;;GA;;;{})", owner_sid);
    if (role == PipeRole::HostBroker) {
        // Host Broker pipe permits Restricted Code (RC), AppContainer (AC), and Low-Integrity (LW) CLI sandboxes
        // belonging to the local host user, while blocking cross-user and network access (`AGENTS.md` §4 #3).
        dacl_sddl += "(A;;GRGW;;;RC)(A;;GRGW;;;AC)";
    } else if (!worker_sid_utf8.empty()) {
        // Session Worker pipe permits only SYSTEM, the host user, and the isolated session account SID.
        dacl_sddl += std::format("(A;;GRGW;;;{})", worker_sid_utf8);
    }

    auto try_create_with_sddl = [&](const std::string& full_sddl) -> HANDLE {
        PSECURITY_DESCRIPTOR raw_sd = nullptr;
        const std::wstring wsddl = Utf8ToWide(full_sddl);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                wsddl.c_str(),
                SDDL_REVISION_1,
                &raw_sd,
                nullptr) ||
            raw_sd == nullptr) {
            return INVALID_HANDLE_VALUE;
        }
        UniqueLocalMem<void> psd(raw_sd);

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = psd.get();
        sa.bInheritHandle = FALSE;

        const std::wstring wname(pipe_name);
        return CreateNamedPipeW(
            wname.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            max_instances,
            64 * 1024,
            64 * 1024,
            0,
            &sa);
    };

    HANDLE h = INVALID_HANDLE_VALUE;
    if (role == PipeRole::HostBroker) {
        h = try_create_with_sddl(dacl_sddl + "S:(ML;;NW;;;LW)");
        if (h == INVALID_HANDLE_VALUE) {
            h = try_create_with_sddl(dacl_sddl);
        }
    } else {
        h = try_create_with_sddl(dacl_sddl);
    }
    if (h == INVALID_HANDLE_VALUE) {
        return {};
    }
    return UniqueHandle(h);
}

UniqueHandle SddlPipe::ConnectPipeClient(std::wstring_view pipe_name, DWORD timeout_ms) {
    const std::wstring wname(pipe_name);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    for (;;) {
        HANDLE h = CreateFileW(
            wname.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            return UniqueHandle(h);
        }

        const DWORD err = GetLastError();
        if (std::chrono::steady_clock::now() >= deadline) {
            return {};
        }
        if (err == ERROR_PIPE_BUSY) {
            (void)WaitNamedPipeW(wname.c_str(), 100);
        } else {
            Sleep(40);
        }
    }
}

namespace {

bool WriteExact(HANDLE h, const void* data, std::size_t total_bytes) noexcept {
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t done = 0;
    while (done < total_bytes) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(total_bytes - done, 1024U * 1024U));
        DWORD written = 0;
        if (!WriteFile(h, ptr + done, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        done += written;
    }
    return true;
}

bool ReadExact(HANDLE h, void* data, std::size_t total_bytes) noexcept {
    auto* ptr = static_cast<std::uint8_t*>(data);
    std::size_t done = 0;
    while (done < total_bytes) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(total_bytes - done, 1024U * 1024U));
        DWORD read_n = 0;
        if (!ReadFile(h, ptr + done, chunk, &read_n, nullptr) || read_n == 0) {
            return false;
        }
        done += read_n;
    }
    return true;
}

} // namespace

bool SddlPipe::SendFramedMessage(HANDLE pipe, std::string_view json_utf8) noexcept {
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (json_utf8.size() > kMaxFramePayloadBytes) {
        return false;
    }
    const auto len = static_cast<std::uint32_t>(json_utf8.size());
    if (!WriteExact(pipe, &len, sizeof(len))) {
        return false;
    }
    if (len > 0 && !WriteExact(pipe, json_utf8.data(), len)) {
        return false;
    }
    return true;
}

bool SddlPipe::RecvFramedMessage(HANDLE pipe, std::string& out_json_utf8) noexcept {
    out_json_utf8.clear();
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::uint32_t len = 0;
    if (!ReadExact(pipe, &len, sizeof(len))) {
        return false;
    }
    if (len > kMaxFramePayloadBytes) {
        return false;
    }
    if (len == 0) {
        return true;
    }
    try {
        out_json_utf8.resize(len);
    } catch (...) {
        return false;
    }
    return ReadExact(pipe, out_json_utf8.data(), len);
}

} // namespace isodesk::win32
