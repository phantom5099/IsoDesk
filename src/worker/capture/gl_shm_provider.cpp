#include "worker/capture/gl_shm_provider.hpp"

#include "core/agent_seat_shared.hpp"
#include "win32/utf8.hpp"

#include <algorithm>
#include <filesystem>

namespace isodesk::worker {

namespace {

bool IsKnownGlWindowClass(std::string_view cls) noexcept {
    return cls == "SDL_app" || cls == "GLFW30" || cls == "LWJGL";
}

// Native C++ presenters publish an explicit `hwnd_id`; the Java `-javaagent` probe publishes `pid` with `hwnd_id == 0`,
// so `hwnd_id == 0` must only match known OpenGL window classes and never hijack same-JVM Win32/AWT dialogs.
bool MatchesExternalGlOwner(
    const core::AgentWindowSummary& win,
    std::uint32_t cap_pid,
    std::uint64_t cap_hwnd) noexcept {
    if (cap_hwnd != 0ULL) {
        return cap_hwnd == win.hwnd_id && (cap_pid == 0U || cap_pid == win.pid);
    }
    return cap_pid != 0U && cap_pid == win.pid && IsKnownGlWindowClass(win.class_utf8);
}

} // namespace

std::string GlShmFrameProvider::Initialize(
    std::string_view profile_dir_utf8,
    bool host_fallback_mode) noexcept {
    if (profile_dir_utf8.empty()) {
        return {};
    }

    const std::filesystem::path gl_bin =
        std::filesystem::path(win32::Utf8ToWide(profile_dir_utf8)) / L"gl_frame.bin";
    win32::UniqueHandle hf(CreateFileW(
        gl_bin.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!hf) {
        return {};
    }

    const LARGE_INTEGER req_size{
        .QuadPart = static_cast<LONGLONG>(core::kExternalFrameTotalBytes),
    };
    if (!SetFilePointerEx(hf.get(), req_size, nullptr, FILE_BEGIN) || !SetEndOfFile(hf.get())) {
        return {};
    }

    const DWORD total_lo = static_cast<DWORD>(core::kExternalFrameTotalBytes & 0xFFFFFFFFULL);
    const DWORD total_hi = static_cast<DWORD>((core::kExternalFrameTotalBytes >> 32U) & 0xFFFFFFFFULL);
    win32::UniqueHandle hm(CreateFileMappingW(hf.get(), nullptr, PAGE_READWRITE, total_hi, total_lo, nullptr));
    if (!hm) {
        return {};
    }

    win32::UniqueMappedView view(MapViewOfFile(hm.get(), FILE_MAP_ALL_ACCESS, 0, 0, core::kExternalFrameTotalBytes));
    if (!view) {
        return {};
    }

    auto* hdr = static_cast<core::AgentExternalFrameHeader*>(view.get());
    *hdr = core::AgentExternalFrameHeader{};
    hdr->session_flags = host_fallback_mode ? 0U : core::kExtSessionFlagHeadless;
    MemoryBarrier();

    SetEnvironmentVariableW(L"ISODESK_GL_FRAME_FILE", gl_bin.c_str());
    file_ = std::move(hf);
    mapping_ = std::move(hm);
    view_ = std::move(view);
    last_pushed_seq_ = 0ULL;
    last_pushed_hwnd_id_ = 0ULL;
    last_pushed_viewport_ = {};
    return win32::WideToUtf8(gl_bin.wstring());
}

void GlShmFrameProvider::SetStreamTargetFps(std::uint32_t target_fps) noexcept {
    if (!view_) {
        return;
    }
    auto* hdr = static_cast<core::AgentExternalFrameHeader*>(view_.get());
    if (hdr->stream_target_fps != target_fps) {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->stream_target_fps), static_cast<LONG>(target_fps));
    }
}

