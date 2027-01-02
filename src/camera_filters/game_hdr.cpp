#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <windows.h>
#include "version.h"

#include "game_hdr.h"
#include "hdr_metrics.h"
#include "ue_hdr.h"
#include "logg.h"

namespace cfx {
namespace gamehdr {
namespace {

std::recursive_mutex g_mutex;
std::vector<profile::Profile> g_profiles;
profile::Profile g_active; // copy of the active profile (stable for readers)
bool g_hasActive = false;
bool g_gameDetected = false;
std::string g_exeName;
std::string g_activeId;
std::map<std::string, double> g_values;
bool g_peakExplicit = false, g_whiteExplicit = false;
float g_lastDisplayPeak = 0;
uint64_t g_profileRevision=1;
uint64_t g_displayRevision=1; // guarded by g_mutex
HdrPathInfo g_lastPath;
bool g_pathValid = false;
ConflictScan g_modules;
char g_modeReason[200] = {};
bool g_cachedModeValid = false;
HdrWorkMode g_cachedMode = HdrWorkMode::Universal;
int g_requestedSetting = 0;
int g_cachedSetting = -1;
int g_backendApi = 0; // cfx::RenderApi: 0 none, 1 D3D11, 2 D3D12, 3 Vulkan

int g_shaderRulesTotal = 0;
int g_shaderRulesUsable = 0;
int g_psoReplaced = 0;
int g_drawsRedirected = 0;
std::atomic<bool> g_replayActive{false};
bool g_frameReplaced = false;
int g_fallbacks = 0;
int g_resourcesUpgraded = 0;
int g_viewsRemapped = 0;
char g_lastError[180] = {};
HdrCaptureStats g_captureStats;
bool g_captureAvailable = false;

void CopyText(char* dst, size_t cap, const std::string& s)
{
    std::snprintf(dst, cap, "%s", s.c_str());
}

bool StockRenoDrt(const Settings& s)
{
    return s.toneCurve == 8 && s.curveStrength == 1.0f && s.renoDrtMidGray == 0.18f &&
           s.renoDrtDechroma == 0.0f && s.renoDrtFlare == 0.0f && s.renoDrtHueCorrection == 1.0f &&
           s.renoDrtScaling == 0 && s.renoDrtWhiteClip == 0.0f && s.renoDrtToneMap == 0 &&
           s.renoDrtHueMethod == 0;
}

bool ShaderUsableLocked(const profile::Profile& p)
{
    if (!p.gameHdr || p.status == "error")
        return false;
    const bool experimentalAllowed = (p.trialEnabled && g_requestedSetting==2) || p.LocalShaderQA(g_requestedSetting) ||
        (p.id == "wutheringwaves" && g_requestedSetting == 2) ||
        (p.UsesUeLut() && (g_requestedSetting == 0 || g_requestedSetting == 2));
    if (!p.verified && !experimentalAllowed)
        return false; // in-game validation is required before injecting shaders
    if (g_backendApi == 1)
        return p.Dx11Eligible() && !g_modules.reShadeOrRenoDx && !g_modules.otherHdrTool;
    if (g_backendApi != 2) return false;
    if (p.api != "any" && p.api != "d3d12")
        return false;
    if (!profile::HasUsableShader(p))
        return false;
    return !(g_modules.reShadeOrRenoDx || g_modules.otherHdrTool);
}

HdrWorkMode ResolveLocked(int setting, std::string* reason)
{
    const int clamped = std::max(0, std::min(3, setting));
    const HdrWorkMode requested = static_cast<HdrWorkMode>(clamped);
    auto setReason = [&](const std::string& r) {
        if (reason)
            *reason = r;
    };
    if (requested == HdrWorkMode::Universal) {
        setReason("Universal HDR selected");
        return HdrWorkMode::Universal;
    }
    if (requested == HdrWorkMode::Native) {
        setReason("Native HDR selected: game output preserved, user filters only");
        return HdrWorkMode::Native;
    }
    const bool profileOk = g_hasActive && (!g_active.trialEnabled || (setting==2 && (!g_backendApi || (g_active.api=="d3d11"?g_backendApi==1:g_backendApi==2)))) && g_active.gameHdr && g_active.status != "error";
    if (requested == HdrWorkMode::Game) {
        if (!profileOk) {
            setReason("Game HDR requested but no compatible game profile is available; using Universal HDR");
            return HdrWorkMode::Universal;
        }
        if (g_modules.reShadeOrRenoDx) {
            setReason("ReShade/RenoDX module detected: Game HDR disabled to avoid double hooks; using Universal HDR");
            return HdrWorkMode::Universal;
        }
        if (g_modules.otherHdrTool) {
            setReason(std::string("External HDR tool detected (") + g_modules.detail + "); using Universal HDR");
            return HdrWorkMode::Universal;
        }
        setReason(ShaderUsableLocked(g_active)
                      ? (g_frameReplaced ? "Game HDR active" : (g_backendApi==1?"Waiting for matching DX11 draw":"Waiting for matching DX12 draw"))
                      : "Game HDR active (settings-only: shaders not verified/converted for this backend yet)");
        return HdrWorkMode::Game;
    }
    // Auto
    if (profileOk && g_active.id != "wutheringwaves" && !g_modules.reShadeOrRenoDx && !g_modules.otherHdrTool) {
        setReason(ShaderUsableLocked(g_active)
                      ? "Auto: detected game profile -> Game HDR"
                      : "Auto: detected game profile -> Game HDR (settings-only fallback; shaders pending conversion/verification)");
        return HdrWorkMode::Game;
    }
    if (g_modules.reShadeOrRenoDx)
        setReason("Auto: ReShade/RenoDX module detected; using Universal HDR");
    else if (!g_hasActive)
        setReason("Auto: no game profile; using Universal HDR");
    else if (!profileOk)
        setReason("Auto: profile has no Game HDR capability; using Universal HDR");
    else
        setReason("Auto: profile unavailable; using Universal HDR");
    return HdrWorkMode::Universal;
}

void LoadValuesForActiveLocked()
{
    ++g_displayRevision;
    g_values.clear();
    if (g_hasActive)
        profile::LoadProfileValues(g_active, g_values, nullptr, &g_peakExplicit, &g_whiteExplicit);
    g_lastDisplayPeak = 0;
    g_cachedModeValid = false;
}

void RefreshProfileStatsLocked()
{
    g_shaderRulesTotal = 0;
    g_shaderRulesUsable = 0;
    if (g_hasActive) {
        g_shaderRulesTotal = static_cast<int>(g_active.shaders.size());
        for (const auto& r : g_active.shaders) {
            if (r.enabled && r.status == "converted" && !r.replacementFile.empty())
                ++g_shaderRulesUsable;
        }
    }
}

void LogStateLocked()
{
    // Log the user's selected mode (not a hard-coded Auto probe): the old
    // ResolveLocked(0) made Game HDR selections show as "Universal HDR" in
    // the startup line.
    const HdrWorkMode requested = static_cast<HdrWorkMode>(std::max(0, std::min(3, g_requestedSetting)));
    const HdrWorkMode mode = ResolveLocked(g_requestedSetting, nullptr);
    logg::Write("gamehdr: exe=%s detected=%d profile=%s (%s, verified=%d, tier=%s) usable_shaders=%d/%d requested=%s mode=%s",
                g_exeName.c_str(), g_gameDetected ? 1 : 0, g_hasActive ? g_active.id.c_str() : "none",
                g_hasActive ? g_active.status.c_str() : "-", g_hasActive && g_active.verified ? 1 : 0,
                g_hasActive ? g_active.tier.c_str() : "-", g_shaderRulesUsable, g_shaderRulesTotal,
                HdrWorkModeName(requested), HdrWorkModeName(mode));
    if (g_modules.reShadeOrRenoDx || g_modules.otherHdrTool)
        logg::Write("gamehdr: HDR conflict detected: %s", g_modules.detail.c_str());
}

namespace fs=std::filesystem;
TrialInfo trial;
fs::path consent, pending;
std::atomic<HANDLE> lease{nullptr};
unsigned rejectedFrames=0;

bool BeginPilot(const profile::Profile& p){
    consent=fs::u8path(p.dir)/("pilot-"+p.databaseRevision+".on");
    pending=consent;
    pending.replace_extension(".running");
    std::error_code ec;
    trial.enabled=fs::is_regular_file(consent,ec);
    if(!trial.enabled) return false;
    if(fs::exists(pending,ec)){
        trial.recovered=true;
        trial.enabled=false;
        return false;
    }
    if(g_requestedSetting!=2 || g_modules.reShadeOrRenoDx || g_modules.otherHdrTool) return false;
    HANDLE h=CreateFileW(pending.c_str(),DELETE|GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(h==INVALID_HANDLE_VALUE){trial.writeError=true;return false;}
    lease.store(h);
    trial.running=true;
    return true;
}

void DiscoverAndDetectLocked(bool keepValuesWhenSame)
{
    const std::string prevId = g_activeId;
    std::map<std::string, double> prevValues = g_values;
    g_frameReplaced = false;
    g_replayActive=false;
    g_profiles.clear();
    profile::DiscoverProfiles(profile::DefaultSearchRoots(), g_profiles);
    g_exeName = profile::CurrentExeName();
    const std::vector<std::string> mods = profile::CurrentProcessModules();
    const profile::Profile* found = profile::DetectGame(g_profiles, g_exeName, mods);
    g_gameDetected = found != nullptr;
    if(!keepValuesWhenSame){
        trial={};
        rejectedFrames=0;
        if(found){
            trial.id=found->id;
            trial.api=found->api;
            trial.revision=found->databaseRevision;
            trial.level=found->validationLevel;
            trial.pilot=found->IsPilot();
            if(trial.pilot) BeginPilot(*found);
        }
    }
    // Installed hooks and the consent revision are immutable until restart.
    if(found && found->status=="pilot" && (!trial.running || !trial.pilot ||
       trial.id!=found->id || trial.revision!=found->databaseRevision)) found=nullptr;
    g_hasActive = false;
    ++g_profileRevision;
    g_active = profile::Profile{};
    g_activeId.clear();
    if (found) {
        g_active = *found;
        g_active.trialEnabled=trial.running && found->IsPilot();
        g_activeId = found->id;
        g_hasActive = true;
    }
    for (const auto& p : g_profiles) {
        if (!p.error.empty() && p.status == "error")
            logg::Write("gamehdr: profile %s failed to load: %s", p.id.c_str(), p.error.c_str());
    }
    RefreshProfileStatsLocked();
    if (keepValuesWhenSame && g_hasActive && g_activeId == prevId && !prevValues.empty()) {
        ++g_displayRevision;
        g_values = prevValues;
        g_lastDisplayPeak = 0;
    } else {
        LoadValuesForActiveLocked();
    }
    g_cachedModeValid = false;
}

} // namespace

const char* HdrWorkModeName(HdrWorkMode mode)
{
    switch (mode) {
    case HdrWorkMode::Auto:
        return "Auto";
    case HdrWorkMode::Universal:
        return "Universal HDR";
    case HdrWorkMode::Game:
        return "Game HDR";
    case HdrWorkMode::Native:
        return "Native HDR";
    default:
        return "Unknown";
    }
}

const char* HdrSpaceName(HdrSpace space)
{
    switch (space) {
    case HdrSpace::SdrEncoded:
        return "SDR";
    case HdrSpace::Hdr10Pq:
        return "HDR10 PQ";
    case HdrSpace::ScRgbLinear:
        return "scRGB linear";
    default:
        return "Unknown";
    }
}

HdrPathInfo PathFromFormats(const shaders::CBFormatFlags& f, int hdrModeSetting)
{
    HdrPathInfo p;
    p.inputPq = f.isPq;
    p.inputScRgb = f.isScRgb;
    p.inputSrgbUnorm = f.isSrgbUnorm;
    p.outputPq = f.outputPq;
    p.tenBit = f.isTenBit;
    p.colorSpaceKnown = f.colorSpaceKnown;
    p.displayHdr = f.displayHdr;
    p.hdrModeSetting = hdrModeSetting;
    return p;
}

HdrSpace ClassifyInput(const HdrPathInfo& p)
{
    if (p.inputPq)
        return HdrSpace::Hdr10Pq;
    if (p.inputScRgb)
        return HdrSpace::ScRgbLinear;
    if (p.inputSrgbUnorm || p.colorSpaceKnown)
        return HdrSpace::SdrEncoded;
    return HdrSpace::Unknown;
}

HdrSpace ClassifyOutput(const HdrPathInfo& p)
{
    if (p.outputPq)
        return HdrSpace::Hdr10Pq;
    if (p.inputScRgb)
        return HdrSpace::ScRgbLinear;
    return HdrSpace::SdrEncoded;
}

void FinishTrial()
{
    // Loader detach must not wait for rendering threads or take g_mutex.
    HANDLE h=lease.exchange(nullptr);
    if(h){
        FILE_DISPOSITION_INFO remove{TRUE};
        SetFileInformationByHandle(h,FileDispositionInfo,&remove,sizeof(remove));
        CloseHandle(h);
    }
}

TrialInfo TrialStatus(){
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    return trial;
}

bool SetTrialEnabled(bool enabled){
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if(!trial.pilot) return false;
    std::error_code ec;
    trial.writeError=true;
    if(enabled){
        if(trial.running) return false;
        fs::create_directories(consent.parent_path(),ec);
        if(ec) return false;
        fs::remove(pending,ec);
        if(ec) return false;
        std::ofstream file(consent,std::ios::binary);
        file<<"enabled\n";
        file.close();
        if(!file) return false;
    } else {
        fs::remove(consent,ec);
        if(ec) return false;
        FinishTrial();
        trial.running=false;
        g_hasActive=false;
        ++g_profileRevision;
        g_frameReplaced=false;
        g_cachedModeValid=false;
    }
    trial.enabled=enabled;
    trial.writeError=trial.recovered=trial.failed=false;
    return true;
}

bool ExportDiagnostics(){
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    wchar_t exe[4096]={};
    DWORD n=GetModuleFileNameW(nullptr,exe,4096);
    if(!n || n>=4096) return false;
    auto path=fs::path(exe).parent_path()/L"CameraFilters-HDR.txt";
    std::ofstream out(path,std::ios::binary);
    out<<"CameraFilters "<<CFX_VERSION<<"\nexe="<<g_exeName<<" pid="<<GetCurrentProcessId()
       <<"\nbackend="<<g_backendApi<<" candidate="<<trial.id<<" api="<<trial.api
       <<" revision="<<trial.revision<<" level="<<trial.level<<" pilot="<<trial.pilot
       <<" enabled="<<trial.enabled<<" running="<<trial.running<<" recovery="<<trial.recovered
       <<" failed="<<trial.failed<<" io_error="<<trial.writeError<<"\n"<<"dx11_chains="<<hdrstats::completed.load()<<" chain_rejected="<<hdrstats::rejected.load()<<" dx11_links="<<hdrstats::links.load()<<" producer_consumer_crc32="<<std::hex<<hdrstats::edge.load()<<std::dec
       <<" extra_dx11="<<hdrstats::lastExtras.load()<<" tracked_clone_bytes="<<hdrstats::bytes.load()<<"\n"<<BuildDiagnosticsText();
    out.close();
    return bool(out);
}

void Startup(int requestedHdrWorkMode)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_requestedSetting = std::max(0, std::min(3, requestedHdrWorkMode));
    RefreshModuleConflicts();
    DiscoverAndDetectLocked(false);
    LogStateLocked();
}

void ReloadProfiles()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if(trial.pilot){RefreshModuleConflicts();return;}
    RefreshModuleConflicts();
    DiscoverAndDetectLocked(true);
    LogStateLocked();
}

void Shutdown()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_frameReplaced = false;
    g_replayActive=false;
    g_profiles.clear();
    ++g_profileRevision;
    g_active = profile::Profile{};
    g_hasActive = false;
    g_activeId.clear();
    ++g_displayRevision;
    g_values.clear();
    g_pathValid = false;
    g_cachedModeValid = false;
    g_captureStats = HdrCaptureStats{};
    g_captureAvailable = false;
}

