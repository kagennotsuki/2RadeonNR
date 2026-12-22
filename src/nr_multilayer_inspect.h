#pragma once

// Verbatim-aligned port of DLSSNR-AMD 0.1.1-alpha-hotfix multi-layer NR chain,
// per-layer network/processing/passes/toggle-key, [Inspect] (wilsjo2_inspect.comp +
// hold_frame + inspect_show), and per-layer GPU timestamp telemetry.

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "nr_core_extensions.h"
#include "nr_processing_params.h"

namespace NrMultiLayer {

inline constexpr int kMaxLayers = 4;

struct LayerConfig {
    bool enabled = true;
    int network = -1;               // -1 = [Global]; AMD: 0..3 (nr::NetworkChoice); NV: 1=Model A, 2=Model B
    TwoRadeonNrLayerControls ctrl{1.0f, 0u, 1.0f, 1.0f, -1.0f, 0u};
    bool preHistory = true;
    float postHistory = 1.0f;
    bool newNoise = true;
    NrProcessing::Profile processing{};
    // Item 5: per-layer Passes (0=Legacy 传统真实多趟, 1=Fast 快速叠层)
    std::uint32_t passesMode = 1u;
    std::uint32_t legacyPasses = 1u;
    bool unlockPasses = false;
    bool passFollow[3] = {true, true, true};
    TwoRadeonNrLayerControls passCtrl[3] = {
        {1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u},
        {1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u},
        {1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u},
    };
    // Per-layer Fast Passes settings (Layer 0 stays synced with global g_fast*)
    bool fastEnabled = false;
    int fastMethod = 4;             // 0=Interleaved, 1=Extrapolation, 2=Feedback, 3=Hybrid, 4=EditStrength
    int fastIlPasses = 3;
    int fastIlPreset = 1;
    bool fastIlDepthDisocclusion = true;
    float fastEditStrength = 2.0f;
    float fastPasses[3] = {3.0f, 3.0f, 3.0f};
    bool fastHaloLimit[3] = {false, false, false};
    float fastFine[3] = {0.0f, 1.0f, 1.0f};
};

// Mirrors upstream nr::pe::InspectConfig (windows/src/pe/nr_pe_config.hpp:151-166)
struct InspectConfig {
    std::uint32_t compare = 0u;     // 0=off, 1=side by side, 2=wipe
    float split = 0.5f;             // 0..1 wipe cut
    float zoom = 1.0f;              // 1..2 side-by-side zoom
    bool swap = false;              // true = NR on the left
    int layer = 0;                  // 0 = final picture (whole chain), 1..4 = layer N alone
    std::uint32_t debugView = 0u;   // 0=off, 1=network input, 2=network output, 3=delta x20
    bool applyModel = true;         // false = run network but do not apply answer to picture
    bool hold = false;              // freeze chosen layer's input frame
    bool skinMask = false;          // wilsjo2 skin weight view
    bool active() const { return compare != 0u || debugView != 0u || !applyModel || hold || skinMask; }
};

struct LayerLiveStatus {
    bool configured = false;
    bool enabled = false;
    bool flipped = false;
    bool ran = false;
    bool produced = false;
    float gpuMs = 0.0f;
    int processingMode = 0;
    char runningNet[96]{};
};

// Global state owned by the plugin, protected by mutex / atomics
struct ChainState {
    std::mutex mu;
    int count = 1;                  // 1..4
    int selectedLayer = 0;          // 0..3 UI selection
    std::array<LayerConfig, kMaxLayers> layers{};
    InspectConfig inspect{};
    std::array<std::atomic<int>, kMaxLayers> toggleVk{};
    std::array<std::atomic<bool>, kMaxLayers> flipped{};
    std::mutex statusMu;
    std::array<LayerLiveStatus, kMaxLayers> live{};

