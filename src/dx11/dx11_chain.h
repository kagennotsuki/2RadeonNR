#pragma once
#include "dx11_color.h"

namespace dx11 {
// Test the last pass input against this frame's actual backbuffer. Delayed
// readback controls transport only. The GPU checks the current pair every frame.
class ChainGate {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11ComputeShader> compare, pack;
    Ptr<ID3D11Texture2D> verdict, staging[4];
    Ptr<ID3D11UnorderedAccessView> verdictOut;
    Ptr<ID3D11ShaderResourceView> verdictIn;
    Ptr<ID3D11Buffer> settings;
    bool alphaPath{};
    unsigned cursor{}, passes{};
    DXGI_FORMAT fmt{};
    UINT width{},height{};
    bool init(ID3D11Device* dev) {
        static constexpr char code[] = R"(
Texture2D<float4> full : register(t0);
Texture2D<float4> scene : register(t1);
Texture2D<float4> ui : register(t3);
cbuffer Settings : register(b0) { uint useAlpha, limitSum, pad1, pad2; }
Texture2D<uint4> decision : register(t2);
RWTexture2D<uint4> stats : register(u0);
RWTexture2D<unorm float4> dst : register(u1);
groupshared int dr,dg,db;
groupshared uint covered,low,high,background,foreground;
groupshared uint closeRaw, closeGamma, diffRaw, diffGamma;
float3 encode(float3 v) { return saturate(1.055 * pow(saturate(v),1.0/2.4) - 0.055); }
float err(float3 a,float3 b) { float3 d=abs(a-b); return max(d.x,max(d.y,d.z)); }
[numthreads(16,16,1)]
void validate(uint3 id:SV_GroupThreadID, uint i:SV_GroupIndex) {
    if (i==0) { closeRaw=0; closeGamma=0; diffRaw=0; diffGamma=0; }
    GroupMemoryBarrierWithGroupSync();
    uint w,h; full.GetDimensions(w,h);
    if(useAlpha) {
        if(i==0) { dr=dg=db=0; covered=low=high=background=foreground=0; }
        GroupMemoryBarrierWithGroupSync();
        int3 delta=0; uint3 counts=0;
        for(uint y=id.y;y<64;y+=16) for(uint x=id.x;x<64;x+=16) {
            uint2 p=(uint2(x,y)*2+1)*uint2(w,h)/128;
            float a=saturate(ui[p].a);
            counts+=uint3(round(a*255),a<=.2,a>=.5);
            if(a<=.2) delta+=int3(round(clamp(full[p].rgb-scene[p].rgb,-1,1)*4096));
        }
        InterlockedAdd(dr,delta.x); InterlockedAdd(dg,delta.y); InterlockedAdd(db,delta.z);
        InterlockedAdd(covered,counts.x); InterlockedAdd(low,counts.y); InterlockedAdd(high,counts.z);
        GroupMemoryBarrierWithGroupSync();
        float3 bias=float3(dr,dg,db)/(4096.0*max(1u,low));
        uint2 errors=0;
        for(uint v=id.y;v<64;v+=16) for(uint u=id.x;u<64;u+=16) {
            uint2 p=(uint2(u,v)*2+1)*uint2(w,h)/128;
            float a=saturate(ui[p].a);
            float3 diff=abs(full[p].rgb-scene[p].rgb-bias);
            uint e=uint(round(saturate((diff.r+diff.g+diff.b)/3)*4096));
            errors+=uint2(a<=.2?e:0,a>=.5?e:0);
        }
        InterlockedAdd(background,errors.x); InterlockedAdd(foreground,errors.y);
        GroupMemoryBarrierWithGroupSync();
        if(i==0) {
            float bg=background/(4096.0*max(1u,low)), fg=foreground/(4096.0*max(1u,high));
            bool good=low>=2458 && high>=4 && all(abs(bias)<=.13) && bg<.045 && fg>bg*1.4+.012;
            uint m=covered>limitSum ? 4 : (good?3:0);
            uint3 rgb=uint3(round(saturate(bias+.5)*1024));
            stats[uint2(0,0)]=uint4(m,low,high,rgb.x|(rgb.y<<10)|(rgb.z<<20));
        }
        return;
    }
    uint4 vote=0;
    for(uint y=id.y;y<64;y+=16) for(uint x=id.x;x<64;x+=16) {
        uint2 p=(uint2(x,y)*2+1)*uint2(w,h)/128;
        float3 a=full[p].rgb,b=scene[p].rgb;
        float r=err(a,b),g=err(a,encode(b));
        vote+=uint4(r<0.018,g<0.018,r>0.08,g>0.08);
    }
    InterlockedAdd(closeRaw,vote.x); InterlockedAdd(closeGamma,vote.y);
    InterlockedAdd(diffRaw,vote.z); InterlockedAdd(diffGamma,vote.w);
    GroupMemoryBarrierWithGroupSync();
    if (i==0) {
        bool gamma=closeGamma>closeRaw;
        uint same=max(closeRaw,closeGamma), changed=gamma?diffGamma:diffRaw;
        uint mode=(same>=3072 && changed>=3 && changed<=820)?(gamma?2:1):0;
        stats[uint2(0,0)]=uint4(mode,same,changed,0);
    }
}
[numthreads(8,8,1)]
void convert(uint3 id:SV_DispatchThreadID) {
    uint w,h; full.GetDimensions(w,h);
    if(id.x>=w || id.y>=h) return;
    uint m=decision[uint2(0,0)].x;
    if(useAlpha) {
        float3 color=full[id.xy].rgb;
        float a=m==3?saturate(ui[id.xy].a):(m==4?1:0);
        if(m==3 && a>0) {
            uint bits=decision[uint2(0,0)].w;
            float3 bias=float3(bits&1023,(bits>>10)&1023,(bits>>20)&1023)/1024-.5;
            color=lerp(color,saturate(scene[id.xy].rgb+bias),smoothstep(0,.5,a));
        }
        dst[id.xy]=float4(saturate(color),a);
        return;
    }
    float4 c=m==0?full[id.xy]:scene[id.xy];
    if(m==2) c.rgb=encode(c.rgb);
    dst[id.xy]=saturate(c);
})";
        auto compile=[&](const char* entry,Ptr<ID3D11ComputeShader>& shader) {
            Ptr<ID3DBlob> blob;
            if (FAILED(D3DCompile(code,sizeof(code)-1,"dx11_chain",nullptr,nullptr,entry,"cs_5_0",
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,nullptr))) return false;
            return SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,shader.ReleaseAndGetAddressOf()));
        };
        if (!compile("validate",compare) || !compile("convert",pack)) return false;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth=16; bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        if(FAILED(dev->CreateBuffer(&bd,nullptr,settings.ReleaseAndGetAddressOf()))) return false;
        D3D11_TEXTURE2D_DESC d{};
        d.Width=d.Height=d.ArraySize=d.MipLevels=d.SampleDesc.Count=1;
        d.Format=DXGI_FORMAT_R32G32B32A32_UINT;
        d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateTexture2D(&d,nullptr,verdict.ReleaseAndGetAddressOf())) ||
            FAILED(dev->CreateUnorderedAccessView(verdict.Get(),nullptr,verdictOut.ReleaseAndGetAddressOf())) ||
            FAILED(dev->CreateShaderResourceView(verdict.Get(),nullptr,verdictIn.ReleaseAndGetAddressOf()))) return false;
        d.BindFlags=0; d.Usage=D3D11_USAGE_STAGING; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        for (auto& t:staging) if (FAILED(dev->CreateTexture2D(&d,nullptr,t.ReleaseAndGetAddressOf()))) return false;
        return true;
    }
    bool ready{};
