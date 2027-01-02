// CameraFilters v4.1.2 - shared settings/INI/presets/runtime state adapted from
// upstream menu.cpp & opti_menu.cpp (omitting standalone F12 ImGui overlay & DXGI hooks).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "depth_settings.h"
#include "filter.h"
#include "i18n.h"
#include "logg.h"
#include "preset_store.h"
#include "presets.h"
#include "settings.h"
#include "shaders_hlsl.h"

namespace cfx {

Settings g_settings;

namespace logg {

namespace {
std::atomic<SinkFn> g_sink{ nullptr };
} // namespace

void SetSink(SinkFn sink)
{
    g_sink.store(sink, std::memory_order_release);
}

void Write(const char* fmt, ...)
{
    char buf[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);

    SinkFn sink = g_sink.load(std::memory_order_acquire);
    if (sink) {
        sink(buf);
    } else {
        OutputDebugStringA("[CameraFilters] ");
        OutputDebugStringA(buf);
        OutputDebugStringA("\n");
    }
}

void Shutdown()
{
}

} // namespace logg

namespace menu {

namespace {
std::mutex g_statusMutex;
char g_status[512] = {};
} // namespace

void SetStatus(const char* text)
{
    std::lock_guard<std::mutex> lk(g_statusMutex);
    snprintf(g_status, sizeof(g_status), "%s", text ? text : "");
}

void GetStatus(char* out, size_t outSize)
{
    if (!out || outSize == 0)
        return;
    std::lock_guard<std::mutex> lk(g_statusMutex);
    snprintf(out, outSize, "%s", g_status);
}

} // namespace menu

namespace filter {

namespace {

bool g_guardTripped = false;
std::once_flag g_initOnce;
std::atomic<unsigned long long> g_lastFilteredTick{ 0 };
std::atomic<bool> g_pipelineFailed{ false };
std::atomic<bool> g_compareActive{ false };

// Upstream smooth 220ms preset crossfade (14 look fields in v4.1.2).
constexpr int kLookFields = 14;
std::mutex g_lookMutex;
float g_lookFrom[kLookFields] = {};
float g_lookTo[kLookFields] = {};
bool g_lookActive = false;
ULONGLONG g_lookStart = 0;

void ReadPresetFields(const Preset& p, float* v)
{
    v[0] = p.exposure;
    v[1] = p.temperature;
    v[2] = p.tint;
    v[3] = p.brightness;
    v[4] = p.contrast;
    v[5] = p.saturation;
    v[6] = p.gamma;
    v[7] = p.sharpen;
    v[8] = p.vignette;
    v[9] = p.grain;
    v[10] = p.highlights;
    v[11] = p.shadows;
    v[12] = p.midtoneContrast;
    v[13] = p.hueShift;
}

void ReadCurrentLook(float* v)
{
    v[0] = g_settings.exposure;
    v[1] = g_settings.temperature;
    v[2] = g_settings.tint;
    v[3] = g_settings.brightness;
    v[4] = g_settings.contrast;
    v[5] = g_settings.saturation;
    v[6] = g_settings.gamma;
    v[7] = g_settings.sharpenAmount;
    v[8] = g_settings.vignetteStrength;
    v[9] = g_settings.grainAmount;
    v[10] = g_settings.highlights;
    v[11] = g_settings.shadows;
    v[12] = g_settings.midtoneContrast;
    v[13] = g_settings.hueShift;
}

void WriteLiveLook(const float* v)
{
    g_settings.exposure = v[0];
    g_settings.temperature = v[1];
    g_settings.tint = v[2];
    g_settings.brightness = v[3];
    g_settings.contrast = v[4];
    g_settings.saturation = v[5];
    g_settings.gamma = v[6];
    g_settings.sharpenAmount = v[7];
    g_settings.vignetteStrength = v[8];
    g_settings.grainAmount = v[9];
    g_settings.highlights = v[10];
    g_settings.shadows = v[11];
    g_settings.midtoneContrast = v[12];
    g_settings.hueShift = v[13];
}

} // namespace

void EnsureInitialized()
{
    std::call_once(g_initOnce, [] {
        cfx::settings::Load();
        cfx::preset_store::LoadAll();
        LoadSettingsFromIni();
        cfx::i18n::SetCjkAvailable(true);
        if (g_settings.language == 0) {
            cfx::i18n::SetLanguage(cfx::i18n::Lang::Chinese);
        } else {
            cfx::i18n::SetLanguage(static_cast<cfx::i18n::Lang>(g_settings.language));
        }
        logg::Write("v4.1.2 initialized (ini=%s enabled=%d)", cfx::settings::IniPath(), g_settings.enabled ? 1 : 0);
    });
}

void CancelPresetTransition()
{
    std::lock_guard<std::mutex> lk(g_lookMutex);
    g_lookActive = false;
}

void TickPresetTransition()
{
    std::lock_guard<std::mutex> lk(g_lookMutex);
    if (!g_lookActive)
        return;
    const float durationMs = 220.0f;
    float t = static_cast<float>(GetTickCount64() - g_lookStart) / durationMs;
    if (t >= 1.0f) {
        t = 1.0f;
        g_lookActive = false;
    }
    const float e = t * t * (3.0f - 2.0f * t);
    float v[kLookFields];
    for (int i = 0; i < kLookFields; ++i)
        v[i] = g_lookFrom[i] + (g_lookTo[i] - g_lookFrom[i]) * e;
    WriteLiveLook(v);
}

void ApplyPresetSmooth(const Preset& p)
{
    Preset actual = p;
    if (p.name == i18n::Key::PresetCustom)
        LoadCustomPreset(actual);

    g_settings.colorTempK = 0;
    settings::SetFloat("Exposure", actual.exposure);
    settings::SetFloat("Temperature", actual.temperature);
    settings::SetInt("ColorTempK", 0);
    settings::SetFloat("Tint", actual.tint);
    settings::SetFloat("Brightness", actual.brightness);
    settings::SetFloat("Contrast", actual.contrast);
    settings::SetFloat("Saturation", actual.saturation);
    settings::SetFloat("Gamma", actual.gamma);
    settings::SetFloat("SharpenAmount", actual.sharpen);
    settings::SetFloat("VignetteStrength", actual.vignette);
    settings::SetFloat("GrainAmount", actual.grain);
    settings::SetFloat("Highlights", actual.highlights);
    settings::SetFloat("Shadows", actual.shadows);
    settings::SetFloat("MidtoneContrast", actual.midtoneContrast);
    settings::SetFloat("HueShift", actual.hueShift);

    std::lock_guard<std::mutex> lk(g_lookMutex);
    ReadCurrentLook(g_lookFrom);
    ReadPresetFields(actual, g_lookTo);
    g_lookStart = GetTickCount64();
    g_lookActive = true;
}

void LoadSettingsFromIni()
{
    using namespace cfx::settings;
    // Default OFF on first run inside 2RadeonNR so existing users pay zero GPU
    // cost until they turn Camera Filters on in the menu.
    g_settings.enabled = GetBool("Enable", false);
    g_settings.imageQuality = GetInt("ImageQuality", 0);
    g_settings.advancedMode = GetBool("AdvancedMode", true);
    g_settings.adaptiveQuality = GetBool("AdaptiveQuality", false);

    if (GetInt("FilterGuard", 0) != 0) {
        g_settings.enabled = false;
        g_guardTripped = true;
        SetInt("FilterGuard", 0);
        logg::Write("previous session ended while the filter was active; starting with filters OFF");
    }

    g_settings.exposure = GetFloat("Exposure", 0.0f);
    g_settings.autoExposure = GetBool("AutoExposure", false);
    g_settings.autoExposureStrength = GetFloat("AutoExposureStrength", 0.5f);
    g_settings.autoExposureTarget = GetFloat("AutoExposureTarget", 0.18f);
    g_settings.temperature = GetFloat("Temperature", 0.0f);
    g_settings.colorTempK = GetInt("ColorTempK", 0);
    g_settings.tint = GetFloat("Tint", 0.0f);
    g_settings.brightness = GetFloat("Brightness", 0.0f);
    g_settings.contrast = GetFloat("Contrast", 1.0f);
    g_settings.saturation = GetFloat("Saturation", 1.0f);
    g_settings.gamma = GetFloat("Gamma", 1.0f);
    g_settings.sharpenAmount = GetFloat("SharpenAmount", 0.0f);
    g_settings.sharpenRadius = GetFloat("SharpenRadius", 1.0f);
    g_settings.vignetteStrength = GetFloat("VignetteStrength", 0.0f);
    g_settings.vignetteRadius = GetFloat("VignetteRadius", 1.0f);
    g_settings.vignetteColor[0] = GetFloat("VignetteR", 0.0f);
    g_settings.vignetteColor[1] = GetFloat("VignetteG", 0.0f);
    g_settings.vignetteColor[2] = GetFloat("VignetteB", 0.0f);
    g_settings.vignetteColor[3] = 1.0f;
    g_settings.grainAmount = GetFloat("GrainAmount", 0.0f);
    g_settings.grainFilm = GetBool("GrainFilm", false);
    g_settings.bloomEnabled = GetBool("BloomEnable", false);
    g_settings.bloomThreshold = GetFloat("BloomThreshold", 1.0f);
    g_settings.bloomIntensity = GetFloat("BloomIntensity", 0.5f);
    g_settings.bloomRadius = GetFloat("BloomRadius", 1.0f);
    g_settings.chromaAmount = GetFloat("ChromaAmount", 0.0f);
    g_settings.lensDistortion = GetFloat("LensDistortion", 0.0f);
    g_settings.hdrSun = GetFloat("HdrSun", 0.0f);
    g_settings.hdrSunRadius = GetFloat("HdrSunRadius", 12.0f);
    g_settings.hdrSunThreshold = GetFloat("HdrSunThreshold", 0.75f);
    g_settings.anamorphic = GetFloat("Anamorphic", 0.0f);
    g_settings.halation = GetFloat("Halation", 0.0f);
    g_settings.ditherAmount = GetFloat("DitherAmount", 0.0f);
    g_settings.depthEnabled = GetBool("DepthEnable", false);
    g_settings.depthFog = GetFloat("DepthFog", 0.0f);
    g_settings.depthFogStart = GetFloat("DepthFogStart", 25.0f);
    g_settings.depthFogEnd = GetFloat("DepthFogEnd", 120.0f);
    g_settings.depthSkyTint = GetFloat("DepthSkyTint", 0.0f);
    g_settings.depthReversed = GetBool("DepthReversed", true);
    g_settings.depthNear = GetFloat("DepthNear", 0.10f);
    g_settings.depthFar = GetFloat("DepthFar", 0.0f);
    g_settings.depthDofEnabled = GetBool("DepthDof", false);
    g_settings.depthFocus = GetFloat("DepthFocus", 8.0f);
    g_settings.depthRange = GetFloat("DepthRange", 3.0f);
    g_settings.depthBlur = GetFloat("DepthBlur", 6.0f);
    if (!GetBool("DepthUnitsMetric", false) && depth_settings::LooksLikeLegacyNormalized(g_settings)) {
        depth_settings::SetMetricDefaults(g_settings);
        SetFloat("DepthFogStart", g_settings.depthFogStart);
        SetFloat("DepthFogEnd", g_settings.depthFogEnd);
        SetFloat("DepthFocus", g_settings.depthFocus);
        SetFloat("DepthRange", g_settings.depthRange);
        SetFloat("DepthBlur", g_settings.depthBlur);
        SetFloat("DepthNear", g_settings.depthNear);
        SetFloat("DepthFar", g_settings.depthFar);
    }
    if (!GetBool("DepthUnitsMetric", false))
        SetBool("DepthUnitsMetric", true);

    g_settings.dofEnabled = GetBool("DofEnable", false);
    g_settings.dofStrength = GetFloat("DofStrength", 0.0f);
    g_settings.dofFocusX = GetFloat("DofFocusX", 0.5f);
    g_settings.dofFocusY = GetFloat("DofFocusY", 0.5f);
    g_settings.dofFocusRadius = GetFloat("DofFocusRadius", 0.25f);
    g_settings.dofBlurScale = GetFloat("DofBlurScale", 1.0f);
    g_settings.hdrPaperWhite = GetGameFloat("HdrPaperWhite", GetFloat("HdrPaperWhite", 203.0f));
    g_settings.hdrPeakNits = GetGameFloat("HdrPeakNits", GetFloat("HdrPeakNits", 1000.0f));
    g_settings.hdrBlack = GetFloat("HdrBlack", 0.0f);
    g_settings.hdrLocal = GetFloat("HdrLocal", 0.0f);
    g_settings.hdrLocalRadius = GetFloat("HdrLocalRadius", 4.0f);
    g_settings.hdrMode = GetInt("HdrMode", GetBool("AutoHdr", false) ? 2 : 0);
    g_settings.hdrWorkMode = GetInt("HdrWorkMode", 0);
    if (g_settings.hdrMode < 0 || g_settings.hdrMode > 3)
        g_settings.hdrMode = 0;
    g_settings.hdrContainer = GetInt("HdrContainer", 0);
    if (g_settings.hdrContainer < 0 || g_settings.hdrContainer > 2)
        g_settings.hdrContainer = 0;
    g_settings.autoHdrStrength = GetFloat("AutoHdrStrength", 0.5f);
    g_settings.autoHdrTarget = GetFloat("AutoHdrTarget", 0.18f);
    g_settings.hdrBoost = GetFloat("HdrBoost", 1.5f);
    g_settings.gamutMap = GetFloat("GamutMap", 1.0f);
    g_settings.gamutExpand = GetFloat("GamutExpand", 0.0f);
    g_settings.hudProtectEnabled = GetBool("HudProtectEnable", true);
    g_settings.hudProtect = GetFloat("HudProtect", 0.85f);
    g_settings.hudMargin = GetFloat("HudMargin", 0.05f);
    g_settings.hudGradeEdges = GetBool("HudGradeEdges", false);
    g_settings.hudHalfRes = GetBool("HudHalfRes", true);
    g_settings.debugView = GetInt("DebugView", 0);
    g_settings.hudDebug = GetBool("HudDebug", g_settings.debugView == 1);
    if (g_settings.debugView == 0 && g_settings.hudDebug)
        g_settings.debugView = 1;
    if (g_settings.debugView < 0 || g_settings.debugView > 3)
        g_settings.debugView = 0;

    g_settings.advancedColor = GetBool("AdvancedColor", false);
    g_settings.lggLift[0] = GetFloat("LggLiftR", 0.0f);
    g_settings.lggLift[1] = GetFloat("LggLiftG", 0.0f);
    g_settings.lggLift[2] = GetFloat("LggLiftB", 0.0f);
    g_settings.lggGamma[0] = GetFloat("LggGammaR", 1.0f);
    g_settings.lggGamma[1] = GetFloat("LggGammaG", 1.0f);
    g_settings.lggGamma[2] = GetFloat("LggGammaB", 1.0f);
    g_settings.lggGain[0] = GetFloat("LggGainR", 1.0f);
    g_settings.lggGain[1] = GetFloat("LggGainG", 1.0f);
    g_settings.lggGain[2] = GetFloat("LggGainB", 1.0f);
    g_settings.levelBlack = GetFloat("LevelBlack", 0.0f);
    g_settings.levelWhite = GetFloat("LevelWhite", 1.0f);
    g_settings.levelMid = GetFloat("LevelMid", 1.0f);
    g_settings.toneCurve = GetInt("ToneCurve", 8);
    g_settings.curveStrength = GetFloat("CurveStrength", 1.0f);
    g_settings.highlights = GetFloat("Highlights", 0.0f);
    g_settings.shadows = GetFloat("Shadows", 0.0f);
    g_settings.midtoneContrast = GetFloat("MidtoneContrast", 1.0f);
    g_settings.hueShift = GetFloat("HueShift", 0.0f);
    g_settings.renoDrtMidGray = GetFloat("RenoDrtMidGray", 0.18f);
    g_settings.renoDrtDechroma = GetFloat("RenoDrtDechroma", 0.0f);
    g_settings.renoDrtFlare = GetFloat("RenoDrtFlare", 0.0f);
    g_settings.renoDrtHueCorrection = GetFloat("RenoDrtHueCorrection", 1.0f);
    g_settings.renoDrtScaling = GetInt("RenoDrtScaling", 0);
    g_settings.renoDrtWhiteClip = GetFloat("RenoDrtWhiteClip", 0.0f);
    g_settings.renoDrtToneMap = GetInt("RenoDrtToneMap", 0);
    g_settings.renoDrtHueMethod = GetInt("RenoDrtHueMethod", 0);
    g_settings.clarity = GetFloat("Clarity", 0.0f);
    g_settings.clarityRadius = GetFloat("ClarityRadius", 2.0f);
    g_settings.debandEnabled = GetBool("DebandEnable", false);
    g_settings.debandThreshold = GetFloat("DebandThreshold", 0.02f);
    g_settings.debandRadius = GetFloat("DebandRadius", 1.0f);
    g_settings.casEnabled = GetBool("CasEnable", true);
    g_settings.vibranceMode = GetBool("VibranceMode", false);
    g_settings.multiScaleBloom = GetBool("MultiScaleBloom", true);
    g_settings.srgbInput = GetBool("SrgbInput", false);
    g_settings.fgDedup = GetBool("FgDedup", true);
    g_settings.filterFgOutput = GetBool("FilterFgOutput", false);
    g_settings.autoApplyPreset = GetBool("AutoApplyPreset", false);
    g_settings.internalFp16 = GetBool("InternalFp16", true);
    g_settings.shaderDump = GetBool("ShaderDump", false);
    g_settings.shaderHotReload = GetBool("ShaderHotReload", false);
    g_settings.hdrHistogram = GetBool("HdrHistogram", false);
    g_settings.forceFilter = GetBool("ForceFilter", false);
    g_settings.gpuTiming = GetBool("GpuTiming", false);
    g_settings.perfLog = GetBool("PerfLog", false);
    g_settings.bloomDownscale = GetInt("BloomDownscale", 2);
    g_settings.bloomCompact = GetBool("BloomCompact", true);
    g_settings.internalLutMode = GetInt("InternalLutMode", 0);
    g_settings.fgMode = GetInt("FgMode", 0);
    g_settings.gpuBudgetMode = GetInt("GpuBudgetMode", 0);
    g_settings.lightweightShaders = GetBool("LightweightShaders", true);
    GetString("LutPath", g_settings.lutPath, sizeof(g_settings.lutPath), "");
    g_settings.lutInterp = GetInt("LutInterp", 1);
    g_settings.lutStrength = GetFloat("LutStrength", 1.0f);
    g_settings.lutBrightness = GetFloat("LutBrightness", 1.0f);
    g_settings.lutSpace = GetInt("LutSpace", 2);
    g_settings.language = GetInt("Language", 0);
    if (g_settings.language < 0 || g_settings.language > 4)
        g_settings.language = 0;
    GetString("CjkFontPath", g_settings.cjkFontPath, sizeof(g_settings.cjkFontPath), "");

    if (g_settings.autoApplyPreset) {
        char presetName[64] = {};
        GetGameString("Preset", presetName, sizeof(presetName), "");
        const int idx = preset_store::Find(presetName);
        if (const auto* entry = preset_store::Get(idx))
            ApplyPresetValues(entry->values, false);
    }

    auto clamp = [](float v, float lo, float hi) {
        if (!(v == v))
            return lo;
        return v < lo ? lo : (v > hi ? hi : v);
    };
    g_settings.exposure = clamp(g_settings.exposure, -3.0f, 3.0f);
    g_settings.imageQuality = std::max(0, std::min(3, g_settings.imageQuality));
    g_settings.autoExposureStrength = clamp(g_settings.autoExposureStrength, 0.0f, 1.0f);
    g_settings.autoExposureTarget = clamp(g_settings.autoExposureTarget, 0.05f, 0.50f);
    g_settings.temperature = clamp(g_settings.temperature, -1.0f, 1.0f);
    g_settings.colorTempK = std::max(0, std::min(15000, g_settings.colorTempK));
    g_settings.tint = clamp(g_settings.tint, -1.0f, 1.0f);
    g_settings.brightness = clamp(g_settings.brightness, -1.0f, 1.0f);
    g_settings.contrast = clamp(g_settings.contrast, 0.0f, 2.0f);
    g_settings.saturation = clamp(g_settings.saturation, 0.0f, 2.0f);
    g_settings.gamma = clamp(g_settings.gamma, 0.5f, 2.0f);
    g_settings.sharpenAmount = clamp(g_settings.sharpenAmount, 0.0f, 5.0f);
    g_settings.sharpenRadius = clamp(g_settings.sharpenRadius, 0.5f, 3.0f);
    g_settings.vignetteStrength = clamp(g_settings.vignetteStrength, 0.0f, 1.0f);
    g_settings.vignetteRadius = clamp(g_settings.vignetteRadius, 0.2f, 1.5f);
    for (int i = 0; i < 3; ++i)
        g_settings.vignetteColor[i] = clamp(g_settings.vignetteColor[i], 0.0f, 1.0f);
    g_settings.grainAmount = clamp(g_settings.grainAmount, 0.0f, 0.5f);
    g_settings.bloomThreshold = clamp(g_settings.bloomThreshold, 0.5f, 3.0f);
    g_settings.bloomIntensity = clamp(g_settings.bloomIntensity, 0.0f, 1.5f);
    g_settings.bloomRadius = clamp(g_settings.bloomRadius, 0.5f, 3.0f);
    g_settings.chromaAmount = clamp(g_settings.chromaAmount, 0.0f, 1.0f);
    g_settings.lensDistortion = clamp(g_settings.lensDistortion, -1.0f, 1.0f);
    g_settings.hdrSun = clamp(g_settings.hdrSun, 0.0f, 1.0f);
    g_settings.hdrSunRadius = clamp(g_settings.hdrSunRadius, 1.0f, 32.0f);
    g_settings.hdrSunThreshold = clamp(g_settings.hdrSunThreshold, 0.05f, 1.0f);
    g_settings.anamorphic = clamp(g_settings.anamorphic, 0.0f, 1.0f);
    g_settings.halation = clamp(g_settings.halation, 0.0f, 1.0f);
    g_settings.ditherAmount = clamp(g_settings.ditherAmount, 0.0f, 0.004f);
    depth_settings::Clamp(g_settings);
    g_settings.dofStrength = clamp(g_settings.dofStrength, 0.0f, 1.0f);
    g_settings.dofFocusX = clamp(g_settings.dofFocusX, 0.0f, 1.0f);
    g_settings.dofFocusY = clamp(g_settings.dofFocusY, 0.0f, 1.0f);
    g_settings.dofFocusRadius = clamp(g_settings.dofFocusRadius, 0.02f, 0.8f);
    g_settings.dofBlurScale = clamp(g_settings.dofBlurScale, 0.2f, 4.0f);
    g_settings.hdrPaperWhite = clamp(g_settings.hdrPaperWhite, 100.0f, 500.0f);
    g_settings.hdrPeakNits = clamp(g_settings.hdrPeakNits, 0.0f, 4000.0f);
    g_settings.hdrBlack = clamp(g_settings.hdrBlack, 0.0f, 0.1f);
    g_settings.hdrLocal = clamp(g_settings.hdrLocal, 0.0f, 1.0f);
    g_settings.hdrLocalRadius = clamp(g_settings.hdrLocalRadius, 1.0f, 16.0f);
    g_settings.autoHdrStrength = clamp(g_settings.autoHdrStrength, 0.0f, 1.0f);
    g_settings.autoHdrTarget = clamp(g_settings.autoHdrTarget, 0.10f, 0.30f);
    g_settings.hdrBoost = clamp(g_settings.hdrBoost, 1.0f, 4.0f);
    g_settings.hdrContainer = std::max(0, std::min(2, g_settings.hdrContainer));
    if (g_settings.bloomDownscale != 4 && g_settings.bloomDownscale != 8)
        g_settings.bloomDownscale = 2;
    g_settings.internalLutMode = std::max(0, std::min(2, g_settings.internalLutMode));
    g_settings.fgMode = std::max(0, std::min(2, g_settings.fgMode));
    g_settings.gpuBudgetMode = std::max(0, std::min(5, g_settings.gpuBudgetMode));
    g_settings.effectiveLowHudMask = false;
    g_settings.effectiveBudgetStep = 0;
    g_settings.effectiveBakedGrade = false;
    g_settings.gamutMap = clamp(g_settings.gamutMap, 0.0f, 1.0f);
    g_settings.gamutExpand = clamp(g_settings.gamutExpand, 0.0f, 1.0f);
    g_settings.hudProtect = clamp(g_settings.hudProtect, 0.0f, 1.0f);
    g_settings.hudMargin = clamp(g_settings.hudMargin, 0.0f, 0.25f);
    for (int i = 0; i < 3; ++i) {
        g_settings.lggLift[i] = clamp(g_settings.lggLift[i], -0.5f, 0.5f);
        g_settings.lggGamma[i] = clamp(g_settings.lggGamma[i], 0.2f, 3.0f);
        g_settings.lggGain[i] = clamp(g_settings.lggGain[i], 0.0f, 2.0f);
    }
    g_settings.levelBlack = clamp(g_settings.levelBlack, 0.0f, 0.5f);
    g_settings.levelWhite = clamp(g_settings.levelWhite, 0.5f, 2.0f);
    g_settings.levelMid = clamp(g_settings.levelMid, 0.2f, 3.0f);
    if (g_settings.toneCurve < 0 || g_settings.toneCurve > 8)
        g_settings.toneCurve = 8;
    g_settings.curveStrength = clamp(g_settings.curveStrength, 0.0f, 1.0f);
    g_settings.highlights = clamp(g_settings.highlights, -1.0f, 1.0f);
    g_settings.shadows = clamp(g_settings.shadows, -1.0f, 1.0f);
    g_settings.midtoneContrast = clamp(g_settings.midtoneContrast, 0.5f, 1.5f);
    g_settings.hueShift = clamp(g_settings.hueShift, -1.0f, 1.0f);
    g_settings.renoDrtMidGray = clamp(g_settings.renoDrtMidGray, 0.05f, 0.35f);
    g_settings.renoDrtDechroma = clamp(g_settings.renoDrtDechroma, 0.0f, 1.0f);
    g_settings.renoDrtFlare = clamp(g_settings.renoDrtFlare, 0.0f, 0.3f);
    g_settings.renoDrtHueCorrection = clamp(g_settings.renoDrtHueCorrection, 0.0f, 1.0f);
    if (g_settings.renoDrtScaling < 0 || g_settings.renoDrtScaling > 1)
        g_settings.renoDrtScaling = 0;
    g_settings.renoDrtWhiteClip = clamp(g_settings.renoDrtWhiteClip, 0.0f, 16.0f);
    if (g_settings.renoDrtToneMap < 0 || g_settings.renoDrtToneMap > 2)
        g_settings.renoDrtToneMap = 0;
    if (g_settings.renoDrtHueMethod < 0 || g_settings.renoDrtHueMethod > 1)
        g_settings.renoDrtHueMethod = 0;
    g_settings.clarity = clamp(g_settings.clarity, 0.0f, 1.0f);
    g_settings.clarityRadius = clamp(g_settings.clarityRadius, 1.0f, 8.0f);
    g_settings.debandThreshold = clamp(g_settings.debandThreshold, 0.0f, 0.2f);
    g_settings.debandRadius = clamp(g_settings.debandRadius, 1.0f, 4.0f);
    if (g_settings.lutInterp < 0 || g_settings.lutInterp > 1)
        g_settings.lutInterp = 1;
    g_settings.lutStrength = clamp(g_settings.lutStrength, 0.0f, 1.0f);
    g_settings.lutBrightness = clamp(g_settings.lutBrightness, 0.0f, 2.0f);
    if (g_settings.lutSpace < 0 || g_settings.lutSpace > 2)
        g_settings.lutSpace = 2;

    if (g_settings.lutPath[0]) {
        char err[512] = { 0 };
        if (filter::LoadLutFromFile(g_settings.lutPath, err, sizeof(err))) {
            menu::SetStatus("3D LUT 已加载");
        } else {
            char buf[640];
            snprintf(buf, sizeof(buf), "3D LUT 加载失败：%s", err);
            menu::SetStatus(buf);
        }
    }
}

void SaveSettingsToIni()
{
    using namespace cfx::settings;
    SetBool("Enable", g_settings.enabled);
    SetInt("ImageQuality", g_settings.imageQuality);
    SetBool("AdvancedMode", g_settings.advancedMode);
    SetBool("AdaptiveQuality", g_settings.adaptiveQuality);
    SetFloat("Exposure", g_settings.exposure);
    SetBool("AutoExposure", g_settings.autoExposure);
    SetFloat("AutoExposureStrength", g_settings.autoExposureStrength);
    SetFloat("AutoExposureTarget", g_settings.autoExposureTarget);
    SetFloat("Temperature", g_settings.temperature);
    SetInt("ColorTempK", g_settings.colorTempK);
    SetFloat("Tint", g_settings.tint);
    SetFloat("Brightness", g_settings.brightness);
    SetFloat("Contrast", g_settings.contrast);
    SetFloat("Saturation", g_settings.saturation);
    SetFloat("Gamma", g_settings.gamma);
    SetFloat("SharpenAmount", g_settings.sharpenAmount);
    SetFloat("SharpenRadius", g_settings.sharpenRadius);
    SetFloat("VignetteStrength", g_settings.vignetteStrength);
    SetFloat("VignetteRadius", g_settings.vignetteRadius);
    SetFloat("VignetteR", g_settings.vignetteColor[0]);
    SetFloat("VignetteG", g_settings.vignetteColor[1]);
    SetFloat("VignetteB", g_settings.vignetteColor[2]);
    SetFloat("GrainAmount", g_settings.grainAmount);
    SetBool("GrainFilm", g_settings.grainFilm);
    SetBool("BloomEnable", g_settings.bloomEnabled);
    SetFloat("BloomThreshold", g_settings.bloomThreshold);
    SetFloat("BloomIntensity", g_settings.bloomIntensity);
    SetFloat("BloomRadius", g_settings.bloomRadius);
    SetFloat("ChromaAmount", g_settings.chromaAmount);
    SetFloat("LensDistortion", g_settings.lensDistortion);
    SetFloat("HdrSun", g_settings.hdrSun);
    SetFloat("HdrSunRadius", g_settings.hdrSunRadius);
    SetFloat("HdrSunThreshold", g_settings.hdrSunThreshold);
    SetFloat("Anamorphic", g_settings.anamorphic);
    SetFloat("Halation", g_settings.halation);
    SetFloat("DitherAmount", g_settings.ditherAmount);
    SetBool("DepthEnable", g_settings.depthEnabled);
    SetFloat("DepthFog", g_settings.depthFog);
    SetFloat("DepthFogStart", g_settings.depthFogStart);
    SetFloat("DepthFogEnd", g_settings.depthFogEnd);
    SetFloat("DepthSkyTint", g_settings.depthSkyTint);
    SetBool("DepthReversed", g_settings.depthReversed);
    SetFloat("DepthNear", g_settings.depthNear);
    SetFloat("DepthFar", g_settings.depthFar);
    SetBool("DepthDof", g_settings.depthDofEnabled);
    SetFloat("DepthFocus", g_settings.depthFocus);
    SetFloat("DepthRange", g_settings.depthRange);
    SetFloat("DepthBlur", g_settings.depthBlur);
    SetBool("DepthUnitsMetric", true);
    SetBool("DofEnable", g_settings.dofEnabled);
    SetFloat("DofStrength", g_settings.dofStrength);
    SetFloat("DofFocusX", g_settings.dofFocusX);
    SetFloat("DofFocusY", g_settings.dofFocusY);
    SetFloat("DofFocusRadius", g_settings.dofFocusRadius);
    SetFloat("DofBlurScale", g_settings.dofBlurScale);
    SetFloat("HdrPaperWhite", g_settings.hdrPaperWhite);
    SetFloat("HdrPeakNits", g_settings.hdrPeakNits);
    SetFloat("HdrBlack", g_settings.hdrBlack);
    SetFloat("HdrLocal", g_settings.hdrLocal);
    SetFloat("HdrLocalRadius", g_settings.hdrLocalRadius);
    SetInt("HdrMode", g_settings.hdrMode);
    SetInt("HdrWorkMode", g_settings.hdrWorkMode);
    SetInt("HdrContainer", g_settings.hdrContainer);
    SetBool("AutoHdr", g_settings.hdrMode == 2);
    SetFloat("AutoHdrStrength", g_settings.autoHdrStrength);
    SetFloat("AutoHdrTarget", g_settings.autoHdrTarget);
    SetFloat("HdrBoost", g_settings.hdrBoost);
    SetFloat("GamutMap", g_settings.gamutMap);
    SetFloat("GamutExpand", g_settings.gamutExpand);
    SetBool("HudProtectEnable", g_settings.hudProtectEnabled);
    SetFloat("HudProtect", g_settings.hudProtect);
    SetFloat("HudMargin", g_settings.hudMargin);
    SetBool("HudGradeEdges", g_settings.hudGradeEdges);
    SetBool("HudHalfRes", g_settings.hudHalfRes);
    SetInt("DebugView", g_settings.debugView);
    SetBool("HudDebug", g_settings.debugView == 1 || g_settings.hudDebug);
    SetBool("AdvancedColor", g_settings.advancedColor);
    SetFloat("LggLiftR", g_settings.lggLift[0]);
    SetFloat("LggLiftG", g_settings.lggLift[1]);
    SetFloat("LggLiftB", g_settings.lggLift[2]);
    SetFloat("LggGammaR", g_settings.lggGamma[0]);
    SetFloat("LggGammaG", g_settings.lggGamma[1]);
    SetFloat("LggGammaB", g_settings.lggGamma[2]);
    SetFloat("LggGainR", g_settings.lggGain[0]);
    SetFloat("LggGainG", g_settings.lggGain[1]);
    SetFloat("LggGainB", g_settings.lggGain[2]);
    SetFloat("LevelBlack", g_settings.levelBlack);
    SetFloat("LevelWhite", g_settings.levelWhite);
    SetFloat("LevelMid", g_settings.levelMid);
    SetInt("ToneCurve", g_settings.toneCurve);
    SetFloat("CurveStrength", g_settings.curveStrength);
    SetFloat("Highlights", g_settings.highlights);
    SetFloat("Shadows", g_settings.shadows);
    SetFloat("MidtoneContrast", g_settings.midtoneContrast);
    SetFloat("HueShift", g_settings.hueShift);
    SetFloat("RenoDrtMidGray", g_settings.renoDrtMidGray);
    SetFloat("RenoDrtDechroma", g_settings.renoDrtDechroma);
    SetFloat("RenoDrtFlare", g_settings.renoDrtFlare);
    SetFloat("RenoDrtHueCorrection", g_settings.renoDrtHueCorrection);
    SetInt("RenoDrtScaling", g_settings.renoDrtScaling);
    SetFloat("RenoDrtWhiteClip", g_settings.renoDrtWhiteClip);
    SetInt("RenoDrtToneMap", g_settings.renoDrtToneMap);
    SetInt("RenoDrtHueMethod", g_settings.renoDrtHueMethod);
    SetFloat("Clarity", g_settings.clarity);
    SetFloat("ClarityRadius", g_settings.clarityRadius);
    SetBool("DebandEnable", g_settings.debandEnabled);
    SetFloat("DebandThreshold", g_settings.debandThreshold);
    SetFloat("DebandRadius", g_settings.debandRadius);
    SetBool("CasEnable", g_settings.casEnabled);
    SetBool("VibranceMode", g_settings.vibranceMode);
    SetBool("MultiScaleBloom", g_settings.multiScaleBloom);
    SetBool("SrgbInput", g_settings.srgbInput);
    SetBool("FgDedup", g_settings.fgDedup);
    SetBool("FilterFgOutput", g_settings.filterFgOutput);
    SetBool("AutoApplyPreset", g_settings.autoApplyPreset);
    SetBool("InternalFp16", g_settings.internalFp16);
    SetBool("ShaderDump", g_settings.shaderDump);
    SetBool("ShaderHotReload", g_settings.shaderHotReload);
    SetBool("HdrHistogram", g_settings.hdrHistogram);
    SetBool("ForceFilter", g_settings.forceFilter);
    SetBool("GpuTiming", g_settings.gpuTiming);
    SetBool("PerfLog", g_settings.perfLog);
    SetInt("BloomDownscale", g_settings.bloomDownscale);
    SetBool("BloomCompact", g_settings.bloomCompact);
    SetInt("InternalLutMode", g_settings.internalLutMode);
    SetInt("FgMode", g_settings.fgMode);
    SetInt("GpuBudgetMode", g_settings.gpuBudgetMode);
    SetBool("LightweightShaders", g_settings.lightweightShaders);
    SetString("LutPath", g_settings.lutPath);
    SetInt("LutInterp", g_settings.lutInterp);
    SetFloat("LutStrength", g_settings.lutStrength);
    SetFloat("LutBrightness", g_settings.lutBrightness);
    SetInt("LutSpace", g_settings.lutSpace);
    SetInt("Language", g_settings.language);
    SetString("CjkFontPath", g_settings.cjkFontPath);
    settings::Save();
}

void ResetToDefaults()
{
    CancelPresetTransition();
    g_guardTripped = false;
    const bool keepEnabled = g_settings.enabled;
    const int language = g_settings.language;
    const bool advancedMode = g_settings.advancedMode;
    const bool adaptiveQuality = g_settings.adaptiveQuality;
    char cjkFont[sizeof(g_settings.cjkFontPath)];
    std::memcpy(cjkFont, g_settings.cjkFontPath, sizeof(cjkFont));
    g_settings = Settings();
    g_settings.enabled = keepEnabled;
    g_settings.language = language;
    g_settings.advancedMode = advancedMode;
    g_settings.adaptiveQuality = adaptiveQuality;
    std::memcpy(g_settings.cjkFontPath, cjkFont, sizeof(g_settings.cjkFontPath));
    SaveSettingsToIni();
    ResetAutoExposure();
    ResetGpuBudgetState();
    ClearLut();
    g_settings.lutPath[0] = '\0';
    settings::SetString("LutPath", g_settings.lutPath);
}

void ApplyStylePreset(StylePreset style)
{
    CancelPresetTransition();
    g_guardTripped = false;

    const int language = g_settings.language;
    const bool autoApply = g_settings.autoApplyPreset;
    const bool advancedMode = g_settings.advancedMode;
    const bool adaptiveQuality = g_settings.adaptiveQuality;
    char cjkFont[sizeof(g_settings.cjkFontPath)];
    std::memcpy(cjkFont, g_settings.cjkFontPath, sizeof(cjkFont));
    g_settings = Settings();
    g_settings.language = language;
    g_settings.autoApplyPreset = autoApply;
    g_settings.advancedMode = advancedMode;
    g_settings.adaptiveQuality = adaptiveQuality;
    std::memcpy(g_settings.cjkFontPath, cjkFont, sizeof(g_settings.cjkFontPath));

    if (style == StylePreset::Original) {
        g_settings.enabled = false;
    } else if (style == StylePreset::Enhanced) {
        g_settings.enabled = true;
        g_settings.hdrMode = 0;
        g_settings.toneCurve = 8;
        g_settings.curveStrength = 1.0f;
        g_settings.gamutMap = 1.0f;
        g_settings.hdrPaperWhite = 203.0f;
        g_settings.hdrPeakNits = 0.0f;
        g_settings.contrast = 1.15f;
        g_settings.saturation = 1.10f;
        g_settings.highlights = 0.05f;
        g_settings.sharpenAmount = 0.20f;
        g_settings.casEnabled = true;
        g_settings.bloomEnabled = true;
        g_settings.bloomThreshold = 1.0f;
        g_settings.bloomIntensity = 0.25f;
        g_settings.grainAmount = 0.012f;
        g_settings.grainFilm = true;
    } else if (style == StylePreset::HdrStyle) {
        g_settings.enabled = true;
        g_settings.hdrMode = 2;
        g_settings.autoHdrStrength = 0.5f;
        g_settings.autoHdrTarget = 0.18f;
        g_settings.hdrBoost = 2.0f;
        g_settings.hdrPaperWhite = 203.0f;
        g_settings.hdrPeakNits = 0.0f;
        g_settings.toneCurve = 8;
        g_settings.curveStrength = 1.0f;
        g_settings.gamutMap = 1.0f;
        g_settings.contrast = 1.05f;
        g_settings.saturation = 1.05f;
        g_settings.highlights = 0.10f;
        g_settings.sharpenAmount = 0.15f;
        g_settings.casEnabled = true;
        g_settings.bloomEnabled = true;
        g_settings.bloomThreshold = 1.0f;
        g_settings.bloomIntensity = 0.20f;
        g_settings.grainAmount = 0.008f;
        g_settings.grainFilm = true;
    } else if (style == StylePreset::Cinematic) {
        g_settings.enabled = true;
        g_settings.hdrMode = 0;
        g_settings.toneCurve = 8;
        g_settings.curveStrength = 1.0f;
        g_settings.gamutMap = 1.0f;
        g_settings.gamutExpand = 0.15f;
        g_settings.contrast = 1.20f;
        g_settings.saturation = 0.90f;
        g_settings.highlights = 0.10f;
        g_settings.shadows = -0.05f;
        g_settings.sharpenAmount = 0.15f;
        g_settings.casEnabled = true;
        g_settings.bloomEnabled = true;
        g_settings.bloomThreshold = 0.90f;
        g_settings.bloomIntensity = 0.35f;
        g_settings.grainAmount = 0.025f;
        g_settings.grainFilm = true;
        g_settings.vignetteStrength = 0.25f;
        g_settings.chromaAmount = 0.15f;
        g_settings.lensDistortion = 0.12f;
        g_settings.hdrSun = 0.15f;
        g_settings.hdrSunRadius = 16.0f;
        g_settings.hdrSunThreshold = 0.70f;
        g_settings.anamorphic = 0.20f;
        g_settings.halation = 0.15f;
    } else if (style == StylePreset::Anime) {
        g_settings.enabled = true;
        g_settings.hdrMode = 0;
        g_settings.toneCurve = 8;
        g_settings.curveStrength = 1.0f;
        g_settings.gamutMap = 1.0f;
        g_settings.gamutExpand = 0.25f;
        g_settings.contrast = 1.10f;
        g_settings.saturation = 1.25f;
        g_settings.highlights = 0.05f;
        g_settings.sharpenAmount = 0.35f;
        g_settings.sharpenRadius = 0.75f;
        g_settings.casEnabled = true;
        g_settings.clarity = 0.15f;
        g_settings.bloomEnabled = true;
        g_settings.bloomThreshold = 1.0f;
        g_settings.bloomIntensity = 0.20f;
        g_settings.chromaAmount = 0.05f;
    } else if (style == StylePreset::Performance) {
        g_settings.enabled = true;
        g_settings.hdrMode = 0;
        g_settings.toneCurve = 0;
        g_settings.gamutMap = 0.0f;
        g_settings.hudProtectEnabled = false;
        g_settings.sharpenAmount = 0.20f;
        g_settings.casEnabled = true;
        g_settings.bloomEnabled = false;
        g_settings.grainAmount = 0.0f;
        g_settings.chromaAmount = 0.0f;
        g_settings.lensDistortion = 0.0f;
        g_settings.hdrSun = 0.0f;
        g_settings.anamorphic = 0.0f;
        g_settings.halation = 0.0f;
    }

    SaveSettingsToIni();
    ResetAutoExposure();
    if (!g_settings.lutPath[0]) {
        ClearLut();
        settings::SetString("LutPath", g_settings.lutPath);
    }
}

bool GuardTripped() { return g_guardTripped; }
void ClearGuardTripped() { g_guardTripped = false; }

void NotifyFilteredFrame()
{
    g_pipelineFailed.store(false, std::memory_order_relaxed);
    g_lastFilteredTick.store(GetTickCount64(), std::memory_order_relaxed);
}

void NotifyPipelineFailed() { g_pipelineFailed.store(true, std::memory_order_relaxed); }
void ClearPipelineFailed() { g_pipelineFailed.store(false, std::memory_order_relaxed); }
bool CompareActive() { return g_compareActive.load(std::memory_order_relaxed); }
void SetCompareActive(bool active) { g_compareActive.store(active, std::memory_order_relaxed); }

void CapturePreset(Preset& out)
{
    out.name = i18n::Key::PresetPick;
    out.exposure = g_settings.exposure;
    out.temperature = g_settings.temperature;
    out.tint = g_settings.tint;
    out.brightness = g_settings.brightness;
    out.contrast = g_settings.contrast;
    out.saturation = g_settings.saturation;
    out.gamma = g_settings.gamma;
    out.sharpen = g_settings.sharpenAmount;
    out.vignette = g_settings.vignetteStrength;
    out.grain = g_settings.grainAmount;
    out.highlights = g_settings.highlights;
    out.shadows = g_settings.shadows;
    out.midtoneContrast = g_settings.midtoneContrast;
    out.hueShift = g_settings.hueShift;
}

void ApplyPresetValues(const Preset& p, bool persist)
{
    g_settings.exposure = p.exposure;
    g_settings.temperature = p.temperature;
    g_settings.colorTempK = 0;
    g_settings.tint = p.tint;
    g_settings.brightness = p.brightness;
    g_settings.contrast = p.contrast;
    g_settings.saturation = p.saturation;
    g_settings.gamma = p.gamma;
    g_settings.sharpenAmount = p.sharpen;
    g_settings.vignetteStrength = p.vignette;
    g_settings.grainAmount = p.grain;
    g_settings.highlights = p.highlights;
    g_settings.shadows = p.shadows;
    g_settings.midtoneContrast = p.midtoneContrast;
    g_settings.hueShift = p.hueShift;
    if (persist) {
        settings::SetFloat("Exposure", p.exposure);
        settings::SetFloat("Temperature", p.temperature);
        settings::SetInt("ColorTempK", 0);
        settings::SetFloat("Tint", p.tint);
        settings::SetFloat("Brightness", p.brightness);
        settings::SetFloat("Contrast", p.contrast);
        settings::SetFloat("Saturation", p.saturation);
        settings::SetFloat("Gamma", p.gamma);
        settings::SetFloat("SharpenAmount", p.sharpen);
        settings::SetFloat("VignetteStrength", p.vignette);
        settings::SetFloat("GrainAmount", p.grain);
        settings::SetFloat("Highlights", p.highlights);
        settings::SetFloat("Shadows", p.shadows);
        settings::SetFloat("MidtoneContrast", p.midtoneContrast);
        settings::SetFloat("HueShift", p.hueShift);
        settings::Save();
    }
}

void SaveCustomPreset()
{
    using namespace settings;
    SetFloat("CustomExposure", g_settings.exposure);
    SetFloat("CustomTemperature", g_settings.temperature);
    SetFloat("CustomTint", g_settings.tint);
    SetFloat("CustomBrightness", g_settings.brightness);
    SetFloat("CustomContrast", g_settings.contrast);
    SetFloat("CustomSaturation", g_settings.saturation);
    SetFloat("CustomGamma", g_settings.gamma);
    SetFloat("CustomSharpen", g_settings.sharpenAmount);
    SetFloat("CustomVignette", g_settings.vignetteStrength);
    SetFloat("CustomGrain", g_settings.grainAmount);
    SetFloat("CustomHighlights", g_settings.highlights);
    SetFloat("CustomShadows", g_settings.shadows);
    SetFloat("CustomMidtoneContrast", g_settings.midtoneContrast);
    SetFloat("CustomHueShift", g_settings.hueShift);
    SetBool("CustomSaved", true);
}

bool LoadCustomPreset(Preset& out)
{
    using namespace settings;
    auto clamp = [](float v, float lo, float hi) {
        if (!(v == v))
            return lo;
        return v < lo ? lo : (v > hi ? hi : v);
    };
    out.name = i18n::Key::PresetCustom;
    out.exposure = clamp(GetFloat("CustomExposure", g_settings.exposure), -3.0f, 3.0f);
    out.temperature = clamp(GetFloat("CustomTemperature", g_settings.temperature), -1.0f, 1.0f);
    out.tint = clamp(GetFloat("CustomTint", g_settings.tint), -1.0f, 1.0f);
    out.brightness = clamp(GetFloat("CustomBrightness", g_settings.brightness), -1.0f, 1.0f);
    out.contrast = clamp(GetFloat("CustomContrast", g_settings.contrast), 0.0f, 2.0f);
    out.saturation = clamp(GetFloat("CustomSaturation", g_settings.saturation), 0.0f, 2.0f);
    out.gamma = clamp(GetFloat("CustomGamma", g_settings.gamma), 0.5f, 2.0f);
    out.sharpen = clamp(GetFloat("CustomSharpen", g_settings.sharpenAmount), 0.0f, 5.0f);
    out.vignette = clamp(GetFloat("CustomVignette", g_settings.vignetteStrength), 0.0f, 1.0f);
    out.grain = clamp(GetFloat("CustomGrain", g_settings.grainAmount), 0.0f, 0.5f);
    out.highlights = clamp(GetFloat("CustomHighlights", 0.0f), -1.0f, 1.0f);
    out.shadows = clamp(GetFloat("CustomShadows", 0.0f), -1.0f, 1.0f);
    out.midtoneContrast = clamp(GetFloat("CustomMidtoneContrast", 1.0f), 0.5f, 1.5f);
    out.hueShift = clamp(GetFloat("CustomHueShift", 0.0f), -1.0f, 1.0f);
    return GetBool("CustomSaved", false);
}

RuntimeState RuntimeStatus()
{
    if (!g_settings.enabled)
        return RuntimeState::Disabled;
    if (g_compareActive.load(std::memory_order_relaxed))
        return RuntimeState::Comparing;
    if (!shaders::NeedsFilter(g_settings))
        return RuntimeState::Passthrough;
    if (g_pipelineFailed.load(std::memory_order_relaxed))
        return RuntimeState::PipelineFailed;

    const unsigned long long last = g_lastFilteredTick.load(std::memory_order_relaxed);
    if (last != 0 && GetTickCount64() - last <= 3000)
        return RuntimeState::Running;
    return RuntimeState::WaitingForFirstFrame;
}

} // namespace filter
} // namespace cfx
