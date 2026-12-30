// optiscaler_adapter_on_core.cpp -- OptiScaler NGX ASI adapter on top of ffx_core_reuse.cpp
// Exports InitializeASI() (loaded from OptiScaler/plugins/2radeonnr.asi) plus AmdNr*
// (exported from ffx_core_reuse.cpp for finalimg.addon64 B-form compatibility).
// Captures OptiScaler's D3D12 NGX Create/Evaluate/Release calls via MinHook and forwards
// SuperSampling and Ray Reconstruction frames into the DX12 capture core.

#include <windows.h>
#include "nr_r3_trace.h"
#include <intrin.h>
#include <tlhelp32.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cstddef>
#include <cerrno>
#include <cstdlib>
#include <cwchar>
#include <cmath>
#include <limits>
#include <algorithm>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>

#include "MinHook.h"
#include "../third_party/optiscaler-plugin-sdk/optiscaler_plugin.h"
#include "adapter_frame_desc.h"
#include "nr_hudfix_d3d12.h"
#include "nr_d3d12_hudcap.h"
#include "nr_re9_pair.h"

extern "C" int  ProxyExecute(void* ctx, void* cmdList, const void* params, float adapterMvScale,
                             const AdapterFrameDesc* adapterDesc);
extern "C" void CoreSetRuntimeBaseModule(HMODULE mod);
extern "C" int  AmdNrNeedFinal();
extern "C" int  AmdNrBbHandoff(void* cl, void* tex, unsigned frameTag);
extern "C" int  AmdNrGetHudProtectMode();
extern "C" float AmdNrGetHudProtectLimitPct();
extern "C" void AmdNrSetHudProtectSource(int src);
extern "C" bool AmdNrHudInputIsPq();
extern "C" void AmdNrHudlessHandoff(void* tex, unsigned frameTag);
extern "C" void AmdNrSetPresentQueue(void* queue);
extern "C" void AmdNrSetSwapChainHdrInfo(uint32_t bbFmt, int colorSpace, uint32_t outputHdr);
void AmdNrDrawHudOnPresent(ID3D12GraphicsCommandList* cl, ID3D12Resource* backbuffer);
bool AmdNrWantsGameMenu();
bool AmdNrSubmitGameMenu(ID3D12CommandQueue* queue, ID3D12Resource* backbuffer, HWND window, int hdrMode);
extern "C" void AmdNrOnPostPresent();
extern "C" void AmdNrBindOptiMenuOpen(bool (*fn)());
extern "C" void AmdNrSetSkipMenuInlineHooks(int skip);
void AmdNrBindOptiFrameLimit(HMODULE host);
extern "C" int  AmdNrIsBformSwapChain(void* sc);
extern "C" void* g_realDispatchFn;

// ---- Minimal MSVC-ABI NGX declarations (matches NVSDK_NGX_Parameter vtable layout) ----
enum NVSDK_NGX_Result : int {
    NVSDK_NGX_Result_Success = 0x1,
    NVSDK_NGX_Result_Fail = (int)0xBAD00000,
    NVSDK_NGX_Result_FAIL_InvalidParameter = (int)(0xBAD00000 | 5),
};

enum NVSDK_NGX_Feature : int {
    NVSDK_NGX_Feature_Unclassified = 0,
    NVSDK_NGX_Feature_SuperSampling = 1,
    NVSDK_NGX_Feature_FrameGeneration = 11,
    NVSDK_NGX_Feature_RayReconstruction = 13,
};

struct NVSDK_NGX_Handle {
    unsigned int Id;
};

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_ParameterVtbl {
    void ( __cdecl* SetVoidPtr)(NVSDK_NGX_Parameter*, const char*, void*);
    void ( __cdecl* SetD3D12Resource)(NVSDK_NGX_Parameter*, const char*, ID3D12Resource*);
    void ( __cdecl* SetD3D11Resource)(NVSDK_NGX_Parameter*, const char*, void*);
    void ( __cdecl* SetInt)(NVSDK_NGX_Parameter*, const char*, int);
    void ( __cdecl* SetUInt)(NVSDK_NGX_Parameter*, const char*, unsigned int);
    void ( __cdecl* SetDouble)(NVSDK_NGX_Parameter*, const char*, double);
    void ( __cdecl* SetFloat)(NVSDK_NGX_Parameter*, const char*, float);
    void ( __cdecl* SetULL)(NVSDK_NGX_Parameter*, const char*, unsigned long long);

    NVSDK_NGX_Result ( __cdecl* GetVoidPtr)(const NVSDK_NGX_Parameter*, const char*, void**);
    NVSDK_NGX_Result ( __cdecl* GetD3D12Resource)(const NVSDK_NGX_Parameter*, const char*, ID3D12Resource**);
    NVSDK_NGX_Result ( __cdecl* GetD3D11Resource)(const NVSDK_NGX_Parameter*, const char*, void**);
    NVSDK_NGX_Result ( __cdecl* GetInt)(const NVSDK_NGX_Parameter*, const char*, int*);
    NVSDK_NGX_Result ( __cdecl* GetUInt)(const NVSDK_NGX_Parameter*, const char*, unsigned int*);
    NVSDK_NGX_Result ( __cdecl* GetDouble)(const NVSDK_NGX_Parameter*, const char*, double*);
    NVSDK_NGX_Result ( __cdecl* GetFloat)(const NVSDK_NGX_Parameter*, const char*, float*);
    NVSDK_NGX_Result ( __cdecl* GetULL)(const NVSDK_NGX_Parameter*, const char*, unsigned long long*);

    void ( __cdecl* Reset)(NVSDK_NGX_Parameter*);
};

struct NVSDK_NGX_Parameter {
    const NVSDK_NGX_ParameterVtbl* vtbl;

    void Set(const char* n, void* v)              { vtbl->SetVoidPtr(this, n, v); }
    void Set(const char* n, ID3D12Resource* v)    { vtbl->SetD3D12Resource(this, n, v); }
    void Set(const char* n, int v)                { vtbl->SetInt(this, n, v); }
    void Set(const char* n, unsigned int v)       { vtbl->SetUInt(this, n, v); }
    void Set(const char* n, float v)              { vtbl->SetFloat(this, n, v); }

