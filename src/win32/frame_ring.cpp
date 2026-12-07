#include "win32/frame_ring.hpp"

#include "core/text_codec.hpp"

#include <algorithm>
#include <cstring>

namespace isodesk::win32 {

namespace {

std::uint64_t GenerateUniqueSeatEpoch() noexcept {
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    const std::uint64_t pid_part = static_cast<std::uint64_t>(GetCurrentProcessId()) << 32U;
    const std::uint64_t tick_part = static_cast<std::uint64_t>(qpc.QuadPart) ^ (GetTickCount64() * 0x9E3779B97F4A7C15ULL);
    const std::uint64_t epoch = pid_part ^ tick_part;
    return epoch != 0ULL ? epoch : 1ULL;
}

} // namespace

FileBackedFrameRing::~FileBackedFrameRing() {
    Close();
}

bool FileBackedFrameRing::OpenOrCreate(const std::wstring& file_path, bool create_new) noexcept {
    std::scoped_lock lk(mutex_);
    view_.reset();
    mapping_.reset();
    file_.reset();

    UniqueHandle hf(CreateFileW(
        file_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        create_new ? CREATE_ALWAYS : OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!hf) {
        return false;
    }

    const LARGE_INTEGER req_size{
        .QuadPart = static_cast<LONGLONG>(core::kAgentFrameRingTotalBytes),
    };
    if (create_new) {
        if (!SetFilePointerEx(hf.get(), req_size, nullptr, FILE_BEGIN) || !SetEndOfFile(hf.get())) {
            return false;
        }
    } else {
        LARGE_INTEGER cur_size{};
        if (!GetFileSizeEx(hf.get(), &cur_size) || cur_size.QuadPart < req_size.QuadPart) {
            return false;
        }
    }

    UniqueHandle hmap(CreateFileMappingW(
        hf.get(),
        nullptr,
        PAGE_READWRITE,
        static_cast<DWORD>(static_cast<std::uint64_t>(core::kAgentFrameRingTotalBytes) >> 32U),
        static_cast<DWORD>(core::kAgentFrameRingTotalBytes & 0xFFFFFFFFULL),
        nullptr));
    if (!hmap) {
        return false;
    }

    UniqueMappedView view(MapViewOfFile(hmap.get(), FILE_MAP_ALL_ACCESS, 0, 0, core::kAgentFrameRingTotalBytes));
    if (!view) {
        return false;
    }

    auto* base = static_cast<std::uint8_t*>(view.get());
    if (create_new) {
        std::memset(base, 0, sizeof(core::AgentFrameRingHeader));
        auto* hdr = reinterpret_cast<core::AgentFrameRingHeader*>(base);
        hdr->magic = core::kAgentFrameRingMagic;
        hdr->version = core::kAgentFrameRingVersion;
        hdr->seat_epoch_id = GenerateUniqueSeatEpoch();
        hdr->slot_capacity_bytes = core::kAgentFrameSlotBytes;
        hdr->last_action_x = -1;
        hdr->last_action_y = -1;
        MemoryBarrier();
    } else {
        const auto* hdr = reinterpret_cast<const core::AgentFrameRingHeader*>(base);
        if (hdr->magic != core::kAgentFrameRingMagic || hdr->version != core::kAgentFrameRingVersion) {
            return false;
        }
    }

    file_ = std::move(hf);
    mapping_ = std::move(hmap);
    view_ = std::move(view);
    return true;
}

void FileBackedFrameRing::Close() noexcept {
    std::scoped_lock lk(mutex_);
    view_.reset();
    mapping_.reset();
    file_.reset();
}

void FileBackedFrameRing::SetPipTargetFps(std::uint32_t target_fps) noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_) return;
    auto* hdr = static_cast<core::AgentFrameRingHeader*>(view_.get());
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->pip_target_fps), static_cast<LONG>(target_fps));
}

std::uint32_t FileBackedFrameRing::PipTargetFps() const noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_) return 0U;
    const auto* hdr = static_cast<const core::AgentFrameRingHeader*>(view_.get());
    return hdr->pip_target_fps;
}

void FileBackedFrameRing::SetSessionId(std::uint32_t session_id) noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_) return;
    auto* hdr = static_cast<core::AgentFrameRingHeader*>(view_.get());
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->session_id), static_cast<LONG>(session_id));
}

std::uint32_t FileBackedFrameRing::SessionId() const noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_) return 0U;
    const auto* hdr = static_cast<const core::AgentFrameRingHeader*>(view_.get());
    return hdr->session_id;
}

std::uint64_t FileBackedFrameRing::LatestFrameSeq() const noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_) return 0ULL;
    const auto* hdr = static_cast<const core::AgentFrameRingHeader*>(view_.get());
    return hdr->frame_seq;
}

void FileBackedFrameRing::WriteActionMarker(std::int32_t x, std::int32_t y) noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_) return;
    auto* hdr = static_cast<core::AgentFrameRingHeader*>(view_.get());
    hdr->last_action_x = x;
    hdr->last_action_y = y;
    InterlockedIncrement64(reinterpret_cast<volatile LONGLONG*>(&hdr->last_action_seq));
}

