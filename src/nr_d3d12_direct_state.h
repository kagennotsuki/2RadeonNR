#pragma once
// Lightweight D3D12 compute-state tracker & restorer for unified OpenRR / DX12 guide packing.
// Inspired by mochizuki0323/DLSSNR-AMD (nr_d3d12_direct_state) and TheAutomatic/OtterRR hook policy.
//
// Tracks descriptor heaps, compute root signature & arguments, pipeline state (PSO / StateObject),
// and command list lifecycle (CreateCommandList / CreateCommandList1 / Reset / Release) on native
// D3D12Core.dll via MinHook, then restores the host game's state via RAII Scope after our compute
// guide packing finishes on the game's command list.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#if __has_include("MinHook.h")
#include "MinHook.h"
#define NR_D3D12_DIRECT_STATE_HAS_MINHOOK 1
#else
#define NR_D3D12_DIRECT_STATE_HAS_MINHOOK 0
#endif

namespace NrD3d12DirectState {

using Microsoft::WRL::ComPtr;

// ReShade 6.7+ IID_UnwrappedObject (matches ffx_core_reuse.cpp kIidReShadeUnwrappedMv)
inline constexpr GUID kIidReShadeUnwrapped =
    { 0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 } };

template <class T>
inline T* UnwrapNative(T* obj) {
    if (!obj) return nullptr;
    void* p = nullptr;
    if (SUCCEEDED(obj->QueryInterface(kIidReShadeUnwrapped, &p)) && p) {
        auto* raw = static_cast<T*>(p);
        static_cast<IUnknown*>(p)->Release();
        return raw;
    }
    if (p) static_cast<IUnknown*>(p)->Release();
    return obj;
}

inline bool IsHookableD3d12Target(const void* fn, HMODULE selfMod) {
    if (!fn) return false;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(fn), &mod) || !mod) {
        return false;
    }
    if (selfMod && mod == selfMod) return false;
    wchar_t path[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(std::size(path)));
    if (len == 0 || len >= std::size(path)) return false;
    const wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* fslash = wcsrchr(path, L'/');
    const wchar_t* sep = (slash && fslash) ? (slash > fslash ? slash : fslash) : (slash ? slash : fslash);
    const wchar_t* base = sep ? sep + 1 : path;
    // Avoid chaining onto sibling/conflicting D3D12 NR/RR plugins
    if (_wcsnicmp(base, L"dlssnr-amd", 10) == 0 ||
        _wcsnicmp(base, L"openrr-amd", 10) == 0 ||
        _wcsnicmp(base, L"otterrr", 7) == 0) {
        return false;
    }
    return true;
}

struct RootArgs {
    ID3D12RootSignature* rs = nullptr;
    bool rsSet = false;
    uint64_t mask = 0;
    uint8_t kind[64]{};   // 1=Table, 2=CBV, 3=SRV, 4=UAV
    uint64_t value[64]{};
    uint64_t constParamMask = 0;
    uint64_t constDwordMask[64]{};
    std::unique_ptr<std::array<uint32_t, 64>> constVals[64]{};

    void ClearBindings() {
        mask = 0;
        constParamMask = 0;
    }

    void ClearTableBindings() {
        uint64_t m = mask;
        while (m) {
            unsigned long idx = 0;
            _BitScanForward64(&idx, m);
            m &= (m - 1);
            if (kind[idx] == 1) mask &= ~(1ull << idx);
        }
    }

    void SetRs(ID3D12RootSignature* r) {
        if (!rsSet || r != rs) ClearBindings();
        rs = r;
        rsSet = true;
    }

    void SetParam(UINT index, uint8_t k, uint64_t v) {
        if (index >= 64) return;
        mask |= (1ull << index);
        kind[index] = k;
        value[index] = v;
    }

    void SetConst(UINT index, UINT offset, uint32_t v) {
        if (index >= 64 || offset >= 64) return;
        if (!constVals[index]) constVals[index] = std::make_unique<std::array<uint32_t, 64>>();
        if (!(constParamMask & (1ull << index))) {
            constDwordMask[index] = 0;
            constParamMask |= (1ull << index);
        }
        (*constVals[index])[offset] = v;
        constDwordMask[index] |= (1ull << offset);
    }

