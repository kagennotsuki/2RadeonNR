#include "vulkan_present_host.h"
#include "vulkan_hud_auto.h"

extern "C" __declspec(dllexport) PFN_vkVoidFunction TwoRadeonNrVkHudProc(const char* name, PFN_vkVoidFunction next) {
    return VkHud::wrap(name,next);
}
#include "vulkan_present_copy.h"
#include "vulkan_fault_trace.h"
#include "vulkan_b_worker.h"
#include "vulkan_compute.h"
#include "vulkan_interop.h"
#include "vulkan_shared_resources.h"
#include "ffx_api_min.h"
#include "../nr_hotkeys.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <TraceLoggingProvider.h>
#include <psapi.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace TwoRadeonNrVk {

using Microsoft::WRL::ComPtr;

namespace {

TRACELOGGING_DEFINE_PROVIDER(guideTrace, "2RadeonNR-Vulkan-GuidePairing",
    (0x89281877, 0x4454, 0x4dc3, 0x8f, 0x61, 0xb9, 0xb3, 0xa3, 0x6e, 0x15, 0x8d));

bool GuideTraceEnabled() {
    struct Registration {
        Registration() { TraceLoggingRegister(guideTrace); }
        ~Registration() { TraceLoggingUnregister(guideTrace); }
    };
    static const Registration registration;
    return TraceLoggingProviderEnabled(guideTrace, 5, 1);
}

template<class Fn>
Fn Proc(VkDevice device, PFN_vkGetDeviceProcAddr deviceProc, const char* name) {
    return deviceProc ? reinterpret_cast<Fn>(deviceProc(device, name)) : nullptr;
}

template<class Fn>
Fn Proc(const TwoRadeonNrVkPresentInfo& frame, const char* name) {
    return Proc<Fn>(frame.device, frame.deviceProc, name);
}

struct WorkerApi {
    decltype(&TwoRadeonNrVulkanBStartWithDevices) bStart{};
    decltype(&TwoRadeonNrVulkanBSubmit) bSubmit{};
    decltype(&TwoRadeonNrVulkanBPoll) bPoll{};
    decltype(&TwoRadeonNrVulkanBSetVisible) bVisible{};
    decltype(&TwoRadeonNrVulkanBSetPresentAllowed) bSetPresentAllowed{};
    decltype(&TwoRadeonNrVulkanBPresented) bPresented{};
    decltype(&TwoRadeonNrVulkanBStop) bStop{};

    decltype(&TwoRadeonNrVulkanSelectMode) selectMode{};
    decltype(&TwoRadeonNrVulkanShutdownAll) shutdownAll{};
    decltype(&TwoRadeonNrVulkanGetNetDims) getNetDims{};
    decltype(&TwoRadeonNrVulkanApplyRenderExtent) applyExtent{};
    decltype(&TwoRadeonNrVulkanForgetRenderExtent) forgetExtent{};

    decltype(&TwoRadeonNrVulkanGetParams) getParams{};
    decltype(&TwoRadeonNrVulkanSetParams) setParams{};
    decltype(&TwoRadeonNrVulkanDrawPluginTab) drawPluginTab{};
    decltype(&TwoRadeonNrVulkanMenuInput) menuInput{};
    decltype(&TwoRadeonNrVulkanGetHotkeys) getHotkeys{};
    decltype(&TwoRadeonNrVulkanGetHudHotkeys) getHudHotkeys{};
    decltype(&TwoRadeonNrVulkanGetXefgHotkey) getXefgHotkey{};
    decltype(&TwoRadeonNrVulkanOnPostPresent) onPostPresent{};
    decltype(&TwoRadeonNrVulkanFrameLimit) frameLimit{};
    decltype(&TwoRadeonNrVulkanMenuPresent) menuPresent{};
    decltype(&TwoRadeonNrVulkanMenuRelease) menuRelease{};
    decltype(&TwoRadeonNrVulkanGetHudProtectMode) getHudProtectMode{};
    decltype(&TwoRadeonNrVulkanSetHudProtectSource) setHudProtectSource{};

    bool Load() {
        wchar_t exe[32768]{};
        const DWORD length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
        if (!length || length == ARRAYSIZE(exe)) return false;
        const auto dll = std::filesystem::path(exe).parent_path() / L"2radeonnr_vulkan_worker.dll";
        HMODULE library = LoadLibraryExW(dll.c_str(), nullptr,
                                        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!library) return false;
        bStart = reinterpret_cast<decltype(bStart)>(GetProcAddress(library, "TwoRadeonNrVulkanBStartWithDevices"));
        bSubmit = reinterpret_cast<decltype(bSubmit)>(GetProcAddress(library, "TwoRadeonNrVulkanBSubmit"));
        bPoll = reinterpret_cast<decltype(bPoll)>(GetProcAddress(library, "TwoRadeonNrVulkanBPoll"));
        bVisible = reinterpret_cast<decltype(bVisible)>(GetProcAddress(library, "TwoRadeonNrVulkanBSetVisible"));
        bSetPresentAllowed = reinterpret_cast<decltype(bSetPresentAllowed)>(
            GetProcAddress(library, "TwoRadeonNrVulkanBSetPresentAllowed"));
        bPresented = reinterpret_cast<decltype(bPresented)>(GetProcAddress(library, "TwoRadeonNrVulkanBPresented"));
        bStop = reinterpret_cast<decltype(bStop)>(GetProcAddress(library, "TwoRadeonNrVulkanBStop"));
        selectMode = reinterpret_cast<decltype(selectMode)>(GetProcAddress(library, "TwoRadeonNrVulkanSelectMode"));
        shutdownAll = reinterpret_cast<decltype(shutdownAll)>(GetProcAddress(library, "TwoRadeonNrVulkanShutdownAll"));
        getNetDims = reinterpret_cast<decltype(getNetDims)>(GetProcAddress(library, "TwoRadeonNrVulkanGetNetDims"));
        applyExtent = reinterpret_cast<decltype(applyExtent)>(GetProcAddress(library, "TwoRadeonNrVulkanApplyRenderExtent"));
        forgetExtent = reinterpret_cast<decltype(forgetExtent)>(GetProcAddress(library, "TwoRadeonNrVulkanForgetRenderExtent"));
        getParams = reinterpret_cast<decltype(getParams)>(GetProcAddress(library, "TwoRadeonNrVulkanGetParams"));
        setParams = reinterpret_cast<decltype(setParams)>(GetProcAddress(library, "TwoRadeonNrVulkanSetParams"));
        drawPluginTab = reinterpret_cast<decltype(drawPluginTab)>(GetProcAddress(library, "TwoRadeonNrVulkanDrawPluginTab"));
        menuInput = reinterpret_cast<decltype(menuInput)>(GetProcAddress(library, "TwoRadeonNrVulkanMenuInput"));
        getHotkeys = reinterpret_cast<decltype(getHotkeys)>(GetProcAddress(library, "TwoRadeonNrVulkanGetHotkeys"));
        getHudHotkeys = reinterpret_cast<decltype(getHudHotkeys)>(GetProcAddress(library, "TwoRadeonNrVulkanGetHudHotkeys"));
        getXefgHotkey = reinterpret_cast<decltype(getXefgHotkey)>(GetProcAddress(library, "TwoRadeonNrVulkanGetXefgHotkey"));
        onPostPresent = reinterpret_cast<decltype(onPostPresent)>(GetProcAddress(library, "TwoRadeonNrVulkanOnPostPresent"));
        frameLimit = reinterpret_cast<decltype(frameLimit)>(GetProcAddress(library, "TwoRadeonNrVulkanFrameLimit"));
        menuPresent = reinterpret_cast<decltype(menuPresent)>(GetProcAddress(library, "TwoRadeonNrVulkanMenuPresent"));
        menuRelease = reinterpret_cast<decltype(menuRelease)>(GetProcAddress(library, "TwoRadeonNrVulkanMenuRelease"));
        getHudProtectMode = reinterpret_cast<decltype(getHudProtectMode)>(
            GetProcAddress(library, "TwoRadeonNrVulkanGetHudProtectMode"));
        setHudProtectSource = reinterpret_cast<decltype(setHudProtectSource)>(
            GetProcAddress(library, "TwoRadeonNrVulkanSetHudProtectSource"));
        if (bStart && bSubmit && bPoll && bVisible && bStop &&
            selectMode && shutdownAll && getNetDims && applyExtent && forgetExtent) {
            return true;
        }
        FreeLibrary(library);
        *this = {};
        return false;
    }
};

struct ColorLease {
    VkDevice device{};
    PFN_vkDestroyCommandPool destroyPool{};
    PFN_vkDestroyFence destroyFence{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence commandDone{};
    ComPtr<ID3D12Resource> color;
    ComPtr<ID3D12Resource> hudless;
    ComPtr<ID3D12Fence> readyDx, retiredDx;
    SharedImage sharedImage;
    SharedImage sharedHudless;
    SharedFence readyVk, retiredVk;
    uint64_t readyValue{};
    uint64_t retiredValue{};
    uint64_t checkValue{};
    bool hudlessUsed{};
    bool broken{};

    ~ColorLease() {
        if (commandDone) destroyFence(device, commandDone, nullptr);
        if (pool) destroyPool(device, pool, nullptr);
    }
};

struct PresentSemaphore {
    VkDevice device{};
    PFN_vkDestroySemaphore destroy{};
    VkSemaphore handle{};

    ~PresentSemaphore() {
        if (handle) destroy(device, handle, nullptr);
    }
};

struct SwapchainCapture {
    VkDevice device{};
    VkSwapchainKHR swapchain{};
    uint32_t family{};
    DXGI_FORMAT format{};
    DXGI_COLOR_SPACE_TYPE colorSpace{};
    std::vector<VkImage> images;
    // Present waits follow the acquired image. Color copies have their own retirement fences.
    std::vector<std::unique_ptr<PresentSemaphore>> presentSemaphores;
    std::vector<std::unique_ptr<ColorLease>> colorSlots;
    size_t colorSlotLimit{};
    uint64_t busyCaptures{};
    bool broken{};
};

// Asynchronous D3D12 compute pixel-diff verifier for generic Vulkan chain capture candidates.
// Runs on the primary render device AFTER worker g_xqQ retires a color slot, with zero GPU stalls.
struct VkChainVerifier {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> psoClear;
    ComPtr<ID3D12PipelineState> psoCount;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> statsBuf;
    ComPtr<ID3D12Resource> readbackBuf;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent{};
    ID3D12Device* dev{};
    UINT incSize{};
    uint64_t fenceVal{};
    bool ready{};
    bool initFailed{};
    bool statsInCopySrc{};
    bool pending{};
    uint64_t pendingVal{};
    uint64_t pendingKey{};
    uint32_t pendingTotal{};
    uint64_t checkCount{};

