#pragma once

#include "core/types.hpp"

#include <wincodec.h>

#include <cstdint>
#include <span>
#include <vector>

namespace isodesk::win32 {

// Deep WIC codec module (`S-A04`): hides all COM stream, property bag, and pixel-format boilerplate.
[[nodiscard]] bool EncodeBgraToJpeg(
    IWICImagingFactory* wic,
    const void* bgra_pixels,
    int width,
    int height,
    int stride_bytes,
    float quality,
    std::vector<std::uint8_t>& out_jpeg) noexcept;

[[nodiscard]] bool DecodeJpegIntoBgraRect(
    IWICImagingFactory* wic,
    std::span<const std::uint8_t> jpeg_bytes,
    std::uint32_t* dst_bgra,
    int dst_buf_w,
    int dst_buf_h,
    core::PxRect target_rect) noexcept;

} // namespace isodesk::win32
