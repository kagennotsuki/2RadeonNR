#pragma once
#include "pbz_fg_diag.h"
// 2RadeonNR B-Form Official XeSS-FG SwapChain Engine & Continuity-Only Auto FPS Cap.
// Architecture:
//   1. Complete official Intel xefgSwapChain (CreateSwapChainForHwnd, FLIP_DISCARD) + libxell.dll
//      + non-invasive 2x..6x unlock + woken-up Intel official scheduler (XeFGPacing, GPL-3.0).
//   2. WaveMatrix + NetworkPort acceleration (wrapped on internal xefgD3D12Execute via MinHook);
//      NVIDIA uses verified 16x32x8 matrices, dot products or the official shaders.
//   3. Manual FPS cap + Continuity-Only Closed-Loop Auto FPS Cap (monitors ONLY whether real frames
//      fed to XeFG are continuous, strictly filtering out fake discontinuities).
//   4. 9-frame median of primary GPU source arrival period fed into frameRenderTime.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "MinHook.h"
#include "nr_identity.h"

#include "xefg/XeFG.h"
#include "xefg/XeFGPacing.h"
#include "xefg/Plugin.h"
#include "xefg/WaveMatrix.h"
#include "xefg/NetworkPort.h"
#include "xefg/RealVendor.h"
#include "xefg/Timing.h"

namespace TwoRadeonXeFgBridge {
    using LogCallback = void (*)(const char* msg);
    void SetLogCallback(LogCallback cb);
    void WriteProbe(const char* line);
}

#include "xefg/inc/xess_fg/xefg_swapchain.h"
#include "xefg/inc/xess_fg/xefg_swapchain_d3d12.h"
#include "xefg/inc/xell/xell.h"
#include "xefg/inc/xell/xell_d3d12.h"

namespace TwoRadeonXeFg {

using Microsoft::WRL::ComPtr;

inline int64_t QpcFreq() {
    static const int64_t f = [] {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? li.QuadPart : 10000000LL;
    }();
    return f;
}

inline int64_t NowQpc() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline double QpcToSec(int64_t qpc) {
    return (double)qpc / (double)QpcFreq();
}

inline double NowSec() {
    return QpcToSec(NowQpc());
}

enum class StatusCode : int {
    Idle = 0,
    Active,
    Bypassed1x,
    MissingDll,
    ScrgbGated,
    InitFailed,
};

// 9-frame median filter of primary GPU's true source arrival period (ms),
// preventing pacing-wait feedback self-lock in Intel's internal scheduler.
class SourcePeriodFilter {
public:
    static constexpr int kWin = 9;

    void Reset() {
        lastQpc_ = 0;
        count_ = 0;
        pos_ = 0;
        medianMs_ = 16.667f;
    }

    // Returns median source frame period in milliseconds.
    float Observe(int64_t srcArrivalQpc, bool discontinuity) {
        if (srcArrivalQpc <= 0) return medianMs_;
        if (discontinuity || lastQpc_ <= 0) {
            lastQpc_ = srcArrivalQpc;
            return medianMs_;
        }
        const double dtMs = (double)(srcArrivalQpc - lastQpc_) * 1000.0 / (double)QpcFreq();
        lastQpc_ = srcArrivalQpc;
        // Ignore pauses/stalls (>= 250 ms) or duplicate timestamps (< 1 ms)
        if (dtMs >= 1.0 && dtMs < 250.0) {
            ring_[pos_] = (float)dtMs;
            pos_ = (pos_ + 1) % kWin;
            if (count_ < kWin) ++count_;
            float tmp[kWin];
            for (int i = 0; i < count_; ++i) tmp[i] = ring_[i];
            std::sort(tmp, tmp + count_);
            medianMs_ = std::clamp(tmp[count_ / 2], 2.0f, 100.0f);
        }
        return medianMs_;
    }

    float MedianMs() const { return medianMs_; }
    double SourceFps() const { return (medianMs_ > 0.5f) ? (1000.0 / (double)medianMs_) : 0.0; }

private:
    int64_t lastQpc_ = 0;
    float ring_[kWin]{};
    int count_ = 0;
    int pos_ = 0;
    float medianMs_ = 16.667f;
};

// Internal hook bridge for wrapping unexported xefgD3D12Execute inside libxess_fg.dll
// with NetworkPort kernels & GPU timestamp timing.
namespace Detail {
using PfnInternalExec = xefgd_result_t(*)(xefgd_handle_t, ID3D12GraphicsCommandList*, const xefgd_exec_params_t*);

inline std::mutex g_hookMtx;
inline void* g_hookTarget = nullptr;
inline PfnInternalExec g_origExec = nullptr;
inline bool g_hookInstalled = false;

inline std::atomic<bool> g_hookActive{false};
inline std::atomic<int> g_hookPortPath{(int)WaveMatrix::Path::None};
inline std::atomic<bool> g_hookNativeAco{false};
inline std::atomic<bool> g_hookPaddedSplat{false};
inline std::atomic<ID3D12Device*> g_hookDev{nullptr};
inline std::mutex g_timerMtx;
inline GpuTimer g_hookTimer;

// The SDK may record asynchronously. Latest submission is a time marker, never a pair key.
inline std::atomic<uint64_t> g_probeSubmit{0};
inline bool FlowProbeEnabled() {
    static const bool enabled = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"NR_XEFG_FLOW_PROBE", value, 2) == 1 && value[0] == L'1';
    }();
    return enabled;
}

inline bool SampleSubmission(uint64_t seq) {
    return seq && (seq <= 256 || seq % 300 < 8);
}

inline xefgd_result_t HookedInternalExec(xefgd_handle_t ctx, ID3D12GraphicsCommandList* cl, const xefgd_exec_params_t* p) {
    if (!g_hookActive.load(std::memory_order_acquire) || !cl || !p) {
        return g_origExec(ctx, cl, p);
    }
    const auto path = static_cast<WaveMatrix::Path>(g_hookPortPath.load(std::memory_order_relaxed));
    const bool nativeAco = g_hookNativeAco.load(std::memory_order_relaxed);
    const bool padded = g_hookPaddedSplat.load(std::memory_order_relaxed);
    ID3D12Device* dev = g_hookDev.load(std::memory_order_acquire);

    if (p->firstFrameIndex == 0) Timing::RealFrame();
    const uint64_t latest = FlowProbeEnabled() ? g_probeSubmit.load(std::memory_order_acquire) : 0;
    const bool sample = SampleSubmission(latest);
    const uint64_t cycle = sample ? Timing::CurrentFrame() : 0;
    NetworkPort::DispatchProbe probe;
    if (sample) {
        probe.cycle = cycle;
        probe.first = p->firstFrameIndex;
        probe.total = p->numInterpolatedFrames;
        probe.timer = Timing::BeginStages(cl, latest, cycle, probe.first);
    }
    const bool doTimer = (dev != nullptr && Timing::Wanted());
    if (doTimer) {
        std::lock_guard<std::mutex> lk(g_timerMtx);
        g_hookTimer.Begin(dev, cl);
    }
    if (path != WaveMatrix::Path::None) {
        NetworkPort::Begin(cl, path, 0.0f, {}, padded, sample ? &probe : nullptr, nativeAco);
    }
    const xefgd_result_t r = g_origExec(ctx, cl, p);
    if (path != WaveMatrix::Path::None) {
        NetworkPort::End();
    }
    if (doTimer) {
        std::lock_guard<std::mutex> lk(g_timerMtx);
        g_hookTimer.End(cl);
    }
    if (sample) {
        Timing::EndStages(probe.timer, r >= 0);
        char line[640];
        snprintf(line, sizeof(line),
            "XeFG-Flow exec cycle=%llu latest=%llu tid=%lu ctx=%p list=%p prev=%p next=%p depth=%p mv=%p "
            "outputs=%p reset=%u first=%u countRaw=%u num=%u rc=%d path=%d attached=%d seen=%u unknown=%u "
            "coarse=%u refine=%u up=%u fusion=%u portCoarse=%u portRefine=%u replayDispatch=%u sharedSkip=%u",
            cycle, latest, GetCurrentThreadId(), ctx, cl, p->prev.backBuffer.pResource, p->next.backBuffer.pResource,
            p->next.depth.pResource, p->next.motionVectors.pResource, p->ppOutputs, p->next.resetHistory,
            p->firstFrameIndex, p->frameCount, unsigned(p->numInterpolatedFrames), int(r), int(path),
            int(probe.attached), probe.seen, probe.unknown, probe.coarse, probe.refine, probe.up, probe.fusion,
            probe.coarsePorted, probe.refinePorted, probe.replayed, probe.skipped);
        TwoRadeonXeFgBridge::WriteProbe(line);
    }
    return r;
}

inline bool EnsureInternalExecHook(void* target) {
    if (!target) return false;
    std::lock_guard<std::mutex> lk(g_hookMtx);
    if (g_hookInstalled && g_hookTarget == target) return true;
    const MH_STATUS stInit = MH_Initialize();
    if (stInit != MH_OK && stInit != MH_ERROR_ALREADY_INITIALIZED) return false;
    if (g_hookInstalled && g_hookTarget && g_hookTarget != target) {
        MH_DisableHook(g_hookTarget);
        MH_RemoveHook(g_hookTarget);
        g_hookInstalled = false;
        g_hookTarget = nullptr;
        g_origExec = nullptr;
    }
    if (MH_CreateHook(target, reinterpret_cast<void*>(&HookedInternalExec),
                      reinterpret_cast<void**>(&g_origExec)) != MH_OK) {
        return false;
    }
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        g_origExec = nullptr;
        return false;
    }
    g_hookTarget = target;
    g_hookInstalled = true;
    return true;
}
} // namespace Detail

