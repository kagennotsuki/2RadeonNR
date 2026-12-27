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

extern "C" int  ProxyExecute(void* ctx, void* cmdList, const void* params, float adapterMvScale,
                             const AdapterFrameDesc* adapterDesc);
extern "C" void CoreSetRuntimeBaseModule(HMODULE mod);
extern "C" int  AmdNrNeedFinal();
extern "C" int  AmdNrBbHandoff(void* cl, void* tex, unsigned frameTag);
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
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        uint32_t frameTag = 0;
        ComPtr<ID3D12CommandQueue> rfLastQueue;
        uint64_t okCount = 0;
    } g_bb;

    static void ResetBbCapResources() {
        g_bb.staging[0].Reset(); g_bb.staging[1].Reset();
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
            bd.Width < 1920 || bd.Height < 1000) {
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
            if (done < g_bb.fv[pi] && g_bb.fenceEv) {
                g_bb.fence->SetEventOnCompletion(g_bb.fv[pi], g_bb.fenceEv);
                WaitForSingleObject(g_bb.fenceEv, 100);
            }
            if (FAILED(g_bb.al[pi]->Reset()) || FAILED(g_bb.cl[pi]->Reset(g_bb.al[pi].Get(), nullptr))) return true;

            auto* cl = g_bb.cl[pi].Get();
            TransitionRes(cl, bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
            TransitionRes(cl, g_bb.staging[pi].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(g_bb.staging[pi].Get(), bb.Get());
            TransitionRes(cl, g_bb.staging[pi].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            TransitionRes(cl, bb.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
            AmdNrDrawHudOnPresent(cl, bb.Get());
            if (FAILED(cl->Close())) return true;

            AmdNrBbHandoff(cl, g_bb.staging[pi].Get(), g_bb.frameTag);
            execList = cl;
            signalVal = ++g_bb.fvNext;
            g_bb.fv[pi] = signalVal;
            if ((++g_bb.okCount == 1) || (g_bb.okCount % 300) == 0) {
                Logf("Step2b: Present capture #%llu frameTag=%u sc=%p bb=%p (%ux%u fmt=%d)",
                     (unsigned long long)g_bb.okCount, g_bb.frameTag, (void*)sc, (void*)bb.Get(),
                     g_bb.w, g_bb.h, (int)g_bb.fmt);
            }
        }
        if (execList) {
            queue->ExecuteCommandLists(1, &execList);
            queue->Signal(g_bb.fence.Get(), signalVal);
        }
        return true;
    }

    // Capture takes its copy first so neither NR nor XeFG receives the controls.
    static UINT SubmitGameMenuBeforePresent(IDXGISwapChain* sc) {
        if (!AmdNrWantsGameMenu()) return 0;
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
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kPresent][S])(sc, sync, flags);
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
            const HRESULT hr = reinterpret_cast<Fn>(g_orig[kPresent1][S])(sc, sync, flags, fullDamage ? &fullFrame : params);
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
    Step2bDxgi::Install();
    if (rfQueue && rfSwapchain) {
        Step2bDxgi::AdoptRfContext(rfQueue, rfSwapchain);
    }
    s_done.store(true);
    s_ready = ok;
    return ok;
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
