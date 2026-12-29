// DXGI portions of DLSSNR-AMD 94190508, nr_asi_main.cpp.
// Only D3D11 swap chains feed this provider. No D3D12 queue or pacing hooks.
#include "dx11_dxgi_hook.h"
#include "dx11_capture.h"
#include <MinHook.h>
#include <wrl/client.h>
#include <mutex>
#include <cwctype>
#include <unordered_map>
#include <cstdio>
#include <cstdarg>
#include <intrin.h>
#include <cmath>
#include <algorithm>
#include <d3d12.h>
using Microsoft::WRL::ComPtr;
namespace {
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
    NVSDK_NGX_Result Get(const char* n, ID3D11Resource** v) const {
        return vtbl->GetD3D11Resource(this, n, reinterpret_cast<void**>(v));
    }
    NVSDK_NGX_Result Get(const char* n, void** v) const            { return vtbl->GetVoidPtr(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, ID3D12Resource** v) const  { return vtbl->GetD3D12Resource(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, int* v) const              { return vtbl->GetInt(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, unsigned int* v) const     { return vtbl->GetUInt(this, n, v); }
    NVSDK_NGX_Result Get(const char* n, float* v) const            { return vtbl->GetFloat(this, n, v); }
};
static_assert(sizeof(NVSDK_NGX_Parameter) == sizeof(void*), "NVSDK_NGX_Parameter layout");
static_assert(sizeof(NVSDK_NGX_ParameterVtbl) == 17 * sizeof(void*), "NVSDK_NGX_ParameterVtbl 17 slots");

struct Feature {
    unsigned width{}, height{}, outW{}, outH{}, flags{};
    unsigned RenderWidth() const { return width; }
    unsigned RenderHeight() const { return height; }
    unsigned DisplayWidth() const { return outW; }
    unsigned DisplayHeight() const { return outH; }
    bool LowResMV() const { return (flags & 2) != 0; }
};
std::mutex featureLock;
std::unordered_map<unsigned, Feature> features;
static uint64_t CoGpuRecordDx11(TwoRadeonNrDx11Record record, ID3D11DeviceContext* context, unsigned handle,
                               const NVSDK_NGX_Parameter* params, const Feature& feature)
{
    const auto resource = [&](const char* name) {
        ID3D11Resource* value = nullptr;
        if (params->Get(name, &value) != NVSDK_NGX_Result_Success || !value)
            params->Get(name, reinterpret_cast<void**>(&value));
        return value;
    };
    const auto get = [&](const char* key, unsigned fallback = 0u) {
        unsigned value{};
        return params->Get(key, &value) == NVSDK_NGX_Result_Success ? value : fallback;
    };
    const auto real = [&](const char* key, float fallback = 0.0f) {
        float value{};
        return params->Get(key, &value) == NVSDK_NGX_Result_Success && std::isfinite(value) ? value : fallback;
    };
    TwoRadeonNrDx11Guides guides{};
    guides.size = sizeof(guides);
    guides.context = context;
    guides.feature = handle;
    guides.motion = resource("MotionVectors");
    if (!guides.motion) guides.motion = resource("DLSSD.MotionVectors");
    guides.depth = resource("Depth");
    if (!guides.depth) guides.depth = resource("DLSSD.Depth");
    auto* color = resource("Color");
    if (!color) color = resource("DLSSD.Color");
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (!guides.motion || !guides.depth || !color || FAILED(color->QueryInterface(IID_PPV_ARGS(&texture)))) return 0;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    guides.allocationWidth = desc.Width;
    guides.allocationHeight = desc.Height;
    const auto width = get("DLSS.Render.Subrect.Dimensions.Width", feature.RenderWidth());
    const auto height = get("DLSS.Render.Subrect.Dimensions.Height", feature.RenderHeight());
    guides.renderWidth = std::min(width ? width : desc.Width, desc.Width);
    guides.renderHeight = std::min(height ? height : desc.Height, desc.Height);
    const auto motionW = feature.LowResMV() ? guides.renderWidth : feature.DisplayWidth();
    const auto motionH = feature.LowResMV() ? guides.renderHeight : feature.DisplayHeight();
    guides.motionRect = {get("DLSS.Input.MV.Subrect.Base.X"),
                         get("DLSS.Input.MV.Subrect.Base.Y"), motionW, motionH};
    guides.depthRect = {get("DLSS.Input.Depth.Subrect.Base.X"),
                        get("DLSS.Input.Depth.Subrect.Base.Y"), guides.renderWidth, guides.renderHeight};
    guides.ngxFlags = feature.flags;
    guides.reset = get("Reset");
    guides.jitterX = real("Jitter.Offset.X");
    guides.jitterY = real("Jitter.Offset.Y");
    guides.motionScaleX = real("MV.Scale.X", 1.0f);
    guides.motionScaleY = real("MV.Scale.Y", 1.0f);
    return record(&guides);
}
using PFN_D11Create = NVSDK_NGX_Result(*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                     NVSDK_NGX_Handle**);
using PFN_D11Evaluate = NVSDK_NGX_Result(*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                                       void*);
PFN_D11Create real_d11_create = nullptr;
PFN_D11Evaluate real_d11_evaluate = nullptr;
NVSDK_NGX_Result (*real_d11_release)(NVSDK_NGX_Handle*);
NVSDK_NGX_Result  hk_d11_create(ID3D11DeviceContext* ctx, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* p,
                                           NVSDK_NGX_Handle** out) {
    Feature f{};
    if (p) {
        p->Get("Width", &f.width);
        p->Get("Height", &f.height);
        p->Get("OutWidth", &f.outW);
        p->Get("OutHeight", &f.outH);
        p->Get("DLSS.Feature.Create.Flags", &f.flags);
    }
    const NVSDK_NGX_Result r = real_d11_create(ctx, feature, p, out);
    if (r == NVSDK_NGX_Result_Success && out && *out) {
        std::lock_guard lock(featureLock);
        if (feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction)
            features[(*out)->Id] = f;
        else features.erase((*out)->Id);
    }
    return r;
}
NVSDK_NGX_Result hk_d11_release(NVSDK_NGX_Handle* h) {
    if (h) { std::lock_guard lock(featureLock); features.erase(h->Id); }
    return real_d11_release(h);
}
thread_local int t_d11_inside = 0;

NVSDK_NGX_Result  hk_d11_evaluate(ID3D11DeviceContext* ctx, const NVSDK_NGX_Handle* h, NVSDK_NGX_Parameter* p,
                                             void* callback) {
    if (t_d11_inside || !ctx || !h || !p) return real_d11_evaluate(ctx, h, p, callback);
    struct Inside { Inside() { ++t_d11_inside; } ~Inside() { --t_d11_inside; } } inside;
    Feature feature{};
    bool known = false;
    {
        std::lock_guard lock(featureLock);
        if (auto it = features.find(h->Id); it != features.end()) { feature = it->second; known = true; }
    }
    const auto ticket = known ? CoGpuRecordDx11(TwoRadeonNrDx11RecordGuides, ctx, h->Id, p, feature) : 0;
    dx11::externalGuide = ticket;
    const auto result = real_d11_evaluate(ctx, h, p, callback);
    dx11::externalGuide = 0;
    if (ticket) TwoRadeonNrDx11FinishGuides(ticket, result == NVSDK_NGX_Result_Success);
    return result;
}
void installNgx(HMODULE module) {
    if (!module) return;
    auto hook = [&](const char* name, auto detour, auto* orig) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(module, name));
        return fn && MH_CreateHook(fn, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(orig)) == MH_OK &&
               MH_EnableHook(fn) == MH_OK;
    };
    if (hook("NVSDK_NGX_D3D11_ReleaseFeature", &hk_d11_release, &real_d11_release) &&
        hook("NVSDK_NGX_D3D11_CreateFeature", &hk_d11_create, &real_d11_create))
        hook("NVSDK_NGX_D3D11_EvaluateFeature", &hk_d11_evaluate, &real_d11_evaluate);
}

HMODULE g_opti{};
std::mutex g_sc_lock;
void log(const char* fmt, ...) {
    char line[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    OutputDebugStringA(line);
}
struct Chain {
    DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_CUSTOM;
    bool host = false;
};
std::unordered_map<IDXGISwapChain*, Chain> chains;
thread_local IDXGISwapChain* hostChain{};
thread_local IDXGISwapChain* nativeChain{};
void adopt_swapchain(IUnknown*, IDXGISwapChain*);
thread_local int t_creating = 0;

enum DetourKind { kDetourPresent, kDetourPresent1, kDetourCreate, kDetourCreateHwnd, kDetourCreateCore, kDetourCreateComp,
                  kDetourResize, kDetourSpace, kDetourKinds };
constexpr int kDetoursPerKind = 8;   // functions of one kind: one per class of swap chain / factory the game makes
void* g_detour_original[kDetourKinds][kDetoursPerKind] = {};   // never cleared: a hook is never removed
int g_detours_used[kDetourKinds] = {};                         // g_sc_lock
std::unordered_map<void*, int> g_hooked_functions[kDetourKinds];   // original function to detour index

thread_local int t_present_depth = 0;
struct PresentDepth {
    IDXGISwapChain* active{};
    PresentDepth(IDXGISwapChain* sc, UINT flags) {
        if (t_present_depth++ || hostChain || (flags & DXGI_PRESENT_TEST)) return;
        Chain chain;
        {
            std::lock_guard lock(g_sc_lock);
            auto it = chains.find(sc);
            if (it == chains.end() || it->second.host) return;
            chain = it->second;
        }
        DXGI_SWAP_CHAIN_DESC desc{};
        ComPtr<ID3D11Device> game;
        if (FAILED(sc->GetDevice(IID_PPV_ARGS(&game))) || FAILED(sc->GetDesc(&desc)) || !desc.OutputWindow) return;
        active = nativeChain = sc;
        dx11::before(sc, desc.OutputWindow, chain.space, true);
    }
    void finish(HRESULT hr) {
        if (active) dx11::after(active, hr);
    }
    ~PresentDepth() { if (active) nativeChain = nullptr; --t_present_depth; }
};
template <int K>
struct ScDetours {
    template <class Fn>
    static Fn original(DetourKind kind) { return reinterpret_cast<Fn>(g_detour_original[kind][K]); }

    static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain* sc, UINT sync, UINT flags) {
        PresentDepth depth(sc, flags);
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        const HRESULT hr = original<Fn>(kDetourPresent)(sc, sync, flags);
        depth.finish(hr);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                              const DXGI_PRESENT_PARAMETERS* params) {
        PresentDepth depth(sc, flags);
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
        const HRESULT hr = original<Fn>(kDetourPresent1)(sc, sync, flags, params);
        depth.finish(hr);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE resize(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
        using Fn = decltype(&resize);
        bool known;
        { std::lock_guard lock(g_sc_lock); known = chains.contains(sc); }
        if (known) TwoRadeonNrDx11ReleaseSwapchain(sc);
        return original<Fn>(kDetourResize)(sc, count, w, h, fmt, flags);
    }
    static HRESULT STDMETHODCALLTYPE space(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE value) {
        using Fn = decltype(&space);
        HRESULT hr = original<Fn>(kDetourSpace)(sc, value);
        if (SUCCEEDED(hr)) {
            std::lock_guard lock(g_sc_lock);
            if (auto it = chains.find(sc); it != chains.end()) it->second.space = value;
        }
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create(IDXGIFactory* f, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                            IDXGISwapChain** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreate)(f, device, desc, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && !t_creating) { adopt_swapchain(device, *out); }
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create_hwnd(IDXGIFactory2* f, IUnknown* device, HWND hwnd,
                                                 const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                 IDXGIOutput* output, IDXGISwapChain1** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreateHwnd)(f, device, hwnd, desc, fs, output, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && !t_creating) { adopt_swapchain(device, *out); }
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create_core(IDXGIFactory2* f, IUnknown* device, IUnknown* window,
                                                 const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output,
                                                 IDXGISwapChain1** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                               IDXGIOutput*, IDXGISwapChain1**);
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreateCore)(f, device, window, desc, output, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && !t_creating) { adopt_swapchain(device, *out); }
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE create_comp(IDXGIFactory2* f, IUnknown* device, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                 IDXGIOutput* output, IDXGISwapChain1** out) {
        using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
                                               IDXGISwapChain1**);
        ++t_creating;
        const HRESULT hr = original<Fn>(kDetourCreateComp)(f, device, desc, output, out);
        --t_creating;
        if (SUCCEEDED(hr) && out && !t_creating) { adopt_swapchain(device, *out); }
        return hr;
    }
    static void* of(DetourKind kind) {
        switch (kind) {
            case kDetourResize: return reinterpret_cast<void*>(&resize);
            case kDetourSpace: return reinterpret_cast<void*>(&space);
            case kDetourPresent: return reinterpret_cast<void*>(&present);
            case kDetourPresent1: return reinterpret_cast<void*>(&present1);
            case kDetourCreate: return reinterpret_cast<void*>(&create);
            case kDetourCreateHwnd: return reinterpret_cast<void*>(&create_hwnd);
            case kDetourCreateCore: return reinterpret_cast<void*>(&create_core);
            case kDetourCreateComp: return reinterpret_cast<void*>(&create_comp);
            default: return nullptr;
        }
    }
};

void* detour_of(DetourKind kind, int k) {
    switch (k) {
        case 0: return ScDetours<0>::of(kind);
        case 1: return ScDetours<1>::of(kind);
        case 2: return ScDetours<2>::of(kind);
        case 3: return ScDetours<3>::of(kind);
        case 4: return ScDetours<4>::of(kind);
        case 5: return ScDetours<5>::of(kind);
        case 6: return ScDetours<6>::of(kind);
        case 7: return ScDetours<7>::of(kind);
        default: return nullptr;
    }
}
static_assert(kDetoursPerKind == 8, "detour_of lists eight instances");
bool system_function(void* fn, HMODULE* owner, std::wstring* name) {
    *owner = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(fn), owner);
    wchar_t path[MAX_PATH] = {};
    if (*owner) GetModuleFileNameW(*owner, path, MAX_PATH);
    *name = path;
    if (const size_t cut = name->find_last_of(L"\\/"); cut != std::wstring::npos) *name = name->substr(cut + 1);
    for (wchar_t& c : *name) c = wchar_t(std::towlower(c));
    if (!*owner || *owner == g_opti) return false;
    wchar_t system[MAX_PATH]{};
    if (!GetSystemDirectoryW(system, MAX_PATH)) return false;
    const std::wstring prefix = std::wstring(system) + L"\\";
    if (_wcsnicmp(path, prefix.c_str(), prefix.size())) return false;
    return *name == L"dxgi.dll" || *name == L"d3d11.dll" || *name == L"d3d12.dll" || *name == L"d3d12core.dll" ||
           *name == L"d3d10core.dll" || *name == L"d3d10_1.dll" || *name == L"d3d10.dll" || name->rfind(L"dxvk", 0) == 0 ||
           name->rfind(L"vkd3d", 0) == 0;
}

