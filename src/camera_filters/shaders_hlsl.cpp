// CameraFilters - shared HLSL sources (D3D11 and D3D12 use the same code,
// compiled as vs_4_0/ps_4_0 for D3D11 and vs_5_0/ps_5_0 for D3D12).
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <string>

#include "filter.h"
#include "shaders_hlsl.h"
#include "game_hdr.h"

namespace cfx {
namespace shaders {

const char* kVsSrc = R"HLSL(
void VSMain(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
}
)HLSL";

// Shared cbuffer + helpers --------------------------------------------------
static const std::string s_psHeader = (std::string(R"HLSL(
Texture2D tColor : register(t10);
Texture2D tDepth : register(t13);
Texture3D tLut   : register(t11);
Texture2D tBloom : register(t12);
SamplerState sLinear : register(s10);

cbuffer CBFilters : register(b10)
{
    // Named flagsRaw so specialized variants can redefine `flags` below as a
    // masked expression and let the compiler fold unused feature blocks.
    int   flagsRaw;
    float frame;
    float exposure;
    float temperature;
    float tint;
    float brightness;
    float contrast;
    float saturation;
    float gamma;
    float sharpenAmount;
    float sharpenRadius;
    float vignetteStrength;
    float vignetteRadius;
    float ueHudDelta; float ueTextDelta; float ueGuard;
    float4 vignetteColor; // .a = precomputed exp2(TuneExposure(exposure))
    float grainAmount;
    float lutSize;
    float2 texelSize;
    float bloomThreshold;
    float bloomIntensity;
    float bloomRadius;
    float dofStrength;
    float dofFocusX;
    float dofFocusY;
    float dofFocusRadius;
    float dofBlurScale;
    float hdrPaperWhite;
    float hdrPeakNits;
    float hdrBlack;
    float hdrLocal;
    float hdrLocalRadius;
    float autoHdrStrength;
    float autoHdrTarget;
    float hdrBoost;
    float tempGainR;
    float lggLiftR; float lggLiftG; float lggLiftB; float gamutMap;
    float lggGammaR; float lggGammaG; float lggGammaB; float tintGainG;
    float lggGainR; float lggGainG; float lggGainB; float tempGainB;
    float levelBlack; float levelWhite; float levelMid; float curveStrength;
    float toneCurve; float clarityStrength; float clarityRadius; float debandThreshold;
    float debandRadius; float multiScaleBloom; float hudProtect; float hudMargin;
    float highlights; float shadows; float midtoneContrast; float hueShift;
    float lutStrength; float lutInterp; float lutSpace; float debugView;
    float renoDrtMidGray; float renoDrtDechroma; float renoDrtFlare; float renoDrtHueCorrection;
    float renoDrtScaling; float renoDrtWhiteClip; float renoDrtToneMap; float renoDrtHueMethod;
    float lutBrightness; float chromaAmount; float lensDistortion; float hdrSun;
    float hdrSunRadius; float hdrSunThreshold; float gamutExpand;
    float anamorphic; float halation; float glowPad0; float glowPad1;
    float ditherAmount; float ditherPad0; float ditherPad1; float ditherPad2;
    float depthFog; float depthFogStart; float depthFogEnd; float depthSkyTint;
    float depthReversed; float depthAvailable; float depthNear; float depthFar;
    float depthFocus; float depthRange; float depthBlur; float depthDof;
    float4 ueChromaLut[4];
};

#define FLAG_SHARPEN   1
#define FLAG_VIGNETTE  2
#define FLAG_GRAIN     4
#define FLAG_LUT       8
#define FLAG_HDR       16
#define FLAG_BLOOM     32
#define FLAG_DOF       64
#define FLAG_PQ        128
#define FLAG_CAS       256
#define FLAG_DEBAND    512
#define FLAG_CLARITY   1024
#define FLAG_VIBRANCE  2048
#define FLAG_LGG       4096
#define FLAG_LEVELS    8192
#define FLAG_SRGB      16384
#define FLAG_SCRGB     32768
#define FLAG_AUTOHDR   65536
#define FLAG_SDR_IN_HDR 131072
#define FLAG_HUD_PROTECT 262144
#define FLAG_HUD_GRADE_EDGES 524288
#define FLAG_MERGED 1048576
#define FLAG_HUD_DEBUG 2097152
#define FLAG_HUD_HALF 4194304
#define FLAG_GRADE_EXT 8388608
#define FLAG_LUT_TETRA 16777216
#define FLAG_GRAIN_FILM 33554432
#define FLAG_RENODRT 67108864
#define FLAG_AUTOHDR_LUMA_ALPHA 134217728
#define FLAG_HUD_EDGE_ONLY 268435456
#define FLAG_CHROMA 536870912
#define FLAG_HDR_SUN 1073741824
#define FLAG_BAKED_GRADE 0x80000000

#ifdef CFX_FLAG_MASK
#define flags (flagsRaw & (int)(CFX_FLAG_MASK))
#else
#define flags flagsRaw
#endif

// --- Cinematic helpers ------------------------------------------------------
float2 LensDistortUV(float2 uv)
{
    if (abs(lensDistortion) <= 0.001)
        return uv;
    float2 p = uv * 2.0 - 1.0;
    float r2 = dot(p, p);
    p *= 1.0 + lensDistortion * 0.25 * r2;
    return saturate(p * 0.5 + 0.5);
}

float3 ApplyChroma(float2 uv, float3 c)
{
    if (chromaAmount <= 0.001)
        return c;
    float2 d = uv - 0.5;
    float2 off = d * (chromaAmount * 0.01);
    c.r = tColor.SampleLevel(sLinear, uv + off, 0.0).r;
    c.b = tColor.SampleLevel(sLinear, uv - off, 0.0).b;
    return c;
}

// Cheap screen-space highlight glow. It samples the encoded source around the
// pixel; no extra render target or decode is needed. This is deliberately an
// approximation of RenoDX's engine-level HDR sun, not the real sun shader.
float3 ApplyHdrSun(float2 uv, float3 c, float hudSpatial)
{
    if (hdrSun <= 0.001)
        return c;
    float2 o = texelSize * max(hdrSunRadius, 1.0);
    const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
    const float2 taps[6] = {
        float2( 1.0,  0.0), float2(-1.0,  0.0),
        float2( 2.0,  0.0), float2(-2.0,  0.0),
        float2( 0.0,  1.0), float2( 0.0, -1.0),
    };
    float3 glow = 0.0;
    float wsum = 0.0;
    const float t0 = clamp(hdrSunThreshold, 0.05, 0.9);
    const float t1 = min(t0 * 1.5, 1.0);
    [unroll]
    for (int i = 0; i < 6; ++i) {
        float3 s = tColor.SampleLevel(sLinear, uv + taps[i] * o, 0.0).rgb;
        float l = dot(s, lumaW);
        float w = smoothstep(t0, t1, l);
        glow += s * w;
        wsum += w;
    }
    glow /= max(wsum, 1.0);
    return c + glow * hdrSun * (1.0 - saturate(hudSpatial)) * float3(1.0, 0.85, 0.65);
}

float3 ApplyAnamorphic(float2 uv, float3 c, float hudSpatial)
{
    if (anamorphic <= 0.001)
        return c;
    float2 o = texelSize * max(hdrSunRadius * 2.0, 2.0);
    const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
    const float2 taps[6] = {
        float2( 1.0, 0.0), float2(-1.0, 0.0),
        float2( 2.0, 0.0), float2(-2.0, 0.0),
        float2( 3.0, 0.0), float2(-3.0, 0.0),
    };
    float3 glow = 0.0;
    float wsum = 0.0;
    const float t0 = clamp(hdrSunThreshold, 0.05, 0.9);
    const float t1 = min(t0 * 1.5, 1.0);
    [unroll]
    for (int i = 0; i < 6; ++i) {
        float3 s = tColor.SampleLevel(sLinear, uv + taps[i] * o, 0.0).rgb;
        float w = smoothstep(t0, t1, dot(s, lumaW));
        glow += s * w;
        wsum += w;
    }
    glow /= max(wsum, 1.0);
    return c + glow * anamorphic * (1.0 - saturate(hudSpatial)) * float3(0.35, 0.55, 1.0);
}

float3 ApplyHalation(float2 uv, float3 c, float hudSpatial)
{
    if (halation <= 0.001)
        return c;
    float2 o = texelSize * max(hdrSunRadius * 0.6, 1.0);
    const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
    const float2 taps[4] = {
        float2( 1.0, 0.0), float2(-1.0, 0.0),
        float2( 0.0, 1.0), float2( 0.0, -1.0),
    };
    float3 glow = 0.0;
    float wsum = 0.0;
    const float t0 = clamp(hdrSunThreshold, 0.05, 0.9);
    const float t1 = min(t0 * 1.5, 1.0);
    [unroll]
    for (int i = 0; i < 4; ++i) {
        float3 s = tColor.SampleLevel(sLinear, uv + taps[i] * o, 0.0).rgb;
        float w = smoothstep(t0, t1, dot(s, lumaW));
        glow += s * w;
        wsum += w;
    }
    glow /= max(wsum, 1.0);
    return c + glow * halation * (1.0 - saturate(hudSpatial)) * float3(1.0, 0.35, 0.20);
}

float3 ApplyDither(float3 c, float2 p, float frameNo)
{
    if (ditherAmount <= 1e-6)
        return c;
    // Cheap 8-bit hash; a tiny code-value noise breaks banding on 10-bit
    // gradients without a texture or extra tap.
    float2 q = p + float2(5.588238, 5.588238) * fmod(frameNo, 64.0);
    float n = frac(52.9829189 * frac(dot(q, float2(0.06711056, 0.00583715))));
    return c + (n - 0.5) * ditherAmount;
}

// View-space distance in metres for a raw depth sample. Reversed-Z with an
// infinite far plane (the UE5 default) is z = near / d; a finite far plane
// uses the standard perspective inverse. Returns 0 for the sky or an
// unusable value, so callers can skip the pixel.
float LinearDepthMeters(float d)
{
    if (depthAvailable < 0.5)
        return 0.0;
    d = saturate(d);
    const float n = max(depthNear, 0.001);
    const float f = depthFar;
    if (depthReversed > 0.5) {
 )HLSL") + std::string(R"HLSL(       if (d <= 1e-7)
            return 0.0; // sky
        if (f > n)
            return (n * f) / max(n + d * (f - n), 1e-6);
        return n / d; // infinite far plane
    }
    if (d >= 0.999999)
        return 0.0; // sky
    const float finiteFar = f > n ? f : 1000.0;
    if (f > n)
        return (n * f) / max(f - d * (f - n), 1e-6);
    // Non-reversed depth without a far plane: assume a 1 km far plane rather
    // than inventing a hyperbolic curve.
    return (n * finiteFar) / max(finiteFar - d * (finiteFar - n), 1e-6);
}

float RawDepthAt(float2 uv)
{
    return tDepth.SampleLevel(sLinear, uv, 0.0).r;
}

float SkyMask(float d)
{
    return depthReversed > 0.5 ? step(d, 1e-6) : step(0.999999, d);
}

// Depth-of-field from the captured scene depth. This is a conservative
// far-field blur: pixels in front of the focus plane are left sharp, because
// a single-pass gather cannot composite a defocused foreground over a sharp
// background without smearing silhouettes. Taps that sit in front of the
// centre pixel are rejected for the same reason, which is what keeps the
// image stable instead of tearing textures apart.
float3 ApplyDepthDoF(float2 uv, float3 raw, float hudSpatial)
{
    if (depthDof < 0.5 || depthAvailable < 0.5 || depthBlur < 0.05)
        return raw;

    const float dCenter = RawDepthAt(uv);
    const float zCenter = LinearDepthMeters(dCenter);
    const float focus = max(depthFocus, 0.05);
    if (zCenter <= 0.0 || zCenter < focus)
        return raw; // sky, invalid, or in front of the focus plane: keep sharp

    const float range = max(depthRange, 0.02);
    const float inFocus = saturate(range / focus);
    float defocus = abs(zCenter - focus) / max(zCenter, 0.05);
    float t = saturate((defocus - inFocus) / max(1.0 - inFocus, 0.02));
    t *= t;
    const float radiusPx = min(depthBlur * t, 16.0);
    if (radiusPx < 0.35)
        return raw;

    // 16-tap golden-angle spiral. The rotation is hashed from the pixel
    // position, not the frame number, so the pattern is fixed and cannot
    // shimmer from frame to frame.
    const int kTaps = 16;
    const float kGolden = 2.39996323;
    const uint2 ip = uint2(uv / texelSize + 0.5);
    const float jitter = frac(float(ip.x * 7u + ip.y * 13u) * 0.61803398) * kGolden;

    float3 acc = raw;
    float wsum = 1.0;
    [unroll]
    for (int i = 0; i < kTaps; ++i) {
        float fi = (float(i) + 0.5) / float(kTaps);
        float r = sqrt(fi) * radiusPx;
        float a = float(i) * kGolden + jitter;
        float2 suv = uv + float2(cos(a), sin(a)) * r * texelSize.xy;
        float zTap = LinearDepthMeters(RawDepthAt(suv));
        if (zTap <= 0.0)
            continue; // sky tap: nothing useful to mix in
        // Never pull a nearer (sharp) object into a blurred far pixel.
        if (zTap < zCenter * 0.85)
            continue;
        float defTap = abs(zTap - focus) / max(zTap, 0.05);
        float tTap = saturate((defTap - inFocus) / max(1.0 - inFocus, 0.02));
        tTap *= tTap;
        // Taps that are themselves sharp get a small weight; strongly
        // defocused taps dominate. This avoids a halo of sharp detail.
        float w = 0.35 + 0.65 * tTap;
        acc += tColor.SampleLevel(sLinear, suv, 0.0).rgb * w;
        wsum += w;
    }
    float3 blurred = acc / wsum;
    return lerp(raw, blurred, saturate(t * 1.25) * (1.0 - saturate(hudSpatial)));
}

float3 ApplyDepthWork(float2 uv, float3 c, float hudSpatial)
{
    if (depthAvailable < 0.5 || (depthFog <= 0.001 && depthSkyTint <= 0.001))
        return c;
    const float d = RawDepthAt(uv);
    const float z = LinearDepthMeters(d);
    const float protect = 1.0 - saturate(hudSpatial);

    c = lerp(c, float3(0.32, 0.50, 0.90), SkyMask(d) * saturate(depthSkyTint) * protect);

    if (z > 0.0) {
        float a = max(depthFogStart, 0.0);
        float b = max(depthFogEnd, a + 0.001);
        float fog = smoothstep(a, b, z) * saturate(depthFog) * protect;
        c = lerp(c, float3(0.55, 0.60, 0.68), fog);
    }
    return c;
}

// Debug: linear scene depth, white = camera, black = 100 m and beyond,
// blue = sky. Grey means the depth capture itself is flat or missing.
float3 DepthDebugColor(float2 uv)
{
    if (depthAvailable < 0.5)
        return float3(0.45, 0.0, 0.45);
    const float d = RawDepthAt(uv);
    if (SkyMask(d) > 0.5)
        return float3(0.05, 0.15, 0.45);
    const float z = LinearDepthMeters(d);
    if (z <= 0.0)
        return float3(0.45, 0.0, 0.45);
    return saturate(1.0 - pow(saturate(z / 100.0), 0.35)).xxx;
}

// Luminance-preserving AP1 chroma expansion. This is a creative HDR gamut
// expansion, not a colour-managed wide-gamut conversion.
float3 ExpandGamutLinear(float3 c, float amt)
{
    amt = saturate(amt);
    if (amt <= 0.001)
        return c;
    const float3x3 srgbToAp1 = {
        0.6131914784, 0.3395120888, 0.0473663312,
        0.0702069045, 0.9163358171, 0.0134500113,
        0.0206188714, 0.1095672943, 0.8696067475,
    };
    const float3x3 ap1ToSrgb = {
         1.7050515455, -0.6217906804, -0.0832583971,
        -0.1302571442,  1.1408028901, -0.0105485284,
        -0.0240032750, -0.1289687693,  1.1529717079,
    };
    float3 ap1 = mul(srgbToAp1, max(c, 0.0));
    float y = max(dot(ap1, float3(0.2722287168, 0.6740817658, 0.0536895174)), 1e-5);
    float3 chroma = ap1 / y;
    float dist = dot(chroma - 1.0, chroma - 1.0);
    float amount = (1.0 - exp2(-4.0 * dist)) * (1.0 - exp2(-4.0 * amt * y * y));
    ap1 = lerp(ap1, y * (chroma * 1.15), saturate(amount));
    return mul(ap1ToSrgb, ap1);
}


// SMPTE ST 2084 (PQ). 0..1 encodes 0..10000 nits.
float3 PQToLinear(float3 p)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    float3 p2 = pow(max(p, 0.0), 1.0 / m2);
    float3 num = max(p2 - c1, 0.0);
    float3 den = max(c2 - c3 * p2, 1e-6);
    return pow(num / den, 1.0 / m1); // 1.0 = 10000 nits
}

float3 LinearToPQ(float3 L)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    float3 Lm = pow(max(L, 0.0), m1);
    float3 num = c1 + c2 * Lm;
    float3 den = 1.0 + c3 * Lm;
    return pow(max(num / den, 0.0), m2);
}

// Paper-white-relative display linear: 1.0 = paper white, >1 = HDR headroom.
float3 ToDisplayLinear(float3 pq)
{
    return PQToLinear(pq) * (10000.0 / max(hdrPaperWhite, 1.0));
}

// Preserve RGB ratios for out-of-range UE highlights. In-range colors
// and generic/native HDR paths are untouched.
float3 LimitUePeak(float3 rgb)
{
    if (ueGuard > 0.5) {
        float limit = max(hdrPeakNits, hdrPaperWhite) / max(1.0, hdrPaperWhite);
        float top = max(rgb.r,max(rgb.g,rgb.b));
        rgb *= limit / max(limit,top);
    }
    return rgb;
}

float3 FromDisplayLinear(float3 lin)
{
    return LinearToPQ(max(lin, 0.0) * (max(hdrPaperWhite, 1.0) / 10000.0));
}

// scRGB: 1.0 = 80 nits (DXGI convention), paper-white-relative for grading.
float3 ToDisplayLinearSCRGB(float3 c)
{
    return c * (80.0 / max(hdrPaperWhite, 1.0));
}
float3 FromDisplayLinearSCRGB(float3 c)
{
    return c * (max(hdrPaperWhite, 1.0) / 80.0);
}

float3 SRGBToLinear(float3 c)
{
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(hi, lo, step(c, 0.04045));
}
float3 LinearToSRGB(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(hi, lo, step(c, 0.0031308));
}

float3 ApplyVibrance(float3 c, float amount)
{
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float sat = max(max(c.r, c.g), c.b) - min(min(c.r, c.g), c.b);
    float k = 1.0 + (amount - 1.0) * (1.0 - saturate(sat));
    return lerp(float3(l, l, l), c, k);
}

float3 ApplyL)HLSL") + std::string(R"HLSL(GG(float3 c)
{
    float3 lift = float3(lggLiftR, lggLiftG, lggLiftB);
    float3 gammaRgb = max(float3(lggGammaR, lggGammaG, lggGammaB), 1e-3);
    float3 gain = float3(lggGainR, lggGainG, lggGainB);
    c = c * gain + lift * (1.0 - c);
    return pow(max(c, 0.0), 1.0 / gammaRgb);
}

float3 ApplyLevels(float3 c)
{
    float b = levelBlack;
    float w = max(levelWhite, b + 1e-3);
    c = (c - b) / (w - b);
    return pow(max(c, 0.0), 1.0 / max(levelMid, 1e-3));
}

// Hermite-spline shoulder. This is the normalised form of the rolloff used by
// RenoDX's RenoDRT (MIT, (c) Carlos Lopez); CameraFilters only uses the scalar
// curve, not the surrounding colour pipeline.
float HermiteRolloff(float x, float targetWhite, float maxWhite)
{
    const float lw = max(maxWhite, 1.001);
    const float e1 = saturate(x / lw);
    const float maxLum = saturate(targetWhite / lw);
    const float knee = 1.5 * maxLum - 0.5;
    const float t = saturate((e1 - knee) / max(1.0 - knee, 1e-6));
    const float t2 = t * t;
    const float t3 = t2 * t;
    const float h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
    const float h10 = t3 - 2.0 * t2 + t;
    const float h01 = -2.0 * t3 + 3.0 * t2;
    const float rolled = h00 * knee + h10 * (1.0 - knee) + h01 * maxLum;
    const float e2 = (e1 < knee) ? e1 : rolled;
    return saturate(lw * e2);
}

float3 ToneMapRenoDRT(float3 c)
{
    // 1.5x headroom gives a soft shoulder while leaving midtones close to the
    // source; this is a creative SDR/HDR curve, not the display tone map.
    return float3(HermiteRolloff(c.r, 1.0, 1.5),
                  HermiteRolloff(c.g, 1.0, 1.5),
                  HermiteRolloff(c.b, 1.0, 1.5));
}

float3 ToneMapDICE(float3 c)
{
    // DICE white-point curve with a 2.0 white point.
    const float w2 = 4.0;
    c = max(c, 0.0);
    return saturate(c * (1.0 + c / w2) / (1.0 + c));
}

float3 ToneMapFrostbite(float3 c)
{
    // Frostbite-style exponential range compression, simplified to per-channel.
    const float threshold = 0.30;
    float3 over = max(c - threshold, 0.0);
    float3 rolled = threshold + (1.0 - threshold) * (1.0 - exp(-over / (1.0 - threshold)));
    return (c < threshold) ? c : rolled;
}

// 0 off, 1 ACES, 2 Reinhard, 3 filmic, 4 RenoDRT, 5 DICE, 6 Frostbite,
// 7 Neutral. Strength blends back to the uncurved input.
float3 ApplyToneCurve(float3 c)
{
    // Clamp negative out-of-gamut components before evaluating rational tone
    // curves (Reinhard divides by 0 at c == -1; ACES flips sign for c < 0).
    float3 p = max(c, 0.0);
    float3 t = p;
    if (toneCurve > 6.5)
        t = saturate(p);                              // neutral hard clip
    else if (toneCurve > 5.5)
        t = ToneMapFrostbite(p);
    else if (toneCurve > 4.5)
        t = ToneMapDICE(p);
    else if (toneCurve > 3.5)
        t = ToneMapRenoDRT(p);
    else if (toneCurve > 2.5)
        t = 1.0 - exp(-p);                            // stable filmic shoulder
    else if (toneCurve > 1.5)
        t = p / (1.0 + p);                                        // Reinhard
    else if (toneCurve > 0.5) {
        const float a = 2.51, b = 0.03, cc = 2.43, d = 0.59, e = 0.14;
        t = saturate((p * (a * p + b)) / (p * (cc * p + d) + e)); // ACES fit
    }
    return lerp(c, t, saturate(curveStrength));
}

// --- RenoDX-inspired grading extensions ------------------------------------
// Highlight/shadow controls are luminance-weighted gains, so they behave like
// a gentle zone lift instead of a per-channel offset. Neutral (0) is exact.
float3 ApplyHighlightShadow(float3 c, float hi, float sh)
{
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float shadowMask = 1.0 - smoothstep(0.0, 0.35, l);
    float highlightMask = smoothstep(0.35, 1.0, l);
    float gain = 1.0 + sh * 0.30 * shadowMask + hi * 0.30 * highlightMask;
    return max(c * gain, 0.0);
}

// Rotation around the grey axis (Rodrigues). This keeps neutral greys fixed
// and is easier to keep stable than a full HSV round trip.
float3 ApplyHueShift(float3 c, float amount)
{
    if (abs(amount) < 1e-4)
        return c;
    const float angle = amount * 1.04719755; // +-60 degrees at +-1
    const float ca = cos(angle);
    const float sa = sin(angle);
    const float3 k = float3(0.57735027, 0.57735027, 0.57735027);
    return c * ca + cross(k, c) * sa + k * dot(k, c) * (1.0 - ca);
}

// Contrast around 18% middle grey, expressed as a power law. Kept in linear
// space; the encoded SDR path uses a plain power curve instead.
float3 ApplyMidtoneContrast(float3 c, float amount)
{
    const float mid = 0.18;
    return mid * pow(max(c, 0.0) / mid, amount);
}

// --- RenoDRT full pipeline --------------------------------------------------
// Full parameter set: luminance-domain highlights/shadows/contrast/flare,
// Hermite rolloff toward the peak, then OkLab dechroma/saturation/hue
// correction. Adapted from RenoDX's RenoDRT (MIT, (c) Carlos Lopez); the
// display transform stays in CameraFilters' existing HDR encode path.
float RenoDrtDiv(float x, float y, float fallback)
{
    return abs(y) > 1e-6 ? x / y : fallback;
}

float3 RenoDrtOkLabFromBT709(float3 c)
{
    const float3x3 m1 = {
        0.4122214708, 0.5363325363, 0.0514459929,
        0.2119034982, 0.6806995451, 0.1073969566,
        0.0883024619, 0.2817188376, 0.6299787005,
    };
    const float3x3 m2 = {
        0.2104542553, 0.7936177850, -0.0040720468,
        1.9779984951, -2.4285922050, 0.4505937099,
        0.0259040371, 0.7827717662, -0.8086757660,
    };
    float3 lms = mul(m1, c);
    lms = sign(lms) * pow(abs(lms), 1.0 / 3.0);
    return mul(m2, lms);
}

float3 RenoDrtBT709FromOkLab(float3 lab)
{
    const float3x3 m1 = {
        1.0, 0.3963377774, 0.2158037573,
        1.0, -0.1055613458, -0.0638541728,
        1.0, -0.0894841775, -1.2914855480,
    };
    const float3x3 m2 = {
        4.0767416621, -3.3077115913, 0.2309699292,
        -1.2684380046, 2.6097574011, -0.3413193965,
        -0.0041960863, -0.7034186147, 1.7076147010,
    };
    float3 lms = mul(m1, lab);
    lms = lms * lms * lms;
    return mul(m2, lms);
}

float RenoDrtHighlights(float x, float highlights, float midGray)
{
    if (abs(highlights - 1.0) < 1e-4)
        return x;
    float t = 0.0;
    if (x > midGray)
        t = saturate(log2(x / midGray) / log2(1.0 / midGray));
    t = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    if (highlights > 1.0)
        return lerp(x, midGray * pow(x / midGray, highlights), t);
    float b = midGray * pow(x / midGray, 2.0 - highlights);
    return RenoDrtDiv(x * x, lerp(x, b, t), x);
}

float RenoDrtShadows(float x, float shadows, float midGray)
{
    if (abs(shadows - 1.0) < 1e-4)
        return x;
    float ratio = max(RenoDrtDiv(x, midGray, 0.0), 0.0);
    float baseTerm = x * midGray;
    float baseScale = RenoDrtDiv(baseTerm, ratio, 0.0);
    float shadowFloor = midGray / 16.0;
    float t = 1.0;
    if (x > shadowFloor)
        t = saturate(log2(x / midGray) / log2(shadowFloor / midGray));
    t = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    if (shadows > 1.0) {
        float raised = x * (1.0 + RenoDrtDiv(baseTerm, pow(ratio, shadows), 0.0));
        float reference = x * (1.0 + baseScale);
        return x + (raised - reference) * t;
    }
    float lowered = x * (1.0 - RenoDrtDiv(baseTerm, pow(ratio, 2.0 - shadows), 0.0));
    float reference = x * (1.0 - baseScale);
    return x + (lowered - reference) * t;
}

float RenoDrtContrast(float x, float contrast, float midGray)
{
    return pow(max(x, 0.0) / midGray, contrast) * midGray;
}

// Daniele/Neutwo are ported as selectable RenoDRT tone-map branches. Daniele
// is normalised so its output peak is 1; Neutwo uses the same paper-white-
// relative units and keeps HDR headroom above 1.0.
float RenoDrtDaniele(float x, float peakRel, float midGray, float flare)
{
    const float n_r = 100.0;
    const float n = max(peakRel, 1.0) * 100.0;
    const float g = 1.0;
    const float c = clamp(midGray, 0.02, 0.5);
    const floa)HLSL") + std::string(R"HLSL(t c_d = 10.0;
    const float w_g = 10.013;
    const float t_1 = max(flare, 0.0);
    const float m_0 = n / n_r;
    const float m_1 = 0.5 * (m_0 + sqrt(m_0 * (m_0 + 4.0 * t_1)));
    const float r_hit = 128.0 + 128.0 * (log(m_0) / log(100.0));
    const float u = pow((r_hit / m_1) / ((r_hit / m_1) + 1.0), g);
    const float m = m_1 / u;
    const float w_i = log(n / 100.0) / log(2.0);
    const float c_t = (c_d / n_r) * (1.0 + w_i * w_g);
    const float g_ip = 0.5 * (c_t + sqrt(c_t * (c_t + 4.0 * t_1)));
    const float g_ratio = pow(max(g_ip / m, 1e-6), 1.0 / g);
    const float g_ipp2 = -m * g_ratio / max(g_ratio - 1.0, 1e-6);
    const float w_2 = c / max(g_ipp2, 1e-6);
    const float s_2 = w_2 * m_1;
    const float u_2 = pow((r_hit / m_1) / ((r_hit / m_1) + w_2), g);
    const float m_2 = m_1 / max(u_2, 1e-6);
    const float ts = pow(max(0.0, x) / max(x + s_2, 1e-6), g) * m_2;
    return max((ts * ts) / max(ts + t_1, 1e-6), 0.0);
}

float RenoDrtNeutwo(float x, float peak, float clip)
{
    const float p = max(peak, 1e-3);
    const float c = max(clip, p * 1.001);
    const float cc = c * c;
    const float pp = p * p;
    const float xx = x * x;
    const float numerator = c * p * x;
    const float denominator = sqrt(max(xx * (cc - pp) + cc * pp, 1e-6));
    return numerator / denominator;
}

float RenoDrtToneMapCurve(float x, float method, float peakRel, float midGray, float flare, float white)
{
    if (method > 1.5)
        return RenoDrtNeutwo(x, max(peakRel, 1.0), max(white, max(peakRel, 1.0) * 1.001));
    if (method > 0.5) {
        const float v = RenoDrtDaniele(x, peakRel, midGray, flare);
        const float vp = RenoDrtDaniele(peakRel, peakRel, midGray, flare);
        const float t = saturate(v / max(vp, 1e-4));
        // Daniele normalises its output peak to 1 (paper white). In HDR that
        // would pull the whole paper-white-relative range down by peakRel and
        // darken the scene; scale it back so the peak stays at the display peak.
        return peakRel > 2.0 ? t * peakRel : t;
    }
    // Hermite rolloff. The SDR curve maps a 1.5x-headroom scene into paper
    // white (target 1.0). With a large HDR peak (peak / paper white > 2) the
    // normalised target falls below the knee and the curve returns 0 for every
    // shadow - the black-crush seen with RenoDRT on HDR displays. Keep the SDR
    // mapping unchanged, but for HDR put the target at the display peak and the
    // shoulder at 1.5x that peak. Shadows and midtones then stay identity and
    // only the highlights roll off.
    const float w = max(white, 1.0);
    if (w > 2.0)
        return HermiteRolloff(x, w, w * 1.5);
    return HermiteRolloff(x, 1.0, w);
}

// ICtCp-like perceptual space for the hue-correction branch. Uses the Dolby
// BT.709 -> LMS matrix, PQ-encoded LMS and the standard IPT matrix.
float3 RenoDrtIctcpFromBT709(float3 c)
{
    const float3x3 lmsMat = {
        0.295764088, 0.623072445, 0.0811667516,
        0.156191974, 0.727251648, 0.116557933,
        0.0351022854, 0.156589955, 0.808302998,
    };
    const float3x3 iptMat = {
        0.4, 0.4, 0.2,
        4.455, -4.851, 0.396,
        0.8056, 0.3572, -1.1628,
    };
    float3 lms = max(mul(lmsMat, c), 0.0);
    float3 plms = LinearToPQ(lms / 100.0);
    return mul(iptMat, plms);
}

float3 RenoDrtBT709FromIctcp(float3 ictcp)
{
    const float3x3 iptInv = {
        1.0, 0.09756893, 0.20522643,
        1.0, -0.11387649, 0.13321716,
        1.0, 0.03261511, -0.67688718,
    };
    const float3x3 bt709Mat = {
        6.17353248, -5.32089900, 0.147354885,
        -1.32403194, 2.56026983, -0.236238613,
        -0.0115983877, -0.264921456, 1.27652633,
    };
    float3 plms = mul(iptInv, ictcp);
    float3 lms = PQToLinear(plms) * 100.0;
    return mul(bt709Mat, lms);
}

float3 RenoDrtFull(float3 c, float peakRel, float midGray, float exposureGain,
                   float highlights, float shadows, float contrast, float saturation,
                   float dechroma, float flare, float hueCorrection, float scaling,
                   float whiteClip, float toneMapMethod, float hueMethod)
{
    c = max(c, 0.0);
    midGray = clamp(midGray, 0.02, 0.5);
    float yOriginal = dot(c, float3(0.2126, 0.7152, 0.0722));
    float y = yOriginal * exposureGain;
    y = RenoDrtHighlights(y, highlights, midGray);
    y = RenoDrtShadows(y, shadows, midGray);

    if (abs(contrast - 1.0) > 1e-4 || abs(flare) > 1e-6) {
        float yn = RenoDrtDiv(y, midGray, 0.0);
        float cf = RenoDrtDiv(yn + flare, yn, 1.0);
        cf = lerp(cf, 1.0, saturate(yn));
        y = RenoDrtContrast(y, contrast * cf, midGray);
    }

    float white = whiteClip > 0.01 ? whiteClip : max(peakRel, 1.0);
    float3 output;
    if (scaling > 0.5) {
        output = float3(RenoDrtToneMapCurve(c.r * exposureGain, toneMapMethod, peakRel, midGray, flare, white),
                        RenoDrtToneMapCurve(c.g * exposureGain, toneMapMethod, peakRel, midGray, flare, white),
                        RenoDrtToneMapCurve(c.b * exposureGain, toneMapMethod, peakRel, midGray, flare, white));
    } else {
        float yNew = y > 0.0 ? RenoDrtToneMapCurve(y, toneMapMethod, peakRel, midGray, flare, white) : 0.0;
        float scale = yOriginal > 0.0 ? yNew / yOriginal : (yNew > 0.0 ? 1.0 : 0.0);
        output = c * scale;
    }

    // Neutral chroma controls: skip the OkLab/ICtCp round trip entirely.
    // Hue correction is only meaningful on the per-channel tone-map path
    // (scaling > 0.5). With the default luminance-preserving scaling the output
    // is k * input, so OkLab a/b are exactly parallel to the source and the
    // hue lerp + length restore is the identity for any hueCorrection. Keeping
    // 1.0 "active" there made every default RenoDRT pixel pay three colour-space
    // transforms (nine pow/cube ops) for a no-op: that was the 4.0.0 slowdown.
    const bool hueActive = hueCorrection > 0.001f && scaling > 0.5f;
    const bool chromaActive = dechroma > 0.001f ||
                              abs(saturation - 1.0f) > 0.001f ||
                              hueActive;
    if (chromaActive) {
        const bool useIctcp = hueMethod > 0.5;
        float3 lab = useIctcp ? RenoDrtIctcpFromBT709(output) : RenoDrtOkLabFromBT709(output);
        if (dechroma > 0.001) {
            float t = saturate(pow(RenoDrtDiv(yOriginal, white, 0.0), 1.0 - dechroma));
            lab.yz *= lerp(1.0, 0.0, t);
        }
        lab.yz *= saturation;
        if (hueActive) {
            float3 srcLab = useIctcp ? RenoDrtIctcpFromBT709(c) : RenoDrtOkLabFromBT709(c);
            float pre = length(lab.yz);
            lab.yz = lerp(lab.yz, srcLab.yz, saturate(hueCorrection));
            float post = length(lab.yz);
            lab.yz *= RenoDrtDiv(pre, post, 1.0);
        }
        output = useIctcp ? RenoDrtBT709FromIctcp(lab) : RenoDrtBT709FromOkLab(lab);
    }
    return max(output, 0.0);
}

// --- LUT colour-space bridge ------------------------------------------------
// lutSpace: 0 = container, 1 = sRGB, 2 = display linear.
float3 LutSpaceFromContainer(float3 c)
{
    if (lutSpace > 1.5) {
        if (flags & FLAG_PQ)
            return ToDisplayLinear(c);
        if (flags & FLAG_SCRGB)
            return ToDisplayLinearSCRGB(c);
        if (flags & FLAG_SRGB)
            return SRGBToLinear(c);
        return SRGBToLinear(c); // plain UNORM is treated as sRGB
    }
    if (lutSpace > 0.5) {
        if (flags & FLAG_PQ)
            return LinearToSRGB(ToDisplayLinear(c));
        if (flags & FLAG_SCRGB)
            return LinearToSRGB(ToDisplayLinearSCRGB(c));
        return c; // sRGB (_SRGB) and plain UNORM are already sRGB
    }
    return c;
}

float3 LutSpaceToContainer(float3 c)
{
    if (lutSpace > 1.5) {
        if (flags & FLAG_PQ)
            return FromDisplayLinear(c);
        if (flags & FLAG_SCRGB)
            return FromDisplayLinearSCRGB(c);
        return LinearToSRGB(max(c, 0.0));
    }
    if (lutSpace >)HLSL") + std::string(R"HLSL( 0.5) {
        if (flags & FLAG_PQ)
            return FromDisplayLinear(SRGBToLinear(c));
        if (flags & FLAG_SCRGB)
            return FromDisplayLinearSCRGB(SRGBToLinear(c));
        return c;
    }
    return c;
}

float3 SampleLutTetrahedral(float3 c)
{
    const float n = max(lutSize, 2.0);
    const float o = 1.0 / n;
    float3 coord = clamp(c, 0.0, 1.0) * (n - 1.0);
    float3 i0 = floor(coord);
    float3 f = coord - i0;
    float3 p000 = (i0 + 0.5) * o;
    float3 p100 = (min(i0 + float3(1.0, 0.0, 0.0), n - 1.0) + 0.5) * o;
    float3 p010 = (min(i0 + float3(0.0, 1.0, 0.0), n - 1.0) + 0.5) * o;
    float3 p001 = (min(i0 + float3(0.0, 0.0, 1.0), n - 1.0) + 0.5) * o;
    float3 p110 = (min(i0 + float3(1.0, 1.0, 0.0), n - 1.0) + 0.5) * o;
    float3 p101 = (min(i0 + float3(1.0, 0.0, 1.0), n - 1.0) + 0.5) * o;
    float3 p011 = (min(i0 + float3(0.0, 1.0, 1.0), n - 1.0) + 0.5) * o;
    float3 p111 = (min(i0 + float3(1.0, 1.0, 1.0), n - 1.0) + 0.5) * o;
    float3 c000 = tLut.SampleLevel(sLinear, p000, 0.0).rgb;
    // Sample only the four vertices of the active tetrahedron. The former
    // eight-corner implementation performed four texture reads that were
    // discarded after selecting a tetrahedron.
    if (f.r >= f.g) {
        if (f.g >= f.b) {
            float3 c100 = tLut.SampleLevel(sLinear, p100, 0.0).rgb;
            float3 c110 = tLut.SampleLevel(sLinear, p110, 0.0).rgb;
            float3 c111 = tLut.SampleLevel(sLinear, p111, 0.0).rgb;
            return c000 + f.r * (c100 - c000) + f.g * (c110 - c100) + f.b * (c111 - c110);
        }
        if (f.r >= f.b) {
            float3 c100 = tLut.SampleLevel(sLinear, p100, 0.0).rgb;
            float3 c101 = tLut.SampleLevel(sLinear, p101, 0.0).rgb;
            float3 c111 = tLut.SampleLevel(sLinear, p111, 0.0).rgb;
            return c000 + f.r * (c100 - c000) + f.b * (c101 - c100) + f.g * (c111 - c101);
        }
        float3 c001 = tLut.SampleLevel(sLinear, p001, 0.0).rgb;
        float3 c101 = tLut.SampleLevel(sLinear, p101, 0.0).rgb;
        float3 c111 = tLut.SampleLevel(sLinear, p111, 0.0).rgb;
        return c000 + f.b * (c001 - c000) + f.r * (c101 - c001) + f.g * (c111 - c101);
    }
    if (f.b >= f.g) {
        float3 c001 = tLut.SampleLevel(sLinear, p001, 0.0).rgb;
        float3 c011 = tLut.SampleLevel(sLinear, p011, 0.0).rgb;
        float3 c111 = tLut.SampleLevel(sLinear, p111, 0.0).rgb;
        return c000 + f.b * (c001 - c000) + f.g * (c011 - c001) + f.r * (c111 - c011);
    }
    if (f.b >= f.r) {
        float3 c010 = tLut.SampleLevel(sLinear, p010, 0.0).rgb;
        float3 c011 = tLut.SampleLevel(sLinear, p011, 0.0).rgb;
        float3 c111 = tLut.SampleLevel(sLinear, p111, 0.0).rgb;
        return c000 + f.g * (c010 - c000) + f.b * (c011 - c010) + f.r * (c111 - c011);
    }
    float3 c010 = tLut.SampleLevel(sLinear, p010, 0.0).rgb;
    float3 c110 = tLut.SampleLevel(sLinear, p110, 0.0).rgb;
    float3 c111 = tLut.SampleLevel(sLinear, p111, 0.0).rgb;
    return c000 + f.g * (c010 - c000) + f.r * (c110 - c010) + f.b * (c111 - c110);
}

float3 SampleLut(float3 c)
{
    c = clamp(c, 0.0, 1.0);
    if (flags & FLAG_LUT_TETRA)
        return SampleLutTetrahedral(c);
    float3 uvw = c * ((lutSize - 1.0) / lutSize) + (0.5 / lutSize);
    return tLut.SampleLevel(sLinear, uvw, 0.0).rgb;
}

float3 ApplyLut(float3 c, float hudGrade)
{
    float3 before = c;
    // In scRGB container space the signal is linear nits/80, so values above
    // 1.0 would clip against the [0, 1] LUT. Shape through PQ for sampling,
    // then decode back, so highlight detail survives.
    const bool scrgbContainer = (flags & FLAG_SCRGB) != 0 && lutSpace < 0.5;
    float3 shaped = scrgbContainer ? FromDisplayLinear(ToDisplayLinearSCRGB(c)) : c;
    float3 sampled = SampleLut(LutSpaceFromContainer(shaped));
    // LUT brightness is applied in the LUT's working space before converting
    // back to the container. The default space is display linear, so this is a
    // true exposure scale; the container mode is a legacy approximation.
    sampled *= max(lutBrightness, 0.0);
    sampled = LutSpaceToContainer(sampled);
    if (scrgbContainer)
        sampled = FromDisplayLinearSCRGB(ToDisplayLinear(sampled));
    const float strength = saturate(lutStrength);
    c = lerp(before, sampled, strength);
    return lerp(c, before, saturate(hudGrade));
}

// RenoDX-style film grain: density-weighted, slightly coloured and weaker in
// highlights. amount is the existing GrainAmount slider.
float3 ApplyFilmGrain(float3 c, float2 p, float frameNo, float amount)
{
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float density = saturate(1.0 - l);
    float2 q = p + float2(37.0, 17.0) * fmod(frameNo, 64.0);
    float n0 = frac(52.9829189 * frac(dot(q, float2(0.06711056, 0.00583715))));
    float n1 = frac(52.9829189 * frac(dot(q + float2(19.0, 7.0), float2(0.06711056, 0.00583715))));
    float n2 = frac(52.9829189 * frac(dot(q + float2(41.0, 29.0), float2(0.06711056, 0.00583715))));
    float3 grain = float3(n0, n1, n2) - 0.5;
    float weight = (0.35 + 0.65 * density) * amount;
    return c + grain * weight;
}

// False-colour palette for exposure debugging. t is a 0..1 log-luminance.
float3 FalseColor(float t)
{
    t = saturate(t);
    if (t < 0.20)
        return lerp(float3(0.0, 0.0, 0.15), float3(0.0, 0.0, 1.0), t / 0.20);
    if (t < 0.40)
        return lerp(float3(0.0, 0.0, 1.0), float3(0.0, 1.0, 1.0), (t - 0.20) / 0.20);
    if (t < 0.60)
        return lerp(float3(0.0, 1.0, 1.0), float3(0.0, 1.0, 0.0), (t - 0.40) / 0.20);
    if (t < 0.75)
        return lerp(float3(0.0, 1.0, 0.0), float3(1.0, 1.0, 0.0), (t - 0.60) / 0.15);
    if (t < 0.88)
        return lerp(float3(1.0, 1.0, 0.0), float3(1.0, 0.35, 0.0), (t - 0.75) / 0.13);
    return lerp(float3(1.0, 0.35, 0.0), float3(1.0, 1.0, 1.0), (t - 0.88) / 0.12);
}

// Grading in paper-white-relative linear space (exposure in stops, gains for
// temperature/tint, multiplicative brightness).
float3 ApplyColorGradingLinear(float3 c)
{
    // Gains are precomputed on the CPU (FillCB), so no exp2 per pixel here.
    c *= vignetteColor.a;
    c *= float3(tempGainR, tintGainG, tempGainB);
    c *= (1.0 + brightness);
    c = (c - 0.5) * contrast + 0.5;
    if (flags & FLAG_VIBRANCE)
        c = ApplyVibrance(c, saturation);
    else {
        float l = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = lerp(float3(l, l, l), c, saturation);
    }
    // gamma is a uniform, so this branch is coherent and skips the pow chain
    // for the common gamma = 1 case.
    if (abs(gamma - 1.0) > 1e-4)
        c = pow(max(c, 0.0), 1.0 / max(gamma, 1e-4));
    // Leave out-of-gamut negative components intact so GamutMapLinear can
    // compress them and scRGB wide-gamut colors are not prematurely clipped.
    return c;
}

float3 DecodeToWorkLinear(float3 c)
{
    // This is used for rt1 / bloom, which are always encoded as the native
    // container format. SDR-in-HDR decoding happens only in GradeRaw(), where
    // the final pass reads the original source frame.
    if (flags & FLAG_PQ)
        return ToDisplayLinear(c);
    if (flags & FLAG_SCRGB)
        return ToDisplayLinearSCRGB(c);
    if (flags & FLAG_SRGB)
        return SRGBToLinear(c);
    return c;
}

// Soft-shoulder tone mapping: identity below `knee`, exponential roll-off
// above it, asymptotic to the display peak.
float3 ToneMapDisplayLinearNoBlack(float3 L, float knee)
{
    float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
    peakRel = max(peakRel, 1.0);
    float3 over = max(L - knee, 0.0);
    float range = max(peakRel - knee, 1e-3);
    float3 soft = knee + range * (1.0 - exp(-over / range));
    return L + (soft - L) * step(1e-6, over);
}

float3 LiftHdrBlack(float3 L)
{
    // Lift dark values toward paper white while leaving highlights alone.
    // The old subtract/divide implementation crushed the blacks despite the
    // control being labelled as)HLSL") + std::string(R"HLSL( a lift.
    float black = saturate(hdrBlack);
    return L + black * (1.0 - saturate(L));
}

float3 ToneMapDisplayLinear(float3 L, float knee)
{
    return ToneMapDisplayLinearNoBlack(LiftHdrBlack(L), knee);
}

float3 ApplyColorGrading(float3 c)
{
    c *= vignetteColor.a;
    c.r += temperature * 0.08;
    c.b -= temperature * 0.08;
    c.g += tint * 0.08;
    c += brightness;
    c = (c - 0.5) * contrast + 0.5;
    if (flags & FLAG_VIBRANCE)
        c = ApplyVibrance(c, saturation);
    else {
        float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = lerp(float3(luma, luma, luma), c, saturation);
    }
    if (abs(gamma - 1.0) > 1e-4)
        c = pow(max(c, 0.0), 1.0 / max(gamma, 1e-4));
    return c;
}

// Edge-preserving average: only neighbours within debandThreshold of the
// centre are averaged, so real edges survive. A 4-tap cross is enough for
// gradient banding and halves the sample count.
float3 ApplyDeband(float2 uv, float3 c)
{
    float2 o = texelSize * max(debandRadius, 1.0);
    float3 s0 = tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb;
    float3 s1 = tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb;
    float3 s2 = tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb;
    float3 s3 = tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb;
    float3 sum = 0.0;
    float wsum = 0.0;
    float3 d3 = float3(0.3333333, 0.3333333, 0.3333333);
    float w0 = dot(abs(s0 - c), d3) < debandThreshold ? 1.0 : 0.0;
    float w1 = dot(abs(s1 - c), d3) < debandThreshold ? 1.0 : 0.0;
    float w2 = dot(abs(s2 - c), d3) < debandThreshold ? 1.0 : 0.0;
    float w3 = dot(abs(s3 - c), d3) < debandThreshold ? 1.0 : 0.0;
    sum = s0 * w0 + s1 * w1 + s2 * w2 + s3 * w3;
    wsum = w0 + w1 + w2 + w3;
    return wsum > 0.0 ? lerp(c, sum / wsum, 0.5) : c;
}

float3 ApplySharpen(float2 uv, float3 c)
{
    float2 o = texelSize * max(sharpenRadius, 0.5);
    float3 blur = (tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb +
                   tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb +
                   tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb +
                   tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb) * 0.25;
    return c + (c - blur) * sharpenAmount;
}

// Simplified contrast-adaptive sharpening (cross, 5 taps), HDR-headroom safe.
// Independent CameraFilters implementation inspired by AMD FidelityFX CAS
// (MIT); no FidelityFX source code is included.
float3 ApplyCAS(float2 uv, float3 c)
{
    float2 o = texelSize * max(sharpenRadius, 0.5);
    float3 n = tColor.SampleLevel(sLinear, uv + float2(0.0, -1.0) * o, 0.0).rgb;
    float3 s = tColor.SampleLevel(sLinear, uv + float2(0.0, 1.0) * o, 0.0).rgb;
    float3 w = tColor.SampleLevel(sLinear, uv + float2(-1.0, 0.0) * o, 0.0).rgb;
    float3 e = tColor.SampleLevel(sLinear, uv + float2(1.0, 0.0) * o, 0.0).rgb;
    float3 avg = (n + s + w + e) * 0.25;
    float3 mn = min(min(n, s), min(w, e));
    float3 mx = max(max(n, s), max(w, e));
    float scale = (flags & FLAG_SCRGB) ? max(max(max(mx.r, mx.g), mx.b), 1.0) : 1.0;
    float3 mnN = mn / scale;
    float3 mxN = mx / scale;
    float3 amp = saturate(min(mnN, 1.0 - mxN) / max(mxN, 1e-4));
    float3 peak = -0.15 * amp + 0.42;
    float3 outC = c + (c - avg) * peak * sharpenAmount;
    return (flags & FLAG_HDR) ? max(outC, 0.0) : saturate(outC);
}

// Local contrast from 4 neighbour taps.
float3 ApplyClarity(float2 uv, float3 c)
{
    float2 o = texelSize * max(clarityRadius, 1.0);
    float3 avg = (tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb +
                  tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb +
                  tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb +
                  tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb) * 0.25;
    float lc = dot(c, float3(0.2126, 0.7152, 0.0722));
    float la = dot(avg, float3(0.2126, 0.7152, 0.0722));
    return c + (lc - la) * clarityStrength * 2.0;
}

float3 FinishOutput(float3 c)
{
    if (flags & FLAG_HDR)
        c = max(c, 0.0);
    else
        c = saturate(c);
    return c;
}

// --- Gamut mapping ---------------------------------------------------------
// BT.709/sRGB primaries -> BT.2020 primaries in linear light. Every row sums
// to 1, so neutral greys stay neutral. Prevents SDR content from looking
// oversaturated when it is re-encoded into an HDR10 (BT.2020) container.
float3 BT709ToBT2020(float3 c)
{
    return float3(dot(c, float3(0.6274, 0.3293, 0.0433)),
                  dot(c, float3(0.0691, 0.9195, 0.0114)),
                  dot(c, float3(0.0164, 0.0880, 0.8956)));
}

float3 BT2020ToBT709(float3 c)
{
    return float3(dot(c, float3(1.66051121, -0.58771059, -0.07280062)),
                  dot(c, float3(-0.12456141, 1.13296051, -0.00839911)),
                  dot(c, float3(-0.01816769, -0.10056060, 1.11872828)));
}

// Hue- and luminance-preserving out-of-gamut compression. Negative channels
// (the usual result of saturation/contrast) are pulled toward the pixel's
// luminance until they reach zero, so per-channel clipping no longer shifts the
// hue. amt = 0 leaves the colour untouched.
float3 GamutMapLinear(float3 c, float amt)
{
    amt = saturate(amt);
    if (amt <= 0.001)
        return c;
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float mn = min(min(c.r, c.g), c.b);
    if (mn >= 0.0)
        return c;
    float t = saturate(l / max(l - mn, 1e-6));
    float3 mapped = lerp(float3(l, l, l), c, t);
    return lerp(c, mapped, amt);
}

// --- UI/HUD protection mask ------------------------------------------------
float SampleLuma(float2 uv)
{
    return dot(tColor.SampleLevel(sLinear, uv, 0.0).rgb, float3(0.2126, 0.7152, 0.0722));
}

// Screen-space, temporal-free estimate of "this pixel is HUD/UI". Two cues:
//  * short high-contrast detail surrounded by a flatter ring (text, numbers,
//    small icons),
//  * an optional soft screen-edge band (health bars, minimap, corner HUD).
// The outer ring rejects long edges (horizon, in-world lines), and the widened
// inner taps give the mask a soft 4-6 px feather instead of a hard cut.
float HudDetail(float2 uv)
{
    // Half-rate mode evaluates the same pattern on a 2x texel grid, which
    // smooths single-pixel UI noise and makes the mask behave like a half-res
    // buffer without a separate target.
    float2 t = texelSize * (((flags & FLAG_HUD_HALF) != 0) ? 2.0 : 1.0);
    float c0 = SampleLuma(uv);
    float mn = c0, mx = c0;
    float v;
    if (flags & FLAG_HUD_HALF) {
        // Half-rate: four inner taps on the 2x grid (9 taps total, down from 13).
        v = SampleLuma(uv + float2( 2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2(-2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0,  2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0, -2.0) * t); mn = min(mn, v); mx = max(mx, v);
    } else {
        // Full-rate: inner detail along the axes at 2 px and 5 px.
        v = SampleLuma(uv + float2( 2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2(-2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0,  2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0, -2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 5.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2(-5.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0,  5.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0, -5.0) * t); mn = min(mn, v); mx = max(mx, v);
    }

    float range = mx - mn;
    // The range factor is exactly zero at or below 0.05, so flat pixels can
    // skip the outer ring entirely. This is exact (not an approximati)HLSL") + std::string(R"HLSL(on): most
    // of a frame is smooth scene detail, not text.
    if (range <= 0.05)
        return 0.0;

    // Outer ring at 12 px (axes only): a flat ring means a short glyph, a
    // high-contrast ring means a long edge, which the edge band handles instead.
    float o0 = SampleLuma(uv + float2( 12.0,  0.0) * t);
    float o1 = SampleLuma(uv + float2(-12.0,  0.0) * t);
    float o2 = SampleLuma(uv + float2( 0.0,  12.0) * t);
    float o3 = SampleLuma(uv + float2( 0.0, -12.0) * t);
    float outerAvg = (o0 + o1 + o2 + o3) * 0.25;
    float outerMax = max(max(o0, o1), max(o2, o3));
    float outerMin = min(min(o0, o1), min(o2, o3));
    float outerRange = outerMax - outerMin;

    // Wider smoothsteps keep partial values on the feather instead of snapping.
    return smoothstep(0.03, 0.22, abs(c0 - outerAvg)) *
           smoothstep(0.05, 0.30, range) *
           (1.0 - smoothstep(0.12, 0.45, outerRange));
}

// Soft screen-edge band (health bars, minimap, corner HUD). The ramp runs over
// the whole margin so it fades into the picture instead of ending in a line.
float HudEdgeBand(float2 uv)
{
    if ((flags & FLAG_HUD_PROTECT) == 0 || hudMargin <= 0.001)
        return 0.0;
    float2 e = abs(uv - 0.5);
    return smoothstep(0.5 - hudMargin, 0.5, max(e.x, e.y));
}

// Text/icons only, for the colour grade and LUT: a wide edge band here would
// leave an ungraded frame, which is visible with a strong grade.
float HudGradeLevel(float thin)
{
    return saturate(thin * saturate(hudProtect));
}

// Text/icons + edge band, for sharpen, clarity, bloom, grain, vignette and DoF.
float HudSpatialLevel(float thin, float2 uv)
{
    return saturate(max(thin, HudEdgeBand(uv)) * saturate(hudProtect));
}
)HLSL")); const char* kPsHeader = s_psHeader.c_str();

// Final grade pass (full res) -----------------------------------------------
static const std::string s_finalBody = (std::string(R"HLSL(
// Grade one raw (output-encoded) colour. The centre pixel and the DoF blur
// use the same function, so both take exactly the same colour path.
float3 GradeWork(float3 raw, float hud)
{
    const bool pq = (flags & FLAG_PQ) != 0;
    const bool srgb = (flags & FLAG_SRGB) != 0;
    const bool scrgb = (flags & FLAG_SCRGB) != 0;
    const bool sdrInHdr = (flags & FLAG_SDR_IN_HDR) != 0;
    const bool linearSpace = pq || srgb || scrgb;

    float3 c = raw;
    if (sdrInHdr) {
        // SDR content is BT.709. The HDR10 container is BT.2020, so convert the
        // primaries there; scRGB already uses BT.709 primaries.
        c = SRGBToLinear(raw);
        if (flags & FLAG_PQ)
            c = BT709ToBT2020(c);
    } else if (pq)
        c = ToDisplayLinear(raw);
    else if (srgb)
        c = SRGBToLinear(raw);
    else if (scrgb)
        c = ToDisplayLinearSCRGB(raw);

    // Ungraded reference for HUD/UI pixels (still in the correct primaries).
    float3 base = c;

    if (flags & FLAG_BAKED_GRADE) {
        // Static grading was baked into a 3D LUT on the CPU (work-linear
        // domain, clamped to [0,1]). Tone curves, HDR boost, gamut mapping and
        // the HUD protection blend still run below.
        c = SampleLut(clamp(c, 0.0, 1.0));
    } else {
        if (flags & FLAG_LGG)
            c = ApplyLGG(c);
        if (flags & FLAG_LEVELS)
            c = ApplyLevels(c);

        // Skip the whole grading chain when every control is neutral. This is
        // the common case for a pure HDR/AutoHDR or sharpen preset, and the
        // uniforms are coherent so the branch costs nothing at runtime.
        const bool gradeActive = abs(vignetteColor.a - 1.0) > 1e-4 ||
                                 abs(tempGainR - 1.0) > 1e-4 || abs(tintGainG - 1.0) > 1e-4 ||
                                 abs(tempGainB - 1.0) > 1e-4 || abs(brightness) > 1e-4 ||
                                 abs(contrast - 1.0) > 1e-4 || abs(saturation - 1.0) > 1e-4 ||
                                 abs(gamma - 1.0) > 1e-4;
        if (gradeActive)
            c = linearSpace ? ApplyColorGradingLinear(c) : ApplyColorGrading(c);
        if (flags & FLAG_GRADE_EXT)
        {
            if (linearSpace)
                c = ApplyMidtoneContrast(c, midtoneContrast);
            else if (abs(midtoneContrast - 1.0) > 1e-3)
                c = pow(max(c, 0.0), midtoneContrast);
            // RenoDRT applies its own highlight/shadow stage; the simple zone
            // controls would otherwise double-apply them.
            if (toneCurve < 7.5)
                c = ApplyHighlightShadow(c, highlights, shadows);
            c = ApplyHueShift(c, hueShift);
        }
    }
    // SDR -> HDR inverse tone map. Keep shadows/midtones close to the source,
    // expand the upper range toward the display peak. This is what makes an SDR
    // game look like HDR instead of a flat PQ container. The paper-white/peak/
    // HDR-boost model is inspired by the MIT-licensed RenoFX HDR Toolkit;
    // this curve is an original CameraFilters implementation.
    const float hdrPeakRel = (flags & FLAG_HDR)
                                 ? max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0)
                                 : 1.0;
    if (sdrInHdr && (flags & FLAG_HDR) && hdrBoost > 1.001) {
        const float3 t = saturate(c);
        c *= 1.0 + (hdrBoost - 1.0) * t * t;
        c = min(c, hdrPeakRel);
    }
    if (toneCurve > 7.5) {
        const float peakRel = (flags & FLAG_HDR)
                                  ? max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0)
                                  : 2.0;
        // Plain UNORM SDR carries encoded values; decode around the RenoDRT
        // stage so its luminance math is linear, then re-encode.
        if (!linearSpace)
            c = SRGBToLinear(c);
        // OkLab in RenoDX is defined for BT.709 primaries. HDR10/SDR-in-HDR
        // work in BT.2020, so convert around the RenoDRT stage.
        const bool bt2020 = (flags & FLAG_PQ) != 0;
        const float renoAmount = saturate(curveStrength);
        if (renoAmount > 0.001f) {
            const float3 beforeReno = c;
            if (bt2020)
                c = BT2020ToBT709(c);
            c = RenoDrtFull(c, peakRel, renoDrtMidGray, 1.0,
                            1.0 + highlights, 1.0 + shadows, 1.0, 1.0,
                            renoDrtDechroma, renoDrtFlare, renoDrtHueCorrection,
                            renoDrtScaling, renoDrtWhiteClip, renoDrtToneMap, renoDrtHueMethod);
            if (renoAmount < 0.999f)
                c = lerp(beforeReno, c, renoAmount);
            if (bt2020)
                c = BT709ToBT2020(c);
        }
        if (!linearSpace)
            c = LinearToSRGB(max(c, 0.0));
    }
    if (linearSpace) {
        c = GamutMapLinear(c, gamutMap);
        if (gamutExpand > 0.001)
            c = ExpandGamutLinear(c, gamutExpand);
    }
    if (toneCurve > 0.5 && toneCurve < 7.5)
        c = ApplyToneCurve(c);

    // Keep HUD/UI out of the grade (and out of the gamut compression).
    c = lerp(c, base, saturate(hud));
    return c; // linear for HDR/sRGB, encoded for plain UNORM SDR
}

float3 DecodeAutoHdrInput(float3 raw)
{
    // AutoHDR estimates SDR source luminance before the HDR expansion. Native
    // PQ/scRGB inputs already carry linearizable HDR values.
    float3 c;
    if (flags & FLAG_SDR_IN_HDR)
    {
        c = SRGBToLinear(raw);
        if (flags & FLAG_PQ)
            c = BT709ToBT2020(c);
        if ((flags & FLAG_HDR) && hdrBoost > 1.001)
        {
            const float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
            const float3 t = saturate(c);
            c *= 1.0 + (hdrBoost - 1.0) * t * t;
            c = min(c, peakRel);
        }
        return c;
    }
    c = DecodeToWorkLinear(raw);
    return c;
}

// Encode a work colour back into the container (two-pass final -> rt1).
float3 EncodeWork(float3 c)
{
    if (flags & FLAG_SDR_IN_HDR)
        return (flags & FLAG_PQ) ? FromDisplayLinear(c) : FromDisplayLinearSCRGB(c);
    if (flags & FLAG_PQ)
        return FromDisplayLinear(c);
    if (flags & FLAG_SRGB)
        return LinearToSRGB(max(c, 0.0));
    if (flags & FLAG_SCRGB)
        return FromDisplayLinearSCRGB(c);
    return c;
}

float3 GradeRaw(float3 raw, float hud)
{
    return EncodeWork(GradeWork(raw, hud));
}

// Screen-space DoF: average the 24 raw taps first and run the colour pipeline
// once. Uses true golden-angle spiral and aspect-corrected circular bokeh.
float3 ApplyDoF(float2 uv, float3 rawCenter, float hudGrade, float hudSpatial)
{
    float aspect = texelSize.y > 0.0 ? (texelSize.y / max(texelSize.x, 1e-6)) : 1.0;
    float2 delta = uv - float2(dofFocusX, dofFocusY);
    delta.x *= aspect;
    float d = length(delta);
    float f = smoothstep(dofFocusRadius, dofFocusRadius * 2.0, d) * dofStrength;
    if (f <= 0.001)
        return GradeWork(rawCenter, hudGrade);

    float3 acc = rawCenter;
    float r = f * dofBlurScale * 0.012;
    [unroll]
    for (int i = 0; i < 6; ++i)
    {
        float a = float(i) * 2.39996323; // golden angle (~137.5 deg)
        float w = 1.0 + 0.5 * float(i & 1);
        float2 off = float2(cos(a) / aspect, sin(a)) * r * w;
        acc += tColor.SampleLevel(sLinear, uv + off, 0.0).rgb;
        acc += tColor.SampleLevel(sLinear, uv - off * 0.7, 0.0).rgb;
    }
    // HUD/UI stays sharp: blend back to the centre sample before grading.
    float3 avg = lerp(acc / 13.0, rawCenter, saturate(hudSpatial));
    return GradeWork(avg, hudGrade);
}

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // In the two-pass path, geometry/chroma/depth/glow/dither effects belong
    // to the final composite only. The first pass builds the graded source for
    // bloom and must not apply any screen-space effect that the composite will
    // repeat.
    const bool merged = (flags & FLAG_MERGED) != 0;
    if (merge)HLSL") + std::string(R"HLSL(d)
        uv = LensDistortUV(uv);
    float3 raw = tColor.SampleLevel(sLinear, uv, 0.0).rgb;
    if (merged)
        raw = ApplyChroma(uv, raw);
    // With only AutoHDR active, its legacy composite uses the inexpensive
    // screen-edge guard rather than the 9-tap text mask. Preserve that behavior
    // and avoid computing a mask that cannot affect any other active effect.
    // FillCB also sets FLAG_HUD_EDGE_ONLY when the GPU budget step asks for
    // the cheap edge band, or AutoHDR is the sole mask consumer.
    const bool edgeOnlyHud = (flags & FLAG_HUD_EDGE_ONLY) != 0 && (flags & FLAG_HUD_DEBUG) == 0;
    bool hasDetail = !edgeOnlyHud && (flags & FLAG_HUD_PROTECT) != 0;
    float thin = hasDetail ? HudDetail(uv) : 0.0;
    float hudSpatial = HudSpatialLevel(thin, uv);
    float hudGrade = (flags & FLAG_HUD_GRADE_EDGES) ? hudSpatial : HudGradeLevel(thin);

    // Debug views. HUD mask: red = text/icon, green = spatial, blue = edge.
    if (flags & FLAG_HUD_DEBUG)
    {
        if (debugView > 2.5)
            return float4(FinishOutput(EncodeWork(DepthDebugColor(uv))), 1.0);
        if (debugView > 1.5)
        {
            // False colour: log luminance over roughly -8..+4 stops.
            float3 lin = raw;
            if (flags & FLAG_PQ)
                lin = ToDisplayLinear(raw);
            else if (flags & FLAG_SCRGB)
                lin = ToDisplayLinearSCRGB(raw);
            else if (flags & FLAG_SRGB)
                lin = SRGBToLinear(raw);
            float l = max(dot(lin, float3(0.2126, 0.7152, 0.0722)), 0.0);
            float t = saturate((log2(l + 1e-5) + 8.0) / 12.0);
            return float4(FinishOutput(EncodeWork(FalseColor(t))), 1.0);
        }
        float edge = HudEdgeBand(uv);
        float spatial = saturate(max(thin, edge));
        float3 dbg = float3(thin, spatial, edge);
        return float4(FinishOutput(EncodeWork(dbg)), 1.0);
    }

    if (flags & FLAG_DEBAND)
        raw = ApplyDeband(uv, raw);

    if (merged)
        raw = ApplyDepthDoF(uv, raw, hudSpatial);

    // Single-pass display path: sharpen/clarity run on the raw frame (the
    // composite is skipped), then grade + tone map + encode below.
    if (flags & FLAG_MERGED)
    {
        float3 rawOrig = raw;
        if (flags & FLAG_CAS)
            raw = ApplyCAS(uv, raw);
        else if (flags & FLAG_SHARPEN)
            raw = ApplySharpen(uv, raw);
        if (flags & FLAG_CLARITY)
            raw = ApplyClarity(uv, raw);
        raw = lerp(rawOrig, raw, 1.0 - hudSpatial);
    }

    float3 work = (flags & FLAG_DOF) ? ApplyDoF(uv, raw, hudGrade, hudSpatial) : GradeWork(raw, hudGrade);
    if (ueGuard > 0.5) {
        bool coverage = ueGuard >= 9.0;
        float spaceId = coverage ? ueGuard-8 : ueGuard;
        work = all(isfinite(work)) ? clamp(work, -0.5, 125.0) : 0.0;
        // RenoDX color/rgb.hlsl, linear BT.709 input (see THIRD_PARTY/RenoDX).
        if (spaceId == 2.0 && !(flags & FLAG_PQ)) work = mul(float3x3(
    0.956910431f, -0.0613676644f, -0.00503798108f,
    0.00317927985f, 1.00466823f, 0.000124804413f,
    0.00494503090f, 0.0247498396f, 1.17469859f), work);
        if (spaceId == 3.0 && !(flags & FLAG_PQ)) work = mul(float3x3(
    0.939542055f, 0.0501813553f, 0.0102765792f,
    0.0177722238f, 0.965792834f, 0.0164349135f,
    -0.00162159989f, -0.00436974968f, 1.00599133f), work);
        if (spaceId == 4.0 && !(flags & FLAG_PQ)) work = mul(float3x3(
    0.886132895f, -0.144765302f, -0.000316959019f,
    0.0408876389f, 0.971982538f, 0.00582195585f,
    0.00312487990f, 0.0414751693f, 1.56167137f), work);
        if (ueChromaLut[3].w != 1.0) {
            float y = max(dot(work, (flags & FLAG_PQ) ? float3(.2627,.6780,.0593) : float3(.2126,.7152,.0722)),0);
            float x = 15 * saturate(y / max(1.0, hdrPeakNits / max(hdrPaperWhite,1.0)));
            uint lo = min((uint)x,14u), hi = lo + 1;
            float gain = lerp(ueChromaLut[lo >> 2][lo & 3], ueChromaLut[hi >> 2][hi & 3], x-lo);
            work = max(0.0, lerp(y.xxx, work, gain));
        }
        if (ueHudDelta != 0 || ueTextDelta != 0) {
            float subtitleY = uv.y - glowPad0;
            float sub = smoothstep(0.57,0.69,subtitleY) * (1-smoothstep(0.36,0.46,abs(uv.x-0.5)));
            if(coverage){
                float2 mask=1-saturate(tBloom.SampleLevel(sLinear,uv,0).rg);
                float opacity=mask.r+mask.g-mask.r*mask.g;
                float subtitle=mask.g*sub;
                work *= 1 + (opacity-subtitle)*ueHudDelta + subtitle*ueTextDelta;
            } else {
                // Brightness controls must also work with HUD protection off.
                float detail = hasDetail ? thin : HudDetail(uv);
                float peak = max(work.r,max(work.g,work.b));
                float chroma = (peak-min(work.r,min(work.g,work.b)))/max(peak,0.001);
                sub *= (1-smoothstep(0.10,0.30,chroma)) * (1-smoothstep(0.90,0.98,subtitleY));
                work *= 1 + saturate(detail) * lerp(ueHudDelta,ueTextDelta,sub);
            }
        }
    }
    if (merged)
        work = ApplyDepthWork(uv, work, hudSpatial);

    float3 c;
    if (flags & FLAG_MERGED)
    {
        c = work;
        if (flags & FLAG_HDR)
        {
            float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
            peakRel = max(peakRel, 1.0);
            float knee = peakRel * 0.85;
            if (flags & FLAG_AUTOHDR)
            {
                // Fuse AutoHDR into the final pass. The previous D3D12 path
                // graded the whole frame to FP16, then ran another full-screen
                // composite solely to calculate this local gain and encode PQ.
                // Sampling four source neighbours here avoids those extra
                // full-frame writes/reads and the second draw.
                // A 4 px cross made the gain change with every small detail,
                // which pumps the image as the camera moves. Use a wide,
                // screen-relative cross so AutoHDR adapts slowly instead.
                float2 o = texelSize * float2(64.0, 36.0);
                const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
                float sum = dot(DecodeAutoHdrInput(raw), lumaW);
                sum += dot(DecodeAutoHdrInput(tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb), lumaW);
                sum += dot(DecodeAutoHdrInput(tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb), lumaW);
                sum += dot(DecodeAutoHdrInput(tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb), lumaW);
                sum += dot(DecodeAutoHdrInput(tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb), lumaW);
                float avg = sum / 5.0;
                float strength = saturate(autoHdrStrength);
                float target = clamp(autoHdrTarget, 0.10, 0.30);
                float gain = clamp(target / max(avg, 1e-4), 1.0, 1.35);
                float luma = dot(c, lumaW);
                float highlightGuard = 1.0 - smoothstep(0.6, 1.2, luma) * 0.5;
                float blackGuard = smoothstep(0.0, 0.01, avg);
                gain = 1.0 + (gain - 1.0) * highlightGuard * blackGuard;
                c *= lerp(1.0, gain, strength * (1.0 - hudSpatial));
                knee = lerp(knee, peakRel * 0.75, strength * 0.25);
            }
            if ((flags & FLAG_RENODRT) == 0)
            {
                // Native HDR: a higher paper white brightens the image. SDR-in-HDR
                // already maps SDR white to paper white in FromDisplayLinear, so it
                // needs no extra compensation.
                if ((flags & FLAG_SDR_IN_HDR) == 0)
                    c *= pow(max(hdrPaperWhite, 1.0) / 203.0, 0.5);
                c = ToneMapDisplayLinear(c, knee);
            }
            c = (flags & FLAG_PQ) ? FromDisplayLinear(LimitUePeak(c)) : FromDisplayLinearSCRGB(c);
        }
        else if (flags & FLAG_SRGB)
        {
            c = LinearToSRG)HLSL") + std::string(R"HLSL(B(max(c, 0.0));
        }
    }
    else
    {
        c = EncodeWork(work);
    }

    if (merged) {
        c = ApplyHdrSun(uv, c, hudSpatial);
        c = ApplyAnamorphic(uv, c, hudSpatial);
        c = ApplyHalation(uv, c, hudSpatial);
    }

    if (flags & FLAG_LUT)
        c = ApplyLut(c, hudGrade);

    if (flags & FLAG_VIGNETTE)
    {
        float d = distance(uv, float2(0.5, 0.5));
        float f = smoothstep(vignetteRadius * 0.25, vignetteRadius, d) * vignetteStrength;
        f *= (1.0 - hudSpatial);
        c = lerp(c, vignetteColor.rgb, saturate(f));
    }

    // Grain lives here now, so the composite pass does not need the expensive
    // HUD mask (it only uses the cheap edge band there).
    if (flags & FLAG_GRAIN)
    {
        float2 p = pos.xy + float2(5.588238, 5.588238) * fmod(frame, 64.0);
        if (flags & FLAG_GRAIN_FILM)
            c = ApplyFilmGrain(c, p, frame, grainAmount * (1.0 - hudSpatial));
        else
        {
            float n = frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
            c += (n - 0.5) * grainAmount * (1.0 - hudSpatial);
        }
    }

    float3 output = FinishOutput(c);
    if (merged)
        output = ApplyDither(output, pos.xy, frame);
    float alpha = 1.0;
    if (flags & FLAG_AUTOHDR_LUMA_ALPHA)
    {
        const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
        alpha = dot(DecodeToWorkLinear(output), lumaW);
    }
    return float4(output, alpha);
}
)HLSL"));
static const std::string s_psFinal = std::string(kPsHeader) + s_finalBody;
const char* kPsFinal = s_psFinal.c_str();

// Specialized single-pass variants. The flag mask is folded to a constant so
// the HLSL compiler removes every feature that the variant never uses; the
// full variant keeps the runtime flag word unchanged.
static std::string MakeFinalVariant(const std::string& body, unsigned mask)
{
    char prefix[64];
    std::snprintf(prefix, sizeof(prefix), "#define CFX_FLAG_MASK 0x%08Xu\n", mask);
    return std::string(prefix) + kPsHeader + body;
}
static const std::string s_psFinalColor = MakeFinalVariant(s_finalBody, static_cast<unsigned>(kShaderVariantMaskColor));
static const std::string s_psFinalColorLut = MakeFinalVariant(s_finalBody, static_cast<unsigned>(kShaderVariantMaskColorLut));
static const std::string s_psFinalDetail = MakeFinalVariant(s_finalBody, static_cast<unsigned>(kShaderVariantMaskDetail));
static const std::string s_psFinalHdr = MakeFinalVariant(s_finalBody, static_cast<unsigned>(kShaderVariantMaskHdr));
const char* kPsFinalColor = s_psFinalColor.c_str();
const char* kPsFinalColorLut = s_psFinalColorLut.c_str();
const char* kPsFinalDetail = s_psFinalDetail.c_str();
const char* kPsFinalHdr = s_psFinalHdr.c_str();

const char* FinalShaderSource(ShaderVariant variant)
{
    switch (variant) {
    case ShaderVariant::Color:
        return kPsFinalColor;
    case ShaderVariant::ColorLut:
        return kPsFinalColorLut;
    case ShaderVariant::Detail:
        return kPsFinalDetail;
    case ShaderVariant::Hdr:
        return kPsFinalHdr;
    default:
        return kPsFinal;
    }
}

// GPU luminance reduction (64x64 R32F): converts one grid sample per output
// texel to paper-white-relative linear luminance. The histogram readback then
// moves 16 KiB instead of a full 4K frame (31-63 MiB). The grid matches the
// old CPU sampler exactly (integer source pixels at floor(i * size / 64)).
static const std::string s_psLuma = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    const float srcW = texelSize.x > 0.0 ? 1.0 / texelSize.x : 1.0;
    const float srcH = texelSize.y > 0.0 ? 1.0 / texelSize.y : 1.0;
    const float gx = floor(pos.x);
    const float gy = floor(pos.y);
    const float px = min(srcW - 1.0, floor(gx * srcW / 64.0));
    const float py = min(srcH - 1.0, floor(gy * srcH / 64.0));
    const float2 suv = (float2(px, py) + 0.5) * texelSize;
    float3 c = tColor.SampleLevel(sLinear, suv, 0.0).rgb;
    float3 lin;
    if (flags & FLAG_PQ)
        lin = PQToLinear(max(c, 0.0)) * (10000.0 / max(hdrPaperWhite, 1.0));
    else if (flags & FLAG_SCRGB)
        lin = max(c, 0.0) * (80.0 / max(hdrPaperWhite, 1.0));
    else if (flags & FLAG_SRGB)
        lin = SRGBToLinear(c);
    else
        lin = max(c, 0.0);
    const float l = max(dot(lin, float3(0.2126, 0.7152, 0.0722)), 0.0);
    return float4(l, 0.0, 0.0, 1.0);
}
)HLSL";
const char* kPsLuma = s_psLuma.c_str();

