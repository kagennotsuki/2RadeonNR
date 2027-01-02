// CameraFilters - Game HDR system (v4.2.0 architecture + v5.0.0 runtime API).
//
// Unified HDR input/output state, three HDR work modes (Universal / Game /
// Native), profile detection/activation, conflict detection, native HDR
// protection and the shared diagnostics snapshot used by the menus, the
// performance panel and the shader-replacement runtime (game_hdr_d3d12.cpp).
#pragma once

#include <map>
#include <string>
#include <vector>

#include "filter.h"
#include "profile.h"
#include "shaders_hlsl.h"

namespace cfx {
namespace gamehdr {

enum class HdrWorkMode : int {
    Auto = 0,      // Game HDR when a usable profile is active and conflict-free, else Universal
    Universal = 1, // CameraFilters present-pass HDR (SDR->HDR / AutoHDR / RenoDRT)
    Game = 2,      // Game-level HDR via the active profile (shader replacement + profile settings)
    Native = 3,    // Preserve the game's own HDR output; user filters only
};

enum class HdrSpace : int {
    Unknown = 0,
    SdrEncoded,
    Hdr10Pq,
    ScRgbLinear,
};

const char* HdrWorkModeName(HdrWorkMode mode);
const char* HdrSpaceName(HdrSpace space);

struct HdrPathInfo {
    bool inputPq = false;
    bool inputScRgb = false;
    bool inputSrgbUnorm = false;
    bool outputPq = false;
    bool tenBit = false;
    bool colorSpaceKnown = false;
    bool displayHdr = false;
    int hdrModeSetting = 0;
};

HdrPathInfo PathFromFormats(const shaders::CBFormatFlags& f, int hdrModeSetting);
HdrSpace ClassifyInput(const HdrPathInfo& p);
HdrSpace ClassifyOutput(const HdrPathInfo& p);

struct HdrDiagnostics {
    char inputSpace[24] = {};
    char outputSpace[24] = {};
    char requestedMode[24] = {};
    char activeMode[24] = {};
    char modeReason[200] = {};
    bool gameDetected = false;
    bool profileAvailable = false;
    char profileId[64] = {};
    char profileTitle[128] = {};
    char profileStatus[32] = {};
    bool profileVerified = false;
    char profileTier[8] = {};
    bool gameHdrCapable = false;
    bool replayActive = false;
    bool gameHdrActive = false;
    bool settingsOnlyFallback = false;
    bool settingsOnlyDesign = false; // active profile has no usable shader rules: HDR is post-pass only by design, not a failed replacement
    bool nativeHdrProtection = false;
    bool reShadeRequired = false;
    bool conflictReShade = false;
    bool conflictOtherTool = false;
    bool conflictPqMismatch = false;
    char conflictDetail[200] = {};
    int shaderRulesTotal = 0;
    int shaderRulesUsable = 0;
    int psoReplaced = 0;
    int drawsRedirected = 0;
    int fallbacks = 0;
    bool resourceUpgradeActive = false;
    int resourcesUpgraded = 0;
    int viewsRemapped = 0;
    char upstreamCommit[24] = {};
    char profileUpdate[64] = {};
    char lastReplaceError[180] = {};
    // DX12 shader-capture diagnostics (v5.0.0-wuwa.2): why replacement did or
    // did not happen (PSO capture, unique pixel shaders, hash matches, format
    // rejections, stream/library pipelines).
    bool captureAvailable = false;
    int psoCaptured = 0;
    int pixelShaders = 0;
    int hashMatches = 0;
    int formatRejected = 0;
    int streamPipelines = 0;
    int streamParseFailures = 0;
    int pipelineLibraries = 0;
    int libraryLoads = 0;
    char detectedFormat[64] = {};
    char captureStatus[80] = {};
};

// Snapshot reported by the DX12 runtime (absolute totals, refreshed per frame).
struct HdrCaptureStats {
    int psoCaptured = 0;
    int pixelShaders = 0;
    int hashMatches = 0;
    int formatRejected = 0;
    int streamPipelines = 0;
    int streamParseFailures = 0;
    int pipelineLibraries = 0;
    int libraryLoads = 0;
    char lastFormat[64] = {};
};

// ---- lifecycle ------------------------------------------------------------
void Startup(int requestedHdrWorkMode = 0); // discover profiles, detect the current game, load values
void ReloadProfiles(); // re-scan roots (keeps values when the profile id is unchanged)
void Shutdown();
void RefreshModuleConflicts(); // re-scan loaded modules (ReShade/RenoDX/SpecialK/...)
// Tells the HDR policy which backend is active (cfx::RenderApi value). Only
// the D3D12 backend has the shader-replacement runtime; other backends fall
// back to settings-only Game HDR / Universal HDR.
void SetBackendApi(int apiEnum);
int BackendApi();
bool ResourceUpgradesAllowed();

// ---- active profile -------------------------------------------------------
bool HasActiveProfile();
bool WuwaRequested(int setting);
bool UeRequested(int setting); // Silver Palace / RenoDX UE Extended experiment (Auto == 0 or Game == 2)
// Per-thread snapshots remain valid until the next call to the same accessor.
const profile::Profile* ActiveProfile();
const std::map<std::string, double>& ProfileValues();
void SetProfileValue(const std::string& key, double value, bool persist);
void SetDisplayPeakDefault(float peak);
void ResetProfileValues();
bool SaveActiveProfileValues();

// ---- HDR mode policy ------------------------------------------------------
HdrWorkMode ResolveWorkMode(int setting);
// Renderer-side output container decision (replaces the legacy wantPq check).
bool DesiredOutputPq(const Settings& s, const shaders::CBFormatFlags& f, bool legacyWantPq);
// Applied inside FillCB to the per-frame effective settings copy.
void ApplyHdrMode(Settings& s, const shaders::CBFormatFlags& f);
bool NativeHdrProtectionActive(const Settings& s, const shaders::CBFormatFlags& f);

// ---- path diagnostics / state updates -------------------------------------
void UpdatePath(const shaders::CBFormatFlags& f, int hdrModeSetting);
HdrDiagnostics Diagnostics();
std::string BuildDiagnosticsText();
struct TrialInfo {
    std::string id,api,revision;
    int level=0;
    bool pilot=false,enabled=false,running=false,recovered=false,failed=false,writeError=false;
};
TrialInfo TrialStatus();
bool SetTrialEnabled(bool enabled);
bool ExportDiagnostics();
void FinishTrial();

// ---- runtime stats (called by the D3D12 shader/resource layer) ------------
void ReportShaderRuleStats(int total, int usable);
void ReportPsoReplaced();
void ReportDrawRedirected();
void ReportReplacementFallback(const char* error);
void ReportResourcesUpgraded(int resources, int views);
void ReportLastError(const char* error);
// Batched flush used by the DX12 runtime once per frame.
void ReportRuntimeStats(int psoDelta, int drawDelta, int fallbackDelta, const char* lastError);
// Silver Palace (UE Extended): the LUT builder is drawn once at startup / when
// the LUT is rebuilt, not every frame. Report whether the UE replacement is
// currently armed so diagnostics stay "active" between LUT-builder draws.
void ReportUeReplacementState(bool active);
void ReportUeReplay(bool active);
void ReportCaptureStats(const HdrCaptureStats& stats);

// ---- conflict helpers (pure for tests) ------------------------------------
struct ConflictScan {
    bool reShadeOrRenoDx = false;
    bool otherHdrTool = false;
    std::string detail;
};
ConflictScan ScanModuleConflicts(const std::vector<std::string>& moduleNamesLower);
bool ActiveProfileConflictFree(std::string* reason = nullptr);

} // namespace gamehdr
} // namespace cfx