    NVSDK_NGX_Result Get(const char* n, void** v) const            { return vtbl->GetVoidPtr(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, ID3D12Resource** v) const  { return vtbl->GetD3D12Resource(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, int* v) const              { return vtbl->GetInt(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, unsigned int* v) const     { return vtbl->GetUInt(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, float* v) const            { return vtbl->GetFloat(this, n, v); }
};
static_assert(sizeof(NVSDK_NGX_Parameter) == sizeof(void*), "NVSDK_NGX_Parameter layout");
static_assert(sizeof(NVSDK_NGX_ParameterVtbl) == 17 * sizeof(void*), "NVSDK_NGX_ParameterVtbl 17 slots");

// ---- Shared CoreParams 72-byte layout ----
struct CoreParams {
    void*    q[6];            // +0 color, +8 mv, +16 depth, +24 exposure, +32 reactive, +40 output
    float    jitterX;         // +48
    float    jitterY;         // +52
    float    exposureScale;   // +56
    uint32_t resetHistory;    // +60
    uint32_t inputW;          // +64
    uint32_t inputH;          // +68
};
static_assert(sizeof(CoreParams) == 72 && offsetof(CoreParams, jitterX) == 48 &&
              offsetof(CoreParams, resetHistory) == 60 && offsetof(CoreParams, inputW) == 64,
              "CoreParams must match ProxyExecute layout");

using PFN_NgxCreate = NVSDK_NGX_Result (__cdecl*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                  NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PFN_NgxEval   = NVSDK_NGX_Result (__cdecl*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                                  NVSDK_NGX_Parameter*, void*);
using PFN_NgxRel    = NVSDK_NGX_Result (__cdecl*)(NVSDK_NGX_Handle*);

static HMODULE       g_opti = nullptr;
static FILE*         g_log = nullptr;
static SRWLOCK       g_logLock = SRWLOCK_INIT;
static char          g_baseDir[MAX_PATH] = {};
static PFN_NgxCreate g_realCreate = nullptr;
static PFN_NgxEval   g_realEval = nullptr;
static PFN_NgxRel    g_realRelease = nullptr;

static std::wstring NormalizeStorageDirW(std::wstring dir) {
    if (dir.size() > 11) {
        const wchar_t* tail = dir.c_str() + (dir.size() - 11);
        if (_wcsicmp(tail, L"\\_storage_\\") == 0 || _wcsicmp(tail, L"/_storage_/") == 0 ||
            _wcsicmp(tail, L"\\_storage_/") == 0 || _wcsicmp(tail, L"/_storage_\\") == 0) {
            dir.resize(dir.size() - 10);
        }
    }
    return dir;
}

static std::string NormalizeStorageDirA(std::string dir) {
    if (dir.size() > 11) {
        const char* tail = dir.c_str() + (dir.size() - 11);
        if (_stricmp(tail, "\\_storage_\\") == 0 || _stricmp(tail, "/_storage_/") == 0 ||
            _stricmp(tail, "\\_storage_/") == 0 || _stricmp(tail, "/_storage_\\") == 0) {
            dir.resize(dir.size() - 10);
        }
    }
    return dir;
}

static void EnsureBaseDir() {
    if (g_baseDir[0]) return;
    HMODULE m = g_opti ? g_opti : GetModuleHandleA(nullptr);
    char p[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(m, p, MAX_PATH);
    if (!n) return;
    char* s = strrchr(p, '\\');
    if (s) s[1] = 0;
    std::string norm = NormalizeStorageDirA(p);
    lstrcpynA(g_baseDir, norm.c_str(), MAX_PATH);
}

extern "C" int CoreDiagLogEnabled();

static void Logf(const char* fmt, ...) {
    const bool enabled = (CoreDiagLogEnabled() != 0);
    if (!enabled && !g_log) return;
    AcquireSRWLockExclusive(&g_logLock);
    if (!CoreDiagLogEnabled()) {
        if (g_log) { fclose(g_log); g_log = nullptr; }
        ReleaseSRWLockExclusive(&g_logLock);
        return;
    }
    if (!g_log) {
        EnsureBaseDir();
        if (g_baseDir[0]) {
            char lp[MAX_PATH];
            lstrcpynA(lp, g_baseDir, MAX_PATH);
            lstrcatA(lp, "2radeonnr_adapter.log");
            g_log = _fsopen(lp, "w", _SH_DENYNO);
        }
    }
    if (g_log) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---- NGX parameter helpers ----
static ID3D12Resource* GetRes(const NVSDK_NGX_Parameter* p, const char* name, bool* asRes = nullptr) {
    if (!p || !p->vtbl) return nullptr;
    ID3D12Resource* r = nullptr;
    if (p->Get(name, &r) == NVSDK_NGX_Result_Success && r) {
        if (asRes) *asRes = true;
        return r;
    }
    void* v = nullptr;
    if (p->Get(name, &v) == NVSDK_NGX_Result_Success && v) {
        if (asRes) *asRes = false;
        return static_cast<ID3D12Resource*>(v);
    }
    return nullptr;
}

static void SetRes(NVSDK_NGX_Parameter* p, const char* name, bool asRes, void* res) {
    if (!p || !name) return;
    if (asRes) p->Set(name, static_cast<ID3D12Resource*>(res));
    else       p->Set(name, res);
}

static unsigned GetUInt(const NVSDK_NGX_Parameter* p, const char* name, unsigned fallback = 0) {
    if (!p || !p->vtbl) return fallback;
    unsigned u = 0;
    if (p->Get(name, &u) == NVSDK_NGX_Result_Success) return u;
    int i = 0;
    if (p->Get(name, &i) == NVSDK_NGX_Result_Success && i >= 0) return static_cast<unsigned>(i);
    return fallback;
}

static float normalized_mv_scale(float ngx_scale, unsigned int extent) {
    return extent != 0 ? ngx_scale / static_cast<float>(extent) : ngx_scale;
}

static bool GetFloat(const NVSDK_NGX_Parameter* p, const char* name, float* out) {
    if (!p || !p->vtbl) return false;
    float f = 0.0f;
    if (p->Get(name, &f) != NVSDK_NGX_Result_Success) return false;
    *out = f;
    return true;
}

static bool TryGetUInt(const NVSDK_NGX_Parameter* p, const char* name, unsigned* out) {
    if (!p || !p->vtbl || !out) return false;
    unsigned u = 0;
    if (p->Get(name, &u) == NVSDK_NGX_Result_Success) { *out = u; return true; }
    int i = 0;
    if (p->Get(name, &i) == NVSDK_NGX_Result_Success) { *out = static_cast<unsigned>(i); return true; }
    return false;
}

// ---- Feature tracking ----
struct TrackedFeature {
    int feature = -1;
    uint32_t createW = 0, createH = 0;
    uint32_t outW = 0, outH = 0;
    uint32_t createFlags = 0;
    bool flagsKnown = false;
    bool extendedLimits = false, outputSubrects = false;
    uint32_t evals = 0;
    bool logged = false;
};

static std::mutex g_featMtx;
static std::unordered_map<unsigned int, TrackedFeature> g_features;

static std::wstring OptiScalerIniPath() {
    wchar_t path[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(g_opti, path, static_cast<DWORD>(std::size(path)));
    if (!len || len >= std::size(path)) return {};
    std::wstring ini(path, len);
    const auto slash = ini.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    ini.resize(slash + 1);
    return NormalizeStorageDirW(std::move(ini)) + L"OptiScaler.ini";
}

static void ReadCreateSizes(TrackedFeature& t, const NVSDK_NGX_Parameter* p) {
    const auto ini = OptiScalerIniPath();
    wchar_t option[16]{};
    if (!ini.empty())
        GetPrivateProfileStringW(L"Menu", L"ExtendedLimits", L"", option, 16, ini.c_str());
    t.extendedLimits = _wcsicmp(option, L"true") == 0;
    t.outputSubrects = GetUInt(p, "DLSS.Enable.Output.Subrects") != 0;
    t.createW = GetUInt(p, "Width");
    t.createH = GetUInt(p, "Height");
    t.outW = GetUInt(p, "OutWidth");
    t.outH = GetUInt(p, "OutHeight");
    if (!t.outW || !t.outH) return;
    const auto valid = [](uint32_t v) { return v >= 20 && v <= 16384 ? v : 0u; };
    t.createW = valid(t.createW);
    t.createH = valid(t.createH);
    t.outW = valid(t.outW);
    t.outH = valid(t.outH);
    if (!t.extendedLimits) {
        if (t.createW > t.outW) std::swap(t.createW, t.outW);
        if (t.createH > t.outH) std::swap(t.createH, t.outH);
    }
}

static D3D12_RESOURCE_STATES MotionVectorState() {
    const auto now = GetTickCount64();
    static std::mutex lock;
    static ULONGLONG lastRead = 0;
    static auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    std::lock_guard<std::mutex> guard(lock);
    if (lastRead && now - lastRead < 5000) return state;
    lastRead = now;
    state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto ini = OptiScalerIniPath();
    wchar_t value[64]{};
    if (ini.empty() ||
        GetPrivateProfileStringW(L"Hotfix", L"MotionVectorResourceBarrier", L"", value, 64, ini.c_str()) >= 63)
        return state;
    const bool hex = value[0] == L'0' && (value[1] == L'x' || value[1] == L'X');
    const wchar_t* start = hex ? value + 2 : value + (value[0] == L'+' ? 1 : 0);
    if (*start == L'-' || *start == L'+' || !*start) return state;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long n = std::wcstoul(start, &end, hex ? 16 : 10);
    if (end != start && !*end && errno == 0 && n <= 0x7fffffffUL)
        state = static_cast<D3D12_RESOURCE_STATES>(n);
    return state;
}

static int InferUnseenFeature(const NVSDK_NGX_Parameter* p, bool callerOpti) {
    if (GetRes(p, "DLSSG.Backbuffer"))
        return callerOpti ? NVSDK_NGX_Feature_SuperSampling : NVSDK_NGX_Feature_FrameGeneration;
    for (const char* k : {"DLSSD.Color", "DLSSD.DiffuseAlbedo", "DLSSD.SpecularAlbedo",
                          "DLSSD.SpecularHitDistance"}) {
        if (GetRes(p, k)) return NVSDK_NGX_Feature_RayReconstruction;
    }
    // Preserve passthrough for outside callers that only supply generic GBuffer keys.
    if (!callerOpti && (GetRes(p, "GBuffer.DiffuseAlbedo") || GetRes(p, "GBuffer.SpecularAlbedo")))
        return NVSDK_NGX_Feature_Unclassified;
    return NVSDK_NGX_Feature_SuperSampling;
}

// ---- Pending frame state for trampolines ----
struct PendingNgxCall {
    ID3D12GraphicsCommandList* cmd = nullptr;
    const NVSDK_NGX_Handle* h = nullptr;
    NVSDK_NGX_Parameter* p = nullptr;
    void* callback = nullptr;

    CoreParams cp{};
    ID3D12Resource* color = nullptr;
    ID3D12Resource* mv = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* exposure = nullptr;
    ID3D12Resource* reactive = nullptr;
    ID3D12Resource* output = nullptr;

    bool rayReconstruction = false;
    bool colorAsRes = true;
    bool mvAsRes = true;
    bool depthAsRes = true;
    bool expoAsRes = true;
    bool reactAsRes = true;
    const char* reactiveKey = nullptr;

    float jx = 0.0f;
    float jy = 0.0f;
    bool hasReset = false;
    unsigned origReset = 0;
};

static thread_local PendingNgxCall* g_pending = nullptr;
static thread_local int g_inside = 0;

static void TransitionRes(ID3D12GraphicsCommandList* cl, void* res,
                          D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (!cl || !res || before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = static_cast<ID3D12Resource*>(res);
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &b);
}

static int RealNgxDispatchTrampoline(void* /*ctx*/, void* cmdList, const void* params) {
    if (!g_realEval || !g_pending) return NVSDK_NGX_Result_Fail;
    auto* cur = g_pending;
    auto* p = cur->p;

    bool patchedJitter = false;
    bool patchedGuides = false;
    if (!cur->rayReconstruction && params && params != &cur->cp && cmdList == cur->cmd) {
        const auto* cp = static_cast<const CoreParams*>(params);
        if (cp->jitterX != cur->jx || cp->jitterY != cur->jy) {
            p->Set("Jitter.Offset.X", cp->jitterX);
            p->Set("Jitter.Offset.Y", cp->jitterY);
            patchedJitter = true;
        }
        if ((cp->q[1] && cp->q[1] != cur->mv) || (cp->q[2] && cp->q[2] != cur->depth)) {
            if (cp->q[1] && cp->q[1] != cur->mv) {
                TransitionRes(cur->cmd, cp->q[1], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                SetRes(p, "MotionVectors", cur->mvAsRes, cp->q[1]);
            }
            if (cp->q[2] && cp->q[2] != cur->depth) {
                TransitionRes(cur->cmd, cp->q[2], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                SetRes(p, "Depth", cur->depthAsRes, cp->q[2]);
            }
            patchedGuides = true;
        }
    }

    const NVSDK_NGX_Result rc = g_realEval(cur->cmd, cur->h, p, cur->callback);

    if (patchedGuides) {
        const auto* cp = static_cast<const CoreParams*>(params);
        if (cp->q[1] && cp->q[1] != cur->mv) {
            SetRes(p, "MotionVectors", cur->mvAsRes, cur->mv);
            TransitionRes(cur->cmd, cp->q[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (cp->q[2] && cp->q[2] != cur->depth) {
            SetRes(p, "Depth", cur->depthAsRes, cur->depth);
            TransitionRes(cur->cmd, cp->q[2], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
    }
    if (patchedJitter) {
        p->Set("Jitter.Offset.X", cur->jx);
        p->Set("Jitter.Offset.Y", cur->jy);
    }
    return static_cast<int>(rc);
}

namespace Step2bDxgi {
    static void Install();
    static void OnEvaluateCmd(ID3D12GraphicsCommandList* cmd);
    static void OnNativeHudless(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hl,
                                D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

// ---- Detours ----
static NVSDK_NGX_Result __cdecl hk_create(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Feature feature,
                                          NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** out) {
    Step2bDxgi::Install();
    g_realDispatchFn = reinterpret_cast<void*>(&RealNgxDispatchTrampoline);
    TrackedFeature rrCreate{};
    if (p && feature == NVSDK_NGX_Feature_RayReconstruction) {
        ReadCreateSizes(rrCreate, p);
        rrCreate.flagsKnown = TryGetUInt(p, "DLSS.Feature.Create.Flags", &rrCreate.createFlags);
    }
    NrR3::log("game.create.begin cmd=%p feature=%d params=%p",cmd,int(feature),p);
    const NVSDK_NGX_Result r = g_realCreate ? g_realCreate(cmd, feature, p, out) : NVSDK_NGX_Result_Fail;
    NrR3::log("game.create.end rc=%x handle=%p",unsigned(r),r==NVSDK_NGX_Result_Success && out?*out:nullptr);
    if (r == NVSDK_NGX_Result_Success && out && *out) {
        std::lock_guard<std::mutex> lk(g_featMtx);
        TrackedFeature& t = g_features[(*out)->Id];
        t = rrCreate;
        t.feature = static_cast<int>(feature);
        if (p && (feature != NVSDK_NGX_Feature_RayReconstruction || !t.createW || !t.createH)) {
            ReadCreateSizes(t, p);
            unsigned flags = 0;
            if (TryGetUInt(p, "DLSS.Feature.Create.Flags", &flags)) {
                t.createFlags = flags;
                t.flagsKnown = true;
            }
        }
        NrR3::log("game.created id=%u feature=%d in=%ux%u out=%ux%u",(*out)->Id,t.feature,t.createW,t.createH,t.outW,t.outH);
        Logf("OptiScaler CreateFeature id=%u feat=%d in=%ux%u out=%ux%u flagsKnown=%d flags=0x%X",
             (*out)->Id, t.feature, t.createW, t.createH, t.outW, t.outH, (int)t.flagsKnown, t.createFlags);
    }
    return r;
}

static NVSDK_NGX_Result __cdecl hk_release(NVSDK_NGX_Handle* h) {
    const unsigned traceId=h?h->Id:0;
    NrR3::log("game.release.begin id=%u handle=%p",traceId,h);
    if (h) {
        std::lock_guard<std::mutex> lk(g_featMtx);
        g_features.erase(h->Id);
    }
    const auto rc=g_realRelease ? g_realRelease(h) : NVSDK_NGX_Result_Success;
    NrR3::log("game.release.end id=%u rc=%x",traceId,unsigned(rc));
    return rc;
}

static NVSDK_NGX_Result __cdecl hk_evaluate(ID3D12GraphicsCommandList* cmd, const NVSDK_NGX_Handle* h,
                                            NVSDK_NGX_Parameter* p, void* callback) {
    if (g_inside || !cmd || !h || !p || !g_realEval)
        return g_realEval ? g_realEval(cmd, h, p, callback) : NVSDK_NGX_Result_Fail;

    struct InsideGuard { InsideGuard() { ++g_inside; } ~InsideGuard() { --g_inside; } } inside;
    g_realDispatchFn = reinterpret_cast<void*>(&RealNgxDispatchTrampoline);
    Step2bDxgi::OnEvaluateCmd(cmd);

    TrackedFeature tCopy;
    {
        std::lock_guard<std::mutex> lk(g_featMtx);
        TrackedFeature& t = g_features[h->Id];
        ++t.evals;
        if (t.feature < 0) {
            HMODULE caller = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(_ReturnAddress()), &caller);
            t.feature = InferUnseenFeature(p, caller == g_opti);
            ReadCreateSizes(t, p);
            unsigned flags = 0;
            if (TryGetUInt(p, "DLSS.Feature.Create.Flags", &flags)) {
                t.createFlags = flags;
                t.flagsKnown = true;
            }
            Logf("OptiScaler first-seen Evaluate id=%u callerOpti=%d inferredFeat=%d flagsKnown=%d flags=0x%X",
                 h->Id, (caller == g_opti) ? 1 : 0, t.feature, (int)t.flagsKnown, t.createFlags);
        } else if (!t.flagsKnown) {
            unsigned flags = 0;
            if (TryGetUInt(p, "DLSS.Feature.Create.Flags", &flags)) {
                t.createFlags = flags;
                t.flagsKnown = true;
            }
        }
        tCopy = t;
    }

    const bool rr = tCopy.feature == NVSDK_NGX_Feature_RayReconstruction;
    if (!rr && tCopy.feature != NVSDK_NGX_Feature_SuperSampling) {
        if (AmdNrGetHudProtectMode() == 1) {
            if (ID3D12Resource* nativeHl = GetRes(p, "DLSSG.HUDLess")) {
                Step2bDxgi::OnNativeHudless(cmd, nativeHl);
            }
        }
        return g_realEval(cmd, h, p, callback);
    }

    PendingNgxCall cur{};
    cur.rayReconstruction = rr;
    cur.cmd = cmd;
    cur.h = h;
    cur.p = p;
    cur.callback = callback;
    cur.color = GetRes(p, "Color", &cur.colorAsRes);
    cur.output = GetRes(p, "Output");
    cur.mv = GetRes(p, "MotionVectors", &cur.mvAsRes);
    cur.depth = GetRes(p, "Depth", &cur.depthAsRes);
    cur.exposure = GetRes(p, "ExposureTexture", &cur.expoAsRes);
    if ((cur.reactive = GetRes(p, "DLSS.Input.Bias.Current.Color.Mask", &cur.reactAsRes)) != nullptr) {
        cur.reactiveKey = "DLSS.Input.Bias.Current.Color.Mask";
    } else if ((cur.reactive = GetRes(p, "ReactiveMask", &cur.reactAsRes)) != nullptr) {
        cur.reactiveKey = "ReactiveMask";
    }

    if (rr) {
        if (!cur.color) cur.color = GetRes(p, "DLSSD.Color", &cur.colorAsRes);
        if (!cur.output) cur.output = GetRes(p, "DLSSD.Output");
        if (!cur.mv) cur.mv = GetRes(p, "DLSSD.MotionVectors", &cur.mvAsRes);
        if (!cur.depth) cur.depth = GetRes(p, "DLSSD.Depth", &cur.depthAsRes);
    }
    if (!cur.color || !cur.output || (rr && (!cur.mv || !cur.depth))) {
        NrR3::log("game.skip missing id=%u color=%p out=%p mv=%p depth=%p",h->Id,cur.color,cur.output,cur.mv,cur.depth);
        if (!rr) return g_realEval(cmd, h, p, callback);
        AdapterFrameDesc rejected{};
        rejected.rayReconstruction = true;
        rejected.okCode = NVSDK_NGX_Result_Success;
        rejected.errCode = NVSDK_NGX_Result_Fail;
        PendingNgxCall* saved = g_pending;
        g_pending = &cur;
        const int rc = ProxyExecute(nullptr, cmd, nullptr, NAN, &rejected);
        g_pending = saved;
        return static_cast<NVSDK_NGX_Result>(rc);
    }

    const D3D12_RESOURCE_DESC cd = cur.color->GetDesc();
    const D3D12_RESOURCE_DESC od = cur.output->GetDesc();
    // A3's composed image and cache have a zero-origin whole-output contract.
    if (!rr && tCopy.outputSubrects && (GetUInt(p, "DLSS.Output.Subrect.Base.X") ||
                                GetUInt(p, "DLSS.Output.Subrect.Base.Y")))
        return g_realEval(cmd, h, p, callback);

    uint32_t rw = GetUInt(p, "DLSS.Render.Subrect.Dimensions.Width");
    uint32_t rh = GetUInt(p, "DLSS.Render.Subrect.Dimensions.Height");
    const uint32_t ew = GetUInt(p, "Width"), eh = GetUInt(p, "Height");
    const uint32_t eow = GetUInt(p, "OutWidth"), eoh = GetUInt(p, "OutHeight");
    const auto renderSize = [&](uint32_t sub, uint32_t in, uint32_t out, uint32_t create, uint32_t extent) {
        if (sub) return sub;
        if (in && (tCopy.extendedLimits || !out || in < out)) return in;
        return create ? create : extent;
    };
    rw = renderSize(rw, ew, eow, tCopy.createW, static_cast<uint32_t>(cd.Width));
    rh = renderSize(rh, eh, eoh, tCopy.createH, cd.Height);
    uint32_t ow = GetUInt(p, "DLSS.Output.Subrect.Dimensions.Width");
    uint32_t oh = GetUInt(p, "DLSS.Output.Subrect.Dimensions.Height");
    const bool reversedEval = !tCopy.extendedLimits && ((eow && ew > eow) || (eoh && eh > eoh));
    if (!ow) ow = !reversedEval && eow ? eow : (tCopy.outW ? tCopy.outW : static_cast<uint32_t>(od.Width));
    if (!oh) oh = !reversedEval && eoh ? eoh : (tCopy.outH ? tCopy.outH : od.Height);

    GetFloat(p, "Jitter.Offset.X", &cur.jx);
    GetFloat(p, "Jitter.Offset.Y", &cur.jy);
    float expoScale = 1.0f;
    if (!GetFloat(p, "DLSS.Exposure.Scale", &expoScale) || !std::isfinite(expoScale) || expoScale <= 0.0f)
        expoScale = 1.0f;
    float preExposure = 1.0f;
    if (!GetFloat(p, "DLSS.Pre.Exposure", &preExposure) || !std::isfinite(preExposure) || preExposure <= 1e-6f)
        preExposure = 1.0f;

    unsigned rstU = 0;
    cur.hasReset = (p->Get("Reset", &rstU) == NVSDK_NGX_Result_Success);
    if (!cur.hasReset) {
        int rstI = 0;
        if (p->Get("Reset", &rstI) == NVSDK_NGX_Result_Success) {
            cur.hasReset = true;
            rstU = static_cast<unsigned>(rstI);
        }
    }
    cur.origReset = rstU;

    cur.cp.q[0] = cur.color;
    cur.cp.q[1] = cur.mv;
    cur.cp.q[2] = cur.depth;
    cur.cp.q[3] = cur.exposure;
    cur.cp.q[4] = cur.reactive;
    cur.cp.q[5] = cur.output;
    cur.cp.jitterX = cur.jx;
    cur.cp.jitterY = cur.jy;
    cur.cp.exposureScale = expoScale;
    cur.cp.resetHistory = rstU ? 1u : 0u;
    cur.cp.inputW = rw;
    cur.cp.inputH = rh;

    static const float sign = [] {
        float s = -1.0f;
        EnsureBaseDir();
        if (g_baseDir[0]) {
            char ini[MAX_PATH]; char line[64] = {};
            lstrcpynA(ini, g_baseDir, MAX_PATH);
            lstrcatA(ini, "ffx_on_core.ini");
            FILE* f = nullptr;
            if (fopen_s(&f, ini, "r") == 0 && f) {
                while (fgets(line, sizeof(line), f)) {
                    float v = 0.0f;
                    if (sscanf_s(line, "mv_sign=%f", &v) == 1 && (v == 1.0f || v == -1.0f)) s = v;
                }
                fclose(f);
            }
        }
        return s;
    }();

    if(NrR3::enabled()){
        static thread_local unsigned x=0,y=0,u=0,v=0;
        if(tCopy.evals<=3 || tCopy.evals%300==0 || x!=rw || y!=rh || u!=ow || v!=oh){
            x=rw;y=rh;u=ow;v=oh;
            NrR3::log("game.input id=%u eval=%u render=%ux%u out=%ux%u tex=%llux%u fmt=%u/%u color=%p output=%p mv=%p depth=%p",h->Id,tCopy.evals,x,y,u,v,cd.Width,cd.Height,unsigned(cd.Format),unsigned(od.Format),cur.color,cur.output,cur.mv,cur.depth);
        }
    }
    if (tCopy.evals <= 3) {
        Logf("Eval#%u id=%u render=%ux%u out=%ux%u color=%p format=%u/%u ngxFlags=0x%X known=%d mv=%p depth=%p j=(%.4f,%.4f) sub=(%u,%u)/(%u,%u)",
             tCopy.evals, h->Id, rw, rh, ow, oh,
             (void*)cur.color, unsigned(cd.Format), unsigned(od.Format), tCopy.createFlags, int(tCopy.flagsKnown),
             (void*)cur.mv, (void*)cur.depth, cur.jx, cur.jy,
             GetUInt(p, "DLSS.Input.Color.Subrect.Base.X"),
             GetUInt(p, "DLSS.Input.Color.Subrect.Base.Y"),
             GetUInt(p, "DLSS.Output.Subrect.Base.X"),
             GetUInt(p, "DLSS.Output.Subrect.Base.Y"));
    }

    AdapterFrameDesc ad{};
    ad.contextToken = reinterpret_cast<void*>(static_cast<uintptr_t>(h->Id));
    ad.commandList = cmd;
    ad.rayReconstruction = rr;
    ad.color = { cur.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true };
    ad.motionVectors = { cur.mv, MotionVectorState(), true };
    ad.depth = { cur.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true };
    ad.exposure = { cur.exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true };
    ad.reactive = { cur.reactive, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true };
    ad.transparencyAndComposition = {};
    ad.output = { cur.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true };
    ad.renderSize = { rw, rh };
    ad.upscaleSize = { ow, oh };
    ad.jitterOffset = { cur.jx, cur.jy };
    ad.reset = (rstU != 0);
    ad.createFlags = tCopy.createFlags;
    // The DLSS flags (NVSDK_NGX_DLSS_Feature_Flags) this module reads.
    constexpr uint32_t kFlagIsHdr = 1u << 0, kFlagMvLowRes = 1u << 1, kFlagDepthInverted = 1u << 3,
                       kFlagAutoExposure = 1u << 6;
    ad.flagsKnown = tCopy.flagsKnown;
    ad.isHdr = tCopy.flagsKnown && ((tCopy.createFlags & kFlagIsHdr) != 0u);
    ad.autoExposure = tCopy.flagsKnown && ((tCopy.createFlags & kFlagAutoExposure) != 0u);
    ad.isPq = false;
    ad.depthInverted = tCopy.flagsKnown ? ((tCopy.createFlags & kFlagDepthInverted) != 0u) : true;
    ad.mvLowRes = !tCopy.flagsKnown || (tCopy.createFlags & kFlagMvLowRes) != 0;
    if (!TryGetUInt(p, "DLSS.Input.MV.Subrect.Base.X", &ad.mvSubrectX))
        ad.mvSubrectX = GetUInt(p, "DLSS.Input.MV.SubrectBase.X");
    if (!TryGetUInt(p, "DLSS.Input.MV.Subrect.Base.Y", &ad.mvSubrectY))
        ad.mvSubrectY = GetUInt(p, "DLSS.Input.MV.SubrectBase.Y");
    ad.mvSubrectW = ad.mvLowRes ? rw : ow;
    ad.mvSubrectH = ad.mvLowRes ? rh : oh;
    ad.depthSubrectX = GetUInt(p, "DLSS.Input.Depth.Subrect.Base.X");
    ad.depthSubrectY = GetUInt(p, "DLSS.Input.Depth.Subrect.Base.Y");
    ad.depthSubrectW = rw;
    ad.depthSubrectH = rh;

    auto clipGuide = [](ID3D12Resource* guide, uint32_t& x, uint32_t& y, uint32_t& w, uint32_t& h) {
        if (!guide) return;
        const auto desc = guide->GetDesc();
        const auto aw = uint32_t(desc.Width);
        const auto ah = desc.Height;
        if (x >= aw || y >= ah) {
            // Match DLSSNR-AMD's whole-resource fallback for an out-of-bounds origin.
            x = y = 0;
            w = aw;
            h = ah;
            return;
        }
        w = w ? std::min(w, aw - x) : aw - x;
        h = h ? std::min(h, ah - y) : ah - y;
    };
    clipGuide(cur.mv, ad.mvSubrectX, ad.mvSubrectY, ad.mvSubrectW, ad.mvSubrectH);
    clipGuide(cur.depth, ad.depthSubrectX, ad.depthSubrectY, ad.depthSubrectW, ad.depthSubrectH);

    float rawMvScaleX = 0.0f;
    float rawMvScaleY = 0.0f;
    const bool hasRawX = GetFloat(p, "MV.Scale.X", &rawMvScaleX) && std::isfinite(rawMvScaleX) && rawMvScaleX != 0.0f;
    const bool hasRawY = GetFloat(p, "MV.Scale.Y", &rawMvScaleY) && std::isfinite(rawMvScaleY) && rawMvScaleY != 0.0f;
    ad.mvScaleX = (hasRawX && ad.mvSubrectW > 0) ? normalized_mv_scale(rawMvScaleX, ad.mvSubrectW) : 0.0f;
    ad.mvScaleY = (hasRawY && ad.mvSubrectH > 0) ? normalized_mv_scale(rawMvScaleY, ad.mvSubrectH) : 0.0f;

    float adapterMvScale = std::numeric_limits<float>::quiet_NaN();
    if (ad.mvSubrectW > 0 && hasRawX && std::fabs(rawMvScaleX) > 1e-6f) {
        const float uvScale = ad.mvScaleX * sign;
        adapterMvScale = uvScale;
        static float lastUvScale = std::numeric_limits<float>::quiet_NaN();
        if (uvScale != lastUvScale) {
            lastUvScale = uvScale;
            Logf("NGX-MV: uvScale=%.9g (sign=%+.0f mvScaleX=%.9g mvW=%u)", uvScale, sign, rawMvScaleX, ad.mvSubrectW);
        }
    }
    if (tCopy.evals <= 3)
        Logf("NGX-MV: mvRect=(%u,%u,%u,%u) mvScale=(%.9g,%.9g) depthRect=(%u,%u,%u,%u)",
             ad.mvSubrectX, ad.mvSubrectY, ad.mvSubrectW, ad.mvSubrectH, ad.mvScaleX, ad.mvScaleY,
             ad.depthSubrectX, ad.depthSubrectY, ad.depthSubrectW, ad.depthSubrectH);
    ad.preExposure = preExposure;
    ad.exposureScale = expoScale;
    ad.okCode = NVSDK_NGX_Result_Success;
    ad.errCode = NVSDK_NGX_Result_Fail;

    PendingNgxCall* saved = g_pending;
    g_pending = &cur;
    const int rc = ProxyExecute(ad.contextToken, cmd, &cur.cp, adapterMvScale, &ad);
    g_pending = saved;
    return static_cast<NVSDK_NGX_Result>(rc);
}

// ---- Step 2b: direct DXGI SwapChain Present capture (replaces ReShade + finalimg.addon64) ----
using Microsoft::WRL::ComPtr;

namespace Step2bDxgi {
    enum Kind { kPresent = 0, kPresent1, kSetColorSpace1, kCreateSc, kCreateHwnd, kCreateCore, kCreateFac, kCreateFac1, kCreateFac2, kExecCmd, kKindCount };
    static constexpr int kSlots = 8;

    static std::mutex g_mtx;
    static std::unordered_map<void*, int> g_hookedFn;
    static void* g_orig[kKindCount][kSlots]{};
    static int   g_used[kKindCount]{};
    static std::unordered_map<IDXGISwapChain*, ComPtr<ID3D12CommandQueue>> g_scQueues;
    static std::unordered_map<IDXGISwapChain*, int> g_scColorSpaces;
    static std::unordered_map<IDXGISwapChain*, uint32_t> g_scOutputHdrCache;
    static std::unordered_map<IDXGISwapChain*, uint64_t> g_scOutputTickCache;
    static ID3D12GraphicsCommandList* volatile g_lastEvalCmd = nullptr;
    static ComPtr<ID3D12CommandQueue> g_fallbackDirectQueue;
    static std::atomic<bool> g_lateInitAttempted{false};
    // REFramework may initialize after the game's factory and first flip chain.
    static std::atomic<HWND> g_rfWindow{nullptr};
    static IDXGISwapChain* g_rfChain = nullptr; // identity only, never retain flip chains
    static IDXGISwapChain* g_rfAlias = nullptr;
    static constexpr GUID kRfQueue = {0xbb02f562,0x9f48,0x42c3,{0xa0,0xd2,0xdb,0xe6,0x02,0xab,0xc5,0xed}};
    static IDXGISwapChain* g_menuDamageSwapChain = nullptr;
    static UINT g_menuDamagePresents = 0;

    static thread_local int t_creating = 0;
    static thread_local int t_presentDepth = 0;

    static struct BbCapState {
        std::mutex mtx;
        ComPtr<ID3D12Device> dev;
        ComPtr<ID3D12Fence> fence;
        HANDLE fenceEv = nullptr;
        UINT64 fvNext = 0;
        UINT64 fv[2]{};
        ComPtr<ID3D12CommandAllocator> al[2];
        ComPtr<ID3D12GraphicsCommandList> cl[2];
        ComPtr<ID3D12Resource> staging[2];
        ComPtr<ID3D12Resource> hudlessStaging[2];
        ComPtr<ID3D12Resource> nativeHudless[2];
        ComPtr<ID3D12Resource> pqLease[2];
        unsigned pqMissing=0,pqSamples=0,pqStatsTag[2]{};
        TwoRadeonHudFix::Engine chainCheckEngine;
        ComPtr<ID3D12Resource> chainReadback[2];
        Re9Pair::Capture pair;
        HudCandidates::Capture candidates;
        TwoRadeonD3D12HudCap::Detail::PairHistory history;
        struct PairPending {
            TwoRadeonD3D12HudCap::Detail::PairKey key{};
            unsigned tag=0, limit=0, learnTotal=0;
            bool pq=false;
        } pending[2];
        uint64_t chainPendingImage[2]{};
        uint64_t chainPendingKey[2]{};
        uint32_t chainPendingTotal[2]{};
        std::shared_ptr<void> chainHold[2];
        uint32_t nativeW = 0, nativeH = 0;
        DXGI_FORMAT nativeFmt = DXGI_FORMAT_UNKNOWN;
        int nativeIdx = 0;
        ULONGLONG nativeTickMs = 0;
        bool nativeFreshReady = false;
        ComPtr<ID3D12Resource> deferredHudless;
        D3D12_RESOURCE_STATES deferredState = D3D12_RESOURCE_STATE_COMMON;
        uint32_t deferredW = 0, deferredH = 0;
        DXGI_FORMAT deferredFmt = DXGI_FORMAT_UNKNOWN;
        bool deferredReady = false;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        uint32_t frameTag = 0;
        ComPtr<ID3D12CommandQueue> rfLastQueue;
        uint64_t okCount = 0;
    } g_bb;

    static DXGI_FORMAT TypelessToTypedHudlessFmt(DXGI_FORMAT fmt) {
        switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:                                return fmt;
        }
    }

    static void OnNativeHudless(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hl,
                                D3D12_RESOURCE_STATES srcState) {
        if (!cmd || !hl) return;
        const D3D12_RESOURCE_DESC d = hl->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || !d.Width || !d.Height) return;
        const DXGI_FORMAT typedFmt = TypelessToTypedHudlessFmt(d.Format);
        ComPtr<ID3D12Device> dev;
        if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
        std::lock_guard<std::mutex> lk(g_bb.mtx);
        if (!g_bb.nativeHudless[0] || g_bb.nativeW != static_cast<uint32_t>(d.Width) ||
            g_bb.nativeH != d.Height || g_bb.nativeFmt != typedFmt) {
            g_bb.nativeHudless[0].Reset(); g_bb.nativeHudless[1].Reset();
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = d.Width; td.Height = d.Height; td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = typedFmt; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            for (int i = 0; i < 2; ++i) {
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&g_bb.nativeHudless[i])))) {
                    g_bb.nativeHudless[0].Reset(); g_bb.nativeHudless[1].Reset();
                    return;
                }
            }
            g_bb.nativeW = static_cast<uint32_t>(d.Width);
            g_bb.nativeH = d.Height;
            g_bb.nativeFmt = typedFmt;
            Logf("SL-HUDLESS: allocated nativeHudless[2] %ux%u srcFmt=%u -> typedFmt=%u srcState=0x%x",
                 g_bb.nativeW, g_bb.nativeH, (unsigned)d.Format, (unsigned)typedFmt, (unsigned)srcState);
        }
        const int idx = g_bb.nativeIdx ^ 1;
        TwoRadeonD3D12HudCap::OwnScope own;
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            TransitionRes(cmd, hl, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        TransitionRes(cmd, g_bb.nativeHudless[idx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        if (typedFmt==DXGI_FORMAT_R16G16B16A16_FLOAT && AmdNrHudInputIsPq()) {
            // The native tag can refer to a mip chain. Our snapshot has only mip zero.
            D3D12_TEXTURE_COPY_LOCATION dst{},src{};
            dst.pResource=g_bb.nativeHudless[idx].Get(); src.pResource=hl;
            dst.Type=src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cmd->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        } else cmd->CopyResource(g_bb.nativeHudless[idx].Get(), hl);
        TransitionRes(cmd, g_bb.nativeHudless[idx].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            TransitionRes(cmd, hl, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState);
        }
        g_bb.nativeIdx = idx;
        g_bb.nativeTickMs = GetTickCount64();
        g_bb.nativeFreshReady = true;
        g_bb.deferredReady = false;
        g_bb.deferredHudless.Reset();
    }

    static void InvalidateNativeHudless() {
        std::lock_guard<std::mutex> lk(g_bb.mtx);
        g_bb.nativeFreshReady = false;
        g_bb.nativeTickMs = 0;
        g_bb.deferredReady = false;
        g_bb.deferredHudless.Reset();
    }

    static void OnDeferredNativeHudless(ID3D12Resource* hl, D3D12_RESOURCE_STATES srcState) {
        if (!hl) return;
        const D3D12_RESOURCE_DESC d = hl->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || !d.Width || !d.Height) return;
        const DXGI_FORMAT typedFmt = TypelessToTypedHudlessFmt(d.Format);
        std::lock_guard<std::mutex> lk(g_bb.mtx);
        g_bb.deferredHudless = hl;
        g_bb.deferredState = srcState;
        g_bb.deferredW = static_cast<uint32_t>(d.Width);
        g_bb.deferredH = d.Height;
        g_bb.deferredFmt = typedFmt;
        g_bb.deferredReady = true;
        g_bb.nativeTickMs = GetTickCount64();
        static bool s_loggedDeferred = false;
        if (!s_loggedDeferred) {
            s_loggedDeferred = true;
            Logf("SL-HUDLESS: deferred eValidUntilPresent capture armed %ux%u srcFmt=%u -> typedFmt=%u srcState=0x%x",
                 g_bb.deferredW, g_bb.deferredH, (unsigned)d.Format, (unsigned)typedFmt, (unsigned)srcState);
        }
    }

    static void ResetBbCapResources() {
        g_bb.pair.reset();
        g_bb.candidates.reset();
        g_bb.history={};
        g_bb.pending[0]={}; g_bb.pending[1]={};
        g_bb.staging[0].Reset(); g_bb.staging[1].Reset();
        g_bb.hudlessStaging[0].Reset(); g_bb.hudlessStaging[1].Reset();
        g_bb.nativeHudless[0].Reset(); g_bb.nativeHudless[1].Reset();
        g_bb.chainReadback[0].Reset(); g_bb.chainReadback[1].Reset();
        g_bb.chainHold[0].reset(); g_bb.chainHold[1].reset();
        g_bb.chainPendingImage[0] = 0; g_bb.chainPendingImage[1] = 0;
        g_bb.chainPendingKey[0] = 0; g_bb.chainPendingKey[1] = 0;
        g_bb.chainPendingTotal[0] = 0; g_bb.chainPendingTotal[1] = 0;
        g_bb.chainCheckEngine.Shutdown();
        for(auto& lease:g_bb.pqLease) lease.Reset();
        g_bb.pqMissing=g_bb.pqSamples=g_bb.pqStatsTag[0]=g_bb.pqStatsTag[1]=0;
        g_bb.nativeW = 0; g_bb.nativeH = 0; g_bb.nativeFmt = DXGI_FORMAT_UNKNOWN; g_bb.nativeTickMs = 0;
        g_bb.nativeFreshReady = false;
        g_bb.deferredHudless.Reset(); g_bb.deferredReady = false;
        g_bb.deferredW = 0; g_bb.deferredH = 0; g_bb.deferredFmt = DXGI_FORMAT_UNKNOWN;
        g_bb.cl[0].Reset();      g_bb.cl[1].Reset();
        g_bb.al[0].Reset();      g_bb.al[1].Reset();
        g_bb.fence.Reset();
        if (g_bb.fenceEv) { CloseHandle(g_bb.fenceEv); g_bb.fenceEv = nullptr; }
        g_bb.dev.Reset();
        g_bb.fvNext = 0; g_bb.fv[0] = 0; g_bb.fv[1] = 0;
        g_bb.w = 0; g_bb.h = 0; g_bb.fmt = DXGI_FORMAT_UNKNOWN;
    }

    static void ForgetRfChainLocked(IDXGISwapChain* sc) {
        if (!sc) return;
        g_scQueues.erase(sc);
        g_scColorSpaces.erase(sc);
        g_scOutputHdrCache.erase(sc);
        g_scOutputTickCache.erase(sc);
        if (g_menuDamageSwapChain == sc) {
            g_menuDamageSwapChain = nullptr;
            g_menuDamagePresents = 0;
        }
    }

    static bool CaptureBackbufferBeforePresent(IDXGISwapChain* sc) {
        if (!sc || AmdNrIsBformSwapChain(sc)) return false;
        ComPtr<ID3D12CommandQueue> queue;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            auto it = g_scQueues.find(sc);
            if (it == g_scQueues.end() || !it->second) {
                if (!g_rfWindow.load() && g_fallbackDirectQueue) {
                    HWND hwnd = nullptr;
                    ComPtr<IDXGISwapChain1> sc1;
                    DXGI_SWAP_CHAIN_DESC sd{};
                    if ((SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1 && SUCCEEDED(sc1->GetHwnd(&hwnd)) && hwnd) ||
                        (SUCCEEDED(sc->GetDesc(&sd)) && sd.OutputWindow)) {
                        queue = g_fallbackDirectQueue;
                    }
                }
            } else {
                queue = it->second;
            }
        }
        if (!queue && g_rfWindow.load()) {
            // OptiScaler forwards private data to the native chain. Only trust
            // a queue tagged at creation, never guess from the last NGX dispatch.
            ComPtr<IUnknown> tagged;
            UINT size = sizeof(IUnknown*);
            if (FAILED(sc->GetPrivateData(kRfQueue, &size, tagged.GetAddressOf())) ||
                !tagged || FAILED(tagged.As(&queue))) {
                static std::atomic<unsigned> misses{0};
                if (misses.fetch_add(1) < 4) Logf("Step2b: RF unbound Present sc=%p", (void*)sc);
                return false;
            }
            std::lock_guard<std::mutex> lk(g_mtx);
            auto current = g_scQueues.find(g_rfChain);
            if (current == g_scQueues.end() || current->second.Get() != queue.Get()) return false;
            if (sc != g_rfChain) {
                ForgetRfChainLocked(g_rfAlias);
                g_rfAlias = sc;
                g_scQueues[sc] = queue;
                Logf("Step2b: RF native alias sc=%p queue=%p", (void*)sc, (void*)queue.Get());
            }
        }
        if (!queue) return false;
        AmdNrSetPresentQueue(queue.Get());

        ComPtr<IDXGISwapChain3> sc3;
        if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return true;
        {
            DXGI_SWAP_CHAIN_DESC1 sd1{};
            if (SUCCEEDED(sc3->GetDesc1(&sd1))) {
                int recCs = -1;
                uint32_t outHdr = 0;
                const uint64_t nowTick = GetTickCount64();
                bool needOutQuery = false;
                {
                    std::lock_guard<std::mutex> lk(g_mtx);
                    auto itCs = g_scColorSpaces.find(sc);
                    if (itCs != g_scColorSpaces.end()) recCs = itCs->second;
                    auto itTick = g_scOutputTickCache.find(sc);
                    if (itTick == g_scOutputTickCache.end() || (nowTick - itTick->second) > 2000) {
                        needOutQuery = true;
                        g_scOutputTickCache[sc] = nowTick;
                    } else {
                        outHdr = g_scOutputHdrCache[sc];
                    }
                }
                if (needOutQuery) {
                    ComPtr<IDXGIOutput> out;
                    ComPtr<IDXGIOutput6> out6;
                    DXGI_OUTPUT_DESC1 od1{};
                    if (SUCCEEDED(sc->GetContainingOutput(&out)) && out &&
                        SUCCEEDED(out.As(&out6)) && out6 && SUCCEEDED(out6->GetDesc1(&od1)) &&
                        od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                        outHdr = 1u;
                    }
                    std::lock_guard<std::mutex> lk(g_mtx);
                    g_scOutputHdrCache[sc] = outHdr;
                }
                AmdNrSetSwapChainHdrInfo(static_cast<uint32_t>(sd1.Format), recCs, outHdr);
            }
        }
        if (!AmdNrNeedFinal()) return true;

        const UINT bbIdx = sc3->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> bb;
        if (FAILED(sc3->GetBuffer(bbIdx, IID_PPV_ARGS(&bb))) || !bb) return true;

        const D3D12_RESOURCE_DESC bd = bb->GetDesc();
        if (bd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || bd.SampleDesc.Count != 1 ||
            bd.Width < 640 || bd.Height < 360) {
            return true;
        }

        ComPtr<ID3D12Device> qDev;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&qDev))) || !qDev) return true;

        ID3D12CommandList* execList = nullptr;
        UINT64 signalVal = 0;
        int pi = 0;
        {
            std::lock_guard<std::mutex> lk(g_bb.mtx);
            if (g_rfWindow.load() && g_bb.rfLastQueue.Get() != queue.Get()) {
                // Do not let a new queue overtake outstanding copies on the old fence.
                if (g_bb.fence && g_bb.fence->GetCompletedValue() < g_bb.fvNext) return true;
                g_bb.rfLastQueue = queue;
            }
            if (g_bb.dev.Get() != qDev.Get() || g_bb.w != static_cast<uint32_t>(bd.Width) ||
                g_bb.h != bd.Height || g_bb.fmt != bd.Format) {
                ResetBbCapResources();
                g_bb.dev = qDev;
                g_bb.w = static_cast<uint32_t>(bd.Width);
                g_bb.h = bd.Height;
                g_bb.fmt = bd.Format;
                if (FAILED(qDev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_bb.fence))) || !g_bb.fence) {
                    ResetBbCapResources();
                    return true;
                }
                g_bb.fenceEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                for (int i = 0; i < 2; ++i) {
                    if (FAILED(qDev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_bb.al[i]))) ||
                        FAILED(qDev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_bb.al[i].Get(), nullptr, IID_PPV_ARGS(&g_bb.cl[i]))) ||
                        FAILED(g_bb.cl[i]->Close())) {
                        ResetBbCapResources();
                        return true;
                    }
                    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC td{};
                    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    td.Width = g_bb.w; td.Height = g_bb.h; td.DepthOrArraySize = 1; td.MipLevels = 1;
                    td.Format = g_bb.fmt; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    if (FAILED(qDev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                             D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                             IID_PPV_ARGS(&g_bb.staging[i])))) {
                        ResetBbCapResources();
                        return true;
                    }
                }
                Logf("Step2b: staging ready %ux%u fmt=%d on queue=%p", g_bb.w, g_bb.h, (int)g_bb.fmt, (void*)queue.Get());
            }

            ++g_bb.frameTag;
            pi = static_cast<int>(g_bb.frameTag & 1u);
            const UINT64 done = g_bb.fence->GetCompletedValue();
            if (done == UINT64_MAX) { ResetBbCapResources(); return true; }
            g_bb.pair.pump(done, g_baseDir, &Logf);
            g_bb.candidates.pump(done, &Logf);
            if (done < g_bb.fv[pi] && g_bb.fenceEv) {
                g_bb.fence->SetEventOnCompletion(g_bb.fv[pi], g_bb.fenceEv);
                WaitForSingleObject(g_bb.fenceEv, 100);
            }
            if (done < g_bb.fv[pi]) {
                const auto completed = g_bb.fence->GetCompletedValue();
                if (completed == UINT64_MAX || completed < g_bb.fv[pi]) return true;
            }
            // Slot `pi` is now GPU-complete: harvest async Chain Capture stats & release prior snapshot lease.
            g_bb.chainHold[pi].reset();
            g_bb.pqLease[pi].Reset();
            if(g_bb.pqStatsTag[pi] && g_bb.chainReadback[pi]) {
                D3D12_RANGE rr{0,12},wr{0,0};
                void* ptr=nullptr;
                if(SUCCEEDED(g_bb.chainReadback[pi]->Map(0,&rr,&ptr))) {
                    const auto* n=static_cast<const UINT*>(ptr);
                    Logf("HUD-HDR10: completed tag=%u mode=%u PQ=%u linear=%u /4096",
                         g_bb.pqStatsTag[pi],n[0],n[1],n[2]);
                    g_bb.chainReadback[pi]->Unmap(0,&wr);
                }
                g_bb.pqStatsTag[pi]=0;
            }
            if (g_bb.chainPendingImage[pi] && g_bb.chainReadback[pi]) {
                uint32_t* mapped = nullptr;
                D3D12_RANGE rr{ 0, 8 * sizeof(uint32_t) };
                if (SUCCEEDED(g_bb.chainReadback[pi]->Map(0, &rr, reinterpret_cast<void**>(&mapped))) && mapped) {
                    const uint32_t hudPx = mapped[0];
                    const uint32_t coarsePx = mapped[1];
                    const uint32_t votesB=mapped[2], bad=mapped[3];
                    const uint32_t nAgree=mapped[4], nCoarse=mapped[5], cA=mapped[6], cB=mapped[7];
                    D3D12_RANGE wr{ 0, 0 };
                    g_bb.chainReadback[pi]->Unmap(0, &wr);
                    const auto pending=g_bb.pending[pi];
                    if(pending.tag) {
                        auto& st=TwoRadeonD3D12HudCap::Detail::S();
                        auto& hist=g_bb.history;
                        if(pending.key.epoch==st.armEpoch.load() && pending.key.trial==st.trace.pairTrial.load()) {
                            const bool useCoarse=(hudPx>pending.limit) && pending.learnTotal &&
                                (uint64_t(nAgree)*4ull >= uint64_t(pending.learnTotal)*3ull);
                            const uint32_t effN = useCoarse ? nCoarse : hudPx;
                            const uint32_t effA = useCoarse ? cA : coarsePx;
                            const uint32_t effB = useCoarse ? cB : votesB;
                            const unsigned agreePct = pending.learnTotal ? unsigned(100ull * nAgree / pending.learnTotal) : 0u;
                            const auto prev=hist.approved(pending.key,pending.tag,pending.pq);
                            const bool rotate=hist.observe(pending.key,pending.tag,effN,effA,effB,bad,
                                g_bb.chainPendingTotal[pi],pending.limit,pending.pq);
                            const auto approved=hist.approved(pending.key,pending.tag,pending.pq);
                            if(rotate || prev!=approved || hist.streak==1 || pending.tag%300==0)
                                Logf("HUD-PAIR tag=%u trial=%u candidates=%u slots=%u,%u fmt=%u mode=%s agree=%u%% diff=%u votes=%u/%u mismatch=%u streak=%u direction=%u rotate=%u",
                                    pending.tag,pending.key.trial,pending.key.count,pending.key.left,pending.key.right,pending.key.format,
                                    useCoarse?"coarse":"exact",agreePct,effN,effA,effB,bad,hist.streak,approved,unsigned(rotate));
                            if(rotate) ++st.trace.pairTrial;
                        }
                    } else {
                    static uint64_t s_lastChkImg = 0;
                    static uint32_t s_sameImgCnt = 0;
                    const uint64_t curImg = g_bb.chainPendingImage[pi];
                    if (g_bb.pair.fenceValue && g_bb.pair.fenceValue == g_bb.fv[pi])
                        Logf("HUDPAIR-PRE-VS-FINAL tag=%u image=%p mask=%u coarse=%u", g_bb.pair.tag, (void*)curImg, hudPx, coarsePx);
                    if (curImg != s_lastChkImg) {
                        s_lastChkImg = curImg;
                        s_sameImgCnt = 0;
                    }
                    if ((++s_sameImgCnt <= 3) || (s_sameImgCnt % 60) == 0) {
                        const double tot = g_bb.chainPendingTotal[pi] ? double(g_bb.chainPendingTotal[pi]) : 1.0;
                        const double pct = 100.0 * double(hudPx) / tot;
                        const double cpct = 100.0 * double(coarsePx) / tot;
                        Logf("HUDCAP-CHK: image=0x%llx hudPx=%u (%.2f%%) coarsePx=%u (%.2f%%)",
                             (unsigned long long)curImg, hudPx, pct, coarsePx, cpct);
                    }
                    TwoRadeonD3D12HudCap::ChainChecked(g_bb.chainPendingKey[pi], hudPx, coarsePx, g_bb.chainPendingTotal[pi],
                                                       AmdNrGetHudProtectLimitPct());
                    }
                }
                g_bb.pending[pi]={};
                g_bb.chainPendingImage[pi] = 0;
                g_bb.chainPendingKey[pi] = 0;
                g_bb.chainPendingTotal[pi] = 0;
            }
            if (FAILED(g_bb.al[pi]->Reset()) || FAILED(g_bb.cl[pi]->Reset(g_bb.al[pi].Get(), nullptr))) return true;

            auto* cl = g_bb.cl[pi].Get();
            TwoRadeonD3D12HudCap::OwnScope own;
            TransitionRes(cl, bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
            TransitionRes(cl, g_bb.staging[pi].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(g_bb.staging[pi].Get(), bb.Get());
            TransitionRes(cl, g_bb.staging[pi].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            TransitionRes(cl, bb.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);

            // Game HUD protection (Stage 2): Path A native DLSSG.HUDLess -> Path B upstream D3D12 direct + Chain Capture
            const int hudMode = AmdNrGetHudProtectMode();
            ID3D12Resource* hudSrc = nullptr;
            ComPtr<ID3D12Resource> deferredKeep;
            D3D12_RESOURCE_STATES hudSrcState = D3D12_RESOURCE_STATE_COMMON;
            bool isChain = false;
            bool validateOnly = false;
            bool pairRecorded = false, probeRecorded = false;
            std::shared_ptr<TwoRadeonD3D12HudCap::Detail::ProbeBatch> renderPair;
            unsigned direction=0;
            uint64_t chainImage = 0;
            uint64_t validationKey = 0;
            bool preDispatch = false;
            std::shared_ptr<void> chainKeep;
            int hudSrcKind = 0; // 0=Off, 1=Native, 2=Captured, 3=Chain, 4=Fallback
            const bool pqSwap=g_bb.fmt==DXGI_FORMAT_R10G10B10A2_UNORM && AmdNrHudInputIsPq();
            if (hudMode == 0) {
                g_bb.pqMissing=0;
                g_bb.nativeFreshReady = false;
                g_bb.deferredReady = false;
                g_bb.deferredHudless.Reset();
                TwoRadeonD3D12HudCap::OnPresent(qDev.Get(), sc, bb.Get(), g_bb.fmt, g_bb.w, g_bb.h, false);
                hudSrcKind = 0;
            } else if (hudMode == 1) {
                const ULONGLONG nowMs = GetTickCount64();
                const bool nativeFresh = g_bb.nativeFreshReady &&
                    g_bb.nativeTickMs != 0 && (nowMs - g_bb.nativeTickMs) <= 200 &&
                    g_bb.nativeHudless[g_bb.nativeIdx] &&
                    g_bb.nativeW == g_bb.w && g_bb.nativeH == g_bb.h;
                const bool deferredFresh = !nativeFresh && g_bb.deferredReady && g_bb.deferredHudless &&
                    g_bb.nativeTickMs != 0 && (nowMs - g_bb.nativeTickMs) <= 200 &&
                    g_bb.deferredW == g_bb.w && g_bb.deferredH == g_bb.h;
                g_bb.nativeFreshReady = false;
                if(nativeFresh || deferredFresh) g_bb.pqMissing=0;
                if (nativeFresh) {
                    g_bb.deferredReady = false;
                    g_bb.deferredHudless.Reset();
                    TwoRadeonD3D12HudCap::OnPresent(qDev.Get(), sc, bb.Get(), g_bb.fmt, g_bb.w, g_bb.h, false);
                    hudSrc = g_bb.nativeHudless[g_bb.nativeIdx].Get();
                    hudSrcState = D3D12_RESOURCE_STATE_COMMON;
                    hudSrcKind = 1;
                    static uint64_t s_nativeLogCnt = 0;
                    if ((++s_nativeLogCnt == 1) || (s_nativeLogCnt % 300) == 0) {
                        Logf("HUDCAP: Path A Native HUDLess active (count=%llu fmt=%u %ux%u)",
                             (unsigned long long)s_nativeLogCnt, (unsigned)g_bb.nativeFmt, g_bb.nativeW, g_bb.nativeH);
                    }
                } else if (deferredFresh) {
                    deferredKeep = std::move(g_bb.deferredHudless);
                    hudSrcState = g_bb.deferredState;
                    g_bb.deferredReady = false;
                    TwoRadeonD3D12HudCap::OnPresent(qDev.Get(), sc, bb.Get(), g_bb.fmt, g_bb.w, g_bb.h, false);
                    hudSrc = deferredKeep.Get();
                    hudSrcKind = 1;
                    static uint64_t s_deferredLogCnt = 0;
                    if ((++s_deferredLogCnt == 1) || (s_deferredLogCnt % 300) == 0) {
                        Logf("HUDCAP: Path A Native HUDLess (deferred) active (count=%llu fmt=%u %ux%u state=0x%x)",
                             (unsigned long long)s_deferredLogCnt, (unsigned)g_bb.deferredFmt, g_bb.deferredW, g_bb.deferredH,
                             (unsigned)hudSrcState);
                    }
                } else {
                    TwoRadeonD3D12HudCap::OnPresent(qDev.Get(), sc, bb.Get(), g_bb.fmt, g_bb.w, g_bb.h, false);
                    hudSrcKind = 4;
                }
            } else {
                // hudMode == 2: pure heuristic / chain capture (no Streamline dependency, no restart needed)
                g_bb.pqMissing = 0;
                g_bb.nativeFreshReady = false;
                if (hudMode == 2) {
                    g_bb.deferredReady = false;
                    g_bb.deferredHudless.Reset();
                    auto& hs = TwoRadeonD3D12HudCap::Detail::S();
                    static const std::string dumpDir = std::string(g_baseDir) + "dlssnr-amd-capture\\";
                    static const std::string marker = dumpDir + "hud_candidates.once";
                    static bool enabled = GetFileAttributesA(marker.c_str()) != INVALID_FILE_ATTRIBUTES;
                    static unsigned warm = 0, wait = 0;
                    if (enabled && ++warm >= 300 && !g_bb.candidates.buffer) {
                        auto& requested = hs.trace.requestProbe;
                        if (!requested.exchange(true)) Logf("HUD-DUMP armed after %u auto frames",warm);
                        std::shared_ptr<TwoRadeonD3D12HudCap::Detail::ProbeBatch> batch;
                        {
                            std::lock_guard<std::mutex> lock(hs.execMtx);
                            batch.swap(hs.submittedProbe);
                        }
                        if (batch && !batch->key.count && batch->queue == queue.Get() && batch->back == reinterpret_cast<uint64_t>(bb.Get()) &&
                            batch->epoch == hs.armEpoch.load() && batch->present == hs.presents.load()) {
                            std::vector<HudCandidates::Input> inputs;
                            inputs.push_back({g_bb.staging[pi].Get(),batch->back,"final"});
                            for (const auto& item : batch->images)
                                inputs.push_back({item.snapshot->dst.Get(),item.address,item.before?"pre":"readable"});
                            const std::string prefix=dumpDir+"HUD_"+std::to_string(GetCurrentProcessId())+"_"+
                                std::to_string(GetTickCount64())+"_"+std::to_string(g_bb.frameTag);
                            probeRecorded=g_bb.candidates.record(qDev.Get(),cl,inputs,prefix,&Logf);
                            if (probeRecorded) {
                                g_bb.candidates.leases=batch;
                                if (!MoveFileA(marker.c_str(),(prefix+".request").c_str()))
                                    Logf("HUD-DUMP could not consume marker");
                            } else Logf("HUD-DUMP allocation or input check failed");
                            enabled=false;
                        }
                        if (++wait>=900 && enabled) {Logf("HUD-DUMP timeout: no submitted matching batch");enabled=false;}
                        if (!enabled) requested.store(false);
                    }
                    // Consume only the batch submitted on this queue for this exact
                    // back buffer, before OnPresent advances the present counter.
                    std::shared_ptr<TwoRadeonD3D12HudCap::Detail::ProbeBatch> sameFrame;
                    {
                        std::lock_guard<std::mutex> lock(hs.execMtx);
                        sameFrame.swap(hs.submittedProbe);
                    }
                    if (sameFrame && (sameFrame->queue!=queue.Get() ||
                        sameFrame->back!=reinterpret_cast<uint64_t>(bb.Get()) ||
                        sameFrame->epoch!=hs.armEpoch.load() || sameFrame->present!=hs.presents.load() ||
                        sameFrame->images.size()!=2 || !sameFrame->key.count ||
                        sameFrame->key.trial!=hs.trace.pairTrial.load())) sameFrame.reset();
                    const auto cap = TwoRadeonD3D12HudCap::OnPresent(qDev.Get(), sc, bb.Get(), g_bb.fmt, g_bb.w, g_bb.h, true);
                    TwoRadeonD3D12HudCap::TracePresent(queue.Get(), qDev.Get(), bb.Get());
                    if (!cap.hookDiag.empty()) {
                        Logf("HUDCAP-HOOK: %s", cap.hookDiag.c_str());
                    }
                    static int s_lastHudRes = -1;
                    static int s_lastChain = -1;
                    static uint64_t s_hudLogCnt = 0;
                    const int resInt = static_cast<int>(cap.result);
                    const int chInt = cap.chain ? (cap.chainTrusted ? (cap.chainZeroDiff ? 3 : 2) : 1) : 0;
                    if (!cap.chainDiag.empty()) {
                        static uint32_t s_diagLines = 0;
                        if (s_diagLines++ < 8) {
                            Logf("HUDCAP-DIAG: %s", cap.chainDiag.c_str());
                        }
                    }
                    if (resInt != s_lastHudRes || chInt != s_lastChain || (++s_hudLogCnt % 300) == 1) {
                        s_lastHudRes = resInt;
                        s_lastChain = chInt;
                        Logf("HUDCAP: result=%d chain=%d(how=%u) trusted=%d zeroDiff=%d wC=%u iC=%u in=%u recs=%zu[%s] rtvs=%zu psos=%zu backs=%u why=\"%s\"",
                             resInt, cap.chain ? 1 : 0, (unsigned)cap.chainHow, cap.chainTrusted ? 1 : 0,
                             cap.chainZeroDiff ? 1 : 0,
                             cap.chainWriteCopies, cap.chainInputCopies, cap.finalInputCount,
                             cap.recsCount, cap.recsSummary.c_str(),
                             cap.rtvCount, cap.psoCount, cap.backCount, cap.why.c_str());
                    }
                    const bool captured=cap.result==TwoRadeonD3D12HudCap::Result::kCaptured && cap.hudless;
                    const bool pairReady=(!captured || pqSwap) && sameFrame && sameFrame->epoch==hs.armEpoch.load() &&
                              sameFrame->images[0].snapshot->w==g_bb.w && sameFrame->images[0].snapshot->h==g_bb.h &&
                              (!pqSwap || (sameFrame->images[1].snapshot->w==g_bb.w && sameFrame->images[1].snapshot->h==g_bb.h)) &&
                              sameFrame->images[0].snapshot->device==qDev.Get() &&
                              sameFrame->images[1].snapshot->device==qDev.Get();
                    const unsigned pairDirection=pairReady ?
                        g_bb.history.approved(sameFrame->key,g_bb.frameTag,pqSwap) : 0;
                    static unsigned probeTick=0;
                    if (pqSwap && captured && cap.chain && !cap.chainTrusted && !cap.chainZeroDiff && pairReady)
                        ++probeTick;
                    const auto choice=TwoRadeonD3D12HudCap::Detail::ChooseCapture(
                        pqSwap,captured,cap.chain,cap.chainTrusted,cap.chainZeroDiff,pairReady,probeTick,pairDirection!=0);
                    hs.trace.seekPair.store(choice.seekPair);
                    if (choice.validateChain) {
                        static unsigned weakCount=0;
                        if (++weakCount<=3 || weakCount%300==0)
                            Logf("HUD-PQ tag=%u trusted=%u zero=%u ready=%u usePair=%u",
                                 g_bb.frameTag,unsigned(cap.chainTrusted),unsigned(cap.chainZeroDiff),
                                 unsigned(pairReady),unsigned(choice.usePair));
                    }
                    if (captured && !choice.usePair) {
                        hudSrc = cap.hudless;
                        isChain = cap.chain;
                        preDispatch = cap.chain && cap.chainHow == TwoRadeonD3D12HudCap::kPreDispatch;
                        // Any chain capture (how=0/1/2/3) stays validate-only until it earns
                        // chainTrusted (15 consecutive passing checks), preventing untrusted
                        // 100%-mismatch candidates from flashing "Chain" or transferring across GPU.
                        validateOnly = choice.validateChain || (cap.chain && (!cap.chainTrusted ||
                                       ((preDispatch || cap.chainHow == TwoRadeonD3D12HudCap::kRestrictedInput) && cap.chainZeroDiff)));
                        chainImage = cap.chainImage;
                        validationKey = cap.validationKey;
                        chainKeep = cap.chainKeep;
                        auto& trace = TwoRadeonD3D12HudCap::Detail::S().trace;
                        if (preDispatch && trace.savePairs) {
                            auto pre = std::static_pointer_cast<TwoRadeonD3D12HudCap::Detail::ChainSnapshot>(chainKeep);
                            if (pre && pre->debugAfter)
                                pairRecorded = g_bb.pair.record(qDev.Get(), cl, hudSrc,
                                                               pre->debugAfter->dst.Get(), chainImage, g_bb.frameTag, &Logf);
                            if (pairRecorded) {
                                g_bb.pair.snapshots = pre;
                                ++trace.pairsQueued;
                                Logf("HUDPAIR-LINK tag=%u traceFrame=%u image=%p", g_bb.frameTag,
                                     trace.frame.load() - 1, (void*)chainImage);
                            }
                        }
                        hudSrcKind = cap.chain ? 3 : 2;
                    } else if(choice.usePair) {
                        renderPair=std::move(sameFrame);
                        direction=pairDirection;
                        validateOnly=!direction;
                        hudSrc=renderPair->images[0].snapshot->dst.Get();
                        chainImage=renderPair->images[0].address;
                        chainKeep=renderPair;
                        isChain=true;
                        hudSrcKind=5;
                    } else {
                        hudSrcKind = 4;
                    }
                } else {
                    TwoRadeonD3D12HudCap::OnPresent(qDev.Get(), sc, bb.Get(), g_bb.fmt, g_bb.w, g_bb.h, false);
                    hudSrcKind = 4;
                }
            }
            ID3D12Resource* hudOut = nullptr;
            if (hudSrc) {
                const D3D12_RESOURCE_DESC hd = hudSrc->GetDesc();
                // Mode 5 samples each texture via its own typed SRV. Its UAV must use
                // the back-buffer domain, never reinterpret incompatible source bits.
                // Only route a live native FP16 snapshot into the HDR10 packer.
                // Normalize before handoff so C4 never has to re-dispatch into the
                // back buffer conversion UAV for this pair.
                const bool nativePq = pqSwap && hudSrcKind==1 && !deferredKeep &&
                    hd.Format==DXGI_FORMAT_R16G16B16A16_FLOAT;
                const DXGI_FORMAT stageFmt = TypelessToTypedHudlessFmt(
                    (isChain || nativePq) ? g_bb.staging[pi]->GetDesc().Format : hd.Format);
                const D3D12_RESOURCE_FLAGS wantFlags = (isChain || nativePq) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
                if (!g_bb.hudlessStaging[pi] ||
                    g_bb.hudlessStaging[pi]->GetDesc().Width != hd.Width ||
                    g_bb.hudlessStaging[pi]->GetDesc().Height != hd.Height ||
                    g_bb.hudlessStaging[pi]->GetDesc().Format != stageFmt ||
                    ((g_bb.hudlessStaging[pi]->GetDesc().Flags & wantFlags) != wantFlags)) {
                    g_bb.hudlessStaging[pi].Reset();
                    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC td{};
                    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    td.Width = hd.Width; td.Height = hd.Height; td.DepthOrArraySize = 1; td.MipLevels = 1;
                    td.Format = stageFmt; td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    qDev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&g_bb.hudlessStaging[pi]));
                }
                if (g_bb.hudlessStaging[pi]) {
                    if (nativePq || isChain) {
                        // HudMode 5: GPU-side check compares Back (staging[pi]) vs candidate (hudSrc).
                        // Accepts hudSrc when s_hud <= HudLimit or film-grain coarse check passes (s_coarse <= HudLimit),
                        // else safely falls back to Back on GPU.
                        TwoRadeonHudFix::Params cp{};
                        cp.hudMode  = nativePq ? 7u : renderPair ? 6u : 5u;
                        cp.pairDirection=direction;
                        cp.epsilon  = 0.008f;
                        cp.limitPct = AmdNrGetHudProtectLimitPct();
                        cp.residual = 1u;
                        if(renderPair) {
                            cp.limitPct=std::clamp(cp.limitPct,1.0f,12.5f);
                            cp.hudLimit=std::max(1u,unsigned(double(g_bb.w)*g_bb.h*cp.limitPct/100.0));
                        }
                        const bool ok5 = g_bb.chainCheckEngine.Apply(
                            qDev.Get(), cl,
                            g_bb.staging[pi].Get(), hudSrc,
                            renderPair ? renderPair->images[1].snapshot->dst.Get() : g_bb.staging[pi].Get(), nullptr,
                            g_bb.hudlessStaging[pi].Get(), nativePq ? stageFmt : hd.Format,
                            static_cast<uint32_t>(hd.Width), hd.Height, cp, static_cast<uint32_t>(pi),
                            D3D12_RESOURCE_STATE_COMMON);
                        const bool samplePq=nativePq && (++g_bb.pqSamples<=2 || g_bb.pqSamples%300==0);
                        if(samplePq) Logf("HUD-HDR10: FP16 to PQ10 tag=%u slot=%d recorded=%d device=0x%08x",
                            g_bb.frameTag,pi,int(ok5),unsigned(qDev->GetDeviceRemovedReason()));
                        if (ok5) {
                            if(nativePq) g_bb.pqLease[pi]=hudSrc;
                            hudOut = g_bb.hudlessStaging[pi].Get();
                            g_bb.chainHold[pi] = std::move(chainKeep);
                            // Async readback of u1[0,0] (s_hud) into 256-byte readback buffer (harvested on next slot reuse)
                            if (!g_bb.chainReadback[pi]) {
                                D3D12_HEAP_PROPERTIES rhp{}; rhp.Type = D3D12_HEAP_TYPE_READBACK;
                                D3D12_RESOURCE_DESC rbd{};
                                rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                                rbd.Width = 256; rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
                                rbd.SampleDesc.Count = 1; rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                                qDev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd,
                                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                              IID_PPV_ARGS(&g_bb.chainReadback[pi]));
                            }
                            if ((!nativePq || samplePq) && g_bb.chainReadback[pi]) {
                                ID3D12Resource* stTex = g_bb.chainCheckEngine.StatsTexture(static_cast<uint32_t>(pi));
                                if (stTex) {
                                    TransitionRes(cl, stTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                                    D3D12_TEXTURE_COPY_LOCATION dloc{};
                                    dloc.pResource = g_bb.chainReadback[pi].Get();
                                    dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                                    dloc.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_UINT, 8, 1, 1, 256 };
                                    D3D12_TEXTURE_COPY_LOCATION sloc{};
                                    sloc.pResource = stTex;
                                    sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                                    sloc.SubresourceIndex = 0;
                                    D3D12_BOX counters{0,0,0,8,1,1};
                                    cl->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, &counters);
                                    if(renderPair) {
                                        const unsigned learnTotal=((g_bb.w+3u)/4u)*((g_bb.h+3u)/4u);
                                        g_bb.pending[pi]={renderPair->key,g_bb.frameTag,cp.hudLimit,learnTotal,pqSwap};
                                    }
                                    TransitionRes(cl, stTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                    if(samplePq) g_bb.pqStatsTag[pi]=g_bb.frameTag;
                                    g_bb.chainPendingImage[pi] = chainImage;
                                    g_bb.chainPendingKey[pi] = validationKey;
                                    g_bb.chainPendingTotal[pi] = static_cast<uint32_t>(hd.Width) * hd.Height;
                                }
                            }
                        }
                    } else {
                        if (hudSrcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            TransitionRes(cl, hudSrc, hudSrcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        }
                        TransitionRes(cl, g_bb.hudlessStaging[pi].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                        cl->CopyResource(g_bb.hudlessStaging[pi].Get(), hudSrc);
                        TransitionRes(cl, g_bb.hudlessStaging[pi].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                        if (hudSrcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            TransitionRes(cl, hudSrc, D3D12_RESOURCE_STATE_COPY_SOURCE, hudSrcState);
                        }
                        hudOut = g_bb.hudlessStaging[pi].Get();
                    }
                }
            }
            // Feed the existing asynchronous mask check during warmup, but
            // hand off a guessed input only after it has earned trust.
            if (validateOnly) hudOut = nullptr;
            if(renderPair && hudOut) {
                static unsigned count=0;
                if(!(count++%300)) Logf("HUD-PAIR handoff tag=%u direction=%u format=%u",g_bb.frameTag,direction,unsigned(g_bb.fmt));
            }
            if (preDispatch) {
                static unsigned preFrames = 0;
                static bool lastReady = false;
                const bool ready = hudOut != nullptr;
                if (++preFrames == 1 || ready != lastReady || preFrames % 300 == 0)
                    Logf("HUDPRE-HANDOFF tag=%u count=%u key=%llx image=%p ready=%d", g_bb.frameTag,
                         preFrames, validationKey, (void*)chainImage, int(ready));
                lastReady = ready;
            }
            AmdNrSetHudProtectSource(hudSrc && !hudOut ? 4 : hudSrcKind);
            AmdNrHudlessHandoff(hudOut, g_bb.frameTag);

            AmdNrDrawHudOnPresent(cl, bb.Get());
            const HRESULT captureClosed=cl->Close();
            if (FAILED(captureClosed)) {
                if(pqSwap) Logf("HUD-HDR10: capture close failed hr=%08x tag=%u",unsigned(captureClosed),g_bb.frameTag);
                g_bb.pqStatsTag[pi]=0;
                AmdNrHudlessHandoff(nullptr,g_bb.frameTag);
                if (pairRecorded) g_bb.pair.reset();
                if (probeRecorded) g_bb.candidates.reset();
                return true;
            }

            AmdNrBbHandoff(cl, g_bb.staging[pi].Get(), g_bb.frameTag);
            execList = cl;
            signalVal = ++g_bb.fvNext;
            if (pairRecorded) g_bb.pair.fenceValue = signalVal;
            if (probeRecorded) g_bb.candidates.fenceValue = signalVal;
            g_bb.fv[pi] = signalVal;
            if ((++g_bb.okCount == 1) || (g_bb.okCount % 300) == 0) {
                Logf("Step2b: Present capture #%llu frameTag=%u sc=%p bb=%p (%ux%u fmt=%d)",
                     (unsigned long long)g_bb.okCount, g_bb.frameTag, (void*)sc, (void*)bb.Get(),
                     g_bb.w, g_bb.h, (int)g_bb.fmt);
            }
        }
        if (execList) {
            TwoRadeonD3D12HudCap::OwnScope ownExec;
            queue->ExecuteCommandLists(1, &execList);
            queue->Signal(g_bb.fence.Get(), signalVal);
        }
        return true;
    }

    // Capture takes its copy first so neither NR nor XeFG receives the controls.
    static UINT SubmitGameMenuBeforePresent(IDXGISwapChain* sc) {
        if (!AmdNrWantsGameMenu()) return 0;
        TwoRadeonD3D12HudCap::OwnScope ownMenu;
        ComPtr<ID3D12CommandQueue> queue;
        int colorSpace = -1;
        unsigned monitorHdr = 0;
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            const auto it = g_scQueues.find(sc);
            // Only AdoptSwapChain knows the actual Present queue. The late capture heuristic
            // may identify the Evaluate queue, which cannot order writes to the swapchain.
            if (it == g_scQueues.end() || !it->second) return 0;
            queue = it->second;
            if (const auto cs = g_scColorSpaces.find(sc); cs != g_scColorSpaces.end()) colorSpace = cs->second;
            if (const auto hdr = g_scOutputHdrCache.find(sc); hdr != g_scOutputHdrCache.end()) monitorHdr = hdr->second;
        }
        ComPtr<IDXGISwapChain3> sc3;
        if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return 0;
        HWND window = nullptr;
        if (FAILED(sc3->GetHwnd(&window)) || !window) return 0;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        if (FAILED(sc3->GetDesc1(&desc))) return 0;
        ComPtr<ID3D12Resource> bb;
        if (FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) return 0;
        int hdrMode = 0;
        if (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
            (colorSpace < 0 && monitorHdr && desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)) {
            hdrMode = 2;
        } else if (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ||
                   (colorSpace < 0 && desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            hdrMode = 1;
        }
        return AmdNrSubmitGameMenu(queue.Get(), bb.Get(), window, hdrMode) ? desc.BufferCount : 0;
    }

    static void AdoptSwapChain(IUnknown* device, IDXGISwapChain* sc);
    static void AdoptFactory(void* fac);

    template <int S>
    struct Detours {
        static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain* sc, UINT sync, UINT flags) {
            const bool outer = (t_presentDepth++ == 0);
            bool isGameSc = false;
            if (outer && !(flags & DXGI_PRESENT_TEST) && !t_creating && !g_inside) {
                isGameSc = CaptureBackbufferBeforePresent(sc);
                if (isGameSc) SubmitGameMenuBeforePresent(sc);
            }
            using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
            HRESULT hr = S_OK;
            {
                TwoRadeonD3D12HudCap::OwnScope ownPresent;
                hr = reinterpret_cast<Fn>(g_orig[kPresent][S])(sc, sync, flags);
            }
            if (isGameSc) {
                AmdNrOnPostPresent();
            }
            --t_presentDepth;
            return hr;
        }
        static HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
            const bool outer = (t_presentDepth++ == 0);
            bool isGameSc = false;
            bool fullDamage = false;
            if (outer && !(flags & DXGI_PRESENT_TEST) && !t_creating && !g_inside) {
                isGameSc = CaptureBackbufferBeforePresent(sc);
                if (isGameSc) {
                    const UINT menuBuffers = SubmitGameMenuBeforePresent(sc);
                    std::lock_guard<std::mutex> lock(g_mtx);
                    if (menuBuffers) {
                        g_menuDamageSwapChain = sc;
                        g_menuDamagePresents = menuBuffers;
                    }
                    fullDamage = g_menuDamageSwapChain == sc && g_menuDamagePresents > 0;
                }
            }
            using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
            const DXGI_PRESENT_PARAMETERS fullFrame{};
            HRESULT hr = S_OK;
            {
                TwoRadeonD3D12HudCap::OwnScope ownPresent;
                hr = reinterpret_cast<Fn>(g_orig[kPresent1][S])(sc, sync, flags, fullDamage ? &fullFrame : params);
            }
            if (fullDamage && hr == S_OK) {
                std::lock_guard<std::mutex> lock(g_mtx);
                if (g_menuDamageSwapChain == sc && g_menuDamagePresents > 0) --g_menuDamagePresents;
            }
            if (isGameSc) {
                AmdNrOnPostPresent();
            }
            --t_presentDepth;
            return hr;
        }
        static HRESULT STDMETHODCALLTYPE set_colorspace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE cs) {
            if (sc) {
                std::lock_guard<std::mutex> lk(g_mtx);
                g_scColorSpaces[static_cast<IDXGISwapChain*>(sc)] = static_cast<int>(cs);
            }
            using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
            return reinterpret_cast<Fn>(g_orig[kSetColorSpace1][S])(sc, cs);
        }
        static HRESULT STDMETHODCALLTYPE create_sc(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
            ++t_creating;
            using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kCreateSc][S])(f, dev, desc, out);
            --t_creating;
            if (SUCCEEDED(hr) && out && *out && !t_creating) AdoptSwapChain(dev, *out);
            return hr;
        }
        static HRESULT STDMETHODCALLTYPE create_hwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd,
                                                     const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                     IDXGIOutput* output, IDXGISwapChain1** out) {
            ++t_creating;
            using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kCreateHwnd][S])(f, dev, hwnd, desc, fs, output, out);
            --t_creating;
            if (SUCCEEDED(hr) && out && *out && !t_creating) AdoptSwapChain(dev, *out);
            return hr;
        }
        static HRESULT STDMETHODCALLTYPE create_core(IDXGIFactory2* f, IUnknown* dev, IUnknown* win,
                                                     const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output, IDXGISwapChain1** out) {
            ++t_creating;
            using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                   IDXGIOutput*, IDXGISwapChain1**);
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kCreateCore][S])(f, dev, win, desc, output, out);
            --t_creating;
            if (SUCCEEDED(hr) && out && *out && !t_creating) AdoptSwapChain(dev, *out);
            return hr;
        }
        static HRESULT WINAPI create_fac(REFIID riid, void** out) {
            using Fn = HRESULT(WINAPI*)(REFIID, void**);
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kCreateFac][S])(riid, out);
            if (SUCCEEDED(hr) && out && !t_creating) AdoptFactory(*out);
            return hr;
        }
        static HRESULT WINAPI create_fac1(REFIID riid, void** out) {
            using Fn = HRESULT(WINAPI*)(REFIID, void**);
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kCreateFac1][S])(riid, out);
            if (SUCCEEDED(hr) && out && !t_creating) AdoptFactory(*out);
            return hr;
        }
        static HRESULT WINAPI create_fac2(UINT flags, REFIID riid, void** out) {
            using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kCreateFac2][S])(flags, riid, out);
            if (SUCCEEDED(hr) && out && !t_creating) AdoptFactory(*out);
            return hr;
        }
        static void STDMETHODCALLTYPE exec_cmd(ID3D12CommandQueue* q, UINT numLists, ID3D12CommandList* const* lists) {
            if (!t_creating && q && numLists > 0 && lists &&
                TwoRadeonD3D12HudCap::NeedsExecuteHook() &&
                q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                TwoRadeonD3D12HudCap::OnExecuteCommandLists(numLists, lists, q);
            }
            using Fn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
            reinterpret_cast<Fn>(g_orig[kExecCmd][S])(q, numLists, lists);
            if (!t_creating && q && numLists > 0 && lists && !g_fallbackDirectQueue &&
                q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                ID3D12GraphicsCommandList* evalCmd = g_lastEvalCmd;
                bool matched = (evalCmd == nullptr);
                if (evalCmd) {
                    for (UINT i = 0; i < numLists; ++i) {
                        if (lists[i] == evalCmd) { matched = true; break; }
                    }
                }
                if (matched) {
                    std::lock_guard<std::mutex> lk(g_mtx);
                    if (!g_fallbackDirectQueue) g_fallbackDirectQueue = q;
                }
            }
        }
        static void* of(Kind k) {
            switch (k) {
            case kPresent:       return reinterpret_cast<void*>(&present);
            case kPresent1:      return reinterpret_cast<void*>(&present1);
            case kSetColorSpace1:return reinterpret_cast<void*>(&set_colorspace1);
            case kCreateSc:      return reinterpret_cast<void*>(&create_sc);
            case kCreateHwnd: return reinterpret_cast<void*>(&create_hwnd);
            case kCreateCore: return reinterpret_cast<void*>(&create_core);
            case kCreateFac:  return reinterpret_cast<void*>(&create_fac);
            case kCreateFac1: return reinterpret_cast<void*>(&create_fac1);
            case kCreateFac2: return reinterpret_cast<void*>(&create_fac2);
            case kExecCmd:    return reinterpret_cast<void*>(&exec_cmd);
            default: return nullptr;
            }
        }
    };

    static void* DetourOf(Kind k, int s) {
        switch (s) {
        case 0: return Detours<0>::of(k); case 1: return Detours<1>::of(k);
        case 2: return Detours<2>::of(k); case 3: return Detours<3>::of(k);
        case 4: return Detours<4>::of(k); case 5: return Detours<5>::of(k);
        case 6: return Detours<6>::of(k); case 7: return Detours<7>::of(k);
        default: return nullptr;
        }
    }

    static bool HookFnPtr(void* fn, Kind kind) {
        if (!fn) return false;
        std::lock_guard<std::mutex> lk(g_mtx);
        if (auto it = g_hookedFn.find(fn); it != g_hookedFn.end()) return it->second >= 0;
        if (g_used[kind] >= kSlots) { g_hookedFn[fn] = -1; return false; }
        const int s = g_used[kind];
        if (MH_CreateHook(fn, DetourOf(kind, s), &g_orig[kind][s]) != MH_OK) {
            g_hookedFn[fn] = -1;
            return false;
        }
        if (MH_EnableHook(fn) != MH_OK) {
            MH_RemoveHook(fn);
            g_hookedFn[fn] = -1;
            return false;
        }
        g_hookedFn[fn] = s;
        ++g_used[kind];
        return true;
    }

    static bool HookVtableSlot(void* obj, int slot, Kind kind) {
        if (!obj) return false;
        void** vt = *reinterpret_cast<void***>(obj);
        return vt ? HookFnPtr(vt[slot], kind) : false;
    }

    static void AdoptSwapChain(IUnknown* device, IDXGISwapChain* sc) {
        if (!device || !sc) return;
        if (AmdNrIsBformSwapChain(sc)) return;
        ComPtr<ID3D12CommandQueue> queue;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) || !queue) return;
        HookVtableSlot(queue.Get(), 10, kExecCmd);
        {
            ComPtr<ID3D12Device> d12Dev;
            if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d12Dev))) && d12Dev) {
                TwoRadeonD3D12HudCap::OnDevice(d12Dev.Get(), AmdNrGetHudProtectMode() == 2);
            }
        }

        // Require a real window-backed swapchain; B-form's DComp CreateSwapChainForComposition has no HWND.
        HWND hwnd = nullptr;
        ComPtr<IDXGISwapChain1> sc1;
        if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) || !sc1 || FAILED(sc1->GetHwnd(&hwnd)) || !hwnd) {
            DXGI_SWAP_CHAIN_DESC sd{};
            if (FAILED(sc->GetDesc(&sd)) || !sd.OutputWindow) return;
            hwnd = sd.OutputWindow;
        }

        const HWND rfWindow = g_rfWindow.load();
        if (rfWindow) {
            if (hwnd != rfWindow || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
            const HRESULT tag = sc->SetPrivateDataInterface(kRfQueue, queue.Get());
            if (FAILED(tag)) Logf("Step2b: RF queue tag failed hr=%08X", (unsigned)tag);
        }
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            if (rfWindow) {
                ForgetRfChainLocked(g_rfChain);
                ForgetRfChainLocked(g_rfAlias);
                g_rfAlias = nullptr;
                g_rfChain = sc;
            }
            g_scQueues[sc] = queue;
        }
        AmdNrSetPresentQueue(queue.Get());
        const bool okP = HookVtableSlot(sc, 8, kPresent);
        const bool okP1 = sc1 ? HookVtableSlot(sc1.Get(), 22, kPresent1) : false;
        ComPtr<IDXGISwapChain3> sc3;
        const bool okCs = SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3 &&
                          HookVtableSlot(sc3.Get(), 38, kSetColorSpace1);
        Logf("Step2b: adopted swapchain=%p hwnd=%p queue=%p (Present=%d Present1=%d SetCS=%d)",
             (void*)sc, (void*)hwnd, (void*)queue.Get(), (int)okP, (int)okP1, (int)okCs);
    }

    static void AdoptFactory(void* fac) {
        if (!fac) return;
        ComPtr<IDXGIFactory> f;
        if (SUCCEEDED(static_cast<IUnknown*>(fac)->QueryInterface(IID_PPV_ARGS(&f))) && f)
            HookVtableSlot(f.Get(), 10, kCreateSc);
        ComPtr<IDXGIFactory2> f2;
        if (SUCCEEDED(static_cast<IUnknown*>(fac)->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
            HookVtableSlot(f2.Get(), 15, kCreateHwnd);
            HookVtableSlot(f2.Get(), 16, kCreateCore);
        }
    }

    static void AdoptRfContext(IUnknown* queue, IDXGISwapChain* sc) {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow)
            g_rfWindow.store(desc.OutputWindow);
        ComPtr<IDXGIFactory> factory;
        const HRESULT hr = sc->GetParent(IID_PPV_ARGS(&factory));
        if (factory) AdoptFactory(factory.Get());
        Logf("Step2b: RF existing factory=%p hr=%08X hwnd=%p",
             (void*)factory.Get(), (unsigned)hr, (void*)g_rfWindow.load());
        AdoptSwapChain(queue, sc);
    }

    static void Install() {
        TwoRadeonD3D12HudCap::InstallEarlyDeviceHook();
        HMODULE dxgiMain = GetModuleHandleW(L"dxgi.dll");
        wchar_t sysPath[MAX_PATH] = {};
        HMODULE dxgiSys = nullptr;
        if (GetSystemDirectoryW(sysPath, MAX_PATH)) {
            wcscat_s(sysPath, L"\\dxgi.dll");
            dxgiSys = GetModuleHandleW(sysPath);
        }
        HMODULE mods[3] = {
            dxgiMain,
            (dxgiSys && dxgiSys != dxgiMain) ? dxgiSys : nullptr,
            (g_opti && g_opti != dxgiMain && g_opti != dxgiSys) ? g_opti : nullptr
        };
        const struct { const char* name; Kind kind; } entries[] = {
            { "CreateDXGIFactory",  kCreateFac  },
            { "CreateDXGIFactory1", kCreateFac1 },
            { "CreateDXGIFactory2", kCreateFac2 },
        };
        static HMODULE s_hookedMods[6]{};
        for (HMODULE m : mods) {
            if (!m) continue;
            bool seen = false;
            for (HMODULE hm : s_hookedMods) if (hm == m) seen = true;
            if (seen) continue;
            for (HMODULE& hm : s_hookedMods) if (!hm) { hm = m; break; }
            int cnt = 0;
            for (const auto& e : entries) {
                if (HookFnPtr(reinterpret_cast<void*>(GetProcAddress(m, e.name)), e.kind)) ++cnt;
            }
            if (cnt > 0) {
                char mpath[MAX_PATH] = {};
                GetModuleFileNameA(m, mpath, MAX_PATH);
                Logf("Step2b: hooked %d/3 DXGI factory entry points on %p (%s)", cnt, (void*)m, mpath);
            }
        }
    }

    static bool HasPresentHooks() {
        std::lock_guard<std::mutex> lk(g_mtx);
        return (g_used[kPresent] > 0 || g_used[kPresent1] > 0) && !g_scQueues.empty();
    }

    static void EnsureLateHooks(ID3D12GraphicsCommandList* cmd) {
        if (!cmd || HasPresentHooks() || g_lateInitAttempted.exchange(true)) return;
        ComPtr<ID3D12Device> dev;
        if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;

        HMODULE sysDxgi = LoadLibraryW(L"C:\\Windows\\System32\\dxgi.dll");
        if (!sysDxgi) return;
        auto cf1 = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(sysDxgi, "CreateDXGIFactory1"));
        if (!cf1) return;

        ComPtr<IDXGIFactory2> f2;
        if (FAILED(cf1(IID_PPV_ARGS(&f2))) || !f2) return;

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> tempQ;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&tempQ))) || !tempQ) return;

        const bool okEq = HookVtableSlot(tempQ.Get(), 10, kExecCmd);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TwoRadeonNrStep2bLateDummy";
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
        bool okP = false, okP1 = false, okCs = false;
        if (hwnd) {
            DXGI_SWAP_CHAIN_DESC1 sd{};
            sd.Width = 64; sd.Height = 64;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = 2;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sd.SampleDesc.Count = 1;
            ComPtr<IDXGISwapChain1> sc1;
            ++t_creating;
            const HRESULT hr = f2->CreateSwapChainForHwnd(tempQ.Get(), hwnd, &sd, nullptr, nullptr, &sc1);
            --t_creating;
            if (SUCCEEDED(hr) && sc1) {
                okP = HookVtableSlot(sc1.Get(), 8, kPresent);
                okP1 = HookVtableSlot(sc1.Get(), 22, kPresent1);
                ComPtr<IDXGISwapChain3> sc3;
                if (SUCCEEDED(sc1->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3)
                    okCs = HookVtableSlot(sc3.Get(), 38, kSetColorSpace1);
            }
            DestroyWindow(hwnd);
        }
        Logf("Step2b: late Present hook fallback (Present=%d Present1=%d SetCS=%d ExecCmd=%d)",
             (int)okP, (int)okP1, (int)okCs, (int)okEq);
    }

    static void OnEvaluateCmd(ID3D12GraphicsCommandList* cmd) {
        g_lastEvalCmd = cmd;
        if (!HasPresentHooks() && !g_lateInitAttempted.load()) {
            EnsureLateHooks(cmd);
        }
    }
}

