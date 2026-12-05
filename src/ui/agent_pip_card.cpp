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
constexpr float kCompactBaseW = 208.0f;
constexpr float kCompactBaseH = 148.0f;

void DrawPipLiquidGlass(
    ID2D1DeviceContext* dc,
    bool has_live_blur,
    float w,
    float h,
    float radius,
    bool need_human) noexcept {
    platform::ComPtr<ID2D1SolidColorBrush> sh;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f), &sh);
    if (sh) {
        for (int layer = 5; layer >= 1; --layer) {
            const float sp = static_cast<float>(layer) * 2.2f;
            const float yo = static_cast<float>(layer) * 1.9f;
            sh->SetOpacity(0.105f - static_cast<float>(layer) * 0.016f);
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(-sp, -sp + yo, w + sp, h + sp + yo),
                    radius + sp * 0.35f,
                    radius + sp * 0.35f),
                sh.Get());
        }
    }

    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), radius, radius);

    platform::ComPtr<ID2D1SolidColorBrush> base;
    dc->CreateSolidColorBrush(
        D2D1::ColorF(0.07f, 0.10f, 0.18f, has_live_blur ? 0.42f : 0.90f),
        &base);
    if (base) {
        dc->FillRoundedRectangle(rr, base.Get());
    }

    const D2D1_GRADIENT_STOP sheen_stops[3] = {
        {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, has_live_blur ? 0.17f : 0.10f)},
        {0.42f, D2D1::ColorF(0.85f, 0.92f, 1.0f, 0.03f)},
        {1.00f, D2D1::ColorF(0.00f, 0.02f, 0.06f, 0.10f)},
    };
    platform::ComPtr<ID2D1GradientStopCollection> sheen_sc;
    if (SUCCEEDED(dc->CreateGradientStopCollection(sheen_stops, 3, &sheen_sc)) && sheen_sc) {
        platform::ComPtr<ID2D1LinearGradientBrush> sheen;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, h)),
                sheen_sc.Get(),
                &sheen)) &&
            sheen) {
            dc->FillRoundedRectangle(rr, sheen.Get());
        }
    }

    platform::ComPtr<ID2D1SolidColorBrush> ring;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f), &ring);
    if (ring) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(-0.5f, -0.5f, w + 0.5f, h + 0.5f), radius + 0.5f, radius + 0.5f),
            ring.Get(),
            1.0f);
    }

    if (need_human) {
        platform::ComPtr<ID2D1SolidColorBrush> amber_rim;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.72f, 0.22f, 0.82f), &amber_rim);
        if (amber_rim) {
            dc->DrawRoundedRectangle(rr, amber_rim.Get(), 1.3f);
        }
    } else {
        const D2D1_GRADIENT_STOP rim_stops[3] = {
            {0.00f, D2D1::ColorF(0.62f, 0.90f, 1.0f, 0.58f)},
            {0.40f, D2D1::ColorF(0.88f, 0.95f, 1.0f, 0.24f)},
            {1.00f, D2D1::ColorF(0.32f, 0.78f, 0.98f, 0.28f)},
        };
        platform::ComPtr<ID2D1GradientStopCollection> rim_sc;
        if (SUCCEEDED(dc->CreateGradientStopCollection(rim_stops, 3, &rim_sc)) && rim_sc) {
            platform::ComPtr<ID2D1LinearGradientBrush> rim;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, h)),
                    rim_sc.Get(),
                    &rim)) &&
                rim) {
                dc->DrawRoundedRectangle(rr, rim.Get(), 1.15f);
            }
        }
    }
}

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
    wc.lpfnWndProc = &AgentPipCard::WndProcStatic;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kAgentPipWndClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kAgentPipWndClass,
        L"PeekDeck Agent Seat PiP",
        WS_POPUP,
        100,
        100,
        360,
        240,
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
    if (auto st = surface_.Bind(gfx, hwnd_, {360, 240}); !st) {
        return st;
    }
    return EnsureTextFormats();
}