void SetBackendApi(int apiEnum)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (g_backendApi != apiEnum) {
        g_backendApi = apiEnum;
        g_cachedModeValid = false;
    }
}

int BackendApi()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    return g_backendApi;
}

bool ResourceUpgradesAllowed()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!g_hasActive || g_active.resourceRules.empty())
        return false;
    if (!ShaderUsableLocked(g_active))
        return false;
    std::string reason;
    return ResolveLocked(g_requestedSetting, &reason) == HdrWorkMode::Game;
}

void RefreshModuleConflicts()
{
    const std::vector<std::string> mods = profile::CurrentProcessModules();
    ConflictScan scan = ScanModuleConflicts(mods);
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_modules = scan;
    g_cachedModeValid = false;
}

bool WuwaRequested(int setting)
{
    if (setting != 2) return false;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_hasActive && g_active.id == "wutheringwaves" && g_backendApi == 2 &&
           !g_modules.reShadeOrRenoDx && !g_modules.otherHdrTool;
}

bool UeRequested(int setting)
{
    // Auto (0) resolves to Game HDR for the Silver Palace profile, so both
    // modes arm the UE Extended runtime; Universal (1) / Native (3) stay
    // hook-free fallbacks.
    if (setting != 0 && setting != 2) return false;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_hasActive && g_active.UsesUeLut() && g_backendApi == 2 &&
           !g_modules.reShadeOrRenoDx && !g_modules.otherHdrTool;
}

