#include "vulkan_b_worker.h"
#include "optiscaler_plugin.h"
#include <unordered_map>

extern "C" void NgxBackendShutdown();

static ComPtr<ID3D12Resource> vkBNeutralUpload;
static UINT64 vkBNeutralDepthOffset = 0;

static bool VkInitBResources(ID3D12Device* dev, ID3D12Resource* color) {
    auto mv = MakeTex(dev, kNetW, kNetH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COMMON, false);
    auto depth = MakeTex(dev, kNetW, kNetH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON, false);
    if (!mv || !depth) return false;
    if (!BformInit(dev, color, mv.Get(), depth.Get())) return false;
    const UINT64 mvBytes = UINT64(g_upPitchM) * g_upMh;
    const UINT64 depthBytes = UINT64(g_upPitchD) * g_upDh;
    vkBNeutralDepthOffset = mvBytes;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = mvBytes + depthBytes * 2u;
    buffer.Height = 1; buffer.DepthOrArraySize = 1; buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upload;
    if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) return false;
    void* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (FAILED(upload->Map(0, &noRead, &mapped)) || !mapped) return false;
    memset(mapped, 0, static_cast<size_t>(buffer.Width));
    auto* farDepth = reinterpret_cast<float*>(static_cast<unsigned char*>(mapped) + mvBytes + depthBytes);
    std::fill_n(farDepth, static_cast<size_t>(depthBytes / sizeof(float)), 1.0f);
    upload->Unmap(0, nullptr);
    vkBNeutralUpload = std::move(upload);
    return true;
}

static bool VkDrain(ID3D12Fence* fence, UINT64 value) {
    return WaitFenceBounded(fence, value, 2000);
}

static bool VkDrainQueue(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64& value) {
    if (!queue) return true;
    if (!fence || FAILED(queue->Signal(fence, value + 1))) return false;
    return VkDrain(fence, ++value);
}

static bool VkWorkerEnsureNetDims(UINT w, UINT h, ID3D12Resource* sample = nullptr) {
    if (w < 64 || h < 64) return false;
    if (g_vkNetResourcesValid && kNetW == w && kNetH == h) return true;
    if (!VkDrain(g_worker.fe.Get(), g_worker.fv) ||
        !VkDrain(g_xqFe2.Get(), g_xqFv2) || !VkDrain(g_bpFe.Get(), g_bpFv)) return false;
    if (sample && !BformResetWorkerResources()) return false;
    g_vkNetResourcesValid = false;
    g_worker.color.Reset(); g_worker.colorFp16.Reset(); g_worker.colorPq.Reset(); g_worker.vel.Reset(); g_worker.depth.Reset(); g_worker.exposure.Reset();
    g_worker.up.Reset(); g_worker.upPtr = nullptr;
    g_worker.rbPriv.Reset(); g_worker.bytesPriv = 0;
    g_worker.detHistValid = false;
    g_fastEngine.Reset();
    kNetW = w; kNetH = h;
    if (!WorkerAllocNetResources()) return false;
    if (sample) {
        g_bAuxReady = false;
        R28BumpEpoch("vkNetResize");
        g_upBuf.Reset(); g_upBufW.Reset(); g_upHeap.Reset(); g_upHeapW.Reset();
        g_upHudBuf.Reset(); g_upHudBufW.Reset(); g_upHudHeap.Reset(); g_upHudHeapW.Reset();
        g_upHudSlotBytes = 0;
        g_bformReady = false;
        if (!VkInitBResources(g_dev.Get(), sample)) return false;
    }
    g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
    g_vkNetResourcesValid = true;
    return true;
}

extern "C" void TwoRadeonNrVulkanDrawPluginTab(const void* optiApi, void*, const char* statusText,
                                         int* ioNrOn, int* ioRestartRequested) {
    DrawTwoRadeonNrOptiMenu(static_cast<const OptiPluginApi*>(optiApi), statusText,
                     ioNrOn, ioRestartRequested);
}

extern "C" void TwoRadeonNrVulkanGetHotkeys(int* outMenuVk, int* outNrVk, BOOL* outCaptureBusy) {
    EnsureStartupSavedParamsLoaded();
    if (outMenuVk) *outMenuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
    if (outNrVk) *outNrVk = g_hotkeys.nrVk.load(std::memory_order_relaxed);
    if (outCaptureBusy) *outCaptureBusy = g_hotkeys.IsCaptureBusy() ? TRUE : FALSE;
}

extern "C" void TwoRadeonNrVulkanGetHudHotkeys(int* outHudVk, int* outHudDetailVk) {
    EnsureStartupSavedParamsLoaded();
    if (outHudVk) *outHudVk = g_hotkeys.hudVk.load(std::memory_order_relaxed);
    if (outHudDetailVk) *outHudDetailVk = g_hotkeys.hudDetailVk.load(std::memory_order_relaxed);
}

extern "C" void TwoRadeonNrVulkanGetXefgHotkey(int* outXefgVk) {
    EnsureStartupSavedParamsLoaded();
    if (outXefgVk) *outXefgVk = g_hotkeys.xefgVk.load(std::memory_order_relaxed);
}

