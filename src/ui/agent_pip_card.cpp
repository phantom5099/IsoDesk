#include "ui/agent_pip_card.hpp"

#include "platform/dpi_helpers.hpp"
#include "platform/encoding.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <format>

namespace peek::ui {

namespace {

constexpr const wchar_t* kAgentPipWndClass = L"PeekDeckAgentPipCardWnd";
constexpr UINT_PTR kTimerPollFrame = 77;
constexpr float kPadShadow = 14.0f;
constexpr float kCompactBaseH = 162.0f;

std::string VkToChordName(WPARAM vk) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    std::string key;
    switch (vk) {
        case VK_RETURN: key = "Enter"; break;
        case VK_ESCAPE: key = "Escape"; break;
        case VK_TAB: key = "Tab"; break;
        case VK_BACK: key = "Backspace"; break;
        case VK_DELETE: key = "Delete"; break;
        case VK_HOME: key = "Home"; break;
        case VK_END: key = "End"; break;
        case VK_PRIOR: key = "PageUp"; break;
        case VK_NEXT: key = "PageDown"; break;
        case VK_UP: key = "Up"; break;
        case VK_DOWN: key = "Down"; break;
        case VK_LEFT: key = "Left"; break;
        case VK_RIGHT: key = "Right"; break;
        default:
            if (ctrl || alt) {
                if (vk >= 'A' && vk <= 'Z') {
                    key.push_back(static_cast<char>(vk));
                } else if (vk >= '0' && vk <= '9') {
                    key.push_back(static_cast<char>(vk));
                }
            } else if (vk >= VK_F1 && vk <= VK_F12) {
                key = std::format("F{}", static_cast<int>(vk - VK_F1 + 1));
            }
            break;
    }
    if (key.empty()) return {};

    std::string out;
    if (ctrl) out += "Ctrl+";
    if (alt) out += "Alt+";
    if (shift) out += "Shift+";
    out += key;
    return out;
}

void DrawFramelessDropShadow(ID2D1DeviceContext* dc, float w, float h, float radius) noexcept {
    platform::ComPtr<ID2D1SolidColorBrush> sh;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f), &sh);
    if (!sh) return;
    for (int layer = 5; layer >= 1; --layer) {
        const float sp = static_cast<float>(layer) * 2.3f;
        const float yo = static_cast<float>(layer) * 1.8f;
        sh->SetOpacity(0.115f - static_cast<float>(layer) * 0.018f);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(-sp, -sp + yo, w + sp, h + sp + yo),
                radius + sp * 0.35f,
                radius + sp * 0.35f),
            sh.Get());
    }
}

} // namespace

AgentPipCard::~AgentPipCard() {
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        if (poll_timer_active_) {
            KillTimer(hwnd_, kTimerPollFrame);
            poll_timer_active_ = false;
        }
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

core::Status AgentPipCard::Create(
    HINSTANCE instance,
    render::GraphicsDevice& gfx,
    platform::AgentSeatBroker& broker) {
    instance_ = instance;
    gfx_ = &gfx;
    broker_ = &broker;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &AgentPipCard::WndProcStatic;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kAgentPipWndClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kAgentPipWndClass,
        L"IsoDesk PiP",
        WS_POPUP,
        100,
        100,
        260,
        200,
        nullptr,
        nullptr,
        instance_,
        this);
    if (hwnd_ == nullptr) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed to create AgentPipCard window",
            static_cast<std::int32_t>(GetLastError())));
    }

    const float dpi = platform::DpiHelpers::GetWindowDpiScale(hwnd_);
    surface_.SetDpiScale(dpi);
    if (auto st = surface_.Bind(gfx, hwnd_, {260, 200}); !st) {
        return st;
    }
    return EnsureTextFormats();
}