bool HasActiveProfile()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    return g_hasActive;
}

const profile::Profile* ActiveProfile()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    // The render thread may still be reading the old manifest during a menu reload.
    if (!g_hasActive) return nullptr;
    static thread_local uint64_t seen = 0;
    static thread_local profile::Profile snapshot;
    if (seen != g_profileRevision) {
        snapshot = g_active;
        seen = g_profileRevision;
    }
    return &snapshot;
}

const std::map<std::string, double>& ProfileValues()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    static thread_local uint64_t seen = 0;
    static thread_local std::map<std::string, double> snapshot;
    if (seen != g_displayRevision) {
        snapshot = g_values;
        seen = g_displayRevision;
    }
    return snapshot;
}

void GetProfileValuesSnapshot(std::map<std::string, double>& out)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    out = g_values;
}

void SetProfileValue(const std::string& key, double value, bool persist)
{
    bool needSave = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mutex);
        if (!g_hasActive)
            return;
        if (const profile::SettingDef* d = profile::FindSetting(g_active, key)) {
            value = std::max(d->minValue, std::min(d->maxValue, value));
            if (d->key=="toneMapPeakNits") {
                g_peakExplicit = true;
                if (g_active.UsesUeLut() && profile::FindSetting(g_active,"ueAutoPeak"))
                    g_values["ueAutoPeak"] = 0;
            }
            if (d->key=="toneMapGameNits") g_whiteExplicit = true;
            g_values[d->key] = value;
        } else {
            g_values[key] = value;
        }
        g_cachedModeValid = false;
        ++g_displayRevision;
        needSave = persist;
    }
    if (needSave)
        SaveActiveProfileValues();
}