    ~VkChainVerifier() { Shutdown(); }

    void Shutdown() {
        if (pending && fence && fence->GetCompletedValue() < pendingVal && fenceEvent) {
            if (SUCCEEDED(fence->SetEventOnCompletion(pendingVal, fenceEvent))) {
                WaitForSingleObject(fenceEvent, 500);
            }
        }
        if (fenceEvent) { CloseHandle(fenceEvent); fenceEvent = nullptr; }
        pending = false;
        ready = false;
        initFailed = false;
        statsInCopySrc = false;
        dev = nullptr;
        fence.Reset();
        readbackBuf.Reset();
        statsBuf.Reset();
        heap.Reset();
        psoCount.Reset();
        psoClear.Reset();
        rs.Reset();
        cl.Reset();
        alloc.Reset();
        queue.Reset();
    }

    bool Busy() const {
        return pending && fence && fence->GetCompletedValue() < pendingVal;
    }

    bool Completed(uint64_t val) const {
        if (!val || !fence) return true;
        const uint64_t done = fence->GetCompletedValue();
        return done != UINT64_MAX && done >= val;
    }

    bool Init(ID3D12Device* d) {
        if (ready && dev == d) return true;
        if (initFailed || !d) return false;
        if (ready && dev != d) Shutdown();

        HMODULE compiler = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                                ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
        const auto compileFn = compiler ? reinterpret_cast<PFN_D3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
        if (!compileFn) { initFailed = true; return false; }

        static constexpr const char* kHlsl = R"(
cbuffer P : register(b0) { uint W; uint H; float Eps; uint Pad; };
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
RWBuffer<uint> u0 : register(u0);
bool differs(float3 a, float3 b, float e) {
    float3 d = abs(a - b);
    float3 m = max(max(abs(a), abs(b)), float3(1.0, 1.0, 1.0));
    return max(d.r / m.r, max(d.g / m.g, d.b / m.b)) > e;
}
[numthreads(1, 1, 1)]
void CSClear() { u0[0] = 0u; u0[1] = 0u; }
groupshared uint gHud;
groupshared uint gCoarse;
[numthreads(8, 8, 1)]
void CSCount(uint3 tid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0u) { gHud = 0u; gCoarse = 0u; }
    GroupMemoryBarrierWithGroupSync();
    if (tid.x < W && tid.y < H) {
        float3 a = t0.Load(int3(tid.xy, 0)).rgb;
        float3 b = t1.Load(int3(tid.xy, 0)).rgb;
        if (differs(a, b, Eps)) InterlockedAdd(gHud, 1u);
        if (differs(a, b, 0.08)) InterlockedAdd(gCoarse, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u) {
        if (gHud != 0u) InterlockedAdd(u0[0], gHud);
        if (gCoarse != 0u) InterlockedAdd(u0[1], gCoarse);
    }
}
)";
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) { initFailed = true; Shutdown(); return false; }
        if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) { initFailed = true; Shutdown(); return false; }
        if (FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)))) { initFailed = true; Shutdown(); return false; }
        cl->Close();

        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 2;
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &srvRange};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &uavRange};
        D3D12_ROOT_SIGNATURE_DESC rsd{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sigBlob, errBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) ||
            FAILED(d->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&rs)))) {
            initFailed = true; Shutdown(); return false;
        }

        auto makePso = [&](const char* entry, ComPtr<ID3D12PipelineState>& outPso) -> bool {
            ComPtr<ID3DBlob> cs, err;
            if (FAILED(compileFn(kHlsl, std::strlen(kHlsl), "vk_chain_check.hlsl", nullptr, nullptr,
                                 entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err)) || !cs) return false;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs.Get();
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            return SUCCEEDED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&outPso)));
        };
        if (!makePso("CSClear", psoClear) || !makePso("CSCount", psoCount)) {
            initFailed = true; Shutdown(); return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 3;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) { initFailed = true; Shutdown(); return false; }
        incSize = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        auto makeBuf = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES initState, ComPtr<ID3D12Resource>& outBuf) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = heapType;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 256;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = flags;
            return SUCCEEDED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, initState, nullptr, IID_PPV_ARGS(&outBuf)));
        };
        if (!makeBuf(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, statsBuf) ||
            !makeBuf(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST, readbackBuf)) {
            initFailed = true; Shutdown(); return false;
        }

        if (FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { initFailed = true; Shutdown(); return false; }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        dev = d;
        ready = true;
        statsInCopySrc = false;
        return true;
    }

    void Poll(LogLine log) {
        if (!pending || !fence) return;
        const uint64_t done = fence->GetCompletedValue();
        if (done == UINT64_MAX || done < pendingVal) return;
        uint32_t counts[2]{};
        D3D12_RANGE rr{0, sizeof(counts)};
        void* mapped = nullptr;
        if (SUCCEEDED(readbackBuf->Map(0, &rr, &mapped)) && mapped) {
            std::memcpy(counts, mapped, sizeof(counts));
            D3D12_RANGE wr{0, 0};
            readbackBuf->Unmap(0, &wr);
        }
        const uint64_t key = pendingKey;
        const uint32_t total = pendingTotal;
        pending = false;
        const auto res = VkHud::chainChecked(key, counts[0], counts[1], total, 25.0f);
        ++checkCount;
        if (log && (checkCount <= 12 || res.trusted || res.refused || res.zeroDiff || (checkCount % 60) == 0)) {
            const double hudPct = total ? (100.0 * double(counts[0]) / double(total)) : 0.0;
            const double coarsePct = total ? (100.0 * double(counts[1]) / double(total)) : 0.0;
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "VK-HUD-CHAIN img=0x%llx hud=%.2f%% coarse=%.2f%% ok=%u mis=%u bad=%u trusted=%d refused=%d zero=%d",
                          static_cast<unsigned long long>(key & 0xFFFFFFull), hudPct, coarsePct,
                          res.ok, res.misfits, res.bad, res.trusted ? 1 : 0, res.refused ? 1 : 0, res.zeroDiff ? 1 : 0);
            log(msg);
        }
    }

    bool Submit(ID3D12Device* d, ID3D12Resource* color, ID3D12Resource* hudless, uint32_t w, uint32_t h,
                ID3D12Fence* waitFence, uint64_t waitVal, uint64_t key, uint64_t& outCheckVal) {
        if (!d || !color || !hudless || !w || !h || !waitFence || Busy()) return false;
        if (!Init(d)) return false;

        auto cpuAt = [&](UINT idx) {
            D3D12_CPU_DESCRIPTOR_HANDLE hdl = heap->GetCPUDescriptorHandleForHeapStart();
            hdl.ptr += static_cast<SIZE_T>(idx) * incSize;
            return hdl;
        };
        auto gpuAt = [&](UINT idx) {
            D3D12_GPU_DESCRIPTOR_HANDLE hdl = heap->GetGPUDescriptorHandleForHeapStart();
            hdl.ptr += static_cast<UINT64>(idx) * incSize;
            return hdl;
        };
        auto makeSrv = [&](ID3D12Resource* res, UINT idx) {
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = res->GetDesc().Format;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(res, &vd, cpuAt(idx));
        };
        makeSrv(color, 0);
        makeSrv(hudless, 1);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 2;
        dev->CreateUnorderedAccessView(statsBuf.Get(), nullptr, &ud, cpuAt(2));

        if (FAILED(alloc->Reset()) || FAILED(cl->Reset(alloc.Get(), nullptr))) return false;
        auto trans = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
            cl->ResourceBarrier(1, &b);
        };
        trans(color, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        trans(hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (statsInCopySrc) {
            trans(statsBuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            statsInCopySrc = false;
        }
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        struct { uint32_t w, h; float eps; uint32_t pad; } rc{w, h, 0.008f, 0u};
        cl->SetComputeRoot32BitConstants(0, 4, &rc, 0);
        cl->SetComputeRootDescriptorTable(1, gpuAt(0));
        cl->SetComputeRootDescriptorTable(2, gpuAt(2));
        cl->SetPipelineState(psoClear.Get());
        cl->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER uavB{};
        uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavB.UAV.pResource = statsBuf.Get();
        cl->ResourceBarrier(1, &uavB);
        cl->SetPipelineState(psoCount.Get());
        cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
        trans(statsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        statsInCopySrc = true;
        cl->CopyBufferRegion(readbackBuf.Get(), 0, statsBuf.Get(), 0, 8);
        trans(hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        trans(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (FAILED(cl->Close())) return false;

        if (FAILED(queue->Wait(waitFence, waitVal))) return false;
        ID3D12CommandList* lists[] = {cl.Get()};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t nextVal = ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), nextVal))) return false;
        pending = true;
        pendingVal = nextVal;
        pendingKey = key;
        pendingTotal = w * h;
        outCheckVal = nextVal;
        return true;
    }
};