core::Status AgentPipCard::EnsureTextFormats() {
    if (title_fmt_ && title_compact_fmt_ && btn_fmt_ && btn_compact_fmt_) {
        return {};
    }
    IDWriteFactory* dw = gfx_->DWriteFactory();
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
    if (title_fmt_) {
        title_fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        title_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        10.5f,
        L"zh-CN",
        &title_compact_fmt_);
    if (title_compact_fmt_) {
        title_compact_fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        title_compact_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        11.2f,
        L"zh-CN",
        &btn_fmt_);
    if (btn_fmt_) {
        btn_fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        btn_fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        btn_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        10.2f,
        L"zh-CN",
        &btn_compact_fmt_);
    if (btn_compact_fmt_) {
        btn_compact_fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        btn_compact_fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        btn_compact_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    return {};
}

void AgentPipCard::ApplyLayoutGeometry(bool expand_mode) {
    if (hwnd_ == nullptr) return;
    expanded_ = expand_mode;

    const float dpi = platform::DpiHelpers::GetWindowDpiScale(hwnd_);
    surface_.SetDpiScale(dpi);
    const core::PxRect mon = platform::DpiHelpers::GetPrimaryMonitorRectPx();
    const float aspect = (frame_w_ > 0 && frame_h_ > 0)
        ? (static_cast<float>(frame_w_) / static_cast<float>(frame_h_))
        : (4.0f / 3.0f);

    if (expanded_) {
        const float mon_w_dip = static_cast<float>(mon.width) / dpi;
        const float mon_h_dip = static_cast<float>(mon.height) / dpi;
        float target_h = std::clamp(std::round(mon_h_dip * 0.64f), 400.0f, 680.0f);
        float target_w = std::round(target_h * aspect);
        if (target_w > mon_w_dip * 0.84f) {
            target_w = std::round(mon_w_dip * 0.84f);
            target_h = std::round(target_w / aspect);
        }
        card_size_dip_ = {target_w, target_h};
    } else {
        const float sc = std::clamp(compact_scale_, 0.72f, 1.65f);
        const float target_h = std::round(kCompactBaseH * sc);
        const float target_w = std::round(target_h * aspect);
        card_size_dip_ = {target_w, target_h};
    }

    const core::DipSize outer_dip{
        card_size_dip_.width + kPadShadow * 2.0f,
        card_size_dip_.height + kPadShadow * 2.0f,
    };
    const core::PxSize px_sz = core::ToPx(outer_dip, dpi);
    int pos_x = 0;
    int pos_y = 0;
    if (expanded_) {
        pos_x = mon.x + (mon.width - px_sz.width) / 2;
        pos_y = mon.y + (mon.height - px_sz.height) / 2;
    } else if (custom_compact_pos_) {
        pos_x = compact_pos_px_.x;
        pos_y = compact_pos_px_.y;
    } else {
        const int margin_r = static_cast<int>(std::round(16.0f * dpi));
        const int margin_b = static_cast<int>(std::round(62.0f * dpi));
        pos_x = mon.x + mon.width - px_sz.width - margin_r;
        pos_y = mon.y + mon.height - px_sz.height - margin_b;
    }

    const float radius = expanded_ ? 12.0f : 10.5f;
    SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        pos_x,
        pos_y,
        px_sz.width,
        px_sz.height,
        SWP_NOACTIVATE);
    (void)surface_.Resize(px_sz);
    surface_.SetGlassCardRect(
        {kPadShadow + 1.0f, kPadShadow + 1.0f, card_size_dip_.width - 2.0f, card_size_dip_.height - 2.0f},
        std::max(0.0f, radius - 1.0f));

    const float w = card_size_dip_.width;
    if (expanded_) {
        btn_stop_seat_dip_ = {w - 34.0f, 8.0f, 26.0f, 25.0f};
        btn_minimize_dip_ = {w - 64.0f, 8.0f, 26.0f, 25.0f};
        btn_expand_dip_ = {w - 116.0f, 8.0f, 48.0f, 25.0f};
        btn_pause_or_resume_dip_ = {w - 220.0f, 8.0f, 98.0f, 25.0f};
    } else {
        btn_stop_seat_dip_ = {w - 27.0f, 6.0f, 21.0f, 20.0f};
        btn_minimize_dip_ = {w - 51.0f, 6.0f, 21.0f, 20.0f};
        btn_expand_dip_ = {w - 93.0f, 6.0f, 38.0f, 20.0f};
        btn_pause_or_resume_dip_ = {};
    }
}