extern "C" void TwoRadeonNrVulkanOnPostPresent() {
    EnsureStartupSavedParamsLoaded();
    if (InterlockedCompareExchange(&g_overlayApplied, 0, 0) == 0) {
        g_hudInFps.Tick();
    }
}

extern "C" int TwoRadeonNrVulkanGetHudProtectMode() {
    EnsureStartupSavedParamsLoaded();
    return g_hudProtectMode.load(std::memory_order_relaxed);
}

extern "C" void TwoRadeonNrVulkanSetHudProtectSource(int src) {
    g_hudProtectSource.store(src, std::memory_order_relaxed);
}

extern "C" float TwoRadeonNrVulkanFrameLimit() {
    EnsureStartupSavedParamsLoaded();
    const int capMode = g_xefgFpsCapMode.load(std::memory_order_relaxed);
    const int manualFps = g_xefgFpsCapManual.load(std::memory_order_relaxed);
    if (capMode == 2) return (float)std::clamp(manualFps, 20, 120);
    if (!NrAutoFrameLimitActive(capMode)) return 0.0f;
    return (float)(std::round(g_gameFpsLimiter.AutoTargetFps() * 2.0) / 2.0);
}

static void FillRuntimeParamsPod(TwoRadeonNrVulkanRuntimeParams* out) {
    EnsureStartupSavedParamsLoaded();
    const Params p = CaptureParams();
    out->hdrHistAutoExp = p.hdrHistAutoExp;
    out->detailStability = p.detailStability;
    out->detailStabAlpha = p.detailStabAlpha;
    out->sdrBlackRestore = p.sdrBlackRestore;
    out->hdrBlackRestore = p.hdrBlackRestore;
    out->nrEnabled = g_nrOn ? 1 : 0;
    out->nrStyle = p.nrStyle;
    out->nrIntensity = p.nrIntensity;
    out->nrTone = p.nrTone;
    out->nrStructure = p.nrStruct;
    out->nrSkin = p.nrSkin;
    out->residGain = p.gain;
    out->residLimit = p.limit;
    out->ppOn = p.ppOn ? 1 : 0;
    out->ppCurve = p.ppCurve;
    out->ppContrast = p.ppContrast;
    out->ppSaturation = p.ppSat;
    out->diagLogOn = (InterlockedCompareExchange(&g_diagLogOn, 0, 0) != 0) ? 1 : 0;
}

static void ApplyRuntimeParamsPod(const TwoRadeonNrVulkanRuntimeParams* in) {
    Params p = CaptureParams();
    p.nrStyle = std::clamp(in->nrStyle, 0, 2);
    p.nrIntensity = std::clamp(in->nrIntensity, 0.0f, 2.0f);
    p.nrTone = std::clamp(in->nrTone, 0.0f, 2.0f);
    p.nrStruct = std::clamp(in->nrStructure, 0.0f, 2.0f);
    p.nrSkin = std::clamp(in->nrSkin, -1.0f, 1.0f);
    p.gain = std::clamp(in->residGain, 0.1f, 2.0f);
    p.limit = std::clamp(in->residLimit, 0.02f, 2.0f);
    p.ppOn = (in->ppOn != 0);
    p.ppCurve = std::clamp(in->ppCurve, 0, 6);
    p.ppContrast = std::clamp(in->ppContrast, 0.5f, 2.0f);
    p.ppSat = std::clamp(in->ppSaturation, 0.05f, 2.0f);
    p.diagLogOn = (in->diagLogOn != 0);
    p.hdrHistAutoExp = in->hdrHistAutoExp;
    p.detailStability = in->detailStability != 0;
    p.detailStabAlpha = in->detailStabAlpha;
    p.sdrBlackRestore = in->sdrBlackRestore;
    p.hdrBlackRestore = in->hdrBlackRestore;
    ApplyParams(p);
    NgxBackendSetControls((float)g_nrIntensity, (unsigned)std::clamp((int)g_nrStyle, 0, 2),
                          (float)g_nrTone, (float)g_nrStruct, (float)g_nrSkin,
                          g_nrAutoMask ? 1u : 0u);
}