// Bloom brightpass (writes half-res RT) --------------------------------------
static const std::string s_psBright = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    const bool pq = (flags & FLAG_PQ) != 0;
    const bool srgb = (flags & FLAG_SRGB) != 0;
    const bool scrgb = (flags & FLAG_SCRGB) != 0;
    // rt1 is already graded (and output-encoded by the final pass). Decode it to
    // paper-white linear, threshold, and re-encode. Grading it a second time
    // here used to double-apply exposure/saturation to the bloom source.
    float3 c = DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv, 0.0).rgb);

    float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    float w = saturate((luma - bloomThreshold) / max(bloomThreshold, 1e-4));
    c *= w;
    if (pq)
        c = FromDisplayLinear(c);
    else if (srgb)
        c = LinearToSRGB(max(c, 0.0));
    else if (scrgb)
        c = FromDisplayLinearSCRGB(c);
    return float4(FinishOutput(c), 1.0);
}
)HLSL";
const char* kPsBright = s_psBright.c_str();

// Separable gaussian blur (half-res, 9 taps) ----------------------------------
static const std::string s_psBlurH = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // Bilinear-pair the adjacent Gaussian weights. The two samples per side
    // reconstruct the same 9-tap kernel as four taps per side, saving 4 reads
    // on each blur axis at the default radius.
    const float w0 = 0.227027;
    const float w1 = 0.3162162;
    const float o1 = 1.3846154;
    const float w2 = 0.070270;
    const float o2 = 3.2307692;
    float3 c = tColor.SampleLevel(sLinear, uv, 0.0).rgb * w0;
    float2 off1 = float2(texelSize.x * o1 * bloomRadius, 0.0);
    float2 off2 = float2(texelSize.x * o2 * bloomRadius, 0.0);
    c += tColor.SampleLevel(sLinear, uv + off1, 0.0).rgb * w1;
    c += tColor.SampleLevel(sLinear, uv - off1, 0.0).rgb * w1;
    c += tColor.SampleLevel(sLinear, uv + off2, 0.0).rgb * w2;
    c += tColor.SampleLevel(sLinear, uv - off2, 0.0).rgb * w2;
    return float4(c, 1.0);
}
)HLSL";
const char* kPsBlurH = s_psBlurH.c_str();

