// Shared depth-settings normalization. Keep INI loading and tests on the same
// physical units/ranges (metres and output pixels).
#pragma once

#include <algorithm>
#include <cmath>

#include "filter.h"

namespace cfx {
namespace depth_settings {

inline float ClampFinite(float value, float lo, float hi)
{
    if (!std::isfinite(value))
        return lo;
    return std::max(lo, std::min(hi, value));
}

inline void Clamp(Settings& s)
{
    s.depthFog = ClampFinite(s.depthFog, 0.0f, 1.0f);
    s.depthFogStart = ClampFinite(s.depthFogStart, 0.0f, 500.0f);
    s.depthFogEnd = ClampFinite(s.depthFogEnd, 0.1f, 2000.0f);
    s.depthSkyTint = ClampFinite(s.depthSkyTint, 0.0f, 1.0f);
    s.depthNear = ClampFinite(s.depthNear, 0.001f, 10.0f);
    s.depthFar = ClampFinite(s.depthFar, 0.0f, 100000.0f);
    s.depthFocus = ClampFinite(s.depthFocus, 0.05f, 100000.0f);
    s.depthRange = ClampFinite(s.depthRange, 0.01f, 100000.0f);
    s.depthBlur = ClampFinite(s.depthBlur, 0.0f, 16.0f);
}

inline bool LooksLikeLegacyNormalized(const Settings& s)
{
    return s.depthFogStart <= 1.001f && s.depthFogEnd <= 1.001f &&
           s.depthFocus <= 1.001f && s.depthRange <= 1.001f && s.depthBlur <= 1.001f;
}

inline void SetMetricDefaults(Settings& s)
{
    s.depthFogStart = 25.0f;
    s.depthFogEnd = 120.0f;
    s.depthFocus = 8.0f;
    s.depthRange = 3.0f;
    s.depthBlur = 6.0f;
    s.depthNear = 0.10f;
    s.depthFar = 0.0f;
}

} // namespace depth_settings
} // namespace cfx
