#include "ui/agent_pip_card.hpp"

#include "win32/dpi_helpers.hpp"
#include "win32/utf8.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

namespace isodesk::ui {

namespace {

constexpr const wchar_t* kAgentPipWndClass = L"IsoDeskAgentPipCardWnd";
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
                if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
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
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

core::Status AgentPipCard::Create(
    HINSTANCE instance,
    render::GraphicsDevice& gfx,
    PipController& controller) {
    instance_ = instance;
    gfx_ = &gfx;
    controller_ = &controller;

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
        return std::unexpected(win32::LastWin32Error("Failed to create AgentPipCard window"));
    }

    const float dpi = win32::DpiHelpers::GetWindowDpiScale(hwnd_);
    surface_.SetDpiScale(dpi);
    ISODESK_TRY(surface_.Bind(gfx, hwnd_, {260, 200}));
    return painter_.EnsureTextFormats(gfx);
}

void AgentPipCard::SyncStreamingCadence() noexcept {
    if (controller_ == nullptr) return;
    const std::uint32_t fps = !visible_
        ? core::kPipFpsHidden
        : (expanded_ ? core::kPipFpsExpanded : core::kPipFpsCompact);
    if (fps != active_stream_fps_) {
        active_stream_fps_ = fps;
        controller_->SetPipStreamingFps(fps);
    }
}

void AgentPipCard::ApplyLayoutGeometry(bool expand_mode) {
    if (hwnd_ == nullptr) return;
    expanded_ = expand_mode;

    const float dpi = win32::DpiHelpers::GetWindowDpiScale(hwnd_);
    surface_.SetDpiScale(dpi);
    const core::PxRect mon = win32::DpiHelpers::GetPrimaryMonitorRectPx();
    const float aspect = (frame_w_ > 0 && frame_h_ > 0)
        ? (static_cast<float>(frame_w_) / static_cast<float>(frame_h_))
        : (16.0f / 9.0f);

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
    SetWindowPos(hwnd_, HWND_TOPMOST, pos_x, pos_y, px_sz.width, px_sz.height, SWP_NOACTIVATE);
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

    if (visible_) {
        SyncStreamingCadence();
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
    if (hwnd_ == nullptr || controller_ == nullptr) return;
    const auto snap = controller_->GetStatusSnapshot();
    if (snap.state == core::AgentSeatState::Stopped) {
        return;
    }

    (void)PollSharedFrame();
    visible_ = true;
    active_stream_fps_ = 0xFFFFFFFFU;
    ApplyLayoutGeometry(false);
    controller_->RequestImmediateFrameRefreshAsync();

    pop_spring_.SnapTo(0.90f);
    pop_spring_.SetTarget(1.0f);
    const core::PxSize sz = surface_.SizePx();
    surface_.SetVisualTransform(0.90f, sz.width * 0.5f, sz.height * 0.5f, 0.28f);
    Render(false);
    // Keep compact PiP strictly non-activating (`SWP_NOACTIVATE`) so host typing/focus is never interrupted.
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void AgentPipCard::PopupForHumanHelp() {
    if (hwnd_ == nullptr || controller_ == nullptr) return;
    (void)PollSharedFrame();
    visible_ = true;
    active_stream_fps_ = 0xFFFFFFFFU;
    ApplyLayoutGeometry(true);
    controller_->RequestImmediateFrameRefreshAsync();

    pop_spring_.SnapTo(0.92f);
    pop_spring_.SetTarget(1.0f);
    const core::PxSize sz = surface_.SizePx();
    surface_.SetVisualTransform(0.92f, sz.width * 0.5f, sz.height * 0.5f, 0.42f);
    Render(false);
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd_);
}

void AgentPipCard::Hide() noexcept {
    if (!visible_) return;
    visible_ = false;
    expanded_ = false;
    mouse_inside_ = false;
    hovered_btn_ = 0;
    SyncStreamingCadence();
    if (hwnd_ != nullptr) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void AgentPipCard::OnBrokerStateUpdated() {
    if (controller_ == nullptr) return;
    const auto snap = controller_->GetStatusSnapshot();
    if (snap.state == core::AgentSeatState::Stopped) {
        seen_epoch_id_ = 0ULL;
        seen_frame_seq_ = 0ULL;
        auto_shown_session_id_ = 0U;
        minimized_by_user_ = false;
        seen_seat_id_.clear();
        frame_bmp_.Reset();
        Hide();
        return;
    }

    if (!snap.seat_id_utf8.empty() && snap.seat_id_utf8 != seen_seat_id_) {
        seen_seat_id_ = snap.seat_id_utf8;
        seen_epoch_id_ = 0ULL;
        seen_frame_seq_ = 0ULL;
        frame_bmp_.Reset();
    }

    if (snap.state == core::AgentSeatState::AwaitingHuman) {
        minimized_by_user_ = false;
        PopupForHumanHelp();
        return;
    }
    if (!visible_ && snap.session_id != 0U &&
        snap.session_id != auto_shown_session_id_ && !minimized_by_user_) {
        auto_shown_session_id_ = snap.session_id;
        ShowCompact();
        return;
    }
    if (visible_) {
        SyncStreamingCadence();
        (void)PollSharedFrame();
        Render(false);
    }
}

std::uint32_t AgentPipCard::DesiredRefreshHz() const noexcept {
    if (!visible_) {
        return core::kPipFpsHidden;
    }
    if (expanded_ || !pop_spring_.IsSettled() || ripple_progress_ < 1.0f) {
        return core::kPipFpsExpanded;
    }
    return core::kPipFpsCompact;
}

bool AgentPipCard::TickFrame(float dt_seconds) {
    if (!visible_) return false;
    bool dirty = PollSharedFrame();

    if (!pop_spring_.IsSettled()) {
        pop_spring_.Step(dt_seconds);
        const core::PxSize sz = surface_.SizePx();
        if (pop_spring_.IsSettled()) {
            surface_.SetVisualTransform(1.0f, sz.width * 0.5f, sz.height * 0.5f, 1.0f);
        } else {
            const float sc = std::clamp(pop_spring_.Value(), 0.7f, 1.05f);
            const float op = std::clamp((sc - 0.86f) / 0.14f, 0.0f, 1.0f);
            surface_.SetVisualTransform(sc, sz.width * 0.5f, sz.height * 0.5f, op);
        }
        dirty = true;
    }
    if (ripple_progress_ < 1.0f) {
        ripple_progress_ = std::min(1.0f, ripple_progress_ + dt_seconds * 1.8f);
        dirty = true;
    }
    if (dirty) {
        Render(true);
    }
    return dirty;
}

bool AgentPipCard::PollSharedFrame() {
    if (controller_ == nullptr || gfx_ == nullptr) return false;
    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) return false;

    const std::uint64_t prev_epoch = seen_epoch_id_;
    core::PxPoint act{-1, -1};
    std::uint64_t act_seq = 0ULL;
    bool uploaded = false;
    bool dim_changed = false;

    const bool updated = controller_->ViewLatestFrameIfUpdated(
        seen_epoch_id_,
        seen_frame_seq_,
        act,
        act_seq,
        [&](const core::FrameViewDescriptor& view) {
            if (view.pixels_bgra == nullptr || view.width == 0U || view.height == 0U) {
                return;
            }
            if (!frame_bmp_ || frame_w_ != view.width || frame_h_ != view.height) {
                frame_bmp_.Reset();
                D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                    96.0f,
                    96.0f);
                if (FAILED(dc->CreateBitmap(D2D1::SizeU(view.width, view.height), nullptr, 0, &props, &frame_bmp_))) {
                    return;
                }
                frame_w_ = view.width;
                frame_h_ = view.height;
                dim_changed = true;
            }
            const D2D1_RECT_U dst_u = D2D1::RectU(0U, 0U, view.width, view.height);
            if (SUCCEEDED(frame_bmp_->CopyFromMemory(&dst_u, view.pixels_bgra, view.stride_bytes))) {
                uploaded = true;
            }
        });

    bool dirty = false;
    if (act_seq != seen_action_seq_ && act.x >= 0 && act.y >= 0) {
        seen_action_seq_ = act_seq;
        last_action_px_ = act;
        ripple_progress_ = 0.0f;
        dirty = true;
    }

    if (prev_epoch != 0ULL && seen_epoch_id_ != prev_epoch && !updated) {
        frame_bmp_.Reset();
        dirty = true;
    }

    if (dim_changed && visible_) {
        ApplyLayoutGeometry(expanded_);
    }
    return dirty || (updated && uploaded);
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
    out_x = std::clamp(
        static_cast<int>(std::round(u * static_cast<float>(frame_w_))),
        0,
        static_cast<int>(frame_w_) - 1);
    out_y = std::clamp(
        static_cast<int>(std::round(v * static_cast<float>(frame_h_))),
        0,
        static_cast<int>(frame_h_) - 1);
    return true;
}

void AgentPipCard::Render(bool vsync) {
    if (!visible_ || controller_ == nullptr || gfx_ == nullptr) return;
    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) return;

