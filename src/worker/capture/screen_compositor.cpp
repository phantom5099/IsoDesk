#include "worker/capture/screen_compositor.hpp"

#include "core/text_codec.hpp"
#include "win32/wic_codec.hpp"
#include "win32/window_probe.hpp"
#include "worker/capture/cdp_provider.hpp"
#include "worker/capture/gl_shm_provider.hpp"
#include "worker/capture/wgc_provider.hpp"

#include <algorithm>
#include <cstring>
#include <format>

namespace isodesk::worker {

struct ScreenCompositor::PersistentDibSurface {
    win32::UniqueCreatedDc dc;
    win32::UniqueHbitmap dib;
    HGDIOBJ prev_obj{nullptr};
    std::uint32_t* pixels{nullptr};
    int width{0};
    int height{0};

    ~PersistentDibSurface() {
        Reset();
    }

    void Reset() noexcept {
        if (dc && prev_obj != nullptr) {
            SelectObject(dc.get(), prev_obj);
            prev_obj = nullptr;
        }
        pixels = nullptr;
        width = 0;
        height = 0;
        dib.reset();
        dc.reset();
    }

    [[nodiscard]] bool Ensure(HDC ref_dc, int w, int h) noexcept {
        if (w <= 0 || h <= 0) {
            return false;
        }
        if (dc && dib && pixels != nullptr && width == w && height == h) {
            return true;
        }
        Reset();

        win32::UniqueCreatedDc new_dc(CreateCompatibleDC(ref_dc));
        if (!new_dc) {
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* raw_bits = nullptr;
        win32::UniqueHbitmap new_dib(CreateDIBSection(ref_dc, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0));
        if (!new_dib || raw_bits == nullptr) {
            return false;
        }

        prev_obj = SelectObject(new_dc.get(), new_dib.get());
        dc = std::move(new_dc);
        dib = std::move(new_dib);
        pixels = static_cast<std::uint32_t*>(raw_bits);
        width = w;
        height = h;
        return true;
    }
};

ScreenCompositor::ScreenCompositor()
    : phys_surface_(std::make_unique<PersistentDibSurface>())
    , win_surface_(std::make_unique<PersistentDibSurface>())
    , out_surface_(std::make_unique<PersistentDibSurface>()) {}

ScreenCompositor::~ScreenCompositor() = default;

bool ScreenCompositor::EvaluateFrameCachePolicy(
    std::uint64_t top_hwnd_id,
    bool frame_visually_valid,
    std::uint64_t& in_out_cached_hwnd_id,
    int& in_out_black_streak,
    bool& out_should_store_cache) noexcept {
    out_should_store_cache = false;
    if (top_hwnd_id == 0ULL) {
        in_out_cached_hwnd_id = 0ULL;
        in_out_black_streak = 0;
        return false;
    }
    if (top_hwnd_id != in_out_cached_hwnd_id) {
        in_out_cached_hwnd_id = frame_visually_valid ? top_hwnd_id : 0ULL;
        in_out_black_streak = 0;
        out_should_store_cache = frame_visually_valid;
        return false;
    }
    if (frame_visually_valid) {
        in_out_black_streak = 0;
        out_should_store_cache = true;
        return false;
    }
    if (in_out_black_streak < kMaxBlackFallbackStreak) {
        ++in_out_black_streak;
        return true;
    }
    in_out_cached_hwnd_id = 0ULL;
    return false;
}

bool ScreenCompositor::Initialize(
    std::string_view profile_dir_utf8,
    bool host_fallback_mode,
    std::string& out_gl_frame_path) noexcept {
    host_fallback_mode_ = host_fallback_mode;
    out_gl_frame_path.clear();

    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_))) ||
        !wic_) {
        return false;
    }

    providers_.clear();
    providers_.push_back(std::make_unique<CdpFrameProvider>(profile_dir_utf8));

    auto gl_provider = std::make_unique<GlShmFrameProvider>();
    out_gl_frame_path = gl_provider->Initialize(profile_dir_utf8, host_fallback_mode);
    providers_.push_back(std::move(gl_provider));

    providers_.push_back(std::make_unique<WgcFrameProvider>());
    return true;
}