bool GlShmFrameProvider::ForbidsGdiPrint(const WindowCaptureContext& ctx) const noexcept {
    if (ctx.window == nullptr) {
        return false;
    }
    // OpenGL swapchains never render into GDI `WM_PRINT`, and `PrintWindow` stalls 5s if the render loop is busy.
    if (IsKnownGlWindowClass(ctx.window->class_utf8)) {
        return true;
    }
    if (view_) {
        const auto* ext_hdr = static_cast<const core::AgentExternalFrameHeader*>(view_.get());
        if (ext_hdr->captured_seq > 0ULL &&
            MatchesExternalGlOwner(*ctx.window, ext_hdr->pid, ext_hdr->hwnd_id)) {
            return true;
        }
    }
    return false;
}

bool GlShmFrameProvider::SupportsDirectViewportCapture(const WindowCaptureContext& ctx) const noexcept {
    if (!ForbidsGdiPrint(ctx) || ctx.hwnd == nullptr) {
        return false;
    }
    RECT crc{};
    POINT cpt{0, 0};
    if (!GetClientRect(ctx.hwnd, &crc) || !ClientToScreen(ctx.hwnd, &cpt)) {
        return false;
    }
    const core::PxRect client_rc{cpt.x, cpt.y, crc.right - crc.left, crc.bottom - crc.top};
    return client_rc.x <= ctx.viewport_rect.x &&
           client_rc.y <= ctx.viewport_rect.y &&
           client_rc.Right() >= ctx.viewport_rect.Right() &&
           client_rc.Bottom() >= ctx.viewport_rect.Bottom();
}