static const std::string s_psBlurV = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    const float w0 = 0.227027;
    const float w1 = 0.3162162;
    const float o1 = 1.3846154;
    const float w2 = 0.070270;
    const float o2 = 3.2307692;
    float3 c = tColor.SampleLevel(sLinear, uv, 0.0).rgb * w0;
    float2 off1 = float2(0.0, texelSize.y * o1 * bloomRadius);
    float2 off2 = float2(0.0, texelSize.y * o2 * bloomRadius);
    c += tColor.SampleLevel(sLinear, uv + off1, 0.0).rgb * w1;
    c += tColor.SampleLevel(sLinear, uv - off1, 0.0).rgb * w1;
    c += tColor.SampleLevel(sLinear, uv + off2, 0.0).rgb * w2;
    c += tColor.SampleLevel(sLinear, uv - off2, 0.0).rgb * w2;
    return float4(c, 1.0);
}
)HLSL";
const char* kPsBlurV = s_psBlurV.c_str();

// Final composite (graded full-res + bloom + grain, writes the back buffer) ---
static const std::string s_psComposite = std::string(kPsHeader) + R"HLSL(
float3 SampleBloomWorkLinear(float2 uv)
{
    // Blend the encoded taps first and decode once: 1 PQ decode instead of 5.
    float3 e0 = tBloom.SampleLevel(sLinear, uv, 0.0).rgb;
    if (multiScaleBloom > 0.5)
    {
        float2 o = texelSize * 6.0;
        float3 ex1 = tBloom.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb;
        float3 ex2 = tBloom.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb;
        float3 ey1 = tBloom.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb;
        float3 ey2 = tBloom.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb;
        return DecodeToWorkLinear(e0 * 0.4 + (ex1 + ex2 + ey1 + ey2) * 0.15);
    }
    return DecodeToWorkLinear(e0);
}

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // The final pass already produced the debug mask / merged image; only blit
    // it through. This is also the FP16 -> swap-chain format blit on D3D12.
    if (flags & FLAG_HUD_DEBUG)
        return float4(tColor.SampleLevel(sLinear, uv, 0.0).rgb, 1.0);
    if (flags & FLAG_MERGED)
        return float4(tColor.SampleLevel(sLinear, uv, 0.0).rgb, 1.0);

    const bool pq = (flags & FLAG_PQ) != 0;
    const bool srgb = (flags & FLAG_SRGB) != 0;
    const bool scrgb = (flags & FLAG_SCRGB) != 0;

    uv = LensDistortUV(uv);
    float3 raw = tColor.SampleLevel(sLinear, uv, 0.0).rgb;
    raw = ApplyChroma(uv, raw);
    // The thin HUD mask is computed once in the final pass; this pass only needs
    // the cheap edge band, so it adds no texture taps.
    float hudSpatial = saturate(HudEdgeBand(uv) * saturate(hudProtect));
    float hudGrade = hudSpatial;
    raw = ApplyDepthDoF(uv, raw, hudSpatial);
    float3 sharpened = raw;
    if (flags & FLAG_CAS)
        sharpened = ApplyCAS(uv, sharpened);
    else if (flags & FLAG_SHARPEN)
        sharpened = ApplySharpen(uv, sharpened);
    if (flags & FLAG_CLARITY)
        sharpened = ApplyClarity(uv, sharpened);
    // Keep HUD/UI crisp: no sharpening halos on text, icons or the edge band.
    raw = lerp(raw, sharpened, 1.0 - hudSpatial);

    float3 c = DecodeToWorkLinear(raw);
    c = ApplyDepthWork(uv, c, hudSpatial);

    if (pq || scrgb)
    {
        float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
        float knee = peakRel * 0.85;
        const bool autoHdr = (flags & FLAG_AUTOHDR) != 0;
        float avg = 0.0;
        if (autoHdr || hdrLocal > 0.001)
        {
            // AutoHDR uses a wider 9-tap local average so it adapts to the
            // local scene instead of a single pixel. Pure Local tone map keeps
            // its own radius.
            // Honour the user's radius in AutoHDR too. The old 24 px minimum
            // silently made the Local radius control ineffective.
            float radius = max(hdrLocalRadius, 1.0);
            // AutoHDR needs a wide, stable average; Local keeps its own radius.
            float2 o = (flags & FLAG_AUTOHDR) ? texelSize * float2(64.0, 36.0)
                                              : texelSize * radius;
            const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
            // 5-tap cross: enough for a local average at a 24 px radius and much
            // cheaper than decoding 9 PQ taps.
            float sum = dot(c, lumaW);
            if (flags & FLAG_AUTOHDR_LUMA_ALPHA)
            {
                sum += tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).a;
                sum += tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).a;
                sum += tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).a;
                sum += tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).a;
            }
            else
            {
                sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb), lumaW);
                sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb), lumaW);
                sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb), lumaW);
                sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb), lumaW);
            }
            avg = sum / 5.0;
        }

        if (autoHdr)
        {
            float strength = saturate(autoHdrStrength);
            float target = clamp(autoHdrTarget, 0.10, 0.30);
            // Lift dark/mid content toward the paper-white-relative target.
            // Never darken already-bright HDR: gain is clamped to >= 1.
            float gain = clamp(target / max(avg, 1e-4), 1.0, 1.35);
            // Protect highlights and pure black: lift falls off for bright
            // pixels, and an all-black local patch stays black.
            float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
            float highlightGuard = 1.0 - smoothstep(0.6, 1.2, luma) * 0.5;
            float blackGuard = smoothstep(0.0, 0.01, avg);
            gain = 1.0 + (gain - 1.0) * highlightGuard * blackGuard;
            c *= lerp(1.0, gain, strength * (1.0 - hudGrade));
            // Slightly earlier shoulder so the added brightness stays in range.
            knee = lerp(knee, peakRel * 0.75, strength * 0.25);
        }

        if (hdrLocal > 0.001)
            knee = lerp(peakRel * 0.85, peakRel * 0.55,
                        saturate(avg / 0.18) * hdrLocal);

        if ((flags & FLAG_RENODRT) == 0)
        {
            // Native HDR: a higher paper white brightens the image (203 = neutral).
            // SDR-in-HDR already maps SDR white to paper white in FromDisplayLinear,
            // so it needs no extra compensation.
            if ((flags & FLAG_SDR_IN_HDR) == 0)
                c *= pow(max(hdrPaperWhite, 1.0) / 203.0, 0.5);

            if (flags & FLAG_BLOOM)
                c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);

            c = ToneMapDisplayLinear(c, knee);
        }
        else if (hdrBlack > 0.001 || hdrLocal > 0.001)
        {
            // RenoDRT already supplies its own global shoulder. Keep the HDR
            // black/local controls active without applying a second global
            // shoulder when their sliders are at neutral.
            if (hdrBlack > 0.001)
                c = LiftHdrBlack(c);
            if (hdrLocal > 0.001) {
                const float localLuma = dot(c, float3(0.2126, 0.7152, 0.0722));
                const float highlightWeight = smoothstep(0.18, 0.9, localLuma);
                const float compression = rcp(1.0 + max(avg - 0.18, 0.0) * hdrLocal);
                c *= lerp(1.0, compression, highlightWeight);
                c = ToneMapDisplayLinearNoBlack(c, knee);
            }
        }
        if ((flags & FLAG_RENODRT) && (flags & FLAG_BLOOM))
            c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);
        c = pq ? FromDisplayLinear(LimitUePeak(c)) : FromDisplayLinearSCRGB(c);
    }
    else if (srgb)
    {
        if (flags & FLAG_BLOOM)
            c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);
        c = LinearToSRGB(max(c, 0.0));
    }
    else if (flags & FLAG_BLOOM)
    {
        c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);
    }

    c = ApplyHdrSun(uv, c, hudSpatial);
    c = ApplyAnamorphic(uv, c, hudSpatial);
    c = ApplyHalation(uv, c, hudSpatial);
    float3 finalColor = FinishOutput(c);
    finalColor = ApplyDither(finalColor, pos.xy, frame);
    return float4(finalColor, 1.0);
}
)HLSL";
const char* kPsComposite = s_psComposite.c_str();