void AgentPipCard::ToggleVisible() {
    if (visible_) {
        Hide();
    } else {
        ShowCompact();
    }
}

void AgentPipCard::ShowCompact() {
    if (hwnd_ == nullptr || broker_ == nullptr) return;
    const auto snap = broker_->GetStatusSnapshot();
    if (snap.state == core::AgentSeatState::Stopped) {
        return;
    }

    PollSharedFrame();
    ApplyLayoutGeometry(false);
    visible_ = true;
    broker_->SetPipStreamingActive(true);
    broker_->RequestImmediateFrameRefreshAsync();

    pop_spring_.SnapTo(0.90f);
    pop_spring_.SetTarget(1.0f);
    if (!poll_timer_active_) {
        poll_timer_active_ = (SetTimer(hwnd_, kTimerPollFrame, 90, nullptr) != 0);
    }
    Render();
    SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void AgentPipCard::PopupForHumanHelp() {
    if (hwnd_ == nullptr || broker_ == nullptr) return;
    PollSharedFrame();
    ApplyLayoutGeometry(true);
    visible_ = true;
    broker_->SetPipStreamingActive(true);
    broker_->RequestImmediateFrameRefreshAsync();

    pop_spring_.SnapTo(0.92f);
    pop_spring_.SetTarget(1.0f);
    if (!poll_timer_active_) {
        poll_timer_active_ = (SetTimer(hwnd_, kTimerPollFrame, 80, nullptr) != 0);
    }
    Render();
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd_);
}

void AgentPipCard::Hide() noexcept {
    if (!visible_) return;
    visible_ = false;
    expanded_ = false;
    mouse_inside_ = false;
    if (poll_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerPollFrame);
        poll_timer_active_ = false;
    }
    if (broker_ != nullptr) {
        broker_->SetPipStreamingActive(false);
    }
    if (hwnd_ != nullptr) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void AgentPipCard::HideImmediateForPanic() noexcept {
    Hide();
}

void AgentPipCard::OnBrokerStateUpdated() {
    if (broker_ == nullptr) return;
    const auto snap = broker_->GetStatusSnapshot();
    if (snap.state == core::AgentSeatState::Stopped) {
        seen_frame_seq_ = 0;
        auto_shown_session_id_ = 0;
        minimized_by_user_ = false;
        frame_bmp_.Reset();
        Hide();
        return;
    }
    if (snap.state == core::AgentSeatState::AwaitingHuman) {
        minimized_by_user_ = false;
        PopupForHumanHelp();
        return;
    }
    if (!visible_ && snap.session_id != 0 &&
        snap.session_id != auto_shown_session_id_ && !minimized_by_user_) {
        auto_shown_session_id_ = snap.session_id;
        ShowCompact();
        return;
    }
    if (visible_) {
        PollSharedFrame();
        Render();
    }
}

bool AgentPipCard::IsAnimating() const noexcept {
    return visible_ && (!pop_spring_.IsSettled() || ripple_progress_ < 1.0f);
}

