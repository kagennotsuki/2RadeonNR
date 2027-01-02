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
#include "nr_r3_trace.h"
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
#include "f5_engine/f5_engine_adapter.h"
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
using PFN_CoreBuildProgress = int (*)(TwoRadeonNrBuildProgress*);
using PFN_CoreProduced = unsigned (*)();
static std::atomic<PFN_CoreStatus> g_coreStatus{nullptr};
static std::atomic<PFN_CoreBuildProgress> g_coreBuildProgress{nullptr};
using PFN_CoreProcessing = void (*)(const NrProcessing::Frame*);
static std::atomic<PFN_CoreProcessing> g_coreProcessing{nullptr};
using PFN_CoreHdr = void (*)(const NrProcessing::HdrPayload*);
static std::atomic<PFN_CoreHdr> g_coreHdr{nullptr};
using PFN_CoreLayerExtra = void (*)(const NrProcessing::LayerExtra*);
static std::atomic<PFN_CoreLayerExtra> g_coreLayerExtra{nullptr};
using PFN_CoreLastLayerNet = int (*)(char*, std::uint32_t);
static std::atomic<PFN_CoreLastLayerNet> g_coreLastLayerNet{nullptr};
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

    static constexpr unsigned kMaxSlots = 32u;
    ID3D12Device* dev = nullptr;
    NgxParam* params = nullptr;
    void* handles[kMaxSlots] = {};
    bool slotResetPending[kMaxSlots] = {};
    unsigned handleCount = 0u;
    ID3D12Resource* out = nullptr;     // answer texture A (UAV)
    ID3D12Resource* outAlt = nullptr;  // answer texture B (UAV, lazy-allocated for multi-layer NR chaining)
    ID3D12Resource* lastOut = nullptr; // most recent output texture written by Evaluate
    bool hasLayerCtrlOverride = false;
    TwoRadeonNrLayerControls layerCtrlOverride{};
    ID3D12Resource* layerOutOverride = nullptr;
    bool hasLayerExtraOverride = false;
    NrProcessing::LayerExtra layerExtraOverride{};
    int nvPresetOverride = -1;
    int lastNvPreset = 0;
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
// Set once on the owning DX12 worker, before allocating any feature resources.
static bool workerDirect = false;
extern "C" bool NgxBackendWorkerDirect() { return workerDirect; }
using WorkerSubmit = void (*)(ID3D12CommandQueue*, ID3D12GraphicsCommandList*);
using WorkerListOpened = void (*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*);
static WorkerSubmit workerSubmit = nullptr;
static WorkerListOpened workerListOpened = nullptr;
extern "C" void NgxBackendListOpened(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* alloc) {
    if (workerDirect && workerListOpened) workerListOpened(cl, alloc);
}
extern "C" void NgxBackendSubmitted(ID3D12CommandQueue* q, ID3D12GraphicsCommandList* cl) {
    if (workerDirect) workerSubmit(q, cl);
}
extern "C" void NgxBackendBindWorker(ID3D12CommandQueue* q, ID3D12GraphicsCommandList* cl) {
#if !defined(TWO_RADEON_NR_VULKAN_WORKER)
    if (NrBackend::nvidia() || !g_nb.ok || !g_nb.mod) return;
    if(NrR3::enabled()){
        using Reg=void(*)(decltype(&NrR3::core));
        auto reg=reinterpret_cast<Reg>(GetProcAddress(g_nb.mod,"TwoRadeonNrSetTraceR3"));
        if(reg) reg(&NrR3::core);
        NrR3::log("core.bound module=%p callback=%d",g_nb.mod,int(reg!=nullptr));
    }
    using BindWorker = int (*)(ID3D12Device*, ID3D12CommandQueue*, ID3D12GraphicsCommandList*);
    auto bind = reinterpret_cast<BindWorker>(GetProcAddress(g_nb.mod, "TwoRadeonNrBindWorker011"));
    workerSubmit = reinterpret_cast<WorkerSubmit>(GetProcAddress(g_nb.mod, "TwoRadeonNrSubmitted011"));
    workerListOpened = reinterpret_cast<WorkerListOpened>(GetProcAddress(g_nb.mod, "TwoRadeonNrListOpened011"));
    workerDirect = bind && workerSubmit && bind(g_nb.dev, q, cl) == 1;
    NgxLog("AMD worker direct requested=%d listOpened=%d (actual output in dlssnr-amd.log)",
           int(workerDirect), int(workerListOpened != nullptr));
#endif
}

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
                                              (NrBackend::nvidia() || workerDirect) ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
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

