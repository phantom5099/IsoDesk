#pragma once

#include "core/agent_seat_model.hpp"
#include "core/error.hpp"
#include "core/types.hpp"
#include "render/graphics_device.hpp"
#include "win32/win32_raii.hpp"

#include <d2d1_1.h>
#include <dwrite.h>

#include <cstdint>

namespace isodesk::ui {

struct PipPaintState {
    core::DipSize card_size_dip{};
    bool expanded{false};
    bool mouse_inside{false};
    bool awaiting_help{false};
    bool ai_paused{false};
    int hovered_btn{0};
    core::AgentSeatStatusSnapshot status{};
    ID2D1Bitmap1* frame_bmp{nullptr};
    std::uint32_t frame_w{0};
    std::uint32_t frame_h{0};
    core::PxPoint last_action_px{-1, -1};
    float ripple_progress{1.0f};
    core::DipRect btn_expand_dip{};
    core::DipRect btn_pause_or_resume_dip{};
    core::DipRect btn_stop_seat_dip{};
    core::DipRect btn_minimize_dip{};
};

class PipPainter {
public:
    [[nodiscard]] core::Status EnsureTextFormats(render::GraphicsDevice& gfx);
    void Paint(ID2D1DeviceContext* dc, const PipPaintState& st, float pad_shadow);

private:
    void EnsureDeviceResources(ID2D1DeviceContext* dc, float scrim_h) noexcept;

    win32::ComPtr<IDWriteTextFormat> title_fmt_;
    win32::ComPtr<IDWriteTextFormat> title_compact_fmt_;
    win32::ComPtr<IDWriteTextFormat> btn_fmt_;
    win32::ComPtr<IDWriteTextFormat> btn_compact_fmt_;

    ID2D1DeviceContext* bound_dc_{nullptr};
    win32::ComPtr<ID2D1SolidColorBrush> solid_brush_;
    win32::ComPtr<ID2D1BitmapBrush1> frame_brush_;
    win32::ComPtr<ID2D1LinearGradientBrush> scrim_grad_brush_;
    float cached_scrim_h_{0.0f};
};

} // namespace isodesk::ui
