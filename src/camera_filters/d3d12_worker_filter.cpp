// CameraFilters v4.1.2 - D3D12 worker-GPU post-processing pipeline ported verbatim
// from upstream d3d12_renderer.cpp:
//   - 5 specialized single-pass shader variants (Full / Color / ColorLut / Detail / HDR)
//   - Internal FP16 intermediate (rt1B) + lazy R11G11B10F / 1/2..1/8 downscale Bloom
//   - Baked internal 3D LUT (33^3 / 65^3) + user 3D .cube LUT (tetrahedral / trilinear)
//   - Real scene depth buffer binding (t13) for Depth DoF, Depth Fog, Sky Tint & DebugView=3
//   - 64x64 GPU luminance reduction + async readback for Median Auto Exposure & HDR Histogram
//   - 5-point per-stage GPU timestamp queries + GPU Budget + Perf Monitor snapshot
// Runs directly on 2RadeonNR's worker command list without hooking DXGI Present.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "d3d12_worker_filter.h"
#include "filter.h"
#include "histogram.h"
#include "logg.h"
#include "luminance_readback.h"
#include "perf_stats.h"
#include "shaders_hlsl.h"

namespace cfx {

namespace {

template <class T>
void ReleaseIf(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

D3D12_HEAP_PROPERTIES MakeHeapProps(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES p = {};
    p.Type = type;
    p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    p.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    p.CreationNodeMask = 1;
    p.VisibleNodeMask = 1;
    return p;
}

D3D12_RESOURCE_DESC MakeBufferDesc(UINT64 bytes)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

D3D12_RESOURCE_BARRIER MakeTransition(ID3D12Resource* res,
                                      D3D12_RESOURCE_STATES before,
                                      D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

D3D12_BLEND_DESC MakeDefaultBlendDesc()
{
    D3D12_BLEND_DESC d = {};
    const D3D12_RENDER_TARGET_BLEND_DESC rt = {
        FALSE, FALSE,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_LOGIC_OP_NOOP,
        D3D12_COLOR_WRITE_ENABLE_ALL,
    };
    for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        d.RenderTarget[i] = rt;
    return d;
}

D3D12_RASTERIZER_DESC MakeNoCullRasterDesc()
{
    D3D12_RASTERIZER_DESC d = {};
    d.FillMode = D3D12_FILL_MODE_SOLID;
    d.CullMode = D3D12_CULL_MODE_NONE;
    d.DepthClipEnable = TRUE;
    return d;
}

DXGI_FORMAT NormalizeRtvFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return fmt;
    }
}

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

uint64_t FormatBytesPerPixel(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return 16;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return 8;
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R32_FLOAT:
        return 4;
    default:
        return 4;
    }
}

bool CompileShader(const char* src, const char* entry, const char* target, ID3DBlob** outBlob)
{
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, outBlob, &err);
    if (FAILED(hr)) {
        if (err) {
            logg::Write("D3D12 shader compile FAILED (%s/%s): %s", entry, target,
                        static_cast<const char*>(err->GetBufferPointer()));
            err->Release();
        } else {
            logg::Write("D3D12 shader compile FAILED (%s/%s): hr=0x%08lX", entry, target,
                        static_cast<unsigned long>(static_cast<unsigned>(hr)));
        }
        return false;
    }
    if (err)
        err->Release();
    return true;
}

ID3D12Resource* CreateRenderTarget(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                   D3D12_RESOURCE_STATES initState)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_HEAP_PROPERTIES hp = MakeHeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ID3D12Resource* res = nullptr;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initState,
                                              nullptr, IID_PPV_ARGS(&res));
    if (FAILED(hr)) {
        logg::Write("CreateRenderTarget(%ux%u fmt=%d) FAILED hr=0x%08lX", w, h, static_cast<int>(fmt),
                    static_cast<unsigned long>(static_cast<unsigned>(hr)));
        return nullptr;
    }
    return res;
}

} // namespace

WorkerD3D12Filter::~WorkerD3D12Filter()
{
    Reset();
}

D3D12_CPU_DESCRIPTOR_HANDLE WorkerD3D12Filter::SrvCpu(UINT i) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvCpuBase_;
    h.ptr += static_cast<SIZE_T>(i) * srvInc_;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE WorkerD3D12Filter::SrvGpu(UINT i) const
{
    D3D12_GPU_DESCRIPTOR_HANDLE h = srvGpuBase_;
    h.ptr += static_cast<UINT64>(i) * srvInc_;
    return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE WorkerD3D12Filter::RtvCpu(UINT i) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase_;
    h.ptr += static_cast<SIZE_T>(i) * rtvInc_;
    return h;
}

void WorkerD3D12Filter::Reset()
{
    if (cbMap_ && cbUpload_) {
        cbUpload_->Unmap(0, nullptr);
        cbMap_ = nullptr;
    }
    cbGpuBase_ = 0;
    ReleaseIf(cbUpload_);
    ReleaseIf(lutTex_);
    lutTexBytes_ = 0;
    lutSize_ = 0;
    lutGen_ = 0;
    for (int i = 0; i < kSlots; ++i) {
        ReleaseIf(lutStaging_[i]);
        for (int j = 0; j < 3; ++j)
            ReleaseIf(retiredRes_[i][j]);
        inputRes_[i] = nullptr;
        depthRes_[i] = nullptr;
        depthFmt_[i] = DXGI_FORMAT_UNKNOWN;
        timestampPending_[i] = false;
    }
    ReleaseIf(depthDummy_);
    ReleaseIf(white3d_);
    ReleaseIf(lumaTex_);
    ReleaseIf(histReadback_);
    histPending_ = false;
    histForExposure_ = false;
    ReleaseIf(bloom_[1]);
    ReleaseIf(bloom_[0]);
    bloomW_ = bloomH_ = 0;
    bloomFmt_ = DXGI_FORMAT_UNKNOWN;
    bloomAllocated_ = false;
    bloomUsedLastFrame_ = false;
    ReleaseIf(rtOut_);
    ReleaseIf(rt1B_);
    ReleaseIf(rt1A_);
    ReleaseIf(srvHeap_);
    ReleaseIf(rtvHeap_);
    ReleaseIf(psoLuma_);
    ReleaseIf(psoComposite_);
    ReleaseIf(psoBlurVCompact_);
    ReleaseIf(psoBlurHCompact_);
    ReleaseIf(psoBrightCompact_);
    ReleaseIf(psoBlurV_);
    ReleaseIf(psoBlurH_);
    ReleaseIf(psoBright_);
    ReleaseIf(psoFinalTwoPass_);
    for (int i = 0; i < static_cast<int>(shaders::ShaderVariant::Count); ++i)
        ReleaseIf(psoFinalMerged_[i]);
    ReleaseIf(rootSig_);
    ReleaseIf(timestampReadback_);
    ReleaseIf(timestampHeap_);
    timestampFreq_ = 0;
    ReleaseIf(dev_);
    w_ = h_ = 0;
    fmt_ = DXGI_FORMAT_UNKNOWN;
    internalFmt_ = DXGI_FORMAT_UNKNOWN;
    vramBytes_ = 0;
    ready_ = false;
    failed_ = false;
    lastDepthBound_ = false;
}