// Official Intel xefgSwapChain wrapper (owns xefg_swapchain_handle_t + xell_context_handle_t
// + woken-up XeFGPacing + optional WaveMatrix/NetworkPort hook).
class OfficialSwapChain {
public:
    using LogFn = void (*)(const char*);

    void SetLogger(LogFn fn) {
        logFn_ = fn;
        TwoRadeonXeFgBridge::SetLogCallback(fn);
        XeFGPacing::SetLogger(fn);
    }

    bool IsReady() const { return fgCtx_ != nullptr && xellCtx_ != nullptr; }
    bool IsEnabled() const { return enabled_; }
    uint32_t MaxSupportedInterp() const { return maxSupportedInterp_; }
    int ActiveMult() const { return enabled_ ? (int)(curNumInterp_ + 1) : 1; }
    StatusCode GetStatus() const { return status_.load(std::memory_order_relaxed); }
    bool IsNvidiaWorker() const { return nvidiaWorker_; }
    bool OfficialSchedulerAwake() const { return XeFGPacing::IsOfficialSchedulerActive(); }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    DXGI_FORMAT Format() const { return format_; }
    bool InvertedDepth() const { return invertedDepth_; }

    // Checks if user toggled WaveMatrix/NetworkPort options in menu (requires context rebuild).
    bool NeedsOptionRebuild() const {
        if (!IsReady()) return false;
        const auto wantWm = PickWaveMatrixPath();
        return (wantWm != activeWmPath_);
    }

    // Initializes official xefgSwapChain on `hwnd` using `queue` + `fac` and outputs proxy IDXGISwapChain3*.
    // NOTE: Caller owns `outSc3` and MUST release it BEFORE calling Shutdown().
    bool Init(ID3D12Device* dev,
              ID3D12CommandQueue* queue,
              IDXGIFactory2* fac,
              HWND hwnd,
              uint32_t width,
              uint32_t height,
              DXGI_FORMAT fmt,
              DXGI_COLOR_SPACE_TYPE cs,
              bool allowTearing,
              bool invertedDepth,
              bool isNvidia,
              ComPtr<IDXGISwapChain3>& outSc3,
              UINT& outResizeFlags,
              UINT& outBufCount) {
        Shutdown();
        outSc3.Reset();
        if (!dev || !queue || !fac || !hwnd || width < 64 || height < 64) {
            status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
            return false;
        }
        if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            EmitLog("XeFG: scRGB FP16 暂不支持官方 XeFG 交换链，自动保持 1x 直出");
            status_.store(StatusCode::ScrgbGated, std::memory_order_relaxed);
            return false;
        }

        PBZ_MARK("FG.load.begin");
        if (!XeFG::Load()) {
            EmitLog("XeFG: 未找到兼容的 libxess_fg.dll (需要 1.3.x)");
            status_.store(StatusCode::MissingDll, std::memory_order_relaxed);
            return false;
        }
        PBZ_MARK("FG.load.end bind.begin");
        HMODULE fgMod = XeFG::Module();
        if (!fgMod || !BindFgExports(fgMod)) {
            EmitLog("XeFG: libxess_fg.dll 缺少官方 xefgSwapChain 导出函数");
            status_.store(StatusCode::MissingDll, std::memory_order_relaxed);
            return false;
        }
        PBZ_MARK("FG.bind.end XeLL.load.begin");
        if (!LoadAndBindXeLL()) {
            EmitLog("XeFG: 未找到兼容的 libxell.dll（官方 XeFG 交换链必需）");
            status_.store(StatusCode::MissingDll, std::memory_order_relaxed);
            return false;
        }

        // Create XeLL context; minimumIntervalUs MUST be 0 on secondary GPU!
        // (Non-zero minimumIntervalUs makes XeLL+XeFG divide source FPS by multiplier.)
        PBZ_MARK("XeLL.load.end context.begin");
        xell_result_t lr = xell_.createContext(dev, &xellCtx_);
        PBZ_MARK("XeLL.context.end rc=%d",int(lr));
        if (lr != XELL_RESULT_SUCCESS || !xellCtx_) {
            EmitLog("XeFG: xellD3D12CreateContext 失败 (%d)", (int)lr);
            status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
            return false;
        }
        xell_sleep_params_t sleepParams{};
        sleepParams.bLowLatencyMode = 1;
        sleepParams.minimumIntervalUs = 0;
        sleepParams.bLowLatencyBoost = 0;
        PBZ_MARK("XeLL.sleep.begin");
        xell_.setSleepMode(xellCtx_, &sleepParams);

        // Step 1 of non-invasive 2x..6x unlock: declare app version to AIL if exported
        PBZ_MARK("XeLL.sleep.end version.begin");
        xefg_swapchain_version_t ver{};
        if (fg_.getVersion && fg_.getVersion(&ver) == XEFG_SWAPCHAIN_RESULT_SUCCESS && fg_.ailSetAppVersion) {
            fg_.ailSetAppVersion(ver);
        }

        // Wake Intel's own internal software scheduler (0x21EE30 / 0x224B30) on 1.3.1.78
        PBZ_MARK("version.end pacing.install");
        XeFGPacing::Install(reinterpret_cast<uint8_t*>(fgMod));

        nvidiaWorker_ = isNvidia;
        PBZ_MARK("pacing.end wave.begin");
        const auto sup = WaveMatrix::Prepare(dev);
        Plugin::amdIntrinsics.store(!isNvidia && sup.amdIntrinsics ? Plugin::Xmx::Supported : Plugin::Xmx::Unsupported,
                                    std::memory_order_relaxed);
        Plugin::linAlg.store(sup.linAlg ? Plugin::Xmx::Supported : Plugin::Xmx::Unsupported,
                             std::memory_order_relaxed);
        dotSupport_ = sup.dots;
        activeWmPath_ = PickWaveMatrixPath();
        // Limit pipeline interception to our SDK calls, including retries on the alternate swap-chain path.
        auto initializeXeFg = [&](auto fn, auto... args) {
            const WaveMatrix::Scope waveMatrix(dev, activeWmPath_, width, height);
            return fn(args...);
        };
        EmitLog("XeFG: %s 副卡加速检测 amdWm=%d linAlg=%d shape=%d dot=%d activePath=%d netPort=%d",
                isNvidia ? "NVIDIA" : "AMD", int(sup.amdIntrinsics), int(sup.linAlg), int(WaveMatrix::LinAlg()),
                int(sup.dots.dots), int(activeWmPath_), int(Plugin::options.networkPort.load(std::memory_order_relaxed)));

        // Detect whether worker GPU is Intel (0x8086); all non-Intel GPUs (AMD and NVIDIA) require
        // OverrideModel(18) so libxess_fg.dll 1.3.1 does not remap default model 18 -> missing model 16 (-4)
        // when maxInterpolatedFrames > 1. Model 18 is Intel's official generic DP4a network (no AMD intrinsics).
        bool isIntelGpu = false;
        if (!isNvidia) {
            const auto trueIds = NrIdentity::queryDeviceIds(dev->GetAdapterLuid());
            if (trueIds.known) {
                isIntelGpu = (trueIds.vendorId == 0x8086u);
            } else {
                ComPtr<IDXGIFactory4> facLuid;
                ComPtr<IDXGIAdapter1> adLuid;
                if (SUCCEEDED(fac->QueryInterface(IID_PPV_ARGS(&facLuid))) && facLuid &&
                    SUCCEEDED(facLuid->EnumAdapterByLuid(dev->GetAdapterLuid(), IID_PPV_ARGS(&adLuid))) && adLuid) {
                    DXGI_ADAPTER_DESC1 adDesc{};
                    if (SUCCEEDED(adLuid->GetDesc1(&adDesc)) && adDesc.VendorId == 0x8086) {
                        isIntelGpu = true;
                    }
                }
            }
        }

        // Helper to (re)create a clean fgCtx_ with logging callback, 2x..6x unlock, Model 18 override, and XeLL bound.
        auto prepareFgContext = [&]() -> bool {
            if (fgCtx_) {
                if (fg_.setEnabled) fg_.setEnabled(fgCtx_, 0);
                if (fg_.destroy) fg_.destroy(fgCtx_);
                fgCtx_ = nullptr;
            }
            PBZ_MARK("FG.context.begin");
            xefg_swapchain_result_t frLoc = XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN;
            if (!isNvidia && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics) {
                RealVendor::Scope rv(dev);
                frLoc = initializeXeFg(fg_.createContext, dev, &fgCtx_);
                PBZ_MARK("createContext.end rc=%d",int(frLoc));
            } else {
                frLoc = initializeXeFg(fg_.createContext, dev, &fgCtx_);
                PBZ_MARK("createContext.end rc=%d",int(frLoc));
            }
            if (frLoc != XEFG_SWAPCHAIN_RESULT_SUCCESS || !fgCtx_) {
                EmitLog("XeFG: xefgSwapChainD3D12CreateContext 失败 (%d)", (int)frLoc);
                return false;
            }
            if (fg_.setLoggingCallback) {
                fg_.setLoggingCallback(fgCtx_, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, &OnXeFgSdkLog, this);
            }
            // Step 2 of non-invasive 2x..6x unlock: MUST happen AFTER CreateContext
            // (CreateContext resets XefgSettings.maxFrames back to 1 on non-Intel GPUs).
            XeFG::SetMaxInterpolatedFrames(5);
            if (!isIntelGpu) {
                // Model 18 is Intel's built-in generic DP4a network for all non-Intel GPUs (AMD & NVIDIA).
                // Without OverrideModel(18), libxess_fg 1.3.1 remaps 18 -> non-existent model 16 and returns -4.
                XeFG::OverrideModel(18);
            }
            // Attach XeLL latency reduction (mandatory for official xefgSwapChain)
            PBZ_MARK("latency.begin");
            frLoc = fg_.setLatencyReduction(fgCtx_, xellCtx_);
            PBZ_MARK("setLatencyReduction.end rc=%d",int(frLoc));
            if (frLoc != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                EmitLog("XeFG: xefgSwapChainSetLatencyReduction 失败 (%d)", (int)frLoc);
                return false;
            }
            return true;
        };