bool IsPqOutput(const Settings& s, const CBFormatFlags& fmtFlags)
{
    (void)s;
    // The renderer resolves the desired output container once per frame. This
    // is the encoding the shader writes, not the game's input colour space.
    return fmtFlags.outputPq;
}

// One-slider quality stack shared by D3D11/D3D12/Vulkan. It only raises
// effect minimums; a user slider that is already stronger wins. Tier 1 stays
// single-pass (CAS + deband), tier 2 adds a cheap bloom/grain/vignette, tier 3
// adds the wider bloom, halation/anamorphic glow and gamut expansion.
void ApplyImageQuality(Settings& s, int tier)
{
    if (tier <= 0)
        return;
    s.sharpenAmount = std::max(s.sharpenAmount, 0.18f);
    s.casEnabled = true;
    s.debandEnabled = true;
    s.hudProtectEnabled = true;
    s.hudProtect = std::max(s.hudProtect, 0.85f);
    s.hudMargin = std::max(s.hudMargin, 0.05f);

    if (tier >= 2) {
        s.clarity = std::max(s.clarity, 0.10f);
        s.bloomEnabled = true;
        s.bloomThreshold = std::min(s.bloomThreshold, 1.0f);
        s.bloomIntensity = std::max(s.bloomIntensity, 0.12f);
        s.grainAmount = std::max(s.grainAmount, 0.006f);
        s.grainFilm = true;
        s.vignetteStrength = std::max(s.vignetteStrength, 0.04f);
        s.gamutExpand = std::max(s.gamutExpand, 0.03f);
    }

    if (tier >= 3) {
        s.clarity = std::max(s.clarity, 0.18f);
        s.multiScaleBloom = true;
        s.bloomIntensity = std::max(s.bloomIntensity, 0.12f);
        s.bloomThreshold = std::min(s.bloomThreshold, 1.0f);
        s.grainAmount = std::max(s.grainAmount, 0.008f);
        s.vignetteStrength = std::max(s.vignetteStrength, 0.05f);
        s.gamutExpand = std::max(s.gamutExpand, 0.08f);
    }
}