public:
    unsigned match{}, different{}, mode{};
    void reset() { cursor=passes=match=different=mode=0; }
    HRESULT run(ID3D11Device* dev,ID3D11DeviceContext1* ctx,ID3DDeviceContextState* scratch,
                ID3D11ShaderResourceView* full,ID3D11Texture2D* scene,ID3D11UnorderedAccessView* dst,
                ID3D11Texture2D* ui=nullptr,float limit=25.f) {
        if (!full || !scene || !dst || !scratch) return E_INVALIDARG;
        if (!ready && !(ready=init(dev))) return E_FAIL;
        D3D11_TEXTURE2D_DESC desc{};
        scene->GetDesc(&desc);
        if (alphaPath!=(ui!=nullptr) || fmt!=desc.Format || width!=desc.Width || height!=desc.Height) {
            reset(); alphaPath=ui!=nullptr; fmt=desc.Format; width=desc.Width; height=desc.Height;
        }
        Ptr<ID3D11ShaderResourceView> srv;
        if (FAILED(dev->CreateShaderResourceView(scene,nullptr,&srv))) return E_FAIL;
        Ptr<ID3D11ShaderResourceView> mask;
        if(ui && FAILED(dev->CreateShaderResourceView(ui,nullptr,&mask))) return E_FAIL;
        auto* read=staging[cursor%4].Get();
        if (cursor>=4) {
            D3D11_MAPPED_SUBRESOURCE data{};
            if (SUCCEEDED(ctx->Map(read,0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&data))) {
                const auto* stats=static_cast<const UINT*>(data.pData);
                mode=stats[0]; match=stats[1]; different=stats[2];
                passes=mode ? (passes<3 ? passes+1 : 3) : 0;
                ctx->Unmap(read,0);
            }
        }
        Ptr<ID3DDeviceContextState> prev;
        ctx->SwapDeviceContextState(scratch,&prev);
        UINT params[]={UINT(alphaPath),UINT(4096*255*.01f*std::clamp(limit,1.f,100.f)),0,0};
        ctx->UpdateSubresource(settings.Get(),0,nullptr,params,0,0);
        ctx->CSSetConstantBuffers(0,1,settings.GetAddressOf());
        ID3D11ShaderResourceView* views[]={full,srv.Get(),nullptr,mask.Get()};
        ctx->CSSetShaderResources(0,4,views);
        ctx->CSSetShader(compare.Get(),nullptr,0);
        ctx->CSSetUnorderedAccessViews(0,1,verdictOut.GetAddressOf(),nullptr);
        ctx->Dispatch(1,1,1);
        ID3D11UnorderedAccessView* none[]{nullptr,nullptr};
        ctx->CSSetUnorderedAccessViews(0,1,none,nullptr);
        ctx->CopyResource(read,verdict.Get());
        ++cursor;
        if (alphaPath || passes>=3) {
            ctx->CSSetShaderResources(2,1,verdictIn.GetAddressOf());
            ctx->CSSetShader(pack.Get(),nullptr,0);
            ctx->CSSetUnorderedAccessViews(1,1,&dst,nullptr);
            ctx->Dispatch((width+7)/8,(height+7)/8,1);
            ctx->CSSetUnorderedAccessViews(0,2,none,nullptr);
        }
        ID3D11ShaderResourceView* empty[4]{};
        ctx->CSSetShaderResources(0,4,empty);
        ctx->SwapDeviceContextState(prev.Get(),nullptr);
        return alphaPath || passes>=3 ? S_OK : S_FALSE;
    }
};
}
