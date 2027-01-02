// CameraFilters - shared filter settings and renderer abstraction.
//
// Renderers (D3D11 / D3D12 / Vulkan) all read g_settings and implement the
// Renderer interface below; the hook layer picks the right one based on the
// device behind the swapchain and calls ApplyAndDrawMenu() before Present.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <map>
#include <string>
#include <vector>

#include "presets.h"

struct IDXGISwapChain;

namespace cfx {

enum class RenderApi {
    None = 0,
    D3D11 = 1,
    D3D12 = 2,
    Vulkan = 3,
};

struct Settings {
    bool enabled = true;

    // One-slider image-quality stack. 0 = off, 1 = performance, 2 = balanced,
    // 3 = quality. It raises effect minimums in FillCB without overwriting the
    // user's individual sliders.
    int imageQuality = 0;

    // Menu UI preference: false = beginner layout, true = full controls.
    bool advancedMode = false;

    // Optional adaptive quality: only lowers the image-quality tier when GPU
    // timing is available and the filter itself is above budget. Off by default.
    bool adaptiveQuality = false;

    // Color
    float exposure = 0.0f;
    // Optional eye adaptation driven by the luminance histogram. Off by default
    // because it needs a periodic readback and can fight a manual exposure.
    bool autoExposure = false;
    float autoExposureStrength = 0.5f; // 0..1
    float autoExposureTarget = 0.18f;  // paper-white-relative key
    float temperature = 0.0f;
    int colorTempK = 0; // 0 = use Temperature; >0 = Kelvin white balance
    float tint = 0.0f;
    float brightness = 0.0f;
    float contrast = 1.0f;
    float saturation = 1.0f;
    float gamma = 1.0f;

    // Sharpen
    float sharpenAmount = 0.0f;
    float sharpenRadius = 1.0f;

    // Vignette
    float vignetteStrength = 0.0f;
    float vignetteRadius = 1.0f;
    float vignetteColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    // Film grain
    float grainAmount = 0.0f;
    // false = original monochrome hash grain; true = RenoDX-style film grain
    // (density-weighted, coloured, softer in highlights).
    bool grainFilm = false;

    // Bloom (multi-pass)
    bool bloomEnabled = false;
    float bloomThreshold = 1.0f;  // luminance above which the image blooms
    float bloomIntensity = 0.5f;  // composite weight
    float bloomRadius = 1.0f;     // blur radius scale

    // Cinematic post effects. All default to 0 so the hot path is unchanged.
    float chromaAmount = 0.0f;    // radial R/B split, 0..1
    float lensDistortion = 0.0f;  // barrel/pincushion, -1..1
    float hdrSun = 0.0f;          // screen-space highlight glow, 0..1
    float hdrSunRadius = 12.0f;   // glow tap radius in pixels
    float hdrSunThreshold = 0.75f; // encoded luma above which a pixel glows
    float anamorphic = 0.0f;      // horizontal blue streak glow, 0..1
    float halation = 0.0f;        // red/orange highlight glow, 0..1

    // Final-output dither in code-value units. 0 = off; 0.0005 is about half a
    // 10-bit step and is useful on HDR gradients.
    float ditherAmount = 0.0f;

    // Optional depth-based atmosphere (D3D11/D3D12 when depth capture works).
    // Off by default: it only works when the game exposes a sampleable scene
    // depth, and a wrong capture is worse than no effect.
    bool depthEnabled = false;
    // Distance-based values, in metres. The shader linearizes the raw depth
    // buffer with the near/far planes below; without that, raw NDC depth is
    // unusable for fog or depth of field.
    float depthFog = 0.0f;
    float depthFogStart = 25.0f; // metres
    float depthFogEnd = 120.0f;  // metres
    float depthSkyTint = 0.0f;
    bool depthReversed = true;   // UE5 / reversed-Z default
    float depthNear = 0.10f;     // camera near plane, metres (UE default 10 cm)
    float depthFar = 0.0f;       // metres; 0 = infinite far plane (UE5 default)
    // Optional depth-based DoF (uses the captured depth buffer; no game depth
    // is read when depth capture is unavailable).
    bool depthDofEnabled = false;
    float depthFocus = 8.0f;  // focus distance, metres
    float depthRange = 3.0f;  // in-focus half-width around the focus, metres
    float depthBlur = 6.0f;   // maximum blur radius, output pixels (0..16)

