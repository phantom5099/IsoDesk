#pragma once

#include "core/error.hpp"
#include "core/types.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <memory>

namespace isodesk::render {

// Real-time GPU `HostBackdropBrush` + GaussianBlur + rounded geometric clip without DWM's grey border box.
class FrostedGlassWindow {
public:
    FrostedGlassWindow();
    ~FrostedGlassWindow();

    FrostedGlassWindow(const FrostedGlassWindow&) = delete;
    FrostedGlassWindow& operator=(const FrostedGlassWindow&) = delete;

    [[nodiscard]] core::Status Bind(GraphicsDevice& gfx, HWND hwnd, core::PxSize size_px);
    [[nodiscard]] core::Status Resize(core::PxSize size_px);

    void SetDpiScale(float dpi_scale) noexcept;
    void SetGlassCardRect(core::DipRect card_rect_dip, float corner_radius_dip) noexcept;

    void SetVisualTransform(
        float scale,
        float pivot_x_px,
        float pivot_y_px,
        float opacity) noexcept;

    [[nodiscard]] ID2D1DeviceContext* BeginDraw() noexcept;
    [[nodiscard]] core::Status EndDrawAndPresent(bool vsync = false) noexcept;

    [[nodiscard]] core::PxSize SizePx() const noexcept;
    [[nodiscard]] float DpiScale() const noexcept;
    [[nodiscard]] ID2D1DeviceContext* D2DContext() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace isodesk::render