bool WorkerD3D12Filter::EnsureMergedTarget(ID3D12Device* dev)
{
    if (rt1A_)
        return true;
    rt1A_ = CreateRenderTarget(dev, w_, h_, fmt_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!rt1A_)
        return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = fmt_;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(rt1A_, &sd, SrvCpu(kSrvRt1A));
    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = fmt_;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(rt1A_, &rd, RtvCpu(kRtvRt1A));
    vramBytes_ += static_cast<uint64_t>(w_) * h_ * FormatBytesPerPixel(fmt_);
    return true;
}

bool WorkerD3D12Filter::EnsureTwoPassTargets(ID3D12Device* dev)
{
    if (!rt1B_) {
        rt1B_ = CreateRenderTarget(dev, w_, h_, internalFmt_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!rt1B_)
            return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = internalFmt_;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(rt1B_, &sd, SrvCpu(kSrvRt1B));
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = internalFmt_;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(rt1B_, &rd, RtvCpu(kRtvRt1B));
        vramBytes_ += static_cast<uint64_t>(w_) * h_ * FormatBytesPerPixel(internalFmt_);
    }
    if (!rtOut_) {
        rtOut_ = CreateRenderTarget(dev, w_, h_, fmt_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!rtOut_)
            return false;
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = fmt_;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(rtOut_, &rd, RtvCpu(kRtvOut));
        vramBytes_ += static_cast<uint64_t>(w_) * h_ * FormatBytesPerPixel(fmt_);
    }
    return true;
}

