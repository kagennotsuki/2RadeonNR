#pragma once
// 2RadeonNR B-Form Post-NR XeFG Engine — powered by ported FakeMichau/dlssg-to-xefg (GPL-3.0)
// core (XeFG + WaveMatrix int8 WMMA + NetworkPort + ShareFlows + XeFGSplatPadded + HalfInputs + GpuTimer).
// Loads libxess_fg.dll (1.3.1 / 1.3.4) dynamically at runtime; never bundles proprietary Intel DLLs.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#ifdef TWO_RADEON_NR_VULKAN_WORKER
#include "vulkan/vulkan_xefg_trace.h"
#endif

#include "xefg/XeFG.h"
#include "xefg/WaveMatrix.h"
#include "xefg/NetworkPort.h"
#include "xefg/RealVendor.h"
#include "xefg/Plugin.h"
#include "xefg/Timing.h"
#define TWO_RADEON_NR_SKIP_UTIL_BARRIER
#include "xefg/Util.h"
#undef TWO_RADEON_NR_SKIP_UTIL_BARRIER
#include "xefg/shaders/HalfInputs.h"

namespace TwoRadeonXeFgBridge
{
	using LogCallback = void (*)(const char* msg);
	void SetLogCallback(LogCallback cb);
	bool GetStatus(Plugin::Status& outStatus);
	void ClearStatus();
}

namespace TwoRadeonXeFg {

using Microsoft::WRL::ComPtr;

enum class StatusCode : int {
    Off = 0,
    Loading,
    Active,
    MissingDll,
    UnsupportedDll,
    ScrgbGated,
    UnsupportedFormat,
    InitFailed,
    ExecFailed,
};

struct FrameInput {
    ID3D12Resource* color = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* mv = nullptr;
    uint32_t colorW = 0, colorH = 0;
    uint32_t depthW = 0, depthH = 0;
    uint32_t mvW = 0, mvH = 0;
    float jx = 0.0f, jy = 0.0f;
    float mvScaleX = 1.0f, mvScaleY = 1.0f; // pixels per MV unit (matching NGX/DLSSG convention)
    float frameRenderTimeMs = 16.6f;
};

class Engine {
public:
    static constexpr uint32_t kMaxInterp = 5; // up to 6x (1 real + 5 interpolated)
    static constexpr uint32_t kOutputSets = 2; // Ping-Pong trays so GenThread and PresentThread never contend
    static constexpr uint32_t kXeFgOwnFrames = 3; // XeFG native flow-time accuracy up to 4x (3 generated)

    Engine() = default;
    ~Engine() { Shutdown(); }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void SetLogger(TwoRadeonXeFgBridge::LogCallback fn) {
        logFn_ = fn;
        TwoRadeonXeFgBridge::SetLogCallback(fn);
    }

    StatusCode GetStatus() const { return status_.load(std::memory_order_relaxed); }

    ID3D12Resource* Output(uint32_t setIdx, uint32_t idx) const {
        return (setIdx < kOutputSets && idx < kMaxInterp) ? outputs_[setIdx][idx].Get() : nullptr;
    }

    bool IsActive() const {
        return ctx_ != nullptr && status_.load(std::memory_order_relaxed) == StatusCode::Active;
    }

    void FormatStatus(char* out, size_t cap, int reqMult) const {
        if (!out || cap == 0) return;
        const StatusCode st = status_.load(std::memory_order_relaxed);
        switch (st) {
        case StatusCode::Off:
            snprintf(out, cap, "已关闭");
            return;
        case StatusCode::Loading:
            snprintf(out, cap, "等待首帧初始化 (%dx)", reqMult);
            return;
        case StatusCode::MissingDll:
            snprintf(out, cap, "未找到 libxess_fg.dll (请将 1.3.1/1.3.4 放入 OptiScaler\\)");
            return;
        case StatusCode::UnsupportedDll:
            snprintf(out, cap, "libxess_fg.dll 版本不兼容（需 1.3.1 或 1.3.4）");
            return;
        case StatusCode::ScrgbGated:
            snprintf(out, cap, "scRGB FP16 HDR 自动门控回退 1x（切 HDR10 或 SDR 可用）");
            return;
        case StatusCode::UnsupportedFormat:
            snprintf(out, cap, "输出格式不支持 XeFG，已回退 1x");
            return;
        case StatusCode::InitFailed:
            snprintf(out, cap, "XeFG Init 失败 (err=%d)，已回退 1x", (int)lastErr_.load(std::memory_order_relaxed));
            return;
        case StatusCode::ExecFailed:
            snprintf(out, cap, "XeFG Execute 异常 (err=%d)，已回退 1x", (int)lastErr_.load(std::memory_order_relaxed));
            return;
        case StatusCode::Active:
            break;
        }

        const auto& lib = XeFG::Library();
        const char* wmName = "默认着色器";
        if (curWavePath_ == WaveMatrix::Path::AmdIntrinsics) wmName = "WMMA (AMD)";
        else if (curWavePath_ == WaveMatrix::Path::LinAlg) wmName = "WMMA (LinAlg)";
        const auto t = Timing::Get();
        const auto prog = NetworkPort::Progress();
        if (prog.total > 0) {
            snprintf(out, cap, "运行中 %dx | XeFG %u.%u.%u | %s | 核编译 %u/%u",
                     reqMult, lib.major, lib.minor, lib.patch, wmName, prog.done, prog.total);
        } else if (t.generated > 0) {
            snprintf(out, cap, "运行中 %dx | XeFG %u.%u.%u | %s | GPU %.2fms/插帧 (%.2fms/实帧)",
                     reqMult, lib.major, lib.minor, lib.patch, wmName, t.perGenerated, t.perReal);
        } else {
            snprintf(out, cap, "运行中 %dx | XeFG %u.%u.%u | %s%s",
                     reqMult, lib.major, lib.minor, lib.patch, wmName,
                     Plugin::options.networkPort ? " + Port" : "");
        }
    }