    ChainState() {
        for (int i = 0; i < kMaxLayers; ++i) {
            layers[i].enabled = true;
            layers[i].network = -1;
            layers[i].ctrl = {1.0f, 0u, (i == 0) ? 1.0f : 0.0f, 1.0f, -1.0f, 0u};
            layers[i].processing.mode = NrProcessing::RenoDx;
            layers[i].passesMode = (i == 0) ? 1u : 0u;
            layers[i].legacyPasses = 1u;
            toggleVk[i].store(0, std::memory_order_relaxed);
            flipped[i].store(false, std::memory_order_relaxed);
        }
    }
};

inline ChainState g_chain;

inline bool IsLayerFlipped(int idx) {
    if (idx < 0 || idx >= kMaxLayers) return false;
    return g_chain.flipped[idx].load(std::memory_order_relaxed);
}

inline bool IsLayerEffectivelyEnabled(const LayerConfig& lc, int idx) {
    return lc.enabled != IsLayerFlipped(idx);
}

inline NrProcessing::LayerExtra BuildLayerExtra(const LayerConfig& lc, int layerIdx, const InspectConfig& ic) {
    NrProcessing::LayerExtra e{};
    e.size = sizeof(e);
    e.version = NrProcessing::kLayerExtraVersion;
    e.layerNumber = layerIdx + 1;
    e.network = lc.network;
    e.passesMode = lc.passesMode;
    e.legacyPasses = std::clamp(lc.legacyPasses, 1u, lc.unlockPasses ? 30u : 4u);
    e.unlockPasses = lc.unlockPasses ? 1u : 0u;
    for (int k = 0; k < 3; ++k) {
        e.passFollow[k] = lc.passFollow[k] ? 1u : 0u;
        e.passIntensity[k] = lc.passCtrl[k].intensity;
        e.passStyle[k] = lc.passCtrl[k].style;
        e.passLocalTone[k] = lc.passCtrl[k].localTone;
        e.passLocalStruct[k] = lc.passCtrl[k].localStruct;
        e.passSkinStruct[k] = lc.passCtrl[k].skinStruct;
        e.passAutoMask[k] = lc.passCtrl[k].useAutoMask;
    }
    const bool targeted = (ic.layer == 0) || (ic.layer == (layerIdx + 1));
    e.debugView = targeted ? std::min(ic.debugView, 3u) : 0u;
    e.showSkinMask = (targeted && ic.skinMask) ? 1u : 0u;
    return e;
}

// -----------------------------------------------------------------------------
// Verbatim HLSL port of upstream windows/shaders/wilsjo2/wilsjo2_inspect.comp
// -----------------------------------------------------------------------------
inline const char* kInspectHlsl = R"(
cbuffer InspectCB : register(b0) {
    uint Width;
    uint Height;
    uint CompareMode;
    uint CompareSwap;
    uint ApplyModel;
    float CompareSplit;
    float CompareZoom;
    uint Pad0;
};
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
RWTexture2D<float4> u0 : register(u0);
SamplerState s0 : register(s0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    int2 p = int2(tid.xy);
    if (p.x >= int(Width) || p.y >= int(Height)) return;
    if (ApplyModel == 0u) {
        u0[p] = t0.Load(int3(p, 0));
        return;
    }
    float2 uv = (float2(p) + 0.5) / float2(float(Width), float(Height));
    bool off_side = false;
    bool divider = false;
    bool outside = false;
    float2 at = uv;
    if (CompareMode == 1u) {
        off_side = (uv.x < 0.5) != (CompareSwap != 0u);
        float2 c = float2(uv.x < 0.5 ? uv.x * 2.0 : uv.x * 2.0 - 1.0, uv.y) - 0.5;
        at = float2(0.5 + c.x / CompareZoom, 0.5 + c.y * 2.0 / CompareZoom);
        outside = at.x < 0.0 || at.x > 1.0 || at.y < 0.0 || at.y > 1.0;
        divider = abs(uv.x - 0.5) < (1.0 / float(Width));
    } else if (CompareMode == 2u) {
        off_side = (uv.x < CompareSplit) != (CompareSwap != 0u);
        divider = CompareSplit > 0.0 && CompareSplit < 1.0 && abs(uv.x - CompareSplit) < (1.0 / float(Width));
    }
    float4 v;
    if (divider) v = float4(1.0, 1.0, 1.0, 1.0);
    else if (outside) v = float4(0.0, 0.0, 0.0, 1.0);
    else if (CompareMode == 1u) v = off_side ? t0.SampleLevel(s0, at, 0.0) : t1.SampleLevel(s0, at, 0.0);
    else v = off_side ? t0.Load(int3(p, 0)) : t1.Load(int3(p, 0));
    u0[p] = v;
}
)";

struct InspectGpu {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12Resource> offTex;
    Microsoft::WRL::ComPtr<ID3D12Resource> onTex;
    Microsoft::WRL::ComPtr<ID3D12Resource> holdTex;
    D3D12_RESOURCE_STATES offState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES onState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES holdState = D3D12_RESOURCE_STATE_COMMON;
    UINT texW = 0, texH = 0;
    DXGI_FORMAT texFmt = DXGI_FORMAT_UNKNOWN;
    bool held = false;
    int heldLayer = -1;
    bool pipeTried = false;
    bool pipeOk = false;