struct CaptureState {
    std::mutex mutex;
    std::mutex bridgeMutex;
    WorkerApi worker;
    ComPtr<ID3D12Device> render, neural;
    VkChainVerifier chainCheck;
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice vkDevice{};
    PFN_vkGetDeviceProcAddr deviceProc{};
    VkDevice workerDevice{};
    VulkanComputeBridge bridge;
    std::unordered_map<void*, uint32_t> ffxCreateFlags;
    std::vector<SwapchainCapture> swaps;
    LogLine log{};
    int frameNumber{};
    int ffxFrameNumber{};
    int lastBConsumedAuxFrame{-1};
    bool lastBHadMv = false, lastBHadDepth = false;
    VkSwapchainKHR boundBSwapchain = VK_NULL_HANDLE;
    uint64_t ffxDispatches{};
    bool nrEnabled{false};
    bool bStarted{};
    bool activeModeValid{};
    bool activeNrOn{false};
    uint32_t activeNetW{};
    uint32_t activeNetH{};
    uint32_t lastRenderW{};
    uint32_t lastRenderH{};
    void* lastFfxContext{};
    std::array<uint32_t, 6> ffxShape{};
    bool pageDownPressed{};
    int hotkeyMenu{TwoRadeonNrDefaultMenuHotkey(true)};
    int hotkeyNr{TwoRadeonNrDefaultNrHotkey(true)};
    int hotkeyHud{TwoRadeonNrDefaultHudHotkey(true)};
    int hotkeyHudDetail{TwoRadeonNrDefaultHudDetailHotkey(true)};
    int hotkeyXefg{TwoRadeonNrDefaultXefgHotkey(true)};
    int prevNrVk{TwoRadeonNrDefaultNrHotkey(true)};
    bool startupWantsWorker{false};
    VkSwapchainKHR lastPresentSwapchain{VK_NULL_HANDLE};
    bool setupError{};
    ULONGLONG nextCommitSample{};
    bool commitPressure{};
    VkDevice lostDevice{};

    CaptureState() {
        wchar_t exe[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            const auto gameDir = std::filesystem::path(exe).parent_path();
            const auto ini = (gameDir / L"xess_proxy.saved.ini").string();
            TwoRadeonNrLoadHotkeysFromIni(ini, hotkeyMenu, hotkeyNr, &hotkeyHud, &hotkeyHudDetail, &hotkeyXefg);
            prevNrVk = hotkeyNr;

            FILE* iniFile = nullptr;
            if (fopen_s(&iniFile, ini.c_str(), "r") == 0 && iniFile) {
                char line[256]{};
                while (fgets(line, sizeof(line), iniFile)) {
                    char* eq = std::strchr(line, '=');
                    if (!eq) continue;
                    *eq = '\0';
                    char* k = line;
                    while (*k == ' ' || *k == '\t') ++k;
                    const int iv = std::atoi(eq + 1);
                    if ((!std::strcmp(k, "hud_on") || !std::strcmp(k, "xefg_fps_cap_mode")) && iv != 0) {
                        startupWantsWorker = true;
                    }
                }
                std::fclose(iniFile);
            }

            const auto startPath = gameDir / L"xess_proxy.nrstart.txt";
            FILE* startFile = nullptr;
            if (_wfopen_s(&startFile, startPath.c_str(), L"rb") == 0) {
                nrEnabled = std::fgetc(startFile) == '1';
                std::fclose(startFile);
            }
        }
    }

    void Report(const char* operation, long result) const {
        if (!log) return;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char message[256]{};
        std::snprintf(message, sizeof(message), "[2RadeonNR Vulkan %02u:%02u:%02u.%03u] %s result=0x%08lx",
                      st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, operation, result);
        log(message);
    }

    void Note(const char* detail) const {
        if (!log) return;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char message[256]{};
        std::snprintf(message, sizeof(message), "[2RadeonNR Vulkan %02u:%02u:%02u.%03u] %s",
                      st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, detail);
        log(message);
    }

    bool PauseForCommitPressure() {
        const auto now = GetTickCount64();
        if (now < nextCommitSample) return commitPressure;
        nextCommitSample = now + 250;
        PERFORMANCE_INFORMATION info{};
        if (!K32GetPerformanceInfo(&info, sizeof(info))) return commitPressure;
        constexpr uint64_t mib = 1024 * 1024;
        const uint64_t freeCommit = info.CommitLimit > info.CommitTotal
            ? uint64_t(info.CommitLimit - info.CommitTotal) * info.PageSize / mib : 0;
        const bool pause = freeCommit < (commitPressure ? 2048u : 1024u);
        if (pause != commitPressure) {
            commitPressure = pause;
            if (pause && worker.bVisible) worker.bVisible(FALSE);
            char message[128];
            std::snprintf(message, sizeof(message), "NR %s: system commit headroom=%llu MiB",
                          pause ? "paused" : "resumed", static_cast<unsigned long long>(freeCommit));
            Note(message);
        }
        return commitPressure;
    }
};

CaptureState& State() {
    static auto* state = new CaptureState;
    return *state;
}

DXGI_FORMAT GetDxgiFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool GetColorSpace(VkColorSpaceKHR space, DXGI_COLOR_SPACE_TYPE& result) {
    if (space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        result = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        return true;
    }
    if (space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) {
        result = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        return true;
    }
    if (space == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
        result = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        return true;
    }
    return false;
}

// Verbatim Windows SDR white level query from DLSSNR-AMD 0.1.0-hotfix (MIT, Copyright (c) 2026 mochizuki0323)
// windows/src/pe/nr_asi_main.cpp:1894-1923
float QueryWindowsSdrWhiteByDevice(const wchar_t* deviceName) {
    if (!deviceName || !deviceName[0]) return 0.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    UINT32 path_count = 0;
    while (result == ERROR_INSUFFICIENT_BUFFER) {
        UINT32 mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return 0.0f;
        paths.resize(path_count);
        modes.resize(mode_count);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
    }
    if (result != ERROR_SUCCESS) return 0.0f;
    for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, deviceName) != 0)
            continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) return 0.0f;
        const float nits = float(white.SDRWhiteLevel) / 1000.0f * 80.0f;
        return nits == 200.0f ? 203.0f : nits;
    }
    return 0.0f;
}

float QueryWindowSdrWhiteNits(HWND window, DXGI_COLOR_SPACE_TYPE colorSpace) {
    if (colorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
        colorSpace != DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
        return 0.0f;
    }
    static ULONGLONG lastTick = 0;
    static HMONITOR lastMon = nullptr;
    static float cachedWhite = 0.0f;
    const HMONITOR mon = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
    const ULONGLONG now = GetTickCount64();
    if (mon && mon == lastMon && lastTick != 0 && (now - lastTick) < 1500) {
        return cachedWhite;
    }
    lastTick = now;
    lastMon = mon;
    cachedWhite = 0.0f;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        cachedWhite = QueryWindowsSdrWhiteByDevice(mi.szDevice);
    }
    return cachedWhite;
}

struct StreamlineHudlessState {
    std::mutex mutex;
    VkImage image{};
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width{};
    uint32_t height{};
    uint32_t frameId{};
    int lifecycle{};
    ULONGLONG tickMs{};
    bool fresh{};
};

StreamlineHudlessState& SlHudlessState() {
    static StreamlineHudlessState s;
    return s;
}

bool CompatibleHudlessVkFormat(VkFormat hudFmt, VkFormat swapFmt) {
    if (hudFmt == swapFmt) return true;
    if (hudFmt == VK_FORMAT_R8G8B8A8_UNORM && swapFmt == VK_FORMAT_R8G8B8A8_SRGB) return true;
    if (hudFmt == VK_FORMAT_R8G8B8A8_SRGB  && swapFmt == VK_FORMAT_R8G8B8A8_UNORM) return true;
    if (hudFmt == VK_FORMAT_B8G8R8A8_UNORM && swapFmt == VK_FORMAT_B8G8R8A8_SRGB) return true;
    if (hudFmt == VK_FORMAT_B8G8R8A8_SRGB  && swapFmt == VK_FORMAT_B8G8R8A8_UNORM) return true;
    return false;
}