    bool EnsureReady(ID3D12Device* dev, uint32_t outW, uint32_t outH, DXGI_FORMAT fmt, bool depInv) {
        if (!dev || outW < 64 || outH < 64) return false;

        // scRGB FP16 hard gate (Intel XeFG internal Init returns -4 on RGBA16F)
        if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
            if (status_.load(std::memory_order_relaxed) != StatusCode::ScrgbGated) {
                LogMsg("XeFG: 检测到 scRGB FP16 (fmt=10)，Intel XeFG 底层核心不支持 FP16，自动门控回退 1x 直出（切 HDR10 或 SDR 后生效）");
            }
            DestroyContextOnly();
            status_.store(StatusCode::ScrgbGated, std::memory_order_relaxed);
            Plugin::Report({ outW, outH, 0, false, false, WaveMatrix::Path::None, true, true });
            return false;
        }

        const DXGI_FORMAT typedFmt = TypedFormat(fmt);
        if (typedFmt != DXGI_FORMAT_R8G8B8A8_UNORM &&
            typedFmt != DXGI_FORMAT_B8G8R8A8_UNORM &&
            typedFmt != DXGI_FORMAT_R10G10B10A2_UNORM) {
            DestroyContextOnly();
            status_.store(StatusCode::UnsupportedFormat, std::memory_order_relaxed);
            Plugin::Report({ outW, outH, 0, false, false, WaveMatrix::Path::None, true, false });
            return false;
        }

        if (!XeFG::Load()) {
            const auto st = XeFG::State();
            status_.store(st == XeFG::LoadState::Failed ? StatusCode::MissingDll : StatusCode::UnsupportedDll,
                          std::memory_order_relaxed);
            return false;
        }

        // Probe device WMMA / XMX capabilities once per device
        if (probedDev_ != dev) {
            probedDev_ = dev;
            wmSupport_ = WaveMatrix::Prepare(dev);
            Plugin::amdIntrinsics = wmSupport_.amdIntrinsics ? Plugin::Xmx::Supported : Plugin::Xmx::Unsupported;
            Plugin::linAlg = wmSupport_.linAlg ? Plugin::Xmx::Supported : Plugin::Xmx::Unsupported;
            Plugin::cooperativeMatrices = Plugin::Xmx::Unsupported;
            Plugin::vulkan = false;
            Plugin::hudlessProvided = false;

            const int32_t autoModel = XeFG::AutoModel(dev);
            xmxSupported_ = (autoModel == 17);
            Plugin::xmx = xmxSupported_ ? Plugin::Xmx::Supported : Plugin::Xmx::Unsupported;

            char capBuf[192];
            snprintf(capBuf, sizeof(capBuf), "XeFG: 设备能力 AMD-WMMA=%d LinAlg=%d XMX=%d (Layout=%d)",
                     (int)wmSupport_.amdIntrinsics, (int)wmSupport_.linAlg,
                     (int)xmxSupported_, (int)WaveMatrix::Layout());
            LogMsg(capBuf);
        }

        const bool wantXmx = xmxSupported_ && Plugin::options.xmxNetwork.load(std::memory_order_relaxed);
        const WaveMatrix::Path wantWave = PickWavePath(wantXmx);

        if (ctx_ && dev_ == dev && curW_ == outW && curH_ == outH &&
            curFmt_ == typedFmt && curDepInv_ == depInv &&
            curWavePath_ == wantWave && curXmx_ == wantXmx) {
            return true;
        }

        DestroyContextOnly();
        status_.store(StatusCode::Loading, std::memory_order_relaxed);

        XeFG::SetMaxInterpolatedFrames(kMaxInterp);
        XeFG::OverrideModel(wantXmx ? 17 : 18);
        WaveMatrix::Use(wantWave, outW, outH);

        xefgd_handle_t newCtx = nullptr;
        {
            RealVendor::Scope vendorScope(dev);
            xefgd_result_t r = XeFG::CreateContext(dev, &newCtx);
            if (r != XEFGD_RESULT_SUCCESS || !newCtx) {
                lastErr_.store(r, std::memory_order_relaxed);
                status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
                char msg[160];
                snprintf(msg, sizeof(msg), "XeFG: CreateContext 失败 r=%d", (int)r);
                LogMsg(msg);
                return false;
            }
            XeFG::SetLoggingCallback(newCtx, XEFGD_LOGGING_LEVEL_WARNING, &Engine::LibLogCallback);

            xefgd_init_params_t ip{};
            ip.outputResolution = { outW, outH };
            ip.backBufferFormat = (uint32_t)typedFmt;
            ip.initFlags = depInv ? XEFGD_INIT_FLAG_INVERTED_DEPTH : XEFGD_INIT_FLAG_NONE;
            ip.maxInterpolatedFrames = kMaxInterp;
            ip.creationNodeMask = 1;
            ip.visibleNodeMask = 1;
            ip.uiMode = XEFGD_UI_MODE_AUTO;

            r = XeFG::Init(newCtx, ip);
            if (r != XEFGD_RESULT_SUCCESS) {
                XeFG::Destroy(newCtx);
                lastErr_.store(r, std::memory_order_relaxed);
                status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
                char msg[160];
                snprintf(msg, sizeof(msg), "XeFG: Init 失败 r=%d (%ux%u fmt=%d)", (int)r, outW, outH, (int)typedFmt);
                LogMsg(msg);
                return false;
            }
        }

        if (!CreateOutputTextures(dev, outW, outH, typedFmt)) {
            XeFG::Destroy(newCtx);
            status_.store(StatusCode::InitFailed, std::memory_order_relaxed);
            return false;
        }

