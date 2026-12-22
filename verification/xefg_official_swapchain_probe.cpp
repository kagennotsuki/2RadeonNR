// Standalone real-GPU probe for official Intel libxess_fg.dll xefgSwapChain API:
// 1. Runs on secondary AMD GPU (RX 9070 XT) with Lossless-Scaling-style independent HWND (WS_EX_LAYERED|WS_EX_TRANSPARENT)
// 2. Tests official xefgSwapChain 2x / 3x / 4x AND tests unlocking 5x / 6x via XeFG::SetMaxInterpolatedFrames(5)
// 3. Tests A/B: Pure official libxess_fg.dll vs WaveMatrix + NetworkPort (via MinHook on internal xefgD3D12Execute)
// 4. Measures actual present throughput, frame intervals (WaitForVBlank / Present stats), and UI overlay composition.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "xefg_swapchain.h"
#include "xefg_swapchain_d3d12.h"
#include "MinHook.h"

#include "xefg/XeFG.h"
#include "xefg/WaveMatrix.h"
#include "xefg/NetworkPort.h"
#include "xefg/RealVendor.h"
#include "nr_backend_config.h"
#include <optional>
#include "xefg/Timing.h"
#include "xefg/Log.h"
#include "xefg_official_pacing.h"

using Microsoft::WRL::ComPtr;

namespace {

static LARGE_INTEGER g_qpcFreq{};
static double NowMs() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)g_qpcFreq.QuadPart;
}

static void CheckHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        fprintf(stderr, "FAIL HRESULT 0x%08lX at %s\n", (unsigned long)hr, what);
        fflush(stderr);
        ExitProcess(1);
    }
}

static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
                    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &b);
}

// Dynamic function table for official xefgSwapChain exports
struct XeFgApi {
    HMODULE mod = nullptr;
    decltype(&xefgSwapChainGetVersion) GetVersion = nullptr;
    decltype(&xefgSwapChainD3D12CreateContext) CreateContext = nullptr;
    decltype(&xefgSwapChainGetProperties) GetProperties = nullptr;
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) InitFromSwapChainDesc = nullptr;
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) GetSwapChainPtr = nullptr;
    decltype(&xefgSwapChainSetLoggingCallback) SetLoggingCallback = nullptr;
    decltype(&xefgSwapChainSetLatencyReduction) SetLatencyReduction = nullptr;
    decltype(&xefgSwapChainSetEnabled) SetEnabled = nullptr;
    decltype(&xefgSwapChainSetNumInterpolatedFrames) SetNumInterpolatedFrames = nullptr;
    decltype(&xefgSwapChainSetUiCompositionState) SetUiCompositionState = nullptr;
    decltype(&xefgSwapChainTagFrameConstants) TagFrameConstants = nullptr;
    decltype(&xefgSwapChainD3D12TagFrameResource) TagFrameResource = nullptr;
    decltype(&xefgSwapChainSetPresentId) SetPresentId = nullptr;
    decltype(&xefgSwapChainGetLastPresentStatus) GetLastPresentStatus = nullptr;
    decltype(&xefgSwapChainDestroy) Destroy = nullptr;
    void (*SetAppXeFGVersion)(xefg_swapchain_version_t) = nullptr;

    bool Load() {
        // Match the production swapchain and WaveMatrix, including isolated shadow copies.
        mod = XeFG::Module();
        if (!mod) return false;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(mod, name));
            return fn != nullptr;
        };
        get(SetAppXeFGVersion, "xefgAILSetAppXeFGVersion");
        return get(GetVersion, "xefgSwapChainGetVersion") &&
               get(CreateContext, "xefgSwapChainD3D12CreateContext") &&
               get(GetProperties, "xefgSwapChainGetProperties") &&
               get(InitFromSwapChainDesc, "xefgSwapChainD3D12InitFromSwapChainDesc") &&
               get(GetSwapChainPtr, "xefgSwapChainD3D12GetSwapChainPtr") &&
               get(SetLoggingCallback, "xefgSwapChainSetLoggingCallback") &&
               get(SetLatencyReduction, "xefgSwapChainSetLatencyReduction") &&
               get(SetEnabled, "xefgSwapChainSetEnabled") &&
               get(SetNumInterpolatedFrames, "xefgSwapChainSetNumInterpolatedFrames") &&
               get(SetUiCompositionState, "xefgSwapChainSetUiCompositionState") &&
               get(TagFrameConstants, "xefgSwapChainTagFrameConstants") &&
               get(TagFrameResource, "xefgSwapChainD3D12TagFrameResource") &&
               get(SetPresentId, "xefgSwapChainSetPresentId") &&
               get(GetLastPresentStatus, "xefgSwapChainGetLastPresentStatus") &&
               get(Destroy, "xefgSwapChainDestroy");
    }
};

// MinHook wrapper around libxess_fg.dll internal xefgD3D12Execute so NetworkPort + GpuTimer work inside official xefgSwapChain
using PfnInternalExecute = xefgd_result_t(*)(xefgd_handle_t, ID3D12GraphicsCommandList*, const xefgd_exec_params_t*);
static PfnInternalExecute g_origInternalExecute = nullptr;
static std::atomic<bool> g_hookEnableNetworkPort{false};
static std::atomic<int> g_hookWavePath{0};
static std::atomic<uint32_t> g_execCalls{0};
static std::atomic<uint32_t> g_execInterpFrames{0};
static std::atomic<uint32_t> g_execLogRemaining{0};
static ID3D12Device* g_hookDev = nullptr;
static GpuTimer g_gpuTimer;