// One vtable entry pointed at `value`. A class's table is read-only data: made writable for the store, then put back.
bool write_slot(void** entry, void* value) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(entry, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xff;
    const bool writable = prot == PAGE_READWRITE || prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READWRITE ||
                          prot == PAGE_EXECUTE_WRITECOPY;
    const bool exec = prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ;
    DWORD was = 0;
    if (!writable && !VirtualProtect(entry, sizeof(void*), exec ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &was))
        return false;
    InterlockedExchangePointer(entry, value);
    if (!writable) VirtualProtect(entry, sizeof(void*), was, &was);
    return true;
}

// `object`'s vtable `slot` hooked with the next free detour of `kind` (each function once). False when it runs
// unhooked. The system's functions are patched in place by MinHook, so every call of one reaches its detour. Any other
// module's (the game's executable, a frame generator, OptiScaler, another wrapper) only through the slot: its code may be
// one body shared with unrelated functions (MSVC's /OPT:ICF folds identical ones), and patched in place every caller of
// that body ran the detour with its arguments taken as the method's - in Black Myth Wukong an audio thread's call through
// a body its FSR 3 proxy's Present1 shared, its pointers cut to the UINTs of Present1 (0xC0000005).
bool hook_slot(void* object, int slot, DetourKind kind) {
    void** const entry = *reinterpret_cast<void***>(object) + slot;
    std::lock_guard<std::mutex> guard(g_sc_lock);
    void* const fn = *entry;
    std::unordered_map<void*, int>& hooked = g_hooked_functions[kind];   // (a body folded into two kinds: one detour each)
    for (int k = 0; k < g_detours_used[kind]; ++k)
        if (fn == detour_of(kind, k)) return true;   // the slot leads to our detour already (another object of the class)
    HMODULE owner = nullptr;
    std::wstring name;
    const bool in_place = system_function(fn, &owner, &name);
    if (const auto it = hooked.find(fn); it != hooked.end()) {
        if (in_place || it->second < 0) return it->second >= 0;
        // the same function in another table (another class's, or an object's own copy): this slot to its detour too
        if (write_slot(entry, detour_of(kind, it->second))) return true;
        log("[nr] Present layers: a DXGI function could not be hooked (slot %d, its vtable not writable); they run under "
            "OptiScaler's Present", slot);
        return false;
    }
    if (g_detours_used[kind] >= kDetoursPerKind) {
        hooked[fn] = -1;
        log("[nr] Present layers: more than %d DXGI functions of one kind (slot %d); this one runs unhooked",
            kDetoursPerKind, slot);
        return false;
    }
    const int k = g_detours_used[kind];
    if (!in_place) {
        g_detour_original[kind][k] = fn;   // before the slot leads to the detour
        if (!write_slot(entry, detour_of(kind, k))) {
            g_detour_original[kind][k] = nullptr;
            hooked[fn] = -1;
            log("[nr] Present layers: a DXGI function could not be hooked (slot %d, its vtable not writable); they run "
                "under OptiScaler's Present", slot);
            return false;
        }
        ++g_detours_used[kind];
        hooked[fn] = k;
        return true;
    }
    const MH_STATUS created = MH_CreateHook(fn, detour_of(kind, k), &g_detour_original[kind][k]);
    hooked[fn] = -1;
    if (created != MH_OK) {
        log("[nr] Present layers: a DXGI function could not be hooked (slot %d, %s); they run under OptiScaler's Present",
            slot, MH_StatusToString(created));
        return false;
    }
    ++g_detours_used[kind];   // this instance's original is set (MinHook wrote it) and stays this function's
    if (const MH_STATUS e = MH_EnableHook(fn); e != MH_OK) {
        MH_RemoveHook(fn);
        log("[nr] Present layers: a DXGI function could not be hooked (slot %d, %s); they run under OptiScaler's Present",
            slot, MH_StatusToString(e));
        return false;
    }
    hooked[fn] = k;
    return true;
}