    static void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* res,
                           D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (!cl || !res || before == after) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        cl->ResourceBarrier(1, &b);
    }

    static DXGI_FORMAT ViewFmt(DXGI_FORMAT f) {
        switch (f) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            default: return f;
        }
    }

    bool EnsurePipeline(ID3D12Device* dev) {
        if (pipeOk) return true;
        if (pipeTried || !dev) return false;
        pipeTried = true;

        Microsoft::WRL::ComPtr<ID3DBlob> cs, err, rsBlob;
        if (FAILED(D3DCompile(kInspectHlsl, std::strlen(kInspectHlsl), "wilsjo2_inspect.hlsl",
                              nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                              cs.GetAddressOf(), err.GetAddressOf()))) {
            return false;
        }

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 2;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 2;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 8;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &samp;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), err.GetAddressOf())))
            return false;
        if (FAILED(dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(rs.GetAddressOf()))))
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC psd{};
        psd.pRootSignature = rs.Get();
        psd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        if (FAILED(dev->CreateComputePipelineState(&psd, IID_PPV_ARGS(pso.GetAddressOf()))))
            return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 3;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()))))
            return false;

        pipeOk = true;
        return true;
    }

    bool EnsureTex(ID3D12Device* dev, Microsoft::WRL::ComPtr<ID3D12Resource>& tex,
                   D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt, UINT w, UINT h) {
        if (tex) {
            const auto d = tex->GetDesc();
            if (d.Format == fmt && d.Width == w && d.Height == h) return true;
            tex.Reset();
            st = D3D12_RESOURCE_STATE_COMMON;
        }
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
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(tex.GetAddressOf())))) {
            return false;
        }
        st = D3D12_RESOURCE_STATE_COMMON;
        return true;
    }

    // Mirrors upstream inspect_copy (nr_asi_main.cpp:1031-1042)
    bool CopySnapshot(ID3D12Device* dev, ID3D12GraphicsCommandList* cl,
                      Microsoft::WRL::ComPtr<ID3D12Resource>& dst, D3D12_RESOURCE_STATES& dstState,
                      ID3D12Resource* src, D3D12_RESOURCE_STATES srcState) {
        if (!dev || !cl || !src) return false;
        const auto d = src->GetDesc();
        if (!EnsureTex(dev, dst, dstState, d.Format, UINT(d.Width), d.Height)) return false;
        Transition(cl, src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(cl, dst.Get(), dstState, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(dst.Get(), src);
        Transition(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState);
        Transition(cl, dst.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        dstState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        return true;
    }

    // Mirrors upstream hold_frame (nr_asi_main.cpp:1066-1103).
    // Returns true if hold was just released (caller should reset layer history).
    bool ApplyHold(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, const InspectConfig& ic,
                   int targetLayer, ID3D12Resource* frame, D3D12_RESOURCE_STATES frameState) {
        bool released = false;
        if (!ic.hold) {
            if (held) { released = true; held = false; heldLayer = -1; }
            return released;
        }
        if (held && heldLayer != targetLayer) {
            released = true;
            held = false;
        }
        heldLayer = targetLayer;
        const auto d = frame->GetDesc();
        if (held && holdTex) {
            const auto k = holdTex->GetDesc();
            if (k.Format != d.Format || k.Width != d.Width || k.Height != d.Height) {
                released = true;
                held = false;
            }
        }
        if (!held) {
            if (!EnsureTex(dev, holdTex, holdState, d.Format, UINT(d.Width), d.Height)) return released;
            Transition(cl, frame, frameState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(cl, holdTex.Get(), holdState, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(holdTex.Get(), frame);
            Transition(cl, frame, D3D12_RESOURCE_STATE_COPY_SOURCE, frameState);
            Transition(cl, holdTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            holdState = D3D12_RESOURCE_STATE_COPY_SOURCE;
            held = true;
            return released;
        }
        Transition(cl, holdTex.Get(), holdState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(cl, frame, frameState, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(frame, holdTex.Get());
        Transition(cl, frame, D3D12_RESOURCE_STATE_COPY_DEST, frameState);
        holdState = D3D12_RESOURCE_STATE_COPY_SOURCE;
        return released;
    }

    // Mirrors upstream inspect_show (nr_asi_main.cpp:1045-1062)
    void Show(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, const InspectConfig& ic,
              ID3D12Resource* frame, D3D12_RESOURCE_STATES frameState) {
        if (!offTex || !dev || !cl || !frame) return;
        if (!ic.applyModel) {
            Transition(cl, offTex.Get(), offState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(cl, frame, frameState, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(frame, offTex.Get());
            Transition(cl, frame, D3D12_RESOURCE_STATE_COPY_DEST, frameState);
            Transition(cl, offTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, offState);
            return;
        }
        if (ic.compare == 0u) return;
        if (!EnsurePipeline(dev)) return;
        if (!CopySnapshot(dev, cl, onTex, onState, frame, frameState)) return;

        const auto d = frame->GetDesc();
        const DXGI_FORMAT vf = ViewFmt(d.Format);
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = vf;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(offTex.Get(), &srv, cpu);
        cpu.ptr += inc;
        dev->CreateShaderResourceView(onTex.Get(), &srv, cpu);
        cpu.ptr += inc;

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = vf;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(frame, nullptr, &uav, cpu);

        Transition(cl, frame, frameState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(pso.Get());
        struct {
            std::uint32_t w, h, mode, swap, apply;
            float split, zoom;
            std::uint32_t pad;
        } cb{UINT(d.Width), d.Height, ic.compare, ic.swap ? 1u : 0u, 1u,
             std::clamp(ic.split, 0.0f, 1.0f), std::clamp(ic.zoom, 1.0f, 2.0f), 0u};
        cl->SetComputeRoot32BitConstants(0, 8, &cb, 0);
        cl->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        cl->Dispatch((UINT(d.Width) + 7u) / 8u, (d.Height + 7u) / 8u, 1u);
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = frame;
        cl->ResourceBarrier(1, &ub);
        Transition(cl, frame, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, frameState);
    }

    void Reset() {
        offTex.Reset(); onTex.Reset(); holdTex.Reset();
        heap.Reset(); pso.Reset(); rs.Reset();
        offState = onState = holdState = D3D12_RESOURCE_STATE_COMMON;
        held = false; heldLayer = -1; pipeTried = false; pipeOk = false;
    }
};

// -----------------------------------------------------------------------------
// Item 8: Per-layer GPU timestamp profiler on worker eval command list
// -----------------------------------------------------------------------------
struct PerLayerGpuTimer {
    static constexpr UINT kQueriesPerFrame = kMaxLayers * 2;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    UINT64 freq = 0;
    bool tried = false;
    bool ready = false;
    bool activeMask[kMaxLayers]{};
    float emaMs[kMaxLayers]{};
    bool hasPending = false;

    bool Ensure(ID3D12Device* dev, ID3D12CommandQueue* q) {
        if (ready) return true;
        if (tried || !dev || !q) return false;
        tried = true;
        if (FAILED(q->GetTimestampFrequency(&freq)) || freq == 0) return false;
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = kQueriesPerFrame;
        if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(heap.GetAddressOf())))) return false;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kQueriesPerFrame * sizeof(UINT64);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(readback.GetAddressOf())))) {
            heap.Reset();
            return false;
        }
        ready = true;
        return true;
    }

    // Call right after ResetNgxBatch(NgxEval) (previous eval fence already completed!)
    void CollectCompleted() {
        if (!ready || !hasPending) return;
        hasPending = false;
        UINT64* ptr = nullptr;
        D3D12_RANGE rr{0, kQueriesPerFrame * sizeof(UINT64)};
        if (SUCCEEDED(readback->Map(0, &rr, reinterpret_cast<void**>(&ptr))) && ptr) {
            for (int i = 0; i < kMaxLayers; ++i) {
                if (!activeMask[i]) {
                    emaMs[i] = 0.0f;
                    continue;
                }
                const UINT64 t0 = ptr[i * 2];
                const UINT64 t1 = ptr[i * 2 + 1];
                if (t1 > t0) {
                    const float ms = float(double(t1 - t0) * 1000.0 / double(freq));
                    if (ms >= 0.0f && ms < 500.0f) {
                        emaMs[i] = (emaMs[i] > 0.001f) ? (emaMs[i] * 0.85f + ms * 0.15f) : ms;
                    }
                }
            }
            D3D12_RANGE wr{0, 0};
            readback->Unmap(0, &wr);
        }
        for (int i = 0; i < kMaxLayers; ++i) activeMask[i] = false;
    }

    void BeginLayer(ID3D12GraphicsCommandList* cl, int layerIdx) {
        if (!ready || !cl || layerIdx < 0 || layerIdx >= kMaxLayers) return;
        cl->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(layerIdx * 2));
    }

    void EndLayer(ID3D12GraphicsCommandList* cl, int layerIdx) {
        if (!ready || !cl || layerIdx < 0 || layerIdx >= kMaxLayers) return;
        cl->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(layerIdx * 2 + 1));
        activeMask[layerIdx] = true;
    }

    void Resolve(ID3D12GraphicsCommandList* cl) {
        if (!ready || !cl) return;
        bool any = false;
        for (int i = 0; i < kMaxLayers; ++i) any |= activeMask[i];
        if (!any) return;
        cl->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, kQueriesPerFrame, readback.Get(), 0);
        hasPending = true;
    }

    void Reset() {
        heap.Reset(); readback.Reset();
        freq = 0; tried = false; ready = false; hasPending = false;
        for (int i = 0; i < kMaxLayers; ++i) { activeMask[i] = false; emaMs[i] = 0.0f; }
    }
};

}  // namespace NrMultiLayer
