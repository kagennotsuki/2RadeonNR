// CameraFilters - shared 3D .cube LUT parser (API independent).
// Renderers poll GetParsedLut() and rebuild their texture when dirty.
// The .cube text format is ReShade-compatible; this parser is an independent
// CameraFilters implementation. No ReShade source code is included.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <wchar.h>

#include "filter.h"
#include "shaders_hlsl.h"
#include "settings.h"

namespace cfx {
namespace filter {
using namespace cfx::shaders;

namespace {

struct LutState {
    std::vector<float> data; // size*size*size*3, r fastest
    int size = 0;
    uint64_t generation = 0;
};
LutState g_lut;
std::mutex g_lutMutex;

// Internally baked static-grade LUT (v4.1.0). While active it replaces the
// user .cube snapshot on the LUT texture slot; the shader samples it inside
// GradeWork (FLAG_BAKED_GRADE) instead of running the direct grade math.
struct BakedLutState {
    bool active = false;
    int size = 0;
    uint64_t paramsHash = 0;
    std::vector<float> data; // size^3 * 3, r fastest (z = blue slowest)
};
BakedLutState g_baked;

struct Vec3f {
    float r, g, b;
};

inline Vec3f V3(float r, float g, float b) { return { r, g, b }; }
inline Vec3f V3(float v) { return { v, v, v }; }
inline float Dot3(Vec3f a, Vec3f b) { return a.r * b.r + a.g * b.g + a.b * b.b; }
inline Vec3f Mul3(Vec3f a, Vec3f b) { return { a.r * b.r, a.g * b.g, a.b * b.b }; }
inline Vec3f Add3(Vec3f a, Vec3f b) { return { a.r + b.r, a.g + b.g, a.b + b.b }; }
inline Vec3f Sub3(Vec3f a, Vec3f b) { return { a.r - b.r, a.g - b.g, a.b - b.b }; }
inline Vec3f Scale3(Vec3f a, float s) { return { a.r * s, a.g * s, a.b * s }; }
inline Vec3f Lerp3(Vec3f a, Vec3f b, float t) { return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }
inline Vec3f Max3(Vec3f a, float v) { return { std::max(a.r, v), std::max(a.g, v), std::max(a.b, v) }; }
inline Vec3f Pow3(Vec3f a, Vec3f e) { return { std::pow(a.r, e.r), std::pow(a.g, e.g), std::pow(a.b, e.b) }; }
inline Vec3f Pow3(Vec3f a, float e) { return { std::pow(a.r, e), std::pow(a.g, e), std::pow(a.b, e) }; }
inline float Clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
inline float SmoothStepF(float e0, float e1, float x)
{
    const float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline Vec3f BakeVibrance(Vec3f c, float amount)
{
    const float l = Dot3(c, V3(0.2126f, 0.7152f, 0.0722f));
    const float mx = std::max(c.r, std::max(c.g, c.b));
    const float mn = std::min(c.r, std::min(c.g, c.b));
    const float sat = mx - mn;
    const float k = 1.0f + (amount - 1.0f) * (1.0f - Clamp01(sat));
    return Lerp3(V3(l), c, k);
}

// Replicates GradeWork's static grading chain (everything except tone curve,
// HDR boost, gamut mapping and RenoDRT). Kept in lockstep with shaders_hlsl.cpp.
Vec3f BakeStaticGrade(Vec3f c, const Settings& s, bool linearSpace, bool advanced, Vec3f lift, Vec3f gammaRgb,
                      Vec3f gain, float levelBlack, float levelWhite, float levelMid, float exposureGain,
                      float tempGainR, float tempGainG, float tempGainB, Vec3f tempTint, float brightness,
                      float contrast, float saturation, float gamma)
{
    if (advanced) {
        // ApplyLGG
        c = Add3(Mul3(c, gain), Mul3(lift, Sub3(V3(1.0f), c)));
        c = Pow3(Max3(c, 0.0f), V3(1.0f / std::max(gammaRgb.r, 1e-3f), 1.0f / std::max(gammaRgb.g, 1e-3f),
                                    1.0f / std::max(gammaRgb.b, 1e-3f)));
        // ApplyLevels
        const float b = levelBlack;
        const float w = std::max(levelWhite, b + 1e-3f);
        c = V3((c.r - b) / (w - b), (c.g - b) / (w - b), (c.b - b) / (w - b));
        c = Pow3(Max3(c, 0.0f), 1.0f / std::max(levelMid, 1e-3f));
    }

    if (linearSpace) {
        // ApplyColorGradingLinear
        c = Scale3(c, exposureGain);
        c = Mul3(c, V3(tempGainR, tempGainG, tempGainB));
        c = Scale3(c, 1.0f + brightness);
        c = Add3(Scale3(Sub3(c, V3(0.5f)), contrast), V3(0.5f));
        if (s.vibranceMode) {
            c = BakeVibrance(c, saturation);
        } else {
            const float l = Dot3(c, V3(0.2126f, 0.7152f, 0.0722f));
            c = Lerp3(V3(l), c, saturation);
        }
        if (std::fabs(gamma - 1.0f) > 1e-4f)
            c = Pow3(Max3(c, 0.0f), 1.0f / std::max(gamma, 1e-4f));
    } else {
        // ApplyColorGrading (encoded SDR path)
        c = Scale3(c, exposureGain);
        c.r += tempTint.r * 0.08f;
        c.b -= tempTint.r * 0.08f;
        c.g += tempTint.g * 0.08f;
        c = Add3(c, V3(brightness));
        c = Add3(Scale3(Sub3(c, V3(0.5f)), contrast), V3(0.5f));
        if (s.vibranceMode) {
            c = BakeVibrance(c, saturation);
        } else {
            const float l = Dot3(c, V3(0.2126f, 0.7152f, 0.0722f));
            c = Lerp3(V3(l), c, saturation);
        }
        if (std::fabs(gamma - 1.0f) > 1e-4f)
            c = Pow3(Max3(c, 0.0f), 1.0f / std::max(gamma, 1e-4f));
    }

    const bool gradeExt = s.highlights != 0.0f || s.shadows != 0.0f || std::fabs(s.midtoneContrast - 1.0f) > 0.001f ||
                          s.hueShift != 0.0f;
    if (gradeExt) {
        if (linearSpace) {
            const float mid = 0.18f;
            c = Scale3(Pow3(Scale3(Max3(c, 0.0f), 1.0f / mid), s.midtoneContrast), mid);
        } else if (std::fabs(s.midtoneContrast - 1.0f) > 1e-3f) {
            c = Pow3(Max3(c, 0.0f), s.midtoneContrast);
        }
        if (s.toneCurve < 7.5) {
            const float l = Dot3(c, V3(0.2126f, 0.7152f, 0.0722f));
            const float shadowMask = 1.0f - SmoothStepF(0.0f, 0.35f, l);
            const float highlightMask = SmoothStepF(0.35f, 1.0f, l);
            const float gainHs = 1.0f + s.shadows * 0.30f * shadowMask + s.highlights * 0.30f * highlightMask;
            c = Max3(Scale3(c, gainHs), 0.0f);
        }
        const float amount = s.hueShift;
        if (std::fabs(amount) >= 1e-4f) {
            const float angle = amount * 1.04719755f;
            const float ca = std::cos(angle);
            const float sa = std::sin(angle);
            const Vec3f k = V3(0.57735027f);
            const Vec3f cross = V3(k.g * c.b - k.b * c.g, k.b * c.r - k.r * c.b, k.r * c.g - k.g * c.r);
            const float kd = Dot3(k, c);
            c = Add3(Add3(Scale3(c, ca), Scale3(cross, sa)), Scale3(k, kd * (1.0f - ca)));
        }
    }
    return c;
}

uint64_t HashBakedParams(const Settings& s, bool linearSpace, bool hdrContent)
{
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const void* data, size_t n) {
        const auto* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
    };
    auto mixF = [&](float v) { mix(&v, sizeof(v)); };
    auto mixI = [&](int v) { mix(&v, sizeof(v)); };
    mixI(s.internalLutMode);
    mixI(linearSpace ? 1 : 0);
    mixI(hdrContent ? 1 : 0);
    mixI(s.advancedColor ? 1 : 0);
    mixI(s.vibranceMode ? 1 : 0);
    mixI(s.toneCurve);
    for (int i = 0; i < 3; ++i) {
        mixF(s.lggLift[i]);
        mixF(s.lggGamma[i]);
        mixF(s.lggGain[i]);
    }
    mixF(s.levelBlack);
    mixF(s.levelWhite);
    mixF(s.levelMid);
    mixF(s.exposure);
    mixF(s.temperature);
    mixI(s.colorTempK);
    mixF(s.tint);
    mixF(s.brightness);
    mixF(s.contrast);
    mixF(s.saturation);
    mixF(s.gamma);
    mixF(s.highlights);
    mixF(s.shadows);
    mixF(s.midtoneContrast);
    mixF(s.hueShift);
    return h;
}

bool BakedGradeEligible(const Settings& s, bool linearSpace, bool hdrContent)
{
    if (s.internalLutMode <= 0 || hdrContent || (s.autoExposure && s.autoExposureStrength > 0.001f))
        return false;
    if (!g_lut.data.empty() && s.lutStrength > 0.001f)
        return false; // user .cube LUT owns the LUT slot
    const bool advancedActive = s.advancedColor &&
        (std::fabs(s.lggLift[0]) + std::fabs(s.lggLift[1]) + std::fabs(s.lggLift[2]) > 1e-4f ||
         std::fabs(s.lggGamma[0] - 1.0f) + std::fabs(s.lggGamma[1] - 1.0f) + std::fabs(s.lggGamma[2] - 1.0f) > 1e-4f ||
         std::fabs(s.lggGain[0] - 1.0f) + std::fabs(s.lggGain[1] - 1.0f) + std::fabs(s.lggGain[2] - 1.0f) > 1e-4f ||
         std::fabs(s.levelBlack) > 1e-4f || std::fabs(s.levelWhite - 1.0f) > 1e-4f || std::fabs(s.levelMid - 1.0f) > 1e-4f);
    const float wb = s.colorTempK > 0
                         ? std::max(-1.0f, std::min(1.0f, (6500.0f - static_cast<float>(s.colorTempK)) / 6500.0f))
                         : s.temperature;
    const bool gradeActive = std::fabs(s.exposure) > 1e-4f || std::fabs(wb) > 1e-4f || std::fabs(s.tint) > 1e-4f ||
                             std::fabs(s.brightness) > 1e-4f || std::fabs(s.contrast - 1.0f) > 1e-4f ||
                             std::fabs(s.saturation - 1.0f) > 1e-4f || std::fabs(s.gamma - 1.0f) > 1e-4f;
    const bool extActive = s.highlights != 0.0f || s.shadows != 0.0f || std::fabs(s.midtoneContrast - 1.0f) > 0.001f ||
                           s.hueShift != 0.0f;
    // Baked LUT only makes sense when there is static grading to replace.
    if (!advancedActive && !gradeActive && !(linearSpace && extActive))
        return false;
    // Ext-only with toneCurve >= 7.5: only midtone/hue are static; if only
    // highlights/shadows are active (consumed inside RenoDRT) skip the bake.
    if (!advancedActive && !gradeActive) {
        const bool staticExt = std::fabs(s.midtoneContrast - 1.0f) > 0.001f || s.hueShift != 0.0f;
        if (!staticExt)
            return false;
    }
    (void)linearSpace;
    return true;
}

bool StartsWithCI(const char* s, const char* prefix)
{
    while (*prefix) {
        char a = static_cast<char>(tolower(static_cast<unsigned char>(*s)));
        char b = static_cast<char>(tolower(static_cast<unsigned char>(*prefix)));
        if (!*s || a != b)
            return false;
        ++s;
        ++prefix;
    }
    return true;
}

const char* SkipWs(const char* p)
{
    while (*p == ' ' || *p == '\t')
        ++p;
    return p;
}

// Locale-independent ASCII float triple parser (handles European Windows locales
// where sscanf("%f") expects ',' instead of '.').
bool ParseFloat3C(const char* s, float& r, float& g, float& b)
{
    const char* end = s + std::strlen(s);
    float vals[3] = {};
    const char* cur = s;
    for (int i = 0; i < 3; ++i) {
        cur = SkipWs(cur);
        if (cur >= end)
            return false;
        auto res = std::from_chars(cur, end, vals[i]);
        if (res.ec != std::errc() || !std::isfinite(vals[i]))
            return false;
        cur = res.ptr;
    }
    r = vals[0];
    g = vals[1];
    b = vals[2];
    return true;
}

// Trilinear sample of a size^3 LUT (R fastest, B slowest) at normalized u,v,w in [0,1].
void SampleLut3D(const std::vector<float>& src, int size, float u, float v, float w, float out[3])
{
    auto clamp01 = [](float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); };
    const float fx = clamp01(u) * static_cast<float>(size - 1);
    const float fy = clamp01(v) * static_cast<float>(size - 1);
    const float fz = clamp01(w) * static_cast<float>(size - 1);
    const int x0 = static_cast<int>(fx);
    const int y0 = static_cast<int>(fy);
    const int z0 = static_cast<int>(fz);
    const int x1 = std::min(x0 + 1, size - 1);
    const int y1 = std::min(y0 + 1, size - 1);
    const int z1 = std::min(z0 + 1, size - 1);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);
    const float tz = fz - static_cast<float>(z0);