    void SetConsts(UINT index, UINT count, const void* data, UINT offset) {
        if (!data || index >= 64) return;
        const auto* src = static_cast<const uint32_t*>(data);
        for (UINT i = 0; i < count && (offset + i) < 64; ++i) {
            SetConst(index, offset + i, src[i]);
        }
    }
};

struct CmdListState {
    bool known = false;
    UINT numHeaps = 0;
    ID3D12DescriptorHeap* heaps[2]{};
    ID3D12PipelineState* pso = nullptr;
    ID3D12StateObject* stateObj = nullptr;
    bool pso1Active = false;
    RootArgs compute;

    void ResetTo(ID3D12PipelineState* initialPso) {
        known = true;
        numHeaps = 0;
        heaps[0] = heaps[1] = nullptr;
        pso = initialPso;
        stateObj = nullptr;
        pso1Active = false;
        compute.rs = nullptr;
        compute.rsSet = false;
        compute.ClearBindings();
    }
};

struct Runtime {
    std::mutex installMtx;
    std::atomic<bool> installed{false};
    std::atomic<bool> failed{false};

    std::mutex stateMtx;
    std::unordered_map<ID3D12GraphicsCommandList*, std::unique_ptr<CmdListState>> states;

    // Original function pointers
    using PfnRelease = ULONG (STDMETHODCALLTYPE*)(IUnknown*);
    using PfnReset = HRESULT (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
    using PfnSetPso = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
    using PfnSetHeaps = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
    using PfnSetComputeRs = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
    using PfnSetComputeTable = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    using PfnSetComputeConst = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
    using PfnSetComputeConsts = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
    using PfnSetComputeAddr = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    using PfnSetPso1 = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, ID3D12StateObject*);
    using PfnCreateCl = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                     ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using PfnCreateCl1 = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                      D3D12_COMMAND_LIST_FLAGS, REFIID, void**);

    PfnRelease origRelease = nullptr;
    PfnReset origReset = nullptr;
    PfnSetPso origSetPso = nullptr;
    PfnSetHeaps origSetHeaps = nullptr;
    PfnSetComputeRs origSetComputeRs = nullptr;
    PfnSetComputeTable origSetComputeTable = nullptr;
    PfnSetComputeConst origSetComputeConst = nullptr;
    PfnSetComputeConsts origSetComputeConsts = nullptr;
    PfnSetComputeAddr origSetComputeCbv = nullptr;
    PfnSetComputeAddr origSetComputeSrv = nullptr;
    PfnSetComputeAddr origSetComputeUav = nullptr;
    PfnSetPso1 origSetPso1 = nullptr;
    PfnCreateCl origCreateCl = nullptr;
    PfnCreateCl1 origCreateCl1 = nullptr;

    std::atomic<uint64_t> restoreCount{0};
};

inline Runtime& GetRuntime() {
    // Release hooks can still run from global COM destructors after normal
    // function statics have been destroyed. Keep the hook table and its lock
    // alive until process teardown, including the last fence release.
    static Runtime* const rt = new Runtime;
    return *rt;
}

inline thread_local int t_scopeDepth = 0;
inline thread_local bool t_restoring = false;

inline bool ShouldIgnoreHook() {
    return t_scopeDepth > 0 || t_restoring;
}

inline CmdListState* GetOrCreateStateLocked(ID3D12GraphicsCommandList* cl) {
    auto& rt = GetRuntime();
    auto& ptr = rt.states[cl];
    if (!ptr) ptr = std::make_unique<CmdListState>();
    return ptr.get();
}

inline ULONG STDMETHODCALLTYPE HkRelease(IUnknown* self) {
    auto& rt = GetRuntime();
    const ULONG ref = rt.origRelease(self);
    if (ref == 0 && self) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        rt.states.erase(reinterpret_cast<ID3D12GraphicsCommandList*>(self));
    }
    return ref;
}

inline HRESULT STDMETHODCALLTYPE HkReset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* alloc,
                                         ID3D12PipelineState* pso) {
    auto& rt = GetRuntime();
    const HRESULT hr = rt.origReset(cl, alloc, pso);
    if (SUCCEEDED(hr) && cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->ResetTo(pso);
    }
    return hr;
}