namespace {
std::mutex vkBControl;
bool vkBStarted = false;
bool vkSelectedNr = true;
ComPtr<ID3D12Resource> vkBSampleColor;
bool vkWorkerInitDone = false;
HMODULE vkBLoaderRef = nullptr;
HANDLE vkWorkerThread = nullptr;
bool vkBFailed = false;
UINT64 vkBLastWake = 0;

struct VkBCopyLease {
    ComPtr<ID3D12Resource> color;
    ComPtr<ID3D12Resource> hudless;
    ComPtr<ID3D12Resource> mv;
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12Fence> ready;
    ComPtr<ID3D12Fence> retired;
    ComPtr<ID3D12Fence> auxReady;
    ComPtr<ID3D12Fence> auxRetired;
};
VkBCopyLease vkBLeases[ARRAYSIZE(g_xqCl)];

bool VkBColorSupported(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE space) {
    switch (space) {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
        return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
        return format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        return format == DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return false;
    }
}

void VkBFail(const char* stage, HRESULT hr) {
    vkBFailed = true;
    g_vkBVisible.store(false, std::memory_order_release);
    BformPresentShow(false);
    Log("VK-B: %s failed hr=0x%08lX", stage, static_cast<unsigned long>(hr));
}

void VkBPollLocked() {
    const UINT64 completed = g_xqFe2->GetCompletedValue();
    if (completed == UINT64_MAX) {
        VkBFail("cross-adapter producer fence", DXGI_ERROR_DEVICE_REMOVED);
        return;
    }
    for (size_t i = 0; i < ARRAYSIZE(vkBLeases); ++i) {
        if (g_xqFvUsed[i] <= completed) vkBLeases[i] = {};
    }
    if (completed <= vkBLastWake || !g_vkBVisible.load(std::memory_order_acquire)) return;
    vkBLastWake = completed;
    {
        std::lock_guard lock(g_worker.m);
        g_worker.inIndex = 0;
        g_worker.inFrame = g_frame;
        g_worker.f9Dispatch = g_frame;
        g_worker.hasIn = true;
    }
    g_worker.cv.notify_one();
}

static void VkWorkerResumeLocked();

static bool VkWorkerPauseLocked() {
    if (!vkWorkerInitDone || !vkWorkerThread) return true;
    {
        std::unique_lock<std::mutex> lock(g_worker.m);
        if (g_worker.exited || g_worker.quit) {
            Log("VK-WORKER: pause unavailable (worker exited or stopping)");
            return false;
        }
        g_worker.pauseReq = true;
        if (g_vkWakeEv) SetEvent(g_vkWakeEv);
        g_worker.cv.notify_all();
        const bool stopped = g_worker.pausedCv.wait_for(lock, std::chrono::milliseconds(8000),
            [] { return g_worker.pausedAck || g_worker.exited || g_worker.quit; });
        if (!stopped || g_worker.exited || g_worker.quit) {
            g_worker.pauseReq = false;
            g_worker.cv.notify_all();
            Log("VK-WORKER: pause failed (timeout=%d exited=%d quit=%d)",
                !stopped, g_worker.exited, g_worker.quit);
            return false;
        }
    }
    if (!VkDrainQueue(g_worker.q.Get(), g_worker.fe.Get(), g_worker.fv)) {
        Log("VK-WORKER: pause could not drain worker fence=%llu",
            (unsigned long long)g_worker.fv);
        VkWorkerResumeLocked();
        return false;
    }
    return true;
}

static void VkWorkerResumeLocked() {
    if (!vkWorkerInitDone) return;
    {
        std::lock_guard<std::mutex> lk(g_worker.m);
        g_worker.pauseReq = false;
    }
    g_worker.cv.notify_all();
}

static void ApplyAutoNoCrashWatch() {
    char forceWatch[8] = {};
    if (!GetEnvironmentVariableA("NR_CRASH_WATCH", forceWatch, sizeof(forceWatch)) || forceWatch[0] != '1') {
        SetEnvironmentVariableW(L"NR_NO_CRASH_WATCH", L"1");
    }
}

static bool VkEnsureUnifiedWorker(ID3D12Device* render, ID3D12Device* worker, UINT wantNetW, UINT wantNetH) {
    if (vkWorkerInitDone) {
        if (g_dev.Get() != render || g_worker.dev.Get() != worker) return false;
        if (wantNetW >= 64 && wantNetH >= 64 && (!g_vkNetResourcesValid || kNetW != wantNetW || kNetH != wantNetH)) {
            if (!VkWorkerPauseLocked()) return false;
            const bool ok = VkWorkerEnsureNetDims(wantNetW, wantNetH, vkBSampleColor.Get());
            VkWorkerResumeLocked();
            return ok;
        }
        return true;
    }
    if (g_worker.quit) return false;
    ApplyAutoNoCrashWatch();
    EnsureStartupSavedParamsLoaded();
    if (wantNetW >= 64 && wantNetH >= 64) {
        kNetW = wantNetW;
        kNetH = wantNetH;
    }
    g_dev = render;
    g_vkExternalWorkerDevice = worker;
    const bool initialized = WorkerInit(render);
    g_vkExternalWorkerDevice = nullptr;
    if (!initialized) return false;
    g_vkNetResourcesValid = true;
    g_worker.quit = false;
    g_worker.exited = false;
    g_worker.pauseReq = false;
    HMODULE pinnedWorker = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&VkEnsureUnifiedWorker), &pinnedWorker)) return false;
    vkWorkerThread = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { WorkerMain(); return 0; }, nullptr, 0, nullptr);
    if (!vkWorkerThread) return false;
    vkWorkerInitDone = true;
    return true;
}

