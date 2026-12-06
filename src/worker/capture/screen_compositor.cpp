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
    out_gl_frame_path = gl_provider->Initialize(profile_dir_utf8);
    providers_.push_back(std::move(gl_provider));

    providers_.push_back(std::make_unique<WgcFrameProvider>());
    return true;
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

    const int phys_w = std::max(320, physical_size.width);
    const int phys_h = std::max(240, physical_size.height);
    const int out_w = std::clamp(logical_viewport.width, 320, phys_w);
    const int out_h = std::clamp(logical_viewport.height, 240, phys_h);
    const int ox = std::clamp(logical_viewport.x, 0, phys_w - out_w);
    const int oy = std::clamp(logical_viewport.y, 0, phys_h - out_h);

    win32::ScopedWindowDc screen_dc(nullptr);
    win32::UniqueCreatedDc phys_dc(CreateCompatibleDC(screen_dc.Get()));
    if (!phys_dc) {
        return false;
    }

    BITMAPINFO pbmi{};
    pbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    pbmi.bmiHeader.biWidth = phys_w;
    pbmi.bmiHeader.biHeight = -phys_h;
    pbmi.bmiHeader.biPlanes = 1;
    pbmi.bmiHeader.biBitCount = 32;
    pbmi.bmiHeader.biCompression = BI_RGB;

    void* phys_bits = nullptr;
    win32::UniqueHbitmap phys_dib(CreateDIBSection(screen_dc.Get(), &pbmi, DIB_RGB_COLORS, &phys_bits, nullptr, 0));
    if (!phys_dib || phys_bits == nullptr) {
        return false;
    }
    win32::ScopedSelectObject sel_phys(phys_dc.get(), phys_dib.get());

    if (!host_fallback_mode_) {
        (void)BitBlt(phys_dc.get(), 0, 0, phys_w, phys_h, screen_dc.Get(), 0, 0, SRCCOPY);
    } else {
        RECT bg_rc{0, 0, phys_w, phys_h};
        win32::UniqueGdiObject dark_bg(CreateSolidBrush(RGB(18, 22, 30)));
        FillRect(phys_dc.get(), &bg_rc, static_cast<HBRUSH>(dark_bg.get()));
    }

    active_cdp_doc_rect_ = {};
    auto* phys_px = static_cast<std::uint32_t*>(phys_bits);
    bool any_meaningful_window = false;

    for (auto it = physical_windows.rbegin(); it != physical_windows.rend(); ++it) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(it->hwnd_id));
        if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) {
            continue;
        }

        // Probe responsiveness once up front so out-of-band providers and GDI fallback stay non-blocking (`S-W01`).
        const bool responsive = win32::IsWindowResponsive(hwnd, 80U);

        WindowCaptureContext wctx{};
        wctx.hwnd = hwnd;
        wctx.window = &(*it);
        wctx.total_windows = physical_windows.size();
        wctx.host_fallback_mode = host_fallback_mode_;
        wctx.is_responsive = responsive;
        wctx.content_captured = false;
        wctx.annotate_som = annotate_som;
        wctx.high_priority_capture = encode_jpeg;
        wctx.wic = wic_.Get();
        wctx.canvas_bgra = phys_px;
        wctx.canvas_w = phys_w;
        wctx.canvas_h = phys_h;
        wctx.viewport_rect = {ox, oy, out_w, out_h};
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

            BITMAPINFO wbmi{};
            wbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            wbmi.bmiHeader.biWidth = ww;
            wbmi.bmiHeader.biHeight = -wh;
            wbmi.bmiHeader.biPlanes = 1;
            wbmi.bmiHeader.biBitCount = 32;
            wbmi.bmiHeader.biCompression = BI_RGB;

            void* win_bits = nullptr;
            win32::UniqueCreatedDc win_dc(CreateCompatibleDC(screen_dc.Get()));
            win32::UniqueHbitmap win_bmp(CreateDIBSection(screen_dc.Get(), &wbmi, DIB_RGB_COLORS, &win_bits, nullptr, 0));
            if (win_dc && win_bmp && win_bits != nullptr) {
                win32::ScopedSelectObject sel_win(win_dc.get(), win_bmp.get());
                const auto* wpx = static_cast<const std::uint32_t*>(win_bits);

                bool got_non_black = false;
                if (PrintWindow(hwnd, win_dc.get(), PW_RENDERFULLCONTENT) &&
                    HasNonBlackRegion(wpx, ww, wh, 0, 0, ww, wh)) {
                    got_non_black = true;
                } else if (win32::IsWindowResponsive(hwnd, 50U)) {
                    std::memset(win_bits, 0, static_cast<std::size_t>(ww) * wh * 4U);
                    if (PrintWindow(hwnd, win_dc.get(), 0) &&
                        HasNonBlackRegion(wpx, ww, wh, 0, 0, ww, wh)) {
                        got_non_black = true;
                    }
                }

                if (got_non_black) {
                    const bool pw_varied = HasVariedVisualContent(
                        wpx, ww, wh, local_in_x, local_in_y, local_in_w, local_in_h);
                    (void)BitBlt(phys_dc.get(), it->bounds_px.x, it->bounds_px.y, ww, wh, win_dc.get(), 0, 0, SRCCOPY);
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

    // Crop the logical viewport into a dedicated output DIB so PiP and JPEG always match `logical_viewport` 1:1.
    win32::UniqueCreatedDc out_dc(CreateCompatibleDC(screen_dc.Get()));
    BITMAPINFO obmi{};
    obmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    obmi.bmiHeader.biWidth = out_w;
    obmi.bmiHeader.biHeight = -out_h;
    obmi.bmiHeader.biPlanes = 1;
    obmi.bmiHeader.biBitCount = 32;
    obmi.bmiHeader.biCompression = BI_RGB;

    void* out_bits = nullptr;
    win32::UniqueHbitmap out_dib(CreateDIBSection(screen_dc.Get(), &obmi, DIB_RGB_COLORS, &out_bits, nullptr, 0));
    if (!out_dc || !out_dib || out_bits == nullptr) {
        return false;
    }
    win32::ScopedSelectObject sel_out(out_dc.get(), out_dib.get());

    auto* out_px = static_cast<std::uint32_t*>(out_bits);
    for (int row = 0; row < out_h; ++row) {
        const std::uint32_t* srow = phys_px + static_cast<std::size_t>(oy + row) * phys_w + ox;
        std::uint32_t* drow = out_px + static_cast<std::size_t>(row) * out_w;
        for (int col = 0; col < out_w; ++col) {
            drow[col] = srow[col] | 0xFF000000U;
        }
    }

    const std::size_t out_total_px = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h);
    if (!physical_windows.empty()) {
        if (any_meaningful_window || HasVariedVisualContent(out_px, out_w, out_h, 0, 0, out_w, out_h)) {
            last_valid_frame_bgra_.assign(out_px, out_px + out_total_px);
            last_valid_w_ = out_w;
            last_valid_h_ = out_h;
        } else if (last_valid_w_ == out_w &&
                   last_valid_h_ == out_h &&
                   last_valid_frame_bgra_.size() == out_total_px) {
            std::memcpy(out_px, last_valid_frame_bgra_.data(), out_total_px * sizeof(std::uint32_t));
        }
    } else {
        last_valid_frame_bgra_.clear();
        last_valid_w_ = 0;
        last_valid_h_ = 0;
    }

    if (frame_ring.IsOpen()) {
        frame_ring.WriteFrameBgra(
            out_bits,
            static_cast<std::uint32_t>(out_w),
            static_cast<std::uint32_t>(out_h),
            static_cast<std::uint32_t>(out_w * 4),
            core::AgentSeatState::AgentActive,
            "Active");
    }

    if (encode_jpeg && wic_) {
        if (annotate_som && !logical_anchors.empty()) {
            win32::UniqueGdiObject box_pen(CreatePen(PS_SOLID, 2, RGB(0, 210, 255)));
            win32::UniqueGdiObject tag_bg(CreateSolidBrush(RGB(12, 32, 48)));
            win32::ScopedSelectObject sel_pen(out_dc.get(), box_pen.get());
            win32::ScopedSelectObject sel_brush(out_dc.get(), GetStockObject(NULL_BRUSH));
            SetBkMode(out_dc.get(), TRANSPARENT);
            SetTextColor(out_dc.get(), RGB(120, 240, 255));

            for (const auto& a : logical_anchors) {
                Rectangle(
                    out_dc.get(),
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
                FillRect(out_dc.get(), &tag_rc, static_cast<HBRUSH>(tag_bg.get()));
                DrawTextW(out_dc.get(), tag.c_str(), -1, &tag_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
            }

            for (std::size_t i = 0; i < out_total_px; ++i) {
                out_px[i] |= 0xFF000000U;
            }
        }

        std::vector<std::uint8_t> jpg_bytes;
        if (win32::EncodeBgraToJpeg(wic_.Get(), out_bits, out_w, out_h, out_w * 4, 0.80f, jpg_bytes)) {
            out_jpeg_base64 = core::EncodeBase64(jpg_bytes);
        }
    }

    return true;
}

} // namespace isodesk::worker
