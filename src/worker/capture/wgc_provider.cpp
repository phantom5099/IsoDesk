#include "worker/capture/wgc_provider.hpp"

#include "win32/win32_raii.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>

#pragma warning(push, 3)
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#pragma warning(pop)

namespace isodesk::worker {

bool WgcFrameProvider::TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept {
    if (stage != CaptureStage::PostGdi || ctx.content_captured || !ctx.is_responsive || ctx.window == nullptr) {
        return false;
    }
    // Trip headless WGC circuit breaker after 2 consecutive empty captures to avoid 180ms poll waste.
    if (!ctx.host_fallback_mode && fail_streak_ >= 2) {
        return false;
    }

    try {
        if (!winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported()) {
            ++fail_streak_;
            return false;
        }

        win32::ComPtr<ID3D11Device> d3d;
        win32::ComPtr<ID3D11DeviceContext> d3d_ctx;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &d3d,
            &fl,
            &d3d_ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr,
                0,
                D3D11_SDK_VERSION,
                &d3d,
                &fl,
                &d3d_ctx);
            if (FAILED(hr)) {
                ++fail_streak_;
                return false;
            }
        }

        win32::ComPtr<IDXGIDevice> dxgi_dev;
        if (FAILED(d3d.As(&dxgi_dev)) || !dxgi_dev) {
            ++fail_streak_;
            return false;
        }
        winrt::com_ptr<::IInspectable> inspectable_dev;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev.Get(), inspectable_dev.put())) || !inspectable_dev) {
            ++fail_streak_;
            return false;
        }
        auto winrt_dev = inspectable_dev.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
            ::IGraphicsCaptureItemInterop>();
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        if (FAILED(interop->CreateForWindow(
                ctx.hwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                winrt::put_abi(item))) ||
            !item) {
            ++fail_streak_;
            return false;
        }

        const auto sz = item.Size();
        if (sz.Width <= 4 || sz.Height <= 4) {
            ++fail_streak_;
            return false;
        }

        auto pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrt_dev,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            1,
            sz);
        auto session = pool.CreateCaptureSession(item);
        session.IsCursorCaptureEnabled(false);
        session.StartCapture();

        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
        for (int attempt = 0; attempt < 18 && !frame; ++attempt) {
            Sleep(10);
            frame = pool.TryGetNextFrame();
        }
        if (!frame) {
            session.Close();
            pool.Close();
            ++fail_streak_;
            return false;
        }

        auto surf = frame.Surface();
        auto access = surf.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        win32::ComPtr<ID3D11Texture2D> src_tex;
        if (FAILED(access->GetInterface(IID_PPV_ARGS(&src_tex))) || !src_tex) {
            frame.Close();
            session.Close();
            pool.Close();
            ++fail_streak_;
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        src_tex->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;

        win32::ComPtr<ID3D11Texture2D> stage_tex;
        if (FAILED(d3d->CreateTexture2D(&desc, nullptr, &stage_tex)) || !stage_tex) {
            frame.Close();
            session.Close();
            pool.Close();
            ++fail_streak_;
            return false;
        }
        d3d_ctx->CopyResource(stage_tex.Get(), src_tex.Get());

        const int win_x = ctx.window->bounds_px.x - ctx.canvas_origin.x;
        const int win_y = ctx.window->bounds_px.y - ctx.canvas_origin.y;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        bool copied = false;
        if (SUCCEEDED(d3d_ctx->Map(stage_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData != nullptr) {
            const int copy_w = static_cast<int>(desc.Width);
            const int copy_h = static_cast<int>(desc.Height);
            for (int row = 0; row < copy_h; ++row) {
                const int dy = win_y + row;
                if (dy < 0 || dy >= ctx.canvas_h) continue;
                const auto* srow = reinterpret_cast<const std::uint32_t*>(
                    static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(row) * mapped.RowPitch);
                for (int col = 0; col < copy_w; ++col) {
                    const int dx = win_x + col;
                    if (dx < 0 || dx >= ctx.canvas_w) continue;
                    ctx.canvas_bgra[static_cast<std::size_t>(dy) * ctx.canvas_w + dx] = srow[col] | 0xFF000000U;
                }
            }
            d3d_ctx->Unmap(stage_tex.Get(), 0);
            copied = HasNonBlackRegion(ctx.canvas_bgra, ctx.canvas_w, ctx.canvas_h, win_x, win_y, copy_w, copy_h);
        }

        frame.Close();
        session.Close();
        pool.Close();
        if (copied) {
            fail_streak_ = 0;
            ctx.content_captured = true;
            return true;
        }
        ++fail_streak_;
        return false;
    } catch (...) {
        ++fail_streak_;
        return false;
    }
}

} // namespace isodesk::worker
