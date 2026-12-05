#pragma once

#include "core/agent_seat_model.hpp"
#include "core/error.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"
#include "platform/agent_seat_broker.hpp"
#include "render/frosted_surface.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <cstdint>
#include <vector>

namespace peek::ui {

class AgentPipCard {
public:
    AgentPipCard() = default;
    ~AgentPipCard();

    AgentPipCard(const AgentPipCard&) = delete;
    AgentPipCard& operator=(const AgentPipCard&) = delete;

    [[nodiscard]] core::Status Create(
        HINSTANCE instance,
        render::GraphicsDevice& gfx,
        platform::AgentSeatBroker& broker);

    void ToggleVisible();
    void ShowCompact();
    void PopupForHumanHelp();
    void Hide() noexcept;
    void HideImmediateForPanic() noexcept;

    void OnBrokerStateUpdated();
    bool TickAnimation(float dt_seconds);

    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] bool IsAnimating() const noexcept;

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;

    [[nodiscard]] core::Status EnsureTextFormats();
    void ApplyLayoutGeometry(bool expand_mode);
    void PollSharedFrame();
    void Render();
    [[nodiscard]] bool MapDipToSeatPx(core::DipPoint pt, int& out_x, int& out_y) const noexcept;

    HINSTANCE instance_{nullptr};
    render::GraphicsDevice* gfx_{nullptr};
    platform::AgentSeatBroker* broker_{nullptr};

    HWND hwnd_{nullptr};
    render::FrostedGlassWindow surface_;
    platform::ComPtr<IDWriteTextFormat> title_fmt_;
    platform::ComPtr<IDWriteTextFormat> title_compact_fmt_;
    platform::ComPtr<IDWriteTextFormat> body_fmt_;
    platform::ComPtr<IDWriteTextFormat> btn_fmt_;
    platform::ComPtr<IDWriteTextFormat> btn_compact_fmt_;
    platform::ComPtr<ID2D1Bitmap1> frame_bmp_;

    bool visible_{false};
    bool expanded_{false};
    bool poll_timer_active_{false};
    bool dragging_window_{false};
    POINT drag_start_cursor_{};
    POINT drag_start_wnd_pos_{};
    bool custom_compact_pos_{false};
    POINT compact_pos_px_{};
    float compact_scale_{1.0f};
    std::uint32_t auto_shown_session_id_{0};
    bool minimized_by_user_{false};

    core::DipSize card_size_dip_{208.0f, 148.0f};
    core::DipRect viewport_rect_dip_{};
    core::DipRect fitted_frame_dip_{};
    core::DipRect btn_expand_dip_{};
    core::DipRect btn_resume_ai_dip_{};
    core::DipRect btn_stop_seat_dip_{};
    core::DipRect btn_minimize_dip_{};
    int hovered_btn_{0}; // 0=none, 1=expand, 2=resume_ai, 3=stop, 4=minimize

    std::uint64_t seen_frame_seq_{0};
    std::uint32_t frame_w_{0};
    std::uint32_t frame_h_{0};
    std::vector<std::uint8_t> frame_bgra_cache_;

    std::uint64_t seen_action_seq_{0};
    core::PxPoint last_action_px_{-1, -1};
    float ripple_progress_{1.0f};
    float pulse_phase_{0.0f};
    core::Spring1D pop_spring_{1.0f, {420.0f, 30.0f}};
};

} // namespace peek::ui