bool WorkerD3D12Filter::EnsureBloomTargets(ID3D12Device* dev, UINT w, UINT h, const Settings& s, int slot)
{
    UINT bw = 1, bh = 1;
    shaders::ComputeBloomExtent(w, h, s.bloomDownscale, bw, bh);
    const bool compact = s.bloomCompact && internalFmt_ == DXGI_FORMAT_R16G16B16A16_FLOAT && r11Supported_;
    const DXGI_FORMAT bfmt = compact ? DXGI_FORMAT_R11G11B10_FLOAT : internalFmt_;
    if (bloomAllocated_ && bloomW_ == bw && bloomH_ == bh && bloomFmt_ == bfmt)
        return true;

    if (bloomAllocated_ || bloom_[0] || bloom_[1]) {
        const uint64_t oldBytes = static_cast<uint64_t>(bloomW_) * bloomH_ * FormatBytesPerPixel(bloomFmt_) * 2;
        vramBytes_ = (vramBytes_ > oldBytes) ? (vramBytes_ - oldBytes) : 0;
        ReleaseIf(retiredRes_[slot][1]);
        ReleaseIf(retiredRes_[slot][2]);
        retiredRes_[slot][1] = bloom_[0];
        retiredRes_[slot][2] = bloom_[1];
        bloom_[0] = bloom_[1] = nullptr;
        bloomAllocated_ = false;
        bloomW_ = bloomH_ = 0;
        bloomFmt_ = DXGI_FORMAT_UNKNOWN;
    }

    // Keep bloom_[0] in PIXEL_SHADER_RESOURCE at rest so t12 is always valid even when bloom is off.
    bloom_[0] = CreateRenderTarget(dev, bw, bh, bfmt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    bloom_[1] = CreateRenderTarget(dev, bw, bh, bfmt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!bloom_[0] || !bloom_[1]) {
        ReleaseIf(bloom_[1]);
        ReleaseIf(bloom_[0]);
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = bfmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(bloom_[0], &sd, SrvCpu(kSrvBloom0));
    dev->CreateShaderResourceView(bloom_[1], &sd, SrvCpu(kSrvBloom1));

    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = bfmt;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(bloom_[0], &rd, RtvCpu(kRtvBloom0));
    dev->CreateRenderTargetView(bloom_[1], &rd, RtvCpu(kRtvBloom1));

    bloomW_ = bw;
    bloomH_ = bh;
    bloomFmt_ = bfmt;
    bloomAllocated_ = true;
    bloomLastUseMs_ = GetTickCount64();
    vramBytes_ += static_cast<uint64_t>(bw) * bh * FormatBytesPerPixel(bfmt) * 2;
    return true;
}

void WorkerD3D12Filter::ReleaseBloomIfIdle(unsigned long long nowMs, int slot)
{
    if (!bloomAllocated_ || bloomUsedLastFrame_)
        return;
    if (bloomLastUseMs_ && nowMs >= bloomLastUseMs_ && nowMs - bloomLastUseMs_ < 8000)
        return;
    const uint64_t oldBytes = static_cast<uint64_t>(bloomW_) * bloomH_ * FormatBytesPerPixel(bloomFmt_) * 2;
    vramBytes_ = (vramBytes_ > oldBytes) ? (vramBytes_ - oldBytes) : 0;
    ReleaseIf(retiredRes_[slot][1]);
    ReleaseIf(retiredRes_[slot][2]);
    retiredRes_[slot][1] = bloom_[0];
    retiredRes_[slot][2] = bloom_[1];
    bloom_[0] = bloom_[1] = nullptr;
    bloomAllocated_ = false;
    bloomW_ = bloomH_ = 0;
    bloomFmt_ = DXGI_FORMAT_UNKNOWN;
    if (dev_ && depthDummy_) {
        dev_->CreateShaderResourceView(depthDummy_, nullptr, SrvCpu(kSrvBloom0));
        dev_->CreateShaderResourceView(depthDummy_, nullptr, SrvCpu(kSrvBloom1));
    }
}

bool WorkerD3D12Filter::EnsurePipeline(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                       DXGI_FORMAT fmt, UINT w, UINT h, const Settings& frameSettings)
{
    if (probedDev_ != dev || !formatProbed_) {
        probedDev_ = dev;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        const UINT needed = D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
        fs.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        fp16Supported_ = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
                         (fs.Support1 & needed) == needed;
        fs = {};
        fs.Format = DXGI_FORMAT_R11G11B10_FLOAT;
        r11Supported_ = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
                        (fs.Support1 & needed) == needed;
        formatProbed_ = true;
    }

    const DXGI_FORMAT requestedInternal =
        (frameSettings.internalFp16 && fp16Supported_) ? DXGI_FORMAT_R16G16B16A16_FLOAT : fmt;

    if (ready_ && dev_ == dev && fmt_ == fmt && internalFmt_ == requestedInternal && w_ == w && h_ == h)
        return true;
    if (failed_ && dev_ == dev && fmt_ == fmt && internalFmt_ == requestedInternal && w_ == w && h_ == h)
        return false;

    Reset();
    dev_ = dev;
    dev_->AddRef();
    fmt_ = fmt;
    internalFmt_ = requestedInternal;
    w_ = w;
    h_ = h;

    auto fail = [this](const char* what, HRESULT hr) {
        failed_ = true;
        filter::NotifyPipelineFailed();
        logg::Write("D3D12 v4.1.2 worker pipeline FAILED at %s (hr=0x%08lX fmt=%d %ux%u)",
                    what, static_cast<unsigned long>(static_cast<unsigned>(hr)),
                    static_cast<int>(fmt_), w_, h_);
        return false;
    };

    ID3DBlob* vsBlob = nullptr;
    if (!CompileShader(shaders::kVsSrc, "VSMain", "vs_5_0", &vsBlob))
        return fail("vertex shader compile", E_FAIL);

    // v4.1.2 root signature: param 0 = CBV(b10), params 1..4 = SRV(t10, t11, t12, t13), sampler s10.
    D3D12_DESCRIPTOR_RANGE srvRanges[4] = {};
    for (int i = 0; i < 4; ++i) {
        srvRanges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRanges[i].NumDescriptors = 1;
        srvRanges[i].BaseShaderRegister = 10 + static_cast<UINT>(i);
        srvRanges[i].RegisterSpace = 0;
        srvRanges[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    }

    D3D12_ROOT_PARAMETER params[5] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[0].Descriptor.RegisterSpace = 0;
    params[0].Descriptor.ShaderRegister = 10;
    for (int i = 0; i < 4; ++i) {
        params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + i].DescriptorTable.pDescriptorRanges = &srvRanges[i];
    }

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 10;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters = 5;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 1;
    rsDesc.pStaticSamplers = &sampler;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* rsBlob = nullptr;
    ID3DBlob* rsErr = nullptr;
    HRESULT rsHr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
    if (SUCCEEDED(rsHr))
        rsHr = dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                        IID_PPV_ARGS(&rootSig_));
    if (rsErr)
        rsErr->Release();
    if (rsBlob)
        rsBlob->Release();
    if (FAILED(rsHr)) {
        vsBlob->Release();
        return fail("root signature", rsHr);
    }

    auto makePso = [&](ID3D12PipelineState** out, const char* name, const char* src, DXGI_FORMAT rtvFormat) -> bool {
        ID3DBlob* psBlob = nullptr;
        if (!CompileShader(src, "PSMain", "ps_5_0", &psBlob)) {
            logg::Write("D3D12 v4.1.2 compile failed for pass %s", name);
            return false;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rootSig_;
        d.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
        d.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
        d.BlendState = MakeDefaultBlendDesc();
        d.SampleMask = UINT_MAX;
        d.RasterizerState = MakeNoCullRasterDesc();
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.StencilEnable = FALSE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = rtvFormat;
        d.SampleDesc.Count = 1;
        HRESULT psoHr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(out));
        psBlob->Release();
        if (FAILED(psoHr)) {
            logg::Write("D3D12 PSO %s failed hr=0x%08lX rtv=%d", name,
                        static_cast<unsigned long>(static_cast<unsigned>(psoHr)), static_cast<int>(rtvFormat));
            return false;
        }
        return true;
    };

    static const char* kVariantNames[static_cast<int>(shaders::ShaderVariant::Count)] = {
        "final", "final_color", "final_colut", "final_detail", "final_hdr"
    };
    for (int i = 0; i < static_cast<int>(shaders::ShaderVariant::Count); ++i) {
        if (!makePso(&psoFinalMerged_[i], kVariantNames[i],
                     shaders::FinalShaderSource(static_cast<shaders::ShaderVariant>(i)), fmt_)) {
            vsBlob->Release();
            return fail("merged final PSO", E_FAIL);
        }
    }
    if (!makePso(&psoFinalTwoPass_, "final_2p", shaders::kPsFinal, internalFmt_) ||
        !makePso(&psoBright_, "bright", shaders::kPsBright, internalFmt_) ||
        !makePso(&psoBlurH_, "blurh", shaders::kPsBlurH, internalFmt_) ||
        !makePso(&psoBlurV_, "blurv", shaders::kPsBlurV, internalFmt_) ||
        !makePso(&psoComposite_, "composite", shaders::kPsComposite, fmt_) ||
        !makePso(&psoLuma_, "luma", shaders::kPsLuma, DXGI_FORMAT_R32_FLOAT)) {
        vsBlob->Release();
        return fail("pipeline state object", E_FAIL);
    }
    if (r11Supported_) {
        if (!makePso(&psoBrightCompact_, "bright_r11", shaders::kPsBright, DXGI_FORMAT_R11G11B10_FLOAT) ||
            !makePso(&psoBlurHCompact_, "blurh_r11", shaders::kPsBlurH, DXGI_FORMAT_R11G11B10_FLOAT) ||
            !makePso(&psoBlurVCompact_, "blurv_r11", shaders::kPsBlurV, DXGI_FORMAT_R11G11B10_FLOAT)) {
            r11Supported_ = false;
            ReleaseIf(psoBrightCompact_);
            ReleaseIf(psoBlurHCompact_);
            ReleaseIf(psoBlurVCompact_);
        }
    }
    vsBlob->Release();

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = kRtvHeapSize;
    HRESULT hh = dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap_));
    if (FAILED(hh))
        return fail("RTV heap", hh);

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc = {};
    srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = kSrvHeapSize;
    srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hh = dev->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap_));
    if (FAILED(hh))
        return fail("SRV heap", hh);

    rtvInc_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srvInc_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    srvCpuBase_ = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    srvGpuBase_ = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    rtvCpuBase_ = rtvHeap_->GetCPUDescriptorHandleForHeapStart();

    // 64x64 R32F luminance reduction target + 16 KiB readback buffer.
    {
        lumaTex_ = CreateRenderTarget(dev, kLumaGrid, kLumaGrid, DXGI_FORMAT_R32_FLOAT,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!lumaTex_)
            return fail("luma target", E_OUTOFMEMORY);
        dev->CreateRenderTargetView(lumaTex_, nullptr, RtvCpu(kRtvLuma));
        D3D12_HEAP_PROPERTIES rhp = MakeHeapProps(D3D12_HEAP_TYPE_READBACK);
        D3D12_RESOURCE_DESC rbd = MakeBufferDesc(static_cast<UINT64>(kLumaGrid) * kLumaGrid * sizeof(float));
        HRESULT lh = dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&histReadback_));
        if (FAILED(lh))
            return fail("luma readback", lh);
    }

    // 1x1x1 3D dummy for tLut.
    D3D12_HEAP_PROPERTIES dhp = MakeHeapProps(D3D12_HEAP_TYPE_DEFAULT);
    {
        D3D12_RESOURCE_DESC w3 = {};
        w3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        w3.Width = 1;
        w3.Height = 1;
        w3.DepthOrArraySize = 1;
        w3.MipLevels = 1;
        w3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        w3.SampleDesc.Count = 1;
        HRESULT wh = dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &w3,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                  nullptr, IID_PPV_ARGS(&white3d_));
        if (FAILED(wh))
            return fail("white 3D dummy", wh);
        dev->CreateShaderResourceView(white3d_, nullptr, SrvCpu(kSrvLut));
    }

    // 1x1 R32F dummy for tDepth and unallocated bloom slots.
    {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = 1;
        dd.Height = 1;
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = DXGI_FORMAT_R32_FLOAT;
        dd.SampleDesc.Count = 1;
        HRESULT dh = dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &dd,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                  nullptr, IID_PPV_ARGS(&depthDummy_));
        if (FAILED(dh))
            return fail("depth dummy", dh);
        for (UINT i = 0; i < static_cast<UINT>(kSlots); ++i)
            dev->CreateShaderResourceView(depthDummy_, nullptr, SrvCpu(kSrvDepthFirst + i));
        dev->CreateShaderResourceView(depthDummy_, nullptr, SrvCpu(kSrvBloom0));
        dev->CreateShaderResourceView(depthDummy_, nullptr, SrvCpu(kSrvBloom1));
    }

    static constexpr UINT kCbTotalBytes = kSlots * kCbSlicesPerSlot * kCbSliceBytes;
    D3D12_HEAP_PROPERTIES uhp = MakeHeapProps(D3D12_HEAP_TYPE_UPLOAD);
    D3D12_RESOURCE_DESC ubd = MakeBufferDesc(kCbTotalBytes);
    HRESULT ch = dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ubd,
                                              D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                              IID_PPV_ARGS(&cbUpload_));
    if (FAILED(ch))
        return fail("constant buffer", ch);
    HRESULT mh = cbUpload_->Map(0, nullptr, reinterpret_cast<void**>(&cbMap_));
    if (FAILED(mh))
        return fail("constant buffer map", mh);
    cbGpuBase_ = cbUpload_->GetGPUVirtualAddress();

    // 5-point per-stage GPU timestamps.
    timestampFreq_ = 0;
    if (queue)
        queue->GetTimestampFrequency(&timestampFreq_);
    D3D12_QUERY_HEAP_DESC qh = {};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = kSlots * kTsPerSlot;
    if (timestampFreq_ > 0 && SUCCEEDED(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&timestampHeap_)))) {
        D3D12_HEAP_PROPERTIES rhp = MakeHeapProps(D3D12_HEAP_TYPE_READBACK);
        D3D12_RESOURCE_DESC rbd = MakeBufferDesc(kSlots * kTsPerSlot * sizeof(UINT64));
        if (FAILED(dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&timestampReadback_)))) {
            ReleaseIf(timestampHeap_);
        }
    }
    filter::SetGpuTimingSupported(timestampHeap_ != nullptr && timestampReadback_ != nullptr && timestampFreq_ > 0);

    ready_ = true;
    failed_ = false;
    filter::ClearPipelineFailed();
    logg::Write("D3D12 v4.1.2 worker pipeline ready (fmt=%d internal=%d %ux%u, %d slots, r11=%d)",
                static_cast<int>(fmt_), static_cast<int>(internalFmt_), w_, h_, kSlots, r11Supported_ ? 1 : 0);
    return true;
}

