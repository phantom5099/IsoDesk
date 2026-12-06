#include "worker/capture/gl_shm_provider.hpp"

#include "core/agent_seat_shared.hpp"
#include "win32/utf8.hpp"

#include <algorithm>
#include <filesystem>

namespace isodesk::worker {

std::string GlShmFrameProvider::Initialize(std::string_view profile_dir_utf8) noexcept {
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
    MemoryBarrier();

    SetEnvironmentVariableW(L"ISODESK_GL_FRAME_FILE", gl_bin.c_str());
    file_ = std::move(hf);
    mapping_ = std::move(hm);
    view_ = std::move(view);
    return win32::WideToUtf8(gl_bin.wstring());
}

bool GlShmFrameProvider::ForbidsGdiPrint(const WindowCaptureContext& ctx) const noexcept {
    if (ctx.window == nullptr) {
        return false;
    }
    // OpenGL swapchains never render into GDI `WM_PRINT`, and `PrintWindow` stalls 5s if the render loop is busy.
    const std::string_view cls = ctx.window->class_utf8;
    if (cls == "SDL_app" || cls == "GLFW30" || cls == "LWJGL") {
        return true;
    }
    if (view_) {
        const auto* ext_hdr = static_cast<const core::AgentExternalFrameHeader*>(view_.get());
        const std::uint32_t cap_pid = ext_hdr->pid;
        const std::uint64_t cap_hwnd = ext_hdr->hwnd_id;
        if (ext_hdr->captured_seq > 0ULL &&
            (cap_pid != 0U || cap_hwnd != 0ULL) &&
            (cap_pid == 0U || cap_pid == ctx.window->pid) &&
            (cap_hwnd == 0ULL || cap_hwnd == ctx.window->hwnd_id)) {
            return true;
        }
    }
    return false;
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

    const std::uint64_t next_req = ext_hdr->request_seq + 1ULL;
    ext_hdr->request_seq = next_req;
    MemoryBarrier();

    // Limit speculative `PostGdi` probes to 1 tick while giving known GL windows full frame budget (`S-W01`, `R-01`).
    const int max_wait_iters = !known_gl_window
        ? 1
        : (!ctx.is_responsive ? 6 : (ctx.high_priority_capture ? 35 : 14));
    for (int wait_i = 0; wait_i < max_wait_iters && ext_hdr->captured_seq != next_req; ++wait_i) {
        Sleep(5);
    }
    MemoryBarrier();

    // Snapshot shared-memory header fields once after `MemoryBarrier()` to prevent TOCTOU races, and validate
    // `pid` / `hwnd_id` on both fresh and cached frames so multi-window scenes never cross-contaminate.
    const std::uint64_t cap_seq = ext_hdr->captured_seq;
    const std::uint32_t cap_pid = ext_hdr->pid;
    const std::uint64_t cap_hwnd = ext_hdr->hwnd_id;
    const std::uint32_t raw_w = ext_hdr->width;
    const std::uint32_t raw_h = ext_hdr->height;

    const bool owner_matches =
        (cap_pid == 0U || cap_pid == ctx.window->pid) &&
        (cap_hwnd == 0ULL || cap_hwnd == ctx.window->hwnd_id);
    const bool has_usable_gl_frame =
        (cap_seq == next_req || cap_seq > 0ULL) &&
        owner_matches &&
        raw_w >= 8U && raw_w <= core::kAgentMaxFrameWidth &&
        raw_h >= 8U && raw_h <= core::kAgentMaxFrameHeight &&
        static_cast<std::size_t>(raw_w) * static_cast<std::size_t>(raw_h) * 4U <= core::kAgentFrameSlotBytes;
    if (!has_usable_gl_frame) {
        return false;
    }

    const int gw = static_cast<int>(raw_w);
    const int gh = static_cast<int>(raw_h);
    const auto* gl_px = reinterpret_cast<const std::uint32_t*>(base + sizeof(core::AgentExternalFrameHeader));

    RECT crc{};
    POINT cpt{0, 0};
    GetClientRect(ctx.hwnd, &crc);
    ClientToScreen(ctx.hwnd, &cpt);
    const int cw = std::max(1, static_cast<int>(crc.right - crc.left));
    const int ch = std::max(1, static_cast<int>(crc.bottom - crc.top));

    for (int row = 0; row < ch; ++row) {
        const int dy = cpt.y + row;
        if (dy < 0 || dy >= ctx.canvas_h) continue;
        const int sy = std::min(gh - 1, (row * gh) / ch);
        const std::uint32_t* srow = gl_px + static_cast<std::size_t>(sy) * gw;
        std::uint32_t* drow = ctx.canvas_bgra + static_cast<std::size_t>(dy) * ctx.canvas_w;
        if (cw == gw) {
            for (int col = 0; col < cw; ++col) {
                const int dx = cpt.x + col;
                if (dx < 0 || dx >= ctx.canvas_w) continue;
                drow[dx] = srow[col] | 0xFF000000U;
            }
        } else {
            for (int col = 0; col < cw; ++col) {
                const int dx = cpt.x + col;
                if (dx < 0 || dx >= ctx.canvas_w) continue;
                const int sx = std::min(gw - 1, (col * gw) / cw);
                drow[dx] = srow[sx] | 0xFF000000U;
            }
        }
    }

    ctx.content_captured = true;
    return true;
}

} // namespace isodesk::worker
