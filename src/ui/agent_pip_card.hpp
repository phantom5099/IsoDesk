#pragma once

#include "core/error.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"
#include "render/frosted_surface.hpp"
#include "render/graphics_device.hpp"
#include "ui/pip_controller.hpp"
#include "ui/pip_painter.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>

#include <cstdint>
#include <string>

namespace isodesk::ui {

class AgentPipCard {
public:
    AgentPipCard() = default;
    ~AgentPipCard();

    AgentPipCard(const AgentPipCard&) = delete;
    AgentPipCard& operator=(const AgentPipCard&) = delete;

    [[nodiscard]] core::Status Create(
        HINSTANCE instance,
        render::GraphicsDevice& gfx,
        PipController& controller);

    void ToggleVisible();
    void ShowCompact();
    void PopupForHumanHelp();
    void Hide() noexcept;

    void OnBrokerStateUpdated();
    bool TickFrame(float dt_seconds);

    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] std::uint32_t DesiredRefreshHz() const noexcept;

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;

    void ApplyLayoutGeometry(bool expand_mode);
    void SyncStreamingCadence() noexcept;
    [[nodiscard]] bool PollSharedFrame();
    void Render(bool vsync = false);
    [[nodiscard]] bool MapDipToSeatPx(core::DipPoint pt, int& out_x, int& out_y) const noexcept;

    HINSTANCE instance_{nullptr};
    render::GraphicsDevice* gfx_{nullptr};
    PipController* controller_{nullptr};

    HWND hwnd_{nullptr};
    render::FrostedGlassWindow surface_;
    PipPainter painter_;
    win32::ComPtr<ID2D1Bitmap1> frame_bmp_;

    bool visible_{false};
    bool expanded_{false};
    bool mouse_inside_{false};
    bool dragging_window_{false};
    bool drag_has_moved_{false};
    POINT drag_start_cursor_{};
    POINT drag_start_wnd_pos_{};
    bool custom_compact_pos_{false};
    POINT compact_pos_px_{};
    float compact_scale_{1.0f};
    std::uint32_t auto_shown_session_id_{0};
    std::uint32_t active_stream_fps_{0};
    bool minimized_by_user_{false};
    std::string seen_seat_id_;

    core::DipSize card_size_dip_{220.0f, 165.0f};
    core::DipRect btn_expand_dip_{};
    core::DipRect btn_pause_or_resume_dip_{};
    core::DipRect btn_stop_seat_dip_{};
    core::DipRect btn_minimize_dip_{};
    int hovered_btn_{0};

    std::uint64_t seen_epoch_id_{0};
    std::uint64_t seen_frame_seq_{0};
    std::uint32_t frame_w_{0};
    std::uint32_t frame_h_{0};

    std::uint64_t seen_action_seq_{0};
    core::PxPoint last_action_px_{-1, -1};
    float ripple_progress_{1.0f};
    core::Spring1D pop_spring_{1.0f, {420.0f, 30.0f}};
};

} // namespace isodesk::ui