    // Depth of field (screen-space approximation, no game depth needed)
    bool dofEnabled = false;
    float dofStrength = 0.0f;    // 0..1 blur amount
    float dofFocusX = 0.5f;      // focus circle center (0..1)
    float dofFocusY = 0.5f;
    float dofFocusRadius = 0.25f; // focus circle radius (0..1)
    float dofBlurScale = 1.0f;    // blur radius multiplier

    // HDR10 (PQ) tone mapping. Only active on R10G10B10A2 / A2R10G10B10
    // swap chains (FLAG_PQ). paperWhite/peakNits are in nits.
    float hdrPaperWhite = 203.0f;
    // 0 = display peak (auto); otherwise a manual peak. 1000 is a safe HDR
    // default so a fresh config does not inherit a dim display peak.
    float hdrPeakNits = 1000.0f;
    float hdrBlack = 0.0f;        // 0..0.1 paper-white-relative black point
    float hdrLocal = 0.0f;        // 0..1 local adaptation (0 = neutral)
    float hdrLocalRadius = 4.0f;  // pixels

    // HDR pipeline: 0 = Auto (format-native), 1 = HDR10 PQ, 2 = AutoHDR,
    // 3 = SDR. AutoHDR is a local luminance-adaptive expansion (first version:
    // local analysis, not a histogram).
    int hdrMode = 0;
    // Game HDR work mode (v5.0.0): 0 = Auto (Game HDR when a matching profile
    // is active and conflict-free, else Universal), 1 = Universal HDR,
    // 2 = Game HDR (profile shader replacement + profile settings, falling
    // back to settings-only when shaders are not verified/converted),
    // 3 = Native HDR (preserve the game's own HDR output, user filters only).
    int hdrWorkMode = 0;
    // Swap-chain container override when SetColorSpace1 was not observed:
    // 0 = auto (DXGI default = SDR), 1 = force HDR10 PQ, 2 = force SDR.
    int hdrContainer = 0;
    float autoHdrStrength = 0.5f; // 0..1, used by mode 2
    float autoHdrTarget = 0.18f;  // paper-white-relative key, 0.10..0.30
    // SDR -> HDR10 PQ inverse-tone-map strength. 1 = SDR white stays at paper
    // white; 1.5 = SDR white is lifted to 1.5x paper white. Ignored for native
    // PQ input and for SDR output.
    float hdrBoost = 1.5f;

    // Gamut mapping: hue/luminance-preserving compression of out-of-gamut
    // colours after grading (0 = off, 1 = full). SDR-in-HDR also converts
    // BT.709 primaries to BT.2020 so SDR does not look oversaturated.
    float gamutMap = 1.0f;
    // Optional HDR gamut expansion after mapping (0 = off, 1 = full). Expands
    // chroma in AP1 while preserving luminance; only active in linear output.
    float gamutExpand = 0.0f;