static xefgd_result_t HookInternalExecute(xefgd_handle_t ctx, ID3D12GraphicsCommandList* cl,
                                          const xefgd_exec_params_t* ep) {
    g_execCalls.fetch_add(1, std::memory_order_relaxed);
    if (ep) {
        const uint32_t cnt = ep->frameCount ? ep->frameCount : (uint32_t)ep->numInterpolatedFrames;
        g_execInterpFrames.fetch_add(cnt, std::memory_order_relaxed);
        uint32_t rem = g_execLogRemaining.load(std::memory_order_relaxed);
        if (rem > 0 && g_execLogRemaining.compare_exchange_strong(rem, rem - 1)) {
            printf("  [exec-trace] numInterp=%u firstIdx=%u frameCount=%u uiComp=%u\n",
                   (unsigned)ep->numInterpolatedFrames, ep->firstFrameIndex, ep->frameCount, ep->uiCompositionEnabled);
        }
    }

    const bool usePort = g_hookEnableNetworkPort.load(std::memory_order_relaxed);
    const auto path = static_cast<WaveMatrix::Path>(g_hookWavePath.load(std::memory_order_relaxed));
    if (usePort && cl) {
        NetworkPort::Begin(cl, path, 0.0f, {}, false);
    }
    if (g_hookDev && cl) g_gpuTimer.Begin(g_hookDev, cl);
    const xefgd_result_t r = g_origInternalExecute(ctx, cl, ep);
    if (cl) g_gpuTimer.End(cl);
    if (usePort && cl) {
        NetworkPort::End();
    }
    return r;
}

static void* LocateInternalExecute(HMODULE mod) {
    auto base = reinterpret_cast<const uint8_t*>(mod);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const uint32_t ts = nt->FileHeader.TimeDateStamp;
    const uint32_t sz = nt->OptionalHeader.SizeOfImage;
    printf("[probe] libxess_fg.dll TimeDateStamp=0x%08X SizeOfImage=0x%08X\n", ts, sz);
    if (ts == 0x69CB0F4D && sz == 0x015ED000) return const_cast<uint8_t*>(base + 0x185800); // 1.3.1
    if (ts == 0x6A95ED0F && sz == 0x015D7000) return const_cast<uint8_t*>(base + 0x185AF0); // 1.3.4
    return nullptr;
}

static std::atomic<bool> g_verboseLog{false};
static void XeFgLogCb(const char* msg, xefg_swapchain_logging_level_t lvl, void*) {
    if (g_verboseLog.load(std::memory_order_relaxed) || lvl >= XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING) {
        printf("[XeFG-SDK lvl=%d] %s\n", (int)lvl, msg ? msg : "");
    }
}

// Measure every REAL underlying DXGI Present/Present1 call made by official xefgSwapChain's internal pacer
struct PacerStats {
    std::atomic<bool> recording{false};
    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<double> timestampsMs;
    std::vector<UINT> syncIntervals;
    std::vector<UINT> flags;

    void Start() {
        AcquireSRWLockExclusive(&lock);
        timestampsMs.clear();
        syncIntervals.clear();
        flags.clear();
        timestampsMs.reserve(2048);
        syncIntervals.reserve(2048);
        flags.reserve(2048);
        ReleaseSRWLockExclusive(&lock);
        recording.store(true, std::memory_order_release);
    }
    void Stop() {
        recording.store(false, std::memory_order_release);
    }
    void Record(UINT syncInterval, UINT presFlags) {
        if (!recording.load(std::memory_order_acquire)) return;
        double t = NowMs();
        AcquireSRWLockExclusive(&lock);
        timestampsMs.push_back(t);
        syncIntervals.push_back(syncInterval);
        flags.push_back(presFlags);
        ReleaseSRWLockExclusive(&lock);
    }
};
static PacerStats g_pacerStats;

using PfnDxgiPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PfnDxgiPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static PfnDxgiPresent g_origDxgiPresent = nullptr;
static PfnDxgiPresent1 g_origDxgiPresent1 = nullptr;
static void* g_realScPresentAddr = nullptr;
static void* g_realScPresent1Addr = nullptr;

static std::atomic<bool> g_usePaceHook{false};
static std::atomic<double> g_paceIntervalMs{0.0};
static std::atomic<DWORD> g_callerTid{0};
static std::atomic<DWORD> g_presentTid{0};
static SRWLOCK g_paceLock = SRWLOCK_INIT;
static double g_paceNextMs = 0.0;

static void PaceWaitIfEnabled() {
    if (!g_usePaceHook.load(std::memory_order_relaxed)) return;
    const double iv = g_paceIntervalMs.load(std::memory_order_relaxed);
    if (iv <= 0.1) return;
    AcquireSRWLockExclusive(&g_paceLock);
    const double now = NowMs();
    double target = now;
    if (g_paceNextMs <= 0.0 || now - g_paceNextMs > iv * 2.5) {
        g_paceNextMs = now;
    } else {
        target = g_paceNextMs + iv;
        g_paceNextMs = (target > now) ? target : now;
    }
    ReleaseSRWLockExclusive(&g_paceLock);
    if (target > now) {
        for (;;) {
            double rem = target - NowMs();
            if (rem <= 0.0) break;
            if (rem > 2.0) Sleep(1);
            else SwitchToThread();
        }
    }
}

static HRESULT STDMETHODCALLTYPE HookDxgiPresent(IDXGISwapChain* self, UINT sync, UINT flags) {
    g_presentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    PaceWaitIfEnabled();
    HRESULT hr = g_origDxgiPresent(self, sync, flags);
    if (SUCCEEDED(hr)) g_pacerStats.Record(sync, flags);
    return hr;
}
static HRESULT STDMETHODCALLTYPE HookDxgiPresent1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp) {
    g_presentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    PaceWaitIfEnabled();
    HRESULT hr = g_origDxgiPresent1(self, sync, flags, pp);
    if (SUCCEEDED(hr)) g_pacerStats.Record(sync, flags);
    return hr;
}