bool EnsureLeaseHudless(ColorLease& lease, const TwoRadeonNrVkPresentInfo& frame,
                        ID3D12Device* render, DXGI_FORMAT format, CaptureState& state) {
    if (lease.hudless && lease.sharedHudless.Image() != VK_NULL_HANDLE) return true;
    if (!render) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = frame.extent.width;
    desc.Height = frame.extent.height;
    desc.MipLevels = desc.DepthOrArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = render->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res));
    if (FAILED(hr) || !res) {
        state.Report("create shared D3D12 hudless capture resource", hr);
        return false;
    }
    HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        GetProcAddress(loader, "vkGetPhysicalDeviceMemoryProperties"));
    if (!properties) return false;
    InteropDevice access{frame.device, frame.deviceProc, {}};
    properties(frame.physical, &access.memoryProperties);
    SharedImage img;
    auto imported = img.Open(access, res.Get(), frame.format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!imported && frame.format == VK_FORMAT_B8G8R8A8_SRGB) {
        imported = img.Open(access, res.Get(), VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    } else if (!imported && frame.format == VK_FORMAT_R8G8B8A8_SRGB) {
        imported = img.Open(access, res.Get(), VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    }
    if (!imported) {
        state.Report(imported.operation, FAILED(imported.dx) ? imported.dx : imported.vk);
        return false;
    }
    lease.hudless = std::move(res);
    lease.sharedHudless = std::move(img);
    lease.hudlessUsed = false;
    return true;
}

std::unique_ptr<ColorLease> CreateLease(const TwoRadeonNrVkPresentInfo& frame, ID3D12Device* render,
                                        DXGI_FORMAT format, CaptureState& state) {
    const auto createPool = Proc<PFN_vkCreateCommandPool>(frame, "vkCreateCommandPool");
    const auto allocate = Proc<PFN_vkAllocateCommandBuffers>(frame, "vkAllocateCommandBuffers");
    const auto createFence = Proc<PFN_vkCreateFence>(frame, "vkCreateFence");
    auto lease = std::make_unique<ColorLease>();
    lease->device = frame.device;
    lease->destroyPool = Proc<PFN_vkDestroyCommandPool>(frame, "vkDestroyCommandPool");
    lease->destroyFence = Proc<PFN_vkDestroyFence>(frame, "vkDestroyFence");
    if (!createPool || !allocate || !createFence || !lease->destroyPool || !lease->destroyFence) return {};

    VkCommandPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.queueFamilyIndex = frame.queueFamily;
    VkResult vk = createPool(frame.device, &pool, nullptr, &lease->pool);
    VkCommandBufferAllocateInfo command{};
    command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    command.commandPool = lease->pool;
    command.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command.commandBufferCount = 1;
    if (vk == VK_SUCCESS) vk = allocate(frame.device, &command, &lease->command);
    VkFenceCreateInfo fence{};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vk == VK_SUCCESS) vk = createFence(frame.device, &fence, nullptr, &lease->commandDone);
    if (vk != VK_SUCCESS) {
        state.Report("create present command resources", vk);
        return {};
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = frame.extent.width;
    desc.Height = frame.extent.height;
    desc.MipLevels = desc.DepthOrArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    HRESULT hr = render->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&lease->color));
    if (SUCCEEDED(hr)) hr = render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&lease->readyDx));
    if (SUCCEEDED(hr)) hr = render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&lease->retiredDx));
    if (FAILED(hr)) {
        state.Report("create shared D3D12 capture resources", hr);
        return {};
    }

    HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        GetProcAddress(loader, "vkGetPhysicalDeviceMemoryProperties"));
    if (!properties) return {};
    InteropDevice access{frame.device, frame.deviceProc, {}};
    properties(frame.physical, &access.memoryProperties);
    auto imported = lease->sharedImage.Open(access, lease->color.Get(), frame.format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!imported && frame.format == VK_FORMAT_B8G8R8A8_SRGB) {
        imported = lease->sharedImage.Open(access, lease->color.Get(), VK_FORMAT_B8G8R8A8_UNORM,
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    } else if (!imported && frame.format == VK_FORMAT_R8G8B8A8_SRGB) {
        imported = lease->sharedImage.Open(access, lease->color.Get(), VK_FORMAT_R8G8B8A8_UNORM,
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    }
    if (imported) imported = lease->readyVk.Open(access, lease->readyDx.Get());
    if (imported) imported = lease->retiredVk.Open(access, lease->retiredDx.Get());
    if (!imported) {
        state.Report(imported.operation, FAILED(imported.dx) ? imported.dx : imported.vk);
        return {};
    }
    return lease;
}

std::unique_ptr<PresentSemaphore> CreatePresentSemaphore(const TwoRadeonNrVkPresentInfo& frame, CaptureState& state) {
    const auto create = Proc<PFN_vkCreateSemaphore>(frame, "vkCreateSemaphore");
    const auto destroy = Proc<PFN_vkDestroySemaphore>(frame, "vkDestroySemaphore");
    if (!create || !destroy) return {};
    auto semaphore = std::make_unique<PresentSemaphore>();
    semaphore->device = frame.device;
    semaphore->destroy = destroy;
    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    const VkResult result = create(frame.device, &info, nullptr, &semaphore->handle);
    if (result == VK_SUCCESS) return semaphore;
    state.Report("create swapchain image present semaphore", result);
    return {};
}

ColorLease* AcquireColorSlot(SwapchainCapture& swap, const TwoRadeonNrVkPresentInfo& frame, CaptureState& state) {
    const auto status = Proc<PFN_vkGetFenceStatus>(frame, "vkGetFenceStatus");
    if (!status) return nullptr;
    for (auto& slot : swap.colorSlots) {
        if (slot->broken || (slot->readyValue && status(frame.device, slot->commandDone) != VK_SUCCESS)) continue;
        if (!state.chainCheck.Completed(slot->checkValue)) continue;
        const uint64_t retired = slot->retiredDx->GetCompletedValue();
        if (retired != UINT64_MAX && retired >= slot->retiredValue) return slot.get();
    }
    if (swap.colorSlots.size() < swap.colorSlotLimit) {
        auto slot = CreateLease(frame, state.render.Get(), swap.format, state);
        if (slot) {
            swap.colorSlots.push_back(std::move(slot));
            if (swap.colorSlots.size() > swap.images.size()) state.Note("B-Capture allocated extra color slot");
            return swap.colorSlots.back().get();
        }
        swap.colorSlotLimit = swap.colorSlots.size();
        if (swap.colorSlots.empty()) swap.broken = true;
    }
    if ((swap.busyCaptures++ % 300) == 0) state.Note("B-Capture skipped: no reusable color slot");
    return nullptr;
}

SwapchainCapture* FindSwapchain(CaptureState& state, VkSwapchainKHR swapchain) {
    for (auto& item : state.swaps) {
        if (item.swapchain == swapchain) return &item;
    }
    return nullptr;
}

SwapchainCapture* CreateSwapchainCapture(CaptureState& state, const TwoRadeonNrVkPresentInfo& frame) {
    SwapchainCapture entry;
    entry.device = frame.device;
    entry.swapchain = frame.swapchain;
    entry.family = frame.queueFamily;
    entry.format = GetDxgiFormat(frame.format);
    if (entry.format == DXGI_FORMAT_UNKNOWN || !GetColorSpace(frame.colorSpace, entry.colorSpace)) {
        state.Report("unsupported swapchain format or color space", frame.format);
        return nullptr;
    }
    const auto getImages = Proc<PFN_vkGetSwapchainImagesKHR>(frame, "vkGetSwapchainImagesKHR");
    uint32_t count = 0;
    if (!getImages || getImages(frame.device, frame.swapchain, &count, nullptr) != VK_SUCCESS || !count) return nullptr;
    entry.images.resize(count);
    if (getImages(frame.device, frame.swapchain, &count, entry.images.data()) != VK_SUCCESS || !count) return nullptr;
    entry.images.resize(count);
    entry.presentSemaphores.resize(count);
    constexpr size_t extraColorSlots = 2;
    entry.colorSlotLimit = entry.images.size() + extraColorSlots;
    entry.colorSlots.reserve(entry.colorSlotLimit);
    state.swaps.push_back(std::move(entry));
    return &state.swaps.back();
}

enum class VkbStage { Full, ProbeOnly, NoVeh, NoNgx };

VkbStage ReadStageGate() {
    static const VkbStage mode = []() -> VkbStage {
        wchar_t exe[32768]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
        if (!len || len == ARRAYSIZE(exe)) return VkbStage::Full;
        const auto cfg = std::filesystem::path(exe).parent_path() / L"2radeonnr_vkb_stage.txt";
        FILE* f = nullptr;
        if (_wfopen_s(&f, cfg.c_str(), L"r") != 0 || !f) return VkbStage::Full;
        char buf[64]{};
        if (std::fgets(buf, sizeof(buf), f)) {
            for (char& c : buf) {
                if (c == '\r' || c == '\n' || c == ' ' || c == '\t') { c = 0; break; }
            }
        }
        std::fclose(f);
        if (_stricmp(buf, "probe_only") == 0) return VkbStage::ProbeOnly;
        if (_stricmp(buf, "no_veh") == 0) return VkbStage::NoVeh;
        if (_stricmp(buf, "no_ngx") == 0) return VkbStage::NoNgx;
        return VkbStage::Full;
    }();
    return mode;
}

void ApplyStageEnvironment(VkbStage stageMode) {
    if (stageMode == VkbStage::NoVeh) SetEnvironmentVariableW(L"NR_NO_CRASH_WATCH", L"1");
    if (stageMode == VkbStage::NoNgx) SetEnvironmentVariableW(L"TWO_RADEON_NR_VKB_STAGE", L"no_ngx");
}

bool EnsureWorkerDllLoaded(CaptureState& state) {
    if (state.worker.bStart) return true;
    state.Note("loading 2radeonnr_vulkan_worker.dll");
    if (!state.worker.Load()) {
        state.setupError = true;
        state.Report("load Vulkan worker", GetLastError());
        return false;
    }
    state.Note("2radeonnr_vulkan_worker.dll loaded");
    return true;
}

bool EnsureBaseWorkerAndDevices(CaptureState& state, bool initBridge) {
    if (state.setupError) return false;
    const VkbStage stageMode = ReadStageGate();
    ApplyStageEnvironment(stageMode);

    if (!EnsureWorkerDllLoaded(state)) return false;
    if (!state.render && state.instance && state.physical) {
        state.Note("creating interop devices");
        const HRESULT hr = CreateInteropDevices(state.instance, state.physical, state.render.GetAddressOf(),
                                                state.neural.GetAddressOf(), state.log);
        if (FAILED(hr)) {
            state.setupError = true;
            state.Report("verify Vulkan and DXCore adapters", hr);
            return false;
        }
        state.Note("interop devices ready");
    }
    if (stageMode == VkbStage::ProbeOnly) {
        static bool loggedProbeOnly = false;
        if (!loggedProbeOnly) {
            loggedProbeOnly = true;
            state.Note("stage=probe_only active (skipping worker start and capture)");
        }
        return false;
    }
    if (initBridge && state.render && state.physical && state.vkDevice && state.deviceProc) {
        std::lock_guard bridgeLock(state.bridgeMutex);
        if (!state.bridge.IsReady()) {
            state.bridge.Init(state.physical, state.vkDevice, state.deviceProc, state.render.Get(), state.log);
        }
    }
    return state.worker.bStart && state.render && state.neural;
}

void SyncActiveMode(CaptureState& state, uint32_t netW, uint32_t netH) {
    if (!state.worker.selectMode || !state.bStarted) return;
    const uint32_t wantNetW = netW ? netW : state.activeNetW;
    const uint32_t wantNetH = netH ? netH : state.activeNetH;
    if (state.activeModeValid &&
        state.activeNrOn == state.nrEnabled &&
        (!wantNetW || !wantNetH || (state.activeNetW == wantNetW && state.activeNetH == wantNetH))) {
        return;
    }
    const HRESULT hr = state.worker.selectMode(state.nrEnabled ? TRUE : FALSE, wantNetW, wantNetH);
    if (SUCCEEDED(hr)) {
        state.activeModeValid = true;
        state.activeNrOn = state.nrEnabled;
        if (wantNetW && wantNetH) {
            state.activeNetW = wantNetW;
            state.activeNetH = wantNetH;
        }
    }
}

void QueryNetDims(CaptureState& state, uint32_t refW, uint32_t refH, uint32_t& outW, uint32_t& outH) {
    UINT w = 0, h = 0;
    if (state.worker.getNetDims && SUCCEEDED(state.worker.getNetDims(refW, refH, &w, &h)) && w >= 64 && h >= 64) {
        outW = w;
        outH = h;
        return;
    }
    outW = kAuxNetW;
    outH = kAuxNetH;
}

VkSemaphore CaptureColor(CaptureState& state, const TwoRadeonNrVkPresentInfo& frame, bool focused) {
    // Consume before any early return, including skipped frames under memory pressure.
    struct Tag {VkImage image; VkImageLayout layout;VkFormat format; uint32_t width,height;
        int lifecycle; ULONGLONG tickMs; bool fresh;};
    auto tag=[](){
        auto& x=SlHudlessState();std::lock_guard lock(x.mutex);
        Tag t{x.image,x.layout,x.format,x.width,x.height,x.lifecycle,x.tickMs,x.fresh};
        x.fresh=false; return t;
    }();
    state.chainCheck.Poll(state.log);
    auto pick=VkHud::take(frame);
    const auto window = static_cast<HWND>(frame.window);

    const bool allowed = frame.captureAllowed && state.nrEnabled && frame.present &&
        frame.present->swapchainCount == 1 && frame.present->pImageIndices && frame.deviceProc && frame.queue;
    if (!allowed || state.setupError) {
        if(VkHud::st.armed)VkHud::disarm();
        if (state.nrEnabled && state.log) {
            static uint64_t s_blockedLogs = 0;
            if ((s_blockedLogs++ % 300) == 0) {
                char msg[256];
                std::snprintf(msg, sizeof(msg),
                              "[2RadeonNR Vulkan] B-Capture blocked: captureAllowed=%d focused=%d setupErr=%d present=%d swapCount=%u",
                              frame.captureAllowed ? 1 : 0, focused ? 1 : 0, state.setupError ? 1 : 0,
                              frame.present ? 1 : 0, frame.present ? frame.present->swapchainCount : 0u);
                state.log(msg);
            }
        }
        if (state.worker.bVisible) state.worker.bVisible(FALSE);
        if (!state.nrEnabled) {
            SyncActiveMode(state, 0, 0);
        }
        return VK_NULL_HANDLE;
    }
    if (frame.device == state.lostDevice || state.PauseForCommitPressure()) return VK_NULL_HANDLE;

    if (!EnsureBaseWorkerAndDevices(state, /*initBridge=*/false)) {
        return VK_NULL_HANDLE;
    }
    if (state.worker.bSetPresentAllowed) {
        state.worker.bSetPresentAllowed(focused ? TRUE : FALSE);
    } else if (!focused) {
        state.worker.bVisible(FALSE);
        return VK_NULL_HANDLE;
    }

    auto* swap = FindSwapchain(state, frame.swapchain);
    if (!swap) swap = CreateSwapchainCapture(state, frame);
    const uint32_t index = frame.present->pImageIndices[0];
    if (!swap || index >= swap->images.size() || swap->broken || swap->family != frame.queueFamily) {
        state.worker.bVisible(FALSE);
        return VK_NULL_HANDLE;
    }
    const uint32_t refW = state.lastRenderW ? state.lastRenderW : frame.extent.width;
    const uint32_t refH = state.lastRenderH ? state.lastRenderH : frame.extent.height;
    uint32_t wantNetW = 0, wantNetH = 0;
    QueryNetDims(state, refW, refH, wantNetW, wantNetH);

    if (state.bStarted && state.boundBSwapchain != frame.swapchain) {
        const HRESULT stopped = state.worker.bStop();
        if (FAILED(stopped)) {
            state.Report("drain old Vulkan B swapchain", stopped);
            state.worker.bVisible(FALSE);
            return VK_NULL_HANDLE;
        }
        state.bStarted = false;
    }
    if (!state.bStarted) {
        if (swap->colorSlots.empty() && !AcquireColorSlot(*swap, frame, state)) return VK_NULL_HANDLE;
        const HRESULT hr = state.worker.bStart(state.render.Get(), state.neural.Get(),
                                               swap->colorSlots.front()->color.Get(), window, swap->colorSpace);
        if (SUCCEEDED(hr)) {
            state.workerDevice = frame.device;
            state.bStarted = true;
            state.boundBSwapchain = frame.swapchain;
            state.lastBHadMv = state.lastBHadDepth = false;
            state.lastBConsumedAuxFrame = -1;
            state.activeModeValid = false;
        } else {
            if (hr == DXGI_ERROR_UNSUPPORTED) {
                swap->broken = true;
            }
            static uint64_t s_bStartFailLogs = 0;
            if ((s_bStartFailLogs++ % 120) == 0) {
                state.Report("start or rebind Vulkan B worker", hr);
            }
            state.worker.bVisible(FALSE);
            return VK_NULL_HANDLE;
        }
    }

    SyncActiveMode(state, wantNetW, wantNetH);
    state.worker.bVisible(TRUE);
    state.worker.bPoll();
    auto* lease = AcquireColorSlot(*swap, frame, state);
    if (!lease) return VK_NULL_HANDLE;
    auto& present = swap->presentSemaphores[index];
    if (!present) {
        present = CreatePresentSemaphore(frame, state);
        if (!present) {
            swap->broken = true;
            state.worker.bVisible(FALSE);
            return VK_NULL_HANDLE;
        }
    }
    auto& slot = *lease;
    const auto resetPool = Proc<PFN_vkResetCommandPool>(frame, "vkResetCommandPool");
    const auto resetFences = Proc<PFN_vkResetFences>(frame, "vkResetFences");
    const auto begin = Proc<PFN_vkBeginCommandBuffer>(frame, "vkBeginCommandBuffer");
    const auto end = Proc<PFN_vkEndCommandBuffer>(frame, "vkEndCommandBuffer");
    const auto submit = Proc<PFN_vkQueueSubmit>(frame, "vkQueueSubmit");
    const PresentCopyCommands commands{Proc<PFN_vkCmdPipelineBarrier>(frame, "vkCmdPipelineBarrier"),
                                       Proc<PFN_vkCmdCopyImage>(frame, "vkCmdCopyImage")};
    if (!resetPool || !resetFences || !begin || !end || !submit || !commands.barrier || !commands.copyImage) {
        return VK_NULL_HANDLE;
    }

    const int hudMode = state.worker.getHudProtectMode ? state.worker.getHudProtectMode() : 0;
    const bool validTag=tag.fresh && tag.image &&
        tag.lifecycle==1 && tag.layout!=VK_IMAGE_LAYOUT_UNDEFINED && tag.tickMs &&
        GetTickCount64()-tag.tickMs<=200 && tag.width==frame.extent.width && tag.height==frame.extent.height &&
        CompatibleHudlessVkFormat(tag.format,frame.format);
    const auto route=VkHud::choose(hudMode,validTag);
    const bool native=route==VkHud::Source::native;
    const bool seek=route==VkHud::Source::search;
    const bool armed=seek && VkHud::arm(frame,swap->images);
    if(armed && VkHud::st.chainActive) VkHud::ensureChainPool(frame);
    if(!seek && VkHud::st.armed)VkHud::disarm();
    const bool directCaptured = !native && armed && pick.image != VK_NULL_HANDLE && !pick.chain;
    const bool chainTrusted = !native && armed && pick.image != VK_NULL_HANDLE && pick.chain && pick.chainTrusted;
    const bool chainProbing = !native && armed && pick.image != VK_NULL_HANDLE && pick.chain && !pick.chainTrusted;
    static unsigned long long s_chainVerifyTick = 0;
    const bool wantChainCheck = !native && armed && pick.image != VK_NULL_HANDLE && pick.chain &&
        (chainProbing || ((++s_chainVerifyTick % 30) == 0)) && !state.chainCheck.Busy();
    VkImage slHudImg=native ? tag.image : (armed?pick.image:VK_NULL_HANDLE);
    VkImageLayout slHudLayout=native ? tag.layout : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bool copyHudless = false;
    if (slHudImg != VK_NULL_HANDLE &&
        (native || directCaptured || chainTrusted || wantChainCheck) &&
        EnsureLeaseHudless(slot, frame, state.render.Get(), swap->format, state)) {
        copyHudless = true;
    }
    const bool sendHudlessToWorker = copyHudless && (native || directCaptured || chainTrusted);
    const int activeHudSrc = hudMode == 0 ? 0 : (sendHudlessToWorker ? (native ? 1 : (chainTrusted ? 3 : 2)) : 4);
    if (state.worker.setHudProtectSource) {
        state.worker.setHudProtectSource(activeHudSrc);
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult vk = resetPool(frame.device, slot.pool, 0);
    if (vk == VK_SUCCESS) vk = begin(slot.command, &beginInfo);
    if (vk == VK_SUCCESS) {
        RecordPresentCopy(commands, slot.command,
                          {swap->images[index], slot.sharedImage.Image(), frame.extent, frame.queueFamily,
                           slot.readyValue != 0, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR});
        if (copyHudless) {
            RecordPresentCopy(commands, slot.command,
                              {slHudImg, slot.sharedHudless.Image(), frame.extent, frame.queueFamily,
                               slot.hudlessUsed, slHudLayout});
        }
        vk = end(slot.command);
    }
    if (vk == VK_SUCCESS) vk = resetFences(frame.device, 1, &slot.commandDone);
    if (vk == VK_SUCCESS) {
        const PresentCopySync sync{present->handle, slot.readyVk.Semaphore(), slot.retiredVk.Semaphore(),
                                   slot.readyValue + 1, slot.retiredValue, slot.commandDone};
        TraceVulkanFault(VulkanFaultEvent::PresentCopyImages,
                         {TraceId(frame.queue), TraceId(slot.command), TraceId(swap->images[index]),
                          TraceId(slot.sharedImage.Image()), TraceId(frame.swapchain),
                          static_cast<uint64_t>(state.frameNumber) + 1, frame.extent.width, frame.extent.height});
        vk = SubmitPresentCopy(submit, frame.queue, slot.command, *frame.present, sync);
    }
    if (vk != VK_SUCCESS) {
        slot.broken = true;
        state.Report("submit Vulkan swapchain copy", vk);
        return VK_NULL_HANDLE;
    }

    ++slot.readyValue;
    if (copyHudless) {
        slot.hudlessUsed = true;
        static bool s_loggedVkSlCapture = false;
        if (native && !s_loggedVkSlCapture) {
            s_loggedVkSlCapture = true;
            state.Note("B-Capture: Vulkan Native Streamline HUDLess capture active");
        }
    }
    if (state.log && hudMode) {
        static unsigned long long total{}, tagged{}, captured{}, chained{}, missed{}, copies{};
        static int last=-1;
        ++total;
        copies+=pick.copies+pick.chainCopies;
        const int source=activeHudSrc;
        if(source==1)++tagged;else if(source==2)++captured;else if(source==3)++chained;else ++missed;
        if(total%300==0 || (source!=last && (total<30 || (source==2 && captured==1) || (source==3 && chained==1) || total%30==0)) || (armed && source==4 && missed<=3)) {
            char msg[440];
            std::snprintf(msg,sizeof(msg),"VK-HUD mode=%d armed=%d src=%d frames=%llu native=%llu captured=%llu chain=%llu fallback=%llu copies=%llu splits=%u cands=%u passes=%u draws=%u submits=%u reason=%.90s",
                hudMode,int(armed),source,total,tagged,captured,chained,missed,copies,pick.splits,pick.candidates,pick.passes,pick.draws,pick.submits,
                sendHudlessToWorker?"ok":!armed?"inactive or unsupported":pick.why.empty()?"warmup or no hooks":pick.why.c_str());
            state.log(msg);
        }
        last=source;
    }
    TwoRadeonNrVulkanBInput input{};
    input.color = slot.color.Get();
    input.hudless = sendHudlessToWorker ? slot.hudless.Get() : nullptr;
    input.ready = slot.readyDx.Get();
    input.readyValue = slot.readyValue;
    input.retired = slot.retiredDx.Get();
    input.retiredValue = slot.retiredValue + 1;
    input.frame = ++state.frameNumber;

    AuxPackSlot* matchedAux = nullptr;
    {
        std::lock_guard bridgeLock(state.bridgeMutex);
        AuxPackSlot* aux = state.bridge.FindSubmittedBSlot(
            state.lastBConsumedAuxFrame, state.ffxFrameNumber, state.activeNetW, state.activeNetH);
        if (aux) {
            input.mv = aux->hasMv ? aux->mv1080.Get() : nullptr;
            input.depth = aux->hasDepth ? aux->depth1080.Get() : nullptr;
            input.auxReady = aux->readyDx.Get();
            input.auxReadyValue = aux->readyValue;
            input.auxRetired = aux->retiredDx.Get();
            input.auxRetiredValue = aux->retiredValue + 1;
            input.jitterX = aux->jitterX;
            input.jitterY = aux->jitterY;
            input.mvScaleX = aux->mvScaleX;
            input.mvScaleY = aux->mvScaleY;
            input.flags = aux->flags;
            matchedAux = aux;
        }
    }

    const bool hasMv = input.mv != nullptr, hasDepth = input.depth != nullptr;
    static int s_bGuideMissRun = 0;
    if (hasMv && hasDepth) {
        if (!state.lastBHadMv && s_bGuideMissRun >= 3) input.flags |= TWO_RADEON_NR_VK_FLAG_RESET_HISTORY;
        s_bGuideMissRun = 0;
    } else {
        ++s_bGuideMissRun;
        if (s_bGuideMissRun == 3 && (state.lastBHadMv || state.lastBHadDepth)) {
            input.flags |= TWO_RADEON_NR_VK_FLAG_RESET_HISTORY;
        }
    }
    if (swap->colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
        input.flags |= TWO_RADEON_NR_VK_FLAG_HDR | TWO_RADEON_NR_VK_FLAG_PQ;
    } else if (swap->colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
        input.flags |= TWO_RADEON_NR_VK_FLAG_HDR;
    }
    input.size = sizeof(input);
    input.colorSpace = static_cast<int32_t>(swap->colorSpace);
    input.windowsWhiteNits = QueryWindowSdrWhiteNits(window, swap->colorSpace);
    const HRESULT hr = state.worker.bSubmit(&input);
    if (GuideTraceEnabled()) {
        TraceLoggingWrite(guideTrace, "GuideSelection", TraceLoggingKeyword(1),
            TraceLoggingInt32(input.frame, "present_frame"),
            TraceLoggingInt32(matchedAux ? matchedAux->frame : -1, "selected_aux_frame"),
            TraceLoggingInt32(state.lastBConsumedAuxFrame, "previous_aux_frame"),
            TraceLoggingInt32(state.ffxFrameNumber, "latest_aux_frame"),
            TraceLoggingBool(hasMv, "has_motion"), TraceLoggingBool(hasDepth, "has_depth"),
            TraceLoggingFloat32(input.mvScaleX, "motion_scale_x"),
            TraceLoggingFloat32(input.mvScaleY, "motion_scale_y"),
            TraceLoggingBool(matchedAux && matchedAux->fromRr, "from_ray_reconstruction"),
            TraceLoggingBool(focused, "focused"), TraceLoggingHexUInt32(hr, "worker_result"));
    }
    if (hr == S_OK) {
        slot.retiredValue = input.retiredValue;
        if (copyHudless && wantChainCheck) {
            state.chainCheck.Submit(state.render.Get(), slot.color.Get(), slot.hudless.Get(),
                                    frame.extent.width, frame.extent.height,
                                    slot.retiredDx.Get(), slot.retiredValue, pick.chainKey, slot.checkValue);
        }
        static uint64_t unfocusedCaptures = 0;
        if (!focused && (unfocusedCaptures++ % 300) == 0) state.Note("B-Capture queued color while unfocused");
        state.lastBHadMv = hasMv;
        state.lastBHadDepth = hasDepth;
        if (matchedAux) {
            std::lock_guard bridgeLock(state.bridgeMutex);
            matchedAux->retiredValue = input.auxRetiredValue;
            if (matchedAux->frame > state.lastBConsumedAuxFrame) {
                state.lastBConsumedAuxFrame = matchedAux->frame;
            }
        }
    } else if (FAILED(hr)) {
        slot.broken = true;
        state.Report("send captured frame to R28", hr);
        state.worker.bVisible(FALSE);
    }
    return present->handle;
}

VkSemaphore Capture(const TwoRadeonNrVkPresentInfo* info) {
    if (!info || info->size < offsetof(TwoRadeonNrVkPresentInfo, menuAllowed)) return VK_NULL_HANDLE;
    const auto& frame = *info;
    auto& state = State();
    std::lock_guard lock(state.mutex);

    if (frame.instance) state.instance = frame.instance;
    if (frame.physical) state.physical = frame.physical;
    if (frame.device) state.vkDevice = frame.device;
    if (frame.deviceProc) state.deviceProc = frame.deviceProc;
    if (frame.swapchain && frame.present && frame.present->swapchainCount == 1 &&
        frame.extent.width >= 64 && frame.extent.height >= 64) {
        state.lastPresentSwapchain = frame.swapchain;
    }

    const auto window = static_cast<HWND>(frame.window);
    const HWND top = window ? GetAncestor(window, GA_ROOT) : nullptr;
    const bool focused = top && GetForegroundWindow() == top && !IsIconic(top);
    if (!state.setupError && state.startupWantsWorker && !state.worker.bStart) {
        EnsureWorkerDllLoaded(state);
    }
    BOOL captureBusy = FALSE;
    if (state.worker.getHotkeys) {
        state.worker.getHotkeys(&state.hotkeyMenu, &state.hotkeyNr, &captureBusy);
    }
    if (state.worker.getHudHotkeys) {
        state.worker.getHudHotkeys(&state.hotkeyHud, &state.hotkeyHudDetail);
    }
    if (state.worker.getXefgHotkey) {
        state.worker.getXefgHotkey(&state.hotkeyXefg);
    }
    const int nrVk = state.hotkeyNr;
    const int menuVk = state.hotkeyMenu;
    const int hudVk = state.hotkeyHud;
    const int hudDetVk = state.hotkeyHudDetail;
    const int xefgVk = state.hotkeyXefg;
    const bool nrDown = (nrVk > 0) && ((GetAsyncKeyState(nrVk) & 0x8000) != 0);
    if (captureBusy || nrVk != state.prevNrVk) {
        state.pageDownPressed = nrDown;
    } else if (focused && nrDown && !state.pageDownPressed) {
        state.nrEnabled = !state.nrEnabled;
        if (state.log) {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "[2RadeonNR Vulkan] %s: NR %s",
                          TwoRadeonNrKeyName(nrVk).c_str(), state.nrEnabled ? "on" : "off");
            state.log(msg);
        }
    }
    state.pageDownPressed = nrDown;
    state.prevNrVk = nrVk;

    const bool menuAllowed = frame.size >= offsetof(TwoRadeonNrVkPresentInfo, menuAllowed) + sizeof(frame.menuAllowed) &&
                             frame.menuAllowed && focused;
    if (menuAllowed && !state.setupError && !state.worker.menuInput &&
        ((menuVk > 0 && (GetAsyncKeyState(menuVk) & 0x8000) != 0) ||
         (hudVk > 0 && (GetAsyncKeyState(hudVk) & 0x8000) != 0) ||
         (hudDetVk > 0 && (GetAsyncKeyState(hudDetVk) & 0x8000) != 0) ||
         (xefgVk > 0 && (GetAsyncKeyState(xefgVk) & 0x8000) != 0))) {
        EnsureWorkerDllLoaded(state);
    }
    if (state.worker.menuInput && state.worker.menuPresent && state.worker.menuRelease) {
        int nrOn = state.nrEnabled;
        state.worker.menuInput(top, menuAllowed, &nrOn);
        state.nrEnabled = nrOn != 0;
    }

    VkSemaphore relay = CaptureColor(state, frame, focused);
    // Capture the clean game frame first. The native menu owns the final wait only if it submits.
    if (menuAllowed && state.worker.menuPresent && state.worker.menuRelease) {
        if (auto* ready = state.worker.menuPresent(&frame, relay)) return static_cast<VkSemaphore>(ready);
    }
    return relay;
}

void ReleaseMenu(VkDevice device, VkSwapchainKHR swapchain) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (state.worker.menuRelease) state.worker.menuRelease(device, swapchain);
}

