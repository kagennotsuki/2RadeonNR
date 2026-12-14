// ngx_f18_backend.cpp -- "NGX feature 18" backend (drives dlssnr_core.dll as the NR runtime)
//
// Scope: seam layer only.
//   1) load dlssnr_core.dll and run the standard NGX flow (Init -> GetCapabilityParameters -> CreateFeature(18))
//   2) hand colour / motion / output to EvaluateFeature every frame
//   3) expose the answer texture for the caller to copy out
// The core (slot ring / cross-card / compose / present / diagnostics) is untouched.
//
// Measured invariants for dlssnr_core.dll NGX feature 18:
//   * the parameter block MUST come from GetCapabilityParameters() (not AllocateParameters)
//   * CreationNodeMask / VisibilityNodeMask = 1 at create time
//   * every subrect is written each frame (including OutputSubrect width/height)
//   * the OUTPUT texture MUST carry D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, otherwise the
//     core's UAV barrier is rejected, the list goes into an error state, Close() fails and the
//     device is removed (0x887A0001) -- measured, and proved by A/B
//   * the answer must NOT be read right after Evaluate in the same list (garbage); the caller
//     copies it in a later submission -- measured
//   * depth is optional and passed when available for motion-vector lookup
//
#include <windows.h>
#include <d3d12.h>
#include "nr_core_extensions.h"
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>

// ------------------------------------------------------------------ logging (next to our module)
extern "C" int CoreDiagLogEnabled();
static FILE* g_log = nullptr;
static SRWLOCK g_ngxLogLock = SRWLOCK_INIT;
static std::string NgxDir();
static void NgxLogOpenLocked() {
    if (g_log) return;
    std::string p = NgxDir() + "ngx_backend.log";
    g_log = _fsopen(p.c_str(), "w", _SH_DENYNO);
}
static void NgxLog(const char* fmt, ...) {
    const bool enabled = (CoreDiagLogEnabled() != 0);
    if (!enabled && !g_log) return;
    AcquireSRWLockExclusive(&g_ngxLogLock);
    if (!CoreDiagLogEnabled()) {
        if (g_log) { fclose(g_log); g_log = nullptr; }
        ReleaseSRWLockExclusive(&g_ngxLogLock);
        return;
    }
    if (!g_log) NgxLogOpenLocked();
    if (g_log) {
        va_list ap; va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_ngxLogLock);
}
static std::string NormalizeStorageDir(std::string dir) {
    if (dir.size() > 11) {
        const char* tail = dir.c_str() + (dir.size() - 11);
        if (_stricmp(tail, "\\_storage_\\") == 0 || _stricmp(tail, "/_storage_/") == 0 ||
            _stricmp(tail, "\\_storage_/") == 0 || _stricmp(tail, "/_storage_\\") == 0) {
            dir.resize(dir.size() - 10);
        }
    }
    return dir;
}
static std::string ExeDir() {
    char p[MAX_PATH] = { 0 };
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    char* s = strrchr(p, '\\'); if (s) s[1] = 0;
    return NormalizeStorageDir(std::string(p));
}
static std::string NgxDir() {
#ifdef TWO_RADEON_NR_ASI_BUILD
    return ExeDir();
#else
    char p[MAX_PATH] = { 0 };
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&NgxDir, &self);
    GetModuleFileNameA(self, p, MAX_PATH);
    char* s = strrchr(p, '\\'); if (s) s[1] = 0;
    return NormalizeStorageDir(std::string(p));
#endif
}
static void NgxLogOpen() {
    if (!CoreDiagLogEnabled()) return;
    AcquireSRWLockExclusive(&g_ngxLogLock);
    NgxLogOpenLocked();
    ReleaseSRWLockExclusive(&g_ngxLogLock);
}