    auto at = [&](int x, int y, int z, int c) {
        const size_t idx = (static_cast<size_t>(z) * size * size + static_cast<size_t>(y) * size + x) * 3 + c;
        return src[idx];
    };

    for (int c = 0; c < 3; ++c) {
        const float c000 = at(x0, y0, z0, c);
        const float c100 = at(x1, y0, z0, c);
        const float c010 = at(x0, y1, z0, c);
        const float c110 = at(x1, y1, z0, c);
        const float c001 = at(x0, y0, z1, c);
        const float c101 = at(x1, y0, z1, c);
        const float c011 = at(x0, y1, z1, c);
        const float c111 = at(x1, y1, z1, c);
        const float c00 = c000 + (c100 - c000) * tx;
        const float c10 = c010 + (c110 - c010) * tx;
        const float c01 = c001 + (c101 - c001) * tx;
        const float c11 = c011 + (c111 - c011) * tx;
        const float c0 = c00 + (c10 - c00) * ty;
        const float c1 = c01 + (c11 - c01) * ty;
        out[c] = c0 + (c1 - c0) * tz;
    }
}

} // namespace

bool LoadLutFromFile(const char* utf8Path, char* errOut, size_t errSize)
{
    if (errOut && errSize)
        errOut[0] = '\0';
    if (!utf8Path || !*utf8Path)
        return false;

    auto toWide = [](const char* utf8) -> std::wstring {
        int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
        if (len <= 0)
            return {};
        std::wstring w(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), len);
        w.resize(static_cast<size_t>(len - 1));
        return w;
    };

    std::wstring wpath = toWide(utf8Path);
    if (wpath.empty()) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "invalid path encoding");
        return false;
    }

    // Relative .cube paths resolve next to CameraFilters.ini, not against the
    // game's current working directory (which may be elsewhere or change).
    const bool absolute = (wpath.size() >= 2 && wpath[1] == L':') ||
                          (wpath.size() >= 2 && wpath[0] == L'\\' && wpath[1] == L'\\') ||
                          (!wpath.empty() && (wpath[0] == L'\\' || wpath[0] == L'/'));
    if (!absolute) {
        std::string base = settings::IniPath();
        const size_t slash = base.find_last_of("\\/");
        if (slash != std::string::npos)
            base.resize(slash + 1);
        base += utf8Path;
        wpath = toWide(base.c_str());
    }

    FILE* f = _wfopen(wpath.c_str(), L"rb");
    if (!f) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "cannot open file: %s", utf8Path);
        return false;
    }

    std::vector<float> data;
    int size = 0;
    bool sawSize = false;
    bool overflow = false;
    float domMin[3] = { 0.0f, 0.0f, 0.0f };
    float domMax[3] = { 1.0f, 1.0f, 1.0f };
    constexpr int kMaxLutSize = 65;
    size_t maxFloats = static_cast<size_t>(kMaxLutSize) * kMaxLutSize * kMaxLutSize * 3;
    std::string line;
    bool firstLine = true;
    bool lineTooLong = false;
    auto readLine = [&](std::string& out) -> bool {
        out.clear();
        char chunk[512];
        while (fgets(chunk, sizeof(chunk), f)) {
            const size_t n = strlen(chunk);
            if (out.size() + n > (1u << 20)) {
                lineTooLong = true;
                return false;
            }
            out.append(chunk, n);
            if (n && chunk[n - 1] == '\n')
                return true;
            if (n < sizeof(chunk) - 1)
                return true; // EOF without a trailing newline
        }
        return !out.empty();
    };
    try {
        while (readLine(line)) {
            const char* p = line.c_str();
            if (firstLine) {
                firstLine = false;
                if (line.size() >= 3 && static_cast<unsigned char>(p[0]) == 0xEF &&
                    static_cast<unsigned char>(p[1]) == 0xBB && static_cast<unsigned char>(p[2]) == 0xBF)
                    p += 3;
            }
            const char* s = SkipWs(p);
            if (!*s || *s == '\n' || *s == '\r' || *s == '#')
                continue;
            if (StartsWithCI(s, "LUT_3D_SIZE")) {
                size = atoi(s + 11);
                sawSize = true;
                if (size < 2 || size > kMaxLutSize) {
                    fclose(f);
                    if (errOut && errSize)
                        snprintf(errOut, errSize, "missing or invalid LUT_3D_SIZE (2..%d supported)", kMaxLutSize);
                    return false;
                }
                maxFloats = static_cast<size_t>(size) * size * size * 3;
                data.reserve(maxFloats);
                continue;
            }
            if (StartsWithCI(s, "LUT_1D_SIZE")) {
                fclose(f);
                if (errOut && errSize)
                    snprintf(errOut, errSize, "1D LUTs are not supported, use a 3D .cube file");
                return false;
            }
            if (StartsWithCI(s, "DOMAIN_MIN")) {
                float a = 0, b = 0, c = 0;
                if (ParseFloat3C(s + 10, a, b, c)) {
                    domMin[0] = a;
                    domMin[1] = b;
                    domMin[2] = c;
                }
                continue;
            }
            if (StartsWithCI(s, "DOMAIN_MAX")) {
                float a = 1, b = 1, c = 1;
                if (ParseFloat3C(s + 10, a, b, c)) {
                    domMax[0] = a;
                    domMax[1] = b;
                    domMax[2] = c;
                }
                continue;
            }
            if (StartsWithCI(s, "TITLE"))
                continue;
            float r = 0, g = 0, b = 0;
            if (ParseFloat3C(s, r, g, b)) {
                if (data.size() + 3 > maxFloats) {
                    overflow = true;
                    break;
                }
                data.push_back(r);
                data.push_back(g);
                data.push_back(b);
            }
        }
    } catch (const std::bad_alloc&) {
        fclose(f);
        if (errOut && errSize)
            snprintf(errOut, errSize, "out of memory loading LUT");
        return false;
    }
    fclose(f);

    if (lineTooLong) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "line too long in .cube file");
        return false;
    }
    if (!sawSize || size < 2 || size > kMaxLutSize) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "missing or invalid LUT_3D_SIZE (2..%d supported)", kMaxLutSize);
        return false;
    }
    if (overflow || static_cast<long long>(data.size()) != static_cast<long long>(size) * size * size * 3) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "data point count does not match LUT_3D_SIZE");
        return false;
    }
    if (domMax[0] <= domMin[0] + 1e-5f || domMax[1] <= domMin[1] + 1e-5f || domMax[2] <= domMin[2] + 1e-5f) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "invalid DOMAIN_MIN / DOMAIN_MAX range");
        return false;
    }

    // If the .cube file specifies a non-unit input domain, resample the table
    // onto [0, 1]^3 once at load time so shaders can sample directly in [0, 1].
    const bool customDomain =
        (std::fabs(domMin[0]) > 1e-5f || std::fabs(domMin[1]) > 1e-5f || std::fabs(domMin[2]) > 1e-5f ||
         std::fabs(domMax[0] - 1.0f) > 1e-5f || std::fabs(domMax[1] - 1.0f) > 1e-5f ||
         std::fabs(domMax[2] - 1.0f) > 1e-5f);
    if (customDomain && domMax[0] > domMin[0] + 1e-5f && domMax[1] > domMin[1] + 1e-5f &&
        domMax[2] > domMin[2] + 1e-5f) {
        std::vector<float> resampled;
        try {
            resampled.resize(data.size());
        } catch (const std::bad_alloc&) {
            if (errOut && errSize)
                snprintf(errOut, errSize, "out of memory loading LUT");
            return false;
        }
        const float invN = 1.0f / static_cast<float>(size - 1);
        for (int z = 0; z < size; ++z) {
            const float inB = static_cast<float>(z) * invN;
            const float w = (inB - domMin[2]) / (domMax[2] - domMin[2]);
            for (int y = 0; y < size; ++y) {
                const float inG = static_cast<float>(y) * invN;
                const float v = (inG - domMin[1]) / (domMax[1] - domMin[1]);
                for (int x = 0; x < size; ++x) {
                    const float inR = static_cast<float>(x) * invN;
                    const float u = (inR - domMin[0]) / (domMax[0] - domMin[0]);
                    float rgb[3] = {};
                    SampleLut3D(data, size, u, v, w, rgb);
                    const size_t idx = (static_cast<size_t>(z) * size * size + static_cast<size_t>(y) * size + x) * 3;
                    resampled[idx + 0] = rgb[0];
                    resampled[idx + 1] = rgb[1];
                    resampled[idx + 2] = rgb[2];
                }
            }
        }
        data.swap(resampled);
    }

    {
        std::lock_guard<std::mutex> lk(g_lutMutex);
        g_lut.data.swap(data);
        g_lut.size = size;
        ++g_lut.generation;
    }
    return true;
}