void SetDisplayPeakDefault(float peak)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!(peak >= 100 && peak <= 10000)) {
        if (!g_hasActive || !g_active.roundedPeak || g_lastDisplayPeak>0) return;
        peak=1000;
    }
    if (g_active.roundedPeak) peak=std::round(peak);
    if (!g_hasActive || !g_active.displayPeakDefault || g_lastDisplayPeak == peak) return;
    const auto* d = profile::FindSetting(g_active,"toneMapPeakNits");
    if (!d || !(d->parseScale > 0)) return;
    g_lastDisplayPeak = peak;
    const double value = std::clamp(double(peak)/d->parseScale,d->minValue,d->maxValue);
    g_active.defaultOverrides[d->key] = value;
    if (g_active.referenceWhite) {
        // RenoDX ComputeReferenceWhite, HLG 75% (BT.2100), capped at 203 nits.
        const auto* white=profile::FindSetting(g_active,"toneMapGameNits");
        if (white && white->parseScale>0) {
            const double gamma=1.2+0.42*std::log10(peak/1000.0);
            const double nits=std::clamp(std::round(peak*std::pow(0.26496256042100718,gamma)),100.0,203.0);
            const double v=std::clamp(nits/white->parseScale,white->minValue,white->maxValue);
            g_active.defaultOverrides[white->key]=v;
            if (!g_whiteExplicit) {
                g_values[white->key]=v;
                ++g_displayRevision;
                g_cachedModeValid=false;
            }
        }
    }
    if (!g_peakExplicit) {
        g_values[d->key] = value;
        ++g_displayRevision;
        g_cachedModeValid = false;
    }
}

void ResetProfileValues()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!g_hasActive)
        return;
    ++g_displayRevision;
    g_peakExplicit = g_whiteExplicit = false;
    g_values = profile::DefaultProfileValues(g_active);
    g_cachedModeValid = false;
}

bool SaveActiveProfileValues()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!g_hasActive)
        return false;
    std::string err;
    const bool ok = profile::SaveProfileValues(g_active, g_values, &err);
    if (!ok)
        logg::Write("gamehdr: failed to save profile settings: %s", err.c_str());
    return ok;
}

HdrWorkMode ResolveWorkMode(int setting)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_requestedSetting = std::max(0, std::min(3, setting));
    std::string reason;
    const HdrWorkMode mode = ResolveLocked(setting, &reason);
    CopyText(g_modeReason, sizeof(g_modeReason), reason);
    g_cachedMode = mode;
    g_cachedModeValid = true;
    g_cachedSetting = g_requestedSetting;
    return mode;
}