bool GlShmFrameProvider::TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept {
    if (ctx.content_captured || !view_ || ctx.window == nullptr) {
        return false;
    }
    const bool known_gl_window = ForbidsGdiPrint(ctx);
    const CaptureStage expected_stage = known_gl_window ? CaptureStage::PreGdi : CaptureStage::PostGdi;
    if (stage != expected_stage) {
        return false;
    }

    auto* base = static_cast<std::uint8_t*>(view_.get());
    auto* ext_hdr = reinterpret_cast<core::AgentExternalFrameHeader*>(base);
    if (ext_hdr->pid != 0U && ext_hdr->pid != ctx.window->pid) {
        return false;
    }

    const std::uint64_t initial_cap = ext_hdr->captured_seq;
    const std::uint32_t stream_fps = ext_hdr->stream_target_fps;
    const bool passive_stream_ready = (stream_fps > 0U && !ctx.high_priority_capture && initial_cap > 0ULL);

    if (!passive_stream_ready) {
        const std::uint64_t cur_req = ext_hdr->request_seq;
        const std::uint64_t next_req = std::max(cur_req, initial_cap) + 1ULL;
        ext_hdr->request_seq = next_req;
        MemoryBarrier();

        // Limit speculative `PostGdi` probes to 1 short slice while giving known GL windows full frame budget (`S-W01`).
        const int max_wait_iters = !known_gl_window
            ? 1
            : (!ctx.is_responsive ? 10 : (ctx.high_priority_capture ? 65 : 16));
        for (int wait_i = 0; wait_i < max_wait_iters && ext_hdr->captured_seq < next_req; ++wait_i) {
            Sleep(2);
        }
        MemoryBarrier();
    } else {
        MemoryBarrier();
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::uint64_t cap_seq = ext_hdr->captured_seq;
        if (cap_seq == 0ULL) {
            return false;
        }
        MemoryBarrier();

        const std::uint32_t slot = ext_hdr->active_slot & 1U;
        const std::uint32_t cap_pid = ext_hdr->pid;
        const std::uint64_t cap_hwnd = ext_hdr->hwnd_id;
        const std::uint32_t raw_w = ext_hdr->slot_width[slot];
        const std::uint32_t raw_h = ext_hdr->slot_height[slot];
        const std::uint32_t raw_stride = ext_hdr->slot_stride_bytes[slot];
        const std::uint16_t raw_flags = ext_hdr->slot_flags[slot];

        const bool owner_matches = MatchesExternalGlOwner(*ctx.window, cap_pid, cap_hwnd);
        const bool valid_geom =
            owner_matches &&
            raw_w >= 8U && raw_w <= core::kAgentMaxFrameWidth &&
            raw_h >= 8U && raw_h <= core::kAgentMaxFrameHeight &&
            raw_stride == raw_w * 4U &&
            static_cast<std::size_t>(raw_stride) * raw_h <= core::kAgentFrameSlotBytes;
        if (!valid_geom) {
            return false;
        }

        if (ctx.allow_unchanged_skip &&
            cap_seq == last_pushed_seq_ &&
            ctx.window->hwnd_id == last_pushed_hwnd_id_ &&
            ctx.viewport_rect == last_pushed_viewport_) {
            ctx.content_captured = true;
            ctx.unchanged_since_last_push = true;
            return true;
        }

        if (ctx.canvas_bgra == nullptr || ctx.canvas_w <= 0 || ctx.canvas_h <= 0) {
            return false;
        }

        const int gw = static_cast<int>(raw_w);
        const int gh = static_cast<int>(raw_h);
        const bool bottom_up = (raw_flags & core::kExtFrameFlagBottomUp) != 0U;
        const auto* gl_px = reinterpret_cast<const std::uint32_t*>(
            base + sizeof(core::AgentExternalFrameHeader) + static_cast<std::size_t>(slot) * core::kAgentFrameSlotBytes);

        RECT crc{};
        POINT cpt{0, 0};
        if (ctx.hwnd == nullptr || !GetClientRect(ctx.hwnd, &crc) || !ClientToScreen(ctx.hwnd, &cpt)) {
            return false;
        }
        const int cw = std::max(1, static_cast<int>(crc.right - crc.left));
        const int ch = std::max(1, static_cast<int>(crc.bottom - crc.top));
        const int base_x = cpt.x - ctx.canvas_origin.x;
        const int base_y = cpt.y - ctx.canvas_origin.y;

        const int row_begin = std::max(0, -base_y);
        const int row_end = std::min(ch, ctx.canvas_h - base_y);
        const int col_begin = std::max(0, -base_x);
        const int col_end = std::min(cw, ctx.canvas_w - base_x);
        const int copy_cols = col_end - col_begin;

        if (copy_cols > 0 && row_begin < row_end) {
            if (cw == gw && ch == gh) {
                for (int row = row_begin; row < row_end; ++row) {
                    const int sy = bottom_up ? (gh - 1 - row) : row;
                    const std::uint32_t* __restrict srow = gl_px + static_cast<std::size_t>(sy) * gw + col_begin;
                    std::uint32_t* __restrict drow =
                        ctx.canvas_bgra + static_cast<std::size_t>(base_y + row) * ctx.canvas_w + (base_x + col_begin);
                    for (int i = 0; i < copy_cols; ++i) {
                        drow[i] = srow[i] | 0xFF000000U;
                    }
                }
            } else {
                for (int row = row_begin; row < row_end; ++row) {
                    const int unflipped_sy = static_cast<int>(std::clamp<std::int64_t>(
                        (static_cast<std::int64_t>(row) * gh) / ch, 0, gh - 1));
                    const int sy = bottom_up ? (gh - 1 - unflipped_sy) : unflipped_sy;
                    const std::uint32_t* __restrict srow = gl_px + static_cast<std::size_t>(sy) * gw;
                    std::uint32_t* __restrict drow =
                        ctx.canvas_bgra + static_cast<std::size_t>(base_y + row) * ctx.canvas_w + base_x;
                    for (int col = col_begin; col < col_end; ++col) {
                        const int sx = static_cast<int>(std::clamp<std::int64_t>(
                            (static_cast<std::int64_t>(col) * gw) / cw, 0, gw - 1));
                        drow[col] = srow[sx] | 0xFF000000U;
                    }
                }
            }
        }

        MemoryBarrier();
        if (!passive_stream_ready || (ext_hdr->active_slot & 1U) == slot || attempt == 1) {
            last_pushed_seq_ = cap_seq;
            last_pushed_hwnd_id_ = ctx.window->hwnd_id;
            last_pushed_viewport_ = ctx.viewport_rect;
            ctx.content_captured = true;
            return true;
        }
    }
    return false;
}

} // namespace isodesk::worker