void ClearLut()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    g_lut.data.clear();
    g_lut.size = 0;
    ++g_lut.generation;
}

bool HasLut()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    return !g_lut.data.empty();
}

void UpdateInternalLut(const Settings& s, bool linearSpace, bool hdrContent)
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    const bool eligible = BakedGradeEligible(s, linearSpace, hdrContent);
    if (!eligible) {
        if (g_baked.active) {
            g_baked.active = false;
            g_baked.data.clear();
            g_baked.size = 0;
            g_baked.paramsHash = 0;
            ++g_lut.generation;
        }
        return;
    }
    const int wantSize = s.internalLutMode == 2 ? 65 : 33;
    const uint64_t hash = HashBakedParams(s, linearSpace, hdrContent);
    if (g_baked.active && g_baked.size == wantSize && g_baked.paramsHash == hash)
        return;

    // Same precomputed gains FillCB hands to the shader.
    const float wb = s.colorTempK > 0
                         ? std::max(-1.0f, std::min(1.0f, (6500.0f - static_cast<float>(s.colorTempK)) / 6500.0f))
                         : s.temperature;
    const float exposureGain = std::exp2(TuneExposure(s.exposure));
    const float tempGainR = std::exp2(wb * 0.15f);
    const float tempGainG = std::exp2(s.tint * 0.10f);
    const float tempGainB = std::exp2(-wb * 0.15f);
    const float brightness = TuneBrightness(s.brightness);
    const float contrast = TuneContrast(s.contrast);
    const float saturation = TuneSaturation(s.saturation);
    const Vec3f lift = V3(s.lggLift[0], s.lggLift[1], s.lggLift[2]);
    const Vec3f gammaRgb = V3(TuneLggGamma(s.lggGamma[0]), TuneLggGamma(s.lggGamma[1]), TuneLggGamma(s.lggGamma[2]));
    const Vec3f gain = V3(s.lggGain[0], s.lggGain[1], s.lggGain[2]);
    const Vec3f tempTint = V3(wb, s.tint, 0.0f);

    std::vector<float> data(static_cast<size_t>(wantSize) * wantSize * wantSize * 3);
    const float invN = 1.0f / static_cast<float>(wantSize - 1);
    for (int z = 0; z < wantSize; ++z) {
        for (int y = 0; y < wantSize; ++y) {
            for (int x = 0; x < wantSize; ++x) {
                Vec3f c = V3(x * invN, y * invN, z * invN);
                const Vec3f o = BakeStaticGrade(c, s, linearSpace, s.advancedColor, lift, gammaRgb, gain,
                                                s.levelBlack, s.levelWhite, s.levelMid, exposureGain, tempGainR,
                                                tempGainG, tempGainB, tempTint, brightness, contrast, saturation,
                                                s.gamma);
                const size_t idx = (static_cast<size_t>(z) * wantSize * wantSize + static_cast<size_t>(y) * wantSize + x) * 3;
                data[idx + 0] = o.r;
                data[idx + 1] = o.g;
                data[idx + 2] = o.b;
            }
        }
    }
    g_baked.data.swap(data);
    g_baked.size = wantSize;
    g_baked.paramsHash = hash;
    g_baked.active = true;
    ++g_lut.generation;
}

