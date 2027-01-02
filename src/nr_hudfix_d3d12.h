#pragma once
// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 mochizuki0323 (MIT base shader logic, hudfix.comp)
// Copyright (c) 2026 TheAutomatic (hudfix.comp preload/mode-5/ShowMask logic used under special permission)
// Modifications Copyright (C) 2026-2027 kagennotsuki
// Distributed as part of 2RadeonNR under GPL-3.0-only; full license text in repository root LICENSE.
// Special permission record: Licenses/TheAutomatic-Permission.md
// Self-contained D3D12 compute pipeline porting mochizuki0323/DLSSNR-AMD MIT hudfix.comp (94190508)
// plus the cited TheAutomatic hudfix.comp delta to HLSL CS 5.0.
//
// Formula (NVIDIA DLSSNR.UICorrection / RenoDX prefg_compose.cs_5_1.hlsl):
//     Final = Back + (1 - alpha) * (Enhanced - Hudless)
//
// Three compute entry points:
//   CSClear   - clears the 4x1 R32_UINT counters in u1
//   CSCount   - compares Back (t0) vs Hudless (t1), accumulating s_hud (Epsilon) and s_coarse (kGrainTolerance)
//   CSCompose - writes u0 according to HudMode (0=UI.r, 1=UI.a, 2=RGB diff mask + HudLimit/Residual, 5=chain pick)

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace TwoRadeonHudFix {

using Microsoft::WRL::ComPtr;

enum class ProtectMode : int {
    Off        = 0,
    NativeOnly = 1,
    Auto       = 2,
};

enum class ActiveSource : int {
    Off      = 0,
    Native   = 1,
    Captured = 2,
    Chain    = 3,
    Fallback = 4,
    Paired   = 5,
};

struct Params {
    uint32_t hudMode   = 2u;       // 0 = UI.r, 1 = UI.a, 2 = RGB diff mask, 5 = chain capture pick
    uint32_t showMask  = 0u;       // 1 = visualize HUD mask instead of composed image
    uint32_t hudLimit  = 0u;       // 0 = auto (25% of Width * Height)
    uint32_t residual  = 1u;       // 0 = back whole above limit, 1 = grain residual (Auto), 2 = enhanced whole
    float    epsilon   = 0.008f;   // RGB diff threshold (relative above 1.0 for HDR/scRGB)
    float    limitPct  = 25.0f;    // used when hudLimit == 0
    uint32_t pairDirection = 0; // 1 or 2: HUD-bearing input; zero validates only
};

struct RootConstants {
    uint32_t Width;
    uint32_t Height;
    uint32_t ShowMask;
    uint32_t HudLimit;
    uint32_t Residual;
    uint32_t HudMode;
    float    Epsilon;
    uint32_t Reserved;
};

static constexpr float kGrainTolerance = 1.0f / 16.0f;

static constexpr const char kHudFixHlsl[] = R"HLSL(
Texture2D<float4>   t0 : register(t0); // Back (frame with HUD)
Texture2D<float4>   t1 : register(t1); // Hudless (frame without HUD)
Texture2D<float4>   t2 : register(t2); // Enhanced (NR output on Hudless)
Texture2D<float4>   t3 : register(t3); // Optional UI texture (alpha in .r or .a)
RWTexture2D<float4> u0 : register(u0); // Output composed frame
RWTexture2D<uint>   u1 : register(u1); // 4x1 R32_UINT counters: [0,0]=s_hud, [1,0]=s_coarse

cbuffer HudFixCB : register(b0) {
    uint  Width;
    uint  Height;
    uint  ShowMask;
    uint  HudLimit;
    uint  Residual;
    uint  HudMode;
    float Epsilon;
    uint  Reserved;
};

static const float kGrainTolerance = 1.0f / 16.0f;

groupshared uint s_hud;
groupshared uint s_coarse;

bool differs(float3 a, float3 b, float tolerance) {
    float3 scale = max(float3(1.0f, 1.0f, 1.0f), abs(b));
    return any(abs(a - b) > tolerance * scale);
}

[numthreads(8, 8, 1)]
void CSClear(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x < 4u && dtid.y == 0u) {
        u1[dtid.xy] = 0u;
    }
}