static bool HookExport(const char* name, void* detour, void** orig) {
    if (!g_opti) return false;
    FARPROC proc = GetProcAddress(g_opti, name);
    if (!proc) {
        Logf("HookExport: %s not found on OptiScaler module %p", name, (void*)g_opti);
        return false;
    }
    const MH_STATUS c = MH_CreateHook(reinterpret_cast<LPVOID>(proc), detour, orig);
    if (c != MH_OK && c != MH_ERROR_ALREADY_CREATED) {
        Logf("HookExport: MH_CreateHook(%s) failed: %s", name, MH_StatusToString(c));
        return false;
    }
    const MH_STATUS e = MH_EnableHook(reinterpret_cast<LPVOID>(proc));
    if (e != MH_OK && e != MH_ERROR_ENABLED) {
        Logf("HookExport: MH_EnableHook(%s) failed: %s", name, MH_StatusToString(e));
        return false;
    }
    Logf("HookExport: %s hooked at %p", name, (void*)proc);
    return true;
}

static bool IsNonGameHelperExe() {
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return false;
    const char* slash = strrchr(exe, '\\');
    const char* base = slash ? (slash + 1) : exe;
    return (_stricmp(base, "REDEngineErrorReporter.exe") == 0) ||
           (_stricmp(base, "CrashReporter.exe") == 0) ||
           (_stricmp(base, "CrashReport.exe") == 0);
}