bool DesiredOutputPq(const Settings& s, const shaders::CBFormatFlags& f, bool legacyWantPq)
{
    std::lock_guard<std::recursive_mutex> guard(g_mutex);
    if (!g_cachedModeValid || g_cachedSetting != std::max(0, std::min(3, s.hdrWorkMode))) {
        g_requestedSetting = std::max(0, std::min(3, s.hdrWorkMode));
        std::string reason;
        g_cachedMode = ResolveLocked(s.hdrWorkMode, &reason);
        CopyText(g_modeReason, sizeof(g_modeReason), reason);
        g_cachedModeValid = true;
        g_cachedSetting = g_requestedSetting;
    }
    const HdrWorkMode mode = g_cachedMode;
    if (mode == HdrWorkMode::Native)
        return f.isPq && f.isTenBit && !f.isScRgb;
    if (mode == HdrWorkMode::Game && g_hasActive && (g_active.UsesUeLut() || g_active.id == "wutheringwaves") && !f.displayHdr)
        return f.isPq;
    if (mode == HdrWorkMode::Game && g_hasActive && g_active.requiresPqOutput)
        return f.isTenBit && !f.isScRgb;
    return legacyWantPq;
}

bool NativeHdrProtectionActive(const Settings& s, const shaders::CBFormatFlags& fmtFlags)
{
    const HdrPathInfo p = PathFromFormats(fmtFlags, s.hdrMode);
    const HdrWorkMode mode = ResolveWorkMode(s.hdrWorkMode);
    const bool inputHdr = p.inputPq || p.inputScRgb;
    if (mode == HdrWorkMode::Native)
        return inputHdr;
    // 4.1.2 behaviour generalised: HDR desktop + native HDR input + untouched
    // stock RenoDRT -> do not stack another DRT on an already display-referred
    // image.
    return p.displayHdr && inputHdr && s.hdrMode != 3 && s.hdrContainer == 0 && StockRenoDrt(s);
}