    // UI/HUD protection. Builds a stable screen-space mask (thin high-contrast
    // detail + optional soft edge band) and keeps those pixels out of grading,
    // sharpen, clarity, bloom, grain, vignette and DoF. No temporal data, so it
    // cannot ghost or flicker on its own.
    bool hudProtectEnabled = true;
    float hudProtect = 0.85f;  // 0..1 mask strength
    // Soft screen-edge band, 0..0.25. It applies to the spatial effects
    // (sharpen/clarity/bloom/grain/vignette/DoF) so edge HUD stays clean; the
    // colour grade only skips detected text/icons, so the band never leaves an
    // ungraded frame around the picture.
    float hudMargin = 0.05f;
    // When true, the edge band also skips the colour grade. This protects big
    // flat HUD panels completely, at the cost of a soft ungraded border.
    bool hudGradeEdges = false;
    // Half-rate mask sampling (2x texel step): cheaper/softer edge estimate.
    bool hudHalfRes = true;
    // Debug view: output the detected HUD mask instead of the graded frame.
    // hudDebug is the legacy switch; debugView is the newer selector.
    bool hudDebug = false;
    // 0 = off, 1 = HUD mask, 2 = false colour. The old banding-ramp mode was
    // removed because it replaced the whole frame and could lock users out.
    int debugView = 0;

    // Advanced color
    bool advancedColor = false;   // show/apply Lift/Gamma/Gain + Levels
    float lggLift[3] = { 0.0f, 0.0f, 0.0f };
    float lggGamma[3] = { 1.0f, 1.0f, 1.0f };
    float lggGain[3] = { 1.0f, 1.0f, 1.0f };
    float levelBlack = 0.0f, levelWhite = 1.0f, levelMid = 1.0f;
    // 0 off, 1 ACES, 2 Reinhard, 3 filmic (original CameraFilters curves);
    // 4 RenoDRT (Hermite rolloff), 5 DICE, 6 Frostbite, 7 Neutral,
    // 8 RenoDRT Full. RenoDRT Full is the default look for advanced colour.
    int toneCurve = 8;
    float curveStrength = 1.0f;
    // RenoDX-inspired grading extensions. Neutral defaults keep the original
    // look exactly when the user does not touch them.
    float highlights = 0.0f;      // -1..1, multiplicative highlight lift
    float shadows = 0.0f;         // -1..1, multiplicative shadow lift
    float midtoneContrast = 1.0f; // 0.5..1.5, 1 = neutral
    float hueShift = 0.0f;        // -1..1, +-60 degrees around the grey axis
    // RenoDRT full pipeline (toneCurve == 8). Basic exposure/contrast/
    // saturation still come from the normal sliders; these are RenoDRT-specific.
    float renoDrtMidGray = 0.18f;
    float renoDrtDechroma = 0.0f;
    float renoDrtFlare = 0.0f;
    float renoDrtHueCorrection = 1.0f;
    int renoDrtScaling = 0;       // 0 = luminance, 1 = per-channel
    float renoDrtWhiteClip = 0.0f; // 0 = automatic from peak
    int renoDrtToneMap = 0;        // 0 = Hermite, 1 = Daniele, 2 = Neutwo
    int renoDrtHueMethod = 0;      // 0 = OkLab, 1 = ICtCp
    float clarity = 0.0f;
    float clarityRadius = 2.0f;
    bool debandEnabled = false;
    float debandThreshold = 0.02f;
    float debandRadius = 1.0f;
    bool casEnabled = true;       // sharpen mode: false = unsharp, true = CAS
    bool vibranceMode = false;    // saturation slider: false = saturation, true = vibrance
    bool multiScaleBloom = true;
    // For UNORM swap chains whose content is actually sRGB-encoded. _SRGB
    // formats are already converted by the hardware, so this stays off there.
    bool srgbInput = false;
    // Safety net for frame generation: skip a repeat present of the same back
    // buffer within 1 ms (pathological double-present, not normal frames).
    bool fgDedup = true;
    // With frame generation, filter the real/primary swap chain only by
    // default. Filtering the generated output runs the full pipeline once per
    // generated frame (often 2-4x), which can look like a large FPS drop.
    bool filterFgOutput = false;
    // Auto-apply the named global user preset remembered for this game.
    bool autoApplyPreset = false;
    // Internal graded/bloom targets use R16G16B16A16_FLOAT (D3D11 typeless
    // resource + typed views) instead of the swap-chain format. Higher precision
    // for LUT/HDR work; falls back automatically if allocation fails.
    bool internalFp16 = true;
    // Dump the embedded HLSL passes to CameraFilters_shaders/hlsl and, for
    // D3D11/D3D12, recompile when those files change.
    bool shaderDump = false;
    bool shaderHotReload = false;
    // Low-rate full-frame readback for the HDR luminance histogram. Disable to
    // avoid the periodic copy/map on very high resolutions.
    bool hdrHistogram = false;
    // Debug/testing escape hatch: run the filter even when every setting is
    // neutral (normally the renderers bypass the pipeline at zero cost).
    bool forceFilter = false;
    // Enables GPU timestamp readback (D3D11/D3D12 total filter time).
    bool gpuTiming = false;
    // Hidden diagnostic: log present-hook FPS and the last GPU filter time
    // every ~2 seconds. Off by default; set PerfLog=1 in the INI.
    bool perfLog = false;

