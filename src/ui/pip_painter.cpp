#include "ui/pip_painter.hpp"

#include "win32/utf8.hpp"

#include <algorithm>
#include <cwchar>
#include <format>
#include <string>

namespace isodesk::ui {

namespace {

void DrawFramelessDropShadow(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* brush,
    float w,
    float h,
    float radius) noexcept {
    if (brush == nullptr) return;
    brush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f));
    for (int layer = 5; layer >= 1; --layer) {
        const float sp = static_cast<float>(layer) * 2.3f;
        const float yo = static_cast<float>(layer) * 1.8f;
        brush->SetOpacity(0.115f - static_cast<float>(layer) * 0.018f);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(-sp, -sp + yo, w + sp, h + sp + yo),
                radius + sp * 0.35f,
                radius + sp * 0.35f),
            brush);
    }
    brush->SetOpacity(1.0f);
}

void ConfigureSingleLineFormat(IDWriteTextFormat* fmt, bool center_horiz) noexcept {
    if (fmt == nullptr) return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (center_horiz) {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

} // namespace

core::Status PipPainter::EnsureTextFormats(render::GraphicsDevice& gfx) {
    if (title_fmt_ && title_compact_fmt_ && btn_fmt_ && btn_compact_fmt_) {
        return {};
    }
    IDWriteFactory* dw = gfx.DWriteFactory();
    if (dw == nullptr) {
        return {};
    }

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        12.0f,
        L"zh-CN",
        &title_fmt_);
    ConfigureSingleLineFormat(title_fmt_.Get(), false);

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        10.5f,
        L"zh-CN",
        &title_compact_fmt_);
    ConfigureSingleLineFormat(title_compact_fmt_.Get(), false);

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        11.2f,
        L"zh-CN",
        &btn_fmt_);
    ConfigureSingleLineFormat(btn_fmt_.Get(), true);

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        10.2f,
        L"zh-CN",
        &btn_compact_fmt_);
    ConfigureSingleLineFormat(btn_compact_fmt_.Get(), true);
    return {};
}

void PipPainter::EnsureDeviceResources(ID2D1DeviceContext* dc, float scrim_h) noexcept {
    if (dc != bound_dc_) {
        solid_brush_.Reset();
        frame_brush_.Reset();
        scrim_grad_brush_.Reset();
        cached_scrim_h_ = 0.0f;
        bound_dc_ = dc;
    }
    if (!solid_brush_) {
        (void)dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.92f), &solid_brush_);
    }
    if (!frame_brush_) {
        D2D1_BITMAP_BRUSH_PROPERTIES1 bprops = D2D1::BitmapBrushProperties1(
            D2D1_EXTEND_MODE_CLAMP,
            D2D1_EXTEND_MODE_CLAMP,
            D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR);
        (void)dc->CreateBitmapBrush(nullptr, bprops, &frame_brush_);
    }
    if (!scrim_grad_brush_ || cached_scrim_h_ != scrim_h) {
        scrim_grad_brush_.Reset();
        const D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f)},
            {1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f)},
        };
        win32::ComPtr<ID2D1GradientStopCollection> gsc;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &gsc)) && gsc) {
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, scrim_h)),
                    gsc.Get(),
                    &scrim_grad_brush_))) {
                cached_scrim_h_ = scrim_h;
            }
        }
    }
}