bool AgentPipCard::TickAnimation(float dt_seconds) {
    if (!visible_) return false;
    bool changed = false;
    if (!pop_spring_.IsSettled()) {
        pop_spring_.Step(dt_seconds);
        const core::PxSize sz = surface_.SizePx();
        const float sc = std::clamp(pop_spring_.Value(), 0.7f, 1.05f);
        const float op = std::clamp((sc - 0.86f) / 0.14f, 0.0f, 1.0f);
        surface_.SetVisualTransform(sc, sz.width * 0.5f, sz.height * 0.5f, op);
        changed = true;
    }
    if (ripple_progress_ < 1.0f) {
        ripple_progress_ = std::min(1.0f, ripple_progress_ + dt_seconds * 1.8f);
        changed = true;
    }
    if (changed) {
        Render();
    }
    return changed;
}

void AgentPipCard::PollSharedFrame() {
    if (broker_ == nullptr || gfx_ == nullptr) return;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    core::PxPoint act{-1, -1};
    std::uint64_t act_seq = 0;
    const bool updated = broker_->FrameRing().ReadLatestFrameIfUpdated(
        seen_frame_seq_,
        w,
        h,
        frame_bgra_cache_,
        act,
        act_seq);

    if (act_seq != seen_action_seq_ && act.x >= 0 && act.y >= 0) {
        seen_action_seq_ = act_seq;
        last_action_px_ = act;
        ripple_progress_ = 0.0f;
    }

    if (!updated || w == 0 || h == 0) {
        return;
    }

    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) return;

    const bool dim_changed = (!frame_bmp_ || frame_w_ != w || frame_h_ != h);
    if (dim_changed) {
        frame_bmp_.Reset();
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f,
            96.0f);
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &props, &frame_bmp_))) {
            return;
        }
        frame_w_ = w;
        frame_h_ = h;
        if (visible_) {
            ApplyLayoutGeometry(expanded_);
        }
    }

    const D2D1_RECT_U dst_u = D2D1::RectU(0, 0, w, h);
    (void)frame_bmp_->CopyFromMemory(&dst_u, frame_bgra_cache_.data(), w * 4U);
}

bool AgentPipCard::MapDipToSeatPx(core::DipPoint pt, int& out_x, int& out_y) const noexcept {
    if (frame_w_ == 0 || frame_h_ == 0 ||
        card_size_dip_.width < 4.0f || card_size_dip_.height < 4.0f) {
        return false;
    }
    const core::DipRect full_rc{0.0f, 0.0f, card_size_dip_.width, card_size_dip_.height};
    if (!full_rc.Contains(pt)) {
        return false;
    }
    const float u = pt.x / card_size_dip_.width;
    const float v = pt.y / card_size_dip_.height;
    out_x = std::clamp(static_cast<int>(std::round(u * static_cast<float>(frame_w_))), 0, static_cast<int>(frame_w_) - 1);
    out_y = std::clamp(static_cast<int>(std::round(v * static_cast<float>(frame_h_))), 0, static_cast<int>(frame_h_) - 1);
    return true;
}

