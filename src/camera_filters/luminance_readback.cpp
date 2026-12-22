#include "luminance_readback.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "histogram.h"

namespace cfx {
namespace luminance_readback {
namespace {

float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h >> 15) & 1u;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t frac = h & 0x3FFu;
    float v;
    if (exp == 0) {
        v = frac ? std::ldexp(static_cast<float>(frac), -24) : 0.0f;
    } else if (exp == 31) {
        v = frac ? NAN : INFINITY;
    } else {
        v = std::ldexp(static_cast<float>(frac | 0x400u), static_cast<int>(exp) - 25);
    }
    return sign ? -v : v;
}

float PQToLinear(float p)
{
    const float m1 = 2610.0f / 16384.0f;
    const float m2 = 2523.0f / 4096.0f * 128.0f;
    const float c1 = 3424.0f / 4096.0f;
    const float c2 = 2413.0f / 4096.0f * 32.0f;
    const float c3 = 2392.0f / 4096.0f * 32.0f;
    const float p2 = std::pow(std::max(p, 0.0f), 1.0f / m2);
    const float num = std::max(p2 - c1, 0.0f);
    const float den = std::max(c2 - c3 * p2, 1e-6f);
    return std::pow(num / den, 1.0f / m1);
}

float SRGBToLinear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow(std::max((c + 0.055f) / 1.055f, 0.0f), 2.4f);
}

float Luma(float r, float g, float b)
{
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

void Decode(const float rgb[3], Format format, bool pq, bool scrgb, bool srgb, float paperWhite, float out[3])
{
    const float scale = paperWhite > 1.0f ? paperWhite : 203.0f;
    for (int i = 0; i < 3; ++i) {
        const float c = rgb[i];
        if (pq)
            out[i] = PQToLinear(c) * (10000.0f / scale);
        else if (scrgb)
            out[i] = c * (80.0f / scale);
        else if (srgb || format != Format::RGBA16F)
            out[i] = SRGBToLinear(c);
        else
            out[i] = c; // linear FP16 container without an explicit tag
    }
}

} // namespace

void SubmitLumaGrid(const float* luma, int count, bool exposureInput)
{
    if (!luma || count <= 0)
        return;
    histogram::SubmitLuma(luma, count, exposureInput);
}

void SubmitTexture(const void* data, uint32_t rowPitch, uint32_t width, uint32_t height, Format format,
                   bool pq, bool scrgb, bool srgb, float paperWhite, bool exposureInput)
{
    if (!data || width == 0 || height == 0 || rowPitch == 0)
        return;
    constexpr int kGrid = kLumaGrid;
    float luma[kGrid * kGrid];
    const auto* base = static_cast<const uint8_t*>(data);

    for (int y = 0; y < kGrid; ++y) {
        const uint32_t py = std::min(height - 1, static_cast<uint32_t>(y) * height / kGrid);
        const auto* row = base + static_cast<size_t>(py) * rowPitch;
        for (int x = 0; x < kGrid; ++x) {
            const uint32_t px = std::min(width - 1, static_cast<uint32_t>(x) * width / kGrid);
            float rgb[3] = {};
            switch (format) {
            case Format::RGBA8: {
                const uint8_t* p = row + static_cast<size_t>(px) * 4;
                rgb[0] = p[0] / 255.0f;
                rgb[1] = p[1] / 255.0f;
                rgb[2] = p[2] / 255.0f;
                break;
            }
            case Format::BGRA8: {
                const uint8_t* p = row + static_cast<size_t>(px) * 4;
                rgb[0] = p[2] / 255.0f;
                rgb[1] = p[1] / 255.0f;
                rgb[2] = p[0] / 255.0f;
                break;
            }
            case Format::R10G10B10A2:
            case Format::B10G10R10A2: {
                const uint32_t v = *reinterpret_cast<const uint32_t*>(row + static_cast<size_t>(px) * 4);
                const float lo = (v & 0x3FFu) / 1023.0f;
                const float mid = ((v >> 10) & 0x3FFu) / 1023.0f;
                const float hi = ((v >> 20) & 0x3FFu) / 1023.0f;
                if (format == Format::R10G10B10A2) {
                    rgb[0] = lo;
                    rgb[1] = mid;
                    rgb[2] = hi;
                } else {
                    rgb[2] = lo;
                    rgb[1] = mid;
                    rgb[0] = hi;
                }
                break;
            }
            case Format::RGBA16F: {
                const auto* p = reinterpret_cast<const uint16_t*>(row + static_cast<size_t>(px) * 8);
                rgb[0] = HalfToFloat(p[0]);
                rgb[1] = HalfToFloat(p[1]);
                rgb[2] = HalfToFloat(p[2]);
                break;
            }
            }
            float lin[3];
            Decode(rgb, format, pq, scrgb, srgb, paperWhite, lin);
            luma[y * kGrid + x] = Luma(lin[0], lin[1], lin[2]);
        }
    }
    histogram::SubmitLuma(luma, kGrid * kGrid, exposureInput);
}

} // namespace luminance_readback
} // namespace cfx