core::Status AgentPipCard::EnsureTextFormats() {
    if (title_fmt_ && title_compact_fmt_ && body_fmt_ && btn_fmt_ && btn_compact_fmt_) {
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
        12.5f,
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
        10.8f,
        L"zh-CN",
        &title_compact_fmt_);
    if (title_compact_fmt_) {
        title_compact_fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        title_compact_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    (void)dw->CreateTextFormat(
        L"Segoe UI Variable Text",
        nullptr,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        11.0f,
        L"zh-CN",
        &body_fmt_);
    if (body_fmt_) {
        body_fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        body_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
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
        10.0f,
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

    if (expanded_) {
        const float mon_w_dip = static_cast<float>(mon.width) / dpi;
        const float mon_h_dip = static_cast<float>(mon.height) / dpi;
        card_size_dip_ = {
            std::clamp(mon_w_dip * 0.60f, 560.0f, 920.0f),
            std::clamp(mon_h_dip * 0.66f, 430.0f, 680.0f),
        };
    } else {
        const float sc = std::clamp(compact_scale_, 0.78f, 1.45f);
        card_size_dip_ = {
            std::round(kCompactBaseW * sc),
            std::round(kCompactBaseH * sc),
        };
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
        const int margin_r = static_cast<int>(std::round(14.0f * dpi));
        const int margin_b = static_cast<int>(std::round(66.0f * dpi));
        pos_x = mon.x + mon.width - px_sz.width - margin_r;
        pos_y = mon.y + mon.height - px_sz.height - margin_b;
    }

    const float radius = expanded_ ? 16.0f : 13.0f;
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
        {kPadShadow, kPadShadow, card_size_dip_.width, card_size_dip_.height},
        radius);

    const float header_h = expanded_ ? 42.0f : 25.0f;
    const float pad = expanded_ ? 10.0f : 5.5f;
    viewport_rect_dip_ = {
        pad,
        header_h + 2.0f,
        card_size_dip_.width - pad * 2.0f,
        card_size_dip_.height - header_h - pad - 2.0f,
    };

    if (expanded_) {
        btn_minimize_dip_ = {card_size_dip_.width - 36.0f, 7.0f, 26.0f, 26.0f};
        btn_expand_dip_ = {card_size_dip_.width - 98.0f, 7.0f, 56.0f, 26.0f};
        btn_resume_ai_dip_ = {card_size_dip_.width - 226.0f, 7.0f, 122.0f, 26.0f};
        btn_stop_seat_dip_ = {card_size_dip_.width - 290.0f, 7.0f, 58.0f, 26.0f};
    } else {
        btn_minimize_dip_ = {card_size_dip_.width - 24.0f, 4.0f, 18.0f, 18.5f};
        btn_stop_seat_dip_ = {card_size_dip_.width - 59.0f, 4.0f, 32.0f, 18.5f};
        btn_expand_dip_ = {card_size_dip_.width - 96.0f, 4.0f, 34.0f, 18.5f};
        btn_resume_ai_dip_ = {};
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

    ApplyLayoutGeometry(false);
    visible_ = true;
    broker_->SetHumanTakeoverActive(false);
    broker_->FrameRing().SetPipStreamingRequested(true);
    broker_->RequestImmediateFrameRefreshAsync();

    pop_spring_.SnapTo(0.88f);
    pop_spring_.SetTarget(1.0f);
    if (!poll_timer_active_) {
        poll_timer_active_ = (SetTimer(hwnd_, kTimerPollFrame, 90, nullptr) != 0);
    }
    PollSharedFrame();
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
    ApplyLayoutGeometry(true);
    visible_ = true;
    broker_->SetHumanTakeoverActive(true);
    broker_->FrameRing().SetPipStreamingRequested(true);
    broker_->RequestImmediateFrameRefreshAsync();

    pop_spring_.SnapTo(0.90f);
    pop_spring_.SetTarget(1.0f);
    if (!poll_timer_active_) {
        poll_timer_active_ = (SetTimer(hwnd_, kTimerPollFrame, 80, nullptr) != 0);
    }
    PollSharedFrame();
    Render();
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd_);
}

void AgentPipCard::Hide() noexcept {
    if (!visible_) return;
    visible_ = false;
    expanded_ = false;
    if (poll_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerPollFrame);
        poll_timer_active_ = false;
    }
    if (broker_ != nullptr) {
        broker_->SetHumanTakeoverActive(false);
        broker_->FrameRing().SetPipStreamingRequested(false);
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
        const float op = std::clamp((sc - 0.84f) / 0.16f, 0.0f, 1.0f);
        surface_.SetVisualTransform(sc, sz.width * 0.5f, sz.height * 0.5f, op);
        changed = true;
    }
    if (ripple_progress_ < 1.0f) {
        ripple_progress_ = std::min(1.0f, ripple_progress_ + dt_seconds * 1.8f);
        changed = true;
    }
    pulse_phase_ = std::fmod(pulse_phase_ + dt_seconds * 3.5f, 6.2831853f);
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

    if (!frame_bmp_ || frame_w_ != w || frame_h_ != h) {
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
    }

    const D2D1_RECT_U dst_u = D2D1::RectU(0, 0, w, h);
    (void)frame_bmp_->CopyFromMemory(&dst_u, frame_bgra_cache_.data(), w * 4U);
}