// ------------------------------------------------------------------ NGX parameter block (17 slots)
#include "nr_ngx_param.h"
#include "ngx_nvidia_backend.h"
#include "nr_backend_config.h"
#include "nr_nv_model.h"
#include "nr_gpu_timing.h"
typedef int (*PFN_Init)(unsigned long long, const wchar_t*, ID3D12Device*, const void*, int);
typedef int (*PFN_Alloc)(void**);
typedef int (*PFN_Destroy)(void*);
typedef int (*PFN_Create)(ID3D12GraphicsCommandList*, int, void*, void**);
typedef int (*PFN_Eval)(ID3D12GraphicsCommandList*, const void*, const void*, void*);
typedef int (*PFN_Release)(void*);
typedef int (*PFN_Shutdown1)(ID3D12Device*);
using PFN_CoreStatus = int (*)(TwoRadeonNrStatus*);
using PFN_CoreProduced = unsigned (*)();
static std::atomic<PFN_CoreStatus> g_coreStatus{nullptr};
using PFN_CoreProcessing = void (*)(const NrProcessing::Frame*);
static std::atomic<PFN_CoreProcessing> g_coreProcessing{nullptr};
using PFN_CoreHdr = void (*)(const NrProcessing::HdrPayload*);
static std::atomic<PFN_CoreHdr> g_coreHdr{nullptr};
static std::atomic<bool> g_coreHasProduced{false};

static const int NGX_OK = 0x1;

static struct {
    HMODULE mod = nullptr;
    PFN_Init Init = nullptr;
    PFN_Alloc GetCap = nullptr;
    PFN_Destroy DestroyParams = nullptr;
    PFN_Create Create = nullptr;
    PFN_Eval Eval = nullptr;
    PFN_Release Release = nullptr;
    PFN_Shutdown1 Shutdown1 = nullptr;
    PFN_CoreProduced Produced = nullptr;
    bool preHistory = true, newNoise = true;
    float postHistory = 1.0f;

    static constexpr unsigned kMaxSlots = 8u;
    ID3D12Device* dev = nullptr;
    NgxParam* params = nullptr;
    void* handles[kMaxSlots] = {};
    bool slotResetPending[kMaxSlots] = {};
    unsigned handleCount = 0u;
    ID3D12Resource* out = nullptr;     // answer texture (UAV)
    unsigned w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool tried = false, ok = false;
    float intensity = 1.0f;
    unsigned style = 0u;
    float localTone = 1.0f;
    float localStruct = 1.0f;
    float skinStruct = -1.0f;
    unsigned useAutoMask = 0u;
    bool neutralOverride = false;
} g_nb;

// ------------------------------------------------------------------ helpers
static ID3D12Resource* NgxMakeAnswerTex(ID3D12Device* dev, unsigned w, unsigned h, DXGI_FORMAT fmt) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // must allow UAV: the core writes the answer with a UAV (measured; without it the device is removed)
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // shared: the core imports it into its own Vulkan device ("sampled in place")
    ID3D12Resource* r = nullptr;
    HRESULT hr = dev->CreateCommittedResource(&hp, NrBackend::nvidia()?D3D12_HEAP_FLAG_NONE:D3D12_HEAP_FLAG_SHARED, &td,
                                              NrBackend::nvidia()?D3D12_RESOURCE_STATE_UNORDERED_ACCESS:D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        NgxLog("!! answer texture failed 0x%08X (fmt=%d shared+UAV)", (unsigned)hr, (int)fmt);
        return nullptr;
    }
    return r;
}

static void NbSetU(NgxParam* p, const char* n, unsigned v) { p->Set(n, v); }
static void NbSetF(NgxParam* p, const char* n, float v) { p->Set(n, v); }
static void NbSetR(NgxParam* p, const char* n, ID3D12Resource* v) { p->Set(n, v); }

static float NbClampControl(float v, float lo, float hi, float def) {
    if (v >= lo && v <= hi) return v;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return def;
}

static void NbApplyStyleControls(NgxParam* p, unsigned slotIndex = 0u) {
    NbSetF(p, "DLSSNR.Intensity", g_nb.neutralOverride ? 1.0f : g_nb.intensity);
    NbSetU(p, "DLSSNR.Style", g_nb.neutralOverride ? 0u : g_nb.style);
    // Multi-pass stacking (Interleaved slot >= 1): follow DLSSNR-AMD/OptiScaler PassTuning where
    // LocalTone defaults to 0 on passes 2+ so repeated local tone compression does not wash out contrast/color.
    NbSetF(p, "DLSSNR.LocalToneStrength", (slotIndex == 0u) ? g_nb.localTone : 0.0f);
    NbSetF(p, "DLSSNR.LocalStructureStrength", g_nb.localStruct);
    NbSetF(p, "DLSSNR.SkinStructureStrength", g_nb.skinStruct);
    NbSetU(p, "DLSSNR.UseAutoMask", g_nb.useAutoMask);
}