void ApplyHdrMode(Settings& s, const shaders::CBFormatFlags& fmtFlags)
{
    HdrWorkMode mode;
    bool hasProfile = false;
    static thread_local profile::Profile prof;
    static thread_local uint64_t revision=0;
    bool shaderUsable = false;
    static thread_local std::map<std::string, double> values;
    std::string reason;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mutex);
        g_requestedSetting = std::max(0, std::min(3, s.hdrWorkMode));
        mode = ResolveLocked(s.hdrWorkMode, &reason);
        CopyText(g_modeReason, sizeof(g_modeReason), reason);
        g_cachedMode = mode;
        g_cachedModeValid = true;
        g_cachedSetting = g_requestedSetting;
        hasProfile = g_hasActive;
        if (hasProfile && mode == HdrWorkMode::Game) {
            shaderUsable = g_frameReplaced && ShaderUsableLocked(g_active);
            if (g_active.UsesUeLut()) {
                // Silver Palace / UE Extended: the replaced LUT builders feed
                // the game's own post-process chain into the FP16 proxy; the
                // CameraFilters present pass is the final SDR->HDR10 swap-chain
                // pass, so it always applies the profile's tone-map settings
                // (never "already tone mapped by the replacement shader").
                shaderUsable = false;
            }
            if (revision != g_displayRevision) {
                prof = {};
                values.clear();
                prof.gameHdr = g_active.gameHdr;
                prof.handlesToneMap = g_active.handlesToneMap;
                prof.requiresPqOutput = g_active.requiresPqOutput;
                if (g_active.id != "wutheringwaves") {
                    prof.engine = g_active.engine;
                    prof.ueExtended = g_active.ueExtended;
                    prof.ueVersion = g_active.ueVersion;
                    prof.shaderReplacements = g_active.shaderReplacements;
                    prof.settings = g_active.settings;
                    values = g_values;
                }
                revision=g_displayRevision;
            }
        }
    }
    const HdrPathInfo p = PathFromFormats(fmtFlags, s.hdrMode);
    const bool inputHdr = p.inputPq || p.inputScRgb;
    s.ueDisplay = false;
    s.ueHighlightSat = 1.0f;
    s.ueHudGain = s.ueTextGain = 1.0f;
    s.ueSubtitleOffset=0.f;
    s.effectiveGameHdr = mode == HdrWorkMode::Game && hasProfile && prof.gameHdr;
    s.effectiveGameHdrShader = s.effectiveGameHdr && shaderUsable;
    s.effectiveGameHdrRequiresPq = s.effectiveGameHdr && hasProfile && prof.requiresPqOutput;
    s.effectiveNativeHdr = mode == HdrWorkMode::Native;

    if (mode == HdrWorkMode::Native) {
        // Preserve the game's native HDR output: no second tone map, no
        // SDR->HDR promotion, no AutoHDR / gamut expansion.
        s.hdrMode = 0;
        s.hdrLocal = 0.0f;
        s.hdrBlack = 0.0f;
        s.hdrBoost = 1.0f;
        s.gamutExpand = 0.0f;
        if (inputHdr && StockRenoDrt(s))
            s.toneCurve = 0;
        return;
    }

    if (mode == HdrWorkMode::Game && hasProfile && prof.gameHdr) {
        if (shaderUsable && prof.handlesToneMap) {
            // The replacement game shader already tone maps (and applies UI
            // brightness). Keep the present pass as a light container/grade
            // pass so it does not stack a second tone curve.
            s.toneCurve = 0;
            s.hdrMode = 0;
            s.hdrLocal = 0.0f;
            s.hdrBlack = 0.0f;
            s.hdrBoost = 1.0f;
            s.gamutExpand = 0.0f;
        } else if (!shaderUsable) {
            // Settings-only fallback: map the standard RenoDX settings onto
            // CameraFilters' present-pass controls until shader rules are
            // converted/verified.
            const auto val = [&](const char* key, double fallback) {
                if (const profile::SettingDef* d = profile::FindSetting(prof, key)) {
                    auto it = values.find(d->key);
                    double v = it != values.end() ? it->second : d->defaultValue;
                    v = std::max(d->minValue, std::min(d->maxValue, v));
                    return v * d->parseScale;
                }
                return fallback;
            };
            if (const profile::SettingDef* pk = profile::FindSetting(prof, "toneMapPeakNits")) {
                (void)pk;
                s.hdrPeakNits = std::max(100.0f, static_cast<float>(val("toneMapPeakNits", 1000.0)));
            }
            if (const profile::SettingDef* gn = profile::FindSetting(prof, "toneMapGameNits")) {
                (void)gn;
                s.hdrPaperWhite = std::max(100.0f, static_cast<float>(val("toneMapGameNits", 203.0)));
            }
            if (profile::FindSetting(prof, "toneMapType")) {
                const int tm = static_cast<int>(std::lround(val("toneMapType", 0.0)));
                s.toneCurve = tm <= 1 ? 0 : (tm == 2 ? 1 : (tm == 3 ? 8 : (tm == 4 ? 2 : 0)));
            }
            if (profile::FindSetting(prof, "toneMapHueCorrection"))
                s.renoDrtHueCorrection = static_cast<float>(std::max(0.0, std::min(1.0, val("toneMapHueCorrection", 1.0))));
            // Exposure is a linear multiplier in the profile (1 = neutral);
            // CameraFilters exposure is in stops, so map e -> log2(e).
            if (profile::FindSetting(prof, "colorGradeExposure")) {
                const double e = std::max(0.25, val("colorGradeExposure", 1.0));
                s.exposure = std::max(-2.0f, std::min(2.0f, static_cast<float>(std::log2(e))));
            }
            // Contrast / Saturation / Highlights / Shadows use the 0..2
            // (1 = neutral) scale and map 1:1 onto CameraFilters' controls.
            if (profile::FindSetting(prof, "colorGradeHighlights"))
                s.highlights = std::max(-1.0f, std::min(1.0f, static_cast<float>(val("colorGradeHighlights", 1.0) - 1.0)));
            if (profile::FindSetting(prof, "colorGradeShadows"))
                s.shadows = std::max(-1.0f, std::min(1.0f, static_cast<float>(val("colorGradeShadows", 1.0) - 1.0)));
            if (profile::FindSetting(prof, "colorGradeContrast")) {
                // Panel stays 0..2 (1 = neutral) but the applied contrast is
                // softened to 0..1.5: below neutral unchanged, above neutral
                // at half speed, so the slider feels less sensitive.
                const double c = std::max(0.0, std::min(2.0, val("colorGradeContrast", 1.0)));
                const double applied = c <= 1.0 ? c : 1.0 + (c - 1.0) * 0.5;
                s.contrast = static_cast<float>(std::max(0.0, std::min(1.5, applied)));
            }
            if (profile::FindSetting(prof, "colorGradeSaturation")) {
                const double sat = val("colorGradeSaturation", 1.0);
                s.saturation = std::max(0.0f, std::min(2.0f, static_cast<float>(sat)));
            }
            if (prof.UsesUeLut()) {
                uehdr::ApplyDisplay(s, val);
            }
        }
    }
}

void UpdatePath(const shaders::CBFormatFlags& f, int hdrModeSetting)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_lastPath = PathFromFormats(f, hdrModeSetting);
    g_pathValid = true;
}

