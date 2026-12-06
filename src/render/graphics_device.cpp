#include "render/graphics_device.hpp"

#include "core/log.hpp"

#include <iterator>

namespace isodesk::render {

core::Status GraphicsDevice::Initialize() {
    const UINT creation_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    D3D_FEATURE_LEVEL achieved{};
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        creation_flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &d3d_device_,
        &achieved,
        &d3d_context_);

    if (FAILED(hr)) {
        // Fall back to WARP software rasterizer so CI / VM hosts without hardware GPU still render PiP.
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            creation_flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &d3d_device_,
            &achieved,
            &d3d_context_);
        if (FAILED(hr)) {
            return std::unexpected(
                win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "D3D11CreateDevice failed"));
        }
        core::LogWarn("D3D11 initialized using WARP software fallback.");
    }

    hr = d3d_device_.As(&dxgi_device_);
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Query IDXGIDevice failed"));
    }

    win32::ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device_->GetAdapter(&adapter);
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "GetAdapter failed"));
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&dxgi_factory_));
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Get IDXGIFactory2 failed"));
    }

    D2D1_FACTORY_OPTIONS d2d_opts{};
    hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory1),
        &d2d_opts,
        reinterpret_cast<void**>(d2d_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "D2D1CreateFactory failed"));
    }

    hr = d2d_factory_->CreateDevice(dxgi_device_.Get(), &d2d_device_);
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateD2DDevice failed"));
    }

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DWriteCreateFactory failed"));
    }

    hr = DCompositionCreateDevice(dxgi_device_.Get(), IID_PPV_ARGS(&dcomp_device_));
    if (FAILED(hr)) {
        return std::unexpected(
            win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DCompositionCreateDevice failed"));
    }

    return {};
}

core::Result<win32::ComPtr<ID2D1DeviceContext>> GraphicsDevice::CreateD2DContext() const {
    win32::ComPtr<ID2D1DeviceContext> dc;
    const HRESULT hr = d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
    if (FAILED(hr)) {
        return std::unexpected(win32::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateDeviceContext failed"));
    }
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return dc;
}

} // namespace isodesk::render
