#include "platform/agent_ipc.hpp"

#include "platform/encoding.hpp"

#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>

namespace peek::platform {

std::string AgentIpc::QueryCurrentUserSidUtf8() {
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
    std::string out = WideToUtf8(raw_sid);
    LocalFree(raw_sid);
    return out;
}

std::wstring AgentIpc::BuildDefaultBrokerPipeName() {
    const std::string sid = QueryCurrentUserSidUtf8();
    return Utf8ToWide(std::format("\\\\.\\pipe\\IsoDesk_McpBroker_{}", sid));
}

UniqueHandle AgentIpc::CreateSecurePipeServer(
    std::wstring_view pipe_name,
    std::string_view extra_allowed_sid_utf8,
    DWORD max_instances) {
    const std::string owner_sid = QueryCurrentUserSidUtf8();
    std::string dacl_sddl = "D:(A;;GA;;;SY)";
    if (owner_sid != "default") {
        dacl_sddl += std::format("(A;;GA;;;{})", owner_sid);
    } else {
        dacl_sddl += "(A;;GA;;;OW)";
    }
    if (!extra_allowed_sid_utf8.empty()) {
        dacl_sddl += std::format("(A;;GRGW;;;{})", extra_allowed_sid_utf8);
    } else {
        // Broker pipe on host desktop: allow Restricted Code (RC) and AppContainer (AC)
        // sandboxes (e.g. OpenAI Codex / Claude CLI sandboxes) running on this machine to connect!
        dacl_sddl += "(A;;GRGW;;;RC)(A;;GRGW;;;AC)";
    }

    auto try_create_with_sddl = [&](const std::string& full_sddl) -> HANDLE {
        PSECURITY_DESCRIPTOR psd = nullptr;
        const std::wstring wsddl = Utf8ToWide(full_sddl);
        const BOOL sd_ok = ConvertStringSecurityDescriptorToSecurityDescriptorW(
            wsddl.c_str(),
            SDDL_REVISION_1,
            &psd,
            nullptr);
        if (!sd_ok || psd == nullptr) {
            return INVALID_HANDLE_VALUE;
        }
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = psd;
        sa.bInheritHandle = FALSE;

        const std::wstring wname(pipe_name);
        HANDLE hp = CreateNamedPipeW(
            wname.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            max_instances,
            64 * 1024,
            64 * 1024,
            0,
            &sa);
        LocalFree(psd);
        return hp;
    };

    // Lower pipe integrity floor to Low (LW) so Low-Integrity / AppContainer AI CLI sandboxes can open R/W.
    HANDLE h = try_create_with_sddl(dacl_sddl + "S:(ML;;NW;;;LW)");
    if (h == INVALID_HANDLE_VALUE) {
        h = try_create_with_sddl(dacl_sddl);
    }
    if (h == INVALID_HANDLE_VALUE) {
        const std::wstring wname(pipe_name);
        h = CreateNamedPipeW(
            wname.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            max_instances,
            64 * 1024,
            64 * 1024,
            0,
            nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) {
        return {};
    }
    return UniqueHandle(h);
}

UniqueHandle AgentIpc::ConnectPipeClient(std::wstring_view pipe_name, DWORD timeout_ms) {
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

bool AgentIpc::SendFramedMessage(HANDLE pipe, std::string_view json_utf8) noexcept {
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

bool AgentIpc::RecvFramedMessage(HANDLE pipe, std::string& out_json_utf8) noexcept {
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

FileBackedFrameRing::~FileBackedFrameRing() {
    Close();
}

bool FileBackedFrameRing::OpenOrCreate(const std::wstring& file_path, bool create_new) noexcept {
    std::scoped_lock lk(mutex_);
    if (view_ != nullptr) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    mapping_.reset();
    file_.reset();

    HANDLE hf = CreateFileW(
        file_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        create_new ? CREATE_ALWAYS : OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }
    file_.reset(hf);

    const LARGE_INTEGER req_size{
        .QuadPart = static_cast<LONGLONG>(core::kAgentFrameRingTotalBytes),
    };
    if (create_new) {
        if (!SetFilePointerEx(hf, req_size, nullptr, FILE_BEGIN) || !SetEndOfFile(hf)) {
            file_.reset();
            return false;
        }
    }

    HANDLE hmap = CreateFileMappingW(
        hf,
        nullptr,
        PAGE_READWRITE,
        static_cast<DWORD>(static_cast<std::uint64_t>(core::kAgentFrameRingTotalBytes) >> 32U),
        static_cast<DWORD>(core::kAgentFrameRingTotalBytes & 0xFFFFFFFFULL),
        nullptr);
    if (hmap == nullptr) {
        file_.reset();
        return false;
    }
    mapping_.reset(hmap);

    void* v = MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, core::kAgentFrameRingTotalBytes);
    if (v == nullptr) {
        mapping_.reset();
        file_.reset();
        return false;
    }
    view_ = static_cast<std::uint8_t*>(v);

    if (create_new) {
        std::memset(view_, 0, sizeof(core::AgentFrameRingHeader));
        auto* hdr = reinterpret_cast<core::AgentFrameRingHeader*>(view_);
        hdr->magic = core::kAgentFrameRingMagic;
        hdr->version = core::kAgentFrameRingVersion;
        hdr->slot_capacity_bytes = core::kAgentFrameSlotBytes;
        hdr->last_action_x = -1;
        hdr->last_action_y = -1;
        MemoryBarrier();
    } else {
        const auto* hdr = reinterpret_cast<const core::AgentFrameRingHeader*>(view_);
        if (hdr->magic != core::kAgentFrameRingMagic || hdr->version != core::kAgentFrameRingVersion) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
            mapping_.reset();
            file_.reset();
            return false;
        }
    }
    return true;
}

void FileBackedFrameRing::Close() noexcept {
    std::scoped_lock lk(mutex_);
    if (view_ != nullptr) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    mapping_.reset();
    file_.reset();
}

void FileBackedFrameRing::SetPipStreamingRequested(bool requested) noexcept {
    std::scoped_lock lk(mutex_);
    if (view_ == nullptr) return;
    auto* hdr = reinterpret_cast<core::AgentFrameRingHeader*>(view_);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->pip_stream_requested), requested ? 1L : 0L);
}

bool FileBackedFrameRing::IsPipStreamingRequested() const noexcept {
    std::scoped_lock lk(mutex_);
    if (view_ == nullptr) return false;
    const auto* hdr = reinterpret_cast<const core::AgentFrameRingHeader*>(view_);
    return hdr->pip_stream_requested != 0U;
}

void FileBackedFrameRing::WriteActionMarker(std::int32_t x, std::int32_t y) noexcept {
    std::scoped_lock lk(mutex_);
    if (view_ == nullptr) return;
    auto* hdr = reinterpret_cast<core::AgentFrameRingHeader*>(view_);
    hdr->last_action_x = x;
    hdr->last_action_y = y;
    InterlockedIncrement64(reinterpret_cast<volatile LONGLONG*>(&hdr->last_action_seq));
}

void FileBackedFrameRing::WriteFrameBgra(
    const void* src_bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t src_stride_bytes,
    core::AgentSeatState state,
    std::string_view status_utf8) noexcept {
    std::scoped_lock lk(mutex_);
    if (view_ == nullptr || src_bgra == nullptr || width == 0 || height == 0) {
        return;
    }

    const std::uint32_t clamped_w = std::min(width, core::kAgentMaxFrameWidth);
    const std::uint32_t clamped_h = std::min(height, core::kAgentMaxFrameHeight);
    const std::uint32_t dst_stride = clamped_w * 4U;
    if (static_cast<std::size_t>(dst_stride) * clamped_h > core::kAgentFrameSlotBytes) {
        return;
    }

    auto* hdr = reinterpret_cast<core::AgentFrameRingHeader*>(view_);
    const std::uint32_t next_slot = (hdr->active_slot == 0U) ? 1U : 0U;
    std::uint8_t* dst = view_ + sizeof(core::AgentFrameRingHeader) +
        static_cast<std::size_t>(next_slot) * core::kAgentFrameSlotBytes;

    const auto* src = static_cast<const std::uint8_t*>(src_bgra);
    for (std::uint32_t row = 0; row < clamped_h; ++row) {
        std::memcpy(
            dst + static_cast<std::size_t>(row) * dst_stride,
            src + static_cast<std::size_t>(row) * src_stride_bytes,
            dst_stride);
    }

    hdr->width = clamped_w;
    hdr->height = clamped_h;
    hdr->stride_bytes = dst_stride;
    hdr->seat_state = static_cast<std::uint8_t>(state);

    const std::size_t copy_len = std::min<std::size_t>(status_utf8.size(), sizeof(hdr->status_text_utf8) - 1U);
    std::memcpy(hdr->status_text_utf8, status_utf8.data(), copy_len);
    hdr->status_text_utf8[copy_len] = '\0';

    MemoryBarrier();
    hdr->active_slot = next_slot;
    InterlockedIncrement64(reinterpret_cast<volatile LONGLONG*>(&hdr->frame_seq));
}

bool FileBackedFrameRing::ReadLatestFrameIfUpdated(
    std::uint64_t& in_out_seq,
    std::uint32_t& out_width,
    std::uint32_t& out_height,
    std::vector<std::uint8_t>& out_bgra,
    core::PxPoint& out_last_action,
    std::uint64_t& out_last_action_seq) const {
    std::scoped_lock lk(mutex_);
    if (view_ == nullptr) {
        return false;
    }

    const auto* hdr = reinterpret_cast<const core::AgentFrameRingHeader*>(view_);
    out_last_action = {hdr->last_action_x, hdr->last_action_y};
    out_last_action_seq = hdr->last_action_seq;

    const std::uint64_t seq1 = hdr->frame_seq;
    if (seq1 == 0 || seq1 == in_out_seq) {
        return false;
    }
    MemoryBarrier();

    const std::uint32_t slot = hdr->active_slot & 1U;
    const std::uint32_t w = hdr->width;
    const std::uint32_t h = hdr->height;
    const std::uint32_t stride = hdr->stride_bytes;
    if (w == 0 || h == 0 || w > core::kAgentMaxFrameWidth || h > core::kAgentMaxFrameHeight || stride != w * 4U) {
        return false;
    }

    const std::size_t bytes = static_cast<std::size_t>(stride) * h;
    out_bgra.resize(bytes);
    const std::uint8_t* src = view_ + sizeof(core::AgentFrameRingHeader) +
        static_cast<std::size_t>(slot) * core::kAgentFrameSlotBytes;
    std::memcpy(out_bgra.data(), src, bytes);

    MemoryBarrier();
    out_width = w;
    out_height = h;
    in_out_seq = hdr->frame_seq;
    return true;
}

} // namespace peek::platform