static void VkApplyModeLocked(bool nrEnabled, const char* tag) {
    vkSelectedNr = nrEnabled;
    g_nrOn = nrEnabled;
    g_bformStage = 6;
    InterlockedExchange(&g_r28Mode, 2);
    {
        std::lock_guard<std::mutex> lk(g_worker.m);
        g_worker.hasIn = false;
    }
    R28BumpEpoch(tag ? tag : "vulkanSelectB");
    g_vkBVisible.store(nrEnabled, std::memory_order_release);
    if (!nrEnabled) BformPresentShow(false);
    g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
}
} // namespace

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanBStartWithDevices(
    ID3D12Device* render, ID3D12Device* worker, ID3D12Resource* sample, HWND window, DXGI_COLOR_SPACE_TYPE colorSpace) {
    if (!render || !worker || !sample || !IsWindow(window)) return E_INVALIDARG;
    std::lock_guard lockB(vkBControl);
    if (vkBFailed) return E_FAIL;
    const auto desc = sample->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !desc.Width || !desc.Height ||
        desc.Width > UINT_MAX || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
        desc.SampleDesc.Count != 1 || !VkBColorSupported(desc.Format, colorSpace)) return DXGI_ERROR_UNSUPPORTED;
    if (vkBStarted) {
        return (g_gameHwnd == window && g_dev.Get() == render && g_worker.dev.Get() == worker && g_upFmtC == desc.Format &&
                g_upW == desc.Width && g_upH == desc.Height &&
                g_scColorSpace.load(std::memory_order_relaxed) == static_cast<int>(colorSpace)) ?
            S_OK : DXGI_ERROR_INVALID_CALL;
    }

    if (!vkBLoaderRef && !GetModuleHandleExW(0, L"vulkan-1.dll", &vkBLoaderRef)) {
        VkBFail("retain Vulkan loader", HRESULT_FROM_WIN32(GetLastError()));
        return E_FAIL;
    }
    const UINT refW = g_cw ? g_cw : static_cast<UINT>(desc.Width);
    const UINT refH = g_ch ? g_ch : desc.Height;
    UINT wantNetW = 0, wantNetH = 0;
    ComputeNetDims((int)g_nrScaleMode, refW, refH, wantNetW, wantNetH);
    const bool workerWasUp = vkWorkerInitDone;
    if (!VkEnsureUnifiedWorker(render, worker, workerWasUp ? 0u : wantNetW, workerWasUp ? 0u : wantNetH)) {
        VkBFail("initialize neural worker", E_FAIL);
        return E_FAIL;
    }

    if (!VkWorkerPauseLocked()) return E_FAIL;
    if (workerWasUp && (!g_vkNetResourcesValid || kNetW != wantNetW || kNetH != wantNetH)) {
        if (!VkWorkerEnsureNetDims(wantNetW, wantNetH, vkBSampleColor.Get())) {
            VkWorkerResumeLocked();
            return E_FAIL;
        }
    }

    g_dev = render;
    g_gameHwnd = window;
    g_outW = static_cast<UINT>(desc.Width);
    g_outH = desc.Height;
    if (!g_cw || !g_ch) {
        g_cw = g_outW;
        g_ch = g_outH;
    }
    g_cfmt = desc.Format;
    g_vkBComposeFence.store(0, std::memory_order_release);
    g_vkBPresented.store(0, std::memory_order_release);
    AmdNrSetSwapChainHdrInfo(desc.Format, colorSpace,
        colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
        colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    if (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
        colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
        float whiteNits = 0.0f;
        HMONITOR mon = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfoW(mon, &mi)) {
            whiteNits = TwoRadeonNrQueryWindowsSdrWhiteByDevice(mi.szDevice);
        }
        g_scWindowsWhiteNits.store(whiteNits, std::memory_order_relaxed);
    } else {
        g_scWindowsWhiteNits.store(0.0f, std::memory_order_relaxed);
    }

    {
        char stageCfg[64] = {};
        if (GetEnvironmentVariableA("TWO_RADEON_NR_VKB_STAGE", stageCfg, sizeof(stageCfg)) &&
            _stricmp(stageCfg, "no_ngx") == 0) {
            Log("VK-B: stage=no_ngx (skipping dlssnr_core load)");
        }
    }

    if (!VkInitBResources(render, sample)) {
        VkWorkerResumeLocked();
        VkBFail("start BformInit", E_FAIL);
        return E_FAIL;
    }
    if (!XferEnsure()) {
        VkWorkerResumeLocked();
        VkBFail("start XferEnsure", E_FAIL);
        return E_FAIL;
    }
    g_bbFe = g_xqFe2;
    vkBSampleColor = sample;
    vkBStarted = true;
    R28BumpEpoch("vkBSwapchain");
    g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
    vkBLastWake = g_xqFe2->GetCompletedValue();
    VkApplyModeLocked(true, "vulkanBStart");
    if (!g_worker.xferFe && g_xqShare &&
        FAILED(g_worker.dev->OpenSharedHandle(g_xqShare, IID_PPV_ARGS(&g_worker.xferFe)))) {
        VkWorkerResumeLocked();
        VkBFail("open B producer fence", E_FAIL);
        return E_FAIL;
    }
    VkWorkerResumeLocked();
    Log("VK-B: R28 source ready %ux%u fmt=%d colorSpace=%d (MV %ux%u / Depth %ux%u reserved, net=%ux%u)",
        g_upW, g_upH, static_cast<int>(g_upFmtC), static_cast<int>(colorSpace),
        g_upMw, g_upMh, g_upDw, g_upDh, kNetW, kNetH);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanBSubmit(const TwoRadeonNrVulkanBInput* input) {
    if (!input || !input->color || !input->ready || !input->retired ||
        !input->readyValue || !input->retiredValue || input->ready == input->retired || input->frame < 1) {
        return E_INVALIDARG;
    }
    std::lock_guard lock(vkBControl);
    if (!g_vkNetResourcesValid || !vkSelectedNr) return S_FALSE;
    if (g_hardFail) return E_FAIL;
    if (vkBFailed) return E_FAIL;
    if (!vkBStarted || !g_vkBVisible.load(std::memory_order_acquire)) return S_FALSE;
    VkBPollLocked();
    if (vkBFailed) return E_FAIL;

    const auto desc = input->color->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != g_upW || desc.Height != g_upH ||
        desc.MipLevels != 1 || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 ||
        desc.Format != g_upFmtC) return E_INVALIDARG;

    if (input->size >= offsetof(TwoRadeonNrVulkanBInput, windowsWhiteNits) + sizeof(float)) {
        const bool outHdr = (input->colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                             input->colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        AmdNrSetSwapChainHdrInfo(0, input->colorSpace, outHdr ? 1u : 0u);
        g_scWindowsWhiteNits.store(input->windowsWhiteNits, std::memory_order_relaxed);
    }
    if (g_bformReady && BformResolveInputHdrMode() != g_bHdrMode) {
        const int wantHdr = BformResolveInputHdrMode();
        Log("VK-B: HDR 模式变更 %d -> %d，重置并重建 B 资源", (int)g_bHdrMode, wantHdr);
        if (!VkWorkerPauseLocked()) {
            VkBFail("pause worker for HDR rebuild", E_FAIL);
            return E_FAIL;
        }
        BformPresentShow(false);
        if (!VkDrain(g_xqFe2.Get(), g_xqFv2) || !BformResetWorkerResources()) {
            VkWorkerResumeLocked();
            VkBFail("drain during HDR rebuild", E_FAIL);
            return E_FAIL;
        }
        for (auto& lease : vkBLeases) lease = {};
        g_bformReady = false;
        if (!vkBSampleColor || !VkInitBResources(g_dev.Get(), vkBSampleColor.Get())) {
            VkWorkerResumeLocked();
            VkBFail("rebuild B resources after HDR change", E_FAIL);
            return E_FAIL;
        }
        R28BumpEpoch("vkBHdrRebuild");
        g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
        VkWorkerResumeLocked();
    }

    if (input->flags & TWO_RADEON_NR_VK_FLAG_METADATA_VALID)
        g_depthInverted.store((input->flags & TWO_RADEON_NR_VK_FLAG_DEPTH_INVERTED) != 0, std::memory_order_relaxed);
    if (input->flags & TWO_RADEON_NR_VK_FLAG_RESET_HISTORY) {
        R28BumpEpoch("vkBGuideReset");
        g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
    }

    const UINT64 completed = g_xqFe2->GetCompletedValue();
    size_t batch = 0;
    while (batch < ARRAYSIZE(g_xqCl) && g_xqFvUsed[batch] > completed) ++batch;
    if (batch == ARRAYSIZE(g_xqCl)) {
        InterlockedIncrement(&g_r28CntDropFull);
        return S_FALSE;
    }

    R28UnsubmittedClaim claim;
    claim.slot = R28Claim(input->frame, &claim.gate);
    if (claim.slot < 0) return S_FALSE;
    g_frame = input->frame;

    bool copyMv = false;
    if (input->mv && g_upMw && g_upMh) {
        const auto md = input->mv->GetDesc();
        copyMv = (md.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && md.Width == g_upMw &&
                  md.Height == g_upMh && md.MipLevels == 1 && md.DepthOrArraySize == 1 &&
                  md.SampleDesc.Count == 1 && md.Format == g_upFmtM);
    }
    bool copyDep = false;
    if (input->depth && g_upDw && g_upDh) {
        const auto dd = input->depth->GetDesc();
        copyDep = (dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dd.Width == g_upDw &&
                   dd.Height == g_upDh && dd.MipLevels == 1 && dd.DepthOrArraySize == 1 &&
                   dd.SampleDesc.Count == 1 && dd.Format == g_upFmtD);
    }

    bool copyHudless = false;
    ID3D12Resource* inHudless = (input->size >= offsetof(TwoRadeonNrVulkanBInput, hudless) + sizeof(ID3D12Resource*))
        ? input->hudless : nullptr;
    if (inHudless && g_hudProtectMode.load(std::memory_order_relaxed) != 0) {
        const auto hd = inHudless->GetDesc();
        if (hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && hd.Width == g_upW && hd.Height == g_upH &&
            hd.MipLevels == 1 && hd.DepthOrArraySize == 1 && hd.SampleDesc.Count == 1 &&
            hd.Format == g_upFmtC && BformEnsureHudlessXfer()) {
            copyHudless = true;
        }
    }

    ID3D12GraphicsCommandList* list = g_xqCl[batch].Get();
    HRESULT hr = g_xqAl[batch]->Reset();
    if (SUCCEEDED(hr)) hr = list->Reset(g_xqAl[batch].Get(), nullptr);
    if (FAILED(hr)) {
        VkBFail("reset R28 copy command list", hr);
        return hr;
    }

    {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = input->color;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = g_upBuf.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = static_cast<UINT64>(claim.slot) * g_upSlotBytes + g_upOffC;
        dst.PlacedFootprint.Footprint = {g_upFmtC, g_upW, g_upH, 1, g_upPitchC};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (copyHudless) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = inHudless;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = g_upHudBuf.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = static_cast<UINT64>(claim.slot) * g_upHudSlotBytes;
        dst.PlacedFootprint.Footprint = {g_upFmtC, g_upW, g_upH, 1, g_upPitchC};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (copyMv) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = input->mv;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = g_upBuf.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = static_cast<UINT64>(claim.slot) * g_upSlotBytes + g_upOffM;
        dst.PlacedFootprint.Footprint = {g_upFmtM, g_upMw, g_upMh, 1, g_upPitchM};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (copyDep) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = input->depth;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = g_upBuf.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = static_cast<UINT64>(claim.slot) * g_upSlotBytes + g_upOffD;
        dst.PlacedFootprint.Footprint = {g_upFmtD, g_upDw, g_upDh, 1, g_upPitchD};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }

    const UINT64 slotBase = UINT64(claim.slot) * g_upSlotBytes;
    if (!copyMv && g_upMw && g_upMh)
        list->CopyBufferRegion(g_upBuf.Get(), slotBase + g_upOffM, vkBNeutralUpload.Get(), 0,
                               UINT64(g_upPitchM) * g_upMh);
    if (!copyDep && g_upDw && g_upDh) {
        const UINT64 bytes = UINT64(g_upPitchD) * g_upDh;
        const bool inverted = g_depthInverted.load(std::memory_order_relaxed);
        list->CopyBufferRegion(g_upBuf.Get(), slotBase + g_upOffD, vkBNeutralUpload.Get(),
                               vkBNeutralDepthOffset + (inverted ? 0 : bytes), bytes);
    }
    hr = list->Close();
    if (SUCCEEDED(hr)) hr = g_xqQ->Wait(input->ready, input->readyValue);
    if (SUCCEEDED(hr) && input->auxReady && input->auxReadyValue) {
        hr = g_xqQ->Wait(input->auxReady, input->auxReadyValue);
    }
    if (FAILED(hr)) {
        VkBFail("queue R28 copy", hr);
        return hr;
    }

    auto& lease = vkBLeases[batch];
    lease.color = input->color;
    lease.hudless = copyHudless ? inHudless : nullptr;
    lease.mv = copyMv ? input->mv : nullptr;
    lease.depth = copyDep ? input->depth : nullptr;
    lease.ready = input->ready;
    lease.retired = input->retired;
    lease.auxReady = input->auxReady;
    lease.auxRetired = input->auxRetired;
    const int slot = claim.slot;
    g_r28[slot].guideMvScale = copyMv ? AdapterFloat2{input->mvScaleX / float(kNetW),
                                                                   input->mvScaleY / float(kNetH)}
                                                : AdapterFloat2{};
    g_r28[slot].mvOk = copyMv ? 1 : 0;
    g_r28[slot].depOk = copyDep ? 1 : 0;
    g_r28[slot].hudlessOk = copyHudless ? 1 : 0;
    g_r28[slot].uiOk = (copyHudless && (input->flags & TWO_RADEON_NR_VK_FLAG_HUD_ALPHA_MASK)) ? 1u : 0u;
    if (copyHudless) {
        static bool s_loggedVkHudless = false;
        if (!s_loggedVkHudless) {
            s_loggedVkHudless = true;
            Log("VK-B: 首帧无HUD底图已跨卡入槽 slot=%d frame=%d (%ux%u fmt=%d)",
                slot, input->frame, g_upW, g_upH, static_cast<int>(g_upFmtC));
        }
    }
    const UINT64 producer = ++g_xqFv2;
    g_r28[slot].bvProducer = producer;
    g_xqFvUsed[batch] = producer;
    claim.slot = -1;
    ID3D12CommandList* lists[] = {list};
    g_xqQ->ExecuteCommandLists(1, lists);

    hr = g_xqQ->Signal(input->retired, input->retiredValue);
    if (SUCCEEDED(hr) && input->auxRetired && input->auxRetiredValue) {
        hr = g_xqQ->Signal(input->auxRetired, input->auxRetiredValue);
    }
    if (SUCCEEDED(hr)) hr = g_xqQ->Signal(g_xqFe2.Get(), producer);
    if (FAILED(hr)) {
        R28Seal(slot, producer);
        VkBFail("signal R28 copy", hr);
        return hr;
    }

    g_slotReadyFv[slot] = producer;
    UiPublishSlot(slot, input->frame, nullptr, producer, input->jitterX, input->jitterY);
    R28PublishReady(slot, producer);
    if (input->frame <= 3 || input->frame % 300 == 0) {
        Log("VK-B: source=%d slot=%d producer=%llu mv=%s depth=%s auxWait=%llu", input->frame, slot,
            static_cast<unsigned long long>(producer), copyMv ? "real" : "zero", copyDep ? "real" : "absent",
            static_cast<unsigned long long>(input->auxReadyValue));
    }
    VkBPollLocked();
    if (g_vkBVisible.load(std::memory_order_acquire)) {
        QueueWorkerFrame(input->frame, slot);
    }
    return S_OK;
}

