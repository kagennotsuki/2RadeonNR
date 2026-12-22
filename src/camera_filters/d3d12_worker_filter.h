// CameraFilters v4.1.2 - Worker-GPU D3D12 post-processing filter adapted directly
// from upstream d3d12_renderer.cpp for 2RadeonNR's cross-GPU Form-B pipeline.
#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <cstdint>

#include "shaders_hlsl.h"

namespace cfx {

struct Preset;
struct Settings;

namespace filter {
void EnsureInitialized();
void ApplyPresetSmooth(const Preset& p);
void TickPresetTransition();
void CancelPresetTransition();
} // namespace filter

namespace menu {
void GetStatus(char* out, size_t outSize);
} // namespace menu

class WorkerD3D12Filter {
public:
    static constexpr int kSlots = 6; // matches 2RadeonNR kBCompSlots

    WorkerD3D12Filter() = default;
    ~WorkerD3D12Filter();

    WorkerD3D12Filter(const WorkerD3D12Filter&) = delete;
    WorkerD3D12Filter& operator=(const WorkerD3D12Filter&) = delete;

    // Records CameraFilters v4.1.2 passes onto an already-open worker command list `cl`,
    // operating in-place on `targetTex` (which may lack ALLOW_RENDER_TARGET).
    // Optionally binds the real worker-side scene depth texture `depthTex` (e.g. g_bTexD[slot]).
    // `depthReversedHint`: -1 = use g_settings.depthReversed, 0 = standard Z, 1 = reversed Z.
    // Returns true if the filter actually recorded work on this frame.
    bool Apply(ID3D12Device* dev,
               ID3D12CommandQueue* queue,
               ID3D12GraphicsCommandList* cl,
               ID3D12Resource* targetTex,
               D3D12_RESOURCE_STATES targetRestState,
               int slot,
               int bHdrMode,
               int bOutHdrMode,
               float displayPeakNits,
               bool prevSlotCompleted = true,
               ID3D12Resource* depthTex = nullptr,
               D3D12_RESOURCE_STATES depthRestState = D3D12_RESOURCE_STATE_COMMON,
               int depthReversedHint = -1);

    // Releases all GPU resources (call after waiting for worker GPU idle).
    void Reset();

    bool IsReady() const { return ready_; }
    bool HasFailed() const { return failed_; }
    bool HasDepthBound() const { return lastDepthBound_; }

private:
    static constexpr int kLumaGrid = 64;
    static constexpr UINT kSrvInputFirst = 0;  // 0..5 per-slot color SRV
    static constexpr UINT kSrvRt1A = 6;        // merged target SRV
    static constexpr UINT kSrvRt1B = 7;        // two-pass FP16 intermediate SRV
    static constexpr UINT kSrvBloom0 = 8;
    static constexpr UINT kSrvBloom1 = 9;
    static constexpr UINT kSrvLut = 10;
    static constexpr UINT kSrvDepthFirst = 11; // 11..16 per-slot depth SRV
    static constexpr UINT kSrvHeapSize = kSrvDepthFirst + kSlots;

    static constexpr UINT kRtvRt1A = 0;
    static constexpr UINT kRtvRt1B = 1;
    static constexpr UINT kRtvOut = 2;         // internal output RTV so targetTex needs no ALLOW_RENDER_TARGET
    static constexpr UINT kRtvBloom0 = 3;
    static constexpr UINT kRtvBloom1 = 4;
    static constexpr UINT kRtvLuma = 5;        // 64x64 R32F luminance reduction target
    static constexpr UINT kRtvHeapSize = 6;

    static constexpr UINT kCbSliceBytes = 512; // v4.1.2 CB is 432 bytes -> 512-byte D3D12 alignment
    static constexpr UINT kCbSlicesPerSlot = 3; // 0 = full, 1 = bloom, 2 = luma
    static constexpr UINT kTsPerSlot = 5;       // start, after pass1, after bloom, after composite/copy, end