void OnPresentResult(VkSwapchainKHR swapchain, VkResult result) {
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        decltype(&TwoRadeonNrVulkanOnPostPresent) onPostPresent = nullptr;
        {
            auto& state = State();
            std::lock_guard lock(state.mutex);
            if (!state.lastPresentSwapchain || swapchain == state.lastPresentSwapchain) {
                onPostPresent = state.worker.onPostPresent;
            }
        }
        if (onPostPresent) onPostPresent();
        return;
    }
    TraceVulkanFault(VulkanFaultEvent::PresentError,
                     {TraceId(swapchain), static_cast<uint64_t>(static_cast<int64_t>(result))});
    auto& state = State();
    std::lock_guard lock(state.mutex);
    auto* swap = FindSwapchain(state, swapchain);
    if (result == VK_ERROR_DEVICE_LOST && state.vkDevice && state.lostDevice != state.vkDevice) {
        state.lostDevice = state.vkDevice;
        const LUID render = state.render ? state.render->GetAdapterLuid() : LUID{};
        const LUID neural = state.neural ? state.neural->GetAdapterLuid() : LUID{};
        char message[192];
        std::snprintf(message, sizeof(message),
                      "native Vulkan present: VK_ERROR_DEVICE_LOST tick=%llu capture_frame=%d "
                      "render=%08lx:%08lx worker=%08lx:%08lx",
                      GetTickCount64(), state.frameNumber,
                      (unsigned long)render.HighPart, (unsigned long)render.LowPart,
                      (unsigned long)neural.HighPart, (unsigned long)neural.LowPart);
        state.Note(message);
    }
    if (swap) swap->broken = true;
    if (state.worker.bVisible) state.worker.bVisible(FALSE);
}