extern "C" __declspec(dllexport) void TwoRadeonNrVulkanBPoll() {
    std::lock_guard lock(vkBControl);
    if (vkBStarted && !vkBFailed) VkBPollLocked();
}

extern "C" __declspec(dllexport) void TwoRadeonNrVulkanBSetVisible(BOOL visible) {
    std::lock_guard lock(vkBControl);
    if (!vkBStarted || vkBFailed) return;
    visible = visible && vkSelectedNr;
    const bool previous = g_vkBVisible.exchange(visible != FALSE, std::memory_order_acq_rel);
    if (previous == (visible != FALSE)) return;
    R28BumpEpoch(visible ? "vulkanBResume" : "vulkanBSuspend");
    if (!visible) {
        g_vkBLastFreshPresent.store(0, std::memory_order_release);
        BformPresentShow(false);
    }
}

extern "C" __declspec(dllexport) void TwoRadeonNrVulkanBSetPresentAllowed(BOOL allowed) {
    const HWND window = g_gameHwnd;
    const bool visible = !window || (IsWindowVisible(window) && !IsIconic(window));
    const bool focused = allowed != FALSE;
    const bool keepOverlay = g_keepBOverlayUnfocused.load(std::memory_order_relaxed);
    const bool enabled = visible && (focused || keepOverlay);
    const unsigned windowState = unsigned(focused) | unsigned(visible) << 1 | unsigned(keepOverlay) << 2;
    static std::atomic<unsigned> lastWindowState{~0u};
    const unsigned previousWindow = lastWindowState.exchange(windowState, std::memory_order_relaxed);
    if (previousWindow != windowState) {
        Log("VK-B: overlay permission=%d focus=%d visible=%d keep_unfocused=%d",
            enabled, focused, visible, keepOverlay);
    }
    const bool refocused = windowState == 7 && previousWindow == 6;
    const ULONGLONG now = GetTickCount64();
    ULONGLONG lastFresh = g_vkBLastFreshPresent.load(std::memory_order_acquire);
    const bool stalled = enabled && lastFresh && now > lastFresh && now - lastFresh >= 750 &&
        g_vkBLastFreshPresent.compare_exchange_strong(lastFresh, 0, std::memory_order_acq_rel);
    UINT64 gate = g_vkBPresentGate.load(std::memory_order_acquire);
    do {
        if ((gate & 1u) == static_cast<UINT64>(enabled) && !refocused && !stalled) return;
    } while (!g_vkBPresentGate.compare_exchange_weak(
        gate, ((gate + 2) & ~UINT64(1)) | static_cast<UINT64>(enabled),
        std::memory_order_acq_rel, std::memory_order_acquire));
    if (stalled) {
        Log("VK-B: stale overlay tick=%llu age_ms=%llu compose=%llu accepted=%llu focus=%d",
            now, now - lastFresh, g_vkBComposeFence.load(std::memory_order_acquire),
            g_vkBPresented.load(std::memory_order_relaxed), focused);
    }
    if (refocused || stalled) R28BumpEpoch(refocused ? "vkBRefocus" : "vkBStalled");
    if (!enabled || refocused || stalled) BformPresentShow(false);
}