    bool EnsurePipeline(ID3D12Device* dev, ID3D12CommandQueue* queue, DXGI_FORMAT fmt, UINT w, UINT h,
                        const Settings& frameSettings);
    bool EnsureMergedTarget(ID3D12Device* dev);
    bool EnsureTwoPassTargets(ID3D12Device* dev);
    bool EnsureBloomTargets(ID3D12Device* dev, UINT w, UINT h, const Settings& s, int slot);
    void ReleaseBloomIfIdle(unsigned long long nowMs, int slot);
    void MaybeRefreshLut(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, int slot);
    void RecordLumaPass(ID3D12GraphicsCommandList* cl, UINT sourceSrvIndex, D3D12_GPU_VIRTUAL_ADDRESS cbLumaGpu,
                        bool exposureInput);

    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i) const;
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE RtvCpu(UINT i) const;

    ID3D12Device* dev_ = nullptr;
    ID3D12RootSignature* rootSig_ = nullptr;
    ID3D12PipelineState* psoFinalMerged_[static_cast<int>(shaders::ShaderVariant::Count)] = {};
    ID3D12PipelineState* psoFinalTwoPass_ = nullptr;
    ID3D12PipelineState* psoBright_ = nullptr;
    ID3D12PipelineState* psoBlurH_ = nullptr;
    ID3D12PipelineState* psoBlurV_ = nullptr;
    ID3D12PipelineState* psoBrightCompact_ = nullptr;
    ID3D12PipelineState* psoBlurHCompact_ = nullptr;
    ID3D12PipelineState* psoBlurVCompact_ = nullptr;
    ID3D12PipelineState* psoComposite_ = nullptr;
    ID3D12PipelineState* psoLuma_ = nullptr;

    ID3D12DescriptorHeap* rtvHeap_ = nullptr;
    ID3D12DescriptorHeap* srvHeap_ = nullptr;
    UINT rtvInc_ = 0;
    UINT srvInc_ = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase_ = {};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase_ = {};
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase_ = {};

    ID3D12Resource* rt1A_ = nullptr;
    ID3D12Resource* rt1B_ = nullptr;
    ID3D12Resource* rtOut_ = nullptr;
    ID3D12Resource* bloom_[2] = {};
    UINT bloomW_ = 0;
    UINT bloomH_ = 0;
    DXGI_FORMAT bloomFmt_ = DXGI_FORMAT_UNKNOWN;
    bool bloomAllocated_ = false;
    bool bloomUsedLastFrame_ = false;
    unsigned long long bloomLastUseMs_ = 0;

    ID3D12Resource* lumaTex_ = nullptr;
    ID3D12Resource* histReadback_ = nullptr;
    bool histPending_ = false;
    bool histForExposure_ = false;
    bool exposureActive_ = false;
    bool discardExposure_ = false;
    unsigned long long lastLumSampleMs_ = 0;
    unsigned histSampleSerial_ = 0;

    ID3D12Resource* white3d_ = nullptr;
    ID3D12Resource* depthDummy_ = nullptr;
    ID3D12Resource* lutTex_ = nullptr;
    uint64_t lutTexBytes_ = 0;
    ID3D12Resource* lutStaging_[kSlots] = {};
    ID3D12Resource* retiredRes_[kSlots][3] = {}; // delayed release for LUT / bloom resize
    ID3D12Resource* cbUpload_ = nullptr;
    uint8_t* cbMap_ = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cbGpuBase_ = 0;

    ID3D12Resource* inputRes_[kSlots] = {};
    ID3D12Resource* depthRes_[kSlots] = {};
    DXGI_FORMAT depthFmt_[kSlots] = {};

    ID3D12QueryHeap* timestampHeap_ = nullptr;
    ID3D12Resource* timestampReadback_ = nullptr;
    UINT64 timestampFreq_ = 0;
    bool timestampPending_[kSlots] = {};

    bool fp16Supported_ = false;
    bool r11Supported_ = false;
    bool formatProbed_ = false;
    ID3D12Device* probedDev_ = nullptr;

    UINT w_ = 0;
    UINT h_ = 0;
    DXGI_FORMAT fmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT internalFmt_ = DXGI_FORMAT_UNKNOWN;
    int lutSize_ = 0;
    uint64_t lutGen_ = 0;
    uint32_t frame_ = 0;
    uint64_t vramBytes_ = 0;
    bool ready_ = false;
    bool failed_ = false;
    bool lastDepthBound_ = false;
};

} // namespace cfx