void PipPainter::Paint(
    ID2D1DeviceContext* dc,
    const PipPaintState& st,
    float pad_shadow) {
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(pad_shadow, pad_shadow));

    const float w = st.card_size_dip.width;
    const float h = st.card_size_dip.height;
    const float radius = st.expanded ? 12.0f : 10.5f;
    const float scrim_h = st.expanded ? 46.0f : 34.0f;

    EnsureDeviceResources(dc, scrim_h);
    DrawFramelessDropShadow(dc, solid_brush_.Get(), w, h, radius);

    const D2D1_ROUNDED_RECT clip_rr = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), radius, radius);

    // Single-pass hardware rounded-rect rasterization via `ID2D1BitmapBrush1` — zero offscreen `PushLayer` texture.
    if (st.frame_bmp != nullptr && st.frame_w > 0 && st.frame_h > 0 && frame_brush_) {
        const D2D1_SIZE_F bmp_dip = st.frame_bmp->GetSize();
        if (bmp_dip.width > 0.0f && bmp_dip.height > 0.0f) {
            frame_brush_->SetBitmap(st.frame_bmp);
            frame_brush_->SetTransform(D2D1::Matrix3x2F::Scale(w / bmp_dip.width, h / bmp_dip.height));
            dc->FillRoundedRectangle(clip_rr, frame_brush_.Get());
            frame_brush_->SetBitmap(nullptr);
        }

        if (solid_brush_ && st.last_action_px.x >= 0 && st.last_action_px.y >= 0 && st.ripple_progress < 1.0f) {
            const float rx = (static_cast<float>(st.last_action_px.x) / static_cast<float>(st.frame_w)) * w;
            const float ry = (static_cast<float>(st.last_action_px.y) / static_cast<float>(st.frame_h)) * h;
            const float r_rip = (st.expanded ? 6.0f : 4.0f) + st.ripple_progress * (st.expanded ? 22.0f : 14.0f);
            solid_brush_->SetColor(D2D1::ColorF(0.22f, 0.90f, 1.0f, (1.0f - st.ripple_progress) * 0.85f));
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rx, ry), r_rip, r_rip), solid_brush_.Get(), 1.8f);
        }
    } else if (solid_brush_) {
        solid_brush_->SetColor(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.92f));
        dc->FillRoundedRectangle(clip_rr, solid_brush_.Get());
        IDWriteTextFormat* bfmt = st.expanded ? btn_fmt_.Get() : btn_compact_fmt_.Get();
        if (bfmt != nullptr) {
            solid_brush_->SetColor(D2D1::ColorF(0.82f, 0.86f, 0.92f, 0.80f));
            const wchar_t* msg = L"正在加载画面...";
            dc->DrawText(
                msg,
                static_cast<UINT32>(wcslen(msg)),
                bfmt,
                D2D1::RectF(0.0f, 0.0f, w, h),
                solid_brush_.Get());
        }
    }

    // Keep top controls hidden unless hovered or human intervention is active so PiP stays unobstructed.
    const bool show_overlay = st.mouse_inside || st.awaiting_help || st.ai_paused;
    if (show_overlay && solid_brush_) {
        if (scrim_grad_brush_) {
            // Extend rounded rect below `scrim_h` where clamped gradient alpha is 0 so top corners match `clip_rr`
            // without requiring an offscreen geometric clip layer.
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, std::min(h, scrim_h + radius)), radius, radius),
                scrim_grad_brush_.Get());
        }

        const float dot_x = st.expanded ? 14.0f : 11.0f;
        const float dot_y = st.expanded ? 20.5f : 16.0f;
        const float dot_r = st.expanded ? 4.0f : 3.2f;
        if (st.awaiting_help || st.ai_paused) {
            solid_brush_->SetColor(D2D1::ColorF(1.0f, 0.72f, 0.20f, 0.98f));
        } else {
            solid_brush_->SetColor(D2D1::ColorF(0.25f, 0.90f, 0.65f, 0.98f));
        }
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dot_x, dot_y), dot_r, dot_r), solid_brush_.Get());

        std::string label_utf8;
        if (st.expanded) {
            if (st.awaiting_help && !st.status.active_reason_utf8.empty()) {
                label_utf8 = "AI 请求协助: " + st.status.active_reason_utf8;
            } else if (st.ai_paused) {
                label_utf8 = std::format("已暂停 AI · S{}", st.status.session_id);
            } else {
                label_utf8 = std::format("S{} · 实时画面", st.status.session_id);
            }
        } else {
            label_utf8 = st.ai_paused ? "已暂停" : std::format("S{}", st.status.session_id);
        }
        const std::wstring wlabel = win32::Utf8ToWide(label_utf8);
        IDWriteTextFormat* tfmt = st.expanded ? title_fmt_.Get() : title_compact_fmt_.Get();
        const float max_r = st.expanded ? (st.btn_pause_or_resume_dip.x - 8.0f) : (st.btn_expand_dip.x - 6.0f);
        if (tfmt != nullptr && max_r > 24.0f) {
            solid_brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f));
            dc->DrawText(
                wlabel.c_str(),
                static_cast<UINT32>(wlabel.size()),
                tfmt,
                D2D1::RectF(st.expanded ? 24.0f : 18.0f, 0.0f, max_r, st.expanded ? 40.0f : 31.0f),
                solid_brush_.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        IDWriteTextFormat* bfmt = st.expanded ? btn_fmt_.Get() : btn_compact_fmt_.Get();
        const float pill_r = st.expanded ? 6.5f : 5.5f;
        auto draw_overlay_btn = [&](const core::DipRect& r, const wchar_t* txt, int id, int tone) {
            if (r.width <= 1.0f) return;
            const bool hov = (st.hovered_btn == id);
            const D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(
                D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height),
                pill_r,
                pill_r);
            if (tone == 1) {
                solid_brush_->SetColor(D2D1::ColorF(0.10f, 0.66f, 0.44f, hov ? 0.96f : 0.86f));
            } else if (tone == 2) {
                solid_brush_->SetColor(D2D1::ColorF(0.85f, 0.50f, 0.10f, hov ? 0.95f : 0.84f));
            } else if (tone == 3) {
                solid_brush_->SetColor(hov
                    ? D2D1::ColorF(0.82f, 0.22f, 0.26f, 0.92f)
                    : D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.66f));
            } else {
                solid_brush_->SetColor(D2D1::ColorF(0.08f, 0.10f, 0.14f, hov ? 0.86f : 0.66f));
            }
            dc->FillRoundedRectangle(brr, solid_brush_.Get());
            solid_brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f));
            if (bfmt != nullptr) {
                dc->DrawText(
                    txt,
                    static_cast<UINT32>(wcslen(txt)),
                    bfmt,
                    D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height),
                    solid_brush_.Get());
            }
        };

        if (st.expanded) {
            if (st.awaiting_help) {
                draw_overlay_btn(st.btn_pause_or_resume_dip, L"✓ 完成继续", 2, 1);
            } else if (st.ai_paused) {
                draw_overlay_btn(st.btn_pause_or_resume_dip, L"▶ 恢复 AI", 2, 2);
            } else {
                draw_overlay_btn(st.btn_pause_or_resume_dip, L"⏸ 暂停 AI", 2, 0);
            }
            draw_overlay_btn(st.btn_expand_dip, L"小窗", 1, 0);
            draw_overlay_btn(st.btn_minimize_dip, L"—", 4, 0);
            draw_overlay_btn(st.btn_stop_seat_dip, L"×", 3, 3);
        } else {
            draw_overlay_btn(st.btn_expand_dip, L"放大", 1, 0);
            draw_overlay_btn(st.btn_minimize_dip, L"—", 4, 0);
            draw_overlay_btn(st.btn_stop_seat_dip, L"×", 3, 3);
        }
    }
}

} // namespace isodesk::ui