void Release(VkDevice device, VkSwapchainKHR swapchain) {
    TraceVulkanFault(VulkanFaultEvent::SwapchainRelease, {TraceId(device), TraceId(swapchain)});
    auto& state = State();
    std::lock_guard lock(state.mutex);
    std::lock_guard bridgeLock(state.bridgeMutex);
    const bool workerDevice = device == state.workerDevice || device == state.vkDevice;
    if (workerDevice && (!swapchain || swapchain == state.boundBSwapchain)) {
        if (state.worker.bVisible) state.worker.bVisible(FALSE);
        const HRESULT stopped = !swapchain
            ? (state.worker.shutdownAll ? state.worker.shutdownAll() : S_FALSE)
            : (state.bStarted && state.worker.bStop ? state.worker.bStop() : S_FALSE);
        if (FAILED(stopped)) {
            state.setupError = true;
            state.Report("drain Vulkan NR worker", stopped);
        }
        state.bStarted = false;
        state.boundBSwapchain = VK_NULL_HANDLE;
        state.activeModeValid = false;
    }
    if (!swapchain || swapchain == state.lastPresentSwapchain) {
        state.lastPresentSwapchain = VK_NULL_HANDLE;
    }
    const auto leaseOnDevice = [&](const SwapchainCapture& entry) {
        return entry.device == device && (!swapchain || entry.swapchain == swapchain);
    };
    if ((!swapchain && workerDevice) || std::any_of(state.swaps.begin(), state.swaps.end(), leaseOnDevice)) {
        const auto idle = state.deviceProc
            ? reinterpret_cast<PFN_vkDeviceWaitIdle>(state.deviceProc(device, "vkDeviceWaitIdle")) : nullptr;
        if (idle) {
            const VkResult result = idle(device);
            if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST)
                state.Report("retire Vulkan present and submit leases", result);
        }
    }
    if (!swapchain && workerDevice) {
        state.bridge.Shutdown(device);
        state.chainCheck.Shutdown();
        for (const auto& [context, flags] : state.ffxCreateFlags)
            if (state.worker.forgetExtent) state.worker.forgetExtent(context);
        state.ffxCreateFlags.clear();
        state.activeNetW = state.activeNetH = 0;
        state.lastRenderW = state.lastRenderH = 0;
        state.workerDevice = state.vkDevice = VK_NULL_HANDLE;
        state.deviceProc = nullptr;
    }
    if (!swapchain && state.lostDevice == device) state.lostDevice = VK_NULL_HANDLE;
    VkHud::release(device,swapchain);
    std::erase_if(state.swaps, leaseOnDevice);
}