inline void STDMETHODCALLTYPE HkSetPso(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        auto* s = GetOrCreateStateLocked(cl);
        s->pso = pso;
        s->pso1Active = false;
    }
    rt.origSetPso(cl, pso);
}

inline void STDMETHODCALLTYPE HkSetPso1(ID3D12GraphicsCommandList4* cl4, ID3D12StateObject* so) {
    auto& rt = GetRuntime();
    if (cl4 && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        auto* s = GetOrCreateStateLocked(static_cast<ID3D12GraphicsCommandList*>(cl4));
        s->stateObj = so;
        s->pso1Active = true;
    }
    rt.origSetPso1(cl4, so);
}

inline void STDMETHODCALLTYPE HkSetHeaps(ID3D12GraphicsCommandList* cl, UINT numHeaps,
                                         ID3D12DescriptorHeap* const* heaps) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        auto* s = GetOrCreateStateLocked(cl);
        const UINT n = (numHeaps > 2) ? 2u : numHeaps;
        s->numHeaps = n;
        s->heaps[0] = (n >= 1 && heaps) ? heaps[0] : nullptr;
        s->heaps[1] = (n >= 2 && heaps) ? heaps[1] : nullptr;
        s->compute.ClearTableBindings();
    }
    rt.origSetHeaps(cl, numHeaps, heaps);
}

inline void STDMETHODCALLTYPE HkSetComputeRs(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* rs) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetRs(rs);
    }
    rt.origSetComputeRs(cl, rs);
}

inline void STDMETHODCALLTYPE HkSetComputeTable(ID3D12GraphicsCommandList* cl, UINT idx,
                                                D3D12_GPU_DESCRIPTOR_HANDLE h) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetParam(idx, 1, h.ptr);
    }
    rt.origSetComputeTable(cl, idx, h);
}

inline void STDMETHODCALLTYPE HkSetComputeConst(ID3D12GraphicsCommandList* cl, UINT idx, UINT data, UINT offset) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetConst(idx, offset, data);
    }
    rt.origSetComputeConst(cl, idx, data, offset);
}

inline void STDMETHODCALLTYPE HkSetComputeConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT count,
                                                 const void* data, UINT offset) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetConsts(idx, count, data, offset);
    }
    rt.origSetComputeConsts(cl, idx, count, data, offset);
}

inline void STDMETHODCALLTYPE HkSetComputeCbv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetParam(idx, 2, va);
    }
    rt.origSetComputeCbv(cl, idx, va);
}

inline void STDMETHODCALLTYPE HkSetComputeSrv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetParam(idx, 3, va);
    }
    rt.origSetComputeSrv(cl, idx, va);
}

inline void STDMETHODCALLTYPE HkSetComputeUav(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    auto& rt = GetRuntime();
    if (cl && !ShouldIgnoreHook()) {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        GetOrCreateStateLocked(cl)->compute.SetParam(idx, 4, va);
    }
    rt.origSetComputeUav(cl, idx, va);
}

inline HRESULT STDMETHODCALLTYPE HkCreateCl(ID3D12Device* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                            ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso,
                                            REFIID riid, void** ppList) {
    auto& rt = GetRuntime();
    const HRESULT hr = rt.origCreateCl(dev, mask, type, alloc, pso, riid, ppList);
    if (SUCCEEDED(hr) && ppList && *ppList && !ShouldIgnoreHook() &&
        (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        auto* unk = static_cast<IUnknown*>(*ppList);
        ComPtr<ID3D12GraphicsCommandList> gcl;
        if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&gcl))) && gcl) {
            auto* native = UnwrapNative(gcl.Get());
            if (native) {
                std::lock_guard<std::mutex> lk(rt.stateMtx);
                GetOrCreateStateLocked(native)->ResetTo(pso);
            }
        }
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE HkCreateCl1(ID3D12Device4* dev4, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                             D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** ppList) {
    auto& rt = GetRuntime();
    const HRESULT hr = rt.origCreateCl1(dev4, mask, type, flags, riid, ppList);
    if (SUCCEEDED(hr) && ppList && *ppList && !ShouldIgnoreHook() &&
        (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        auto* unk = static_cast<IUnknown*>(*ppList);
        ComPtr<ID3D12GraphicsCommandList> gcl;
        if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&gcl))) && gcl) {
            auto* native = UnwrapNative(gcl.Get());
            if (native) {
                std::lock_guard<std::mutex> lk(rt.stateMtx);
                GetOrCreateStateLocked(native)->ResetTo(nullptr);
            }
        }
    }
    return hr;
}