void WorkerD3D12Filter::MaybeRefreshLut(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, int slot)
{
    if (filter::detail::LutGeneration() == lutGen_)
        return;

    std::vector<float> data;
    int size = 0;
    uint64_t gen = 0;
    filter::detail::GetLutSnapshot(data, size, gen);

    ReleaseIf(retiredRes_[slot][0]);
    retiredRes_[slot][0] = lutTex_;
    lutTex_ = nullptr;
    if (vramBytes_ >= lutTexBytes_)
        vramBytes_ -= lutTexBytes_;
    lutTexBytes_ = 0;
    ReleaseIf(lutStaging_[slot]);
    lutSize_ = 0;

    if (size >= 2 && !data.empty()) {
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d.Width = static_cast<UINT64>(size);
        d.Height = static_cast<UINT>(size);
        d.DepthOrArraySize = static_cast<UINT16>(size);
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
        UINT numRows = 0;
        UINT64 rowBytes = 0;
        UINT64 totalBytes = 0;
        dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);

        D3D12_HEAP_PROPERTIES dhp = MakeHeapProps(D3D12_HEAP_TYPE_DEFAULT);
        D3D12_HEAP_PROPERTIES uhp = MakeHeapProps(D3D12_HEAP_TYPE_UPLOAD);
        D3D12_RESOURCE_DESC sbd = MakeBufferDesc(totalBytes);

        ID3D12Resource* tex = nullptr;
        ID3D12Resource* staging = nullptr;
        if (SUCCEEDED(dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&tex))) &&
            SUCCEEDED(dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &sbd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&staging)))) {
            BYTE* mapped = nullptr;
            if (SUCCEEDED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped) {
                const UINT64 slicePitch = static_cast<UINT64>(fp.Footprint.RowPitch) * fp.Footprint.Height;
                for (int z = 0; z < size; ++z) {
                    for (int y = 0; y < size; ++y) {
                        float* dstRow = reinterpret_cast<float*>(
                            mapped + fp.Offset + static_cast<UINT64>(z) * slicePitch +
                            static_cast<UINT64>(y) * fp.Footprint.RowPitch);
                        const size_t srcBase =
                            (static_cast<size_t>(z) * size * size + static_cast<size_t>(y) * size) * 3;
                        for (int x = 0; x < size; ++x) {
                            dstRow[x * 4 + 0] = data[srcBase + x * 3 + 0];
                            dstRow[x * 4 + 1] = data[srcBase + x * 3 + 1];
                            dstRow[x * 4 + 2] = data[srcBase + x * 3 + 2];
                            dstRow[x * 4 + 3] = 1.0f;
                        }
                    }
                }
                staging->Unmap(0, nullptr);

                D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
                dstLoc.pResource = tex;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = 0;

                D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
                srcLoc.pResource = staging;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint = fp;

                cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                D3D12_RESOURCE_BARRIER b = MakeTransition(tex, D3D12_RESOURCE_STATE_COPY_DEST,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &b);

                dev->CreateShaderResourceView(tex, nullptr, SrvCpu(kSrvLut));
                lutTex_ = tex;
                lutTexBytes_ = static_cast<uint64_t>(size) * size * size * 16;
                vramBytes_ += lutTexBytes_;
                lutStaging_[slot] = staging;
                lutSize_ = size;
                tex = nullptr;
                staging = nullptr;
                logg::Write("3D LUT uploaded on worker GPU (size=%d^3 baked=%d)",
                            size, filter::LutSnapshotIsBaked() ? 1 : 0);
            }
        }
        ReleaseIf(tex);
        ReleaseIf(staging);
    }

    if (lutSize_ == 0 && white3d_) {
        dev->CreateShaderResourceView(white3d_, nullptr, SrvCpu(kSrvLut));
    }
    lutGen_ = gen;
}