bool NeedsFilter(const Settings& s)
{    if (!s.enabled)
        return false;
    if (s.forceFilter)
        return true;
    if ((s.autoExposure && s.autoExposureStrength > 0.001f) || s.imageQuality > 0)
        return true;

    // Color / grade
    if (std::fabs(s.exposure) > 1e-4f || std::fabs(s.temperature) > 1e-4f ||
        std::fabs(s.tint) > 1e-4f || std::fabs(s.brightness) > 1e-4f ||
        std::fabs(s.contrast - 1.0f) > 1e-4f || std::fabs(s.saturation - 1.0f) > 1e-4f ||
        std::fabs(s.gamma - 1.0f) > 1e-4f)
        return true;
    if (s.advancedColor &&
        (std::fabs(s.lggLift[0]) + std::fabs(s.lggLift[1]) + std::fabs(s.lggLift[2]) > 1e-4f ||
         std::fabs(s.lggGamma[0] - 1.0f) + std::fabs(s.lggGamma[1] - 1.0f) +
                 std::fabs(s.lggGamma[2] - 1.0f) > 1e-4f ||
         std::fabs(s.lggGain[0] - 1.0f) + std::fabs(s.lggGain[1] - 1.0f) +
                 std::fabs(s.lggGain[2] - 1.0f) > 1e-4f ||
         std::fabs(s.levelBlack) > 1e-4f || std::fabs(s.levelWhite - 1.0f) > 1e-4f ||
         std::fabs(s.levelMid - 1.0f) > 1e-4f))
        return true;
    if (s.toneCurve != 0 || s.highlights != 0.0f || s.shadows != 0.0f ||
        std::fabs(s.midtoneContrast - 1.0f) > 1e-4f || s.hueShift != 0.0f)
        return true;

    // Spatial / effects
    if (s.sharpenAmount > 0.001f || s.clarity > 0.001f || s.debandEnabled ||
        s.vignetteStrength > 0.001f || s.grainAmount > 0.001f ||
        (s.bloomEnabled && s.bloomIntensity > 0.001f) ||
        (s.dofEnabled && s.dofStrength > 0.001f) ||
        s.chromaAmount > 0.001f || std::fabs(s.lensDistortion) > 0.001f ||
        s.hdrSun > 0.001f || s.anamorphic > 0.001f || s.halation > 0.001f ||
        s.gamutExpand > 0.001f || s.ditherAmount > 1e-6f ||
        s.colorTempK > 0 ||
        (s.depthEnabled &&
         (s.depthFog > 0.001f || s.depthSkyTint > 0.001f || s.depthDofEnabled)))
        return true;

    // LUT / debug
    if ((s.lutPath[0] != '\0' && s.lutStrength > 0.001f) || s.debugView > 0 || s.hudDebug)
        return true;

    // The histogram is populated from the filtered final frame. Renderers add
    // it to the active set only while the menu/tab is visible, so a neutral
    // configuration stays zero-cost when nobody can see the histogram.

    // HDR pipeline changes that are visible even without a creative effect.
    if (s.hdrMode == 1 || s.hdrMode == 2 || s.hdrMode == 3 ||
        s.hdrLocal > 0.001f || s.hdrBlack > 0.001f ||
        std::fabs(s.hdrPaperWhite - 203.0f) > 0.01f || std::fabs(s.hdrPeakNits - 1000.0f) > 0.01f)
        return true;

    return false;
}