        if (!prepareFgContext()) {
            Shutdown();
            status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
            return false;
        }

        // Query max supported interpolations
        xefg_swapchain_properties_t props{};
        maxSupportedInterp_ = 1;
        if (fg_.getProperties && fg_.getProperties(fgCtx_, &props) == XEFG_SWAPCHAIN_RESULT_SUCCESS &&
            props.maxSupportedInterpolations >= 1) {
            maxSupportedInterp_ = (std::min)(5u, props.maxSupportedInterpolations);
        }

        // Create proxy swapchain while bypassing OptiScaler's DxgiFactory_Hooks::CreateSwapChainForHwnd
        // (Util::IsOverlaySwapchain skips any swapchain created with width < 100 || height < 100):
        //   Path 1: InitFromSwapChainDesc(64x64) -> GetSwapChainPtr -> ResizeBuffers(width, height)
        //   Path 2: CreateSwapChainForHwnd(64x64) -> ResizeBuffers(width, height) -> InitFromSwapChain (keep appSc_ alive)
        //   Path 3: Direct InitFromSwapChainDesc(width, height)
        const UINT tryFlags[2] = { allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u, 0u };
        const int flagAttempts = allowTearing ? 2 : 1;
        UINT chosenFlags = 0;
        const UINT bufCount = 3;
        bool initOk = false;
        ComPtr<IDXGISwapChain3> sc3;
        xefg_swapchain_result_t fr = XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN;

        for (int attempt = 0; attempt < flagAttempts && !initOk; ++attempt) {
            if (attempt > 0 && !prepareFgContext()) break;
            DXGI_SWAP_CHAIN_DESC1 sd{};
            sd.Width = width;
            sd.Height = height;
            sd.Format = fmt;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = bufCount;
            sd.Scaling = DXGI_SCALING_STRETCH;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            sd.Flags = tryFlags[attempt];

            // Path 1: 64x64 InitFromSwapChainDesc -> ResizeBuffers(width, height)
            PBZ_MARK("init.small.begin");
            if (fg_.initFromSwapChainDesc) {
                DXGI_SWAP_CHAIN_DESC1 sdSmall = sd;
                sdSmall.Width = 64;
                sdSmall.Height = 64;
                xefg_swapchain_d3d12_init_params_t ip{};
                ip.maxInterpolatedFrames = maxSupportedInterp_;
                ip.initFlags = invertedDepth ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
                ip.uiMode = preferredUiMode_.load(std::memory_order_relaxed);

                if (!isNvidia && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics) {
                    RealVendor::Scope rv(dev);
                    fr = initializeXeFg(fg_.initFromSwapChainDesc, fgCtx_, hwnd, &sdSmall, nullptr, queue, fac, &ip);
                    PBZ_MARK("initFromSwapChainDesc.end rc=%d",int(fr));
                } else {
                    fr = initializeXeFg(fg_.initFromSwapChainDesc, fgCtx_, hwnd, &sdSmall, nullptr, queue, fac, &ip);
                    PBZ_MARK("initFromSwapChainDesc.end rc=%d",int(fr));
                }
                if (fr == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                    ComPtr<IDXGISwapChain3> scTmp;
                    if (fg_.getSwapChainPtr(fgCtx_, IID_PPV_ARGS(&scTmp)) == XEFG_SWAPCHAIN_RESULT_SUCCESS && scTmp) {
                        HRESULT hrRes = E_FAIL;
                        if (!isNvidia && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics) {
                            RealVendor::Scope rv(dev);
                            const WaveMatrix::Scope waveMatrix(dev, activeWmPath_, width, height);
                            hrRes = scTmp->ResizeBuffers(bufCount, width, height, fmt, sd.Flags);
                        } else {
                            const WaveMatrix::Scope waveMatrix(dev, activeWmPath_, width, height);
                            hrRes = scTmp->ResizeBuffers(bufCount, width, height, fmt, sd.Flags);
                        }
                        if (SUCCEEDED(hrRes)) {
                            sc3 = scTmp;
                            chosenFlags = sd.Flags;
                            initOk = true;
                            EmitLog("XeFG: 通过 64x64->%ux%u InitFromSwapChainDesc+ResizeBuffers 绕过宿主包装成功 (flags=0x%X)",
                                    width, height, sd.Flags);
                            break;
                        }
                        EmitLog("XeFG: 64x64->%ux%u ResizeBuffers 失败 hr=0x%08X", width, height, (unsigned)hrRes);
                        scTmp.Reset();
                    }
                    // Context was already initialized with 64x64; recreate clean fgCtx_ before trying next path
                    if (!prepareFgContext()) break;
                } else {
                    EmitLog("XeFG: 64x64 InitFromSwapChainDesc 返回 %d，重建上下文后改试 InitFromSwapChain", (int)fr);
                    // Failed InitFromSwapChainDesc may leave an internal swapchain bound to hwnd; destroy & recreate fgCtx_
                    if (!prepareFgContext()) break;
                }
            }

            // Path 2: 64x64 raw swapchain -> ResizeBuffers(width, height) -> InitFromSwapChain (keep appSc_ alive!)
            PBZ_MARK("init.existing.check");
            if (!initOk && fg_.initFromSwapChain) {
                DXGI_SWAP_CHAIN_DESC1 sdSmall = sd;
                sdSmall.Width = 64;
                sdSmall.Height = 64;
                ComPtr<IDXGISwapChain1> rawSc1;
                ComPtr<IDXGISwapChain3> rawSc3;
                HRESULT hrSmall = fac->CreateSwapChainForHwnd(queue, hwnd, &sdSmall, nullptr, nullptr, &rawSc1);
                if (FAILED(hrSmall) || !rawSc1 || FAILED(rawSc1.As(&rawSc3)) || !rawSc3) {
                    EmitLog("XeFG: Path2 64x64 CreateSwapChainForHwnd 失败 (flags=0x%X hr=0x%08X)", sd.Flags, (unsigned)hrSmall);
                } else {
                    HRESULT hrRes = rawSc3->ResizeBuffers(bufCount, width, height, fmt, sd.Flags);
                    if (FAILED(hrRes)) {
                        EmitLog("XeFG: Path2 64x64->%ux%u ResizeBuffers 失败 (flags=0x%X hr=0x%08X)",
                                width, height, sd.Flags, (unsigned)hrRes);
                    } else {
                        rawSc3->SetColorSpace1(cs);
                        xefg_swapchain_d3d12_init_params_t ip{};
                        ip.pApplicationSwapChain = rawSc3.Get();
                        ip.maxInterpolatedFrames = maxSupportedInterp_;
                        ip.initFlags = invertedDepth ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
                        ip.uiMode = preferredUiMode_.load(std::memory_order_relaxed);

                        if (!isNvidia && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics) {
                            RealVendor::Scope rv(dev);
                            fr = initializeXeFg(fg_.initFromSwapChain, fgCtx_, queue, &ip);
                            PBZ_MARK("initFromSwapChain.end rc=%d",int(fr));
                        } else {
                            fr = initializeXeFg(fg_.initFromSwapChain, fgCtx_, queue, &ip);
                            PBZ_MARK("initFromSwapChain.end rc=%d",int(fr));
                        }
                        if (fr == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                            appSc_ = rawSc3; // keep alive until after xefgSwapChainDestroy!
                            chosenFlags = sd.Flags;
                            initOk = true;
                            EmitLog("XeFG: 通过 64x64->%ux%u InitFromSwapChain 绕过宿主包装成功 (flags=0x%X)",
                                    width, height, sd.Flags);
                            break;
                        } else {
                            EmitLog("XeFG: InitFromSwapChain 失败 (flags=0x%X hr=%d)", sd.Flags, (int)fr);
                            rawSc3.Reset();
                            rawSc1.Reset();
                            if (!prepareFgContext()) break;
                        }
                    }
                }
            }

            // Path 3: Direct InitFromSwapChainDesc
            PBZ_MARK("init.full.check");
            if (!initOk && fg_.initFromSwapChainDesc) {
                xefg_swapchain_d3d12_init_params_t ip{};
                ip.maxInterpolatedFrames = maxSupportedInterp_;
                ip.initFlags = invertedDepth ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
                ip.uiMode = preferredUiMode_.load(std::memory_order_relaxed);

                if (!isNvidia && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics) {
                    RealVendor::Scope rv(dev);
                    fr = initializeXeFg(fg_.initFromSwapChainDesc, fgCtx_, hwnd, &sd, nullptr, queue, fac, &ip);
                    PBZ_MARK("initFromSwapChainDesc.end rc=%d",int(fr));
                } else {
                    fr = initializeXeFg(fg_.initFromSwapChainDesc, fgCtx_, hwnd, &sd, nullptr, queue, fac, &ip);
                    PBZ_MARK("initFromSwapChainDesc.end rc=%d",int(fr));
                }
                if (fr == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                    chosenFlags = sd.Flags;
                    initOk = true;
                } else {
                    EmitLog("XeFG: InitFromSwapChainDesc 失败 (flags=0x%X maxInterp=%u hr=%d)",
                            sd.Flags, ip.maxInterpolatedFrames, (int)fr);
                }
            }
        }
        if (!initOk) {
            Shutdown();
            status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
            return false;
        }