extern "C" __declspec(dllexport) UINT64 TwoRadeonNrVulkanBPresented() {
    return g_vkBPresented.load(std::memory_order_acquire);
}

extern "C" __declspec(dllexport) UINT64 TwoRadeonNrVulkanBCompletedComposition() {
    const UINT64 latest = g_vkBComposeFence.load(std::memory_order_acquire);
    if (!latest || !g_worker.fe) return 0;
    const UINT64 completed = g_worker.fe->GetCompletedValue();
    return completed != UINT64_MAX && completed >= latest ? latest : 0;
}

static HRESULT VkShutdownAllLocked() {
    if (!vkWorkerInitDone) return S_FALSE;
    g_vkBVisible.store(false, std::memory_order_release);
    BformPresentShow(false);
    if (!VkWorkerPauseLocked()) return E_FAIL;
    if (!VkDrain(g_xqFe2.Get(), g_xqFv2) || !BformResetWorkerResources()) {
        VkBFail("drain during Vulkan shutdown", E_FAIL);
        VkWorkerResumeLocked();
        return E_FAIL;
    }
    for (auto& lease : vkBLeases) lease = {};
    R28BumpEpoch("vkRelease");
    vkBNeutralUpload.Reset();
    vkBSampleColor.Reset();
    vkBStarted = false;
    vkBLastWake = 0;
    g_bformReady = false;
    g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanShutdownAll() {
    std::lock_guard lockB(vkBControl);
    return VkShutdownAllLocked();
}

extern "C" HRESULT TwoRadeonNrVulkanFinalize() {
    std::lock_guard lockB(vkBControl);
    if (!vkWorkerInitDone) return S_FALSE;
    const auto parked = VkShutdownAllLocked();
    if (FAILED(parked)) return parked;
    {
        std::lock_guard lock(g_worker.m);
        g_worker.quit = true;
        g_worker.pauseReq = false;
    }
    if (g_vkWakeEv) SetEvent(g_vkWakeEv);
    g_worker.cv.notify_all();
    if (WaitForSingleObject(vkWorkerThread, 2000) != WAIT_OBJECT_0) return E_FAIL;
    CloseHandle(vkWorkerThread);
    vkWorkerThread = nullptr;
    if (g_vkXferWaitEv) { CloseHandle(g_vkXferWaitEv); g_vkXferWaitEv = nullptr; }
    if (g_vkWakeEv) { CloseHandle(g_vkWakeEv); g_vkWakeEv = nullptr; }
    g_worker.cl.Reset();
    for (auto& batch : g_worker.ngx) {
        batch.cl.Reset();
        batch.al.Reset();
        batch.lastFv = 0;
    }
    // Match DX12 baseline: do NOT call NgxBackendShutdown() before process exit;
    // dlssnr_core.dll's MinGW DLL_PROCESS_DETACH static destructors crash in msvcrt.dll
    // if Shutdown1 has already torn down its session while the DLL remains mapped.
    vkWorkerInitDone = false;
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanSelectMode(BOOL nrEnabled, UINT netW, UINT netH) {
    std::lock_guard lockB(vkBControl);
    if (!vkWorkerInitDone) {
        g_nrOn = (nrEnabled != FALSE);
        g_vkBVisible.store(false, std::memory_order_release);
        return S_FALSE;
    }
    const bool sameShape = (!netW && !netH) || (netW == kNetW && netH == kNetH);
    if (sameShape && g_vkNetResourcesValid) {
        const bool enabled = nrEnabled != FALSE;
        if (vkSelectedNr != enabled) {
            vkSelectedNr = enabled;
            g_nrOn = enabled;
            R28BumpEpoch(enabled ? "vkNrEnable" : "vkNrDisable");
            g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
            g_vkBVisible.store(enabled, std::memory_order_release);
            if (!enabled) BformPresentShow(false);
        }
        return S_OK;
    }
    if (!VkWorkerPauseLocked()) return E_FAIL;
    if (vkBStarted && !VkDrainQueue(g_xqQ.Get(), g_xqFe2.Get(), g_xqFv2)) {
        VkBFail("drain during Vulkan mode switch", E_FAIL);
        VkWorkerResumeLocked();
        return E_FAIL;
    }
    vkBFailed = false;
    for (auto& lease : vkBLeases) lease = {};
    if (netW >= 64 && netH >= 64 && !VkWorkerEnsureNetDims(netW, netH, vkBSampleColor.Get())) {
        VkWorkerResumeLocked();
        return E_FAIL;
    }
    VkApplyModeLocked(nrEnabled != FALSE, "vulkanSelectB");
    VkWorkerResumeLocked();
    Log("VK-MODE: select=B nr=%s net=%ux%u (bReady=%d)",
        nrEnabled ? "ON" : "OFF", kNetW, kNetH, vkBStarted ? 1 : 0);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanGetNetDims(UINT refW, UINT refH, UINT* outW, UINT* outH) {
    if (!outW || !outH) return E_INVALIDARG;
    UINT w = 0, h = 0;
    ComputeNetDims((int)g_nrScaleMode, refW, refH, w, h);
    *outW = w;
    *outH = h;
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanBStop() {
    std::lock_guard lockB(vkBControl);
    if (!vkBStarted) return S_FALSE;
    return VkShutdownAllLocked();
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanGetParams(TwoRadeonNrVulkanRuntimeParams* out) {
    if (!out || out->size < sizeof(TwoRadeonNrVulkanRuntimeParams)) return E_INVALIDARG;
    FillRuntimeParamsPod(out);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT TwoRadeonNrVulkanSetParams(const TwoRadeonNrVulkanRuntimeParams* in) {
    if (!in || in->size < sizeof(TwoRadeonNrVulkanRuntimeParams)) return E_INVALIDARG;
    g_nrOn = (in->nrEnabled != 0);
    ApplyRuntimeParamsPod(in);
    return S_OK;
}

namespace {
struct VkExtentContracts {
    RenderExtentContract render, allocation;
};
std::mutex vkExtentMutex;
std::unordered_map<void*, VkExtentContracts> vkExtentByContext;
}

extern "C" HRESULT TwoRadeonNrVulkanApplyRenderExtent(void* ctx, UINT rw, UINT rh, UINT aw, UINT ah,
                                                 BOOL settingsChanged, TwoRadeonNrVulkanExtent* out) {
    if (!ctx || !rw || !rh || !aw || !ah || !out) return E_INVALIDARG;
    std::lock_guard lock(vkExtentMutex);
    auto& contracts = vkExtentByContext[ctx];
    const UINT previousW = contracts.render.applied_w, previousH = contracts.render.applied_h;
    const auto render = ApplyRenderExtent(contracts.render, rw, rh, settingsChanged != FALSE);
    const auto allocation = ApplyRenderExtent(contracts.allocation, aw, ah, settingsChanged != FALSE);
    const bool logicalChanged = previousW && (render.width != previousW || render.height != previousH);
    const bool physicalPending = allocation.width != aw || allocation.height != ah;
    *out = {render.width, render.height, allocation.width, allocation.height, physicalPending, logicalChanged};
    if (logicalChanged && !physicalPending) g_vkModeResetSeq.fetch_add(1, std::memory_order_release);
    return S_OK;
}

extern "C" void TwoRadeonNrVulkanForgetRenderExtent(void* ctx) {
    std::lock_guard lock(vkExtentMutex);
    vkExtentByContext.erase(ctx);
}