inline bool InstallHooks(ID3D12Device* dev, ID3D12GraphicsCommandList* cl = nullptr) {
#if !NR_D3D12_DIRECT_STATE_HAS_MINHOOK
    (void)dev; (void)cl;
    return false;
#else
    auto& rt = GetRuntime();
    if (rt.installed.load(std::memory_order_acquire)) return true;
    if (rt.failed.load(std::memory_order_acquire)) return false;

    std::lock_guard<std::mutex> lk(rt.installMtx);
    if (rt.installed.load(std::memory_order_acquire)) return true;
    if (rt.failed.load(std::memory_order_acquire)) return false;

    ID3D12Device* nativeDev = UnwrapNative(dev);
    ID3D12GraphicsCommandList* nativeCl = UnwrapNative(cl);

    ComPtr<ID3D12CommandAllocator> tempAlloc;
    ComPtr<ID3D12GraphicsCommandList> tempCl;
    if (!nativeCl && nativeDev) {
        if (SUCCEEDED(nativeDev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&tempAlloc))) &&
            tempAlloc &&
            SUCCEEDED(nativeDev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, tempAlloc.Get(), nullptr,
                                                   IID_PPV_ARGS(&tempCl))) && tempCl) {
            tempCl->Close();
            nativeCl = UnwrapNative(tempCl.Get());
        }
    }
    if (!nativeDev || !nativeCl) {
        rt.failed.store(true, std::memory_order_release);
        return false;
    }

    HMODULE selfMod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&InstallHooks), &selfMod);

    void** clVt = *reinterpret_cast<void***>(nativeCl);
    void** devVt = *reinterpret_cast<void***>(nativeDev);
    if (!clVt || !devVt) {
        rt.failed.store(true, std::memory_order_release);
        return false;
    }

    struct HookItem {
        void* target;
        void* detour;
        void** orig;
    };
    std::vector<HookItem> items;
    auto addItem = [&](void* target, void* detour, void** orig) -> bool {
        if (!IsHookableD3d12Target(target, selfMod)) return false;
        items.push_back({target, detour, orig});
        return true;
    };

    // Required command list & device hooks (standard D3D12 x64 vtable slots)
    bool ok = true;
    ok = ok && addItem(clVt[2],  reinterpret_cast<void*>(&HkRelease),         reinterpret_cast<void**>(&rt.origRelease));
    ok = ok && addItem(clVt[10], reinterpret_cast<void*>(&HkReset),           reinterpret_cast<void**>(&rt.origReset));
    ok = ok && addItem(clVt[25], reinterpret_cast<void*>(&HkSetPso),          reinterpret_cast<void**>(&rt.origSetPso));
    ok = ok && addItem(clVt[28], reinterpret_cast<void*>(&HkSetHeaps),        reinterpret_cast<void**>(&rt.origSetHeaps));
    ok = ok && addItem(clVt[29], reinterpret_cast<void*>(&HkSetComputeRs),    reinterpret_cast<void**>(&rt.origSetComputeRs));
    ok = ok && addItem(clVt[31], reinterpret_cast<void*>(&HkSetComputeTable), reinterpret_cast<void**>(&rt.origSetComputeTable));
    ok = ok && addItem(clVt[33], reinterpret_cast<void*>(&HkSetComputeConst), reinterpret_cast<void**>(&rt.origSetComputeConst));
    ok = ok && addItem(clVt[35], reinterpret_cast<void*>(&HkSetComputeConsts),reinterpret_cast<void**>(&rt.origSetComputeConsts));
    ok = ok && addItem(clVt[37], reinterpret_cast<void*>(&HkSetComputeCbv),   reinterpret_cast<void**>(&rt.origSetComputeCbv));
    ok = ok && addItem(clVt[39], reinterpret_cast<void*>(&HkSetComputeSrv),   reinterpret_cast<void**>(&rt.origSetComputeSrv));
    ok = ok && addItem(clVt[41], reinterpret_cast<void*>(&HkSetComputeUav),   reinterpret_cast<void**>(&rt.origSetComputeUav));
    ok = ok && addItem(devVt[12],reinterpret_cast<void*>(&HkCreateCl),        reinterpret_cast<void**>(&rt.origCreateCl));

    // Optional ID3D12GraphicsCommandList4::SetPipelineState1 (slot 75)
    ComPtr<ID3D12GraphicsCommandList4> cl4;
    if (ok && SUCCEEDED(nativeCl->QueryInterface(IID_PPV_ARGS(&cl4))) && cl4) {
        void** vt4 = *reinterpret_cast<void***>(cl4.Get());
        if (vt4 && IsHookableD3d12Target(vt4[75], selfMod)) {
            items.push_back({vt4[75], reinterpret_cast<void*>(&HkSetPso1), reinterpret_cast<void**>(&rt.origSetPso1)});
        }
    }
    // Optional ID3D12Device4::CreateCommandList1 (slot 51)
    ComPtr<ID3D12Device4> dev4;
    if (ok && SUCCEEDED(nativeDev->QueryInterface(IID_PPV_ARGS(&dev4))) && dev4) {
        void** dvt4 = *reinterpret_cast<void***>(dev4.Get());
        if (dvt4 && IsHookableD3d12Target(dvt4[51], selfMod)) {
            items.push_back({dvt4[51], reinterpret_cast<void*>(&HkCreateCl1), reinterpret_cast<void**>(&rt.origCreateCl1)});
        }
    }

    if (!ok) {
        rt.failed.store(true, std::memory_order_release);
        return false;
    }

    // Ensure MinHook is initialized (safe if already initialized by host adapter)
    const MH_STATUS initSt = MH_Initialize();
    if (initSt != MH_OK && initSt != MH_ERROR_ALREADY_INITIALIZED) {
        rt.failed.store(true, std::memory_order_release);
        return false;
    }

    // Atomic create + batch enable (OtterRR pattern)
    std::vector<void*> created;
    created.reserve(items.size());
    for (const auto& it : items) {
        const MH_STATUS st = MH_CreateHook(it.target, it.detour, it.orig);
        if (st != MH_OK) {
            for (void* t : created) MH_RemoveHook(t);
            for (const auto& r : items) { if (r.orig) *r.orig = nullptr; }
            rt.failed.store(true, std::memory_order_release);
            return false;
        }
        created.push_back(it.target);
    }

    for (size_t i = 0; i < items.size(); ++i) {
        if (MH_QueueEnableHook(items[i].target) != MH_OK) {
            for (size_t j = 0; j < i; ++j) MH_QueueDisableHook(items[j].target);
            for (void* t : created) MH_RemoveHook(t);
            for (const auto& r : items) { if (r.orig) *r.orig = nullptr; }
            rt.failed.store(true, std::memory_order_release);
            return false;
        }
    }

    if (MH_ApplyQueued() != MH_OK) {
        // Keep trampolines & orig pointers alive for any in-flight threads; disable all entries.
        for (const auto& it : items) MH_QueueDisableHook(it.target);
        if (MH_ApplyQueued() != MH_OK) {
            for (const auto& it : items) MH_DisableHook(it.target);
        }
        rt.failed.store(true, std::memory_order_release);
        return false;
    }

    rt.installed.store(true, std::memory_order_release);
    return true;