        // Retrieve proxy IDXGISwapChain3* (if not already obtained in Path 1)
        if (!sc3) {
            PBZ_MARK("swapchain.get.begin");
            fr = fg_.getSwapChainPtr(fgCtx_, IID_PPV_ARGS(&sc3));
            PBZ_MARK("getSwapChainPtr.end rc=%d",int(fr));
            if (fr != XEFG_SWAPCHAIN_RESULT_SUCCESS || !sc3) {
                EmitLog("XeFG: GetSwapChainPtr 失败 (%d)", (int)fr);
                Shutdown();
                status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
                return false;
            }
        }

        if (fmt != DXGI_FORMAT_B8G8R8A8_UNORM) {
            const HRESULT hrCs = sc3->SetColorSpace1(cs);
            if (FAILED(hrCs)) {
                EmitLog("XeFG: 官方交换链 SetColorSpace1(%d) 返回 0x%08X", (int)cs, (unsigned)hrCs);
            }
        } else {
            sc3->SetColorSpace1(cs);
        }

        // Start disabled (1x); leave curNumInterp_=0 so first ApplyRuntimeOptions ALWAYS calls SetNumInterpolatedFrames
        fg_.setEnabled(fgCtx_, 0);
        enabled_ = false;
        curNumInterp_ = 0;
        width_ = width;
        height_ = height;
        format_ = fmt;
        invertedDepth_ = invertedDepth;
        presentId_ = 0;
        prevHadHudless_ = false;
        prevHudlessValid_ = false;
        initUiMode_ = preferredUiMode_.load(std::memory_order_relaxed);
        uiHudTagOk_ = 0;
        uiHudTagErr_ = 0;
        uiHudTagLastErr_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        uiStateOk_ = 0;
        uiStateErr_ = 0;
        uiStateLastErr_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        uiStateLastWant_ = -1;
        uiCompositionApplied_ = -1;
        uiObsCalls_ = 0;
        lastFgResult_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        lastFramesPresented_ = 1;
        periodFilter_.Reset();
        EmitLog("XeFG-UI: init uiMode=%d hasSetUiState=%d",
                (int)initUiMode_, fg_.setUiCompositionState ? 1 : 0);

        // Install internal Execute MinHook for NetworkPort + GPU Timing
        if (void* execAddr = XeFG::InternalExecuteAddress()) {
            const bool hooked = Detail::EnsureInternalExecHook(execAddr);
            const bool wantPort = activeWmPath_ != WaveMatrix::Path::None &&
                                  Plugin::options.networkPort.load(std::memory_order_relaxed);
            const bool wantAco = wantPort && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics &&
                                 WantNativeAco();
            Detail::g_hookPortPath.store((int)(wantPort ? activeWmPath_ : WaveMatrix::Path::None),
                                         std::memory_order_relaxed);
            Detail::g_hookNativeAco.store(wantAco, std::memory_order_relaxed);
            Detail::g_hookPaddedSplat.store(false, std::memory_order_relaxed);
            Detail::g_hookDev.store(dev, std::memory_order_release);
            if (hooked && Detail::FlowProbeEnabled()) Timing::ConfigureStages(dev, queue);
            Detail::g_hookActive.store(hooked, std::memory_order_release);
            EmitLog("XeFG: 内部执行挂钩 %s (NetworkPort=%s)",
                        hooked ? "已就绪" : "跳过", wantPort ? "开启" : "关闭");
        }

        outSc3 = sc3;
        outResizeFlags = chosenFlags;
        outBufCount = bufCount;
        status_.store(StatusCode::Bypassed1x, std::memory_order_relaxed);