bool FileBackedFrameRing::WriteFrameDirect(
    std::uint32_t width,
    std::uint32_t height,
    core::AgentSeatState state,
    std::string_view status_utf8,
    FrameSlotWriterFn writer) noexcept {
    std::scoped_lock lk(mutex_);
    if (!view_ || !writer || width == 0 || height == 0) {
        return false;
    }

    const std::uint32_t clamped_w = std::min(width, core::kAgentMaxFrameWidth);
    const std::uint32_t clamped_h = std::min(height, core::kAgentMaxFrameHeight);
    const std::uint32_t dst_stride = clamped_w * 4U;
    if (static_cast<std::size_t>(dst_stride) * clamped_h > core::kAgentFrameSlotBytes) {
        return false;
    }

    auto* base = static_cast<std::uint8_t*>(view_.get());
    auto* hdr = reinterpret_cast<core::AgentFrameRingHeader*>(base);
    const std::uint32_t next_slot = (hdr->active_slot == 0U) ? 1U : 0U;
    std::uint8_t* dst = base + sizeof(core::AgentFrameRingHeader) +
        static_cast<std::size_t>(next_slot) * core::kAgentFrameSlotBytes;

    try {
        if (!writer(dst, dst_stride)) {
            return false;
        }
    } catch (...) {
        return false;
    }

    // Populate per-slot geometry before flipping `active_slot` so readers of the previous slot never tear dimensions.
    hdr->slot_width[next_slot] = clamped_w;
    hdr->slot_height[next_slot] = clamped_h;
    hdr->slot_stride_bytes[next_slot] = dst_stride;
    hdr->seat_state = static_cast<std::uint8_t>(state);

    const std::string safe_status = core::TruncateUtf8Safe(status_utf8, sizeof(hdr->status_text_utf8) - 1U);
    std::memcpy(hdr->status_text_utf8, safe_status.data(), safe_status.size());
    hdr->status_text_utf8[safe_status.size()] = '\0';

    MemoryBarrier();
    hdr->active_slot = next_slot;
    InterlockedIncrement64(reinterpret_cast<volatile LONGLONG*>(&hdr->frame_seq));
    return true;
}

void FileBackedFrameRing::WriteFrameBgra(
    const void* src_bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t src_stride_bytes,
    core::AgentSeatState state,
    std::string_view status_utf8) noexcept {
    if (src_bgra == nullptr) {
        return;
    }
    const std::uint32_t clamped_w = std::min(width, core::kAgentMaxFrameWidth);
    const std::uint32_t clamped_h = std::min(height, core::kAgentMaxFrameHeight);
    if (src_stride_bytes < clamped_w * 4U) {
        return;
    }
    (void)WriteFrameDirect(clamped_w, clamped_h, state, status_utf8, [&](std::uint8_t* dst, std::uint32_t dst_stride) {
        const auto* src = static_cast<const std::uint8_t*>(src_bgra);
        if (src_stride_bytes == dst_stride) {
            std::memcpy(dst, src, static_cast<std::size_t>(dst_stride) * clamped_h);
        } else {
            for (std::uint32_t row = 0; row < clamped_h; ++row) {
                std::memcpy(
                    dst + static_cast<std::size_t>(row) * dst_stride,
                    src + static_cast<std::size_t>(row) * src_stride_bytes,
                    dst_stride);
            }
        }
        return true;
    });
}

bool FileBackedFrameRing::ViewLatestFrameIfUpdated(
    std::uint64_t& in_out_epoch,
    std::uint64_t& in_out_seq,
    core::PxPoint& out_last_action,
    std::uint64_t& out_last_action_seq,
    FrameViewConsumerFn consumer) const {
    std::scoped_lock lk(mutex_);
    if (!view_) {
        return false;
    }

    const auto* base = static_cast<const std::uint8_t*>(view_.get());
    const auto* hdr = reinterpret_cast<const core::AgentFrameRingHeader*>(base);
    out_last_action = {hdr->last_action_x, hdr->last_action_y};
    out_last_action_seq = hdr->last_action_seq;

    const std::uint64_t epoch = hdr->seat_epoch_id;
    const bool epoch_changed = (epoch != 0ULL && epoch != in_out_epoch);
    if (epoch_changed) {
        in_out_epoch = epoch;
        in_out_seq = 0ULL;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::uint64_t seq1 = hdr->frame_seq;
        if (seq1 == 0ULL || seq1 == in_out_seq) {
            return false;
        }
        MemoryBarrier();

        const std::uint32_t slot = hdr->active_slot & 1U;
        const std::uint32_t w = hdr->slot_width[slot];
        const std::uint32_t h = hdr->slot_height[slot];
        const std::uint32_t stride = hdr->slot_stride_bytes[slot];
        const std::uint32_t sess_id = hdr->session_id;
        if (w == 0U || h == 0U || w > core::kAgentMaxFrameWidth || h > core::kAgentMaxFrameHeight || stride != w * 4U) {
            return false;
        }

        const std::uint8_t* src = base + sizeof(core::AgentFrameRingHeader) +
            static_cast<std::size_t>(slot) * core::kAgentFrameSlotBytes;

        if (consumer) {
            consumer(core::FrameViewDescriptor{
                .seat_epoch_id = epoch,
                .frame_seq = seq1,
                .session_id = sess_id,
                .width = w,
                .height = h,
                .stride_bytes = stride,
                .pixels_bgra = src,
            });
        }

        MemoryBarrier();
        if (hdr->frame_seq == seq1 && (hdr->active_slot & 1U) == slot) {
            in_out_epoch = epoch;
            in_out_seq = seq1;
            return true;
        }
    }
    return false;
}

} // namespace isodesk::win32