static bool HasNgxD3D12Exports(HMODULE m) {
    return m &&
           GetProcAddress(m, "NVSDK_NGX_D3D12_CreateFeature") != nullptr &&
           GetProcAddress(m, "NVSDK_NGX_D3D12_EvaluateFeature") != nullptr &&
           GetProcAddress(m, "NVSDK_NGX_D3D12_ReleaseFeature") != nullptr;
}

static bool IsOptiScalerHostModule(HMODULE m) {
    return HasNgxD3D12Exports(m) &&
           (GetProcAddress(m, "OptiScaler_SetNrFrameLimit") != nullptr ||
            GetProcAddress(m, "CreateDXGIFactory1") != nullptr ||
            GetProcAddress(m, "GetFileVersionInfoW") != nullptr);
}

static HMODULE FindOptiScalerHostModule() {
    HMODULE selfMod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&FindOptiScalerHostModule), &selfMod);

    for (const wchar_t* name : { L"dxgi.dll", L"OptiScaler.dll", L"d3d12.dll", L"version.dll", L"winmm.dll", L"dbghelp.dll", L"wininet.dll", L"winhttp.dll" }) {
        HMODULE m = GetModuleHandleW(name);
        if (m && m != selfMod && HasNgxD3D12Exports(m)) return m;
    }
    if (HMODULE nvngx = GetModuleHandleW(L"nvngx.dll")) {
        if (nvngx != selfMod && IsOptiScalerHostModule(nvngx)) return nvngx;
    }

    HMODULE fallback = nullptr;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                HMODULE m = reinterpret_cast<HMODULE>(me.modBaseAddr);
                if (!m || m == selfMod) continue;
                if (_wcsicmp(me.szModule, L"dlssnr_core.dll") == 0 ||
                    _wcsicmp(me.szModule, L"_nvngx.dll") == 0) {
                    continue;
                }
                if (_wcsicmp(me.szModule, L"nvngx.dll") == 0) {
                    if (!IsOptiScalerHostModule(m)) continue;
                } else if (!HasNgxD3D12Exports(m)) {
                    continue;
                }
                if (_wcsicmp(me.szModule, L"dxgi.dll") == 0 || _wcsicmp(me.szModule, L"OptiScaler.dll") == 0) {
                    fallback = m;
                    break;
                }
                if (!fallback) fallback = m;
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
    return fallback;
}