    PipPaintState st{};
    st.card_size_dip = card_size_dip_;
    st.expanded = expanded_;
    st.mouse_inside = mouse_inside_;
    st.awaiting_help = controller_->IsAwaitingHumanHelp();
    st.ai_paused = controller_->IsAiPausedByHuman();
    st.hovered_btn = hovered_btn_;
    st.status = controller_->GetStatusSnapshot();
    st.frame_bmp = frame_bmp_.Get();
    st.frame_w = frame_w_;
    st.frame_h = frame_h_;
    st.last_action_px = last_action_px_;
    st.ripple_progress = ripple_progress_;
    st.btn_expand_dip = btn_expand_dip_;
    st.btn_pause_or_resume_dip = btn_pause_or_resume_dip_;
    st.btn_stop_seat_dip = btn_stop_seat_dip_;
    st.btn_minimize_dip = btn_minimize_dip_;

    painter_.Paint(dc, st, kPadShadow);
    (void)surface_.EndDrawAndPresent(vsync);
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
                    Render(false);
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (mouse_inside_ || hovered_btn_ != 0) {
                    mouse_inside_ = false;
                    hovered_btn_ = 0;
                    Render(false);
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
                    if (controller_ != nullptr) {
                        controller_->ReleaseSeatAsync();
                    }
                    Hide();
                    return 0;
                }
                if (expanded_ && btn_pause_or_resume_dip_.Contains(pt)) {
                    if (controller_ != nullptr) {
                        if (controller_->IsAwaitingHumanHelp()) {
                            controller_->CompleteHumanHelp(false);
                            ApplyLayoutGeometry(false);
                        } else {
                            controller_->SetAiPausedByHuman(!controller_->IsAiPausedByHuman());
                        }
                    }
                    Render(false);
                    return 0;
                }
                if (btn_expand_dip_.Contains(pt)) {
                    const bool next_exp = !expanded_;
                    ApplyLayoutGeometry(next_exp);
                    if (next_exp) {
                        SetForegroundWindow(hwnd_);
                    }
                    Render(false);
                    return 0;
                }