bool PrepareSubmit(VkDevice device, VkQueue queue, uint32_t cmdCount, const VkCommandBuffer* cmds,
                   VkSemaphore* outSignalSem, uint64_t* outSignalValue, void** outToken) {
    if (!device || !cmds || !cmdCount || !outSignalSem || !outSignalValue || !outToken) return false;
    const bool tracing = VulkanFaultTraceEnabled();
    if (tracing) {
        for (uint32_t i = 0; i < cmdCount; ++i) {
            TraceVulkanFault(VulkanFaultEvent::HostSubmitCommand,
                             {TraceId(device), TraceId(queue), TraceId(cmds[i]), i, cmdCount});
        }
    }
    auto& state = State();
    std::lock_guard bridgeLock(state.bridgeMutex);
    if (device != state.bridge.Device() || !state.bridge.IsReady()) return false;
    std::unique_ptr<VulkanComputeBridge::Batch> batch(new(std::nothrow) VulkanComputeBridge::Batch{});
    if (!batch || !state.bridge.PrepareSubmit(queue, cmdCount, cmds, outSignalSem, outSignalValue, *batch)) return false;
    if (tracing) {
        uint64_t slots = 0;
        for (int i = 0; i < kAuxRingCount; ++i)
            if (batch->capture[i]) slots |= uint64_t{1} << i;
        TraceVulkanFault(VulkanFaultEvent::AuxSubmitBegin,
                         {TraceId(batch.get()), TraceId(device), TraceId(queue),
                          TraceId(*outSignalSem), *outSignalValue, slots});
    }
    *outToken = batch.release();
    return true;
}

void DeliverCapture(int slotIdx) {
    auto& state = State();
    std::lock_guard bridgeLock(state.bridgeMutex);
    if (auto* slot = state.bridge.IsReady() ? state.bridge.Slot(slotIdx) : nullptr) {
        slot->captureSubmitting = false;
    }
}

void FinishSubmit(void* token, VkResult result) {
    std::unique_ptr<VulkanComputeBridge::Batch> batch(static_cast<VulkanComputeBridge::Batch*>(token));
    if (!batch) return;
    TraceVulkanFault(VulkanFaultEvent::AuxSubmitEnd,
                     {TraceId(token), static_cast<uint64_t>(static_cast<int64_t>(result))});
    auto& state = State();
    std::array<int, kAuxRingCount> order{};
    int count = 0;
    {
        std::lock_guard lock(state.bridgeMutex);
        state.bridge.FinishSubmit(*batch, result);
        if (GuideTraceEnabled()) {
            for (int i = 0; i < kAuxRingCount; ++i) {
                if (!batch->capture[i]) continue;
                const auto* captured = state.bridge.Slot(i);
                TraceLoggingWrite(guideTrace, "GuideSubmit", TraceLoggingKeyword(1),
                    TraceLoggingInt32(captured->frame, "aux_frame"),
                    TraceLoggingBool(captured->submitted, "available_for_present"),
                    TraceLoggingHexUInt32(result, "submit_result"));
            }
        }
        for (int i = 0; i < kAuxRingCount; ++i)
            if (batch->capture[i] && result == VK_SUCCESS) {
                state.bridge.Slot(i)->captureSubmitting = true;
                order[count++] = i;
            }
    }
    for (int n = 0; n < count; ++n) DeliverCapture(order[n]);
}

int RecordRrGuides(const TwoRadeonNrVkRrGuides* rr) {
    if (!rr || rr->size < sizeof(*rr) || !rr->command || !rr->instance || !rr->physical || !rr->device ||
        !rr->deviceProc || !rr->feature || !rr->renderSize.width || !rr->renderSize.height ||
        !rr->outputSize.width || !rr->outputSize.height || !rr->colorSize.width || !rr->colorSize.height) return -1;
    const auto hasView = [](const TwoRadeonNrVkRrImage& image) {
        return image.view && image.origin.x >= 0 && image.origin.y >= 0 &&
            uint32_t(image.origin.x) < image.size.width && uint32_t(image.origin.y) < image.size.height;
    };
    if (!hasView(rr->motion) || !hasView(rr->depth)) return -1;

    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (!state.nrEnabled) {
        SyncActiveMode(state, 0, 0);
        return -1;
    }
    if (rr->device == state.lostDevice ||
        (state.vkDevice && state.vkDevice != rr->device) || state.PauseForCommitPressure()) return -1;
    state.instance = rr->instance;
    state.physical = rr->physical;
    state.vkDevice = rr->device;
    state.deviceProc = rr->deviceProc;
    if (!EnsureBaseWorkerAndDevices(state, /*initBridge=*/true)) return -1;

    void* context = reinterpret_cast<void*>(rr->feature);
    const std::array<uint32_t, 6> shape{rr->outputSize.width, rr->outputSize.height,
        rr->colorSize.width, rr->colorSize.height, rr->motion.size.width, rr->motion.size.height};
    const bool changed = state.lastFfxContext != context || state.ffxShape != shape;
    TwoRadeonNrVulkanExtent extent{};
    if (!state.worker.applyExtent || FAILED(state.worker.applyExtent(context, rr->renderSize.width, rr->renderSize.height,
            rr->colorSize.width, rr->colorSize.height, changed, &extent)) || extent.allocationPending) return -1;
    state.lastFfxContext = context;
    state.ffxShape = shape;
    state.lastRenderW = extent.renderW;
    state.lastRenderH = extent.renderH;
    uint32_t netW{}, netH{};
    QueryNetDims(state, extent.renderW, extent.renderH, netW, netH);
    SyncActiveMode(state, netW, netH);

    constexpr uint32_t ngxHdr = 1u << 0, ngxMvLowRes = 1u << 1, ngxDepthInverted = 1u << 3, ngxAutoExposure = 1u << 6;
    uint32_t createFlags = 0;
    if (rr->ngxFlags & ngxHdr) createFlags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (!(rr->ngxFlags & ngxMvLowRes)) createFlags |= FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
    if (rr->ngxFlags & ngxDepthInverted) createFlags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (rr->ngxFlags & ngxAutoExposure) createFlags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;

    ffxDispatchDescUpscale pack{};
    pack.commandList = rr->command;
    pack.renderSize = {rr->renderSize.width, rr->renderSize.height};
    pack.upscaleSize = {rr->outputSize.width, rr->outputSize.height};
    pack.motionVectors.description.width = rr->motion.size.width;
    pack.motionVectors.description.height = rr->motion.size.height;
    pack.depth.description.width = rr->depth.size.width;
    pack.depth.description.height = rr->depth.size.height;
    pack.color.description.width = rr->colorSize.width;
    pack.color.description.height = rr->colorSize.height;
    pack.jitterOffset = {rr->jitterX, rr->jitterY};
    pack.motionVectorScale = {rr->motionScaleX, rr->motionScaleY};
    pack.reset = rr->reset || changed;

    std::lock_guard bridgeLock(state.bridgeMutex);
    const int slot = state.bridge.RecordDispatchPack(pack, createFlags, ++state.ffxFrameNumber, netW, netH, rr);
    if (slot >= 0 && changed) state.Note("B-Aux guide source: OptiScaler Vulkan common input");
    return slot;
}