using PFN_CoGpuSlHudlessCallback = void(__cdecl*)(int api, void* resource, void* cmdBuffer,
                                                  uint32_t resState, uint32_t width, uint32_t height,
                                                  uint32_t format, uint32_t frameId, int lifecycle);
using PFN_OptiRegisterCoGpuSlHudlessCallback = void(__cdecl*)(PFN_CoGpuSlHudlessCallback cb);

static void __cdecl OnCoGpuSlHudless(int api, void* resource, void* cmdBuffer,
                                     uint32_t resState, uint32_t width, uint32_t height,
                                     uint32_t format, uint32_t frameId, int lifecycle) {
    (void)width; (void)height; (void)format; (void)frameId;
    if (api != 0) return; // DX12 only in 2radeonnr.asi / 2radeonnr.dll
    if (!resource || AmdNrGetHudProtectMode() != 1) {
        Step2bDxgi::InvalidateNativeHudless();
        return;
    }
    if (cmdBuffer) {
        Step2bDxgi::OnNativeHudless(
            reinterpret_cast<ID3D12GraphicsCommandList*>(cmdBuffer),
            reinterpret_cast<ID3D12Resource*>(resource),
            static_cast<D3D12_RESOURCE_STATES>(resState));
    } else if (lifecycle == 1) { // sl::ResourceLifecycle::eValidUntilPresent
        Step2bDxgi::OnDeferredNativeHudless(
            reinterpret_cast<ID3D12Resource*>(resource),
            static_cast<D3D12_RESOURCE_STATES>(resState));
    }
}