void AgentPipCard::Render() {
    if (!visible_ || broker_ == nullptr || gfx_ == nullptr) return;
    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) return;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kPadShadow, kPadShadow));

    const float w = card_size_dip_.width;
    const float h = card_size_dip_.height;
    const float radius = expanded_ ? 12.0f : 10.5f;
    const auto snap = broker_->GetStatusSnapshot();
    const bool awaiting_help = broker_->IsAwaitingHumanHelp();
    const bool ai_paused = broker_->IsAiPausedByHuman();

    // Soft ambient shadow only — ZERO border stroke, ZERO outer frame!
    DrawFramelessDropShadow(dc, w, h, radius);

    const D2D1_ROUNDED_RECT clip_rr = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), radius, radius);
    platform::ComPtr<ID2D1RoundedRectangleGeometry> clip_geom;
    if (gfx_->D2DFactory() != nullptr) {
        (void)gfx_->D2DFactory()->CreateRoundedRectangleGeometry(clip_rr, &clip_geom);
    }

    if (clip_geom) {
        dc->PushLayer(
            D2D1::LayerParameters1(
                D2D1::InfiniteRect(),
                clip_geom.Get(),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
            nullptr);
    }

    platform::ComPtr<ID2D1SolidColorBrush> brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.92f), &brush);

    if (frame_bmp_ && frame_w_ > 0 && frame_h_ > 0) {
        // Full-bleed edge-to-edge live frame (zero black bars!)
        dc->DrawBitmap(
            frame_bmp_.Get(),
            D2D1::RectF(0.0f, 0.0f, w, h),
            1.0f,
            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);

        if (brush && last_action_px_.x >= 0 && last_action_px_.y >= 0 && ripple_progress_ < 1.0f) {
            const float rx = (static_cast<float>(last_action_px_.x) / static_cast<float>(frame_w_)) * w;
            const float ry = (static_cast<float>(last_action_px_.y) / static_cast<float>(frame_h_)) * h;
            const float r_rip = (expanded_ ? 6.0f : 4.0f) + ripple_progress_ * (expanded_ ? 22.0f : 14.0f);
            brush->SetColor(D2D1::ColorF(0.22f, 0.90f, 1.0f, (1.0f - ripple_progress_) * 0.85f));
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rx, ry), r_rip, r_rip), brush.Get(), 1.8f);
        }
    } else if (brush) {
        dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, w, h), brush.Get());
        IDWriteTextFormat* bfmt = expanded_ ? btn_fmt_.Get() : btn_compact_fmt_.Get();
        if (bfmt != nullptr) {
            brush->SetColor(D2D1::ColorF(0.82f, 0.86f, 0.92f, 0.80f));
            const wchar_t* msg = L"正在加载画面...";
            dc->DrawText(msg, static_cast<UINT32>(wcslen(msg)), bfmt, D2D1::RectF(0.0f, 0.0f, w, h), brush.Get());
        }
    }

    // Browser-PiP auto-hiding top overlay: ONLY visible on mouse hover, or when AI is paused / awaiting help!
    const bool show_overlay = mouse_inside_ || awaiting_help || ai_paused;
    if (show_overlay && brush) {
        const float scrim_h = expanded_ ? 46.0f : 34.0f;
        const D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f)},
            {1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f)},
        };
        platform::ComPtr<ID2D1GradientStopCollection> gsc;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &gsc)) && gsc) {
            platform::ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, scrim_h)),
                    gsc.Get(),
                    &grad)) &&
                grad) {
                dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, w, scrim_h), grad.Get());
            }
        }

        // Top-left status indicator
        const float dot_x = expanded_ ? 14.0f : 11.0f;
        const float dot_y = expanded_ ? 20.5f : 16.0f;
        const float dot_r = expanded_ ? 4.0f : 3.2f;
        if (awaiting_help || ai_paused) {
            brush->SetColor(D2D1::ColorF(1.0f, 0.72f, 0.20f, 0.98f));
        } else {
            brush->SetColor(D2D1::ColorF(0.25f, 0.90f, 0.65f, 0.98f));
        }
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dot_x, dot_y), dot_r, dot_r), brush.Get());

        std::string label_utf8;
        if (expanded_) {
            if (awaiting_help && !snap.active_reason_utf8.empty()) {
                label_utf8 = "AI 请求协助: " + snap.active_reason_utf8;
            } else if (ai_paused) {
                label_utf8 = std::format("已暂停 AI · S{}", snap.session_id);
            } else {
                label_utf8 = std::format("S{} · 实时画面", snap.session_id);
            }
        } else {
            label_utf8 = ai_paused ? "已暂停" : std::format("S{}", snap.session_id);
        }
        const std::wstring wlabel = platform::Utf8ToWide(label_utf8);
        IDWriteTextFormat* tfmt = expanded_ ? title_fmt_.Get() : title_compact_fmt_.Get();
        const float max_r = expanded_ ? (btn_pause_or_resume_dip_.x - 8.0f) : (btn_expand_dip_.x - 6.0f);
        if (tfmt != nullptr && max_r > 24.0f) {
            brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f));
            dc->DrawText(
                wlabel.c_str(),
                static_cast<UINT32>(wlabel.size()),
                tfmt,
                D2D1::RectF(expanded_ ? 24.0f : 18.0f, 0.0f, max_r, expanded_ ? 40.0f : 31.0f),
                brush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        IDWriteTextFormat* bfmt = expanded_ ? btn_fmt_.Get() : btn_compact_fmt_.Get();
        const float pill_r = expanded_ ? 6.5f : 5.5f;
        auto draw_overlay_btn = [&](const core::DipRect& r, const wchar_t* txt, int id, int tone) {
            if (r.width <= 1.0f) return;
            const bool hov = (hovered_btn_ == id);
            const D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(
                D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height),
                pill_r,
                pill_r);
            if (tone == 1) { // Emerald green (Complete help)
                brush->SetColor(D2D1::ColorF(0.10f, 0.66f, 0.44f, hov ? 0.96f : 0.86f));
            } else if (tone == 2) { // Amber (AI Paused)
                brush->SetColor(D2D1::ColorF(0.85f, 0.50f, 0.10f, hov ? 0.95f : 0.84f));
            } else if (tone == 3) { // Close danger on hover
                brush->SetColor(hov
                    ? D2D1::ColorF(0.82f, 0.22f, 0.26f, 0.92f)
                    : D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.66f));
            } else { // Sleek translucent dark pill
                brush->SetColor(D2D1::ColorF(0.08f, 0.10f, 0.14f, hov ? 0.86f : 0.66f));
            }
            dc->FillRoundedRectangle(brr, brush.Get());
            brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f));
            if (bfmt != nullptr) {
                dc->DrawText(
                    txt,
                    static_cast<UINT32>(wcslen(txt)),
                    bfmt,
                    D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height),
                    brush.Get());
            }
        };

        if (expanded_) {
            if (awaiting_help) {
                draw_overlay_btn(btn_pause_or_resume_dip_, L"✓ 完成继续", 2, 1);
            } else if (ai_paused) {
                draw_overlay_btn(btn_pause_or_resume_dip_, L"▶ 恢复 AI", 2, 2);
            } else {
                draw_overlay_btn(btn_pause_or_resume_dip_, L"⏸ 暂停 AI", 2, 0);
            }
            draw_overlay_btn(btn_expand_dip_, L"小窗", 1, 0);
            draw_overlay_btn(btn_minimize_dip_, L"—", 4, 0);
            draw_overlay_btn(btn_stop_seat_dip_, L"×", 3, 3);
        } else {
            draw_overlay_btn(btn_expand_dip_, L"放大", 1, 0);
            draw_overlay_btn(btn_minimize_dip_, L"—", 4, 0);
            draw_overlay_btn(btn_stop_seat_dip_, L"×", 3, 3);
        }
    }

    if (clip_geom) {
        dc->PopLayer();
    }

    (void)surface_.EndDrawAndPresent(false);
}