static void HookRealDxgiSwapChain(IDXGISwapChain* realSc) {
    if (!realSc || g_realScPresentAddr) return;
    void** vt = *reinterpret_cast<void***>(realSc);
    g_realScPresentAddr = vt[8];   // IDXGISwapChain::Present
    g_realScPresent1Addr = vt[22]; // IDXGISwapChain1::Present1
    if (MH_CreateHook(g_realScPresentAddr, &HookDxgiPresent, reinterpret_cast<void**>(&g_origDxgiPresent)) == MH_OK)
        MH_EnableHook(g_realScPresentAddr);
    if (MH_CreateHook(g_realScPresent1Addr, &HookDxgiPresent1, reinterpret_cast<void**>(&g_origDxgiPresent1)) == MH_OK)
        MH_EnableHook(g_realScPresent1Addr);
    printf("[probe] Hooked real DXGI SwapChain Present=%p Present1=%p\n", g_realScPresentAddr, g_realScPresent1Addr);
}

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_CLOSE: return 0;
    default: return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static void PumpMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct FrameGenResources {
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> colorTex[2], mvTex[2], depthTex[2], uiTex;
    UINT step = 0;
    UINT w = 0, h = 0;

    void Init(ID3D12Device* dev, UINT width, UINT height) {
        w = width; h = height;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        auto mkTex = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out) {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
            d.Format = fmt; d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)), "CreateCommittedResource");
        };
        for (int i = 0; i < 2; ++i) {
            mkTex(DXGI_FORMAT_B8G8R8A8_UNORM, colorTex[i]);
            mkTex(DXGI_FORMAT_R16G16_FLOAT, mvTex[i]);
            mkTex(DXGI_FORMAT_R32_FLOAT, depthTex[i]);
        }
        mkTex(DXGI_FORMAT_B8G8R8A8_UNORM, uiTex);

        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        CheckHr(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
        step = dev->GetDescriptorHandleIncrementSize(hd.Type);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        for (int i = 0; i < 2; ++i) {
            dev->CreateUnorderedAccessView(colorTex[i].Get(), nullptr, nullptr, cpu); cpu.ptr += step;
            dev->CreateUnorderedAccessView(mvTex[i].Get(), nullptr, nullptr, cpu); cpu.ptr += step;
            dev->CreateUnorderedAccessView(depthTex[i].Get(), nullptr, nullptr, cpu); cpu.ptr += step;
            dev->CreateUnorderedAccessView(uiTex.Get(), nullptr, nullptr, cpu); cpu.ptr += step;
        }

        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        D3D12_ROOT_SIGNATURE_DESC rsd{2, params};
        ComPtr<ID3DBlob> blob, cs;
        CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "SerializeRS");
        CheckHr(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)), "CreateRS");

        // Generates a moving vertical bar pattern + exact motion vectors + depth + top-left HUD bar on uiTex
        const char* hlsl = R"(