                // Compact mode drags from anywhere; expanded mode drags from the top 38 DIP bar only.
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
                if (controller_ != nullptr && MapDipToSeatPx(pt, sx, sy)) {
                    last_action_px_ = {sx, sy};
                    ripple_progress_ = 0.0f;
                    controller_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("click")},
                        {"x", core::JsonValue::MakeInt(sx)},
                        {"y", core::JsonValue::MakeInt(sy)},
                    }));
                    Render(false);
                }
                return 0;
            }

            case WM_LBUTTONDBLCLK: {
                const core::DipPoint pt = client_px_to_card_dip(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (!expanded_ || pt.y < 38.0f) {
                    const bool next_exp = !expanded_;
                    ApplyLayoutGeometry(next_exp);
                    if (next_exp) {
                        SetForegroundWindow(hwnd_);
                    }
                    Render(false);
                    return 0;
                }
                int sx = 0;
                int sy = 0;
                if (controller_ != nullptr && MapDipToSeatPx(pt, sx, sy)) {
                    controller_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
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
                if (controller_ != nullptr && MapDipToSeatPx(pt, sx, sy)) {
                    controller_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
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
                        const float dpi = win32::DpiHelpers::GetWindowDpiScale(hwnd_);
                        const float aspect = (frame_w_ > 0 && frame_h_ > 0)
                            ? (static_cast<float>(frame_w_) / static_cast<float>(frame_h_))
                            : (16.0f / 9.0f);
                        const float nh = std::round(kCompactBaseH * compact_scale_);
                        const float nw = std::round(nh * aspect);
                        const core::PxSize next_px = core::ToPx(
                            core::DipSize{nw + kPadShadow * 2.0f, nh + kPadShadow * 2.0f},
                            dpi);
                        compact_pos_px_.x = old_rc.right - next_px.width;
                        compact_pos_px_.y = old_rc.bottom - next_px.height;
                    }
                    ApplyLayoutGeometry(false);
                    Render(false);
                    return 0;
                }
                if (controller_ == nullptr) return 0;
                POINT spt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &spt);
                const core::DipPoint pt = client_px_to_card_dip(spt.x, spt.y);
                int sx = 0;
                int sy = 0;
                if (MapDipToSeatPx(pt, sx, sy)) {
                    controller_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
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
                if (!expanded_ || controller_ == nullptr) return 0;
                const std::string chord = VkToChordName(wp);
                if (!chord.empty()) {
                    controller_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("key_chord")},
                        {"keys", core::JsonValue::MakeString(chord)},
                    }));
                }
                return 0;
            }

            case WM_CHAR: {
                if (!expanded_ || controller_ == nullptr) return 0;
                const auto ch = static_cast<wchar_t>(wp);
                if (ch >= 0x20 && ch != 0x7F) {
                    const wchar_t buf[2]{ch, L'\0'};
                    controller_->ForwardHumanInputAsync(core::JsonValue::MakeObject({
                        {"action", core::JsonValue::MakeString("type")},
                        {"text", core::JsonValue::MakeString(win32::WideToUtf8(buf))},
                    }));
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace isodesk::ui