extern "C" void NgxBackendSetNeutralOverride(bool neutral) {
    g_nb.neutralOverride = neutral;
}

// Native feature ownership stays on the worker. ResetNgxBatch waits for the
// preceding Eval submission. Size changes also drain downstream readers.
static NvidiaNR::Session nvSession;
static NvidiaNR::Feature nvSlots[8];
static NvidiaNR::Controls nvApplied;

static bool nvProduced=false;
// Worker calls this only after fencing the previous evaluation and its consumers.
extern "C" void NgxRetireNvModel(){
    for(unsigned i=0;i<8;++i){
        nvSession.retire(nvSlots[i]);
        g_nb.slotResetPending[i]=true;
    }
    nvProduced=false;
}
static bool NvEnsure(unsigned w,unsigned h,DXGI_FORMAT fmt,unsigned count) {
    nvProduced=false;
    if (!g_nb.ok || !count || count>8) return false;
    const bool replace=!g_nb.out || w!=g_nb.w || h!=g_nb.h || fmt!=g_nb.fmt;
    for(unsigned i=0;i<8;i++){
        if(replace || i>=count) {
            nvSession.retire(nvSlots[i]);
            g_nb.slotResetPending[i]=true;
        }
    }
    if(replace){
        if(g_nb.out) g_nb.out->Release();
        g_nb.out=NgxMakeAnswerTex(g_nb.dev,w,h,fmt);
        if(!g_nb.out) return false;
        g_nb.w=w; g_nb.h=h; g_nb.fmt=fmt;
        NgxLog("NVIDIA answer %ux%u format=%u",w,h,unsigned(fmt));
    }
    g_nb.handleCount=count;
    return true;
}
extern "C" void NgxNativeControls(float intensity,unsigned style,float tone,float structure,float skin,bool mask) {
    const NvidiaNR::Controls next{intensity,structure,tone,skin,int(style),int(mask)};
    nvApplied=next;
}
static bool NvEval(NvidiaNR::Cmd cmd,NvidiaNR::Res color,NvidiaNR::Res motion,NvidiaNR::Res depth,
                   unsigned w,unsigned h,bool reset,bool inverted,float sx,float sy,unsigned slot){
    nvProduced=false;
    if(!g_nb.ok || !color || !g_nb.out || w!=g_nb.w || h!=g_nb.h || slot>=g_nb.handleCount) return false;
    if(reset) for(auto& flag:g_nb.slotResetPending) flag=true;
    auto c=nvApplied;
    if(g_nb.neutralOverride){c.intensity=1; c.style=0;}
    if(slot) c.tone=0;
    auto& f=nvSlots[slot];
    try{
        if(!f.handle){
            const auto start=GetTickCount64();
            f=nvSession.make(cmd,w,h,c,NvidiaNR::ModelPreset(NrNvModel::worker.active));
            NgxLog("NV model preset=%d slot=%u create_cpu_ms=%llu",int(f.preset),slot,GetTickCount64()-start);
            g_nb.slotResetPending[slot]=true;
            NgxLog("NVIDIA create %ux%u slot=%u intensity=%.3f style=%d",w,h,slot,c.intensity,c.style);
        }
        // The existing forwarder writes all six values to the private block on every Evaluate.
        f.controls=c;
        NrGpuTiming::eval.begin(cmd);
        nvSession.record(cmd,f,color,motion,depth,g_nb.out,g_nb.slotResetPending[slot],inverted,sx,sy);
        NrGpuTiming::eval.end(cmd);
        g_nb.slotResetPending[slot]=false;
        nvProduced=true;
        return true;
    }catch(const std::exception& e){
        NgxLog("NVIDIA evaluation failed: %s",e.what());
        return false;
    }
}
// ------------------------------------------------------------------ public
extern "C" bool NgxBackendLoad(ID3D12Device* dev, bool amdRender) {
    NgxLogOpen();
    if (g_nb.tried) return g_nb.ok && (!NrBackend::nvidia() || dev==g_nb.dev);
    g_nb.tried = true;
    g_nb.dev = dev;
    if(NrBackend::nvidia()){
        try{
            auto runtime=NrBackend::root()/L"2radeonnr-nvidia";
            const bool dual=NvidiaNR::hasDualModels(runtime/L"nvngx_dlssnr.dll");
            nvSession.amdRender=amdRender; nvSession.trace=[](const char* msg){NgxLog("%s",msg);}; NgxLog("NVIDIA amdRender=%d preloaded=%d",int(amdRender),int(GetModuleHandleW(L"_nvngx.dll")!=nullptr)); nvSession.bind(dev,runtime,runtime/L"cache");
            NrNvModel::supported.store(dual?1:0);
            NgxLog("NVIDIA native bound float slot=%d dualPreset=%d",nvSession.floatSlot,int(dual));
            g_nb.ok=true;
        }catch(const std::exception& e){NgxLog("NVIDIA bind failed: %s",e.what());}
        return g_nb.ok;
    }

    std::string baseDir = NgxDir();
    std::string path = baseDir + "dlssnr_core.dll";
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::string alt = ExeDir();
        if (GetFileAttributesA((alt + "dlssnr_core.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
            baseDir = alt;
            path = baseDir + "dlssnr_core.dll";
        }
    }
    // Optional: let the core score its own engine inputs (it prints a motion verdict
    // OK / SUSPICIOUS / BAD plus "how many px, what % agree within 1 px"). Opt-in only:
    // enabled when xess_proxy.nrcheck.txt exists next to this module. Must be set BEFORE
    // the core loads, because it reads its switches at init.
    {
        std::string mk = baseDir + "xess_proxy.nrcheck.txt";
        if (GetFileAttributesA(mk.c_str()) != INVALID_FILE_ATTRIBUTES) {
            SetEnvironmentVariableW(L"NR_INPUT_CHECK", L"1");
            NgxLog("input check: NR_INPUT_CHECK=1 (xess_proxy.nrcheck.txt present)");
        }
    }
    g_nb.mod = LoadLibraryA(path.c_str());
    if (!g_nb.mod) {
        NgxLog("!! load failed \"%s\" err=%lu", path.c_str(), GetLastError());
        return false;
    }
    g_nb.Init = (PFN_Init)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_Init");
    g_nb.GetCap = (PFN_Alloc)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_GetCapabilityParameters");
    g_nb.DestroyParams = (PFN_Destroy)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_DestroyParameters");
    g_nb.Create = (PFN_Create)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_CreateFeature");
    g_nb.Eval = (PFN_Eval)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_EvaluateFeature");
    g_nb.Release = (PFN_Release)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_ReleaseFeature");
    g_nb.Shutdown1 = (PFN_Shutdown1)GetProcAddress(g_nb.mod, "NVSDK_NGX_D3D12_Shutdown1");
    g_nb.Produced = reinterpret_cast<PFN_CoreProduced>(GetProcAddress(g_nb.mod, "TwoRadeonNrProducedOutputV1"));
    if (!g_nb.Init || !g_nb.GetCap || !g_nb.Create || !g_nb.Eval) {
        NgxLog("!! missing exports Init=%p GetCap=%p Create=%p Eval=%p",
               (void*)g_nb.Init, (void*)g_nb.GetCap, (void*)g_nb.Create, (void*)g_nb.Eval);
        return false;
    }

    std::wstring wdir; { std::string d = NgxDir(); wdir.assign(d.begin(), d.end()); }
    const int rc = g_nb.Init(0x4631385F53454C46ull /* "F18_SELF" */, wdir.c_str(), dev, nullptr, 0x0000015);
    NgxLog("Init -> 0x%X (sdkPath=%s)", (unsigned)rc, NgxDir().c_str());

    void* p = nullptr;
    const int rcParams = g_nb.GetCap(&p);
    g_nb.params = (NgxParam*)p;
    NgxLog("GetCapabilityParameters -> 0x%X params=%p", (unsigned)rcParams, p);
    if (!g_nb.params) return false;
    g_coreHasProduced.store(g_nb.Produced != nullptr, std::memory_order_release);
    g_coreStatus.store(reinterpret_cast<PFN_CoreStatus>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrGetStatusV1")), std::memory_order_release);
    g_coreProcessing.store(reinterpret_cast<PFN_CoreProcessing>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrSetProcessingV1")), std::memory_order_release);
    g_coreHdr.store(reinterpret_cast<PFN_CoreHdr>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrSetHdrV1")), std::memory_order_release);
    g_nb.ok = true;
    return true;
}

// cl must be an OPEN command list (CreateFeature takes the device from it)
extern "C" bool NgxBackendEnsure(ID3D12GraphicsCommandList* cl, unsigned w, unsigned h,
                                 DXGI_FORMAT fmt, unsigned slotCount = 1u) {
    if(NrBackend::nvidia()) return NvEnsure(w,h,fmt,slotCount);
    if (!g_nb.ok) return false;
    slotCount = (slotCount < 1u) ? 1u : ((slotCount > g_nb.kMaxSlots) ? g_nb.kMaxSlots : slotCount);
    const bool dimOrFmtChanged = (g_nb.w != w || g_nb.h != h || g_nb.fmt != fmt);
    if (!dimOrFmtChanged && g_nb.out && slotCount <= g_nb.handleCount) {
        bool allOk = true;
        for (unsigned i = 0; i < slotCount; ++i) {
            if (!g_nb.handles[i]) { allOk = false; break; }
        }
        if (allOk) return true;
    }
    if (dimOrFmtChanged) {
        for (unsigned i = 0; i < g_nb.kMaxSlots; ++i) {
            if (g_nb.handles[i] && g_nb.Release) g_nb.Release(g_nb.handles[i]);
            g_nb.handles[i] = nullptr;
            g_nb.slotResetPending[i] = true;
        }
        g_nb.handleCount = 0u;
        if (g_nb.out) { g_nb.out->Release(); g_nb.out = nullptr; }
        g_nb.fmt = DXGI_FORMAT_UNKNOWN;
        NgxLog("format/size changed -> rebuild features (%ux%u fmt=%d slots=%u)", w, h, (int)fmt, slotCount);
    }
    if (!g_nb.out) {
        g_nb.out = NgxMakeAnswerTex(g_nb.dev, w, h, fmt);
        if (!g_nb.out) return false;
        NgxLog("answer texture ready %ux%u fmt=%d shared+UAV", w, h, (int)fmt);
    }
    NgxParam* P = g_nb.params;
    NbSetU(P, "DLSSNR.Enabled", 1u);
    NbSetU(P, "DLSSNR.Width", w);
    NbSetU(P, "DLSSNR.Height", h);
    NbSetU(P, "CreationNodeMask", 1u);
    NbSetU(P, "VisibilityNodeMask", 1u);
    NbSetU(P, "DLSSNR.Hint.Render.Preset", 0u);
    NbSetU(P, "DLSSNR.UICorrection", 1u);

    for (unsigned i = 0; i < slotCount; ++i) {
        if (g_nb.handles[i]) continue;
        NbApplyStyleControls(P, i);
        void* hnd = nullptr;
        const int rc = g_nb.Create(cl, 18, g_nb.params, &hnd);
        NgxLog("CreateFeature(18) slot=%u -> 0x%X handle=%p (%ux%u fmt=%d)",
               i, (unsigned)rc, hnd, w, h, (int)fmt);
        if (rc != NGX_OK || !hnd) { g_nb.ok = false; return false; }
        g_nb.handles[i] = hnd;
        g_nb.slotResetPending[i] = true;
    }
    if (slotCount > g_nb.handleCount) g_nb.handleCount = slotCount;
    g_nb.w = w; g_nb.h = h; g_nb.fmt = fmt;
    return true;
}

// Called every frame. Records into cl only; submission stays with the caller.
// mv/depth may be null. Scales are UV ratios, same unit our residual
// reprojection uses, so the core's own verdict (motion: OK / SUSPICIOUS / BAD) can tune them.
extern "C" bool NgxBackendEval(ID3D12GraphicsCommandList* cl, ID3D12Resource* color, ID3D12Resource* mv,
                               ID3D12Resource* depth, unsigned w, unsigned h, bool reset,
                               bool depthInverted, float mvScaleX, float mvScaleY, unsigned slotIndex,
                               const NrProcessing::Frame* processing,
                               const NrProcessing::HdrPayload* hdr = nullptr) {
    if(NrBackend::nvidia()) return NvEval(cl,color,mv,depth,w,h,reset,depthInverted,mvScaleX,mvScaleY,slotIndex);
    if (!g_nb.ok || !cl || !color) return false;
    if (slotIndex >= g_nb.kMaxSlots || !g_nb.handles[slotIndex]) slotIndex = 0u;
    void* activeHandle = g_nb.handles[slotIndex];
    if (!activeHandle) return false;
    if (reset) {
        for (unsigned i = 0; i < g_nb.kMaxSlots; ++i) g_nb.slotResetPending[i] = true;
    }
    const bool useReset = g_nb.slotResetPending[slotIndex];

    NgxParam* P = g_nb.params;
    NbSetR(P, "DLSSNR.Color", color);
    NbSetR(P, "DLSSNR.Output", g_nb.out);
    NbSetU(P, "DLSSNR.Enabled", 1u);
    NbSetU(P, "DLSSNR.Width", w);
    NbSetU(P, "DLSSNR.Height", h);
    NbSetU(P, "DLSSNR.DepthInverted", depthInverted ? 1u : 0u);
    NbSetU(P, "DLSSNR.Reset", useReset ? 1u : 0u);
    if (NgxBackendHas010()) {
        NbSetU(P, "DLSSNR.2RadeonNR.PreHistory", g_nb.preHistory ? 1u : 0u);
        NbSetF(P, "DLSSNR.2RadeonNR.PostHistory", g_nb.postHistory);
        NbSetU(P, "DLSSNR.2RadeonNR.NewNoiseEveryFrame", g_nb.newNoise ? 1u : 0u);
    }
    // colour / output: whole allocation (origin must be zero)
    NbSetU(P, "DLSSNR.ColorSubrectBaseX", 0u);
    NbSetU(P, "DLSSNR.ColorSubrectBaseY", 0u);
    NbSetU(P, "DLSSNR.ColorSubrectWidth", w);
    NbSetU(P, "DLSSNR.ColorSubrectHeight", h);
    NbSetU(P, "DLSSNR.OutputSubrectBaseX", 0u);
    NbSetU(P, "DLSSNR.OutputSubrectBaseY", 0u);
    NbSetU(P, "DLSSNR.OutputSubrectWidth", w);
    NbSetU(P, "DLSSNR.OutputSubrectHeight", h);
    // depth: whole allocation when present (single-pass MV lookup & Interleaved disocclusion)
    NbSetU(P, "DLSSNR.DepthSubrectBaseX", 0u);
    NbSetU(P, "DLSSNR.DepthSubrectBaseY", 0u);
    NbSetR(P, "DLSSNR.Depth", depth);
    if (depth) {
        NbSetU(P, "DLSSNR.DepthSubrectWidth", w);
        NbSetU(P, "DLSSNR.DepthSubrectHeight", h);
    } else {
        NbSetU(P, "DLSSNR.DepthSubrectWidth", 0u);
        NbSetU(P, "DLSSNR.DepthSubrectHeight", 0u);
    }
    // motion vectors: whole allocation when present
    NbSetU(P, "DLSSNR.MVecSubrectBaseX", 0u);
    NbSetU(P, "DLSSNR.MVecSubrectBaseY", 0u);
    NbSetR(P, "DLSSNR.MVec", mv);
    if (mv) {
        NbSetU(P, "DLSSNR.MVecSubrectWidth", w);
        NbSetU(P, "DLSSNR.MVecSubrectHeight", h);
        NbSetF(P, "DLSSNR.MVecScaleX", mvScaleX);
        NbSetF(P, "DLSSNR.MVecScaleY", mvScaleY);
    } else {
        NbSetU(P, "DLSSNR.MVecSubrectWidth", 0u);
        NbSetU(P, "DLSSNR.MVecSubrectHeight", 0u);
        NbSetF(P, "DLSSNR.MVecScaleX", 1.0f);
        NbSetF(P, "DLSSNR.MVecScaleY", 1.0f);
    }
    {
        static int saidMv = -1;
        const int now = mv ? 1 : 0;
        if (saidMv != now) { saidMv = now; NgxLog("MV: %s (scale=%.6f)", mv ? "fed" : "not fed", mv ? mvScaleX : 0.0f); }
    }
    {
        static int saidDep = -1;
        const int nowDep = depth ? (depthInverted ? 2 : 1) : 0;
        if (saidDep != nowDep) {
            saidDep = nowDep;
            NgxLog("Depth: %s (inverted=%u)", depth ? "fed" : "not fed", depthInverted ? 1u : 0u);
        }
    }
    NbApplyStyleControls(P, slotIndex);

    const auto setProcessing = g_coreProcessing.load(std::memory_order_acquire);
    const auto setHdr = g_coreHdr.load(std::memory_order_acquire);
    if (setProcessing && processing) setProcessing(processing);
    if (setHdr && hdr) setHdr(hdr);
    NrGpuTiming::eval.begin(cl);
    const int rc = g_nb.Eval(cl, activeHandle, g_nb.params, nullptr);
    NrGpuTiming::eval.end(cl);
    if (setHdr && hdr) setHdr(nullptr);
    if (setProcessing && processing) setProcessing(nullptr);
    static int bad = 0;
    if (rc != NGX_OK) {
        if ((bad++ % 60) == 0) NgxLog("EvaluateFeature -> 0x%X (failure #%d)", (unsigned)rc, bad);
        return false;
    }
    if (NgxBackendProducedOutput()) g_nb.slotResetPending[slotIndex] = false;
    return true;
}

bool NgxBackendHasProcessing() {
    return g_coreProcessing.load(std::memory_order_acquire) != nullptr;
}

bool NgxBackendHasHdrProcessing() {
    return NgxBackendHasProcessing() && g_coreHdr.load(std::memory_order_acquire) != nullptr;
}

bool NgxBackendHas010() { return g_coreStatus.load(std::memory_order_acquire) != nullptr; }
bool NgxBackendHasOutputStatus() { return g_coreHasProduced.load(std::memory_order_acquire); }
bool NgxBackendProducedOutput() { return NrBackend::nvidia() ? nvProduced : !g_nb.Produced || g_nb.Produced() != 0; }
bool NgxBackendGetCoreStatus(TwoRadeonNrStatus& status) {
    const auto query = g_coreStatus.load(std::memory_order_acquire);
    status.size = sizeof(status);
    return query && query(&status) != 0;
}
void NgxBackendSetTemporalControls(bool preHistory, float postHistory, bool newNoise) {
    g_nb.preHistory = preHistory;
    g_nb.postHistory = postHistory;
    g_nb.newNoise = newNoise;
}

extern "C" void NgxBackendSetControls(float intensity, unsigned style, float localTone,
                                      float localStruct, float skinStruct, unsigned useAutoMask) {
    if(NrBackend::nvidia()) return; // Worker submits the final snapshot after FastPre.
    const float ni = NbClampControl(intensity, 0.0f, 2.0f, 1.0f);
    const unsigned ns = (style <= 2u) ? style : 0u;
    const float nt = NbClampControl(localTone, 0.0f, 2.0f, 1.0f);
    const float nst = NbClampControl(localStruct, 0.0f, 2.0f, 1.0f);
    const float nsk = NbClampControl(skinStruct, -1.0f, 1.0f, -1.0f);
    const unsigned nm = useAutoMask ? 1u : 0u;
    const bool changed = (ni != g_nb.intensity || ns != g_nb.style || nt != g_nb.localTone ||
                          nst != g_nb.localStruct || nsk != g_nb.skinStruct || nm != g_nb.useAutoMask);
    g_nb.intensity = ni;
    g_nb.style = ns;
    g_nb.localTone = nt;
    g_nb.localStruct = nst;
    g_nb.skinStruct = nsk;
    g_nb.useAutoMask = nm;
    if (changed) {
        NgxLog("controls: intensity=%.2f style=%u tone=%.2f struct=%.2f skin=%.2f automask=%u",
               ni, ns, nt, nst, nsk, nm);
    }
}

extern "C" void* NgxBackendOutput() { return (void*)g_nb.out; }
extern "C" DXGI_FORMAT NgxBackendFormat() { return g_nb.fmt; }
extern "C" bool  NgxBackendActive() { return NrBackend::nvidia() ? (g_nb.ok && g_nb.out) : g_nb.ok && g_nb.handleCount > 0u && g_nb.handles[0] != nullptr; }

extern "C" void NgxBackendShutdown() {
    if(NrBackend::nvidia()){
        for(auto& f:nvSlots) nvSession.retire(f);
        if(g_nb.out) g_nb.out->Release();
        g_nb.out=nullptr; g_nb.ok=false; nvProduced=false;
        return;
    }
    for (unsigned i = 0; i < g_nb.kMaxSlots; ++i) {
        if (g_nb.handles[i] && g_nb.Release) g_nb.Release(g_nb.handles[i]);
        g_nb.handles[i] = nullptr;
        g_nb.slotResetPending[i] = false;
    }
    g_nb.handleCount = 0u;
    if (g_nb.Shutdown1 && g_nb.dev) g_nb.Shutdown1(g_nb.dev);
    g_nb.out = nullptr;
    g_nb.ok = false;
    NgxLog("shutdown");
}