bool AgentPipCard::MapDipToSeatPx(core::DipPoint pt, int& out_x, int& out_y) const noexcept {
    if (frame_w_ == 0 || frame_h_ == 0 ||
        fitted_frame_dip_.width < 4.0f || fitted_frame_dip_.height < 4.0f) {
        return false;
    }
    if (!fitted_frame_dip_.Contains(pt)) {
        return false;
    }
    const float u = (pt.x - fitted_frame_dip_.x) / fitted_frame_dip_.width;
    const float v = (pt.y - fitted_frame_dip_.y) / fitted_frame_dip_.height;
    out_x = std::clamp(static_cast<int>(std::round(u * static_cast<float>(frame_w_))), 0, static_cast<int>(frame_w_) - 1);
    out_y = std::clamp(static_cast<int>(std::round(v * static_cast<float>(frame_h_))), 0, static_cast<int>(frame_h_) - 1);
    return true;
}

void AgentPipCard::Render() {
    if (!visible_ || broker_ == nullptr) return;
    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) return;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kPadShadow, kPadShadow));

    const float w = card_size_dip_.width;
    const float h = card_size_dip_.height;
    const float radius = expanded_ ? 16.0f : 13.0f;
    const auto snap = broker_->GetStatusSnapshot();
    const bool need_human =
        (snap.state == core::AgentSeatState::AwaitingHuman) ||
        (!snap.active_reason_utf8.empty());

    DrawPipLiquidGlass(dc, surface_.HasLiveBackdropBlur(), w, h, radius, need_human);

    platform::ComPtr<ID2D1SolidColorBrush> brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f), &brush);
    if (!brush) {
        (void)surface_.EndDrawAndPresent(false);
        return;
    }

    // Status indicator dot
    const float dot_x = expanded_ ? 16.0f : 11.0f;
    const float dot_y = expanded_ ? 20.0f : 13.2f;
    const float dot_r = expanded_ ? 4.2f : 3.4f;
    if (need_human) {
        brush->SetColor(D2D1::ColorF(1.0f, 0.70f, 0.18f, 0.96f));
    } else {
        brush->SetColor(D2D1::ColorF(0.20f, 0.86f, 0.96f, 0.96f));
    }
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dot_x, dot_y), dot_r, dot_r), brush.Get());

    // Header title / reason text
    std::string header_text;
    if (expanded_) {
        header_text = need_human && !snap.active_reason_utf8.empty()
            ? ("协助请求: " + snap.active_reason_utf8)
            : std::format(
                  "{} · S{}",
                  core::AgentSeatModel::StateLabelZh(snap.state),
                  snap.session_id);
    } else {
        header_text = need_human
            ? std::format("待协助 · S{}", snap.session_id)
            : std::format("AI · S{}", snap.session_id);
    }
    const std::wstring wheader = platform::Utf8ToWide(header_text);
    const float title_left = expanded_ ? 26.0f : 18.0f;
    const float max_title_right = expanded_ ? (btn_stop_seat_dip_.x - 8.0f) : (btn_expand_dip_.x - 4.0f);
    IDWriteTextFormat* tfmt = expanded_ ? title_fmt_.Get() : title_compact_fmt_.Get();
    brush->SetColor(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.95f));
    if (tfmt != nullptr && max_title_right > title_left + 8.0f) {
        const D2D1_RECT_F tr = D2D1::RectF(title_left, 1.0f, max_title_right, expanded_ ? 39.0f : 25.0f);
        dc->DrawText(
            wheader.c_str(),
            static_cast<UINT32>(wheader.size()),
            tfmt,
            tr,
            brush.Get(),
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    IDWriteTextFormat* bfmt = expanded_ ? btn_fmt_.Get() : btn_compact_fmt_.Get();
    const float btn_r = expanded_ ? 7.0f : 5.5f;
    auto draw_pill_btn = [&](const core::DipRect& r, const wchar_t* label, int btn_id, bool highlight_green, bool danger) {
        if (r.width <= 1.0f) return;
        const bool hov = (hovered_btn_ == btn_id);
        const D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(
            D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height),
            btn_r,
            btn_r);
        if (highlight_green) {
            brush->SetColor(D2D1::ColorF(0.12f, 0.68f, 0.46f, hov ? 0.95f : 0.82f));
        } else if (danger) {
            brush->SetColor(D2D1::ColorF(0.75f, 0.22f, 0.26f, hov ? 0.85f : 0.42f));
        } else {
            brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, hov ? 0.22f : 0.11f));
        }
        dc->FillRoundedRectangle(brr, brush.Get());
        brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f));
        if (bfmt != nullptr) {
            dc->DrawText(
                label,
                static_cast<UINT32>(wcslen(label)),
                bfmt,
                D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height),
                brush.Get());
        }
    };

    if (expanded_) {
        draw_pill_btn(btn_resume_ai_dip_, L"✓ 完成并交还 AI", 2, true, false);
        draw_pill_btn(btn_expand_dip_, L"小窗", 1, false, false);
        draw_pill_btn(btn_stop_seat_dip_, L"销毁", 3, false, true);
        draw_pill_btn(btn_minimize_dip_, L"—", 4, false, false);
    } else {
        draw_pill_btn(btn_expand_dip_, need_human ? L"处理" : L"接管", 1, need_human, false);
        draw_pill_btn(btn_stop_seat_dip_, L"结束", 3, false, true);
        draw_pill_btn(btn_minimize_dip_, L"—", 4, false, false);
    }

    // Viewport background
    const float vp_r = expanded_ ? 10.0f : 7.5f;
    const D2D1_ROUNDED_RECT vp_rr = D2D1::RoundedRect(
        D2D1::RectF(
            viewport_rect_dip_.x,
            viewport_rect_dip_.y,
            viewport_rect_dip_.x + viewport_rect_dip_.width,
            viewport_rect_dip_.y + viewport_rect_dip_.height),
        vp_r,
        vp_r);
    brush->SetColor(D2D1::ColorF(0.02f, 0.03f, 0.05f, 0.84f));
    dc->FillRoundedRectangle(vp_rr, brush.Get());

    if (frame_bmp_ && frame_w_ > 0 && frame_h_ > 0) {
        const float aspect = static_cast<float>(frame_w_) / static_cast<float>(frame_h_);
        float fw = viewport_rect_dip_.width;
        float fh = fw / aspect;
        if (fh > viewport_rect_dip_.height) {
            fh = viewport_rect_dip_.height;
            fw = fh * aspect;
        }
        fitted_frame_dip_ = {
            viewport_rect_dip_.x + (viewport_rect_dip_.width - fw) * 0.5f,
            viewport_rect_dip_.y + (viewport_rect_dip_.height - fh) * 0.5f,
            fw,
            fh,
        };
        const D2D1_RECT_F dst_rc = D2D1::RectF(
            fitted_frame_dip_.x,
            fitted_frame_dip_.y,
            fitted_frame_dip_.x + fitted_frame_dip_.width,
            fitted_frame_dip_.y + fitted_frame_dip_.height);
        dc->DrawBitmap(frame_bmp_.Get(), dst_rc, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);

        // Draw live AI / Human click ripple overlay
        if (last_action_px_.x >= 0 && last_action_px_.y >= 0 && ripple_progress_ < 1.0f) {
            const float rx = fitted_frame_dip_.x +
                (static_cast<float>(last_action_px_.x) / static_cast<float>(frame_w_)) * fitted_frame_dip_.width;
            const float ry = fitted_frame_dip_.y +
                (static_cast<float>(last_action_px_.y) / static_cast<float>(frame_h_)) * fitted_frame_dip_.height;
            const float r_rip = (expanded_ ? 6.0f : 4.0f) + ripple_progress_ * (expanded_ ? 22.0f : 14.0f);
            brush->SetColor(D2D1::ColorF(0.22f, 0.90f, 1.0f, (1.0f - ripple_progress_) * 0.85f));
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rx, ry), r_rip, r_rip), brush.Get(), 1.8f);
        }
    } else if (bfmt != nullptr) {
        brush->SetColor(D2D1::ColorF(0.70f, 0.78f, 0.88f, 0.75f));
        const wchar_t* msg = expanded_ ? L"正在等待隔离工位画面..." : L"等待画面...";
        dc->DrawText(
            msg,
            static_cast<UINT32>(wcslen(msg)),
            bfmt,
            D2D1::RectF(
                viewport_rect_dip_.x,
                viewport_rect_dip_.y,
                viewport_rect_dip_.x + viewport_rect_dip_.width,
                viewport_rect_dip_.y + viewport_rect_dip_.height),
            brush.Get());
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
                    const int nx = drag_start_wnd_pos_.x + (cur.x - drag_start_cursor_.x);
                    const int ny = drag_start_wnd_pos_.y + (cur.y - drag_start_cursor_.y);
                    SetWindowPos(hwnd_, HWND_TOPMOST, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                    if (!expanded_) {
                        custom_compact_pos_ = true;
                        compact_pos_px_ = {nx, ny};
                    }
                    return 0;
                }

                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                int new_hov = 0;
                if (btn_expand_dip_.Contains(pt)) new_hov = 1;
                else if (expanded_ && btn_resume_ai_dip_.Contains(pt)) new_hov = 2;
                else if (btn_stop_seat_dip_.Contains(pt)) new_hov = 3;
                else if (btn_minimize_dip_.Contains(pt)) new_hov = 4;

                if (new_hov != hovered_btn_) {
                    hovered_btn_ = new_hov;
                    Render();
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (hovered_btn_ != 0) {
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
                if (expanded_ && btn_resume_ai_dip_.Contains(pt)) {
                    if (broker_ != nullptr) {
                        broker_->CompleteHumanHelp(false);
                    }
                    ApplyLayoutGeometry(false);
                    broker_->SetHumanTakeoverActive(false);
                    Render();
                    return 0;
                }
                if (btn_expand_dip_.Contains(pt)) {
                    const bool next_exp = !expanded_;
                    ApplyLayoutGeometry(next_exp);
                    if (broker_ != nullptr) {
                        broker_->SetHumanTakeoverActive(next_exp);
                    }
                    if (next_exp) {
                        SetForegroundWindow(hwnd_);
                    }
                    Render();
                    return 0;
                }

                // Header drag
                if (pt.y < viewport_rect_dip_.y) {
                    dragging_window_ = true;
                    GetCursorPos(&drag_start_cursor_);
                    RECT wrc{};
                    GetWindowRect(hwnd_, &wrc);
                    drag_start_wnd_pos_ = {wrc.left, wrc.top};
                    SetCapture(hwnd_);
                    return 0;
                }

                // Viewport interaction: in compact mode, clicking expands into takeover; in expanded mode, forwards click!
                if (!expanded_) {
                    ApplyLayoutGeometry(true);
                    if (broker_ != nullptr) {
                        broker_->SetHumanTakeoverActive(true);
                    }
                    SetForegroundWindow(hwnd_);
                    Render();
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
                if (!expanded_) return 0;
                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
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
                    // Scroll wheel smoothly adjusts compact PiP size between 0.78x and 1.45x
                    RECT old_rc{};
                    GetWindowRect(hwnd_, &old_rc);
                    compact_scale_ = std::clamp(compact_scale_ + (delta > 0 ? 0.07f : -0.07f), 0.78f, 1.45f);
                    if (custom_compact_pos_) {
                        const float dpi = platform::DpiHelpers::GetWindowDpiScale(hwnd_);
                        const core::DipSize next_outer{
                            std::round(kCompactBaseW * compact_scale_) + kPadShadow * 2.0f,
                            std::round(kCompactBaseH * compact_scale_) + kPadShadow * 2.0f,
                        };
                        const core::PxSize next_px = core::ToPx(next_outer, dpi);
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