void FinishRrGuides(VkCommandBuffer command, int capture, bool success) {
    auto& state = State();
    std::lock_guard lock(state.bridgeMutex);
    state.bridge.FinishRrGuides(command, capture, success);
}

void DiscardRrGuides(VkCommandBuffer command) {
    auto& state = State();
    std::lock_guard lock(state.bridgeMutex);
    state.bridge.DiscardRrGuides(command);
}

float FrameLimit(VkSwapchainKHR swapchain) {
    decltype(&TwoRadeonNrVulkanFrameLimit) frameLimit = nullptr;
    {
        auto& state = State();
        std::lock_guard lock(state.mutex);
        if (swapchain && swapchain == state.lastPresentSwapchain)
            frameLimit = state.worker.frameLimit;
    }
    return frameLimit ? frameLimit() : 0.0f;
}

const TwoRadeonNrVkPresentCallbacks callbacks{
    sizeof(TwoRadeonNrVkPresentCallbacks),
    Capture,
    OnPresentResult,
    Release,
    PrepareSubmit,
    FinishSubmit,
    ReleaseMenu,
    RecordRrGuides,
    FinishRrGuides,
    DiscardRrGuides,
    FrameLimit,
};
} // namespace

const TwoRadeonNrVkPresentCallbacks* PresentCallbacks(LogLine log) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    state.log = log;
    return &callbacks;
}

void OnFfxCreate(void* ctx, VkPhysicalDevice physical, VkDevice device, PFN_vkGetDeviceProcAddr deviceProc,
                 uint32_t createFlags, LogLine log) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (log && !state.log) state.log = log;
    if (physical) state.physical = physical;
    if (device) state.vkDevice = device;
    if (deviceProc) state.deviceProc = deviceProc;
    if (ctx) state.ffxCreateFlags[ctx] = createFlags;
}

void OnFfxDestroy(void* ctx) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (ctx) {
        state.ffxCreateFlags.erase(ctx);
        if (state.worker.forgetExtent) state.worker.forgetExtent(ctx);
        if (state.lastFfxContext == ctx) state.lastFfxContext = nullptr;
    }
}

DispatchAction BeforeFfxDispatch(void* ctx, ffxDispatchDescUpscale& desc, DispatchRestoreState& outRestore) {
    outRestore = {};

    auto& state = State();
    std::lock_guard lock(state.mutex);
    ++state.ffxDispatches;
    if (desc.header.pNext || !desc.commandList || !desc.renderSize.width || !desc.renderSize.height) {
        return DispatchAction::Native;
    }
    if (!state.nrEnabled) {
        SyncActiveMode(state, 0, 0);
        return DispatchAction::Native;
    }
    if (!state.instance || !state.physical || !state.vkDevice || !state.deviceProc) {
        return DispatchAction::Native;
    }
    if (state.vkDevice == state.lostDevice || state.PauseForCommitPressure()) return DispatchAction::Native;

    const std::array<uint32_t, 6> outputShape{
        desc.upscaleSize.width, desc.upscaleSize.height, desc.output.description.width,
        desc.output.description.height, desc.color.description.format, desc.output.description.format};
    const bool settingsChanged = state.lastFfxContext != ctx || state.ffxShape != outputShape;

    const auto flagIt = state.ffxCreateFlags.find(ctx);
    const uint32_t createFlags = (flagIt != state.ffxCreateFlags.end()) ? flagIt->second : 0u;

    if (!EnsureBaseWorkerAndDevices(state, /*initBridge=*/true)) {
        return DispatchAction::Native;
    }
    TwoRadeonNrVulkanExtent extent{};
    if (!state.worker.applyExtent || FAILED(state.worker.applyExtent(ctx, desc.renderSize.width, desc.renderSize.height,
            desc.color.description.width, desc.color.description.height, settingsChanged, &extent)) ||
        extent.allocationPending) {
        return DispatchAction::Native;
    }
    if (settingsChanged || extent.renderChanged || desc.reset) {
        state.ffxShape = outputShape;
        state.lastFfxContext = ctx;
    }
    state.lastRenderW = extent.renderW;
    state.lastRenderH = extent.renderH;
    uint32_t wantNetW = 0, wantNetH = 0;
    QueryNetDims(state, extent.renderW, extent.renderH, wantNetW, wantNetH);

    SyncActiveMode(state, wantNetW, wantNetH);
    std::lock_guard bridgeLock(state.bridgeMutex);
    if (state.bridge.IsReady()) {
        outRestore.captureSlot = state.bridge.RecordDispatchPack(
            desc, createFlags, ++state.ffxFrameNumber, wantNetW, wantNetH);
        if (GuideTraceEnabled()) {
            const auto* captured = state.bridge.Slot(outRestore.captureSlot);
            TraceLoggingWrite(guideTrace, "GuideRecord", TraceLoggingKeyword(1),
                TraceLoggingInt32(state.ffxFrameNumber, "aux_frame"),
                TraceLoggingInt32(outRestore.captureSlot, "capture_slot"),
                TraceLoggingBool(desc.motionVectors.resource != nullptr, "source_has_motion"),
                TraceLoggingBool(desc.depth.resource != nullptr, "source_has_depth"),
                TraceLoggingBool(captured && captured->hasMv, "recorded_motion"),
                TraceLoggingBool(captured && captured->hasDepth, "recorded_depth"));
        }
    }
    return DispatchAction::Native;
}

void AfterFfxDispatch(void*, ffxDispatchDescUpscale&, const DispatchRestoreState&, uint32_t) {
}

void DrawPluginTabHost(const void* optiApi, void* optiPlugin) {
    auto& state = State();
    decltype(&TwoRadeonNrVulkanDrawPluginTab) drawFn = nullptr;
    char statusLine[256]{};
    int nrOn = 1, restartReq = 0;
    {
        std::lock_guard lock(state.mutex);
        EnsureWorkerDllLoaded(state);
        drawFn = state.worker.drawPluginTab;
        nrOn = state.nrEnabled ? 1 : 0;
        const uint64_t presented = state.worker.bPresented ? state.worker.bPresented() : 0;
        std::snprintf(statusLine, sizeof(statusLine),
                      "Backend: Vulkan | NR: %s | Overlay=%s | FFX=%llu Present=%llu",
                      state.nrEnabled ? "ON" : "OFF",
                      state.bStarted ? "READY" : "IDLE",
                      static_cast<unsigned long long>(state.ffxDispatches),
                      static_cast<unsigned long long>(presented));
    }
    if (!drawFn) return;

    const int prevNrOn = nrOn;
    drawFn(optiApi, optiPlugin, statusLine, &nrOn, &restartReq);

    std::lock_guard lock(state.mutex);
    (void)restartReq;
    if (nrOn != prevNrOn) state.nrEnabled = (nrOn != 0);
    if (!state.nrEnabled && state.worker.bVisible) {
        state.worker.bVisible(FALSE);
    }
}

void GetRuntimeStatus(bool& outNrEnabled, bool& outBReady,
                      uint64_t& outPresented, uint64_t& outFfxDispatches) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    outNrEnabled = state.nrEnabled;
    outBReady = state.bStarted;
    outPresented = state.worker.bPresented ? state.worker.bPresented() : 0;
    outFfxDispatches = state.ffxDispatches;
}

void OnStreamlineHudless(void* resource, uint32_t layout, uint32_t width, uint32_t height,
                         uint32_t format, uint32_t frameId, int lifecycle) {
    auto& slh = SlHudlessState();
    std::lock_guard lock(slh.mutex);
    // Deferred Present-time vkCmdCopyImage requires eValidUntilPresent (lifecycle == 1) and a valid layout.
    // Empty-tag invalidation (resource == nullptr / lifecycle < 0) or unsupported lifecycle immediately clears state.
    if (!resource || !width || !height || lifecycle != 1 ||
        static_cast<VkImageLayout>(layout) == VK_IMAGE_LAYOUT_UNDEFINED) {
        slh.image = VK_NULL_HANDLE;
        slh.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        slh.format = VK_FORMAT_UNDEFINED;
        slh.width = 0;
        slh.height = 0;
        slh.frameId = frameId;
        slh.lifecycle = lifecycle;
        slh.fresh = false;
        slh.tickMs = 0;
        return;
    }
    slh.image = reinterpret_cast<VkImage>(resource);
    slh.layout = static_cast<VkImageLayout>(layout);
    slh.format = static_cast<VkFormat>(format);
    slh.width = width;
    slh.height = height;
    slh.frameId = frameId;
    slh.lifecycle = lifecycle;
    slh.tickMs = GetTickCount64();
    slh.fresh = true;
}

} // namespace TwoRadeonNrVk