cbuffer CB : register(b0) { uint frameIdx; uint width; uint height; float velPx; };
RWTexture2D<float4> outColor : register(u0);
RWTexture2D<float2> outMv    : register(u1);
RWTexture2D<float>  outDepth : register(u2);
RWTexture2D<float4> outUi    : register(u3);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float barX = fmod(float(frameIdx) * velPx, float(width));
    float dx = abs(float(id.x) - barX);
    float stripe = (dx < 80.0) ? 0.92 : 0.14;
    float bg = 0.08 + 0.18 * (float(id.y) / float(height));
    float grid = ((id.x % 128) < 2 || (id.y % 128) < 2) ? 0.25 : 0.0;
    outColor[id.xy] = float4(stripe, bg + grid, 0.25 + 0.5 * stripe, 1.0);
    outMv[id.xy] = float2(-velPx / float(width), 0.0);
    outDepth[id.xy] = (dx < 80.0) ? 0.75 : 0.15;
    // Small top-left opaque HUD badge in UI texture to verify XEFG_SWAPCHAIN_RES_UI composition
    if (id.x >= 32 && id.x < 420 && id.y >= 32 && id.y < 110) {
        outUi[id.xy] = float4(0.10, 0.75, 0.25, 0.85);
    } else {
        outUi[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
})";
        CheckHr(D3DCompile(hlsl, strlen(hlsl), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, nullptr), "D3DCompile");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        CheckHr(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "CreatePSO");
    }

    void RecordGenerate(ID3D12GraphicsCommandList* cl, int slot, uint32_t frameIdx, float velPx) {
        Barrier(cl, colorTex[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Barrier(cl, mvTex[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Barrier(cl, depthTex[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Barrier(cl, uiTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(pso.Get());
        uint32_t cb[4];
        cb[0] = frameIdx; cb[1] = w; cb[2] = h;
        memcpy(&cb[3], &velPx, sizeof(float));
        cl->SetComputeRoot32BitConstants(0, 4, cb, 0);
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += (SIZE_T)(slot * 4) * step;
        cl->SetComputeRootDescriptorTable(1, gpu);
        cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);

        Barrier(cl, colorTex[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cl, mvTex[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cl, depthTex[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cl, uiTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    }
};

static void SleepUntilMs(double targetMs) {
    for (;;) {
        double rem = targetMs - NowMs();
        if (rem <= 0.0) return;
        if (rem > 2.0) Sleep(1);
        else SwitchToThread();
    }
}

static void WaitFence(ID3D12Fence* fe, UINT64 val) {
    if (fe->GetCompletedValue() >= val) return;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fe->SetEventOnCompletion(val, ev);
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    QueryPerformanceFrequency(&g_qpcFreq);
    SetProcessDPIAware();

    int adapterIdx = -1;
    int displayIdx = 0; // Default to Adapter 0 (RX 7900 XT monitor) so we never cover user's 9070 XT monitor
    bool enableAccel = false, portOff = false, togglePort = false;
    bool unlock6x = true;
    bool useUi = true;
    bool verbose = false;
    bool useXellSleep = true;
    bool useOfficialPacing = false;
    UINT syncInterval = 0;
    double targetSrcFps = 40.0;
    double secPerMult = 3.0;
    int width = 3840, height = 2160;
    std::vector<uint32_t> testMults = {2, 3, 4, 5, 6};

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--adapter" && i + 1 < argc) adapterIdx = std::stoi(argv[++i]);
        else if (a == "--display" && i + 1 < argc) displayIdx = std::stoi(argv[++i]);
        else if (a == "--port-off") portOff = true;
        else if (a == "--toggle-port") togglePort = true;
        else if (a == "--accel") enableAccel = true;
        else if (a == "--no-accel") enableAccel = false;
        else if (a == "--no-unlock6x") unlock6x = false;
        else if (a == "--no-ui") useUi = false;
        else if (a == "--no-xell-sleep") useXellSleep = false;
        else if (a == "--pace-hook") g_usePaceHook.store(true);
        else if (a == "--official-pacing") useOfficialPacing = true;
        else if (a == "--sync" && i + 1 < argc) syncInterval = (UINT)std::stoi(argv[++i]);
        else if (a == "--verbose") verbose = true;
        else if (a == "--fps" && i + 1 < argc) targetSrcFps = std::stod(argv[++i]);
        else if (a == "--sec" && i + 1 < argc) secPerMult = std::stod(argv[++i]);
        else if (a == "--1080p") { width = 1920; height = 1080; }
        else if (a == "--mult" && i + 1 < argc) { testMults = {(uint32_t)std::stoi(argv[++i])}; }
    }
    g_verboseLog.store(verbose, std::memory_order_relaxed);

    ComPtr<IDXGIFactory6> fac;
    CheckHr(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "CreateDXGIFactory1");

    ComPtr<IDXGIAdapter1> pickedAd;
    RECT monitorArea{0, 0, width, height};
    bool foundDisplay = false;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> ad;
        if (fac->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        RECT area{};
        for (UINT j = 0;; ++j) {
            ComPtr<IDXGIOutput> o;
            if (ad->EnumOutputs(j, &o) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            o->GetDesc(&od);
            if (od.AttachedToDesktop) { area = od.DesktopCoordinates; break; }
        }
        printf("Adapter %u: %ls (%04x:%04x) LUID=%08x:%08x desktop=(%ld,%ld)-(%ld,%ld) %ldx%ld\n",
               i, d.Description, d.VendorId, d.DeviceId,
               unsigned(d.AdapterLuid.HighPart), d.AdapterLuid.LowPart,
               area.left, area.top, area.right, area.bottom,
               area.right - area.left, area.bottom - area.top);
        if (adapterIdx == (int)i || (adapterIdx < 0 && d.DeviceId == 0x7550)) {
            pickedAd = ad;
            if (adapterIdx < 0) adapterIdx = (int)i;
        }
        if (displayIdx == (int)i && !IsRectEmpty(&area)) {
            monitorArea = area;
            foundDisplay = true;
        }
    }
    if (!pickedAd) {
        fprintf(stderr, "No target adapter found\n");
        return 1;
    }
    DXGI_ADAPTER_DESC1 pickedDesc{};
    pickedAd->GetDesc1(&pickedDesc);
    printf("\n=== PROBE START: computeAdapter=%d (%ls) displayAdapter=%d rect=(%ld,%ld)-(%ld,%ld) %dx%d srcFPS=%.1f accel=%d unlock6x=%d ui=%d ===\n",
           adapterIdx, pickedDesc.Description, displayIdx,
           monitorArea.left, monitorArea.top, monitorArea.right, monitorArea.bottom,
           width, height, targetSrcFps, (int)enableAccel, (int)unlock6x, (int)useUi);
    (void)foundDisplay;

    // Create Lossless-Scaling-style independent overlay window
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"XeFgOfficialProbeOverlay";
    RegisterClassExW(&wc);

    int wx = monitorArea.left, wy = monitorArea.top;
    int ww = (monitorArea.right > monitorArea.left) ? (monitorArea.right - monitorArea.left) : width;
    int wh = (monitorArea.bottom > monitorArea.top) ? (monitorArea.bottom - monitorArea.top) : height;
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"XeFG Official Probe",
        WS_POPUP, wx, wy, ww, wh, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { fprintf(stderr, "CreateWindow failed\n"); return 1; }
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    PumpMessages();

    ComPtr<ID3D12Device> dev;
    CheckHr(D3D12CreateDevice(pickedAd.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");

    // Load libxess_fg.dll via XeFG::Load() (also applies AMD residency priority patch!)
    if (!XeFG::Load()) {
        fprintf(stderr, "XeFG::Load() failed!\n");
        return 1;
    }
    XeFgApi api;
    if (!api.Load()) {
        fprintf(stderr, "Failed to load official xefgSwapChain exports!\n");
        return 1;
    }
    xefg_swapchain_version_t ver{};
    api.GetVersion(&ver);
    printf("[probe] Official xefgSwapChain version: %u.%u.%u (reserved=%u)\n", ver.major, ver.minor, ver.patch, ver.reserved);
    using PfnGetSettings = uint8_t* (*)();
    auto fnGetSettings = reinterpret_cast<PfnGetSettings>(reinterpret_cast<uint8_t*>(api.mod) + 0x1A4610);
    auto dumpSettings = [&](const char* tag) {
        uint8_t* s = fnGetSettings();
        uint16_t v[4]{}; memcpy(v, s + 0x40, 8);
        uint8_t hasV = s[0x48];
        uint8_t maxSet = s[0x168];
        uint32_t maxF = 0; memcpy(&maxF, s + 0x16C, 4);
        printf("[probe-dbg %s] settings=%p appVer=%u.%u.%u.%u hasV=%u maxSet=%u maxF=%u\n",
               tag, s, v[0], v[1], v[2], v[3], (unsigned)hasV, (unsigned)maxSet, maxF);
    };
    dumpSettings("before-ail");
    if (api.SetAppXeFGVersion) {
        api.SetAppXeFGVersion(ver);
        printf("[probe] Called official xefgAILSetAppXeFGVersion(%u.%u.%u)\n", ver.major, ver.minor, ver.patch);
    }
    dumpSettings("after-ail");
    if (useOfficialPacing) {
        bool okP = XeFGPacing::Install(reinterpret_cast<uint8_t*>(api.mod));
        printf("[probe] XeFGPacing::Install (wake official scheduler) -> %d\n", (int)okP);
    }

    // Prepare WaveMatrix + NetworkPort if accel enabled
    WaveMatrix::Path chosenWave = WaveMatrix::Path::None;
    if (enableAccel) {
        const auto sup = WaveMatrix::Prepare(dev.Get());
        printf("[probe] WaveMatrix support: amdIntrinsics=%d linAlg=%d layout=%d\n",
               (int)sup.amdIntrinsics, (int)sup.linAlg, (int)WaveMatrix::Layout());
        chosenWave = NrBackend::nvidia()
            ? WaveMatrix::NvidiaPath(WaveMatrix::LinAlg(), sup.dots.dots, true)
            : WaveMatrix::AutoPath(sup, !portOff);
        printf("[probe] nvBackend=%d shape=%d tuning=%d dots=%d chosen=%d portOff=%d\n",
               int(NrBackend::nvidia()), int(WaveMatrix::LinAlg()), int(WaveMatrix::Tuning()),
               int(sup.dots.dots), int(chosenWave), int(portOff));
        WaveMatrix::Use(chosenWave, (uint32_t)width, (uint32_t)height);
        g_hookWavePath.store((int)chosenWave, std::memory_order_relaxed);
        g_hookEnableNetworkPort.store(!portOff && chosenWave != WaveMatrix::Path::None, std::memory_order_relaxed);
    }

    // Hook internal xefgD3D12Execute for GPU timing (both A/B) and NetworkPort (when accel enabled)
    g_hookDev = dev.Get();
    MH_Initialize();
    void* internalExec = LocateInternalExecute(api.mod);
    if (internalExec) {
        if (MH_CreateHook(internalExec, &HookInternalExecute, reinterpret_cast<void**>(&g_origInternalExecute)) == MH_OK &&
            MH_EnableHook(internalExec) == MH_OK) {
            printf("[probe] MinHook on internal xefgD3D12Execute (%p) READY (NetworkPort=%d)\n",
                   internalExec, (int)g_hookEnableNetworkPort.load());
        } else {
            printf("[probe] WARN: MinHook on internal xefgD3D12Execute failed\n");
        }
    }

    XeFG::OverrideModel(18);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    ComPtr<ID3D12CommandQueue> queue;
    CheckHr(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");

    xefg_swapchain_handle_t fgCtx = nullptr;
    void* xellCtx = nullptr;
    struct XellSleepParams { uint32_t minimumIntervalUs; uint32_t bLowLatencyMode : 1; uint32_t bLowLatencyBoost : 1; uint32_t reserved : 30; };
    using PfnXellCreate = int(*)(ID3D12Device*, void**);
    using PfnXellDestroy = int(*)(void*);
    using PfnXellSetSleepMode = int(*)(void*, const XellSleepParams*);
    using PfnXellSleep = int(*)(void*, uint32_t);
    using PfnXellAddMarker = int(*)(void*, uint32_t, int);
    HMODULE xellMod = LoadLibraryW(L"libxell.dll");
    PfnXellCreate xellCreate = xellMod ? reinterpret_cast<PfnXellCreate>(GetProcAddress(xellMod, "xellD3D12CreateContext")) : nullptr;
    PfnXellDestroy xellDestroy = xellMod ? reinterpret_cast<PfnXellDestroy>(GetProcAddress(xellMod, "xellDestroyContext")) : nullptr;
    PfnXellSetSleepMode xellSetSleep = xellMod ? reinterpret_cast<PfnXellSetSleepMode>(GetProcAddress(xellMod, "xellSetSleepMode")) : nullptr;
    PfnXellSleep xellSleepFn = xellMod ? reinterpret_cast<PfnXellSleep>(GetProcAddress(xellMod, "xellSleep")) : nullptr;
    PfnXellAddMarker xellAddMarker = xellMod ? reinterpret_cast<PfnXellAddMarker>(GetProcAddress(xellMod, "xellAddMarkerData")) : nullptr;
    if (xellCreate) {
        int xr = xellCreate(dev.Get(), &xellCtx);
        printf("[probe] xellD3D12CreateContext -> %d (xellCtx=%p)\n", xr, xellCtx);
        if (xr == 0 && xellCtx && xellSetSleep) {
            XellSleepParams sp{};
            sp.minimumIntervalUs = 0; // Primary GPU / game controls FPS cap; XeLL stays in low-latency tracking mode
            sp.bLowLatencyMode = 1;
            sp.bLowLatencyBoost = 0;
            int sr = xellSetSleep(xellCtx, &sp);
            printf("[probe] xellSetSleepMode(bLowLatencyMode=1, minUs=%u) -> %d\n", sp.minimumIntervalUs, sr);
        }
    } else {
        printf("[probe] WARN: libxell.dll not loaded\n");
    }

    {
        std::optional<RealVendor::Scope> vendorScope;
        if (!NrBackend::nvidia() && chosenWave == WaveMatrix::Path::AmdIntrinsics) vendorScope.emplace(dev.Get());
        auto r = api.CreateContext(dev.Get(), &fgCtx);
        printf("[probe] xefgSwapChainD3D12CreateContext -> %d (ctx=%p)\n", (int)r, fgCtx);
        if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS || !fgCtx) return 2;
        dumpSettings("after-create");
        if (unlock6x) {
            XeFG::SetMaxInterpolatedFrames(5);
            printf("[probe] Called XeFG::SetMaxInterpolatedFrames(5) AFTER CreateContext\n");
            dumpSettings("after-setmax");
        }
        api.SetLoggingCallback(fgCtx, verbose ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, &XeFgLogCb, nullptr);

        if (xellCtx) {
            auto rLat = api.SetLatencyReduction(fgCtx, xellCtx);
            printf("[probe] xefgSwapChainSetLatencyReduction -> %d\n", (int)rLat);
        }

        xefg_swapchain_properties_t props{};
        r = api.GetProperties(fgCtx, &props);
        printf("[probe] xefgSwapChainGetProperties -> %d | maxSupportedInterpolations=%u (max mult=%ux)\n",
               (int)r, props.maxSupportedInterpolations, props.maxSupportedInterpolations + 1);
        dumpSettings("after-props");

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = width; sd.Height = height;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        BOOL tearing = FALSE;
        fac->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
        sd.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        // Create a tiny real DXGI swapchain first only to find DXGI's real Present/Present1 vtable entry points,
        // or better: create our own real swapchain and pass via InitFromSwapChain? Wait: InitFromSwapChainDesc
        // creates the real DXGI swapchain using the same DXGI vtable! Let's probe DXGI vtable via a dummy 16x16 swapchain
        // on a hidden window OR hook after creation by querying a temporary swapchain? No: even cleaner,
        // create real swapchain directly with CreateSwapChainForHwnd and hook its vtable BEFORE passing to InitFromSwapChainDesc
        //? No, InitFromSwapChainDesc creates its own swapchain of the exact same DXGI CSwapChain class (same vtable!).
        {
            DXGI_SWAP_CHAIN_DESC1 probeSd = sd;
            probeSd.Width = 64; probeSd.Height = 64;
            ComPtr<IDXGISwapChain1> tmpSc;
            if (SUCCEEDED(fac->CreateSwapChainForHwnd(queue.Get(), hwnd, &probeSd, nullptr, nullptr, &tmpSc))) {
                HookRealDxgiSwapChain(tmpSc.Get());
                tmpSc.Reset();
            }
        }

        // Try requesting 5 (6x), then 3 (4x), then reported maxSupportedInterpolations
        const uint32_t tryMax[] = { unlock6x ? 5u : 3u, 3u, props.maxSupportedInterpolations ? props.maxSupportedInterpolations : 1u };
        r = XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN;
        for (uint32_t wantMax : tryMax) {
            xefg_swapchain_d3d12_init_params_t ip{};
            ip.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH | XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY;
            ip.maxInterpolatedFrames = wantMax;
            ip.creationNodeMask = 1;
            ip.visibleNodeMask = 1;
            ip.uiMode = useUi ? XEFG_SWAPCHAIN_UI_MODE_HUDLESS_UITEXTURE : XEFG_SWAPCHAIN_UI_MODE_NONE;
            r = api.InitFromSwapChainDesc(fgCtx, hwnd, &sd, nullptr, queue.Get(), fac.Get(), &ip);
            printf("[probe] xefgSwapChainD3D12InitFromSwapChainDesc (wantMax=%u, tearing=%d, ui=%d) -> %d\n",
                   wantMax, (int)tearing, (int)useUi, (int)r);
            if (r == XEFG_SWAPCHAIN_RESULT_SUCCESS) break;
        }
        if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) return 3;
    }

    ComPtr<IDXGISwapChain3> sc3;
    CheckHr(api.GetSwapChainPtr(fgCtx, IID_PPV_ARGS(&sc3)), "GetSwapChainPtr");
    fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    if (useUi) {
        auto rUi = api.SetUiCompositionState(fgCtx, XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED);
        printf("[probe] SetUiCompositionState(ENABLED) -> %d\n", (int)rUi);
    }

    xefg_swapchain_properties_t propsAfter{};
    api.GetProperties(fgCtx, &propsAfter);
    printf("[probe] Post-init props: maxSupportedInterpolations=%u descCount=%u\n",
           propsAfter.maxSupportedInterpolations, propsAfter.requiredDescriptorCount);

    FrameGenResources res;
    res.Init(dev.Get(), width, height);

    ComPtr<ID3D12CommandAllocator> al[2];
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fe;
    UINT64 fv = 0;
    for (int i = 0; i < 2; ++i)
        CheckHr(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al[i])), "CreateAllocator");
    CheckHr(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0].Get(), nullptr, IID_PPV_ARGS(&cl)), "CreateCL");
    CheckHr(cl->Close(), "CloseCL");
    CheckHr(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)), "CreateFence");

    BOOL tearing = FALSE;
    fac->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
    const UINT presFlags = (syncInterval == 0 && tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0;

    uint32_t presentId = 1;
    auto runOneFrame = [&](bool fgEnabled, bool resetHistory, double sleepUntilMs) -> xefg_swapchain_present_status_t {
        PumpMessages();
        if (fgEnabled && xellCtx && useXellSleep && xellSleepFn) {
            xellSleepFn(xellCtx, presentId);
        }
        if (fgEnabled && xellCtx && xellAddMarker) {
            xellAddMarker(xellCtx, presentId, 0); // XELL_SIMULATION_START
        }
        if (sleepUntilMs > 0.0) {
            SleepUntilMs(sleepUntilMs);
        }
        const int slot = (int)(presentId & 1u);
        if (fv >= 2) WaitFence(fe.Get(), fv - 1);
        CheckHr(al[slot]->Reset(), "al->Reset");
        CheckHr(cl->Reset(al[slot].Get(), nullptr), "cl->Reset");

        res.RecordGenerate(cl.Get(), slot, presentId, 18.0f);

        UINT bbIdx = sc3->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> bb;
        CheckHr(sc3->GetBuffer(bbIdx, IID_PPV_ARGS(&bb)), "GetBuffer");
        Barrier(cl.Get(), res.colorTex[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(cl.Get(), bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(bb.Get(), res.colorTex[slot].Get());
        Barrier(cl.Get(), res.colorTex[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cl.Get(), bb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);

        if (fgEnabled) {
            if (xellCtx && xellAddMarker) {
                xellAddMarker(xellCtx, presentId, 1); // XELL_SIMULATION_END
                xellAddMarker(xellCtx, presentId, 2); // XELL_RENDERSUBMIT_START
            }
            xefg_swapchain_frame_constant_data_t cd{};
            cd.motionVectorScaleX = 1.0f;
            cd.motionVectorScaleY = 1.0f;
            cd.resetHistory = resetHistory ? 1u : 0u;
            cd.frameRenderTime = (float)(1000.0 / targetSrcFps);
            api.TagFrameConstants(fgCtx, presentId, &cd);

            auto tagRes = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* r) {
                xefg_swapchain_d3d12_resource_data_t rd{};
                rd.type = type;
                rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
                rd.resourceSize = {(uint32_t)width, (uint32_t)height};
                rd.pResource = r;
                rd.incomingState = D3D12_RESOURCE_STATE_COMMON;
                api.TagFrameResource(fgCtx, cl.Get(), presentId, &rd);
            };
            tagRes(XEFG_SWAPCHAIN_RES_DEPTH, res.depthTex[slot].Get());
            tagRes(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, res.mvTex[slot].Get());
            if (useUi) {
                tagRes(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, res.colorTex[slot].Get());
                tagRes(XEFG_SWAPCHAIN_RES_UI, res.uiTex.Get());
            }
            api.SetPresentId(fgCtx, presentId);
        }

        CheckHr(cl->Close(), "cl->Close");
        ID3D12CommandList* lists[] = {cl.Get()};
        queue->ExecuteCommandLists(1, lists);
        CheckHr(queue->Signal(fe.Get(), ++fv), "Signal");
        if (fgEnabled && xellCtx && xellAddMarker) {
            xellAddMarker(xellCtx, presentId, 3); // XELL_RENDERSUBMIT_END
            xellAddMarker(xellCtx, presentId, 4); // XELL_PRESENT_START
        }

        g_callerTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        HRESULT hrP = sc3->Present(syncInterval, presFlags);
        if (fgEnabled && xellCtx && xellAddMarker) {
            xellAddMarker(xellCtx, presentId, 5); // XELL_PRESENT_END
        }
        if (FAILED(hrP)) {
            fprintf(stderr, "Present failed hr=0x%08lX\n", (unsigned long)hrP);
        }
        xefg_swapchain_present_status_t st{};
        api.GetLastPresentStatus(fgCtx, &st);
        ++presentId;
        return st;
    };

    const double framePeriodMs = 1000.0 / targetSrcFps;
    for (uint32_t mult : testMults) {
        const uint32_t wantInterp = mult - 1;
        g_paceNextMs = 0.0;
        g_paceIntervalMs.store(framePeriodMs / (double)mult, std::memory_order_relaxed);
        auto rSet = api.SetNumInterpolatedFrames(fgCtx, wantInterp);
        auto rEn = api.SetEnabled(fgCtx, 1);
        printf("\n--- Testing %ux (numInterp=%u): SetNumInterp=%d SetEnabled=%d ---\n",
               mult, wantInterp, (int)rSet, (int)rEn);
        if (rSet != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
            printf("[SKIP] %ux rejected by official xefgSwapChain (err=%d)\n", mult, (int)rSet);
            continue;
        }

        // Warmup 30 source frames
        double nextT = NowMs();
        for (int k = 0; k < 30; ++k) {
            nextT += framePeriodMs;
            runOneFrame(true, k == 0, nextT);
        }

        // Measure (clean steady-state pacing, no artificial reset mid-window)
        g_execCalls.store(0);
        g_execInterpFrames.store(0);
        g_execLogRemaining.store(3);
        if (useOfficialPacing) XeFGPacing::ResetCounters();
        Timing::TabDrawn();
        UINT pcStart = 0, pcEnd = 0;
        sc3->GetLastPresentCount(&pcStart);
        DXGI_FRAME_STATISTICS fsStart{}, fsEnd{};
        sc3->GetFrameStatistics(&fsStart);
        g_pacerStats.Start();

        double tStart = NowMs();
        nextT = tStart;
        uint32_t srcFrames = 0;
        uint64_t totalReportedPresented = 0;
        uint32_t errCount = 0;
        std::vector<double> callDts;
        double prevCallT = tStart;
        while (NowMs() - tStart < secPerMult * 1000.0) {
            if (togglePort && enableAccel && chosenWave != WaveMatrix::Path::None) {
                const auto fraction = (NowMs() - tStart) / (secPerMult * 1000.0);
                const bool on = fraction < 0.333 || fraction >= 0.667;
                if (g_hookEnableNetworkPort.exchange(on) != on)
                    printf("[probe] switch port=%d frame=%u\n", int(on), unsigned(srcFrames));
            }
            nextT += framePeriodMs;
            Timing::TabDrawn();
            Timing::RealFrame();
            auto st = runOneFrame(true, false, nextT);
            double nowT = NowMs();
            callDts.push_back(nowT - prevCallT);
            prevCallT = nowT;
            ++srcFrames;
            totalReportedPresented += st.framesPresented;
            if (st.frameGenResult != XEFG_SWAPCHAIN_RESULT_SUCCESS) ++errCount;
        }
        g_pacerStats.Stop();
        double elapsedSec = (NowMs() - tStart) / 1000.0;
        sc3->GetLastPresentCount(&pcEnd);
        sc3->GetFrameStatistics(&fsEnd);

        std::sort(callDts.begin(), callDts.end());
        double p50 = callDts.empty() ? 0 : callDts[callDts.size() / 2];
        double p95 = callDts.empty() ? 0 : callDts[(size_t)(callDts.size() * 0.95)];
        double maxDt = callDts.empty() ? 0 : callDts.back();

        // Analyze real DXGI Present intervals from Intel's internal pacer!
        std::vector<double> outDts;
        std::vector<double> sampleDts;
        std::vector<UINT> sampleSync, sampleFlags;
        {
            AcquireSRWLockShared(&g_pacerStats.lock);
            for (size_t k = 1; k < g_pacerStats.timestampsMs.size(); ++k) {
                double dt = g_pacerStats.timestampsMs[k] - g_pacerStats.timestampsMs[k - 1];
                outDts.push_back(dt);
                if (sampleDts.size() < 12) {
                    sampleDts.push_back(dt);
                    sampleSync.push_back(g_pacerStats.syncIntervals[k]);
                    sampleFlags.push_back(g_pacerStats.flags[k]);
                }
            }
            ReleaseSRWLockShared(&g_pacerStats.lock);
        }
        double outMean = 0, outP50 = 0, outP95 = 0, outP99 = 0, outMin = 0, outMax = 0;
        if (!outDts.empty()) {
            double sum = 0;
            for (double v : outDts) sum += v;
            outMean = sum / outDts.size();
            std::sort(outDts.begin(), outDts.end());
            outMin = outDts.front();
            outP50 = outDts[outDts.size() / 2];
            outP95 = outDts[(size_t)(outDts.size() * 0.95)];
            outP99 = outDts[(size_t)(outDts.size() * 0.99)];
            outMax = outDts.back();
        }

        const auto tm = Timing::Get();
        uint32_t dxgiPresents = pcEnd - pcStart;
        uint32_t syncRefreshes = fsEnd.PresentRefreshCount - fsStart.PresentRefreshCount;
        const double gpuPerInterpTrue = (mult > 1) ? (tm.perReal / (double)(mult - 1)) : tm.perGenerated;

        printf("RESULT %ux accel=%d: srcFrames=%u (%.2f FPS) | reportedPresented=%llu (%.2f FPS, ratio=%.2fx) | dxgiPresentCnt=%u (%.2f FPS) | execCalls=%u interpCnt=%u | GPU=%.2fms/interp (%.2fms/real) | srcDt p50=%.2f p95=%.2f max=%.2f | fgErr=%u | refreshDelta=%u\n",
               mult, (int)enableAccel, srcFrames, srcFrames / elapsedSec,
               (unsigned long long)totalReportedPresented, totalReportedPresented / elapsedSec,
               srcFrames ? (double)totalReportedPresented / srcFrames : 0.0,
               dxgiPresents, dxgiPresents / elapsedSec,
               g_execCalls.load(), g_execInterpFrames.load(),
               gpuPerInterpTrue, tm.perReal,
               p50, p95, maxDt, errCount, syncRefreshes);
        printf("  PACER_OUT %ux: realPresents=%zu (%.2f FPS) | callerTid=%lu presentTid=%lu (%s) | outDt mean=%.2f min=%.2f p50=%.2f p95=%.2f p99=%.2f max=%.2f ms\n",
               mult, outDts.size() + (outDts.empty() ? 0 : 1),
               outDts.empty() ? 0.0 : (outDts.size() + 1) / elapsedSec,
               (unsigned long)g_callerTid.load(), (unsigned long)g_presentTid.load(),
               (g_callerTid.load() == g_presentTid.load()) ? "SAME-THREAD" : "BG-THREAD",
               outMean, outMin, outP50, outP95, outP99, outMax);
        printf("  SAMPLE_DTS %ux:", mult);
        for (size_t k = 0; k < sampleDts.size(); ++k)
            printf(" %.2f(s%u/f%x)", sampleDts[k], sampleSync[k], sampleFlags[k]);
        printf("\n");
        if (useOfficialPacing) {
            printf("  OFFICIAL_SCHED %ux: schedCalls=%lld refused=%lld avgWait=%.2fms | tsCalls=%lld rebased=%lld clamped=%lld | wallFallback=%lld\n",
                   mult,
                   (long long)XeFGPacing::g_schedCalls, (long long)XeFGPacing::g_schedRefused,
                   XeFGPacing::g_schedCalls > 0 ? XeFGPacing::MsFromQpc(XeFGPacing::g_schedWaitQpc / XeFGPacing::g_schedCalls) : 0.0,
                   (long long)XeFGPacing::g_tsCalls, (long long)XeFGPacing::g_tsRebased, (long long)XeFGPacing::g_tsClamped,
                   (long long)XeFGPacing::g_pacedFrames);
        }
    }

    // Test clean disable -> passthrough
    api.SetEnabled(fgCtx, 0);
    for (int k = 0; k < 10; ++k) runOneFrame(false, false, 0.0);

    WaitFence(fe.Get(), fv);
    sc3.Reset();
    api.Destroy(fgCtx);
    if (xellCtx && xellDestroy) xellDestroy(xellCtx);
    if (g_realScPresentAddr) MH_DisableHook(g_realScPresentAddr);
    if (g_realScPresent1Addr) MH_DisableHook(g_realScPresent1Addr);
    if (internalExec) MH_DisableHook(internalExec);
    MH_Uninitialize();
    DestroyWindow(hwnd);
    printf("\nPROBE PASS\n");
    return 0;
}