void adopt_swapchain(IUnknown*, IDXGISwapChain* sc) {
    ComPtr<ID3D11Device> device;
    if (!sc || FAILED(sc->GetDevice(IID_PPV_ARGS(&device)))) return;
    { std::lock_guard lock(g_sc_lock); chains[sc] = {}; }
    hook_slot(sc, 8, kDetourPresent);
    hook_slot(sc, 13, kDetourResize);
    ComPtr<IDXGISwapChain1> sc1;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) hook_slot(sc1.Get(), 22, kDetourPresent1);
    ComPtr<IDXGISwapChain3> sc3;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) hook_slot(sc3.Get(), 38, kDetourSpace);
}
void adopt_factory(void* factory) {
    if (!factory) return;
    IDXGIFactory* f = nullptr;
    if (SUCCEEDED(static_cast<IUnknown*>(factory)->QueryInterface(IID_PPV_ARGS(&f))) && f) {
        hook_slot(f, 10, kDetourCreate);
        f->Release();
    }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(static_cast<IUnknown*>(factory)->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
        hook_slot(f2, 15, kDetourCreateHwnd);
        hook_slot(f2, 16, kDetourCreateCore);
        hook_slot(f2, 24, kDetourCreateComp);
        f2->Release();
    }
}
using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
CreateFactoryFn real_create_factory = nullptr, real_create_factory1 = nullptr;
CreateFactory2Fn real_create_factory2 = nullptr;
HRESULT WINAPI hk_create_factory(REFIID riid, void** out) {
    const HRESULT hr = real_create_factory(riid, out);
    if (SUCCEEDED(hr) && out && !t_creating) adopt_factory(*out);
    return hr;
}
HRESULT WINAPI hk_create_factory1(REFIID riid, void** out) {
    const HRESULT hr = real_create_factory1(riid, out);
    if (SUCCEEDED(hr) && out && !t_creating) adopt_factory(*out);
    return hr;
}
HRESULT WINAPI hk_create_factory2(UINT flags, REFIID riid, void** out) {
    const HRESULT hr = real_create_factory2(flags, riid, out);
    if (SUCCEEDED(hr) && out && !t_creating) adopt_factory(*out);
    return hr;
}