#endif
}

inline bool IsReady(ID3D12Device* dev, ID3D12GraphicsCommandList* cl) {
    if (!dev || !cl) return false;
    if (!InstallHooks(dev, cl)) return false;
    auto* native = UnwrapNative(cl);
    if (!native) return false;
    auto& rt = GetRuntime();
    std::lock_guard<std::mutex> lk(rt.stateMtx);
    const auto it = rt.states.find(native);
    return it != rt.states.end() && it->second && it->second->known;
}

inline bool RestoreState(ID3D12GraphicsCommandList* cl) {
    auto& rt = GetRuntime();
    if (!cl || !rt.installed.load(std::memory_order_acquire)) return false;
    auto* native = UnwrapNative(cl);
    if (!native) return false;

    // Copy snapshot under lock so D3D12 calls happen lock-free.
    UINT numHeaps = 0;
    ID3D12DescriptorHeap* heaps[2]{};
    ID3D12PipelineState* pso = nullptr;
    ID3D12StateObject* stateObj = nullptr;
    bool pso1Active = false;
    ID3D12RootSignature* rs = nullptr;
    bool rsSet = false;
    uint64_t mask = 0;
    uint8_t kind[64]{};
    uint64_t value[64]{};
    uint64_t constParamMask = 0;
    uint64_t constDwordMask[64]{};
    std::array<std::unique_ptr<std::array<uint32_t, 64>>, 64> constVals;

    {
        std::lock_guard<std::mutex> lk(rt.stateMtx);
        const auto it = rt.states.find(native);
        if (it == rt.states.end() || !it->second || !it->second->known) return false;
        const auto& s = *it->second;
        numHeaps = s.numHeaps;
        heaps[0] = s.heaps[0];
        heaps[1] = s.heaps[1];
        pso = s.pso;
        stateObj = s.stateObj;
        pso1Active = s.pso1Active;
        rs = s.compute.rs;
        rsSet = s.compute.rsSet;
        mask = s.compute.mask;
        if (mask) {
            memcpy(kind, s.compute.kind, sizeof(kind));
            memcpy(value, s.compute.value, sizeof(value));
        }
        constParamMask = s.compute.constParamMask;
        if (constParamMask) {
            memcpy(constDwordMask, s.compute.constDwordMask, sizeof(constDwordMask));
            uint64_t cm = constParamMask;
            while (cm) {
                unsigned long idx = 0;
                _BitScanForward64(&idx, cm);
                cm &= (cm - 1);
                if (s.compute.constVals[idx]) {
                    constVals[idx] = std::make_unique<std::array<uint32_t, 64>>(*s.compute.constVals[idx]);
                }
            }
        }
    }

    t_restoring = true;
    if (numHeaps > 0 && heaps[0]) {
        cl->SetDescriptorHeaps(numHeaps, heaps);
    }
    if (rsSet && rs) {
        cl->SetComputeRootSignature(rs);
        uint64_t m = mask;
        while (m) {
            unsigned long idx = 0;
            _BitScanForward64(&idx, m);
            m &= (m - 1);
            switch (kind[idx]) {
            case 1:
                if (numHeaps > 0 && heaps[0]) cl->SetComputeRootDescriptorTable(idx, {value[idx]});
                break;
            case 2: cl->SetComputeRootConstantBufferView(idx, value[idx]); break;
            case 3: cl->SetComputeRootShaderResourceView(idx, value[idx]); break;
            case 4: cl->SetComputeRootUnorderedAccessView(idx, value[idx]); break;
            default: break;
            }
        }
        uint64_t cm = constParamMask;
        while (cm) {
            unsigned long idx = 0;
            _BitScanForward64(&idx, cm);
            cm &= (cm - 1);
            if (!constVals[idx]) continue;
            uint64_t dm = constDwordMask[idx];
            while (dm) {
                unsigned long start = 0;
                _BitScanForward64(&start, dm);
                UINT count = 0;
                while ((start + count) < 64 && (dm & (1ull << (start + count)))) {
                    dm &= ~(1ull << (start + count));
                    ++count;
                }
                cl->SetComputeRoot32BitConstants(idx, count, &(*constVals[idx])[start], start);
            }
        }
    }
    if (pso1Active && stateObj) {
        ComPtr<ID3D12GraphicsCommandList4> cl4;
        if (SUCCEEDED(cl->QueryInterface(IID_PPV_ARGS(&cl4))) && cl4) {
            cl4->SetPipelineState1(stateObj);
        }
    } else if (pso) {
        cl->SetPipelineState(pso);
    }
    t_restoring = false;
    rt.restoreCount.fetch_add(1, std::memory_order_relaxed);
    return true;
}

class Scope {
public:
    explicit Scope(ID3D12GraphicsCommandList* cl, bool restore = true)
        : cl_(cl), restore_(restore) {
        ++t_scopeDepth;
    }
    ~Scope() { Release(); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void Release() {
        if (!active_) return;
        active_ = false;
        const int after = --t_scopeDepth;
        if (after == 0 && restore_ && cl_) {
            RestoreState(cl_);
        }
    }

private:
    ID3D12GraphicsCommandList* cl_ = nullptr;
    bool restore_ = false;
    bool active_ = true;
};

}  // namespace NrD3d12DirectState