        ctx_ = newCtx;
        dev_ = dev;
        curW_ = outW;
        curH_ = outH;
        curFmt_ = typedFmt;
        curDepInv_ = depInv;
        curWavePath_ = wantWave;
        curXmx_ = wantXmx;
        status_.store(StatusCode::Active, std::memory_order_relaxed);

        const auto& lib = XeFG::Library();
        char msg[224];
        snprintf(msg, sizeof(msg), "XeFG: 上下文就绪 %ux%u fmt=%d depInv=%d maxInterp=%u WMMA=%d Port=%d (DLL %u.%u.%u)",
                 outW, outH, (int)typedFmt, (int)depInv, kMaxInterp,
                 (int)wantWave, (int)Plugin::options.networkPort.load(),
                 lib.major, lib.minor, lib.patch);
        LogMsg(msg);
        return true;
    }

    // Generates a single interpolated frame `frameIndex` (1..numInterp) into outputs_[setIdx][frameIndex - 1].
    bool RecordInterpolateOne(ID3D12GraphicsCommandList* cl,
                              const FrameInput& prev, const FrameInput& next,
                              uint32_t setIdx, uint32_t frameIndex, uint32_t numInterp, bool resetHistory) {
        if (!ctx_ || !cl || setIdx >= kOutputSets || numInterp == 0 || numInterp > kMaxInterp ||
            frameIndex == 0 || frameIndex > numInterp) {
            return false;
        }
        if (!prev.color || !next.color || !prev.depth || !next.depth || !prev.mv || !next.mv) {
            return false;
        }

        const uint32_t prevGW = (std::min)(prev.depthW, prev.mvW);
        const uint32_t prevGH = (std::min)(prev.depthH, prev.mvH);
        const uint32_t nextGW = (std::min)(next.depthW, next.mvW);
        const uint32_t nextGH = (std::min)(next.depthH, next.mvH);
        if (prevGW == 0 || prevGH == 0 || nextGW == 0 || nextGH == 0) return false;

        if (frameIndex == 1) {
            Timing::RealFrame();
            DeferredDestroy::Collect();
            XeFG::SetDebugLines(Plugin::options.debugLines.load(std::memory_order_relaxed));
        }

        // Check HalfInputs usability (only when depth/mv are full output size)
        const bool halfUsable = (nextGW >= curW_ && nextGH >= curH_ && prevGW >= curW_ && prevGH >= curH_);
        Plugin::halfInputsUsable.store(halfUsable, std::memory_order_relaxed);
        const bool doHalf = halfUsable && Plugin::options.halfInputs.load(std::memory_order_relaxed);

        ID3D12Resource* usePrevDepth = prev.depth;
        ID3D12Resource* usePrevMv    = prev.mv;
        ID3D12Resource* useNextDepth = next.depth;
        ID3D12Resource* useNextMv    = next.mv;
        uint32_t usePrevGW = prevGW, usePrevGH = prevGH;
        uint32_t useNextGW = nextGW, useNextGH = nextGH;
        float prevMvScaleX = prev.mvScaleX, prevMvScaleY = prev.mvScaleY;
        float nextMvScaleX = next.mvScaleX, nextMvScaleY = next.mvScaleY;
        bool halved = false;

        if (doHalf) {
            if (frameIndex == 1) {
                halfValid_ = RunHalfInputs(cl, prev.depth, prev.mv, prevGW, prevGH, 0) &&
                             RunHalfInputs(cl, next.depth, next.mv, nextGW, nextGH, 1);
            }
            if (halfValid_) {
                halved = true;
                usePrevDepth = halfDepth_[0].Get();
                usePrevMv    = halfMv_[0].Get();
                useNextDepth = halfDepth_[1].Get();
                useNextMv    = halfMv_[1].Get();
                usePrevGW = (prevGW + 1) / 2; usePrevGH = (prevGH + 1) / 2;
                useNextGW = (nextGW + 1) / 2; useNextGH = (nextGH + 1) / 2;
                prevMvScaleX *= (float)usePrevGW / (float)prevGW;
                prevMvScaleY *= (float)usePrevGH / (float)prevGH;
                nextMvScaleX *= (float)useNextGW / (float)nextGW;
                nextMvScaleY *= (float)useNextGH / (float)nextGH;
            }
        } else {
            halfValid_ = false;
        }

        const bool smallInputs = (useNextGW < curW_ && useNextGH < curH_);
        const bool paddedSplat = halved || smallInputs;

        auto fillFrame = [&](const FrameInput& src, ID3D12Resource* dep, ID3D12Resource* mv,
                             uint32_t gw, uint32_t gh, float mvSx, float mvSy, bool rst, xefgd_frame_t& dst) {
            dst = {};
            dst.backBuffer = { src.color, {0, 0}, {src.colorW, src.colorH} };
            dst.depth = { dep, {0, 0}, {gw, gh} };
            dst.motionVectors = { mv, {0, 0}, {gw, gh} };
            dst.outputResolution[0] = (float)curW_;
            dst.outputResolution[1] = (float)curH_;
            dst.jitterOffset[0] = std::isfinite(src.jx) ? src.jx : 0.0f;
            dst.jitterOffset[1] = std::isfinite(src.jy) ? src.jy : 0.0f;
            dst.motionVectorScale[0] = (std::isfinite(mvSx) && fabsf(mvSx) > 1e-6f) ? mvSx : 1.0f;
            dst.motionVectorScale[1] = (std::isfinite(mvSy) && fabsf(mvSy) > 1e-6f) ? mvSy : 1.0f;
            dst.resetHistory = rst ? 1u : 0u;
            dst.frameRenderTime = (src.frameRenderTimeMs > 0.1f && src.frameRenderTimeMs < 500.0f)
                ? src.frameRenderTimeMs : 16.6f;
        };

        xefgd_exec_params_t ep{};
        fillFrame(prev, usePrevDepth, usePrevMv, usePrevGW, usePrevGH, prevMvScaleX, prevMvScaleY, false, ep.prev);
        fillFrame(next, useNextDepth, useNextMv, useNextGW, useNextGH, nextMvScaleX, nextMvScaleY, resetHistory, ep.next);
        ep.ppOutputs = outPtrs_[setIdx];
        ep.pOutputBases = outBases_[setIdx];
        ep.numInterpolatedFrames = (uint8_t)numInterp;
        ep.firstFrameIndex = frameIndex - 1;
        ep.frameCount = 1;

        // Deduplicated transitions COMMON -> NON_PIXEL_SHADER_RESOURCE (half textures are already in SRV)
        ID3D12Resource* uniqueIn[6] = {};
        int uniqueCount = 0;
        auto addUnique = [&](ID3D12Resource* r) {
            if (!r) return;
            for (int i = 0; i < uniqueCount; ++i) if (uniqueIn[i] == r) return;
            uniqueIn[uniqueCount++] = r;
        };
        addUnique(prev.color); addUnique(next.color);
        if (!halved) {
            addUnique(prev.depth); addUnique(next.depth);
            addUnique(prev.mv);    addUnique(next.mv);
        }

        D3D12_RESOURCE_BARRIER bars[6]{};
        for (int i = 0; i < uniqueCount; ++i) {
            bars[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bars[i].Transition.pResource = uniqueIn[i];
            bars[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            bars[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            bars[i].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
        cl->ResourceBarrier((UINT)uniqueCount, bars);

        // Upstream NetworkPort + ShareFlows + GpuTimer orchestration (matching FrameGenerator.cpp:824-832)
        const bool ownTimes = (numInterp <= kXeFgOwnFrames);
        const bool shareFlows = Plugin::options.shareFlows.load(std::memory_order_relaxed);
        const bool middle = !ownTimes || (numInterp > 1 && shareFlows);
        const float flowTime = !middle ? 0.0f : (float)frameIndex * (1.0f / (float)(numInterp + 1));
        const bool scaleFlows = !curXmx_;
        const WaveMatrix::Path portPath =
            (!curXmx_ && Plugin::options.networkPort.load(std::memory_order_relaxed))
                ? curWavePath_ : WaveMatrix::Path::None;

        NetworkPort::Begin(
            cl, portPath,
            scaleFlows ? flowTime : 0.0f,
            { (scaleFlows && numInterp > 1) ? (const void*)ctx_ : nullptr, frameIndex == 1 },
            paddedSplat);

        gpuTimer_.Begin(dev_, cl);
        const xefgd_result_t r = XeFG::Execute(ctx_, cl, ep, 0.0f);
        gpuTimer_.End(cl);
        NetworkPort::End();

        for (int i = 0; i < uniqueCount; ++i) {
            bars[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            bars[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        }
        cl->ResourceBarrier((UINT)uniqueCount, bars);

        if (r < 0) {
            lastErr_.store(r, std::memory_order_relaxed);
            status_.store(StatusCode::ExecFailed, std::memory_order_relaxed);
            if (execFailLogs_ < 10) {
                ++execFailLogs_;
                char buf[160];
                snprintf(buf, sizeof(buf), "XeFG: Execute 错误 r=%d (frame %u/%u)", (int)r, frameIndex, numInterp);
                LogMsg(buf);
            }
            return false;
        }

        status_.store(StatusCode::Active, std::memory_order_relaxed);
        if (frameIndex == 1) {
            Plugin::Report({ curW_, curH_, numInterp, false, curXmx_, curWavePath_, false, false });
        }
        return true;
    }

    void DestroyContextOnly() {
        for (uint32_t s = 0; s < kOutputSets; ++s) {
            for (uint32_t i = 0; i < kMaxInterp; ++i) {
                outputs_[s][i].Reset();
                outPtrs_[s][i] = nullptr;
            }
        }
        for (int i = 0; i < 2; ++i) {
            halfDepth_[i].Reset();
            halfMv_[i].Reset();
        }
        halfValid_ = false;
        if (ctx_) {
            XeFG::Destroy(ctx_);
            ctx_ = nullptr;
        }
        curW_ = curH_ = 0;
        curFmt_ = DXGI_FORMAT_UNKNOWN;
    }

    void Shutdown() {
        DestroyContextOnly();
        halfPso_.Reset();
        halfRs_.Reset();
        halfHeap_.Reset();
        if (dev_) {
            NetworkPort::Release(dev_);
            dev_ = nullptr;
        }
        probedDev_ = nullptr;
        TwoRadeonXeFgBridge::ClearStatus();
        status_.store(StatusCode::Off, std::memory_order_relaxed);
    }

private:
    WaveMatrix::Path PickWavePath(bool useXmx) const {
        if (useXmx) return WaveMatrix::Path::None;
        const auto picked = Plugin::ForApi(Plugin::options.waveMatrices.load(std::memory_order_relaxed), false);
        switch (picked) {
        case Plugin::WaveMatrices::Off:
            return WaveMatrix::Path::None;
        case Plugin::WaveMatrices::AmdIntrinsics:
            return wmSupport_.amdIntrinsics ? WaveMatrix::Path::AmdIntrinsics : WaveMatrix::Path::None;
        case Plugin::WaveMatrices::LinAlg:
            return wmSupport_.linAlg ? WaveMatrix::Path::LinAlg : WaveMatrix::Path::None;
        case Plugin::WaveMatrices::Auto:
        default:
            if (wmSupport_.amdIntrinsics) return WaveMatrix::Path::AmdIntrinsics;
            if (wmSupport_.linAlg) return WaveMatrix::Path::LinAlg;
            return WaveMatrix::Path::None;
        }
    }

    bool CreateOutputTextures(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        for (uint32_t s = 0; s < kOutputSets; ++s) {
            for (uint32_t i = 0; i < kMaxInterp; ++i) {
                outputs_[s][i].Reset();
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&outputs_[s][i])))) {
                    return false;
                }
                outPtrs_[s][i] = outputs_[s][i].Get();
                outBases_[s][i] = { 0, 0 };
            }
        }
        return true;
    }

    bool EnsureHalfPass(uint32_t srcW, uint32_t srcH) {
        if (!dev_) return false;
        if (!halfPso_) {
            D3D12_DESCRIPTOR_RANGE ranges[2]{};
            ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[0].NumDescriptors = 2;
            ranges[0].BaseShaderRegister = 0;
            ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[1].NumDescriptors = 2;
            ranges[1].BaseShaderRegister = 0;
            ranges[1].OffsetInDescriptorsFromTableStart = 2;

            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants = { 0, 0, 7 };
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 2, ranges };

            D3D12_ROOT_SIGNATURE_DESC rsd{ 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
            ComPtr<ID3DBlob> sig, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
                FAILED(dev_->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&halfRs_)))) {
                return false;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = halfRs_.Get();
            pd.CS = { HalfInputs, sizeof(HalfInputs) };
            if (FAILED(dev_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&halfPso_)))) {
                return false;
            }
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = kHalfSets * 4;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&halfHeap_)))) {
                return false;
            }
        }
        const uint32_t hw = (srcW + 1) / 2;
        const uint32_t hh = (srcH + 1) / 2;
        if (halfDepth_[0] && halfDepth_[0]->GetDesc().Width == hw && halfDepth_[0]->GetDesc().Height == hh) {
            return true;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        for (int i = 0; i < 2; ++i) {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = hw; rd.Height = hh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            rd.Format = DXGI_FORMAT_R32_FLOAT;
            halfDepth_[i].Reset();
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&halfDepth_[i]))))
                return false;
            rd.Format = DXGI_FORMAT_R16G16_FLOAT;
            halfMv_[i].Reset();
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&halfMv_[i]))))
                return false;
        }
        return true;
    }

    bool RunHalfInputs(ID3D12GraphicsCommandList* cl, ID3D12Resource* dep, ID3D12Resource* mv,
                       uint32_t srcW, uint32_t srcH, int slot) {
        if (!EnsureHalfPass(srcW, srcH)) return false;
        const uint32_t hw = (srcW + 1) / 2;
        const uint32_t hh = (srcH + 1) / 2;
        const uint32_t inc = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const uint32_t first = (halfNext_++ % kHalfSets) * 4;
        auto cpu = halfHeap_->GetCPUDescriptorHandleForHeapStart();
        auto gpu = halfHeap_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += (size_t)first * inc;
        gpu.ptr += (uint64_t)first * inc;

        auto mkSrv = [&](ID3D12Resource* r, DXGI_FORMAT f) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = TypedFormat(f);
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            dev_->CreateShaderResourceView(r, &d, cpu);
            cpu.ptr += inc;
        };
        auto mkUav = [&](ID3D12Resource* r, DXGI_FORMAT f) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.Format = f;
            d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev_->CreateUnorderedAccessView(r, nullptr, &d, cpu);
            cpu.ptr += inc;
        };
        mkSrv(dep, dep->GetDesc().Format);
        mkSrv(mv, mv->GetDesc().Format);
        mkUav(halfDepth_[slot].Get(), DXGI_FORMAT_R32_FLOAT);
        mkUav(halfMv_[slot].Get(), DXGI_FORMAT_R16G16_FLOAT);

        auto xefgBar = [](ID3D12GraphicsCommandList* c, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            if (before == after) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            c->ResourceBarrier(1, &b);
        };
        const uint32_t c[7] = { 0, 0, 0, 0, srcW, srcH, curDepInv_ ? 1u : 0u };
        ID3D12DescriptorHeap* heaps[] = { halfHeap_.Get() };
        xefgBar(cl, dep, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        xefgBar(cl, mv, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        xefgBar(cl, halfDepth_[slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        xefgBar(cl, halfMv_[slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(halfRs_.Get());
        cl->SetPipelineState(halfPso_.Get());
        cl->SetComputeRoot32BitConstants(0, 7, c, 0);
        cl->SetComputeRootDescriptorTable(1, gpu);
        cl->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
        xefgBar(cl, dep, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        xefgBar(cl, mv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        xefgBar(cl, halfDepth_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        xefgBar(cl, halfMv_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return true;
    }

    static void LibLogCallback(const char* msg, xefgd_logging_level_t level, void*) {
        (void)msg;
        (void)level;
    }

    void LogMsg(const char* msg) const {
        if (logFn_ && msg) logFn_(msg);
    }

    TwoRadeonXeFgBridge::LogCallback logFn_ = nullptr;
    xefgd_handle_t ctx_ = nullptr;
    ID3D12Device* dev_ = nullptr;
    ID3D12Device* probedDev_ = nullptr;
    WaveMatrix::Support wmSupport_{};
    bool xmxSupported_ = false;
    WaveMatrix::Path curWavePath_ = WaveMatrix::Path::None;
    bool curXmx_ = false;
    uint32_t curW_ = 0, curH_ = 0;
    DXGI_FORMAT curFmt_ = DXGI_FORMAT_UNKNOWN;
    bool curDepInv_ = false;

    ComPtr<ID3D12Resource> outputs_[kOutputSets][kMaxInterp];
    ID3D12Resource* outPtrs_[kOutputSets][kMaxInterp]{};
    xefgd_2d_t outBases_[kOutputSets][kMaxInterp]{};

    static constexpr uint32_t kHalfSets = 16;
    ComPtr<ID3D12RootSignature> halfRs_;
    ComPtr<ID3D12PipelineState> halfPso_;
    ComPtr<ID3D12DescriptorHeap> halfHeap_;
    ComPtr<ID3D12Resource> halfDepth_[2];
    ComPtr<ID3D12Resource> halfMv_[2];
    uint32_t halfNext_ = 0;
    bool halfValid_ = false;

    GpuTimer gpuTimer_;
    std::atomic<StatusCode> status_{ StatusCode::Off };
    std::atomic<int32_t> lastErr_{ 0 };
    uint32_t execFailLogs_ = 0;
};

// Bounded 9-frame moving mean frame pacer (replaces EMA to avoid post-hitch surge)
class BoundedPacer {
public:
    static constexpr int kWindow = 9;

    BoundedPacer() {
        QueryPerformanceFrequency(&qpcFreq_);
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    ~BoundedPacer() {
        if (timer_) { CloseHandle(timer_); timer_ = nullptr; }
    }

    void Reset() {
        count_ = 0;
        pos_ = 0;
        prevQpc_ = 0;
    }

    double NoteArrival(int64_t qpcNow, bool discontinuity) {
        if (discontinuity || qpcFreq_.QuadPart <= 0) {
            Reset();
            prevQpc_ = qpcNow;
            return meanMs_;
        }
        if (prevQpc_ > 0 && qpcNow > prevQpc_) {
            const double dtMs = (double)(qpcNow - prevQpc_) * 1000.0 / (double)qpcFreq_.QuadPart;
            if (dtMs >= 500.0) {
                Reset();
            } else if (dtMs > 0.5) {
                ring_[pos_] = dtMs;
                pos_ = (pos_ + 1) % kWindow;
                if (count_ < kWindow) ++count_;
                double sum = 0.0;
                for (int i = 0; i < count_; ++i) sum += ring_[i];
                meanMs_ = sum / (double)count_;
            }
        }
        prevQpc_ = qpcNow;
        return meanMs_;
    }

    double MeanMs() const { return meanMs_; }
    int64_t Freq() const { return qpcFreq_.QuadPart; }

    static int64_t NowQpc() {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    void WaitUntilQpc(int64_t targetQpc, const std::atomic<bool>& abortFlag) const {
        if (qpcFreq_.QuadPart <= 0) return;
        for (;;) {
            if (abortFlag.load(std::memory_order_acquire)) return;
            const int64_t now = NowQpc();
            if (now >= targetQpc) return;
            const double remMs = (double)(targetQpc - now) * 1000.0 / (double)qpcFreq_.QuadPart;
            if (remMs > 1.0 && timer_) {
                const double sleepMs = (std::min)(remMs - 0.5, 4.0);
                LARGE_INTEGER due{};
                due.QuadPart = -(LONGLONG)(sleepMs * 10000.0);
                if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer_, 10);
                    continue;
                }
            }
            if (remMs > 0.25) {
                SwitchToThread();
            } else {
                YieldProcessor();
            }
        }
    }

private:
    LARGE_INTEGER qpcFreq_{};
    HANDLE timer_ = nullptr;
    double ring_[kWindow]{};
    int count_ = 0;
    int pos_ = 0;
    int64_t prevQpc_ = 0;
    double meanMs_ = 16.6;
};

// Phase-locked input moment clock: smooths raw game-frame arrival stamps into steady logical
// moments M(i) so single-frame arrival jitter does not bend visual playback speed.
class PhaseClock {
public:
    void Reset() {
        everySec_ = 0.0;
        momentSec_ = 0.0;
        lastStampSec_ = 0.0;
        known_ = 0;
        offBeat_ = 0;
        spanCount_ = 0;
        spanPos_ = 0;
    }

    double Filter(double stampSec, bool discontinuity, bool evenPacing) {
        if (discontinuity || known_ == 0 || lastStampSec_ <= 0.0 || stampSec <= lastStampSec_) {
            Reset();
            everySec_ = 1.0 / 60.0;
            momentSec_ = stampSec;
            lastStampSec_ = stampSec;
            known_ = 1;
            return momentSec_;
        }
        const double rawSpan = stampSec - lastStampSec_;
        lastStampSec_ = stampSec;
        if (rawSpan >= 0.25) {
            Reset();
            everySec_ = 1.0 / 60.0;
            momentSec_ = stampSec;
            lastStampSec_ = stampSec;
            known_ = 1;
            return momentSec_;
        }
        if (known_ == 1) {
            everySec_ = std::clamp(rawSpan, 0.002, 0.12);
            momentSec_ = stampSec;
            known_ = 2;
            PushSpan(rawSpan);
            return momentSec_;
        }
        PushSpan(rawSpan);
        const double prevMoment = momentSec_;
        const double pred = prevMoment + everySec_;
        const double off = stampSec - pred;
        const double posHold = evenPacing ? 1.0 : 0.6;
        const double negHold = 0.6;

        if (off <= posHold * everySec_ && -off <= negHold * everySec_) {
            const double alphaEvery = (known_ < 30) ? 0.10 : 0.04;
            const double alphaMom   = (known_ < 30) ? 0.12 : 0.06;
            everySec_ = std::clamp(everySec_ + alphaEvery * (rawSpan - everySec_), 0.002, 0.12);
            momentSec_ = pred + alphaMom * off;
            if (known_ < 1000) ++known_;
            offBeat_ = 0;
        } else {
            ++offBeat_;
            if (offBeat_ >= 3 || fabs(off) > 3.5 * everySec_) {
                everySec_ = std::clamp(RecentSpanMean(), 0.002, 0.12);
                momentSec_ = (fabs(off) > 3.5 * everySec_)
                    ? stampSec
                    : std::clamp(stampSec, prevMoment + 0.5 * everySec_, prevMoment + 2.0 * everySec_);
                known_ = 2;
                offBeat_ = 0;
            } else {
                momentSec_ = std::clamp(stampSec, prevMoment + 0.5 * everySec_, prevMoment + 2.0 * everySec_);
            }
        }
        if (momentSec_ <= prevMoment) momentSec_ = prevMoment + 0.001;
        return momentSec_;
    }

    double EveryMs() const { return everySec_ * 1000.0; }

private:
    void PushSpan(double s) {
        spans_[spanPos_] = s;
        spanPos_ = (spanPos_ + 1) % 8;
        if (spanCount_ < 8) ++spanCount_;
    }
    double RecentSpanMean() const {
        if (spanCount_ <= 0) return everySec_;
        double sum = 0.0;
        for (int i = 0; i < spanCount_; ++i) sum += spans_[i];
        return sum / (double)spanCount_;
    }

    double everySec_ = 1.0 / 60.0;
    double momentSec_ = 0.0;
    double lastStampSec_ = 0.0;
    int known_ = 0;
    int offBeat_ = 0;
    double spans_[8]{};
    int spanCount_ = 0;
    int spanPos_ = 0;
};

// Unified (moment + delay) presentation scheduler:
// Every frame (real N and interpolated N.1..N.(M-1)) is displayed at `its_moment + delay`,
// where `delay` tracks a 96-pair sliding window of required lead time via an asymmetric slow ratchet
// (+1.0 ms/pair up, -0.05 ms/pair down) — eliminating seam jitter AND preventing unbounded drift.
class MomentDelayPacer {
public:
    static constexpr int kNeeds = 96;
    static constexpr int kSettled = 6;

    MomentDelayPacer() {
        QueryPerformanceFrequency(&qpcFreq_);
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    ~MomentDelayPacer() {
        if (timer_) { CloseHandle(timer_); timer_ = nullptr; }
    }

    void Reset() {
        count_ = 0;
        pos_ = 0;
        settled_ = false;
        delaySec_ = 0.0;
        usualSpanSec_ = 0.0;
    }

    double NowSec() const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return (qpcFreq_.QuadPart > 0) ? ((double)now.QuadPart / (double)qpcFreq_.QuadPart) : 0.0;
    }

    double QpcToSec(int64_t qpc) const {
        return (qpcFreq_.QuadPart > 0) ? ((double)qpc / (double)qpcFreq_.QuadPart) : 0.0;
    }

    // Updates `delaySec_` for pair (m0 -> m1) whose XeFG outputs completed at `genDoneSec`,
    // and returns the unified delay (seconds) to add to every frame's moment in this pair.
    double UpdateDelay(double m0, double m1, double prevArrivalSec, double genDoneSec,
                       int mult, int queueTarget
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                       , VulkanXeFgTrace::Delay* trace = nullptr
#endif
                       ) {
        const double span = (std::max)(0.002, m1 - m0);
        const double step = span / (double)(std::max)(mult, 1);

        // Reject irregular idle/menu spikes so a single pause never poisons `delay`
        const bool irregular = (usualSpanSec_ > 0.0 && span > (std::max)(2.5 * usualSpanSec_, usualSpanSec_ + 0.025));
#ifdef TWO_RADEON_NR_VULKAN_WORKER
        if (trace) trace->ignored = irregular;
#endif
        usualSpanSec_ = (usualSpanSec_ > 0.0)
            ? (usualSpanSec_ + (irregular ? 0.04 : 0.12) * (span - usualSpanSec_))
            : span;

        if (!irregular) {
            // Minimum delay so frame N (at m0 + delay) >= genDoneSec (when pkt arrives at PresentThread),
            // clamped to Ping-Pong 2-tray capacity so a single hitch can NEVER wedge PresentThread behind GenThread.
            const double maxCap = (std::min)(2.2 * span, 0.110);
            const double need = std::clamp((std::max)(genDoneSec - m0, prevArrivalSec - m0), 0.002, maxCap);
            needs_[pos_] = need;
            pos_ = (pos_ + 1) % kNeeds;
            if (count_ < kNeeds) ++count_;

            double sorted[kNeeds];
            for (int i = 0; i < count_; ++i) sorted[i] = needs_[i];
            std::sort(sorted, sorted + count_);

            const int idxP90 = (std::min)(count_ - 1, (count_ * 9) / 10);
            const int idxP95 = (std::min)(count_ - 1, (count_ * 19) / 20);
            double wanted = sorted[idxP90] + 0.0005; // default QT=1: P90 + 0.5ms (immune to single-frame spikes)
            if (queueTarget <= 0) {
                wanted = sorted[count_ / 2]; // QT=0: median (lowest latency)
            } else if (queueTarget >= 2) {
                wanted = sorted[idxP95] + 0.5 * step; // QT=2: P95 + half step (smoothest)
            }
            wanted = std::clamp(wanted, 0.002, maxCap);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            if (trace) {
                trace->rawNeed = (std::max)(genDoneSec - m0, prevArrivalSec - m0);
                trace->cap = maxCap;
                trace->wanted = wanted;
            }
#endif

            if (!settled_) {
                delaySec_ = wanted;
                if (count_ >= kSettled) settled_ = true;
            } else if (wanted > delaySec_) {
                delaySec_ = (std::min)(wanted, delaySec_ + 0.001); // <= +1.0 ms/pair
            } else {
                delaySec_ = (std::max)(wanted, delaySec_ - 0.0005); // <= -0.5 ms/pair (recovers in ~2-3s, invisible per interp frame)
            }
        }
        return delaySec_;
    }

    double DelayMs() const { return delaySec_ * 1000.0; }

    void WaitUntilSec(double targetSec, const std::atomic<bool>& abortFlag) const {
        if (qpcFreq_.QuadPart <= 0) return;
        const int64_t targetQpc = (int64_t)(targetSec * (double)qpcFreq_.QuadPart);
        for (;;) {
            if (abortFlag.load(std::memory_order_acquire)) return;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= targetQpc) return;
            const double remMs = (double)(targetQpc - now.QuadPart) * 1000.0 / (double)qpcFreq_.QuadPart;
            if (remMs > 1.0 && timer_) {
                const double sleepMs = (std::min)(remMs - 0.5, 4.0);
                LARGE_INTEGER due{};
                due.QuadPart = -(LONGLONG)(sleepMs * 10000.0);
                if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer_, 10);
                    continue;
                }
            }
            if (remMs > 0.25) {
                SwitchToThread();
            } else {
                YieldProcessor();
            }
        }
    }

private:
    LARGE_INTEGER qpcFreq_{};
    HANDLE timer_ = nullptr;
    double needs_[kNeeds]{};
    int count_ = 0;
    int pos_ = 0;
    bool settled_ = false;
    double delaySec_ = 0.0;
    double usualSpanSec_ = 0.0;
};

// High-precision game-Present FPS limiter (equivalent to OptiScaler / RTSS frame limiter):
// Supports Off (0), Auto-fit secondary GPU budget (1), and Manual fixed FPS (2).
class GameFpsLimiter {
public:
    GameFpsLimiter() {
        QueryPerformanceFrequency(&qpcFreq_);
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    ~GameFpsLimiter() {
        if (timer_) { CloseHandle(timer_); timer_ = nullptr; }
    }

    void Reset() {
        nextDeadlineSec_ = 0.0;
    }

    void UpdateAutoBudget(double nrMs, double fgRealMs, double genWaitMs, int fgJobPending, bool hadDrop) {
        const double estGpuMs = (nrMs > 0.5 ? nrMs : 11.0) + (fgRealMs > 0.5 ? fgRealMs : 8.0);
        const double rawNeedMs = (std::max)(estGpuMs, genWaitMs) * 1.12;
        double target = autoTargetMs_.load(std::memory_order_relaxed);
        if (target <= 0.0) {
            target = std::clamp(rawNeedMs, 8.33, 50.0);
        } else {
            const double alpha = (rawNeedMs > target) ? 0.08 : 0.02;
            target += alpha * (rawNeedMs - target);
            if (hadDrop || fgJobPending >= 2) {
                target += 0.35;
            } else if (fgJobPending == 0 && target > rawNeedMs) {
                target = (std::max)(rawNeedMs, target - 0.05);
            }
            target = std::clamp(target, 8.33, 50.0);
        }
        autoTargetMs_.store(target, std::memory_order_relaxed);
    }

    double AutoTargetMs() const { return autoTargetMs_.load(std::memory_order_relaxed); }
    double AutoTargetFps() const {
        const double ms = AutoTargetMs();
        return (ms > 0.5) ? (1000.0 / ms) : 0.0;
    }

    // Returns actual slept milliseconds (>= 0.0). No-op when mode <= 0.
    double Pace(int mode, int manualFps, const std::atomic<bool>& abortFlag) {
        if (mode <= 0 || qpcFreq_.QuadPart <= 0) {
            nextDeadlineSec_ = 0.0;
            return 0.0;
        }
        double targetSec = 0.0;
        if (mode == 2) {
            const int fps = std::clamp(manualFps, 20, 120);
            targetSec = 1.0 / (double)fps;
        } else {
            const double ms = autoTargetMs_.load(std::memory_order_relaxed);
            if (ms <= 0.5) return 0.0;
            targetSec = std::clamp(ms, 8.33, 50.0) / 1000.0;
        }

        const double now = NowSec();
        if (nextDeadlineSec_ <= 0.0 || (now - nextDeadlineSec_) > 0.15) {
            nextDeadlineSec_ = now + targetSec;
            return 0.0;
        }
        double sleptMs = 0.0;
        if (now < nextDeadlineSec_) {
            WaitUntilSec(nextDeadlineSec_, abortFlag);
            sleptMs = (std::max)(0.0, (NowSec() - now) * 1000.0);
        }
        const double after = NowSec();
        nextDeadlineSec_ += targetSec;
        if (after > nextDeadlineSec_ + targetSec) {
            nextDeadlineSec_ = after + targetSec;
        }
        return sleptMs;
    }

private:
    double NowSec() const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return (qpcFreq_.QuadPart > 0) ? ((double)now.QuadPart / (double)qpcFreq_.QuadPart) : 0.0;
    }
    void WaitUntilSec(double targetSec, const std::atomic<bool>& abortFlag) const {
        const int64_t targetQpc = (int64_t)(targetSec * (double)qpcFreq_.QuadPart);
        for (;;) {
            if (abortFlag.load(std::memory_order_acquire)) return;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= targetQpc) return;
            const double remMs = (double)(targetQpc - now.QuadPart) * 1000.0 / (double)qpcFreq_.QuadPart;
            if (remMs > 1.2 && timer_) {
                const double sleepMs = (std::min)(remMs - 0.8, 4.0);
                LARGE_INTEGER due{};
                due.QuadPart = -(LONGLONG)(sleepMs * 10000.0);
                if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer_, 10);
                    continue;
                }
            }
            if (remMs > 0.25) SwitchToThread();
            else YieldProcessor();
        }
    }

    LARGE_INTEGER qpcFreq_{};
    HANDLE timer_ = nullptr;
    double nextDeadlineSec_ = 0.0;
    std::atomic<double> autoTargetMs_{0.0};
};

} // namespace TwoRadeonXeFg