    // Performance options (v4.1.0).
    // Bloom working resolution divisor: 2 = half, 4 = quarter, 8 = eighth.
    // Quarter/eighth cut bloom bandwidth and pixel work 4x/16x.
    int bloomDownscale = 2;
    // Use R11G11B10_FLOAT for bloom ping-pong targets when supported (half the
    // size of RGBA16F; bloom never needs alpha or negative values).
    bool bloomCompact = true;
    // Bake the static grading chain into an internal 3D LUT (0 = off,
    // 1 = 33^3, 2 = 65^3). Replaces per-pixel exposure/temperature/contrast/
    // saturation/gamma/LGG/levels/midtone/hue math with one LUT fetch.
    int internalLutMode = 0;
    // Frame-generation filtering strategy: 0 = Auto (legacy FilterFgOutput
    // rule), 1 = before FG (primary/real frames only), 2 = after FG (filter
    // the FG output chain when present, else the primary chain).
    int fgMode = 0;
    // GPU millisecond budget mode: 0 = off, 1 = 0.2 ms (esports), 2 = 0.5 ms
    // (performance), 3 = 1.0 ms (balanced), 4 = 2.0 ms (quality),
    // 5 = unlimited. When the filter's measured GPU time exceeds the budget,
    // optional effects are reduced step by step while the base grade stays.
    int gpuBudgetMode = 0;
    // Compile specialized single-pass shader variants (Color / Color+LUT /
    // Detail / HDR) that strip unused feature code from the final pass.
    bool lightweightShaders = true;

    // NON-PERSISTED effective-settings scratch fields. They are only ever set
    // on the per-frame EffectiveSettings() copy, never written to the INI.
    bool effectiveLowHudMask = false; // GPU budget: skip HudThin taps (edge band only)
    int effectiveBudgetStep = 0;
    bool effectiveBakedGrade = false; // renderer sets once the baked LUT is bound
    bool effectiveGameHdr = false;
    bool ueToneMapped = false;
    int ueColorSpace = 0;
    bool ueAutoPeak = false;
    float ueUiWhite = 203.0f;
    bool ueDisplay = false;
    float ueHighlightSat = 1.0f;
    float ueHudGain = 1.0f, ueTextGain = 1.0f, ueSubtitleOffset = 0.0f;
    bool effectiveGameHdrShader = false;
    bool effectiveGameHdrRequiresPq = false;
    bool effectiveNativeHdr = false;

    // LUT
    char lutPath[520] = { 0 };
    // LUT defaults follow the RenoDX-style path: tetrahedral interpolation and
    // display-linear sampling. Both remain user-selectable.
    int lutInterp = 1;      // 0 = trilinear (original), 1 = tetrahedral
    float lutStrength = 1.0f;
    float lutBrightness = 1.0f; // scales the sampled LUT result before re-encoding
    int lutSpace = 2;       // 0 = container, 1 = sRGB, 2 = display linear