void WorkerD3D12Filter::RecordLumaPass(ID3D12GraphicsCommandList* cl, UINT sourceSrvIndex,
                                       D3D12_GPU_VIRTUAL_ADDRESS cbLumaGpu, bool exposureInput)
{
    cl->SetGraphicsRootConstantBufferView(0, cbLumaGpu);
    cl->SetGraphicsRootDescriptorTable(1, SrvGpu(sourceSrvIndex));
    D3D12_CPU_DESCRIPTOR_HANDLE hLuma = RtvCpu(kRtvLuma);
    cl->OMSetRenderTargets(1, &hLuma, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(kLumaGrid), static_cast<float>(kLumaGrid), 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, kLumaGrid, kLumaGrid };
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetPipelineState(psoLuma_);
    cl->DrawInstanced(3, 1, 0, 0);

    D3D12_RESOURCE_BARRIER l0 = MakeTransition(lumaTex_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                               D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->ResourceBarrier(1, &l0);

    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = lumaTex_;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = histReadback_;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
    dst.PlacedFootprint.Footprint.Width = kLumaGrid;
    dst.PlacedFootprint.Footprint.Height = kLumaGrid;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(kLumaGrid) * sizeof(float);
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    D3D12_RESOURCE_BARRIER l1 = MakeTransition(lumaTex_, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                               D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->ResourceBarrier(1, &l1);

    histPending_ = true;
    histForExposure_ = exposureInput;
}

bool WorkerD3D12Filter::Apply(ID3D12Device* dev,
                              ID3D12CommandQueue* queue,
                              ID3D12GraphicsCommandList* cl,
                              ID3D12Resource* targetTex,
                              D3D12_RESOURCE_STATES targetRestState,
                              int slot,
                              int bHdrMode,
                              int bOutHdrMode,
                              float displayPeakNits,
                              bool prevSlotCompleted,
                              ID3D12Resource* depthTex,
                              D3D12_RESOURCE_STATES depthRestState,
                              int depthReversedHint)
{
    if (!dev || !cl || !targetTex)
        return false;

    filter::TickPresetTransition();

    if (g_settings.enabled) {
        filter::SetCompareActive((GetAsyncKeyState(VK_F10) & 0x8000) != 0);
    } else {
        filter::SetCompareActive(false);
    }

    const bool wantFilter = g_settings.enabled && !filter::CompareActive();
    Settings frameSettings = shaders::EffectiveSettings(g_settings);
    const int budgetStep = wantFilter ? filter::GpuBudgetStep(frameSettings.gpuBudgetMode, filter::GpuTimingSupported()) : 0;
    if (budgetStep > 0)
        shaders::ApplyGpuBudget(frameSettings, budgetStep);

    const bool autoExposureOn = wantFilter && frameSettings.autoExposure && frameSettings.autoExposureStrength > 0.001f;
    // v4.1.1 fix: clear stale exposure immediately when autoExposure turns off.
    if (!autoExposureOn && exposureActive_) {
        filter::ResetAutoExposure();
        discardExposure_ = true;
    }
    exposureActive_ = autoExposureOn;

    const bool filterNeeded = wantFilter && shaders::NeedsFilter(frameSettings);
    const bool histRequested = wantFilter && frameSettings.hdrHistogram;
    const bool histSampling = autoExposureOn || histRequested;
    if (!filterNeeded && !histSampling) {
        lastDepthBound_ = false;
        return false; // zero-overhead passthrough
    }

    const int s = (slot >= 0) ? (slot % kSlots) : 0;
    const D3D12_RESOURCE_DESC td = targetTex->GetDesc();
    const UINT w = static_cast<UINT>(td.Width);
    const UINT h = td.Height;
    const DXGI_FORMAT fmt = NormalizeRtvFormat(td.Format);
    if (w == 0 || h == 0 || fmt == DXGI_FORMAT_UNKNOWN)
        return false;

    if (!EnsurePipeline(dev, queue, fmt, w, h, frameSettings))
        return false;

    // Retire previous slot's staging/old resources and read completed async queries.
    if (prevSlotCompleted) {
        ReleaseIf(lutStaging_[s]);
        for (int j = 0; j < 3; ++j)
            ReleaseIf(retiredRes_[s][j]);

        if (histPending_ && histReadback_) {
            D3D12_RANGE range = { 0, static_cast<SIZE_T>(kLumaGrid) * kLumaGrid * sizeof(float) };
            void* mapped = nullptr;
            if (SUCCEEDED(histReadback_->Map(0, &range, &mapped)) && mapped) {
                luminance_readback::SubmitLumaGrid(static_cast<const float*>(mapped),
                                                   kLumaGrid * kLumaGrid, histForExposure_);
                float avgLog2 = 0.0f;
                if (autoExposureOn && histForExposure_ && !discardExposure_ &&
                    histogram::PercentileLog2Input(0.50f, &avgLog2)) {
                    filter::SubmitAutoExposure(avgLog2, frameSettings.autoExposureTarget,
                                               frameSettings.autoExposureStrength);
                }
                D3D12_RANGE empty = { 0, 0 };
                histReadback_->Unmap(0, &empty);
                histPending_ = false;
            }
        }

        if (timestampPending_[s] && timestampReadback_ && timestampFreq_ > 0) {
            const SIZE_T off = static_cast<SIZE_T>(s) * kTsPerSlot * sizeof(UINT64);
            D3D12_RANGE range = { off, off + kTsPerSlot * sizeof(UINT64) };
            void* p = nullptr;
            if (SUCCEEDED(timestampReadback_->Map(0, &range, &p)) && p) {
                UINT64 t[kTsPerSlot] = {};
                std::memcpy(t, static_cast<const char*>(p) + off, sizeof(t));
                D3D12_RANGE empty = { 0, 0 };
                timestampReadback_->Unmap(0, &empty);
                if (t[4] > t[0]) {
                    const double scale = 1000.0 / static_cast<double>(timestampFreq_);
                    const float total = static_cast<float>((t[4] - t[0]) * scale);
                    const float grade = t[1] > t[0] ? static_cast<float>((t[1] - t[0]) * scale) : 0.0f;
                    const float bloom = t[2] > t[1] ? static_cast<float>((t[2] - t[1]) * scale) : 0.0f;
                    const float comp = t[3] > t[2] ? static_cast<float>((t[3] - t[2]) * scale) : 0.0f;
                    const float extra = t[4] > t[3] ? static_cast<float>((t[4] - t[3]) * scale) : 0.0f;
                    filter::SetGpuTimingMs(total);
                    perf::SetGpuStages(total, grade, bloom, comp, extra);
                }
            }
            timestampPending_[s] = false;
        }
    }

    // Refresh color input SRV for this slot.
    if (inputRes_[s] != targetTex) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = fmt;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(targetTex, &srvd, SrvCpu(kSrvInputFirst + static_cast<UINT>(s)));
        inputRes_[s] = targetTex;
    }

    // Format / HDR container flags from 2RadeonNR cross-GPU channel.
    shaders::CBFormatFlags fmtFlags = {};
    const bool isScRgb = (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool isTenBit = (fmt == DXGI_FORMAT_R10G10B10A2_UNORM);
    const bool isPq = (bOutHdrMode == 2) || (isTenBit && (bHdrMode == 2 || bOutHdrMode != 0));
    const bool isSrgbUnorm = (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM);
    fmtFlags.isPq = isPq;
    fmtFlags.isScRgb = isScRgb;
    fmtFlags.isSrgbUnorm = isSrgbUnorm;
    fmtFlags.isTenBit = isTenBit;
    fmtFlags.colorSpaceKnown = true;
    fmtFlags.displayHdr = isPq || isScRgb;
    fmtFlags.outputPq = isPq;
    fmtFlags.allowMerged = true;
    fmtFlags.allowAutoHdrMerged = true;
    fmtFlags.autoHdrLumaAlpha = (internalFmt_ == DXGI_FORMAT_R16G16B16A16_FLOAT);

    // Baked static-grade 3D LUT (v4.1.0) + user .cube LUT upload.
    const bool linearSpaceShader = fmtFlags.outputPq || fmtFlags.isScRgb || (fmtFlags.isSrgbUnorm && frameSettings.srgbInput);
    const bool hdrContent = fmtFlags.isScRgb || (fmtFlags.outputPq && fmtFlags.isPq && frameSettings.hdrMode != 3);
    filter::UpdateInternalLut(frameSettings, linearSpaceShader, hdrContent);
    MaybeRefreshLut(dev, cl, s);
    fmtFlags.bakedGrade = filter::BakedGradeActive() && lutSize_ >= 2;

    // Bind real scene depth texture when depth effects or Depth Debug View are active.
    const bool depthConsumer = frameSettings.debugView == 3 ||
                               (frameSettings.depthEnabled &&
                                (frameSettings.depthFog > 0.001f || frameSettings.depthSkyTint > 0.001f ||
                                 frameSettings.depthDofEnabled));
    DXGI_FORMAT depSrvFmt = DXGI_FORMAT_UNKNOWN;
    if (filterNeeded && depthConsumer && depthTex) {
        depSrvFmt = ResolveDepthSrvFormat(depthTex->GetDesc().Format);
    }
    const bool depthOk = (depSrvFmt != DXGI_FORMAT_UNKNOWN);
    if (depthOk) {
        if (depthRes_[s] != depthTex || depthFmt_[s] != depSrvFmt) {
            D3D12_SHADER_RESOURCE_VIEW_DESC dsd = {};
            dsd.Format = depSrvFmt;
            dsd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            dsd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            dsd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(depthTex, &dsd, SrvCpu(kSrvDepthFirst + static_cast<UINT>(s)));
            depthRes_[s] = depthTex;
            depthFmt_[s] = depSrvFmt;
        }
        if (depthReversedHint >= 0)
            frameSettings.depthReversed = (depthReversedHint != 0);
    } else if (depthRes_[s] != nullptr) {
        dev->CreateShaderResourceView(depthDummy_, nullptr, SrvCpu(kSrvDepthFirst + static_cast<UINT>(s)));
        depthRes_[s] = nullptr;
        depthFmt_[s] = DXGI_FORMAT_UNKNOWN;
    }
    fmtFlags.depthAvailable = depthOk;
    lastDepthBound_ = depthOk;

    const float peakNits = (frameSettings.hdrPeakNits > 0.0f)
                               ? frameSettings.hdrPeakNits
                               : (displayPeakNits >= 100.0f ? displayPeakNits : 1000.0f);

    shaders::CB cbFull = {};
    shaders::FillCB(cbFull, frameSettings, frame_++, w, h, lutSize_, peakNits, fmtFlags, true);

    bool bloomOn = filterNeeded && (cbFull.flags & shaders::FLAG_BLOOM) != 0;
    const bool merged = (cbFull.flags & shaders::FLAG_MERGED) != 0;

    if (filterNeeded) {
        if (merged) {
            if (!EnsureMergedTarget(dev))
                return false;
        } else {
            if (!EnsureTwoPassTargets(dev))
                return false;
            if (bloomOn && !EnsureBloomTargets(dev, w, h, frameSettings, s)) {
                bloomOn = false;
                cbFull.flags &= ~shaders::FLAG_BLOOM;
            }
        }
    }
    if (!bloomOn)
        cbFull.flags &= ~shaders::FLAG_BLOOM;

    // Decide whether to sample the 64x64 luminance grid on this frame.
    const unsigned long long nowMs = GetTickCount64();
    int lumaCapture = 0; // 0=none, 1=input, 2=output
    bool lumaExposure = false;
    if (histSampling && !histPending_ &&
        filter::LuminanceSampleDue(nowMs, lastLumSampleMs_, filter::LuminanceSampleIntervalMs(autoExposureOn))) {
        discardExposure_ = false;
        const bool sampleForExposure = autoExposureOn && (!histRequested || ((histSampleSerial_++ & 1u) == 0u));
        lumaCapture = sampleForExposure ? 1 : 2;
        lumaExposure = sampleForExposure;
        if (!filterNeeded)
            lumaCapture = 1;
    }

    if (!filterNeeded && lumaCapture == 0)
        return false;

    const shaders::ShaderVariant variant =
        (filterNeeded && merged) ? shaders::SelectShaderVariant(cbFull, frameSettings) : shaders::ShaderVariant::Full;

    const UINT baseSlice = static_cast<UINT>(s) * kCbSlicesPerSlot;
    const UINT fullSlice = baseSlice + 0;
    const UINT bloomSlice = baseSlice + 1;
    const UINT lumaSlice = baseSlice + 2;
    std::memcpy(cbMap_ + static_cast<size_t>(fullSlice) * kCbSliceBytes, &cbFull, sizeof(cbFull));

    UINT bloomW = 1, bloomH = 1;
    if (bloomOn) {
        shaders::ComputeBloomExtent(w, h, frameSettings.bloomDownscale, bloomW, bloomH);
        shaders::CB cbHalf = cbFull;
        cbHalf.tsX = 1.0f / static_cast<float>(bloomW);
        cbHalf.tsY = 1.0f / static_cast<float>(bloomH);
        std::memcpy(cbMap_ + static_cast<size_t>(bloomSlice) * kCbSliceBytes, &cbHalf, sizeof(cbHalf));
    }

    if (lumaCapture != 0) {
        int lf = 0;
        if (fmtFlags.isPq)
            lf |= shaders::FLAG_PQ;
        else if (fmtFlags.isScRgb)
            lf |= shaders::FLAG_SCRGB;
        else
            lf |= shaders::FLAG_SRGB;
        shaders::CB cbLuma = {};
        cbLuma.flags = lf;
        cbLuma.tsX = 1.0f / static_cast<float>(w);
        cbLuma.tsY = 1.0f / static_cast<float>(h);
        cbLuma.hdrPaperWhite = cbFull.hdrPaperWhite;
        std::memcpy(cbMap_ + static_cast<size_t>(lumaSlice) * kCbSliceBytes, &cbLuma, sizeof(cbLuma));
    }

    const D3D12_GPU_VIRTUAL_ADDRESS cbFullGpu = cbGpuBase_ + static_cast<UINT64>(fullSlice) * kCbSliceBytes;
    const D3D12_GPU_VIRTUAL_ADDRESS cbBloomGpu = cbGpuBase_ + static_cast<UINT64>(bloomSlice) * kCbSliceBytes;
    const D3D12_GPU_VIRTUAL_ADDRESS cbLumaGpu = cbGpuBase_ + static_cast<UINT64>(lumaSlice) * kCbSliceBytes;

    D3D12_VIEWPORT fullVp = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f };
    D3D12_VIEWPORT bloomVp = { 0.0f, 0.0f, static_cast<float>(bloomW), static_cast<float>(bloomH), 0.0f, 1.0f };
    D3D12_RECT fullSc = { 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
    D3D12_RECT bloomSc = { 0, 0, static_cast<LONG>(bloomW), static_cast<LONG>(bloomH) };

    const bool wantTiming = (frameSettings.gpuTiming || frameSettings.gpuBudgetMode > 0 || frameSettings.adaptiveQuality) &&
                            timestampHeap_ && timestampReadback_ && timestampFreq_ > 0;
    const UINT tsBase = static_cast<UINT>(s) * kTsPerSlot;

    // targetTex: rest -> SRV
    if (targetRestState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        D3D12_RESOURCE_BARRIER b0 = MakeTransition(targetTex, targetRestState,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b0);
    }

    if (wantTiming)
        cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 0);

    ID3D12DescriptorHeap* heaps[] = { srvHeap_ };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(rootSig_);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    if (lumaCapture == 1)
        RecordLumaPass(cl, kSrvInputFirst + static_cast<UINT>(s), cbLumaGpu, lumaExposure);

    if (!filterNeeded) {
        if (targetRestState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            D3D12_RESOURCE_BARRIER r0 = MakeTransition(targetTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                       targetRestState);
            cl->ResourceBarrier(1, &r0);
        }
        if (wantTiming) {
            for (UINT q = 1; q < kTsPerSlot; ++q)
                cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + q);
            cl->ResolveQueryData(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase, kTsPerSlot,
                                 timestampReadback_, static_cast<UINT64>(tsBase) * sizeof(UINT64));
            timestampPending_[s] = true;
        }
        return true;
    }

    if (depthOk && depthRestState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        D3D12_RESOURCE_BARRIER bd0 = MakeTransition(depthTex, depthRestState,
                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &bd0);
    }

    cl->SetGraphicsRootConstantBufferView(0, cbFullGpu);
    cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvInputFirst + static_cast<UINT>(s)));
    cl->SetGraphicsRootDescriptorTable(2, SrvGpu(kSrvLut));
    cl->SetGraphicsRootDescriptorTable(3, SrvGpu(kSrvBloom0));
    cl->SetGraphicsRootDescriptorTable(4, SrvGpu(kSrvDepthFirst + static_cast<UINT>(s)));

    // Pass 1: final -> rt1A_ (merged) or rt1B_ (two-pass FP16).
    D3D12_CPU_DESCRIPTOR_HANDLE hRt1 = RtvCpu(merged ? kRtvRt1A : kRtvRt1B);
    cl->OMSetRenderTargets(1, &hRt1, FALSE, nullptr);
    cl->RSSetViewports(1, &fullVp);
    cl->RSSetScissorRects(1, &fullSc);
    cl->SetPipelineState(merged ? psoFinalMerged_[static_cast<int>(variant)] : psoFinalTwoPass_);
    cl->DrawInstanced(3, 1, 0, 0);

    if (wantTiming)
        cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 1);

    if (merged) {
        D3D12_RESOURCE_BARRIER m01[2] = {
            MakeTransition(rt1A_, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
            MakeTransition(targetTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
        };
        cl->ResourceBarrier(2, m01);
        cl->CopyResource(targetTex, rt1A_);
        if (lumaCapture == 2) {
            D3D12_RESOURCE_BARRIER mL[2] = {
                MakeTransition(targetTex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                MakeTransition(rt1A_, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(2, mL);
            if (wantTiming) {
                cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 2);
                cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 3);
            }
            RecordLumaPass(cl, kSrvInputFirst + static_cast<UINT>(s), cbLumaGpu, lumaExposure);
            if (targetRestState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
                D3D12_RESOURCE_BARRIER mEnd = MakeTransition(targetTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                             targetRestState);
                cl->ResourceBarrier(1, &mEnd);
            }
        } else {
            D3D12_RESOURCE_BARRIER m23[2] = {
                MakeTransition(targetTex, D3D12_RESOURCE_STATE_COPY_DEST, targetRestState),
                MakeTransition(rt1A_, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(2, m23);
            if (wantTiming) {
                cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 2);
                cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 3);
            }
        }
    } else {
        D3D12_RESOURCE_BARRIER b1 = MakeTransition(rt1B_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b1);

        if (bloomOn) {
            const bool compact = (bloomFmt_ == DXGI_FORMAT_R11G11B10_FLOAT);
            ID3D12PipelineState* psoBrightUse = compact ? psoBrightCompact_ : psoBright_;
            ID3D12PipelineState* psoBlurHUse = compact ? psoBlurHCompact_ : psoBlurH_;
            ID3D12PipelineState* psoBlurVUse = compact ? psoBlurVCompact_ : psoBlurV_;

            D3D12_RESOURCE_BARRIER bStart = MakeTransition(bloom_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                           D3D12_RESOURCE_STATE_RENDER_TARGET);
            cl->ResourceBarrier(1, &bStart);

            cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvRt1B));
            D3D12_CPU_DESCRIPTOR_HANDLE hBloom0 = RtvCpu(kRtvBloom0);
            cl->OMSetRenderTargets(1, &hBloom0, FALSE, nullptr);
            cl->RSSetViewports(1, &bloomVp);
            cl->RSSetScissorRects(1, &bloomSc);
            cl->SetPipelineState(psoBrightUse);
            cl->DrawInstanced(3, 1, 0, 0);

            cl->SetGraphicsRootConstantBufferView(0, cbBloomGpu);
            D3D12_RESOURCE_BARRIER b2 = MakeTransition(bloom_[0], D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b2);
            cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvBloom0));
            D3D12_CPU_DESCRIPTOR_HANDLE hBloom1 = RtvCpu(kRtvBloom1);
            cl->OMSetRenderTargets(1, &hBloom1, FALSE, nullptr);
            cl->SetPipelineState(psoBlurHUse);
            cl->DrawInstanced(3, 1, 0, 0);

            D3D12_RESOURCE_BARRIER b34[2] = {
                MakeTransition(bloom_[1], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                MakeTransition(bloom_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(2, b34);
            cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvBloom1));
            cl->OMSetRenderTargets(1, &hBloom0, FALSE, nullptr);
            cl->SetPipelineState(psoBlurVUse);
            cl->DrawInstanced(3, 1, 0, 0);

            D3D12_RESOURCE_BARRIER b5[2] = {
                MakeTransition(bloom_[0], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                MakeTransition(bloom_[1], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(2, b5);
            cl->SetGraphicsRootConstantBufferView(0, cbFullGpu);
        }

        if (wantTiming)
            cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 2);

        // Pass 5: composite rt1B_ (+bloom) -> rtOut_
        cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvRt1B));
        cl->SetGraphicsRootDescriptorTable(3, SrvGpu(kSrvBloom0));
        D3D12_CPU_DESCRIPTOR_HANDLE hOut = RtvCpu(kRtvOut);
        cl->OMSetRenderTargets(1, &hOut, FALSE, nullptr);
        cl->RSSetViewports(1, &fullVp);
        cl->RSSetScissorRects(1, &fullSc);
        cl->SetPipelineState(psoComposite_);
        cl->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER c01[2] = {
            MakeTransition(rtOut_, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
            MakeTransition(targetTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
        };
        cl->ResourceBarrier(2, c01);
        cl->CopyResource(targetTex, rtOut_);

        if (wantTiming)
            cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 3);

        if (lumaCapture == 2) {
            D3D12_RESOURCE_BARRIER cL[3] = {
                MakeTransition(targetTex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                MakeTransition(rtOut_, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                MakeTransition(rt1B_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(3, cL);
            RecordLumaPass(cl, kSrvInputFirst + static_cast<UINT>(s), cbLumaGpu, lumaExposure);
            if (targetRestState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
                D3D12_RESOURCE_BARRIER cEnd = MakeTransition(targetTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                             targetRestState);
                cl->ResourceBarrier(1, &cEnd);
            }
        } else {
            D3D12_RESOURCE_BARRIER c234[3] = {
                MakeTransition(targetTex, D3D12_RESOURCE_STATE_COPY_DEST, targetRestState),
                MakeTransition(rtOut_, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                MakeTransition(rt1B_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(3, c234);
        }
    }

    if (depthOk && depthRestState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        D3D12_RESOURCE_BARRIER bd1 = MakeTransition(depthTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                    depthRestState);
        cl->ResourceBarrier(1, &bd1);
    }

    if (wantTiming) {
        cl->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 4);
        cl->ResolveQueryData(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, tsBase, kTsPerSlot,
                             timestampReadback_, static_cast<UINT64>(tsBase) * sizeof(UINT64));
        timestampPending_[s] = true;
    } else {
        timestampPending_[s] = false;
    }

    // Track bloom idle timeout for lazy release.
    if (bloomOn) {
        bloomUsedLastFrame_ = true;
        bloomLastUseMs_ = nowMs;
    } else {
        bloomUsedLastFrame_ = false;
        if (bloomAllocated_ && nowMs >= bloomLastUseMs_ && nowMs - bloomLastUseMs_ >= 8000)
            ReleaseBloomIfIdle(nowMs, s);
    }

    // Publish performance monitor snapshot.
    const int passCount = 1 + (bloomOn ? 3 : 0) + (merged ? 0 : 1);
    perf::SetFrame(static_cast<int>(RenderApi::D3D12), static_cast<int>(w), static_cast<int>(h),
                   merged ? "Single-pass (merged)" : "Two-pass (FP16)",
                   shaders::ShaderVariantName(variant), passCount, 1,
                   true, false, wantTiming, filter::GpuTimingSupported());
    perf::SetHistogramMode(autoExposureOn ? "GPU 64x64 AutoExposure" : (histRequested ? "GPU 64x64 Histogram" : "Off"),
                           true);
    perf::SetVramBytes(vramBytes_);
    perf::SetBudget(frameSettings.gpuBudgetMode > 0 && frameSettings.gpuBudgetMode < 5,
                    frameSettings.gpuBudgetMode, budgetStep);

    filter::NotifyFilteredFrame();
    return true;
}

} // namespace cfx