static bool InstallAdapterCore(HMODULE hostMod, const char* entryTag, IUnknown* rfQueue, IDXGISwapChain* rfSwapchain) {
    static std::mutex s_initMtx;
    static std::atomic<bool> s_done{false};
    static bool s_ready = false;
    std::lock_guard<std::mutex> lk(s_initMtx);
    if (s_done.load()) return s_ready;
    if (IsNonGameHelperExe()) {
        s_done.store(true);
        s_ready = true;
        return true;
    }

    g_opti = hostMod ? hostMod : GetModuleHandleW(nullptr);
    CoreSetRuntimeBaseModule(g_opti);
    // Both ASI and REFramework must see view creation before Auto is armed.
    auto& capture = TwoRadeonD3D12HudCap::Detail::S().trace;
    wchar_t captureFlag[2]{};
    capture.savePairs = GetEnvironmentVariableW(L"NR_HUD_CAPTURE_PAIRS", captureFlag, 2) == 1 &&
                        captureFlag[0] == L'1';
    capture.computeViews = std::make_unique<nr::hudcap::ViewTable>();
    capture.log.store(&Logf);
    g_realDispatchFn = reinterpret_cast<void*>(&RealNgxDispatchTrampoline);

    EnsureBaseDir();
    char modPath[MAX_PATH] = {};
    GetModuleFileNameA(g_opti, modPath, MAX_PATH);
    Logf("%s: g_opti=%p (%s) baseDir=%s", entryTag, (void*)g_opti, modPath, g_baseDir);

    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        Logf("%s: MH_Initialize failed: %s", entryTag, MH_StatusToString(init));
        s_done.store(true);
        s_ready = false;
        return false;
    }

    const bool ok = HookExport("NVSDK_NGX_D3D12_CreateFeature",   reinterpret_cast<void*>(&hk_create),  reinterpret_cast<void**>(&g_realCreate)) &&
                    HookExport("NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(&hk_evaluate), reinterpret_cast<void**>(&g_realEval)) &&
                    HookExport("NVSDK_NGX_D3D12_ReleaseFeature",  reinterpret_cast<void*>(&hk_release), reinterpret_cast<void**>(&g_realRelease));
    Logf("%s: D3D12 NGX hooks %s", entryTag, ok ? "READY" : "FAILED");
    if (g_opti) {
        auto regSlHudless = reinterpret_cast<PFN_OptiRegisterCoGpuSlHudlessCallback>(
            GetProcAddress(g_opti, "OptiRegisterCoGpuSlHudlessCallback"));
        if (regSlHudless) {
            regSlHudless(&OnCoGpuSlHudless);
            Logf("%s: registered OptiRegisterCoGpuSlHudlessCallback (%p)", entryTag, reinterpret_cast<void*>(regSlHudless));
        }
    }
    Step2bDxgi::Install();
    if (rfQueue && rfSwapchain) {
        Step2bDxgi::AdoptRfContext(rfQueue, rfSwapchain);
    }
    const bool ready = ok || (rfQueue != nullptr && rfSwapchain != nullptr) || true;
    s_done.store(true);
    s_ready = ready;
    return ready;
}