static void NbApplyStyleControls(NgxParam* p, unsigned slotIndex = 0u,
                                 const TwoRadeonNrLayerControls* overrideCtrl = nullptr) {
    if (overrideCtrl) {
        NbSetF(p, "DLSSNR.Intensity", g_nb.neutralOverride ? 1.0f : NbClampControl(overrideCtrl->intensity, 0.0f, 2.0f, 1.0f));
        NbSetU(p, "DLSSNR.Style", g_nb.neutralOverride ? 0u : ((overrideCtrl->style <= 2u) ? overrideCtrl->style : 0u));
        NbSetF(p, "DLSSNR.LocalToneStrength", NbClampControl(overrideCtrl->localTone, 0.0f, 2.0f, 1.0f));
        NbSetF(p, "DLSSNR.LocalStructureStrength", NbClampControl(overrideCtrl->localStruct, 0.0f, 2.0f, 1.0f));
        NbSetF(p, "DLSSNR.SkinStructureStrength", NbClampControl(overrideCtrl->skinStruct, -1.0f, 1.0f, -1.0f));
        NbSetU(p, "DLSSNR.UseAutoMask", overrideCtrl->useAutoMask ? 1u : 0u);
        return;
    }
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

// R2. Single worker owns the slots and the retirement queue. The worker
// fence covers Eval, readback and compose in submission order; R1 separately
// drains presentation and cross-adapter copies before replacing their inputs.
static constexpr unsigned kMaxNvSlots = 32u;
static NvidiaNR::Session nvSession;
static NvidiaNR::Feature nvSlots[kMaxNvSlots];
struct NvFailedCandidate {
    NvidiaNR::Feature feature{};
    bool attempted=false;
    bool submitted=false;
};
static NvFailedCandidate nvFailed[2]{};
static NvidiaNR::Controls nvApplied;
static bool nvProduced=false;
static std::atomic<int> g_nvWarmupStage{0};
static std::atomic<ULONGLONG> g_nvWarmupStartTick{0};
static std::atomic<int> g_nvWarmupPreset{0};

static const char* NvPresetLabel(int preset) {
    switch (preset) {
    case 1: return "NVIDIA DLSS NR (Model A)";
    case 2: return "NVIDIA DLSS NR (Model B)";
    default: return "NVIDIA DLSS NR";
    }
}
static unsigned nvNativeW=0,nvNativeH=0;
static constexpr unsigned nvLimitW=3840,nvLimitH=2160;
static ID3D12Fence* nvFence=nullptr; // owned by the worker
static UINT64 nvLastUse=0;
static UINT64 nvRecordSerial=1;
static UINT64 nvSlotRecord[kMaxNvSlots]{};
struct NvRetired {
    NvidiaNR::Feature slots[kMaxNvSlots]{};
    NvidiaNR::Feature candidate{};
    ID3D12Resource* output=nullptr;
    ID3D12Resource* outputAlt=nullptr;
    ID3D12Fence* fence=nullptr;
    UINT64 value=0;
};
static NvRetired nvPending[8]{};
static void NvSubmitFailed();

extern "C" void NgxNvNativeSize(unsigned w,unsigned h) {
    nvNativeW=w>nvLimitW?nvLimitW:w;
    nvNativeH=h>nvLimitH?nvLimitH:h;
}
extern "C" void NgxNvWillSubmit(ID3D12Fence* fence,UINT64 next) {
    // Publish before ExecuteCommandLists: a failed Signal cannot turn a
    // submitted batch into a completed one. The worker stops on that failure.
    nvFence=fence;
    nvLastUse=next;
    ++nvRecordSerial;
    NvSubmitFailed();
}
static bool NvComplete(ID3D12Fence* fence,UINT64 value) {
    if(!value) return true;
    if(!fence) return false;
    const auto done=fence->GetCompletedValue();
    return done!=UINT64_MAX && done>=value;
}
static void NvRelease(NvRetired& item) {
    for(auto& f:item.slots) if(f.handle) nvSession.retire(f);
    if(item.candidate.handle) nvSession.retire(item.candidate);
    if(item.output) item.output->Release();
    if(item.outputAlt) item.outputAlt->Release();
    if(item.fence) item.fence->Release();
    nvSession.collect();
    item={};
}
static bool NvRetireFailed(unsigned index) {
    auto& pending=nvFailed[index];
    if(!pending.attempted) return true;
    if(!pending.submitted || !nvLastUse) return false;
    NvRetired immediate{};
    auto* dst=&immediate;
    if(!NvComplete(nvFence,nvLastUse)) {
        if(!nvFence) return false;
        dst=nullptr;
        for(auto& e:nvPending) if(!e.fence){dst=&e;break;}
        if(!dst){NgxLog("NV F5 retirement queue full; retaining failed candidate");return false;}
        nvFence->AddRef();
        dst->fence=nvFence;
        dst->value=nvLastUse;
    }
    dst->candidate=pending.feature;
    pending.feature={};
    pending.attempted=false;
    pending.submitted=false;
    NrR3::log("nv.f5.retire_failed index=%u last=%llu deferred=%d",index,nvLastUse,int(dst!=&immediate));
    if(dst==&immediate) NvRelease(immediate);
    return true;
}
static void NvSubmitFailed() {
    for(unsigned i=0;i<2;++i) if(nvFailed[i].attempted){
        nvFailed[i].submitted=true;
        NvRetireFailed(i);
    }
}
static void NvRetryFailed() {
    for(unsigned i=0;i<2;++i) if(nvFailed[i].attempted && nvFailed[i].submitted) NvRetireFailed(i);
}
static unsigned NvFailedFree() {
    unsigned count=0;
    for(const auto& pending:nvFailed) if(!pending.attempted) ++count;
    return count;
}
static bool NvParkFailed(NvidiaNR::Feature& feature) {
    for(auto& pending:nvFailed) if(!pending.attempted){
        pending.feature=feature;
        feature={};
        pending.attempted=true;
        pending.submitted=false;
        return true;
    }
    NgxLog("NV F5 candidate tracking full; retaining ownership without release");
    return false;
}
static void NvCollect() {
    for(auto& e:nvPending) if(e.fence && NvComplete(e.fence,e.value)) NvRelease(e);
    NvRetryFailed();
}
// Transfer ownership only after reserving storage. Queue pressure must
// never cause an immediate release or partially retire a multipass group.
static bool NvRetire(std::uint32_t mask,bool output) {
    if(!mask && !output) return true;
    NvRetired immediate{};
    auto* dst=&immediate;
    if(!NvComplete(nvFence,nvLastUse)) {
        if(!nvFence) return false;
        dst=nullptr;
        for(auto& e:nvPending) if(!e.fence){dst=&e;break;}
        if(!dst){NgxLog("NV R2 retirement queue full; keeping live resources");return false;}
        nvFence->AddRef();
        dst->fence=nvFence;
        dst->value=nvLastUse;
    }
    for(unsigned i=0;i<kMaxNvSlots;++i) if(mask&(1u<<i)){
        dst->slots[i]=nvSlots[i];
        nvSlots[i]={};
        nvSlotRecord[i]=0;
        g_nb.slotResetPending[i]=true;
    }
    if(output){dst->output=g_nb.out;g_nb.out=nullptr;dst->outputAlt=g_nb.outAlt;g_nb.outAlt=nullptr;g_nb.lastOut=nullptr;}
    NrR3::log("nv.retire mask=%x output=%d last=%llu deferred=%d",mask,int(output),nvLastUse,int(dst!=&immediate));
    if(dst==&immediate) NvRelease(immediate);
    return true;
}
extern "C" bool NgxRetireNvModel(){
    NvCollect();
    for(const auto& pending:nvFailed) if(pending.attempted) return false;
    nvProduced=false;
    return NvRetire(0xFFFFFFFFu,false);
}
static bool NvEnsure(unsigned w,unsigned h,DXGI_FORMAT fmt,unsigned count) {
    nvProduced=false;
    NvCollect();
    if(!g_nb.ok || !count || count>kMaxNvSlots || !w || !h || w>nvLimitW || h>nvLimitH) return false;
    const bool replace=!g_nb.out || w!=g_nb.w || h!=g_nb.h || fmt!=g_nb.fmt;
    std::uint32_t mask=0;
    for(unsigned i=0;i<kMaxNvSlots;++i){
        const auto& f=nvSlots[i];
        if(f.handle && (i>=count || (!nvSession.standalone(f) && (w>f.w || h>f.h)))) mask|=1u<<i;
    }
    // Allocate first. If VRAM is exhausted, leave all old owners intact.
    auto* next=replace ? NgxMakeAnswerTex(g_nb.dev,w,h,fmt) : nullptr;
    if(replace && !next) return false;
    if(!NvRetire(mask,replace && g_nb.out)){
        if(next) next->Release();
        return false;
    }
    if(replace){
        NrR3::log("nv.resize old=%ux%u new=%ux%u recreateMask=%x",g_nb.w,g_nb.h,w,h,mask);
        g_nb.out=next;
        g_nb.w=w;g_nb.h=h;g_nb.fmt=fmt;
        for(auto& flag:g_nb.slotResetPending) flag=true;
        NgxLog("NV R2 work=%ux%u nativeCap=%ux%u format=%u retire=%x",w,h,nvNativeW,nvNativeH,unsigned(fmt),mask);
    }
    g_nb.handleCount=count;
    return true;
}
extern "C" void NgxNativeControls(float intensity,unsigned style,float tone,float structure,float skin,bool mask) {
    const NvidiaNR::Controls next{intensity,structure,tone,skin,int(style),int(mask)};
    nvApplied=next;
}
static bool NvRecordF5(NvidiaNR::Feature& f,NvidiaNR::Cmd cmd,NvidiaNR::Res color,
                       NvidiaNR::Res motion,NvidiaNR::Res depth,NvidiaNR::Res output,
                       unsigned w,unsigned h,bool reset,bool inverted,float sx,float sy,
                       const NvidiaNR::Controls& c,unsigned slot) {
    f.controls=c;
    f.workW=w;f.workH=h;
    if(slot<kMaxNvSlots && g_nb.slotResetPending[slot])
        NrR3::log("nv.f5.evaluate slot=%u handle=%p created=%ux%u work=%ux%u reset=%d",
                  slot,f.handle,f.w,f.h,w,h,int(reset));
    if(slot<kMaxNvSlots && &f==&nvSlots[slot]) nvSlotRecord[slot]=nvRecordSerial;
    NrGpuTiming::eval.begin(cmd);
    try{
        nvSession.record(cmd,f,color,motion,depth,output,reset,inverted,sx,sy);
    }catch(...){
        NrGpuTiming::eval.end(cmd);
        throw;
    }
    NrGpuTiming::eval.end(cmd);
    return true;
}
static bool NvCompleteF5(NvidiaNR::Feature& f,NvidiaNR::Res output,unsigned slot) {
    g_nb.lastNvPreset=int(f.preset);
    nvSlotRecord[slot]=nvRecordSerial;
    g_nb.slotResetPending[slot]=false;
    g_nb.lastOut=output;
    nvProduced=true;
    g_nvWarmupStage.store(0,std::memory_order_release);
    return true;
}
static bool NvReplayOldF5(NvidiaNR::Feature& f,NvidiaNR::Cmd cmd,NvidiaNR::Res color,
                          NvidiaNR::Res motion,NvidiaNR::Res depth,NvidiaNR::Res output,
                          unsigned w,unsigned h,bool reset,bool inverted,float sx,float sy,
                          const NvidiaNR::Controls& c,unsigned slot) {
    if(!nvSession.canRecord(f,w,h)) return false;
    try{
        NvRecordF5(f,cmd,color,motion,depth,output,w,h,reset || g_nb.slotResetPending[slot],
                   inverted,sx,sy,c,slot);
        return NvCompleteF5(f,output,slot);
    }catch(const std::exception& e){
        NgxLog("NV F5 old-instance fallback failed: %s",e.what());
        g_nvWarmupStage.store(0,std::memory_order_release);
        return false;
    }
}
static bool NvEvalF5(NvidiaNR::Cmd cmd,NvidiaNR::Res color,NvidiaNR::Res motion,NvidiaNR::Res depth,
                     NvidiaNR::Res output,unsigned w,unsigned h,bool reset,bool inverted,
                     float sx,float sy,unsigned slot,const NvidiaNR::Controls& c,int wantPreset) {
    auto& active=nvSlots[slot];
    const bool activeEngine=nvSession.standalone(active);
    const bool wantEngine=nvSession.routeStandalone(wantPreset);
    const std::uint64_t curF5Gen=nvSession.f5ConfigGen();
    const bool samePreset=active.handle && int(active.preset)==wantPreset;
    const bool sameWorkSize=activeEngine ? (w==active.w && h==active.h) : (w<=active.w && h<=active.h);
    const bool sameBackend=(activeEngine==wantEngine) && (!activeEngine || active.f5Gen==curF5Gen);
    if(active.handle && active.createOk && samePreset && sameWorkSize && sameBackend)
        return NvReplayOldF5(active,cmd,color,motion,depth,output,w,h,reset,inverted,sx,sy,c,slot);
    if(NvFailedFree()<2)
        return NvReplayOldF5(active,cmd,color,motion,depth,output,w,h,reset,inverted,sx,sy,c,slot);

    const unsigned capW=w>nvNativeW?w:nvNativeW;
    const unsigned capH=h>nvNativeH?h:nvNativeH;
    NvidiaNR::Feature candidate;
    bool engine=false;
    try{
        const auto start=GetTickCount64();
        if(g_nvWarmupStartTick.load(std::memory_order_relaxed)==0)
            g_nvWarmupStartTick.store(start,std::memory_order_relaxed);
        g_nvWarmupPreset.store(wantPreset,std::memory_order_relaxed);
        g_nvWarmupStage.store(2,std::memory_order_release);
        candidate=nvSession.makeCandidate(cmd,w,h,capW,capH,c,NvidiaNR::ModelPreset(wantPreset));
        engine=nvSession.standalone(candidate);
        NgxLog("NV F5 candidate engine=%d slot=%u created=%ux%u work=%ux%u create_cpu_ms=%llu",
               int(engine),slot,candidate.w,candidate.h,w,h,GetTickCount64()-start);
        g_nvWarmupStage.store(3,std::memory_order_release);
        NvRecordF5(candidate,cmd,color,motion,depth,output,w,h,true,inverted,sx,sy,c,slot);
        if(active.handle && (nvSlotRecord[slot]==nvRecordSerial || !NvRetire(1u<<slot,false))){
            if(!NvParkFailed(candidate)) return false;
            return NvReplayOldF5(active,cmd,color,motion,depth,output,w,h,reset,inverted,sx,sy,c,slot);
        }
        active=candidate;
        candidate={};
        NvParkFailed(candidate);
        NgxLog("NV F5 candidate committed engine=%d slot=%u",int(engine),slot);
        return NvCompleteF5(active,output,slot);
    }catch(const std::exception& e){
        NgxLog("NV F5 candidate failed: %s",e.what());
        if(!NvParkFailed(candidate)){
            g_nvWarmupStage.store(0,std::memory_order_release);
            return false;
        }
        if(NvReplayOldF5(active,cmd,color,motion,depth,output,w,h,reset,inverted,sx,sy,c,slot)) return true;
        if(nvSession.canRecord(active,w,h)){
            g_nvWarmupStage.store(0,std::memory_order_release);
            return false;
        }
        if(!engine){
            g_nvWarmupStage.store(0,std::memory_order_release);
            return false;
        }
    }

    NvidiaNR::Feature fallback;
    try{
        fallback=nvSession.makeCandidate(cmd,w,h,capW,capH,c,NvidiaNR::ModelPreset(wantPreset));
        if(nvSession.standalone(fallback)) throw std::runtime_error("F5 fallback unexpectedly reused the engine");
        NvRecordF5(fallback,cmd,color,motion,depth,output,w,h,true,inverted,sx,sy,c,slot);
        if(active.handle && (nvSlotRecord[slot]==nvRecordSerial || !NvRetire(1u<<slot,false))){
            if(!NvParkFailed(fallback)) return false;
            g_nvWarmupStage.store(0,std::memory_order_release);
            return false;
        }
        active=fallback;
        fallback={};
        NvParkFailed(fallback);
        NgxLog("NV F5 forwarder fallback committed slot=%u capacity=%ux%u",slot,active.w,active.h);
        return NvCompleteF5(active,output,slot);
    }catch(const std::exception& e){
        NgxLog("NV F5 forwarder fallback failed: %s",e.what());
        if(!NvParkFailed(fallback)) return false;
        g_nvWarmupStage.store(0,std::memory_order_release);
        return false;
    }
}
static bool NvEval(NvidiaNR::Cmd cmd,NvidiaNR::Res color,NvidiaNR::Res motion,NvidiaNR::Res depth,
                   unsigned w,unsigned h,bool reset,bool inverted,float sx,float sy,unsigned slot){
    const bool useLayerCtrl = g_nb.hasLayerCtrlOverride;
    const TwoRadeonNrLayerControls layerCtrl = g_nb.layerCtrlOverride;
    ID3D12Resource* targetOut = g_nb.layerOutOverride ? g_nb.layerOutOverride : g_nb.out;
    const int wantNvPresetOverride = g_nb.nvPresetOverride;
    g_nb.hasLayerCtrlOverride = false;
    g_nb.layerOutOverride = nullptr;
    g_nb.hasLayerExtraOverride = false;
    g_nb.nvPresetOverride = -1;
    nvProduced=false;
    if(!g_nb.ok || !color || !targetOut || w!=g_nb.w || h!=g_nb.h || slot>=g_nb.handleCount) return false;
    if(reset) for(auto& flag:g_nb.slotResetPending) flag=true;
    auto c=nvApplied;
    if (useLayerCtrl) {
        c.intensity = NbClampControl(layerCtrl.intensity, 0.0f, 2.0f, 1.0f);
        c.style = (layerCtrl.style <= 2u) ? int(layerCtrl.style) : 0;
        c.tone = NbClampControl(layerCtrl.localTone, 0.0f, 2.0f, 1.0f);
        c.structure = NbClampControl(layerCtrl.localStruct, 0.0f, 2.0f, 1.0f);
        c.skin = NbClampControl(layerCtrl.skinStruct, -1.0f, 1.0f, -1.0f);
        c.mask = layerCtrl.useAutoMask ? 1 : 0;
    }
    if(g_nb.neutralOverride){c.intensity=1; c.style=0;}
    if(slot && !useLayerCtrl) c.tone=0;
    const int wantPreset = (wantNvPresetOverride > 0) ? wantNvPresetOverride : NrNvModel::worker.active;
    auto& f=nvSlots[slot];
    if(nvSession.standalonePath()) {
        if (nvSession.hasPendingF5Switch()) {
            NvCollect();
            if (nvSession.hasLiveF5Features()) {
                NvRetire(0xFFFFFFFFu, false);
                NvCollect();
            }
            if (nvSession.hasLiveF5Features()) {
                return false;
            }
            nvSession.applyPendingF5Switch();
        }
        return NvEvalF5(cmd,color,motion,depth,targetOut,w,h,reset,inverted,sx,sy,slot,c,wantPreset);
    }
    try{
        if (f.handle && int(f.preset) != wantPreset) {
            if (!NvRetire(1u << slot, false)) return false;
        }
        if(!f.handle){
            const auto start=GetTickCount64();
            if(g_nvWarmupStartTick.load(std::memory_order_relaxed)==0)
                g_nvWarmupStartTick.store(start,std::memory_order_relaxed);
            g_nvWarmupPreset.store(wantPreset,std::memory_order_relaxed);
            g_nvWarmupStage.store(2,std::memory_order_release);
            const unsigned capW=w>nvNativeW?w:nvNativeW;
            const unsigned capH=h>nvNativeH?h:nvNativeH;
            f=nvSession.make(cmd,capW,capH,c,NvidiaNR::ModelPreset(wantPreset));
            NgxLog("NV model preset=%d slot=%u create_cpu_ms=%llu",int(f.preset),slot,GetTickCount64()-start);
            g_nb.slotResetPending[slot]=true;
            NgxLog("NVIDIA create %ux%u slot=%u intensity=%.3f style=%d",w,h,slot,c.intensity,c.style);
            g_nvWarmupStage.store(3,std::memory_order_release);
        }
        g_nb.lastNvPreset = int(f.preset);
        // The existing forwarder writes all six values to the private block on every Evaluate.
        f.controls=c;
        f.workW=w; f.workH=h;
        if(g_nb.slotResetPending[slot]){
            NgxLog("NV R2 evaluate slot=%u capacity=%ux%u work=%ux%u reset=1",slot,f.w,f.h,w,h);
            NrR3::log("nv.evaluate slot=%u handle=%p capacity=%ux%u work=%ux%u reset=1",slot,f.handle,f.w,f.h,w,h);
        }
        NrGpuTiming::eval.begin(cmd);
        nvSession.record(cmd,f,color,motion,depth,targetOut,g_nb.slotResetPending[slot],inverted,sx,sy);
        NrGpuTiming::eval.end(cmd);
        g_nb.slotResetPending[slot]=false;
        g_nb.lastOut = targetOut;
        nvProduced=true;
        g_nvWarmupStage.store(0,std::memory_order_release);
        return true;
    }catch(const std::exception& e){
        g_nvWarmupStage.store(0,std::memory_order_release);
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
            g_nvWarmupStartTick.store(GetTickCount64(),std::memory_order_relaxed);
            g_nvWarmupPreset.store(NrNvModel::worker.active,std::memory_order_relaxed);
            g_nvWarmupStage.store(1,std::memory_order_release);
            auto runtime=NrBackend::root()/L"2radeonnr-nvidia";
            const bool dual=NvidiaNR::hasDualModels(runtime/L"nvngx_dlssnr.dll");
            nvSession.amdRender=amdRender; nvSession.trace=[](const char* msg){NgxLog("%s",msg);}; NgxLog("NVIDIA amdRender=%d preloaded=%d",int(amdRender),int(GetModuleHandleW(L"_nvngx.dll")!=nullptr)); nvSession.bind(dev,runtime,runtime/L"cache");
            NrNvModel::supported.store(dual?1:0);
            NgxLog("NVIDIA native bound float slot=%d dualPreset=%d",nvSession.floatSlot,int(dual));
            g_nb.ok=true;
        }catch(const std::exception& e){
            g_nvWarmupStage.store(0,std::memory_order_release);
            NgxLog("NVIDIA bind failed: %s",e.what());
        }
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
    // Check the payload layout before initializing NGX. Legacy cores silently ignore mismatched frames.
    using SizeFn = uint32_t (*)();
    const auto frameSize = reinterpret_cast<SizeFn>(GetProcAddress(g_nb.mod, "TwoRadeonNrProcessingSize011"));
    const auto hdrSize = reinterpret_cast<SizeFn>(GetProcAddress(g_nb.mod, "TwoRadeonNrHdrSize011"));
    if (!frameSize || !hdrSize || frameSize() != sizeof(NrProcessing::Frame) ||
        hdrSize() != sizeof(NrProcessing::HdrPayload) ||
        !GetProcAddress(g_nb.mod, "TwoRadeonNrSetProcessingV1") || !GetProcAddress(g_nb.mod, "TwoRadeonNrSetHdrV1")) {
        NgxLog("!! core ABI 011 mismatch: processing %u/%u HDR %u/%u; load matching worker and core",
               frameSize ? frameSize() : 0u, unsigned(sizeof(NrProcessing::Frame)),
               hdrSize ? hdrSize() : 0u, unsigned(sizeof(NrProcessing::HdrPayload)));
        // Like the normal shutdown path, retain the module until process exit.
        // 0.1.0 may still have initialization work running after LoadLibrary.
        // tried=true and ok=false prevent retries or calls into this module.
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
    g_coreBuildProgress.store(reinterpret_cast<PFN_CoreBuildProgress>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrGetBuildProgressV1")), std::memory_order_release);
    g_coreProcessing.store(reinterpret_cast<PFN_CoreProcessing>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrSetProcessingV1")), std::memory_order_release);
    g_coreHdr.store(reinterpret_cast<PFN_CoreHdr>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrSetHdrV1")), std::memory_order_release);
    g_coreLayerExtra.store(reinterpret_cast<PFN_CoreLayerExtra>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrSetLayerExtraV1")), std::memory_order_release);
    g_coreLastLayerNet.store(reinterpret_cast<PFN_CoreLastLayerNet>(
        GetProcAddress(g_nb.mod, "TwoRadeonNrGetLastLayerNetV1")), std::memory_order_release);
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
            if (g_nb.handles[i] && g_nb.Release) {
                NrR3::log("model.release.begin slot=%u handle=%p",unsigned(i),g_nb.handles[i]);
                g_nb.Release(g_nb.handles[i]);
                NrR3::log("model.release.end slot=%u",unsigned(i));
            }
            g_nb.handles[i] = nullptr;
            g_nb.slotResetPending[i] = true;
        }
        g_nb.handleCount = 0u;
        if (g_nb.out) { g_nb.out->Release(); g_nb.out = nullptr; }
        if (g_nb.outAlt) { g_nb.outAlt->Release(); g_nb.outAlt = nullptr; }
        g_nb.lastOut = nullptr;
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
        NrR3::log("model.create.begin slot=%u net=%ux%u fmt=%d cl=%p",i,w,h,int(fmt),cl);
        const int rc = g_nb.Create(cl, 18, g_nb.params, &hnd);
        NrR3::log("model.create.end slot=%u rc=%x handle=%p",i,unsigned(rc),hnd);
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
    const bool useLayerCtrl = g_nb.hasLayerCtrlOverride;
    const TwoRadeonNrLayerControls layerCtrl = g_nb.layerCtrlOverride;
    ID3D12Resource* targetOut = g_nb.layerOutOverride ? g_nb.layerOutOverride : g_nb.out;
    const bool useLayerExtra = g_nb.hasLayerExtraOverride;
    const NrProcessing::LayerExtra layerExtra = g_nb.layerExtraOverride;
    g_nb.hasLayerCtrlOverride = false;
    g_nb.layerOutOverride = nullptr;
    g_nb.hasLayerExtraOverride = false;
    g_nb.nvPresetOverride = -1;
    if (!g_nb.ok || !cl || !color || !targetOut) return false;
    if (slotIndex >= g_nb.kMaxSlots || !g_nb.handles[slotIndex]) slotIndex = 0u;
    void* activeHandle = g_nb.handles[slotIndex];
    if (!activeHandle) return false;
    if (reset) {
        for (unsigned i = 0; i < g_nb.kMaxSlots; ++i) g_nb.slotResetPending[i] = true;
    }
    const bool useReset = g_nb.slotResetPending[slotIndex];

    NgxParam* P = g_nb.params;
    NbSetR(P, "DLSSNR.Color", color);
    NbSetR(P, "DLSSNR.Output", targetOut);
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
    NbApplyStyleControls(P, slotIndex, useLayerCtrl ? &layerCtrl : nullptr);
    g_nb.lastOut = targetOut;

    const auto setProcessing = g_coreProcessing.load(std::memory_order_acquire);
    NrR3::observe(cl);
    const auto setHdr = g_coreHdr.load(std::memory_order_acquire);
    const auto setLayerExtra = g_coreLayerExtra.load(std::memory_order_acquire);
    if (setProcessing && processing) setProcessing(processing);
    if (setHdr && hdr) setHdr(hdr);
    if (setLayerExtra && useLayerExtra) setLayerExtra(&layerExtra);
    NrGpuTiming::eval.begin(cl);
    const int rc = g_nb.Eval(cl, activeHandle, g_nb.params, nullptr);
    NrGpuTiming::eval.end(cl);
    if (setLayerExtra && useLayerExtra) setLayerExtra(nullptr);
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
bool NgxBackendGetBuildProgress(TwoRadeonNrBuildProgress& progress) {
    progress = {};
    progress.size = sizeof(progress);
    if (NrBackend::nvidia()) {
        const int stage = g_nvWarmupStage.load(std::memory_order_acquire);
        if (stage > 0) {
            progress.building = 1u;
            progress.stage = std::uint32_t(stage);
            const ULONGLONG st = g_nvWarmupStartTick.load(std::memory_order_relaxed);
            const float secs = st ? float(GetTickCount64() - st) / 1000.0f : 0.0f;
            progress.seconds = secs;
            const char* what = (stage == 1) ? "loading NVIDIA NR"
                             : (stage == 2) ? "initializing model"
                                            : "first evaluation";
            progress.progress = (stage == 1) ? 0.15f : (stage == 2 ? 0.55f : 0.90f);
            strncpy_s(progress.network, sizeof(progress.network),
                      NvPresetLabel(g_nvWarmupPreset.load(std::memory_order_relaxed)), _TRUNCATE);
            snprintf(progress.phase, sizeof(progress.phase), "%s, %.0f s", what, double(secs));
        }
        return true;
    }
    const auto query = g_coreBuildProgress.load(std::memory_order_acquire);
    if (query) return query(&progress) != 0;
    TwoRadeonNrStatus st{};
    if (!NgxBackendGetCoreStatus(st)) return false;
    if (st.flags & kTwoRadeonNrBuilding) {
        progress.building = 1u;
        progress.progress = 0.02f;
        strncpy_s(progress.network, sizeof(progress.network),
                  st.requested[0] ? st.requested : st.running, _TRUNCATE);
        strncpy_s(progress.phase, sizeof(progress.phase), "building network", _TRUNCATE);
    }
    return true;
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

ID3D12Resource* NgxBackendPrimaryOutput() {
    return g_nb.out;
}
ID3D12Resource* NgxBackendEnsureAltOutput() {
    if (!g_nb.ok || !g_nb.dev || !g_nb.w || !g_nb.h || g_nb.fmt == DXGI_FORMAT_UNKNOWN) return nullptr;
    if (!g_nb.outAlt) {
        g_nb.outAlt = NgxMakeAnswerTex(g_nb.dev, g_nb.w, g_nb.h, g_nb.fmt);
        if (g_nb.outAlt)
            NgxLog("multi-layer alt answer texture ready %ux%u fmt=%d", g_nb.w, g_nb.h, (int)g_nb.fmt);
    }
    return g_nb.outAlt;
}
void NgxBackendSetLastOutput(ID3D12Resource* out) {
    g_nb.lastOut = out;
}
bool NgxBackendGetLastLayerNet(char* outBuf, std::uint32_t outCap) {
    if (!outBuf || outCap == 0u) return false;
    outBuf[0] = '\0';
    if (NrBackend::nvidia()) {
        snprintf(outBuf, outCap, "%s", NvPresetLabel(g_nb.lastNvPreset));
        return true;
    }
    const auto fn = g_coreLastLayerNet.load(std::memory_order_acquire);
    if (fn && fn(outBuf, outCap) != 0 && outBuf[0]) return true;
    return false;
}
void NgxBackendSetLayerOverride(const TwoRadeonNrLayerControls* ctrl, ID3D12Resource* outputOverride,
                                const NrProcessing::LayerExtra* extra, int nvPresetOverride) {
    if (ctrl) {
        g_nb.hasLayerCtrlOverride = true;
        g_nb.layerCtrlOverride = *ctrl;
    } else {
        g_nb.hasLayerCtrlOverride = false;
    }
    g_nb.layerOutOverride = outputOverride;
    if (extra) {
        g_nb.hasLayerExtraOverride = true;
        g_nb.layerExtraOverride = *extra;
    } else {
        g_nb.hasLayerExtraOverride = false;
    }
    g_nb.nvPresetOverride = nvPresetOverride;
}
extern "C" void* NgxBackendOutput() { return (void*)(g_nb.lastOut ? g_nb.lastOut : g_nb.out); }
extern "C" DXGI_FORMAT NgxBackendFormat() { return g_nb.fmt; }
extern "C" bool  NgxBackendActive() { return NrBackend::nvidia() ? (g_nb.ok && g_nb.out) : g_nb.ok && g_nb.handleCount > 0u && g_nb.handles[0] != nullptr; }

extern "C" void NgxBackendShutdown() {
    if(NrBackend::nvidia()){
        NvCollect();
        if(!NvRetire(0xFFFFFFFFu,g_nb.out!=nullptr)) NgxLog("NV R2 shutdown: retained in-flight resources");
        g_nb.ok=false; nvProduced=false;
        return;
    }
    for (unsigned i = 0; i < g_nb.kMaxSlots; ++i) {
        if (g_nb.handles[i] && g_nb.Release) {
            NrR3::log("model.release.begin slot=%u handle=%p",unsigned(i),g_nb.handles[i]);
            g_nb.Release(g_nb.handles[i]);
            NrR3::log("model.release.end slot=%u",unsigned(i));
        }
        g_nb.handles[i] = nullptr;
        g_nb.slotResetPending[i] = false;
    }
    g_nb.handleCount = 0u;
    if (g_nb.Shutdown1 && g_nb.dev) g_nb.Shutdown1(g_nb.dev);
    if (g_nb.outAlt) { g_nb.outAlt->Release(); g_nb.outAlt = nullptr; }
    g_nb.out = nullptr;
    g_nb.lastOut = nullptr;
    g_nb.ok = false;
    NgxLog("shutdown");
}

NvidiaNR::F5Engine::StatusSnapshot NgxF5GetStatus() {
    if (auto* route = nvSession.f5Route()) return route->Snapshot();
    const auto base = NrBackend::root();
    return NvidiaNR::F5Engine::ReadOfflineSnapshot(base / L"2radeonnr-nvidia", base / L"2radeonnr.backend.ini");
}

void NgxF5RequestSwitch(const NvidiaNR::F5Engine::SwitchRequest& req) {
    if (auto* route = nvSession.f5Route()) {
        route->RequestSwitch(req);
        return;
    }
    const auto base = NrBackend::root();
    NvidiaNR::F5Engine::PersistOfflineSwitch(base / L"2radeonnr.backend.ini", req);
}

void NgxF5RescanPacks() {
    if (auto* route = nvSession.f5Route()) route->RescanPacks();
}