        const auto& lib = XeFG::Library();
        EmitLog("XeFG: 官方交换链初始化成功 %ux%u fmt=%d max=%ux | DLL %u.%u.%u | 官方发牌器=%s | 加速=%s",
                width_, height_, (int)fmt, maxSupportedInterp_ + 1,
                lib.major, lib.minor, lib.patch,
                XeFGPacing::IsOfficialSchedulerActive() ? "已唤醒" : "默认",
                activeWmPath_ == WaveMatrix::Path::LinAlg ? "LinAlg矩阵" : activeWmPath_ == WaveMatrix::Path::DotProduct ? "INT8点积" : (activeWmPath_ != WaveMatrix::Path::None ? "AMD波矩阵" : "原版"));
        return true;
    }

    // Hot-switches multiplier (0/1 = 1x bypass, 2..6 = 2x..6x) and live options without rebuilding swapchain.
    void ApplyRuntimeOptions(int mult, bool debugLines) {
        if (!IsReady()) return;

        // Live debug lines toggle
        if (debugLines != lastDebugLines_) {
            XeFG::SetDebugLines(debugLines);
            lastDebugLines_ = debugLines;
        }

        // Live NetworkPort & V13 ACO toggle on AMD (no rebuild required!)
        if (activeWmPath_ != WaveMatrix::Path::None) {
            const bool wantPort = Plugin::options.networkPort.load(std::memory_order_relaxed);
            const bool wantAco = wantPort && activeWmPath_ == WaveMatrix::Path::AmdIntrinsics &&
                                 WantNativeAco();
            Detail::g_hookPortPath.store((int)(wantPort ? activeWmPath_ : WaveMatrix::Path::None),
                                         std::memory_order_relaxed);
            Detail::g_hookNativeAco.store(wantAco, std::memory_order_relaxed);
        }

        if (mult < 2) {
            if (enabled_) {
                fg_.setEnabled(fgCtx_, 0);
                enabled_ = false;
                uiCompositionApplied_ = -1;
                EmitLog("XeFG: 已即时切换至 1x 原生直出");
            }
            status_.store(StatusCode::Bypassed1x, std::memory_order_relaxed);
            return;
        }

        const uint32_t wantInterp = std::clamp<uint32_t>((uint32_t)(mult - 1), 1u, maxSupportedInterp_);
        if (wantInterp != curNumInterp_ && fg_.setNumInterpolatedFrames) {
            const xefg_swapchain_result_t r = fg_.setNumInterpolatedFrames(fgCtx_, wantInterp);
            if (r == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                curNumInterp_ = wantInterp;
                EmitLog("XeFG: 已即时切换倍率 -> %ux (%u 张插帧)", wantInterp + 1, wantInterp);
            } else {
                EmitLog("XeFG: SetNumInterpolatedFrames(%u) 失败 (%d)", wantInterp, (int)r);
            }
        }
        if (!enabled_) {
            const xefg_swapchain_result_t r = fg_.setEnabled(fgCtx_, 1);
            if (r == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                enabled_ = true;
                uiCompositionApplied_ = -1;
                EmitLog("XeFG: 已开启官方补帧 (%ux)", curNumInterp_ + 1);
            } else {
                EmitLog("XeFG: SetEnabled(1) 失败 (%d)", (int)r);
            }
        }
        status_.store(enabled_ ? StatusCode::Active : StatusCode::Bypassed1x, std::memory_order_relaxed);
    }

    void SetPreferredUiMode(xefg_swapchain_ui_mode_t mode) {
        preferredUiMode_.store(mode, std::memory_order_relaxed);
    }
    xefg_swapchain_ui_mode_t PreferredUiMode() const {
        return preferredUiMode_.load(std::memory_order_relaxed);
    }

    // Feeds XeLL markers + tags frame constants and resources before calling proxy sc3->Present().
    void PrepareFrame(int64_t srcArrivalQpc,
                      bool discontinuity,
                      ID3D12Resource* depth, uint32_t depthW, uint32_t depthH, D3D12_RESOURCE_STATES depthState,
                      ID3D12Resource* mv, uint32_t mvW, uint32_t mvH, D3D12_RESOURCE_STATES mvState,
                      ID3D12Resource* hudlessColor, D3D12_RESOURCE_STATES colorState,
                      ID3D12Resource* uiTex, D3D12_RESOURCE_STATES uiState,
                      float mvScaleX, float mvScaleY,
                      float& outMedianMs, uint64_t sourceId = UINT64_MAX) {
        outMedianMs = periodFilter_.Observe(srcArrivalQpc, discontinuity);
        if (!IsReady()) return;

        ++presentId_;
        // Feed XeLL frame markers (0..5) using the exact same presentId
        if (xell_.addMarkerData && xellCtx_) {
            xell_.addMarkerData(xellCtx_, presentId_, XELL_SIMULATION_START);
            xell_.addMarkerData(xellCtx_, presentId_, XELL_SIMULATION_END);
            xell_.addMarkerData(xellCtx_, presentId_, XELL_RENDERSUBMIT_START);
            xell_.addMarkerData(xellCtx_, presentId_, XELL_RENDERSUBMIT_END);
            xell_.addMarkerData(xellCtx_, presentId_, XELL_PRESENT_START);
            xell_.addMarkerData(xellCtx_, presentId_, XELL_INPUT_SAMPLE);
        }

        if (!enabled_) return;

        if (fg_.setPresentId) fg_.setPresentId(fgCtx_, presentId_);

        const bool hasHudlessNow = (hudlessColor != nullptr);
        const bool hudlessToggled = prevHudlessValid_ && (hasHudlessNow != prevHadHudless_);
        prevHadHudless_ = hasHudlessNow;
        prevHudlessValid_ = true;

        xefg_swapchain_frame_constant_data_t fc{};
        fc.motionVectorScaleX = (std::isfinite(mvScaleX) && fabsf(mvScaleX) > 1e-6f) ? mvScaleX : 1.0f;
        fc.motionVectorScaleY = (std::isfinite(mvScaleY) && fabsf(mvScaleY) > 1e-6f) ? mvScaleY : 1.0f;
        fc.resetHistory = (discontinuity || hudlessToggled) ? 1u : 0u;
        fc.frameRenderTime = outMedianMs;
        if (Detail::FlowProbeEnabled()) {
            probeSubmit_ = Detail::g_probeSubmit.fetch_add(1, std::memory_order_acq_rel) + 1;
            Timing::PrepareStages(probeSubmit_);
            if (Detail::SampleSubmission(probeSubmit_))
                EmitLog("XeFG-Flow submit seq=%llu id=%u sourceId=%llu srcQpc=%lld tid=%lu mult=%d reset=%u depth=%p mv=%p hud=%p",
                        probeSubmit_, presentId_, sourceId, srcArrivalQpc, GetCurrentThreadId(), ActiveMult(),
                        unsigned(fc.resetHistory), depth, mv, hudlessColor);
        }
        if (fg_.tagFrameConstants) fg_.tagFrameConstants(fgCtx_, presentId_, &fc);

        const bool padded = (depthW < width_ || depthH < height_ || mvW < width_ || mvH < height_);
        Detail::g_hookPaddedSplat.store(padded, std::memory_order_relaxed);

        if (fg_.tagFrameResource) {
            if (depth && depthW > 0 && depthH > 0) {
                xefg_swapchain_d3d12_resource_data_t rd{};
                rd.type = XEFG_SWAPCHAIN_RES_DEPTH;
                rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
                rd.resourceSize = { depthW, depthH };
                rd.pResource = depth;
                rd.incomingState = depthState;
                fg_.tagFrameResource(fgCtx_, nullptr, presentId_, &rd);
            }
            if (mv && mvW > 0 && mvH > 0) {
                xefg_swapchain_d3d12_resource_data_t rm{};
                rm.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
                rm.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
                rm.resourceSize = { mvW, mvH };
                rm.pResource = mv;
                rm.incomingState = mvState;
                fg_.tagFrameResource(fgCtx_, nullptr, presentId_, &rm);
            }
            bool logNow = false;
            xefg_swapchain_result_t curHudRc = XEFG_SWAPCHAIN_RESULT_SUCCESS;
            xefg_swapchain_result_t curUiRc = XEFG_SWAPCHAIN_RESULT_SUCCESS;
            const int wantUiState = hudlessColor ? 1 : 0;
            if (hudlessColor) {
                xefg_swapchain_d3d12_resource_data_t rh{};
                rh.type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR;
                rh.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
                rh.resourceSize = { width_, height_ };
                rh.pResource = hudlessColor;
                rh.incomingState = colorState;
                curHudRc = fg_.tagFrameResource(fgCtx_, nullptr, presentId_, &rh);
                if (curHudRc == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                    if (++uiHudTagOk_ == 1) logNow = true;
                } else {
                    if (++uiHudTagErr_ == 1 || curHudRc != uiHudTagLastErr_) logNow = true;
                    uiHudTagLastErr_ = curHudRc;
                }

                if (uiTex) {
                    xefg_swapchain_d3d12_resource_data_t ru{};
                    ru.type = XEFG_SWAPCHAIN_RES_UI;
                    ru.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
                    ru.resourceSize = { width_, height_ };
                    ru.pResource = uiTex;
                    ru.incomingState = uiState;
                    fg_.tagFrameResource(fgCtx_, nullptr, presentId_, &ru);
                }
            }
            // Only invoke xefgSwapChainSetUiCompositionState on state transition (cache only on SUCCESS; retry on failure;
            // invalidated on Init, Shutdown, and ApplyRuntimeOptions FG disable/re-enable).
            if (fg_.setUiCompositionState && wantUiState != uiCompositionApplied_) {
                curUiRc = fg_.setUiCompositionState(
                    fgCtx_,
                    wantUiState ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED
                                : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED);
                if (curUiRc == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                    uiCompositionApplied_ = wantUiState;
                    ++uiStateOk_;
                    logNow = true;
                } else {
                    if (++uiStateErr_ == 1 || curUiRc != uiStateLastErr_) logNow = true;
                    uiStateLastErr_ = curUiRc;
                }
            }
            if (wantUiState != uiStateLastWant_) {
                uiStateLastWant_ = wantUiState;
                logNow = true;
            }
            if (++uiObsCalls_ == 1 || logNow || (uiObsCalls_ % 600) == 0) {
                EmitLog("XeFG-UI: calls=%llu uiMode=%d want=%d applied=%d | tagHudless ok=%llu err=%llu rc=%d lastErr=%d | setUiState ok=%llu err=%llu rc=%d lastErr=%d",
                        (unsigned long long)uiObsCalls_, (int)initUiMode_, wantUiState, uiCompositionApplied_,
                        (unsigned long long)uiHudTagOk_, (unsigned long long)uiHudTagErr_, (int)curHudRc, (int)uiHudTagLastErr_,
                        (unsigned long long)uiStateOk_, (unsigned long long)uiStateErr_, (int)curUiRc, (int)uiStateLastErr_);
            }
        }
    }

    // Call immediately after proxy sc3->Present() succeeds.
    void OnPostPresent(uint32_t& outFramesPresented, int32_t& outFgResult) {
        if (Detail::FlowProbeEnabled()) Timing::PollStages();
        outFramesPresented = 1;
        outFgResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        if (!IsReady()) return;

        if (xell_.addMarkerData && xellCtx_) {
            xell_.addMarkerData(xellCtx_, presentId_, XELL_PRESENT_END);
        }
        if (enabled_ && fg_.getLastPresentStatus) {
            xefg_swapchain_present_status_t st{};
            if (fg_.getLastPresentStatus(fgCtx_, &st) == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                lastFramesPresented_ = (st.framesPresented >= 1) ? st.framesPresented : 1u;
                lastFgResult_ = st.frameGenResult;
                if (Detail::SampleSubmission(probeSubmit_))
                    EmitLog("XeFG-Flow status seq=%llu id=%u presentedRaw=%u result=%d",
                            probeSubmit_, presentId_, unsigned(st.framesPresented), int(st.frameGenResult));
                outFramesPresented = lastFramesPresented_;
                outFgResult = (int32_t)lastFgResult_;
            }
        }
    }

    // Caller MUST release external IDXGISwapChain3 reference before calling Shutdown().
    // Only the owner that drained the presentation queue can retire device caches.
    void Shutdown(ID3D12Device* drainedDevice = nullptr) {
        bool destroyed = false;
        Detail::g_hookActive.store(false, std::memory_order_release);
        Detail::g_hookDev.store(nullptr, std::memory_order_release);
        Detail::g_hookPortPath.store((int)WaveMatrix::Path::None, std::memory_order_relaxed);
        Detail::g_hookNativeAco.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(Detail::g_timerMtx);
            Detail::g_hookTimer = GpuTimer{};
        }

        if (fgCtx_) {
            if (fg_.setEnabled) fg_.setEnabled(fgCtx_, 0);
            if (fg_.destroy) {
                const xefg_swapchain_result_t r = fg_.destroy(fgCtx_);
                destroyed = r == XEFG_SWAPCHAIN_RESULT_SUCCESS;
                if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                    EmitLog("XeFG: xefgSwapChainDestroy 返回 %d", (int)r);
                }
            }
            fgCtx_ = nullptr;
        }
        appSc_.Reset();
        if (Detail::FlowProbeEnabled()) Timing::CloseStages();
        if (destroyed && drainedDevice) NetworkPort::Release(drainedDevice);
        if (xellCtx_) {
            if (xell_.destroyContext) xell_.destroyContext(xellCtx_);
            xellCtx_ = nullptr;
        }
        enabled_ = false;
        curNumInterp_ = 1;
        maxSupportedInterp_ = 1;
        width_ = 0;
        height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
        presentId_ = 0;
        prevHadHudless_ = false;
        prevHudlessValid_ = false;
        uiHudTagOk_ = 0;
        uiHudTagErr_ = 0;
        uiHudTagLastErr_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        uiStateOk_ = 0;
        uiStateErr_ = 0;
        uiStateLastErr_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
        uiStateLastWant_ = -1;
        uiCompositionApplied_ = -1;
        uiObsCalls_ = 0;
        lastDebugLines_ = false;
        activeWmPath_ = WaveMatrix::Path::None;
        periodFilter_.Reset();
        status_.store(StatusCode::Idle, std::memory_order_relaxed);
    }

    void FormatStatus(char* out, size_t cap, int wantMult) const {
        if (!out || cap == 0) return;
        const StatusCode st = GetStatus();
        if (wantMult < 2) {
            snprintf(out, cap, "状态: 已关闭 (1x 原生直出)");
            return;
        }
        if (st == StatusCode::MissingDll) {
            snprintf(out, cap, "状态: 缺少 libxess_fg.dll 或 libxell.dll (自动退回 1x)");
            return;
        }
        if (st == StatusCode::ScrgbGated) {
            snprintf(out, cap, "状态: scRGB FP16 暂不支持官方 XeFG，已退回 1x 直出");
            return;
        }
        if (st == StatusCode::InitFailed) {
            snprintf(out, cap, "状态: 官方 XeFG 交换链初始化失败 (查看日志)");
            return;
        }
        if (st != StatusCode::Active) {
            snprintf(out, cap, "状态: 等待下一帧进入 %dx 官方补帧...", wantMult);
            return;
        }
        const auto tm = Timing::Get();
        const char* schedTag = OfficialSchedulerAwake() ? "官方发牌器已唤醒" : "官方默认调度";
        const bool portActive = activeWmPath_ != WaveMatrix::Path::None &&
            Plugin::options.networkPort.load(std::memory_order_relaxed) &&
            Detail::g_hookActive.load(std::memory_order_acquire) && NetworkPort::Active(activeWmPath_);
        const bool wantAco = activeWmPath_ == WaveMatrix::Path::AmdIntrinsics &&
            Plugin::options.networkPort.load(std::memory_order_relaxed) && WantNativeAco();
        const bool acoActive = wantAco && NetworkPort::AcoActive();
        char amdTag[96];
        if (activeWmPath_ == WaveMatrix::Path::AmdIntrinsics) {
            if (acoActive) {
                snprintf(amdTag, sizeof(amdTag), "AMD波矩阵+V13 ACO(%s)", NetworkPort::AcoTargetName());
            } else if (wantAco) {
                snprintf(amdTag, sizeof(amdTag), "AMD波矩阵+核移植(ACO回退)");
            } else {
                snprintf(amdTag, sizeof(amdTag), "%s",
                         Plugin::options.networkPort.load(std::memory_order_relaxed) ? "AMD波矩阵+核移植" : "AMD波矩阵");
            }
        }
        const char* accelTag = nvidiaWorker_
            ? (!portActive ? "N卡原版着色器" : activeWmPath_ == WaveMatrix::Path::LinAlg
                ? "N卡LinAlg矩阵+核移植" : "N卡INT8点积+核移植")
            : activeWmPath_ == WaveMatrix::Path::DotProduct
                ? (portActive ? "INT8点积+核移植" : "原版着色器（点积未生效）")
            : (activeWmPath_ == WaveMatrix::Path::AmdIntrinsics
                   ? amdTag
                   : (activeWmPath_ == WaveMatrix::Path::LinAlg ? "LinAlg矩阵" : "原版着色器"));
        if (tm.perReal > 0.05) {
            snprintf(out, cap, "状态: 运行中 %dx (上限%ux) | %s | %s | 副卡FG %.2fms/实帧",
                     ActiveMult(), maxSupportedInterp_ + 1, schedTag, accelTag, tm.perReal);
        } else {
            snprintf(out, cap, "状态: 运行中 %dx (上限%ux) | %s | %s",
                     ActiveMult(), maxSupportedInterp_ + 1, schedTag, accelTag);
        }
    }