[numthreads(8, 8, 1)]
void CSCount(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0u) {
        s_hud = 0u;
        s_coarse = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    bool inside = (dtid.x < Width && dtid.y < Height);
    if (inside) {
        int3 p = int3(dtid.xy, 0);
        float3 a = t0.Load(p).rgb;
        float3 b = t1.Load(p).rgb;
        if (differs(a, b, Epsilon))        InterlockedAdd(s_hud, 1u);
        if (differs(a, b, kGrainTolerance)) InterlockedAdd(s_coarse, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    if (gi == 0u) {
        if (s_hud != 0u)    InterlockedAdd(u1[uint2(0, 0)], s_hud);
        if (s_coarse != 0u) InterlockedAdd(u1[uint2(1, 0)], s_coarse);
    }
}

[numthreads(8, 8, 1)]
void CSCompose(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0u) {
        s_hud = (HudMode == 2u || HudMode == 5u) ? u1[uint2(0, 0)] : 0u;
        s_coarse = ((HudMode == 2u || HudMode == 5u) && s_hud > HudLimit && Residual != 0u && Residual != 2u)
            ? u1[uint2(1, 0)] : 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (dtid.x >= Width || dtid.y >= Height) return;
    int3 p = int3(dtid.xy, 0);

    // HudMode 5: chain capture's pick before NR layers.
    // Intentional extension over upstream: sync HudMode 2's film-grain tolerance (s_coarse <= HudLimit,
    // guarded by s_hud < 95% of frame) so film-grain games like Control don't falsely reject valid hudless frames.
    if (HudMode == 5u) {
        bool accept = (s_hud <= HudLimit);
        if (!accept && Residual != 0u && Residual != 2u && s_coarse <= HudLimit) {
            uint totalPx = Width * Height;
            accept = (s_hud < (totalPx - totalPx / 20u));
        }
        u0[dtid.xy] = accept ? t1.Load(p) : t0.Load(p);
        return;
    }

    float4 back     = t0.Load(p);
    float4 hudless  = t1.Load(p);
    float4 enhanced = t2.Load(p);
    float4 result;

    if (HudMode == 2u) {
        bool hud = false;
        bool grainMode = false;
        if (s_hud > HudLimit) {
            if (Residual == 2u) {
                result = float4(enhanced.rgb, back.a);
            } else if (Residual != 0u && s_coarse <= HudLimit) {
                grainMode = true;
                hud = differs(back.rgb, hudless.rgb, kGrainTolerance);
                result = hud
                    ? back
                    : float4(back.rgb + (enhanced.rgb - hudless.rgb), back.a);
            } else {
                result = back;
            }
        } else {
            hud = differs(back.rgb, hudless.rgb, Epsilon);
            result = hud ? back : float4(enhanced.rgb, back.a);
        }
        if (ShowMask != 0u) {
            if (s_hud > HudLimit && !grainMode) hud = differs(back.rgb, hudless.rgb, Epsilon);
            result = hud ? float4(1.0f, 1.0f, 1.0f, 1.0f) : float4(0.0f, 0.0f, 0.0f, 1.0f);
        }
    } else {
        float4 ui = t3.Load(p);
        float alpha = saturate(HudMode == 0u ? ui.r : ui.a);
        result = (alpha >= 1.0f)
            ? back
            : float4(back.rgb + (1.0f - alpha) * (enhanced.rgb - hudless.rgb), back.a);
        if (ShowMask != 0u) {
            result = float4(alpha, alpha, alpha, 1.0f);
        }
    }
    u0[dtid.xy] = result;
}

// Mode 6. t0 is the actual final image. t1/t2 are two same-frame
// intermediates, potentially in another transfer function or separated by a
// subtle full-screen sharpening/grain pass. Learn a symmetric per-channel
// mapping where the two inputs agree. No absolute screen coordinates.
float3 PairR4(float3 v) { return sqrt(sqrt(saturate(v / 16.0))); }
uint PairBin(float v, uint c) {
    return 8u + 2u * (512u*c + min(511u, (uint)(sqrt(sqrt(saturate(v/16.0))) * 512.0)));
}
bool PairValid(float3 a) { return all(a>=0.0) && all(a<=16.0); }
float PairMax(float3 a) { return max(a.r,max(a.g,a.b)); }
bool PairAgree(float3 a, float3 b) { return PairMax(abs(PairR4(a) - PairR4(b))) <= 0.012; }
bool PairCoarseDiff(float3 ca, float3 cb) {
    float dc = PairMax(abs(ca - cb));
    float lo = min(PairMax(ca), PairMax(cb));
    return dc > max(0.08, 0.35 * lo);
}

[numthreads(64,1,1)]
void PairClear(uint3 id:SV_DispatchThreadID) { u1[uint2(id.x,0)] = 0u; }

[numthreads(8,8,1)]
void PairLearn(uint3 id:SV_DispatchThreadID) {
    uint2 xy=id.xy*4;
    if(xy.x>=Width || xy.y>=Height) return;
    int3 p=int3(xy,0);
    float3 a=t1.Load(p).rgb, b=t2.Load(p).rgb, f=t0.Load(p).rgb;
    if(!PairValid(a) || !PairValid(b) || !PairAgree(a,b) || !all(saturate(f)==f)) return;
    InterlockedAdd(u1[uint2(4,0)], 1u);
    float3 mid = 0.5 * (a + b);
    [unroll] for(uint c=0;c<3;++c) {
        uint bin=PairBin(mid[c],c);
        InterlockedAdd(u1[uint2(bin,0)],1u);
        InterlockedAdd(u1[uint2(bin+1,0)],uint(f[c]*1023.0+0.5));
    }
}

float PairRead(uint k) {
    uint n=u1[uint2(k,0)];
    return n>0 ? float(u1[uint2(k+1,0)])/(1023.0*float(n)) : -1.0;
}
float3 PairColor(float3 v) {
    float3 outColor;
    [unroll] for(uint c=0;c<3;++c) {
        uint k=PairBin(v[c],c);
        float x=PairRead(k);
        // Empty bins are common in sparse highlights. Do not extrapolate
        // across a channel boundary or guess a missing background.
        if(x<0 && k>8u+c*1024u) x=PairRead(k-2);
        if(x<0 && k<1030u+c*1024u) x=PairRead(k+2);
        outColor[c]=x;
    }
    return outColor;
}

// u1[0..3] = [exactChanged, exactFirst, exactSecond, bad]
// u1[4..7] = [agree4x4, coarseChanged, coarseFirst, coarseSecond]
groupshared uint pChanged,pFirst,pSecond,pBad,pCoarse,pCoarseA,pCoarseB;
[numthreads(8,8,1)]
void PairVote(uint3 id:SV_DispatchThreadID,uint gi:SV_GroupIndex) {
    if(!gi){pChanged=0;pFirst=0;pSecond=0;pBad=0;pCoarse=0;pCoarseA=0;pCoarseB=0;}
    GroupMemoryBarrierWithGroupSync();
    if(id.x<Width && id.y<Height) {
        int3 p=int3(id.xy,0);
        float3 a=t1.Load(p).rgb,b=t2.Load(p).rgb;
        if(!PairValid(a)||!PairValid(b)) InterlockedAdd(pBad,1u);
        else {
            bool exactDiff=any(a!=b);
            bool agreed=!exactDiff || PairAgree(a,b);
            if(exactDiff) {
                InterlockedAdd(pChanged,1u);
                float3 f=t0.Load(p).rgb,ca=PairColor(a),cb=PairColor(b);
                if(all(ca>=0)&&all(cb>=0)){
                    float da=PairMax(abs(f-ca)),db=PairMax(abs(f-cb));
                    bool v1=(da<0.025 && da+0.009<db);
                    bool v2=(db<0.025 && db+0.009<da);
                    if(v1) InterlockedAdd(pFirst,1u);
                    if(v2) InterlockedAdd(pSecond,1u);
                    if(PairCoarseDiff(ca,cb)) {
                        InterlockedAdd(pCoarse,1u);
                        if(v1) InterlockedAdd(pCoarseA,1u);
                        if(v2) InterlockedAdd(pCoarseB,1u);
                    }
                }
            }
            if(agreed && gi==27) {
                float3 f=t0.Load(p).rgb,ca=PairColor(a),cb=PairColor(b);
                if(any(ca<0)||any(cb<0)||min(PairMax(abs(f-ca)),PairMax(abs(f-cb)))>0.035)
                    InterlockedAdd(pBad,1u);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if(!gi){
        if(pChanged) InterlockedAdd(u1[uint2(0,0)],pChanged);
        if(pFirst)   InterlockedAdd(u1[uint2(1,0)],pFirst);
        if(pSecond)  InterlockedAdd(u1[uint2(2,0)],pSecond);
        if(pBad)     InterlockedAdd(u1[uint2(3,0)],pBad);
        if(pCoarse)  InterlockedAdd(u1[uint2(5,0)],pCoarse);
        if(pCoarseA) InterlockedAdd(u1[uint2(6,0)],pCoarseA);
        if(pCoarseB) InterlockedAdd(u1[uint2(7,0)],pCoarseB);
    }
}

[numthreads(8,8,1)]
void PairCompose(uint3 id:SV_DispatchThreadID) {
    if(id.x>=Width || id.y>=Height) return;
    int3 p=int3(id.xy,0);
    float4 f=t0.Load(p);
    uint nExact=u1[uint2(0,0)],eA=u1[uint2(1,0)],eB=u1[uint2(2,0)],bad=u1[uint2(3,0)];
    uint nAgree=u1[uint2(4,0)],nCoarse=u1[uint2(5,0)],cA=u1[uint2(6,0)],cB=u1[uint2(7,0)];
    uint learnTotal=((Width+3u)/4u)*((Height+3u)/4u);
    // Exact path for bit-clean pairs (e.g. RE2); coarse fallback when >=75% of the
    // scene agrees within subtle sharpening/grain tolerance (e.g. RE3).
    bool useCoarse=(nExact>HudLimit) && (nAgree*4u>=learnTotal*3u);
    uint n=useCoarse ? nCoarse : nExact;
    uint a=useCoarse ? cA : eA;
    uint b=useCoarse ? cB : eB;
    uint winner=a>b ? 1u:2u;
    uint minVotes=max(12u,min(n/10u,max(256u,n/50u)));
    bool ok=n>=16 && n<=HudLimit && bad<=Width*Height/2048u &&
            max(a,b)>=minVotes && max(a,b)>min(a,b)*4u && winner==Reserved;
    if(ok){
        float3 x=t1.Load(p).rgb,y=t2.Load(p).rgb;
        if(any(x!=y) && PairValid(x) && PairValid(y)){
            if(!useCoarse) {
                float3 scene=PairColor(winner==1u?y:x);
                if(all(scene>=0.0)) f.rgb=scene;
            } else {
                float3 cx=PairColor(x),cy=PairColor(y);
                if(all(cx>=0.0)&&all(cy>=0.0)&&PairCoarseDiff(cx,cy)) {
                    f.rgb=(winner==1u?cy:cx);
                }
            }
        }
    }
    u0[id.xy]=f;
}

// Native HDR10 HUD-less inputs may be PQ in a floating point container
// or linear scRGB. Vote on the current pair before entering the PQ transport.
float3 HdrPq(float3 c) {
    float3 wide=float3(dot(c,float3(.627404,.329283,.043313)),
                       dot(c,float3(.069097,.91954,.011362)),
                       dot(c,float3(.016391,.088013,.895595)));
    float3 x=pow(saturate(wide*.008),2610.0/16384.0);
    return pow((3424.0/4096.0+(2413.0/128.0)*x)/(1+(2392.0/128.0)*x),2523.0/32.0);
}
groupshared uint samePq,sameLinear;
[numthreads(16,16,1)]
void HdrVote(uint3 id:SV_GroupThreadID,uint gi:SV_GroupIndex) {
    if(!gi){samePq=0;sameLinear=0;}
    GroupMemoryBarrierWithGroupSync();
    uint2 counts=0;
    for(uint y=id.y;y<64;y+=16) for(uint x=id.x;x<64;x+=16) {
        int3 p=int3((uint2(x,y)*2+1)*uint2(Width,Height)/128,0);
        float3 a=t0.Load(p).rgb,b=t1.Load(p).rgb;
        if(all(isfinite(b))) {
            counts.x+=all(abs(a-b)<.018)?1:0;
            counts.y+=all(abs(a-HdrPq(b))<.018)?1:0;
        }
    }
    InterlockedAdd(samePq,counts.x); InterlockedAdd(sameLinear,counts.y);
    GroupMemoryBarrierWithGroupSync();
    if(!gi) {
        uint mode=max(samePq,sameLinear)<2458 ? 0 : (samePq>=sameLinear?1:2);
        u1[uint2(0,0)]=mode;
        u1[uint2(1,0)]=samePq; u1[uint2(2,0)]=sameLinear;
    }
}
[numthreads(8,8,1)]
void HdrPack(uint3 id:SV_DispatchThreadID) {
    if(id.x>=Width || id.y>=Height)return;
    uint mode=u1[uint2(0,0)];
    float4 back=t0[id.xy];
    float3 c=t1[id.xy].rgb;
    if(mode==0 || !all(isfinite(c))) {u0[id.xy]=back;return;}
    u0[id.xy]=float4(mode==2?HdrPq(c):saturate(c),back.a);
}
)HLSL";

class Engine {
public:
    static constexpr uint32_t kMaxSlots = 4;
    static constexpr uint32_t kDescPerSlot = 6; // t0..t3 (4 SRV) + u0..u1 (2 UAV)

    bool EnsureInit(ID3D12Device* dev) {
        if (ready_ && dev_ == dev) return true;
        if (!dev) return false;
        Shutdown();

        // Root signature:
        //   [0] 8 root 32-bit constants at b0
        //   [1] Descriptor table: t0..t3 (4 SRVs)
        //   [2] Descriptor table: u0..u1 (2 UAVs)
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 4;
        srvRange.BaseShaderRegister = 0;
        srvRange.OffsetInDescriptorsFromTableStart = 0;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 2;
        uavRange.BaseShaderRegister = 0;
        uavRange.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER rp[3]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.ShaderRegister = 0;
        rp[0].Constants.RegisterSpace = 0;
        rp[0].Constants.Num32BitValues = sizeof(RootConstants) / sizeof(uint32_t);
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1;
        rp[1].DescriptorTable.pDescriptorRanges = &srvRange;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[2].DescriptorTable.NumDescriptorRanges = 1;
        rp[2].DescriptorTable.pDescriptorRanges = &uavRange;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3;
        rsd.pParameters = rp;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> sigBlob, errBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)))
            return false;
        if (FAILED(dev->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                            IID_PPV_ARGS(&rs_))))
            return false;

        auto compilePso = [&](const char* entry, ComPtr<ID3D12PipelineState>& outPso) -> bool {
            ComPtr<ID3DBlob> cs, err;
            HRESULT hr = D3DCompile(kHudFixHlsl, std::strlen(kHudFixHlsl), "hudfix.hlsl",
                                    nullptr, nullptr, entry, "cs_5_0",
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err);
            if (FAILED(hr) || !cs) return false;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs_.Get();
            pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
            return SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&outPso)));
        };

        if (!compilePso("CSClear", psoClear_) ||
            !compilePso("CSCount", psoCount_) ||
            !compilePso("CSCompose", psoCompose_)) {
            Shutdown();
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kMaxSlots * kDescPerSlot;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) {
            Shutdown();
            return false;
        }
        incSize_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // 4x1 R32_UINT stats texture per slot so concurrent frames never clobber counters
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC sd{};
        sd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        sd.Width = 4096; // first four counters + per-slot transfer lookup for paired inputs
        sd.Height = 1;
        sd.DepthOrArraySize = 1;
        sd.MipLevels = 1;
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.SampleDesc.Count = 1;
        sd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                    nullptr, IID_PPV_ARGS(&stats_[i])))) {
                Shutdown();
                return false;
            }
        }

        dev_ = dev;
        ready_ = true;
        return true;
    }

    void Shutdown() {
        ready_ = false;
        dev_ = nullptr;
        for (auto& s : stats_) s.Reset();
        heap_.Reset();
        for (auto& p : pairPso_) p.Reset();
        for (auto& p : hdrPso_) p.Reset();
        psoCompose_.Reset();
        psoCount_.Reset();
        psoClear_.Reset();
        rs_.Reset();
        incSize_ = 0;
    }

    // All input/output textures must enter in `inOutState` (typically COMMON) and are restored to `inOutState` on exit.
    bool Apply(ID3D12Device* dev,
               ID3D12GraphicsCommandList* cl,
               ID3D12Resource* back,
               ID3D12Resource* hudless,
               ID3D12Resource* enhanced,
               ID3D12Resource* uiTex,
               ID3D12Resource* output,
               DXGI_FORMAT fmt,
               uint32_t w,
               uint32_t h,
               const Params& params,
               uint32_t slotIdx,
               D3D12_RESOURCE_STATES inOutState = D3D12_RESOURCE_STATE_COMMON) {
        if (!dev || !cl || !back || !hudless || !enhanced || !output || !w || !h) return false;
        if (!EnsureInit(dev)) return false;

        if (params.hudMode == 7u) {
            const auto a=back->GetDesc(),b=hudless->GetDesc(),o=output->GetDesc();
            if(a.Format!=DXGI_FORMAT_R10G10B10A2_UNORM || b.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT ||
               o.Format!=a.Format || output==back || output==hudless || !(o.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
            for(const auto& d:{a,b,o}) if(d.Width!=w || d.Height!=h || d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                d.DepthOrArraySize!=1 || d.SampleDesc.Count!=1 || (d.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
            const char* names[]={"HdrVote","HdrPack"};
            if(!EnsurePasses(dev,names,hdrPso_)) return false;
        }
        if (params.hudMode == 6u) {
            if (w>8192 || h>8192 || hudless==enhanced || !EnsurePair(dev)) return false;
        }
        const uint32_t slot = slotIdx % kMaxSlots;
        const uint32_t baseIdx = slot * kDescPerSlot;
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = heap_->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = heap_->GetGPUDescriptorHandleForHeapStart();

        auto cpuAt = [&](uint32_t offset) {
            D3D12_CPU_DESCRIPTOR_HANDLE hdl = cpuBase;
            hdl.ptr += static_cast<SIZE_T>(baseIdx + offset) * incSize_;
            return hdl;
        };
        auto gpuAt = [&](uint32_t offset) {
            D3D12_GPU_DESCRIPTOR_HANDLE hdl = gpuBase;
            hdl.ptr += static_cast<UINT64>(baseIdx + offset) * incSize_;
            return hdl;
        };

        auto mkSrv = [&](ID3D12Resource* res, DXGI_FORMAT fallbackFmt, uint32_t idx) {
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            const DXGI_FORMAT rf = res ? res->GetDesc().Format : fallbackFmt;
            vd.Format = (rf != DXGI_FORMAT_UNKNOWN) ? rf : fallbackFmt;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(res, &vd, cpuAt(idx));
        };

        mkSrv(back, fmt, 0);
        mkSrv(hudless, fmt, 1);
        mkSrv(enhanced, fmt, 2);
        mkSrv(uiTex ? uiTex : back, fmt, 3);

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavOut{};
        const DXGI_FORMAT outFmt = output->GetDesc().Format;
        uavOut.Format = (outFmt != DXGI_FORMAT_UNKNOWN) ? outFmt : fmt;
        uavOut.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(output, nullptr, &uavOut, cpuAt(4));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavStats{};
        uavStats.Format = DXGI_FORMAT_R32_UINT;
        uavStats.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(stats_[slot].Get(), nullptr, &uavStats, cpuAt(5));

        auto transition = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            if (!res || before == after) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            cl->ResourceBarrier(1, &b);
        };
        auto uavBarrier = [&](ID3D12Resource* res) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = res;
            cl->ResourceBarrier(1, &b);
        };

        // Transition unique resources into compute states
        transition(back, inOutState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (hudless != back)
            transition(hudless, inOutState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (enhanced != back && enhanced != hudless)
            transition(enhanced, inOutState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (uiTex && uiTex != back && uiTex != hudless && uiTex != enhanced)
            transition(uiTex, inOutState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(output, inOutState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        const uint64_t totalPx = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        const float pct = std::clamp(params.limitPct, 1.0f, 100.0f);
        const uint32_t hudLimit = params.hudLimit > 0u
            ? params.hudLimit
            : static_cast<uint32_t>(std::max<uint64_t>(1ull, static_cast<uint64_t>(totalPx * (pct / 100.0))));

        RootConstants rc{};
        rc.Width    = w;
        rc.Height   = h;
        rc.ShowMask = params.showMask;
        rc.HudLimit = hudLimit;
        rc.Residual = params.residual;
        rc.HudMode  = params.hudMode;
        rc.Epsilon  = params.epsilon;
        rc.Reserved = params.pairDirection;

        ID3D12DescriptorHeap* heaps[] = { heap_.Get() };
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs_.Get());
        cl->SetComputeRoot32BitConstants(0, sizeof(RootConstants) / sizeof(uint32_t), &rc, 0);
        cl->SetComputeRootDescriptorTable(1, gpuAt(0));
        cl->SetComputeRootDescriptorTable(2, gpuAt(4));

        const uint32_t gx = (w + 7u) / 8u;
        const uint32_t gy = (h + 7u) / 8u;

        if (params.hudMode == 7u) {
            cl->SetPipelineState(hdrPso_[0].Get());
            cl->Dispatch(1,1,1);
            uavBarrier(stats_[slot].Get());
        } else if (params.hudMode == 6u) {
            cl->SetPipelineState(pairPso_[0].Get());
            cl->Dispatch(64,1,1);
            uavBarrier(stats_[slot].Get());
            cl->SetPipelineState(pairPso_[1].Get());
            cl->Dispatch((gx+3)/4,(gy+3)/4,1);
            uavBarrier(stats_[slot].Get());
            cl->SetPipelineState(pairPso_[2].Get());
            cl->Dispatch(gx,gy,1);
            uavBarrier(stats_[slot].Get());
        } else if (params.hudMode == 2u || params.hudMode == 5u) {
            cl->SetPipelineState(psoClear_.Get());
            cl->Dispatch(1, 1, 1);
            uavBarrier(stats_[slot].Get());

            cl->SetPipelineState(psoCount_.Get());
            cl->Dispatch(gx, gy, 1);
            uavBarrier(stats_[slot].Get());
        }

        cl->SetPipelineState(params.hudMode==7u ? hdrPso_[1].Get() : params.hudMode==6u ? pairPso_[3].Get() : psoCompose_.Get());
        cl->Dispatch(gx, gy, 1);
        uavBarrier(output);

        // Restore states
        transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, inOutState);
        if (uiTex && uiTex != back && uiTex != hudless && uiTex != enhanced)
            transition(uiTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, inOutState);
        if (enhanced != back && enhanced != hudless)
            transition(enhanced, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, inOutState);
        if (hudless != back)
            transition(hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, inOutState);
        transition(back, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, inOutState);
        return true;
    }

    ID3D12Resource* StatsTexture(uint32_t slotIdx) const { return stats_[slotIdx % kMaxSlots].Get(); }

private:
    bool ready_ = false;
    ID3D12Device* dev_ = nullptr;
    ComPtr<ID3D12RootSignature> rs_;
    ComPtr<ID3D12PipelineState> psoClear_, psoCount_, psoCompose_, pairPso_[4], hdrPso_[2];
    bool EnsurePair(ID3D12Device* dev) {
        const char* entry[]={"PairClear","PairLearn","PairVote","PairCompose"};
        return EnsurePasses(dev,entry,pairPso_);
    }
    template<size_t N>
    bool EnsurePasses(ID3D12Device* dev,const char* (&entry)[N],ComPtr<ID3D12PipelineState> (&passes)[N]) {
        for (size_t i=0;i<N;++i) {
            if (passes[i]) continue;
            ComPtr<ID3DBlob> cs,err;
            if (FAILED(D3DCompile(kHudFixHlsl,std::strlen(kHudFixHlsl),"hudpair.hlsl",
                nullptr,nullptr,entry[i],"cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&cs,&err))) {
                if(err) OutputDebugStringA(static_cast<const char*>(err->GetBufferPointer()));
                return false;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature=rs_.Get(); pd.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
            if (FAILED(dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&passes[i])))) return false;
        }
        return true;
    }
    ComPtr<ID3D12DescriptorHeap> heap_;
    ComPtr<ID3D12Resource> stats_[kMaxSlots];
    UINT incSize_ = 0;
};

} // namespace TwoRadeonHudFix