LRESULT CALLBACK AgentPipCard::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    AgentPipCard* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        self = static_cast<AgentPipCard*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<AgentPipCard*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self != nullptr) {
        return self->HandleMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT AgentPipCard::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        auto client_px_to_card_dip = [&](int cx_px, int cy_px) noexcept -> core::DipPoint {
            core::DipPoint p = core::ToDip(core::PxPoint{cx_px, cy_px}, surface_.DpiScale());
            p.x -= kPadShadow;
            p.y -= kPadShadow;
            return p;
        };

        switch (msg) {
            case WM_NCHITTEST: {
                POINT spt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &spt);
                const core::DipPoint pt = client_px_to_card_dip(spt.x, spt.y);
                const core::DipRect card_rc{0.0f, 0.0f, card_size_dip_.width, card_size_dip_.height};
                return card_rc.Contains(pt) ? HTCLIENT : HTTRANSPARENT;
            }

            case WM_TIMER:
                if (wp == kTimerPollFrame && visible_) {
                    PollSharedFrame();
                    if (ripple_progress_ < 1.0f) {
                        ripple_progress_ = std::min(1.0f, ripple_progress_ + 0.16f);
                    }
                    Render();
                }
                return 0;

            case WM_MOUSEMOVE: {
                if (dragging_window_) {
                    POINT cur{};
                    GetCursorPos(&cur);
                    const int dx = cur.x - drag_start_cursor_.x;
                    const int dy = cur.y - drag_start_cursor_.y;
                    if (std::abs(dx) >= 3 || std::abs(dy) >= 3) {
                        drag_has_moved_ = true;
                    }
                    if (drag_has_moved_) {
                        const int nx = drag_start_wnd_pos_.x + dx;
                        const int ny = drag_start_wnd_pos_.y + dy;
                        SetWindowPos(hwnd_, HWND_TOPMOST, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                        if (!expanded_) {
                            custom_compact_pos_ = true;
                            compact_pos_px_ = {nx, ny};
                        }
                    }
                    return 0;
                }

                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                int new_hov = 0;
                if (btn_expand_dip_.Contains(pt)) new_hov = 1;
                else if (expanded_ && btn_pause_or_resume_dip_.Contains(pt)) new_hov = 2;
                else if (btn_stop_seat_dip_.Contains(pt)) new_hov = 3;
                else if (btn_minimize_dip_.Contains(pt)) new_hov = 4;

                if (!mouse_inside_ || new_hov != hovered_btn_) {
                    mouse_inside_ = true;
                    hovered_btn_ = new_hov;
                    Render();
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (mouse_inside_ || hovered_btn_ != 0) {
                    mouse_inside_ = false;
                    hovered_btn_ = 0;
                    Render();
                }
                return 0;

            case WM_LBUTTONDOWN: {
                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));

                if (btn_minimize_dip_.Contains(pt)) {
                    minimized_by_user_ = true;
                    Hide();
                    return 0;
                }
                if (btn_stop_seat_dip_.Contains(pt)) {
                    if (broker_ != nullptr) {
                        broker_->ReleaseSeatAsync();
                    }
                    Hide();
                    return 0;
                }
                if (expanded_ && btn_pause_or_resume_dip_.Contains(pt)) {
                    if (broker_ != nullptr) {
                        if (broker_->IsAwaitingHumanHelp()) {
                            broker_->CompleteHumanHelp(false);
                            ApplyLayoutGeometry(false);
                        } else {
                            broker_->SetAiPausedByHuman(!broker_->IsAiPausedByHuman());
                        }
                    }
                    Render();
                    return 0;
                }
                if (btn_expand_dip_.Contains(pt)) {
                    const bool next_exp = !expanded_;
                    ApplyLayoutGeometry(next_exp);
                    if (next_exp) {
                        SetForegroundWindow(hwnd_);
                    }
                    Render();
                    return 0;
                }

                // In compact mode: drag anywhere on the frameless PiP window to move it!
                // In expanded mode: drag top 38 DIP overlay bar to move, or click below to interact with guest!
                if (!expanded_ || pt.y < 38.0f) {
                    dragging_window_ = true;
                    drag_has_moved_ = false;
                    GetCursorPos(&drag_start_cursor_);
                    RECT wrc{};
                    GetWindowRect(hwnd_, &wrc);
                    drag_start_wnd_pos_ = {wrc.left, wrc.top};
                    SetCapture(hwnd_);
                    return 0;
                }

                SetForegroundWindow(hwnd_);
                int sx = 0;
                int sy = 0;
                if (broker_ != nullptr && MapDipToSeatPx(pt, sx, sy)) {
                    last_action_px_ = {sx, sy};
                    ripple_progress_ = 0.0f;
                    broker_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("click")},
                        {"x", core::JsonValue::MakeInt(sx)},
                        {"y", core::JsonValue::MakeInt(sy)},
                    }));
                    Render();
                }
                return 0;
            }

            case WM_LBUTTONDBLCLK: {
                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                // Double-clicking compact window (or top bar in expanded mode) toggles Compact <-> Expanded!
                if (!expanded_ || pt.y < 38.0f) {
                    const bool next_exp = !expanded_;
                    ApplyLayoutGeometry(next_exp);
                    if (next_exp) {
                        SetForegroundWindow(hwnd_);
                    }
                    Render();
                    return 0;
                }
                int sx = 0;
                int sy = 0;
                if (broker_ != nullptr && MapDipToSeatPx(pt, sx, sy)) {
                    broker_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("double_click")},
                        {"x", core::JsonValue::MakeInt(sx)},
                        {"y", core::JsonValue::MakeInt(sy)},
                    }));
                }
                return 0;
            }

            case WM_RBUTTONDOWN: {
                if (!expanded_) return 0;
                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                int sx = 0;
                int sy = 0;
                if (broker_ != nullptr && MapDipToSeatPx(pt, sx, sy)) {
                    broker_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("right_click")},
                        {"x", core::JsonValue::MakeInt(sx)},
                        {"y", core::JsonValue::MakeInt(sy)},
                    }));
                }
                return 0;
            }

            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (!expanded_) {
                    RECT old_rc{};
                    GetWindowRect(hwnd_, &old_rc);
                    compact_scale_ = std::clamp(compact_scale_ + (delta > 0 ? 0.08f : -0.08f), 0.72f, 1.65f);
                    if (custom_compact_pos_) {
                        const float dpi = platform::DpiHelpers::GetWindowDpiScale(hwnd_);
                        const float aspect = (frame_w_ > 0 && frame_h_ > 0)
                            ? (static_cast<float>(frame_w_) / static_cast<float>(frame_h_))
                            : (4.0f / 3.0f);
                        const float nh = std::round(kCompactBaseH * compact_scale_);
                        const float nw = std::round(nh * aspect);
                        const core::PxSize next_px = core::ToPx(
                            core::DipSize{nw + kPadShadow * 2.0f, nh + kPadShadow * 2.0f},
                            dpi);
                        compact_pos_px_.x = old_rc.right - next_px.width;
                        compact_pos_px_.y = old_rc.bottom - next_px.height;
                    }
                    ApplyLayoutGeometry(false);
                    Render();
                    return 0;
                }
                if (broker_ == nullptr) return 0;
                POINT spt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &spt);
                const core::DipPoint pt = client_px_to_card_dip(spt.x, spt.y);
                int sx = 0;
                int sy = 0;
                if (MapDipToSeatPx(pt, sx, sy)) {
                    broker_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("wheel")},
                        {"x", core::JsonValue::MakeInt(sx)},
                        {"y", core::JsonValue::MakeInt(sy)},
                        {"delta_y", core::JsonValue::MakeInt(delta)},
                    }));
                }
                return 0;
            }

            case WM_LBUTTONUP:
                if (dragging_window_) {
                    dragging_window_ = false;
                    ReleaseCapture();
                }
                return 0;

            case WM_KEYDOWN: {
                if (!expanded_ || broker_ == nullptr) return 0;
                const std::string chord = VkToChordName(wp);
                if (!chord.empty()) {
                    broker_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("key_chord")},
                        {"keys", core::JsonValue::MakeString(chord)},
                    }));
                }
                return 0;
            }

            case WM_CHAR: {
                if (!expanded_ || broker_ == nullptr) return 0;
                const auto ch = static_cast<wchar_t>(wp);
                if (ch >= 0x20 && ch != 0x7F) {
                    const wchar_t buf[2]{ch, L'\0'};
                    broker_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("type")},
                        {"text", core::JsonValue::MakeString(platform::WideToUtf8(buf))},
                    }));
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace peek::ui