private:
    struct FgApi {
        using PfnGetVersion = xefg_swapchain_result_t(*)(xefg_swapchain_version_t*);
        using PfnAilSetAppVersion = xefg_swapchain_result_t(*)(xefg_swapchain_version_t);
        using PfnCreateContext = xefg_swapchain_result_t(*)(ID3D12Device*, xefg_swapchain_handle_t*);
        using PfnDestroy = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t);
        using PfnGetProperties = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, xefg_swapchain_properties_t*);
        using PfnSetLatencyReduction = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, void*);
        using PfnInitFromSwapChain = xefg_swapchain_result_t(*)(
            xefg_swapchain_handle_t, ID3D12CommandQueue*, const xefg_swapchain_d3d12_init_params_t*);
        using PfnInitFromSwapChainDesc = xefg_swapchain_result_t(*)(
            xefg_swapchain_handle_t, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
            ID3D12CommandQueue*, IDXGIFactory2*, const xefg_swapchain_d3d12_init_params_t*);
        using PfnGetSwapChainPtr = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, REFIID, void**);
        using PfnSetEnabled = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint8_t);
        using PfnSetNumInterp = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t);
        using PfnSetPresentId = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t);
        using PfnTagConstants = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t, const xefg_swapchain_frame_constant_data_t*);
        using PfnTagResource = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, ID3D12CommandList*, uint32_t, const xefg_swapchain_d3d12_resource_data_t*);
        using PfnSetUiState = decltype(&xefgSwapChainSetUiCompositionState);
        using PfnGetLastPresentStatus = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, xefg_swapchain_present_status_t*);
        using PfnSetLoggingCallback = xefg_swapchain_result_t(*)(
            xefg_swapchain_handle_t, xefg_swapchain_logging_level_t, xefg_swapchain_app_log_callback_t, void*);

        PfnGetVersion getVersion = nullptr;
        PfnAilSetAppVersion ailSetAppVersion = nullptr;
        PfnCreateContext createContext = nullptr;
        PfnDestroy destroy = nullptr;
        PfnGetProperties getProperties = nullptr;
        PfnSetLatencyReduction setLatencyReduction = nullptr;
        PfnInitFromSwapChain initFromSwapChain = nullptr;
        PfnInitFromSwapChainDesc initFromSwapChainDesc = nullptr;
        PfnGetSwapChainPtr getSwapChainPtr = nullptr;
        PfnSetEnabled setEnabled = nullptr;
        PfnSetNumInterp setNumInterpolatedFrames = nullptr;
        PfnSetPresentId setPresentId = nullptr;
        PfnTagConstants tagFrameConstants = nullptr;
        PfnTagResource tagFrameResource = nullptr;
        PfnSetUiState setUiCompositionState = nullptr;
        PfnGetLastPresentStatus getLastPresentStatus = nullptr;
        PfnSetLoggingCallback setLoggingCallback = nullptr;
    } fg_{};

    static void OnXeFgSdkLog(const char* message, xefg_swapchain_logging_level_t level, void* userData) {
        auto* self = reinterpret_cast<OfficialSwapChain*>(userData);
        if (!self || !message || !*message) return;
        const char* tag = (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR) ? "err"
            : (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING) ? "warn" : "info";
        self->EmitLog("XeFG-SDK[%s]: %s", tag, message);
    }

    struct XeLLApi {
        using PfnCreate = xell_result_t(*)(ID3D12Device*, xell_context_handle_t*);
        using PfnDestroy = xell_result_t(*)(xell_context_handle_t);
        using PfnSetSleep = xell_result_t(*)(xell_context_handle_t, const xell_sleep_params_t*);
        using PfnAddMarker = xell_result_t(*)(xell_context_handle_t, uint32_t, xell_latency_marker_type_t);

        PfnCreate createContext = nullptr;
        PfnDestroy destroyContext = nullptr;
        PfnSetSleep setSleepMode = nullptr;
        PfnAddMarker addMarkerData = nullptr;
    } xell_{};

    bool BindFgExports(HMODULE m) {
        fg_ = {};
        auto get = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::decay_t<decltype(dst)>>(GetProcAddress(m, name));
        };
        get(fg_.getVersion, "xefgSwapChainGetVersion");
        get(fg_.ailSetAppVersion, "xefgAILSetAppXeFGVersion");
        get(fg_.createContext, "xefgSwapChainD3D12CreateContext");
        get(fg_.destroy, "xefgSwapChainDestroy");
        get(fg_.getProperties, "xefgSwapChainGetProperties");
        get(fg_.setLatencyReduction, "xefgSwapChainSetLatencyReduction");
        get(fg_.initFromSwapChain, "xefgSwapChainD3D12InitFromSwapChain");
        get(fg_.initFromSwapChainDesc, "xefgSwapChainD3D12InitFromSwapChainDesc");
        get(fg_.getSwapChainPtr, "xefgSwapChainD3D12GetSwapChainPtr");
        get(fg_.setEnabled, "xefgSwapChainSetEnabled");
        get(fg_.setNumInterpolatedFrames, "xefgSwapChainSetNumInterpolatedFrames");
        get(fg_.setPresentId, "xefgSwapChainSetPresentId");
        get(fg_.tagFrameConstants, "xefgSwapChainTagFrameConstants");
        get(fg_.tagFrameResource, "xefgSwapChainD3D12TagFrameResource");
        get(fg_.setUiCompositionState, "xefgSwapChainSetUiCompositionState");
        get(fg_.getLastPresentStatus, "xefgSwapChainGetLastPresentStatus");
        get(fg_.setLoggingCallback, "xefgSwapChainSetLoggingCallback");
        return fg_.createContext && fg_.destroy && fg_.setLatencyReduction &&
               fg_.initFromSwapChainDesc && fg_.getSwapChainPtr && fg_.setEnabled &&
               fg_.tagFrameConstants && fg_.tagFrameResource;
    }

    bool BindXeLLExports(HMODULE m) {
        xell_ = {};
        if (!m) return false;
        auto get = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::decay_t<decltype(dst)>>(GetProcAddress(m, name));
        };
        get(xell_.createContext, "xellD3D12CreateContext");
        get(xell_.destroyContext, "xellDestroyContext");
        get(xell_.setSleepMode, "xellSetSleepMode");
        get(xell_.addMarkerData, "xellAddMarkerData");
        return xell_.createContext && xell_.destroyContext && xell_.setSleepMode && xell_.addMarkerData;
    }

    bool LoadAndBindXeLL() {
        if (xellMod_ && BindXeLLExports(xellMod_)) return true;

        std::vector<std::filesystem::path> cands;
        const auto fgDir = XeFG::SourceDirectory();
        if (!fgDir.empty()) cands.push_back(fgDir / L"libxell.dll");

        wchar_t exeBuf[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exeBuf, MAX_PATH) > 0) {
            const auto exeDir = std::filesystem::path(exeBuf).parent_path();
            cands.push_back(exeDir / L"OptiScaler" / L"libxell.dll");
            cands.push_back(exeDir / L"mgpu" / L"libxell.dll");
            cands.push_back(exeDir / L"libxell.dll");
        }
        HMODULE selfMod = nullptr;
        wchar_t modBuf[MAX_PATH]{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&NowQpc), &selfMod) &&
            selfMod && GetModuleFileNameW(selfMod, modBuf, MAX_PATH) > 0) {
            const auto modDir = std::filesystem::path(modBuf).parent_path();
            cands.push_back(modDir / L"OptiScaler" / L"libxell.dll");
            cands.push_back(modDir.parent_path() / L"libxell.dll");
            cands.push_back(modDir / L"libxell.dll");
        }

        for (const auto& p : cands) {
            if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) continue;

            // Always isolate libxell.dll via a unique-basename shadow copy so OptiScaler's
            // XeLLProxy / XeFGInputs hooks on the game's libxell.dll never intercept our secondary-GPU context!
            wchar_t wantFull[MAX_PATH]{};
            GetFullPathNameW(p.c_str(), MAX_PATH, wantFull, nullptr);
            HMODULE m = nullptr;
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (wantFull[0] && GetFileAttributesExW(wantFull, GetFileExInfoStandard, &fad)) {
                wchar_t tmpDir[MAX_PATH]{};
                if (GetTempPathW(MAX_PATH, tmpDir)) {
                    std::wstring cacheDir = std::wstring(tmpDir) + L"2radeonnr_xefg_cache\\";
                    CreateDirectoryW(cacheDir.c_str(), nullptr);
                    wchar_t shadowName[128]{};
                    swprintf_s(shadowName, L"2r_xell_%lu_%lu.dll",
                               (unsigned long)fad.nFileSizeLow,
                               (unsigned long)fad.ftLastWriteTime.dwLowDateTime);
                    std::wstring shadowPath = cacheDir + shadowName;
                    if (GetFileAttributesW(shadowPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
                        CopyFileW(wantFull, shadowPath.c_str(), FALSE);
                    }
                    PBZ_MARK("XeLL.shadow.load");
                    if (HMODULE sm = LoadLibraryExW(shadowPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
                        EmitLog("XeFG: 已通过影子副本加载独立干净的 libxell.dll (%s)", XeFG::PathText(p).c_str());
                        m = sm;
                        // libxess_fg.dll calls GetModuleHandleW(L"libxell.dll") inside SetLatencyReduction;
                        // ensure a module with basename libxell.dll is present when host hasn't loaded one.
                        if (!GetModuleHandleW(L"libxell.dll")) {
                            LoadLibraryExW(wantFull, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                        }
                    }
                }
            }
            if (!m) {
                PBZ_MARK("XeLL.original.load");
                m = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            }
            if (!m) continue;

            if (BindXeLLExports(m)) {
                xellMod_ = m;
                EmitLog("XeFG: 已加载 libxell.dll (%s)", XeFG::PathText(p).c_str());
                return true;
            }
        }
        if (HMODULE existing = GetModuleHandleW(L"libxell.dll")) {
            if (BindXeLLExports(existing)) {
                xellMod_ = existing;
                return true;
            }
        }
        return false;
    }

    static bool WantNativeAco() {
        static const int envOverride = [] {
            wchar_t v[4]{};
            if (GetEnvironmentVariableW(L"NR_XEFG_ACO", v, 4) == 1) {
                if (v[0] == L'1') return 1;
                if (v[0] == L'0') return 0;
            }
            return -1;
        }();
        if (envOverride >= 0) return envOverride != 0;
        return Plugin::options.nativeAco.load(std::memory_order_relaxed);
    }

    WaveMatrix::Path PickWaveMatrixPath() const {
        const bool hasAmd = (Plugin::amdIntrinsics.load(std::memory_order_relaxed) == Plugin::Xmx::Supported);
        const bool hasLin = (Plugin::linAlg.load(std::memory_order_relaxed) == Plugin::Xmx::Supported);
        const auto picked = Plugin::ForApi(Plugin::options.waveMatrices.load(std::memory_order_relaxed), false);
        if (nvidiaWorker_) {
            // NetworkPort toggles live. K32 and dot products never replace standalone XeFG shaders.
            if (picked == Plugin::WaveMatrices::Off || picked == Plugin::WaveMatrices::AmdIntrinsics)
                return WaveMatrix::Path::None;
            return WaveMatrix::NvidiaPath(hasLin ? WaveMatrix::LinAlg() : WaveMatrix::LinAlgShape::None,
                                          dotSupport_.dots, picked == Plugin::WaveMatrices::Auto);
        }
        switch (picked) {
        case Plugin::WaveMatrices::Off: return WaveMatrix::Path::None;
        case Plugin::WaveMatrices::AmdIntrinsics: return hasAmd ? WaveMatrix::Path::AmdIntrinsics : WaveMatrix::Path::None;
        case Plugin::WaveMatrices::LinAlg: return hasLin ? WaveMatrix::Path::LinAlg : WaveMatrix::Path::None;
        case Plugin::WaveMatrices::Auto:
        default:
            return WaveMatrix::AutoPath({hasAmd, hasLin, dotSupport_},
                                        Plugin::options.networkPort.load(std::memory_order_relaxed));
        }
    }

    template <typename... Args>
    void EmitLog(const char* fmt, Args... args) const {
        if (!logFn_) return;
        char buf[512];
        if constexpr (sizeof...(Args) == 0) {
            snprintf(buf, sizeof(buf), "%s", fmt);
        } else {
            snprintf(buf, sizeof(buf), fmt, args...);
        }
        logFn_(buf);
    }

    LogFn logFn_;
    HMODULE xellMod_ = nullptr;
    xell_context_handle_t xellCtx_ = nullptr;
    xefg_swapchain_handle_t fgCtx_ = nullptr;
    ComPtr<IDXGISwapChain3> appSc_;

    std::atomic<StatusCode> status_{StatusCode::Idle};
    bool enabled_ = false;
    WaveMatrix::DotSupport dotSupport_{};
    bool nvidiaWorker_ = false;
    bool invertedDepth_ = false;
    bool lastDebugLines_ = false;
    WaveMatrix::Path activeWmPath_ = WaveMatrix::Path::None;
    uint32_t maxSupportedInterp_ = 1;
    uint32_t curNumInterp_ = 1;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint32_t presentId_ = 0;
    uint64_t probeSubmit_ = 0;
    bool prevHadHudless_ = false;
    bool prevHudlessValid_ = false;
    std::atomic<xefg_swapchain_ui_mode_t> preferredUiMode_{XEFG_SWAPCHAIN_UI_MODE_AUTO};
    xefg_swapchain_ui_mode_t initUiMode_ = XEFG_SWAPCHAIN_UI_MODE_AUTO;
    uint64_t uiHudTagOk_ = 0;
    uint64_t uiHudTagErr_ = 0;
    xefg_swapchain_result_t uiHudTagLastErr_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    uint64_t uiStateOk_ = 0;
    uint64_t uiStateErr_ = 0;
    xefg_swapchain_result_t uiStateLastErr_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    int uiStateLastWant_ = -1;
    int uiCompositionApplied_ = -1;
    uint64_t uiObsCalls_ = 0;
    uint32_t lastFramesPresented_ = 1;
    xefg_swapchain_result_t lastFgResult_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    SourcePeriodFilter periodFilter_;
};