HdrDiagnostics Diagnostics()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    HdrDiagnostics d;
    HdrPathInfo path = g_lastPath;
    std::string reason;
    const HdrWorkMode requested = static_cast<HdrWorkMode>(std::max(0, std::min(3, g_requestedSetting)));
    const HdrWorkMode active = ResolveLocked(g_requestedSetting, &reason);
    CopyText(d.requestedMode, sizeof(d.requestedMode), HdrWorkModeName(requested));
    CopyText(d.activeMode, sizeof(d.activeMode), HdrWorkModeName(active));
    CopyText(d.modeReason, sizeof(d.modeReason), reason);
    d.gameDetected = g_gameDetected;
    d.profileAvailable = g_hasActive;
    if (g_hasActive) {
        CopyText(d.profileId, sizeof(d.profileId), g_active.id);
        CopyText(d.profileTitle, sizeof(d.profileTitle), g_active.title);
        CopyText(d.profileStatus, sizeof(d.profileStatus), g_active.status);
        CopyText(d.profileTier, sizeof(d.profileTier), g_active.tier);
        d.profileVerified = g_active.verified;
        d.gameHdrCapable = g_active.gameHdr;
        CopyText(d.upstreamCommit, sizeof(d.upstreamCommit), g_active.upstreamCommit.substr(0, 12));
        if (!g_active.upstreamCommit.empty())
            CopyText(d.profileUpdate, sizeof(d.profileUpdate), "Bundled (upstream " + g_active.upstreamCommit.substr(0, 8) + ")");
        else
            CopyText(d.profileUpdate, sizeof(d.profileUpdate), "Bundled");
    } else {
        CopyText(d.profileUpdate, sizeof(d.profileUpdate), "Not available");
    }
    const HdrSpace in = ClassifyInput(path);
    const HdrSpace out = ClassifyOutput(path);
    CopyText(d.inputSpace, sizeof(d.inputSpace), HdrSpaceName(in));
    CopyText(d.outputSpace, sizeof(d.outputSpace), HdrSpaceName(out));
    const bool selected = active == HdrWorkMode::Game && g_hasActive;
    const bool shaderExpected = ShaderUsableLocked(g_active) || (g_hasActive && g_active.UsesUeLut() &&
                                                                 UeRequested(g_requestedSetting));
    d.gameHdrActive = selected && g_frameReplaced && shaderExpected;
    d.replayActive = d.gameHdrActive && g_active.replayLut && g_replayActive.load();
    d.settingsOnlyFallback = selected && !d.gameHdrActive;
    d.settingsOnlyDesign = selected && !shaderExpected;
    if (d.settingsOnlyFallback && !d.settingsOnlyDesign && !g_active.UsesUeLut())
        CopyText(d.activeMode, sizeof(d.activeMode), "Fallback");
    d.nativeHdrProtection = (active == HdrWorkMode::Native && (path.inputPq || path.inputScRgb)) ||
                            (path.displayHdr && (path.inputPq || path.inputScRgb) && active != HdrWorkMode::Game &&
                             active != HdrWorkMode::Native);
    d.reShadeRequired = false;
    d.conflictReShade = g_modules.reShadeOrRenoDx;
    d.conflictOtherTool = g_modules.otherHdrTool;
    d.conflictPqMismatch = g_pathValid && path.inputPq && !path.outputPq;
    if (!g_modules.detail.empty())
        CopyText(d.conflictDetail, sizeof(d.conflictDetail), g_modules.detail);
    d.shaderRulesTotal = g_shaderRulesTotal;
    d.shaderRulesUsable = g_shaderRulesUsable;
    d.psoReplaced = g_psoReplaced;
    d.drawsRedirected = g_drawsRedirected;
    d.fallbacks = g_fallbacks;
    d.resourceUpgradeActive = selected && !g_active.resourceRules.empty() && ShaderUsableLocked(g_active) &&
                              (g_active.verified || g_active.LocalShaderQA(g_requestedSetting) || (g_active.UsesUeLut() && UeRequested(g_requestedSetting)));
    d.resourcesUpgraded = g_resourcesUpgraded;
    d.viewsRemapped = g_viewsRemapped;
    CopyText(d.lastReplaceError, sizeof(d.lastReplaceError), g_lastError);
    d.captureAvailable = g_captureAvailable;
    if (g_captureAvailable) {
        d.psoCaptured = g_captureStats.psoCaptured;
        d.pixelShaders = g_captureStats.pixelShaders;
        d.hashMatches = g_captureStats.hashMatches;
        d.formatRejected = g_captureStats.formatRejected;
        d.streamPipelines = g_captureStats.streamPipelines;
        d.streamParseFailures = g_captureStats.streamParseFailures;
        d.pipelineLibraries = g_captureStats.pipelineLibraries;
        d.libraryLoads = g_captureStats.libraryLoads;
        CopyText(d.detectedFormat, sizeof(d.detectedFormat), g_captureStats.lastFormat);
        const bool gameSelected = active == HdrWorkMode::Game && g_hasActive;
        const char* status = "No DX12 PSO captured after hook install";
        if (d.gameHdrActive && gameSelected)
            status = "Replacement active (draws redirected)";
        else if (gameSelected && g_active.UsesUeLut() && d.drawsRedirected>0)
            status = "Waiting for next UE LUT draw";
        else if (d.drawsRedirected > 0 && !gameSelected)
            status = "Replacement inactive (mode or conflict)";
        else if (d.psoReplaced > 0)
            status = "PSO replaced; no redirected draw recorded";
        else if (d.hashMatches > 0 && d.formatRejected >= d.hashMatches)
            status = "Format incompatible";
        else if (d.hashMatches > 0)
            status = "Hash matched; PSO replacement failed";
        else if (d.psoCaptured > 0)
            status = "No shader hash match";
        CopyText(d.captureStatus, sizeof(d.captureStatus), status);
    } else {
        const bool gameSelected = active == HdrWorkMode::Game && g_hasActive;
        CopyText(d.captureStatus, sizeof(d.captureStatus),
                 gameSelected && g_hasActive && profile::HasUsableShader(g_active)
                     ? "DX12 runtime not initialized (restart required)"
                     : "DX12 runtime not initialized");
    }
    return d;
}

