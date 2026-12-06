#include "win32/wic_codec.hpp"

#include "win32/win32_raii.hpp"

#include <algorithm>

namespace isodesk::win32 {

bool EncodeBgraToJpeg(
    IWICImagingFactory* wic,
    const void* bgra_pixels,
    int width,
    int height,
    int stride_bytes,
    float quality,
    std::vector<std::uint8_t>& out_jpeg) noexcept {
    out_jpeg.clear();
    if (wic == nullptr || bgra_pixels == nullptr || width <= 0 || height <= 0 || stride_bytes < width * 4) {
        return false;
    }

    ComPtr<IStream> mem_stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) || !mem_stream) {
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) || !encoder ||
        FAILED(encoder->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(&frame, &props)) || !frame) {
        return false;
    }
    if (props) {
        wchar_t qname[] = L"ImageQuality";
        PROPBAG2 opt{};
        opt.pstrName = qname;
        VARIANT var{};
        var.vt = VT_R4;
        var.fltVal = std::clamp(quality, 0.1f, 1.0f);
        (void)props->Write(1, &opt, &var);
    }
    if (FAILED(frame->Initialize(props.Get())) ||
        FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) {
        return false;
    }

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) {
        return false;
    }

    const auto total_bytes = static_cast<std::size_t>(stride_bytes) * static_cast<std::size_t>(height);
    if (total_bytes > 0x7FFFFFFFU) {
        return false;
    }

    ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(wic->CreateBitmapFromMemory(
            static_cast<UINT>(width),
            static_cast<UINT>(height),
            GUID_WICPixelFormat32bppBGRA,
            static_cast<UINT>(stride_bytes),
            static_cast<UINT>(total_bytes),
            const_cast<BYTE*>(static_cast<const BYTE*>(bgra_pixels)),
            &wic_bmp)) ||
        !wic_bmp) {
        return false;
    }

    if (FAILED(frame->WriteSource(wic_bmp.Get(), nullptr)) ||
        FAILED(frame->Commit()) ||
        FAILED(encoder->Commit())) {
        return false;
    }

    STATSTG stg{};
    if (FAILED(mem_stream->Stat(&stg, STATFLAG_NONAME)) || stg.cbSize.QuadPart <= 0) {
        return false;
    }

    const auto sz = static_cast<std::size_t>(stg.cbSize.QuadPart);
    try {
        out_jpeg.resize(sz);
    } catch (...) {
        out_jpeg.clear();
        return false;
    }

    const LARGE_INTEGER zero{};
    (void)mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG cb_read = 0;
    if (FAILED(mem_stream->Read(out_jpeg.data(), static_cast<ULONG>(sz), &cb_read)) || cb_read == 0) {
        out_jpeg.clear();
        return false;
    }
    out_jpeg.resize(cb_read);
    return true;
}

bool DecodeJpegIntoBgraRect(
    IWICImagingFactory* wic,
    std::span<const std::uint8_t> jpeg_bytes,
    std::uint32_t* dst_bgra,
    int dst_buf_w,
    int dst_buf_h,
    core::PxRect target_rect) noexcept {
    if (wic == nullptr || dst_bgra == nullptr || jpeg_bytes.size() < 64U ||
        dst_buf_w <= 0 || dst_buf_h <= 0 ||
        target_rect.width < 16 || target_rect.height < 16 ||
        target_rect.width > 4096 || target_rect.height > 4096) {
        return false;
    }

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) {
        return false;
    }
    ULONG written = 0;
    if (FAILED(stream->Write(jpeg_bytes.data(), static_cast<ULONG>(jpeg_bytes.size()), &written))) {
        return false;
    }
    const LARGE_INTEGER zero{};
    (void)stream->Seek(zero, STREAM_SEEK_SET, nullptr);

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame_dec;
    if (FAILED(decoder->GetFrame(0, &frame_dec)) || !frame_dec) {
        return false;
    }
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) || !scaler ||
        FAILED(scaler->Initialize(
            frame_dec.Get(),
            static_cast<UINT>(target_rect.width),
            static_cast<UINT>(target_rect.height),
            WICBitmapInterpolationModeFant))) {
        return false;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv ||
        FAILED(conv->Initialize(
            scaler.Get(),
            GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return false;
    }

    std::vector<std::uint32_t> page_px;
    try {
        page_px.resize(static_cast<std::size_t>(target_rect.width) * static_cast<std::size_t>(target_rect.height));
    } catch (...) {
        return false;
    }
    if (FAILED(conv->CopyPixels(
            nullptr,
            static_cast<UINT>(target_rect.width * 4),
            static_cast<UINT>(page_px.size() * 4U),
            reinterpret_cast<BYTE*>(page_px.data())))) {
        return false;
    }

    for (int row = 0; row < target_rect.height; ++row) {
        const int dy = target_rect.y + row;
        if (dy < 0 || dy >= dst_buf_h) continue;
        const std::uint32_t* srow = page_px.data() + static_cast<std::size_t>(row) * target_rect.width;
        std::uint32_t* drow = dst_bgra + static_cast<std::size_t>(dy) * dst_buf_w;
        for (int col = 0; col < target_rect.width; ++col) {
            const int dx = target_rect.x + col;
            if (dx < 0 || dx >= dst_buf_w) continue;
            drow[dx] = srow[col] | 0xFF000000U;
        }
    }
    return true;
}

} // namespace isodesk::win32