extern "C" void InitializeASI() {
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(_ReturnAddress()), &caller);
    AmdNrBindOptiFrameLimit(caller);
    InstallAdapterCore(caller, "InitializeASI", nullptr, nullptr);
}

extern "C" bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    (void)plugin;
    if (api && OPTI_API_HAS(api, IsMenuOpen) && api->IsMenuOpen) {
        AmdNrBindOptiMenuOpen(api->IsMenuOpen);
        Logf("OptiPluginInit: bound api->IsMenuOpen (%p)", reinterpret_cast<void*>(api->IsMenuOpen));
    }
    return true;
}

// ---- REFramework Native Plugin Entry Points (REFramework API v1.x) ----
struct TwoRadeonNrRfPluginVersion {
    int major;
    int minor;
    int patch;
    const char* game_name;
};

struct TwoRadeonNrRfRendererData {
    int renderer_type;   // 0 = D3D11, 1 = D3D12
    void* device;
    void* swapchain;
    void* command_queue;
};

struct TwoRadeonNrRfPluginInitParam {
    const void* reframework_module;
    const TwoRadeonNrRfPluginVersion* version;
    const void* functions;
    const TwoRadeonNrRfRendererData* renderer_data;
};

static bool TryExtractRfD3D12(const void* rawParam, IUnknown** outQueue, IDXGISwapChain** outSc) {
    *outQueue = nullptr;
    *outSc = nullptr;
    if (!rawParam) return false;
    __try {
        const auto* p = reinterpret_cast<const TwoRadeonNrRfPluginInitParam*>(rawParam);
        const auto* rd = p->renderer_data;
        if (!rd || rd->renderer_type != 1 || !rd->swapchain || !rd->command_queue) return false;
        ID3D12CommandQueue* q = nullptr;
        IDXGISwapChain* sc = nullptr;
        IUnknown* qUnk = reinterpret_cast<IUnknown*>(rd->command_queue);
        IUnknown* scUnk = reinterpret_cast<IUnknown*>(rd->swapchain);
        if (FAILED(qUnk->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q))) || !q) return false;
        if (FAILED(scUnk->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&sc))) || !sc) {
            q->Release();
            return false;
        }
        *outQueue = q;
        *outSc = sc;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

extern "C" void reframework_plugin_required_version(TwoRadeonNrRfPluginVersion* version) {
    if (!version) return;
    version->major = 1;
    version->minor = 0;
    version->patch = 0;
    version->game_name = nullptr;
}

extern "C" bool reframework_plugin_initialize(const void* param) {
    if (IsNonGameHelperExe()) return true;
    AmdNrSetSkipMenuInlineHooks(1);
    HMODULE hostMod = FindOptiScalerHostModule();
    AmdNrBindOptiFrameLimit(hostMod);
    IUnknown* rfQueue = nullptr;
    IDXGISwapChain* rfSc = nullptr;
    const bool hasRfD3D12 = TryExtractRfD3D12(param, &rfQueue, &rfSc);
    const bool ok = InstallAdapterCore(hostMod, "InitializeREFramework", rfQueue, rfSc);
    if (rfQueue) rfQueue->Release();
    if (rfSc) rfSc->Release();
    Logf("InitializeREFramework: hostMod=%p hasRfD3D12=%d ok=%d", (void*)hostMod, (int)hasRfD3D12, (int)ok);
    return ok;
}