void ScreenCompositor::SyncStreamTargetFps(std::uint32_t target_fps) noexcept {
    for (const auto& provider : providers_) {
        provider->SetStreamTargetFps(target_fps);
    }
}

bool ScreenCompositor::CaptureAndEncode(
    core::PxSize physical_size,
    core::PxRect logical_viewport,
    std::span<const core::AgentWindowSummary> physical_windows,
    std::span<const core::AnchoredUiaElement> logical_anchors,
    win32::FileBackedFrameRing& frame_ring,
    bool encode_jpeg,
    bool annotate_som,
    std::string& out_jpeg_base64) {
    out_jpeg_base64.clear();

    SyncStreamTargetFps(frame_ring.PipTargetFps());

    const int phys_w = std::max(320, physical_size.width);
    const int phys_h = std::max(240, physical_size.height);
    const int out_w = std::clamp(logical_viewport.width, 320, phys_w);
    const int out_h = std::clamp(logical_viewport.height, 240, phys_h);
    const int ox = std::clamp(logical_viewport.x, 0, phys_w - out_w);
    const int oy = std::clamp(logical_viewport.y, 0, phys_h - out_h);
    const core::PxRect vp_rect{ox, oy, out_w, out_h};
    const std::size_t out_total_px = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h);

    const core::AgentWindowSummary* single_visible_win = nullptr;
    HWND single_visible_hwnd = nullptr;
    std::uint64_t top_visible_hwnd_id = 0ULL;
    std::size_t visible_count = 0U;

    for (const auto& w : physical_windows) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
        if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
            continue;
        }
        if (top_visible_hwnd_id == 0ULL) {
            top_visible_hwnd_id = w.hwnd_id;
        }
        if (visible_count == 0U) {
            single_visible_win = &w;
            single_visible_hwnd = hwnd;
        }
        ++visible_count;
    }

    if (top_visible_hwnd_id == 0ULL) {
        last_valid_frame_bgra_.clear();
        last_valid_w_ = 0;
        last_valid_h_ = 0;
        last_valid_hwnd_id_ = 0ULL;
        ring_valid_hwnd_id_ = 0ULL;
        black_fallback_streak_ = 0;
    } else if (top_visible_hwnd_id != last_valid_hwnd_id_) {
        last_valid_frame_bgra_.clear();
        last_valid_w_ = 0;
        last_valid_h_ = 0;
        last_valid_hwnd_id_ = 0ULL;
        black_fallback_streak_ = 0;
    }

    bool can_try_single_window_direct = false;
    if (visible_count == 1U && single_visible_win != nullptr && single_visible_hwnd != nullptr) {
        WindowCaptureContext probe_ctx{};
        probe_ctx.hwnd = single_visible_hwnd;
        probe_ctx.window = single_visible_win;
        probe_ctx.total_windows = 1U;
        probe_ctx.host_fallback_mode = host_fallback_mode_;
        probe_ctx.annotate_som = annotate_som;
        probe_ctx.viewport_rect = vp_rect;
        for (const auto& provider : providers_) {
            if (provider->SupportsDirectViewportCapture(probe_ctx)) {
                can_try_single_window_direct = true;
                break;
            }
        }
    }

    // Fast Path 1: Background PiP streaming of a single viewport-covering `PreGdi` window writes directly into
    // `frame_ring.bin`'s inactive back-slot — zero desktop `BitBlt`, zero DIB allocations, zero intermediate copies.
    if (!encode_jpeg && frame_ring.IsOpen() && can_try_single_window_direct) {
        const bool responsive = win32::IsWindowResponsive(single_visible_hwnd, 60U);
        const bool can_skip_unchanged =
            (frame_ring.LatestFrameSeq() > 0ULL && ring_valid_hwnd_id_ == top_visible_hwnd_id);
        bool fast_handled = false;
        core::PxRect candidate_cdp_rect{};

        (void)frame_ring.WriteFrameDirect(
            static_cast<std::uint32_t>(out_w),
            static_cast<std::uint32_t>(out_h),
            core::AgentSeatState::AgentActive,
            "Active",
            [&](std::uint8_t* dst_bytes, std::uint32_t dst_stride) -> bool {
                if (dst_stride != static_cast<std::uint32_t>(out_w * 4)) {
                    return false;
                }
                auto* slot_px = reinterpret_cast<std::uint32_t*>(dst_bytes);

                WindowCaptureContext wctx{};
                wctx.hwnd = single_visible_hwnd;
                wctx.window = single_visible_win;
                wctx.total_windows = 1U;
                wctx.host_fallback_mode = host_fallback_mode_;
                wctx.is_responsive = responsive;
                wctx.allow_unchanged_skip = can_skip_unchanged;
                wctx.annotate_som = false;
                wctx.high_priority_capture = false;
                wctx.wic = wic_.Get();
                wctx.canvas_bgra = slot_px;
                wctx.canvas_w = out_w;
                wctx.canvas_h = out_h;
                wctx.canvas_origin = {ox, oy};
                wctx.viewport_rect = vp_rect;
                wctx.out_full_bleed_doc_rect = &candidate_cdp_rect;

                for (const auto& provider : providers_) {
                    if (provider->TryCapture(wctx, CaptureStage::PreGdi)) {
                        break;
                    }
                }
                if (!wctx.content_captured) {
                    return false;
                }

                fast_handled = true;
                active_cdp_doc_rect_ = candidate_cdp_rect;
                if (wctx.unchanged_since_last_push) {
                    return false;
                }

                const bool non_black = HasNonBlackRegion(slot_px, out_w, out_h, 0, 0, out_w, out_h);
                bool should_store = false;
                const bool hold_prev = EvaluateFrameCachePolicy(
                    top_visible_hwnd_id,
                    non_black,
                    last_valid_hwnd_id_,
                    black_fallback_streak_,
                    should_store);

                if (hold_prev) {
                    if (ring_valid_hwnd_id_ == top_visible_hwnd_id && frame_ring.LatestFrameSeq() > 0ULL) {
                        return false;
                    }
                    if (last_valid_w_ == out_w && last_valid_h_ == out_h &&
                        last_valid_frame_bgra_.size() == out_total_px) {
                        std::memcpy(slot_px, last_valid_frame_bgra_.data(), out_total_px * sizeof(std::uint32_t));
                        ring_valid_hwnd_id_ = top_visible_hwnd_id;
                        return true;
                    }
                }

                if (non_black) {
                    ring_valid_hwnd_id_ = top_visible_hwnd_id;
                    if (should_store && (last_valid_frame_bgra_.size() != out_total_px ||
                                         ((++fast_push_counter_ & 15U) == 1U))) {
                        last_valid_frame_bgra_.assign(slot_px, slot_px + out_total_px);
                        last_valid_w_ = out_w;
                        last_valid_h_ = out_h;
                    }
                } else {
                    ring_valid_hwnd_id_ = 0ULL;
                }
                return true;
            });

        if (fast_handled) {
            return true;
        }
    }

    win32::ScopedWindowDc screen_dc(nullptr);
    if (!out_surface_->Ensure(screen_dc.Get(), out_w, out_h)) {
        return false;
    }
    std::uint32_t* out_px = out_surface_->pixels;
    active_cdp_doc_rect_ = {};
    bool any_meaningful_window = false;
    bool direct_to_out_captured = false;

    // Fast Path 2: Single-window `PreGdi` capture directly into `out_surface_` when JPEG/SoM encoding is needed,
    // still bypassing the 1920x1080 virtual-desktop `BitBlt` and `phys_surface_` crop.
    if (can_try_single_window_direct) {
        const bool responsive = win32::IsWindowResponsive(single_visible_hwnd, 80U);
        WindowCaptureContext wctx{};
        wctx.hwnd = single_visible_hwnd;
        wctx.window = single_visible_win;
        wctx.total_windows = 1U;
        wctx.host_fallback_mode = host_fallback_mode_;
        wctx.is_responsive = responsive;
        wctx.annotate_som = annotate_som;
        wctx.high_priority_capture = encode_jpeg;
        wctx.wic = wic_.Get();
        wctx.canvas_bgra = out_px;
        wctx.canvas_w = out_w;
        wctx.canvas_h = out_h;
        wctx.canvas_origin = {ox, oy};
        wctx.viewport_rect = vp_rect;
        wctx.out_full_bleed_doc_rect = &active_cdp_doc_rect_;

        for (const auto& provider : providers_) {
            if (provider->TryCapture(wctx, CaptureStage::PreGdi)) {
                any_meaningful_window = true;
                break;
            }
        }
        direct_to_out_captured = wctx.content_captured;
    }

    if (!direct_to_out_captured) {
        if (!phys_surface_->Ensure(screen_dc.Get(), phys_w, phys_h)) {
            return false;
        }
        HDC phys_dc = phys_surface_->dc.get();
        std::uint32_t* phys_px = phys_surface_->pixels;

        if (!host_fallback_mode_) {
            (void)BitBlt(phys_dc, 0, 0, phys_w, phys_h, screen_dc.Get(), 0, 0, SRCCOPY);
        } else {
            RECT bg_rc{0, 0, phys_w, phys_h};
            win32::UniqueGdiObject dark_bg(CreateSolidBrush(RGB(18, 22, 30)));
            FillRect(phys_dc, &bg_rc, static_cast<HBRUSH>(dark_bg.get()));
        }

        for (auto it = physical_windows.rbegin(); it != physical_windows.rend(); ++it) {
            HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(it->hwnd_id));
            if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
                continue;
            }

            const bool responsive = win32::IsWindowResponsive(hwnd, 80U);

            WindowCaptureContext wctx{};
            wctx.hwnd = hwnd;
            wctx.window = &(*it);
            wctx.total_windows = physical_windows.size();
            wctx.host_fallback_mode = host_fallback_mode_;
            wctx.is_responsive = responsive;
            wctx.annotate_som = annotate_som;
            wctx.high_priority_capture = encode_jpeg;
            wctx.wic = wic_.Get();
            wctx.canvas_bgra = phys_px;
            wctx.canvas_w = phys_w;
            wctx.canvas_h = phys_h;
            wctx.canvas_origin = {0, 0};
            wctx.viewport_rect = vp_rect;
            wctx.out_full_bleed_doc_rect = &active_cdp_doc_rect_;

            bool forbid_gdi = false;
            for (const auto& provider : providers_) {
                if (provider->ForbidsGdiPrint(wctx)) {
                    forbid_gdi = true;
                }
                if (provider->TryCapture(wctx, CaptureStage::PreGdi)) {
                    any_meaningful_window = true;
                }
            }

            if (!wctx.content_captured && !forbid_gdi && responsive) {
                const int ww = std::clamp(it->bounds_px.width, 16, phys_w);
                const int wh = std::clamp(it->bounds_px.height, 16, phys_h);
                const int local_in_x = std::min(24, ww / 4);
                const int local_in_y = std::min(56, wh / 3);
                const int local_in_w = std::max(8, ww - local_in_x * 2);
                const int local_in_h = std::max(8, wh - local_in_y - local_in_x);

                if (win_surface_->Ensure(screen_dc.Get(), ww, wh)) {
                    HDC win_dc = win_surface_->dc.get();
                    std::uint32_t* wpx = win_surface_->pixels;
                    std::memset(wpx, 0, static_cast<std::size_t>(ww) * wh * 4U);

                    bool got_non_black = false;
                    if (PrintWindow(hwnd, win_dc, PW_RENDERFULLCONTENT) &&
                        HasNonBlackRegion(wpx, ww, wh, 0, 0, ww, wh)) {
                        got_non_black = true;
                    } else if (win32::IsWindowResponsive(hwnd, 50U)) {
                        std::memset(wpx, 0, static_cast<std::size_t>(ww) * wh * 4U);
                        if (PrintWindow(hwnd, win_dc, 0) &&
                            HasNonBlackRegion(wpx, ww, wh, 0, 0, ww, wh)) {
                            got_non_black = true;
                        }
                    }

                    if (got_non_black) {
                        const bool pw_varied = HasVariedVisualContent(
                            wpx, ww, wh, local_in_x, local_in_y, local_in_w, local_in_h);
                        (void)BitBlt(phys_dc, it->bounds_px.x, it->bounds_px.y, ww, wh, win_dc, 0, 0, SRCCOPY);
                        if (pw_varied) {
                            wctx.content_captured = true;
                            any_meaningful_window = true;
                        }
                    }
                }
            }

            for (const auto& provider : providers_) {
                if (provider->TryCapture(wctx, CaptureStage::PostGdi)) {
                    any_meaningful_window = true;
                }
            }
        }

        for (int row = 0; row < out_h; ++row) {
            const std::uint32_t* __restrict srow = phys_px + static_cast<std::size_t>(oy + row) * phys_w + ox;
            std::uint32_t* __restrict drow = out_px + static_cast<std::size_t>(row) * out_w;
            for (int col = 0; col < out_w; ++col) {
                drow[col] = srow[col] | 0xFF000000U;
            }
        }
    }

    if (top_visible_hwnd_id != 0ULL) {
        const bool non_black = HasNonBlackRegion(out_px, out_w, out_h, 0, 0, out_w, out_h);
        const bool visually_valid = non_black &&
            (any_meaningful_window || HasVariedVisualContent(out_px, out_w, out_h, 0, 0, out_w, out_h));
        bool should_store = false;
        const bool hold_prev = EvaluateFrameCachePolicy(
            top_visible_hwnd_id,
            visually_valid,
            last_valid_hwnd_id_,
            black_fallback_streak_,
            should_store);

        if (should_store) {
            last_valid_frame_bgra_.assign(out_px, out_px + out_total_px);
            last_valid_w_ = out_w;
            last_valid_h_ = out_h;
        } else if (hold_prev &&
                   last_valid_w_ == out_w &&
                   last_valid_h_ == out_h &&
                   last_valid_frame_bgra_.size() == out_total_px) {
            std::memcpy(out_px, last_valid_frame_bgra_.data(), out_total_px * sizeof(std::uint32_t));
        }
        ring_valid_hwnd_id_ = HasNonBlackRegion(out_px, out_w, out_h, 0, 0, out_w, out_h)
            ? top_visible_hwnd_id
            : 0ULL;
    }

    if (frame_ring.IsOpen()) {
        frame_ring.WriteFrameBgra(
            out_px,
            static_cast<std::uint32_t>(out_w),
            static_cast<std::uint32_t>(out_h),
            static_cast<std::uint32_t>(out_w * 4),
            core::AgentSeatState::AgentActive,
            "Active");
    }

    if (encode_jpeg && wic_) {
        if (annotate_som && !logical_anchors.empty()) {
            HDC out_dc = out_surface_->dc.get();
            win32::UniqueGdiObject box_pen(CreatePen(PS_SOLID, 2, RGB(0, 210, 255)));
            win32::UniqueGdiObject tag_bg(CreateSolidBrush(RGB(12, 32, 48)));
            win32::ScopedSelectObject sel_pen(out_dc, box_pen.get());
            win32::ScopedSelectObject sel_brush(out_dc, GetStockObject(NULL_BRUSH));
            SetBkMode(out_dc, TRANSPARENT);
            SetTextColor(out_dc, RGB(120, 240, 255));

            for (const auto& a : logical_anchors) {
                Rectangle(
                    out_dc,
                    a.bounds_px.x,
                    a.bounds_px.y,
                    a.bounds_px.Right(),
                    a.bounds_px.Bottom());
                const std::wstring tag = std::format(L"#{}", a.anchor_id);
                RECT tag_rc{
                    a.bounds_px.x,
                    std::max(0, a.bounds_px.y - 18),
                    std::min(out_w, a.bounds_px.x + 36),
                    std::max(18, a.bounds_px.y),
                };
                FillRect(out_dc, &tag_rc, static_cast<HBRUSH>(tag_bg.get()));
                DrawTextW(out_dc, tag.c_str(), -1, &tag_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
            }

            for (std::size_t i = 0; i < out_total_px; ++i) {
                out_px[i] |= 0xFF000000U;
            }
        }

        std::vector<std::uint8_t> jpg_bytes;
        if (win32::EncodeBgraToJpeg(wic_.Get(), out_px, out_w, out_h, out_w * 4, 0.80f, jpg_bytes)) {
            out_jpeg_base64 = core::EncodeBase64(jpg_bytes);
        }
    }

    return true;
}

} // namespace isodesk::worker