// Manual FPS Limiter + Continuity-Only Closed-Loop Auto FPS Cap.
// Auto mode monitors ONLY ONE condition: whether real frames fed to XeFG are continuous.
// Fake discontinuities and automatic-mode warmup never lower the cap. Outside probe-up,
// two real drops inside three seconds lower it by 3 FPS; a probe failure retreats by 2 FPS.
// A separate fifteen-second timer records only a target held continuously for the full interval.
class GameFpsLimiter {
public:
    GameFpsLimiter() = default;
    ~GameFpsLimiter() = default;

    void Reset(double nowSec = 0.0) {
        if (nowSec <= 0.0) nowSec = NowSec();
        std::lock_guard<std::mutex> lk(mtx_);
        targetFps_ = 0.0;
        observing_ = true;
        cooldownUntilSec_ = nowSec + kAutoWarmupSec;
        cleanStreakStartSec_ = cooldownUntilSec_;
        stableCandidateStartSec_ = cooldownUntilSec_;
        stableAnchorFps_ = 0.0;
        probeWaitSec_ = kInitialProbeWaitSec;
        probeBackoffLevel_ = 0;
        inProbeUp_ = false;
        dropWindowStartSec_ = 0.0;
        dropWindowCount_ = 0;
        dropCount_ = 0;
        probeUpCount_ = 0;
        probeSkippedGpuBusyCount_ = 0;
        publishedFps_.store(0.0, std::memory_order_relaxed);
    }