bool CanMergeAutoHdr(const Settings& s)
{
    (void)s;
    // The fused final pass estimates AutoHDR's local luminance from the
    // original source frame. That is the scene-luminance domain AutoHDR
    // actually targets, and it lets the common "AutoHDR + grade/sharpen/LUT"
    // configuration run as one full-resolution pass instead of
    // grade -> FP16 intermediate -> composite.
    //
    // This used to require every other control to be neutral, which meant the
    // default RenoDRT + sharpen configuration always paid the second full-res
    // pass (plus a PQ decode/encode round trip). Bloom and HDR local tone
    // mapping still need their graded source, so FillCB keeps those on the
    // two-pass path; black point is also kept there until its merged variant
    // exists.
    return true;
}

void ApplyGpuBudget(Settings& s, int step)
{
    if (step <= 0)
        return;
    step = std::min(step, 5);
    s.effectiveBudgetStep = step;
    // Degrade order from the GPU-budget design: bloom resolution first, then
    // local HDR sampling, then detail taps, then the HUD text mask. The base
    // grade/tone-map parameters are never touched so the look stays stable.
    if (step >= 1 && s.bloomDownscale < 4)
        s.bloomDownscale = 4;
    if (step >= 2)
        s.bloomDownscale = 8;
    if (step >= 3 && s.hdrLocal > 0.001f)
        s.hdrLocalRadius = std::max(1.0f, s.hdrLocalRadius * 0.5f);
    if (step >= 4) {
        s.clarity = 0.0f;
        s.debandEnabled = false;
    }
    if (step >= 5)
        s.effectiveLowHudMask = true;
}