// From InitializeASI: the factory creation of the dxgi.dll the game loads (OptiScaler itself when it is dxgi.dll).
void hook_game_dxgi() {
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) {
        log("[nr] Present layers: no dxgi.dll loaded with OptiScaler; they run under OptiScaler's Present (after its "
            "frame generation)");
        return;
    }
    const std::pair<const char*, std::pair<void*, void**>> entries[] = {
        {"CreateDXGIFactory", {reinterpret_cast<void*>(&hk_create_factory), reinterpret_cast<void**>(&real_create_factory)}},
        {"CreateDXGIFactory1", {reinterpret_cast<void*>(&hk_create_factory1), reinterpret_cast<void**>(&real_create_factory1)}},
        {"CreateDXGIFactory2", {reinterpret_cast<void*>(&hk_create_factory2), reinterpret_cast<void**>(&real_create_factory2)}}};
    int hooked = 0;
    for (const auto& [name, hk] : entries) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(dxgi, name));
        if (fn && MH_CreateHook(fn, hk.first, hk.second) == MH_OK && MH_EnableHook(fn) == MH_OK) ++hooked;
    }
    log("[nr] Present layers: %d of 3 DXGI factory entry points hooked in the game's dxgi.dll", hooked);
}

decltype(&D3D11CreateDeviceAndSwapChain) realCreate{};
HRESULT WINAPI create11(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT n, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out,
    ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** ctx) {
    ++t_creating;
    HRESULT hr = realCreate(adapter,type,sw,flags,levels,n,sdk,desc,out,device,level,ctx);
    --t_creating;
    if (SUCCEEDED(hr) && out && !t_creating) adopt_swapchain(nullptr, *out);
    return hr;
}
}
bool dx11::hostBefore(IDXGISwapChain* sc) {
    if (!sc) return false;
    { std::lock_guard lock(g_sc_lock); chains[sc].host = true; }
    if (nativeChain) {
        // A patched host may present an inner interface. Suppress our outer callback on following frames too.
        std::lock_guard lock(g_sc_lock);
        chains[nativeChain].host = true;
        return false;
    }
    hostChain = sc;
    return true;
}
bool dx11::hostAfter(IDXGISwapChain* sc) {
    if (!sc || sc != hostChain) return false;
    hostChain = nullptr;
    return true;
}
extern "C" __declspec(dllexport) void InitializeASI() {
    static std::once_flag once;
    void* caller = _ReturnAddress();
    std::call_once(once, [caller] {
        HMODULE pinned{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&InitializeASI), &pinned);
        MH_Initialize();
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(caller), &g_opti);
        HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
        for (HMODULE candidate : {g_opti, GetModuleHandleW(L"OptiScaler.dll"), dxgi, GetModuleHandleW(L"nvngx.dll")}) {
            if (candidate && GetProcAddress(candidate, "NVSDK_NGX_D3D11_EvaluateFeature")) {
                g_opti = candidate;
                installNgx(candidate);
                break;
            }
        }
        hook_game_dxgi();
        if (HMODULE d11 = GetModuleHandleW(L"d3d11.dll")) {
            void* fn = reinterpret_cast<void*>(GetProcAddress(d11, "D3D11CreateDeviceAndSwapChain"));
            if (fn && MH_CreateHook(fn, reinterpret_cast<void*>(&create11), reinterpret_cast<void**>(&realCreate)) == MH_OK)
                MH_EnableHook(fn);
        }
    });
}