    // Call once per real frame fed to XeFG (when mult >= 2 and auto cap mode is active).
    // `isRealDrop`: true ONLY when frameDelta > 1 while all epochs/model are unchanged and gap < 0.25s.
    // `isFakeDisc`: true when first frame / uiEpoch / modeEpoch / modelGen changed / gap >= 0.25s.
    // `srcFps`: median primary-GPU source arrival FPS, measured before XeFG pacing feedback.
    // `isOverloadDrop`: true when secondary GPU / present queue is overloaded (queue eviction or worker saturation).
    //   When `isRealDrop && !isOverloadDrop`, the drop came from upstream game stutter/burst rather than secondary
    //   GPU overload: pause clean/anchor streaks without stepping targetFps_ down.
    // `blockProbeUp`: true when either primary or secondary GPU utilization has already reached >= 95%,
    //   skipping upward-probe attempts while keeping the current cap and restarting the clean streak timer.
    void ObserveFeed(bool isRealDrop, bool isFakeDisc, double srcFps, double nowSec = 0.0,
                     bool isOverloadDrop = true, bool blockProbeUp = false) {
        if (nowSec <= 0.0) nowSec = NowSec();
        std::lock_guard<std::mutex> lk(mtx_);
        if (!observing_) {
            observing_ = true;
            cooldownUntilSec_ = nowSec + kAutoWarmupSec;
            cleanStreakStartSec_ = cooldownUntilSec_;
            stableCandidateStartSec_ = cooldownUntilSec_;
        }

        if (isFakeDisc) {
            cooldownUntilSec_ = (std::max)(cooldownUntilSec_, nowSec + kFakeDiscCooldownSec);
            cleanStreakStartSec_ = cooldownUntilSec_;
            stableCandidateStartSec_ = cooldownUntilSec_;
            dropWindowStartSec_ = 0.0;
            dropWindowCount_ = 0;
            inProbeUp_ = false;
            return;
        }

        if (isRealDrop) {
            if (nowSec < cooldownUntilSec_) return;
            if (!isOverloadDrop) {
                cleanStreakStartSec_ = nowSec;
                stableCandidateStartSec_ = nowSec;
                return;
            }
            ++dropCount_;
            if (targetFps_ > 0.5 && inProbeUp_) {
                targetFps_ = std::clamp(targetFps_ - kProbeBackoffFps, kMinFps, kMaxFps);
                probeBackoffLevel_ = (std::min)(probeBackoffLevel_ + 1, kMaxProbeBackoffLevel);
                probeWaitSec_ = kProbeBackoffSec[probeBackoffLevel_];
                inProbeUp_ = false;
                dropWindowStartSec_ = 0.0;
                dropWindowCount_ = 0;
            } else {
                if (dropWindowCount_ == 0 || nowSec - dropWindowStartSec_ > kDropWindowSec) {
                    dropWindowStartSec_ = nowSec;
                    dropWindowCount_ = 1;
                } else {
                    ++dropWindowCount_;
                }
                cleanStreakStartSec_ = nowSec;
                stableCandidateStartSec_ = nowSec;
                if (dropWindowCount_ < kDropsPerStepDown) return;

                const double previousTarget = targetFps_;
                if (targetFps_ <= 0.5) {
                    const double seed = (srcFps >= 24.0 && srcFps <= 240.0) ? srcFps : 60.0;
                    targetFps_ = std::clamp(std::floor(seed) - kStepDownFps, kMinFps, kMaxFps);
                } else {
                    const double base = (srcFps >= kMinFps && srcFps <= kMaxFps)
                        ? (std::min)(targetFps_, std::floor(srcFps))
                        : targetFps_;
                    targetFps_ = std::clamp(base - kStepDownFps, kMinFps, kMaxFps);
                }
                if (stableAnchorFps_ > 0.0 && fabs(previousTarget - stableAnchorFps_) < 0.5)
                    stableAnchorFps_ = (std::min)(stableAnchorFps_, targetFps_);
                probeWaitSec_ = kInitialProbeWaitSec;
                probeBackoffLevel_ = 0;
                inProbeUp_ = false;
                dropWindowStartSec_ = 0.0;
                dropWindowCount_ = 0;
            }
            cooldownUntilSec_ = nowSec + kStepDownCooldownSec;
            cleanStreakStartSec_ = cooldownUntilSec_;
            stableCandidateStartSec_ = cooldownUntilSec_;
            stableCandidateFps_ = targetFps_;
            publishedFps_.store(targetFps_, std::memory_order_relaxed);
            return;
        }

        if (targetFps_ <= 0.5) return;
        if (nowSec < cooldownUntilSec_) {
            cleanStreakStartSec_ = cooldownUntilSec_;
            stableCandidateStartSec_ = cooldownUntilSec_;
            return;
        }
        if (cleanStreakStartSec_ <= 0.0) cleanStreakStartSec_ = nowSec;
        if (stableCandidateStartSec_ <= 0.0) stableCandidateStartSec_ = nowSec;

        const bool reachesTarget = srcFps > 1.0 && srcFps >= targetFps_ - 4.0;
        if (!reachesTarget) {
            cleanStreakStartSec_ = nowSec;
            stableCandidateStartSec_ = nowSec;
            return;
        }
        if (fabs(targetFps_ - stableCandidateFps_) >= 0.5) {
            stableCandidateFps_ = targetFps_;
            stableCandidateStartSec_ = nowSec;
        }
        if (nowSec - stableCandidateStartSec_ >= kStableAnchorSec)
            stableAnchorFps_ = (std::max)(stableAnchorFps_, targetFps_);

        const bool fastRecovery = stableAnchorFps_ > 0.0 && targetFps_ < stableAnchorFps_ - 2.0;
        const double fastWait = inProbeUp_ ? kFastProbeStepIntervalSec : kFastRecoveryWaitSec;
        const double needCleanSec = fastRecovery
            ? (std::max)(fastWait, probeBackoffLevel_ > 0 && !inProbeUp_ ? probeWaitSec_ : 0.0)
            : (inProbeUp_ ? kProbeStepIntervalSec : probeWaitSec_);
        if ((nowSec - cleanStreakStartSec_) < needCleanSec) return;

        if (blockProbeUp) {
            inProbeUp_ = false;
            cleanStreakStartSec_ = nowSec;
            ++probeSkippedGpuBusyCount_;
            return;
        }

        if (targetFps_ >= kMaxFps - 0.5) {
            targetFps_ = 0.0;
            inProbeUp_ = false;
            probeWaitSec_ = kInitialProbeWaitSec;
            probeBackoffLevel_ = 0;
            publishedFps_.store(0.0, std::memory_order_relaxed);
            return;
        }
        targetFps_ = std::clamp(targetFps_ + (fastRecovery ? kFastRecoveryUpFps : kProbeUpFps), kMinFps, kMaxFps);
        inProbeUp_ = true;
        ++probeUpCount_;
        cleanStreakStartSec_ = nowSec;
        publishedFps_.store(targetFps_, std::memory_order_relaxed);
    }

    double AutoTargetFps() const {
        return publishedFps_.load(std::memory_order_relaxed);
    }

    double AutoTargetMs() const {
        const double fps = AutoTargetFps();
        return (fps > 0.5) ? (1000.0 / fps) : 0.0;
    }

    void GetDiag(uint32_t& outDrops, uint32_t& outProbes, bool& outInProbeUp,
                 double* outStableAnchorFps = nullptr, double* outProbeWaitSec = nullptr,
                 uint32_t* outSkippedBusy = nullptr) const {
        std::lock_guard<std::mutex> lk(mtx_);
        outDrops = dropCount_;
        outProbes = probeUpCount_;
        outInProbeUp = inProbeUp_;
        if (outStableAnchorFps) *outStableAnchorFps = stableAnchorFps_;
        if (outProbeWaitSec) *outProbeWaitSec = probeWaitSec_;
        if (outSkippedBusy) *outSkippedBusy = probeSkippedGpuBusyCount_;
    }

private:
    static constexpr double kMinFps = 20.0;
    static constexpr double kMaxFps = 120.0;
    static constexpr double kStepDownFps = 3.0;
    static constexpr double kProbeUpFps = 2.0;
    static constexpr double kFastRecoveryUpFps = 4.0;
    static constexpr double kProbeBackoffFps = 2.0;
    static constexpr double kStepDownCooldownSec = 2.0;
    static constexpr double kFakeDiscCooldownSec = 3.0;
    static constexpr double kAutoWarmupSec = 6.0;
    static constexpr double kDropWindowSec = 3.0;
    static constexpr double kStableAnchorSec = 15.0;
    static constexpr double kFastRecoveryWaitSec = 3.0;
    static constexpr double kFastProbeStepIntervalSec = 1.5;
    static constexpr double kProbeStepIntervalSec = 4.0;
    static constexpr uint32_t kDropsPerStepDown = 2;
    static constexpr int kMaxProbeBackoffLevel = 2;
    static constexpr double kInitialProbeWaitSec = 15.0;
    static constexpr double kProbeBackoffSec[] = {15.0, 25.0, 40.0};

    mutable std::mutex mtx_;
    double targetFps_ = 0.0;
    bool observing_ = false;
    double cooldownUntilSec_ = 0.0;
    double cleanStreakStartSec_ = 0.0;
    double stableCandidateStartSec_ = 0.0;
    double stableCandidateFps_ = 0.0;
    double stableAnchorFps_ = 0.0;
    double probeWaitSec_ = kInitialProbeWaitSec;
    int probeBackoffLevel_ = 0;
    bool inProbeUp_ = false;
    double dropWindowStartSec_ = 0.0;
    uint32_t dropWindowCount_ = 0;
    uint32_t dropCount_ = 0;
    uint32_t probeUpCount_ = 0;
    uint32_t probeSkippedGpuBusyCount_ = 0;
    std::atomic<double> publishedFps_{0.0};
};

inline constexpr double GameFpsLimiter::kProbeBackoffSec[];

} // namespace TwoRadeonXeFg