Settings EffectiveSettings(const Settings& raw)
{
    Settings effective = raw;
    effective.effectiveLowHudMask = false;
    effective.effectiveBudgetStep = 0;
    effective.effectiveBakedGrade = false;
    effective.effectiveGameHdr = false;
    effective.effectiveGameHdrShader = false;
    effective.effectiveGameHdrRequiresPq = false;
    effective.effectiveNativeHdr = false;
    ApplyImageQuality(effective, filter::AdaptiveQualityTier(raw.imageQuality, raw.adaptiveQuality));
    const int step = filter::GpuBudgetStep(raw.gpuBudgetMode, filter::GpuTimingSupported());
    ApplyGpuBudget(effective, step);
    return effective;
}

void ComputeBloomExtent(uint32_t width, uint32_t height, int downscale, uint32_t& outW, uint32_t& outH)
{
    int d = (downscale == 4 || downscale == 8) ? downscale : 2;
    outW = width > 1 ? std::max(1u, width / static_cast<uint32_t>(d)) : 1u;
    outH = height > 1 ? std::max(1u, height / static_cast<uint32_t>(d)) : 1u;
}

const char* ShaderVariantName(ShaderVariant variant)
{
    switch (variant) {
    case ShaderVariant::Color:
        return "Color Fast";
    case ShaderVariant::ColorLut:
        return "Color LUT";
    case ShaderVariant::Detail:
        return "Detail";
    case ShaderVariant::Hdr:
        return "HDR";
    default:
        return "Full";
    }
}

ShaderVariant SelectShaderVariant(const CB& cb, const Settings& s)
{
    const int f = cb.flags;
    if (!s.lightweightShaders)
        return ShaderVariant::Full;
    if ((f & FLAG_MERGED) == 0)
        return ShaderVariant::Full;
    // Numeric uniform gates: a lightweight variant compiles out the cinematic,
    // depth, DoF, debug and two-pass-only blocks, so it may only be selected
    // when those controls are inactive.
    if (cb.debugView > 0.5f || (f & (FLAG_HUD_DEBUG | FLAG_BLOOM | FLAG_DOF | FLAG_CHROMA | FLAG_HDR_SUN)) != 0)
        return ShaderVariant::Full;
    if (std::fabs(cb.lensDistortion) > 1e-4f || cb.anamorphic > 0.001f || cb.halation > 0.001f ||
        cb.hdrSun > 0.001f || cb.chromaAmount > 0.001f || cb.ditherAmount > 1e-6f)
        return ShaderVariant::Full;
    if (cb.dofStrength > 0.001f || cb.hdrLocal > 0.001f || cb.hdrBlack > 0.001f)
        return ShaderVariant::Full;
    if (cb.depthAvailable > 0.5f || cb.depthFog > 0.001f || cb.depthSkyTint > 0.001f || cb.depthDof > 0.5f)
        return ShaderVariant::Full;

    const bool hasLutBits = (f & FLAG_LUT) != 0;
    const bool hasBaked = (f & FLAG_BAKED_GRADE) != 0;
    if ((f & ~kShaderVariantMaskColor) == 0 && !hasLutBits && !hasBaked)
        return ShaderVariant::Color;
    if ((f & ~kShaderVariantMaskColorLut) == 0 && (hasLutBits || hasBaked) &&
        (f & (FLAG_RENODRT | FLAG_CAS | FLAG_SHARPEN | FLAG_CLARITY | FLAG_DEBAND)) == 0)
        return ShaderVariant::ColorLut;
    if ((f & ~kShaderVariantMaskDetail) == 0 &&
        (f & (FLAG_CAS | FLAG_SHARPEN | FLAG_CLARITY | FLAG_DEBAND)) != 0 &&
        (f & (FLAG_RENODRT | FLAG_AUTOHDR | FLAG_LUT)) == 0)
        return ShaderVariant::Detail;
    if ((f & ~kShaderVariantMaskHdr) == 0 && (f & (FLAG_RENODRT | FLAG_AUTOHDR)) != 0 && !hasLutBits)
        return ShaderVariant::Hdr;
    return ShaderVariant::Full;
}