    // Localization. 0 = Auto, 1 = English, 2 = Simplified Chinese,
    // 3 = Japanese, 4 = Traditional Chinese.
    int compareKey = 10;
    int language = 0;
    // Font written to OptiScaler.ini [Menu] TTFFontPath (empty = not set).
    char cjkFontPath[520] = { 0 };
};

// Written by the menu thread, read by the present thread. Plain values only;
// a torn read is at worst one frame of stale values.
extern Settings g_settings;

namespace filter {

// Loads settings from the INI (called once at startup).
void LoadSettingsFromIni();
// Writes current settings to the INI.
void SaveSettingsToIni();
// Resets to defaults and persists.
void ResetToDefaults();
// True when the crash guard disabled the filter at startup because the previous
// session ended while it was still filtering. The tab shows a warning so the
// user knows why the image is unchanged.
bool GuardTripped();
// Clears the startup warning once the user has re-enabled the filter.
void ClearGuardTripped();

// One-line runtime state for the menu (shown next to the enable checkbox).
enum class RuntimeState : int {
    Disabled = 0,
    WaitingForSwapchain,
    WaitingForFirstFrame,
    Running,
    Passthrough,
    PipelineFailed,
    Comparing,
};
RuntimeState RuntimeStatus();
// Called by each renderer when a frame was actually filtered. The menu uses
// the timestamp to distinguish "running" from "enabled but nothing drawn yet".
void NotifyFilteredFrame();
void NotifyPipelineFailed();
void ClearPipelineFailed();

// Saved custom preset (the "Custom" entry in the preset combo).
void SaveCustomPreset();
bool LoadCustomPreset(Preset& out);
// Capture the current look / apply a preset to g_settings. Used by the global
// user-preset manager and the per-game auto-apply path.
void CapturePreset(Preset& out);
void ApplyPresetValues(const Preset& p, bool persist);

// RenoDX-style global looks: 0 = Original (filter off), 1 = Enhanced,
// 2 = HDR style. Applies a coherent set of HDR, tone-curve, bloom and grain
// values and persists them.
enum class StylePreset : int { Original = 0, Enhanced = 1, HdrStyle = 2, Cinematic = 3, Anime = 4, Performance = 5 };
void ApplyStylePreset(StylePreset style);

// Hold F10 / the compare key to bypass the filter for a before/after look.
bool CompareActive();
void SetCompareActive(bool active);

// Last measured GPU time for the filter passes (milliseconds, 0 = no data).
void SetGpuTimingMs(float ms);
float GpuTimingMs();
// False on backends without GPU timing support (currently Vulkan).
void SetGpuTimingSupported(bool supported);
bool GpuTimingSupported();

// Auto exposure: the histogram readback submits an average log2 luminance;
// the renderer multiplies the exposure gain by a smoothed adaptation value.
void SubmitAutoExposure(float averageLog2, float target, float strength);
float AutoExposureGain();
// Advance the adaptation by an explicit time step (seconds). Exposed so the
// smoothing is independent of frame rate and deterministic in tests.
void AutoExposureAdvance(float dtSeconds);
void ResetAutoExposure();
// Optional adaptive quality: may lower `requested` when filter GPU time is
// consistently over budget. Returns `requested` when timing is unavailable.
int AdaptiveQualityTier(int requested, bool enabled);

// GPU millisecond budget (v4.1.0). Returns the target GPU milliseconds for a
// budget mode (0 = disabled / unlimited). GpuBudgetStep returns the current
// degradation step (0..5) with hysteresis: it only rises after sustained
// over-budget samples and only falls after a long under-budget window.
float GpuBudgetMs(int mode);
int GpuBudgetStep(int mode, bool timingSupported);
void ResetGpuBudgetState();

// Luminance sampling interval shared by all backends (time based, not tied to
// the display refresh rate). Auto exposure samples faster than the histogram
// display.
unsigned LuminanceSampleIntervalMs(bool autoExposure);
bool LuminanceSampleDue(unsigned long long nowMs, unsigned long long& lastMs, unsigned intervalMs);

// Game HDR profile values snapshot (thread-safe copy for renderers).
void GetProfileValuesSnapshot(std::map<std::string, double>& out);

// LUT management (parsed on the UI thread, textures created lazily by the renderer).
bool LoadLutFromFile(const char* utf8Path, char* errOut, size_t errSize);
void ClearLut();
bool HasLut();

// Internal snapshot API used by renderers (kept out of the public surface).
// Internal baked-grade LUT (v4.1.0): the snapshot API above returns the baked
// table while an InternalLutMode is active, otherwise the user's .cube LUT.
// Renderers call UpdateInternalLut(settings) once per frame before checking
// LutGeneration(); BakedGradeActive() tells FillCB which path the bound table
// serves.
void UpdateInternalLut(const Settings& s, bool linearSpace, bool hdrContent);
bool BakedGradeActive();
// Test/inspection helper: evaluate a baked table with the same tetrahedral
// interpolation the shader uses.
void EvaluateBakedLut(const float rgb[3], float out[3]);
bool LutSnapshotIsBaked();

namespace detail {
uint64_t LutGeneration();
void GetLutSnapshot(std::vector<float>& outData, int& outSize, uint64_t& outGeneration);
} // namespace detail

} // namespace filter

namespace render {

// A graphics-API specific filter pipeline. Created by the hook layer when the
// swapchain's device type becomes known. All methods are called on the thread
// that presents (usually the game's render thread).
struct Renderer {
    RenderApi api = RenderApi::None;