bool BakedGradeActive()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    return g_baked.active;
}

bool LutSnapshotIsBaked()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    return g_baked.active;
}

void EvaluateBakedLut(const float rgb[3], float out[3])
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    if (!g_baked.active || g_baked.size < 2) {
        out[0] = rgb[0];
        out[1] = rgb[1];
        out[2] = rgb[2];
        return;
    }
    const int n = g_baked.size;
    const float fc[3] = { Clamp01(rgb[0]) * (n - 1), Clamp01(rgb[1]) * (n - 1), Clamp01(rgb[2]) * (n - 1) };
    const int i0 = static_cast<int>(fc[0]);
    const int j0 = static_cast<int>(fc[1]);
    const int k0 = static_cast<int>(fc[2]);
    const int i1 = std::min(i0 + 1, n - 1);
    const int j1 = std::min(j0 + 1, n - 1);
    const int k1 = std::min(k0 + 1, n - 1);
    const float fr = fc[0] - i0, fg = fc[1] - j0, fb = fc[2] - k0;
    auto at = [&](int x, int y, int z, int c) {
        return g_baked.data[(static_cast<size_t>(z) * n * n + static_cast<size_t>(y) * n + x) * 3 + c];
    };
    auto corner = [&](int x, int y, int z, int c) { return at(x, y, z, c); };
    for (int c = 0; c < 3; ++c) {
        float v;
        if (fr >= fg) {
            if (fg >= fb)
                v = corner(i0, j0, k0, c) + fr * (corner(i1, j0, k0, c) - corner(i0, j0, k0, c)) +
                    fg * (corner(i1, j1, k0, c) - corner(i1, j0, k0, c)) +
                    fb * (corner(i1, j1, k1, c) - corner(i1, j1, k0, c));
            else if (fr >= fb)
                v = corner(i0, j0, k0, c) + fr * (corner(i1, j0, k0, c) - corner(i0, j0, k0, c)) +
                    fb * (corner(i1, j0, k1, c) - corner(i1, j0, k0, c)) +
                    fg * (corner(i1, j1, k1, c) - corner(i1, j0, k1, c));
            else
                v = corner(i0, j0, k0, c) + fb * (corner(i0, j0, k1, c) - corner(i0, j0, k0, c)) +
                    fr * (corner(i1, j0, k1, c) - corner(i0, j0, k1, c)) +
                    fg * (corner(i1, j1, k1, c) - corner(i1, j0, k1, c));
        } else {
            if (fb >= fg)
                v = corner(i0, j0, k0, c) + fb * (corner(i0, j0, k1, c) - corner(i0, j0, k0, c)) +
                    fg * (corner(i0, j1, k1, c) - corner(i0, j0, k1, c)) +
                    fr * (corner(i1, j1, k1, c) - corner(i0, j1, k1, c));
            else if (fb >= fr)
                v = corner(i0, j0, k0, c) + fg * (corner(i0, j1, k0, c) - corner(i0, j0, k0, c)) +
                    fb * (corner(i0, j1, k1, c) - corner(i0, j1, k0, c)) +
                    fr * (corner(i1, j1, k1, c) - corner(i0, j1, k1, c));
            else
                v = corner(i0, j0, k0, c) + fg * (corner(i0, j1, k0, c) - corner(i0, j0, k0, c)) +
                    fr * (corner(i1, j1, k0, c) - corner(i0, j1, k0, c)) +
                    fb * (corner(i1, j1, k1, c) - corner(i1, j1, k0, c));
        }
        out[c] = v;
    }
}

namespace detail {

uint64_t LutGeneration()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    return g_lut.generation;
}

void GetLutSnapshot(std::vector<float>& outData, int& outSize, uint64_t& outGeneration)
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    if (g_baked.active) {
        outData = g_baked.data;
        outSize = g_baked.size;
    } else {
        outData = g_lut.data;
        outSize = g_lut.size;
    }
    outGeneration = g_lut.generation;
}

} // namespace detail

} // namespace filter
} // namespace cfx