void FillCB(CB& cb, const Settings& raw, uint32_t frame, uint32_t width, uint32_t height,
            int lutSize, float peakNits, const CBFormatFlags& fmtFlags, bool alreadyEffective)
{
    Settings tuned = alreadyEffective ? raw : EffectiveSettings(raw);
    // Game HDR work mode (Universal / Game / Native) policy is applied to the
    // per-frame effective copy before the container flags are built.
    gamehdr::ApplyHdrMode(tuned, fmtFlags);
    // An HDR desktop alone says nothing about the input transfer function.
    // Preserve already display-referred HDR when the stock DRT is untouched.
    const bool nativeHdr = fmtFlags.isScRgb || (fmtFlags.isPq && fmtFlags.outputPq);
    if (fmtFlags.displayHdr && nativeHdr && tuned.hdrMode != 3 && tuned.hdrContainer == 0 &&
        tuned.toneCurve == 8 && tuned.curveStrength == 1.0f &&
        tuned.renoDrtMidGray == 0.18f && tuned.renoDrtDechroma == 0.0f &&
        tuned.renoDrtFlare == 0.0f && tuned.renoDrtHueCorrection == 1.0f &&
        tuned.renoDrtScaling == 0 && tuned.renoDrtWhiteClip == 0.0f &&
        tuned.renoDrtToneMap == 0 && tuned.renoDrtHueMethod == 0)
        tuned.toneCurve = 0;
    const Settings& s = tuned;

    cb = {};
    cb.flags = 0;
    if (s.sharpenAmount > 0.001f)
        cb.flags |= FLAG_SHARPEN;
    if (s.vignetteStrength > 0.001f)
        cb.flags |= FLAG_VIGNETTE;
    if (s.grainAmount > 0.001f)
        cb.flags |= FLAG_GRAIN;
    if (s.chromaAmount > 0.001f)
        cb.flags |= FLAG_CHROMA;
    if (s.hdrSun > 0.001f)
        cb.flags |= FLAG_HDR_SUN;
    if (s.dofEnabled && s.dofStrength > 0.001f)
        cb.flags |= FLAG_DOF;
    // The bound LUT slot either holds the user's .cube table or the internally
    // baked static-grade table (never both). Baked grade is sampled inside
    // GradeWork in work-linear space; the user LUT stays a display-space pass.
    const bool bakedActive = fmtFlags.bakedGrade && s.internalLutMode > 0 && lutSize >= 2;
    const bool lutActive = lutSize > 0 && s.lutStrength > 0.001f && !bakedActive;
    if (lutActive)
        cb.flags |= FLAG_LUT;
    if (bakedActive)
        cb.flags |= FLAG_BAKED_GRADE | FLAG_LUT_TETRA;
    if (s.bloomEnabled && s.bloomIntensity > 0.001f)
        cb.flags |= FLAG_BLOOM;
    const int hdrMode = (s.hdrMode >= 0 && s.hdrMode <= 3) ? s.hdrMode : 0;
    const bool outputPq = fmtFlags.outputPq;
    // A verified Game HDR profile whose replacement tonemappers write
    // PQ-encoded frames into a PQ-promoted swapchain: the frame is already
    // display-referred HDR10 even though the game itself declared SDR.
    const bool gameHdrPqFrame = tuned.effectiveGameHdrShader && tuned.effectiveGameHdrRequiresPq && outputPq;
    const bool inputPq = fmtFlags.isPq || gameHdrPqFrame;
    const bool inputScRgb = fmtFlags.isScRgb;
    const bool hdrOutput = outputPq || inputScRgb;
    if (outputPq) {
        if (inputPq) {
            // Native HDR10 input. HdrMode 3 keeps the "SDR content in a PQ
            // container" decode for games that write SDR values into a PQ
            // swap chain.
            cb.flags |= FLAG_HDR | FLAG_PQ;
            if (hdrMode == 3)
                cb.flags |= FLAG_SDR_IN_HDR;
        } else if (!inputScRgb) {
            // SDR game -> HDR10 PQ output. Decode sRGB, expand to display
            // linear, tone map and encode PQ.
            cb.flags |= FLAG_HDR | FLAG_PQ | FLAG_SDR_IN_HDR;
        }
    } else if (inputScRgb) {
        cb.flags |= FLAG_HDR | FLAG_SCRGB;
        if (hdrMode == 3)
            cb.flags |= FLAG_SDR_IN_HDR;
    } else if (fmtFlags.isSrgbUnorm && s.srgbInput) {
        cb.flags |= FLAG_SRGB;
    }
    if (hdrMode == 2 && hdrOutput && s.autoHdrStrength > 0.001f)
        cb.flags |= FLAG_AUTOHDR;
    if (s.casEnabled && s.sharpenAmount > 0.001f)
        cb.flags |= FLAG_CAS;
    if (s.debandEnabled)
        cb.flags |= FLAG_DEBAND;
    if (s.clarity > 0.001f)
        cb.flags |= FLAG_CLARITY;
    if (s.vibranceMode)
        cb.flags |= FLAG_VIBRANCE;
    if (s.advancedColor)
        cb.flags |= FLAG_LGG | FLAG_LEVELS;
    const bool anyGradeExt = s.highlights != 0.0f || s.shadows != 0.0f ||
                             (s.midtoneContrast - 1.0f) > 0.001f ||
                             (s.midtoneContrast - 1.0f) < -0.001f || s.hueShift != 0.0f;
    if (anyGradeExt)
        cb.flags |= FLAG_GRADE_EXT;
    if (lutActive && s.lutInterp == 1)
        cb.flags |= FLAG_LUT_TETRA;
    if (s.grainFilm && s.grainAmount > 0.001f)
        cb.flags |= FLAG_GRAIN_FILM;
    if (s.toneCurve == 8 || (s.ueDisplay && s.ueToneMapped))
        cb.flags |= FLAG_RENODRT;
    const float whiteBalance =
        s.colorTempK > 0 ? std::max(-1.0f, std::min(1.0f, (6500.0f - static_cast<float>(s.colorTempK)) / 6500.0f))
                         : s.temperature;
    const bool anyGrade = s.exposure != 0.0f || whiteBalance != 0.0f || s.tint != 0.0f ||
                          s.brightness != 0.0f || s.contrast != 1.0f || s.saturation != 1.0f ||
                          s.gamma != 1.0f || s.advancedColor || lutActive || bakedActive || s.toneCurve != 0 ||
                          anyGradeExt;
    const bool anySpatialExceptAutoHdr =
        s.sharpenAmount > 0.001f || s.clarity > 0.001f ||
        s.grainAmount > 0.001f || s.vignetteStrength > 0.001f ||
        (s.bloomEnabled && s.bloomIntensity > 0.001f) ||
        (s.dofEnabled && s.dofStrength > 0.001f) || s.debandEnabled;
    const bool anySpatial = anySpatialExceptAutoHdr || hdrMode == 2;
    const bool debugActive = s.debugView > 0 || s.hudDebug;
    if ((s.hudProtectEnabled && s.hudProtect > 0.001f && (anyGrade || anySpatial)) || debugActive) {
        cb.flags |= FLAG_HUD_PROTECT;
        if (debugActive)
            cb.flags |= FLAG_HUD_DEBUG;
        else if (s.effectiveLowHudMask || (!anyGrade && !anySpatialExceptAutoHdr))
            // GPU budget step 5 (or AutoHDR alone): use the inexpensive screen
            // edge band instead of the HudThin text detector.
            cb.flags |= FLAG_HUD_EDGE_ONLY;
        if (s.hudHalfRes)
            cb.flags |= FLAG_HUD_HALF;
        if (s.hudGradeEdges && s.hudMargin > 0.001f)
            cb.flags |= FLAG_HUD_GRADE_EDGES;
    }
    // Single-pass display path. Bloom needs the graded half-res source, and
    // AutoHDR/local tone map analyse the graded image, so those keep the
    // two-pass pipeline. LUTs are applied by the final shader itself, so they
    // no longer force a second pass.
    if (fmtFlags.allowMerged && !(cb.flags & FLAG_BLOOM) &&
        (!(cb.flags & FLAG_AUTOHDR) ||
         (fmtFlags.allowAutoHdrMerged && CanMergeAutoHdr(s))) &&
        s.hdrLocal <= 0.001f && TuneHdrBlack(s.hdrBlack) <= 0.001f)
        cb.flags |= FLAG_MERGED;
    if ((cb.flags & FLAG_AUTOHDR) && fmtFlags.autoHdrLumaAlpha &&
        !(cb.flags & (FLAG_MERGED | FLAG_HUD_DEBUG)))
        cb.flags |= FLAG_AUTOHDR_LUMA_ALPHA;

    cb.frame = static_cast<float>(frame & 0xFFFFFFu);
    cb.exposure = TuneExposure(s.exposure);
    cb.temperature = whiteBalance;
    cb.tint = s.tint;
    cb.brightness = TuneBrightness(s.brightness);
    cb.contrast = TuneContrast(s.contrast);
    cb.saturation = TuneSaturation(s.saturation);
    cb.gamma = s.gamma;
    cb.sharpenAmount = s.sharpenAmount;
    cb.sharpenRadius = s.sharpenRadius;
    cb.vignetteStrength = s.vignetteStrength;
    cb.vignetteRadius = s.vignetteRadius;
    cb.vcR = s.vignetteColor[0];
    cb.vcG = s.vignetteColor[1];
    cb.vcB = s.vignetteColor[2];
    // White-balance/exposure gains: 4 exp2 calls saved per pixel.
    const float autoGain = (s.autoExposure && s.autoExposureStrength > 0.001f) ? filter::AutoExposureGain() : 1.0f;
    cb.exposureGain = exp2f(TuneExposure(s.exposure)) * autoGain;
    cb.tempGainR = exp2f(whiteBalance * 0.15f);
    cb.tintGainG = exp2f(s.tint * 0.10f);
    cb.tempGainB = exp2f(-whiteBalance * 0.15f);
    cb.grainAmount = s.grainAmount;
    cb.lutSize = static_cast<float>(lutSize > 0 ? lutSize : 1);
    cb.tsX = width > 0 ? 1.0f / static_cast<float>(width) : 0.0f;
    cb.tsY = height > 0 ? 1.0f / static_cast<float>(height) : 0.0f;
    cb.bloomThreshold = s.bloomThreshold;
    cb.bloomIntensity = s.bloomIntensity;
    cb.bloomRadius = s.bloomRadius;
    cb.dofStrength = s.dofStrength;
    cb.dofFocusX = s.dofFocusX;
    cb.dofFocusY = s.dofFocusY;
    cb.dofFocusRadius = s.dofFocusRadius;
    cb.dofBlurScale = s.dofBlurScale;
    cb.hdrPaperWhite = s.hdrPaperWhite;
    // A manual peak applies immediately (the renderer only queries the display
    // peak for the 0 = auto case). Never hand the shader a degenerate peak: 0
    // would make peakRel == 1 and clip HDR highlights; failed display queries
    // fall back to 1000 nits.
    const float effectivePeak = s.hdrPeakNits > 0.0f ? s.hdrPeakNits : peakNits;
    cb.hdrPeakNits = effectivePeak >= 100.0f ? effectivePeak : 1000.0f;
    // Profile white is authored as game luminance. Windows desktop SDR white
    // is unrelated. Respect the panel ceiling, retaining lower manual targets.
    if (s.ueDisplay && fmtFlags.displayHdr && outputPq && peakNits >= 100.0f && peakNits <= 10000.0f) {
        cb.hdrPeakNits = uehdr::ResolvePeak(cb.hdrPeakNits,s.ueAutoPeak,peakNits);
        cb.hdrPaperWhite = std::min(cb.hdrPaperWhite, cb.hdrPeakNits);
    }
    // SDR promoted to PQ bypasses Windows' SDR brightness scaling. At the
    // factory setting match brighter desktops without overriding custom whites.
    if (!s.ueDisplay && fmtFlags.displayHdr && outputPq && !inputPq && s.hdrPaperWhite == 203.0f &&
        fmtFlags.desktopWhiteNits > 203.0f && fmtFlags.desktopWhiteNits <= 500.0f)
        cb.hdrPaperWhite = std::max(203.0f, std::min(fmtFlags.desktopWhiteNits, cb.hdrPeakNits));
    cb.hdrBlack = TuneHdrBlack(s.hdrBlack);
    cb.hdrLocal = s.hdrLocal;
    cb.hdrLocalRadius = s.hdrLocalRadius;
    cb.autoHdrStrength = s.autoHdrStrength;
    cb.autoHdrTarget = s.autoHdrTarget;
    cb.hdrBoost = (hdrMode == 1 || hdrMode == 2) ? std::max(1.0f, std::min(4.0f, s.hdrBoost)) : 1.0f;
    cb.gamutMap = s.gamutMap;
    cb.lggLiftR = s.lggLift[0];
    cb.lggLiftG = s.lggLift[1];
    cb.lggLiftB = s.lggLift[2];
    cb.lggGammaR = TuneLggGamma(s.lggGamma[0]);
    cb.lggGammaG = TuneLggGamma(s.lggGamma[1]);
    cb.lggGammaB = TuneLggGamma(s.lggGamma[2]);
    cb.lggGainR = s.lggGain[0];
    cb.lggGainG = s.lggGain[1];
    cb.lggGainB = s.lggGain[2];

    cb.levelBlack = s.levelBlack;
    cb.levelWhite = s.levelWhite;
    cb.levelMid = s.levelMid;
    cb.curveStrength = s.curveStrength;
    cb.toneCurve = static_cast<float>(s.toneCurve);
    cb.clarityStrength = s.clarity;
    cb.clarityRadius = s.clarityRadius;
    cb.debandThreshold = s.debandThreshold;
    cb.debandRadius = s.debandRadius;
    cb.multiScaleBloom = s.multiScaleBloom ? 1.0f : 0.0f;
    // A change to game white must never activate UI detection on its own.
    const float uiScale = s.ueDisplay ? s.ueUiWhite/203.0f : 1.f;
    cb.padRow3a = std::clamp(s.ueHudGain*uiScale,0.1f,4.f) - 1.0f;
    cb.padRow3b = s.ueTextGain - 1.0f;
    cb.padRow3c = s.ueDisplay && s.effectiveGameHdr ? 1.0f + s.ueColorSpace : 0.0f;
    if (cb.padRow3c) {
        // Rebuild with the frame constants, independently of cached UE volume draws.
        for (int i=0; i<16; ++i) {
            const float x = std::clamp((i / 15.0f - 0.15f) / 0.75f, 0.0f, 1.0f);
            cb.ueChromaLut[i] = 1.0f + (s.ueHighlightSat - 1.0f) * x*x*(3.0f - 2.0f*x);
        }
    }
    if (cb.padRow3c && (cb.padRow3a || cb.padRow3b))
        cb.flags = (cb.flags | FLAG_HUD_PROTECT) & ~FLAG_HUD_EDGE_ONLY;
    cb.hudProtect = s.hudProtectEnabled ? s.hudProtect : 0.0f;
    cb.hudMargin = s.hudMargin;
    cb.highlights = s.highlights;
    cb.shadows = s.shadows;
    cb.midtoneContrast = s.midtoneContrast;
    cb.hueShift = s.hueShift;
    cb.lutStrength = s.lutStrength;
    cb.lutInterp = static_cast<float>(s.lutInterp);
    cb.lutSpace = static_cast<float>(s.lutSpace);
    // Legacy HudDebug values load as debugView=1 in settings.cpp; keep the
    // shader selector valid even if a stale config sets only HudDebug.
    cb.debugView = static_cast<float>(s.debugView > 0 ? s.debugView : (s.hudDebug ? 1 : 0));
    cb.renoDrtMidGray = s.renoDrtMidGray;
    cb.renoDrtDechroma = s.renoDrtDechroma;
    cb.renoDrtFlare = s.renoDrtFlare;
    cb.renoDrtHueCorrection = s.renoDrtHueCorrection;
    cb.renoDrtScaling = static_cast<float>(s.renoDrtScaling);
    cb.renoDrtWhiteClip = s.renoDrtWhiteClip;
    cb.renoDrtToneMap = static_cast<float>(s.renoDrtToneMap);
    cb.renoDrtHueMethod = static_cast<float>(s.renoDrtHueMethod);
    cb.lutBrightness = s.lutBrightness;
    cb.chromaAmount = s.chromaAmount;
    cb.lensDistortion = s.lensDistortion;
    cb.hdrSun = s.hdrSun;
    cb.hdrSunRadius = s.hdrSunRadius;
    cb.hdrSunThreshold = s.hdrSunThreshold;
    cb.gamutExpand = s.gamutExpand;
    cb.anamorphic = s.anamorphic;
    cb.halation = s.halation;
    cb.glowPad0 = s.ueDisplay ? std::clamp(s.ueSubtitleOffset,-0.4f,0.15f) : 0.0f;
    cb.glowPad1 = 0.0f;
    cb.ditherAmount = s.ditherAmount;
    cb.ditherPad0 = 0.0f;
    cb.ditherPad1 = 0.0f;
    cb.ditherPad2 = 0.0f;
    const bool depthOn = s.depthEnabled;
    cb.depthFog = depthOn ? s.depthFog : 0.0f;
    cb.depthFogStart = s.depthFogStart;
    cb.depthFogEnd = s.depthFogEnd;
    cb.depthSkyTint = depthOn ? s.depthSkyTint : 0.0f;
    cb.depthReversed = s.depthReversed ? 1.0f : 0.0f;
    cb.depthAvailable = ((depthOn || s.debugView == 3) && fmtFlags.depthAvailable) ? 1.0f : 0.0f;
    cb.depthNear = std::max(0.001f, s.depthNear);
    cb.depthFar = s.depthFar > cb.depthNear ? s.depthFar : 0.0f; // 0 = infinite
    cb.depthFocus = s.depthFocus;
    cb.depthRange = s.depthRange;
    cb.depthBlur = s.depthBlur;
    cb.depthDof = (depthOn && s.depthDofEnabled) ? 1.0f : 0.0f;

}

} // namespace shaders
} // namespace cfx