    // Called from the Present hook before the original Present. Applies the
    // filter passes and draws the menu when it is open.
    virtual void OnPresent(IDXGISwapChain* swapChain) = 0;

    // Called from ResizeBuffers / ResizeBuffers1 BEFORE the original call so
    // renderers can release all outstanding back-buffer references (required
    // by DXGI before ResizeBuffers succeeds).
    virtual void OnPreResize(IDXGISwapChain*) {}

    // Called from the ResizeBuffers / ResizeBuffers1 hook AFTER it succeeds.
    virtual void OnResize(IDXGISwapChain* swapChain) = 0;

    virtual ~Renderer() = default;
};

// Creates the renderer for the device behind the swapchain (or returns null).
Renderer* CreateForSwapChain(IDXGISwapChain* swapChain);

} // namespace render

// Menu (ImGui) --------------------------------------------------------------
namespace menu {

// Initializes ImGui + the Win32 backend once (needs the game window).
// Called by the hook layer when the game window becomes known.
void Init(void* window);

// Makes our ImGui context current. OptiScaler also creates an ImGui context on
// the render thread, so every backend call must switch back to ours first.
void MakeCurrent();

// Enables/disables the standalone F12 overlay. Disabled when OptiScaler
// registered our tab in its own menu, so there is only one ImGui context and
// one window-proc hook in the process.
// logChange=false is used from loader-lock contexts (OptiPluginInit), where
// even opening the log file is unsafe.
void SetStandaloneEnabled(bool enabled, bool logChange = true);
bool StandaloneEnabled();

// Polls the F12 hotkey; called from the present hook every frame.
void PollHotkey();

// True when the menu is open.
bool IsOpen();

// Selects which render backend NewFrame() drives (set by the active renderer).
void SetActiveBackend(RenderApi api);

// Claims / releases ownership of the shared ImGui renderer backend. Claiming
// automatically shuts down any previously active renderer's ImGui backend first
// so switching between primary and FG swap chains never double-initializes ImGui.
void ClaimRendererBackend(void* owner, void (*shutdownFn)(void*));
void ReleaseRendererBackend(void* owner);

// Starts a frame, draws the menu, and calls ImGui::Render().
// Must be followed by the active backend's RenderDrawData on the same thread.
void NewFrame();

// Returns the game window used for input.
void* Window();

// Shows a status line in the LUT section (e.g. load results, save confirmations).
void SetStatus(const char* text);

} // namespace menu

} // namespace cfx