std::string BuildDiagnosticsText()
{
    const HdrDiagnostics d = Diagnostics();
    char buf[2400];
    std::snprintf(buf, sizeof(buf),
                  "Game HDR diagnostics\n"
                  "  game detected: %s | profile: %s (%s, tier %s, verified=%d)\n"
                  "  mode: %s (%s) | input: %s | output: %s\n"
                  "  game HDR active: %d | settings-only fallback: %d | native protection: %d\n"
                  "  shader rules: %d/%d usable | PSO replaced: %d | draws redirected: %d | fallbacks: %d\n"
                  "  resource upgrades: active=%d upgraded=%d views=%d\n"
                  "  capture: PSO=%d PS=%d hashMatches=%d formatRejected=%d stream=%d(parseFail=%d) library=%d(loads=%d)\n"
                  "  replacement status: %s | detected format: %s\n"
                  "  conflicts: reshade/renodx=%d other=%d pq-mismatch=%d %s\n"
                  "  ReShade required: No | profile update: %s | last error: %s\n",
                  d.gameDetected ? "yes" : "no", d.profileAvailable ? d.profileId : "none", d.profileStatus,
                  d.profileAvailable ? d.profileTier : "-", d.profileVerified ? 1 : 0, d.activeMode, d.modeReason,
                  d.inputSpace, d.outputSpace, (d.gameHdrActive && !d.settingsOnlyFallback) ? 1 : 0, d.settingsOnlyFallback ? 1 : 0,
                  d.nativeHdrProtection ? 1 : 0, d.shaderRulesUsable, d.shaderRulesTotal, d.psoReplaced,
                  d.drawsRedirected, d.fallbacks, d.resourceUpgradeActive ? 1 : 0, d.resourcesUpgraded,
                  d.viewsRemapped, d.psoCaptured, d.pixelShaders, d.hashMatches, d.formatRejected,
                  d.streamPipelines, d.streamParseFailures, d.pipelineLibraries, d.libraryLoads,
                  d.captureStatus, d.detectedFormat[0] ? d.detectedFormat : "-",
                  d.conflictReShade ? 1 : 0, d.conflictOtherTool ? 1 : 0,
                  d.conflictPqMismatch ? 1 : 0, d.conflictDetail, d.profileUpdate,
                  d.lastReplaceError[0] ? d.lastReplaceError : "-");
    return std::string(buf);
}

void ReportShaderRuleStats(int total, int usable)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_shaderRulesTotal = total;
    g_shaderRulesUsable = usable;
}

void ReportPsoReplaced()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    ++g_psoReplaced;
}

void ReportDrawRedirected()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    ++g_drawsRedirected;
}

void ReportReplacementFallback(const char* error)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    ++g_fallbacks;
    if (error && *error)
        CopyText(g_lastError, sizeof(g_lastError), error);
}

void ReportResourcesUpgraded(int resources, int views)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_resourcesUpgraded += resources;
    g_viewsRemapped += views;
}

void ReportCaptureStats(const HdrCaptureStats& stats)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    g_captureStats = stats;
    g_captureAvailable = true;
}

void ReportRuntimeStats(int psoDelta, int drawDelta, int fallbackDelta, const char* lastError)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if(trial.running){
        if(drawDelta>0) rejectedFrames=0;
        else if(fallbackDelta>0 && ++rejectedFrames>=120){
            trial.running=false;
            trial.failed=true;
            trial.enabled=false;
            g_hasActive=false;
            g_frameReplaced=false;
            ++g_profileRevision;
            g_cachedModeValid=false;
            HANDLE h=lease.exchange(nullptr);
            if(h) CloseHandle(h); // leave the recovery marker until explicit consent
            logg::Write("gamehdr: pilot disabled after 120 rejected frames");
            return;
        }
    }
    g_psoReplaced += psoDelta;
    if (drawDelta > 0)
        g_frameReplaced = true;
    else if (!(g_hasActive && g_active.UsesUeLut()))
        g_frameReplaced = false; // wuwa/legacy replace every frame
    if (drawDelta > 0 && !g_drawsRedirected)
        logg::Write("gamehdr: first redirected draw profile=%s", g_active.id.c_str());
    g_drawsRedirected += drawDelta;
    g_fallbacks += fallbackDelta;
    if (lastError && *lastError)
        CopyText(g_lastError, sizeof(g_lastError), lastError);
}

void ReportUeReplay(bool active) { g_replayActive.store(active,std::memory_order_relaxed); }

void ReportUeReplacementState(bool active)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!active) {
        g_replayActive=false;
        g_frameReplaced = false;
        return;
    }
    // Keep the active state once the replaced LUT builder has redirected at
    // least one draw; it is not drawn on every frame, so clearing this on a
    // zero-draw frame made the menu report "fallback / no replacement draw"
    // even while RenoDX HDR was armed and working.
    // ReportRuntimeStats latches a fresh draw. Lifetime counters survive disable.
}

void ReportLastError(const char* error)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (error)
        CopyText(g_lastError, sizeof(g_lastError), error);
}

ConflictScan ScanModuleConflicts(const std::vector<std::string>& moduleNamesLower)
{
    ConflictScan scan;
    std::string details;
    auto add = [&](const std::string& name) {
        if (!details.empty())
            details += ", ";
        details += name;
    };
    for (const auto& raw : moduleNamesLower) {
        std::string m = raw;
        for (char& c : m)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (m.find("renodx") != std::string::npos || m.find("reshade") != std::string::npos) {
            scan.reShadeOrRenoDx = true;
            add(raw);
        } else if (m.find("specialk") != std::string::npos || m.find("dxvk") != std::string::npos ||
                   m.find("vkd3d") != std::string::npos || m.find("magpie") != std::string::npos) {
            scan.otherHdrTool = true;
            add(raw);
        }
    }
    scan.detail = details;
    return scan;
}

bool ActiveProfileConflictFree(std::string* reason)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (g_modules.reShadeOrRenoDx) {
        if (reason)
            *reason = "ReShade/RenoDX module detected (" + g_modules.detail + ")";
        return false;
    }
    if (g_modules.otherHdrTool) {
        if (reason)
            *reason = "Other HDR tool detected (" + g_modules.detail + ")";
        return false;
    }
    return true;
}

} // namespace gamehdr
} // namespace cfx

namespace cfx {
namespace filter {
void GetProfileValuesSnapshot(std::map<std::string, double>& out)
{
    gamehdr::GetProfileValuesSnapshot(out);
}
} // namespace filter
} // namespace cfx
