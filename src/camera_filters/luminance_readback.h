// CameraFilters - CPU-side luminance extraction from a mapped back-buffer.
//
// The renderers copy the final frame to a staging/readback resource at a low
// rate, then call SubmitTexture(). It samples a 64x64 grid, converts the
// container encoding (PQ / scRGB / sRGB) to paper-white-relative linear and
// feeds histogram::SubmitLuma().
#pragma once

#include <stdint.h>

namespace cfx {
namespace luminance_readback {

enum class Format {
    RGBA8 = 0,
    BGRA8,
    R10G10B10A2,
    B10G10R10A2, // Vulkan A2R10G10B10: blue in the low bits
    RGBA16F,
};

// GPU luminance reduction path (v4.1.0): the renderers convert the frame to a
// 64x64 R32F luminance target on the GPU and read back only that 16 KiB grid.
// The values are already paper-white-relative linear luminance.
constexpr int kLumaGrid = 64;
void SubmitLumaGrid(const float* luma, int count, bool exposureInput = false);

// Legacy CPU-side extraction (kept for tests and as a fallback).
void SubmitTexture(const void* data, uint32_t rowPitch, uint32_t width, uint32_t height, Format format,
                   bool pq, bool scrgb, bool srgb, float paperWhite, bool exposureInput = false);

} // namespace luminance_readback
} // namespace cfx
