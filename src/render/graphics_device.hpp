#pragma once

#include "core/error.hpp"
#include "win32/win32_raii.hpp"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>

namespace isodesk::render {

class GraphicsDevice {
public:
    GraphicsDevice() = default;
    ~GraphicsDevice() = default;

    GraphicsDevice(const GraphicsDevice&) = delete;
    GraphicsDevice& operator=(const GraphicsDevice&) = delete;

    [[nodiscard]] core::Status Initialize();
    [[nodiscard]] core::Result<win32::ComPtr<ID2D1DeviceContext>> CreateD2DContext() const;

    [[nodiscard]] ID3D11Device* D3DDevice() const noexcept { return d3d_device_.Get(); }
    [[nodiscard]] IDXGIFactory2* DxgiFactory() const noexcept { return dxgi_factory_.Get(); }
    [[nodiscard]] ID2D1Factory1* D2DFactory() const noexcept { return d2d_factory_.Get(); }
    [[nodiscard]] IDWriteFactory* DWriteFactory() const noexcept { return dwrite_factory_.Get(); }
    [[nodiscard]] IDCompositionDevice* DCompDevice() const noexcept { return dcomp_device_.Get(); }

private:
    win32::ComPtr<ID3D11Device> d3d_device_;
    win32::ComPtr<ID3D11DeviceContext> d3d_context_;
    win32::ComPtr<IDXGIDevice> dxgi_device_;
    win32::ComPtr<IDXGIFactory2> dxgi_factory_;
    win32::ComPtr<ID2D1Factory1> d2d_factory_;
    win32::ComPtr<ID2D1Device> d2d_device_;
    win32::ComPtr<IDWriteFactory> dwrite_factory_;
    win32::ComPtr<IDCompositionDevice> dcomp_device_;
};

} // namespace isodesk::render
