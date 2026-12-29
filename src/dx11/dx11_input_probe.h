#pragma once
#include "dx11_color.h"
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace nr::asi::hudcap {
// Sparse samples are taken at draw time, before the game can recycle a texture.
// Only aggregate numbers leave the readback queue. No full-frame CPU copies.
struct AlphaBinding {
    unsigned pass{},scene{},ui{},sf{},uf{},hits{},misses{};
    bool locked() const { return hits>=3; }
    void observe(AlphaBinding next) {
        // Only a complete sample can vote against the lock. While retained,
        // the draw hook still requires both live views and the GPU validates every frame.
        if (!next.pass && locked() && ++misses<3) return;
        next.misses=0;
        if (next.pass) next.hits=(pass==next.pass && scene==next.scene && ui==next.ui &&
            sf==next.sf && uf==next.uf) ? std::min(3u,hits+1) : 1;
        *this=next;
    }
};
struct ProbeWindow {
    unsigned retries{},lastGood{};
    bool retry(HRESULT hr) {
        return (hr==DXGI_ERROR_WAS_STILL_DRAWING || hr==S_FALSE) && ++retries<=8;
    }
    bool expired(unsigned frame) const { return frame-lastGood>=180; }
};
class InputProbe {
    ProbeWindow window;
    bool discard{};
    unsigned deferred{},dropped{};
    AlphaBinding selected;
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    struct Sample {
        unsigned pass{},slot{},width{},height{},format{},view{},dim{},mip{},id{};
        bool measured{}, linked{};
        Ptr<ID3D11Texture2D> read;
    };
    struct Pixel { float rgb[3], alpha; };
    using Grid=std::array<Pixel,4096>;
    Ptr<ID3D11Device> device;
    Ptr<ID3D11DeviceContext1> ctx;
    Ptr<ID3DDeviceContextState> scratch;
    Ptr<ID3D11ComputeShader> shader;
    Ptr<ID3D11Texture2D> grid;
    Ptr<ID3D11UnorderedAccessView> out;
    Ptr<ID3D11Query> done;
    Sample reference;
    std::vector<Sample> samples;
    std::vector<uintptr_t> ids;
    unsigned count{},frame{},tag{},writes{},lastPass{};
    std::vector<std::pair<unsigned,unsigned>> bindings;
    bool pending{},recording{},guided{},failed{};
    void (*emit)(const char*){};
    bool setup(ID3D11Device* dev, ID3D11DeviceContext* context) {
        static const char code[]=R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID) {
    uint w,h; src.GetDimensions(w,h);
    dst[id.xy]=src.Load(int3((id.xy*2+1)*uint2(w,h)/128,0));
})";
        Ptr<ID3DBlob> blob;
        Ptr<ID3D11Device1> dev1;
        D3D_FEATURE_LEVEL level=D3D_FEATURE_LEVEL_11_0;
        D3D11_TEXTURE2D_DESC td{};
        td.Width=td.Height=64; td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
        td.Format=DXGI_FORMAT_R32G32B32A32_FLOAT; td.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
        D3D11_QUERY_DESC query{D3D11_QUERY_EVENT,0};
        device=dev;
        return SUCCEEDED(device.As(&dev1)) && SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&ctx))) &&
            SUCCEEDED(dev1->CreateDeviceContextState(0,&level,1,D3D11_SDK_VERSION,__uuidof(ID3D11Device),nullptr,&scratch)) &&
            SUCCEEDED(D3DCompile(code,sizeof(code)-1,"input_probe",nullptr,nullptr,"main","cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,nullptr)) &&
            SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,&shader)) &&
            SUCCEEDED(dev->CreateTexture2D(&td,nullptr,&grid)) &&
            SUCCEEDED(dev->CreateUnorderedAccessView(grid.Get(),nullptr,&out)) &&
            SUCCEEDED(dev->CreateQuery(&query,&done));
    }
    static bool supported(DXGI_FORMAT f) {
        switch(f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return true;
        default: return false;
        }
    }
    void take(Sample& s, ID3D11ShaderResourceView* view) {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; view->GetDesc(&vd);
        s.view=vd.Format; s.dim=vd.ViewDimension;
        Ptr<ID3D11Resource> res; view->GetResource(&res);
        const auto key=reinterpret_cast<uintptr_t>(res.Get());
        auto it=std::find(ids.begin(),ids.end(),key);
        if (it==ids.end()) { ids.push_back(key); s.id=unsigned(ids.size()); }
        else s.id=unsigned(it-ids.begin()+1);
        Ptr<ID3D11Texture2D> tex;
        if (FAILED(res.As(&tex))) return;
        D3D11_TEXTURE2D_DESC td{}; tex->GetDesc(&td);
        s.format=td.Format; s.width=td.Width; s.height=td.Height;
        if (vd.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D || !supported(vd.Format)) return;
        s.mip=vd.Texture2D.MostDetailedMip;
        if (!s.read) {
            grid->GetDesc(&td);
            td.Usage=D3D11_USAGE_STAGING; td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            if (FAILED(device->CreateTexture2D(&td,nullptr,&s.read))) return;
        }
        ctx->CSSetShader(shader.Get(),nullptr,0);
        ctx->CSSetShaderResources(0,1,&view);
        ctx->CSSetUnorderedAccessViews(0,1,out.GetAddressOf(),nullptr);
        ctx->Dispatch(8,8,1);
        ID3D11UnorderedAccessView* empty{};
        ctx->CSSetUnorderedAccessViews(0,1,&empty,nullptr);
        view=nullptr; ctx->CSSetShaderResources(0,1,&view);
        ctx->CopyResource(s.read.Get(),grid.Get());
        s.measured=true;
    }
    HRESULT read(const Sample& s,Grid& pixels) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (!s.measured) return E_FAIL;
        const HRESULT hr=ctx->Map(s.read.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&m);
        if (FAILED(hr)) return hr;
        for (unsigned y=0;y<64;++y)
            memcpy(pixels.data()+y*64,static_cast<const BYTE*>(m.pData)+y*m.RowPitch,64*sizeof(Pixel));
        ctx->Unmap(s.read.Get(),0);
        return S_OK;
    }
    struct Layer { Sample* sample; Grid data; };
    // Compare against the low-opacity background after removing global colour bias.
    static float score(const Grid& full,const Grid& scene,const Grid& ui,float& coverage,float& bg,float& fg) {
        float bias[3]{},sum=0,squares=0;
        unsigned low=0,high=0;
        coverage=bg=fg=0;
        for(unsigned j=0;j<4096;++j) {
            float a=ui[j].alpha;
            if (!(a>=0 && a<=1)) return 0;
            coverage+=a;
            if(a<=.2f) {
                ++low;
                for(int c=0;c<3;++c) bias[c]+=full[j].rgb[c]-scene[j].rgb[c];
                float y=(scene[j].rgb[0]+scene[j].rgb[1]+scene[j].rgb[2])/3; sum+=y; squares+=y*y;
            }
            high+=a>=.5f;
        }
        coverage/=4096;
        if(low<2458 || high<4 || coverage>.4f || squares/low-(sum/low)*(sum/low)<.0002f) return 0;
        for(float& v:bias) { v/=low; if(std::abs(v)>.13f) return 0; }
        for(unsigned j=0;j<4096;++j) {
            float e=0;
            for(int c=0;c<3;++c) e+=std::abs(full[j].rgb[c]-scene[j].rgb[c]-bias[c])/3;
            if(ui[j].alpha<=.2f) bg+=e;
            if(ui[j].alpha>=.5f) fg+=e;
        }
        bg/=low; fg/=high;
        return bg<.045f && fg>bg*1.4f+.012f ? fg-2*bg+.05f : 0;
    }
    HRESULT learn(const Grid& base) {
        std::vector<Layer> layers;
        for(unsigned i=0;i<count;++i) {
            auto& s=samples[i];
            if(s.pass!=writes || s.mip || !s.measured || s.width!=reference.width || s.height!=reference.height) continue;
            if(std::any_of(layers.begin(),layers.end(),[&](const Layer& l){return l.sample->id==s.id;})) continue;
            if(layers.size()==12) { selected={}; return S_OK; } // bound quadratic work, never truncate by slot
            layers.emplace_back();
            layers.back().sample=&s;
            const HRESULT hr=read(s,layers.back().data);
            if(FAILED(hr)) return hr; // Never score an incomplete set of candidates.
        }
        AlphaBinding best{};
        float top=0,runner=0,coverage=0,bg=0,fg=0;
        for(auto& a:layers) for(auto& b:layers) if(&a!=&b) {
            float cov,lo,hi;
            float v=score(base,a.data,b.data,cov,lo,hi);
            if(v>top || (!top && cov>coverage && cov<.99f)) { coverage=cov; bg=lo; fg=hi; }
            if(v>top) {
                runner=top; top=v;
                best={writes,a.sample->slot,b.sample->slot,a.sample->view,b.sample->view};
            } else runner=std::max(runner,v);
        }
        bool was=selected.locked();
        selected.observe(top>runner+.008f ? best : AlphaBinding{});
        if(selected.hits && !selected.misses) window.lastGood=frame;
        if(selected.misses || was!=selected.locked() || tag%180==2 || (selected.hits && !selected.locked())) {
            char line[256];
            std::snprintf(line,sizeof(line),"HUD alpha frame=%u guides=%d pass=%u layers=%u scene=%u ui=%u hits=%u coverage=%.4f bg=%.4f fg=%.4f score=%.4f next=%.4f misses=%u deferred=%u dropped=%u",
                tag,int(guided),writes,unsigned(layers.size()),best.scene,best.ui,selected.hits,coverage,bg,fg,top,runner,selected.misses,deferred,dropped);
            emit(line);
        }
        return S_OK;
    }
    HRESULT report() {
        Grid base{},other{};
        HRESULT hr=read(reference,base);
        if (FAILED(hr)) return hr;
        hr=learn(base);
        if(FAILED(hr) || (tag%180!=2 && tag>2)) return hr;
        char msg[320];
        std::snprintf(msg,sizeof(msg),"HUD probe frame=%u guides=%d writes=%u lastPass=%u bound=%u ref=%ux%u fmt=%u",
            tag,int(guided),writes,lastPass,count,reference.width,reference.height,reference.format);
        emit(msg);
        for (const auto& [pass,total] : bindings) {
            std::snprintf(msg,sizeof(msg),"HUD pass frame=%u pass=%u slots=%u finalWrite=%d",tag,pass,total,int(pass==writes));
            emit(msg);
        }
        for (unsigned i=0;i<count;++i) {
            auto& s=samples[i];
            std::snprintf(msg,sizeof(msg),"HUD input frame=%u pass=%u t=%u id=%u size=%ux%u fmt=%u view=%u dim=%u mip=%u linked=%d",
                tag,s.pass,s.slot,s.id,s.width,s.height,s.format,s.view,s.dim,s.mip,int(s.linked));
            emit(msg);
            if (FAILED(read(s,other))) { emit("HUD input skipped: unsupported view or unavailable readback"); continue; }
            unsigned same[4]{},diff[4]{};
            double error[4]{},bias[3]{},alpha=0;
            for (unsigned j=0;j<4096;++j) {
                float peak[4]{};
                for(int c=0;c<3;++c) {
                    const float a=base[j].rgb[c], b=other[j].rgb[c];
                    if (!std::isfinite(a) || !std::isfinite(b)) {
                        for (auto& v:peak) v=1;
                        continue;
                    }
                    const float x=std::clamp(b,0.f,1.f);
                    const float values[]={b,std::max(0.f,1.055f*std::pow(x,1.f/2.4f)-.055f),
                        x<=.04045f ? x/12.92f : std::pow((x+.055f)/1.055f,2.4f),
                        other[j].rgb[2-c]};
                    bias[c]+=b-a;
                    for (int k=0;k<4;++k) {
                        const float delta=std::abs(values[k]-a);
                        peak[k]=std::max(peak[k],delta);
                        error[k]+=delta;
                    }
                }
                alpha+=other[j].alpha;
                for(int k=0;k<4;++k) { same[k]+=peak[k]<.018f; diff[k]+=peak[k]>.08f; }
            }
            std::snprintf(msg,sizeof(msg),"HUD rgb frame=%u pass=%u t=%u bias=%.4f,%.4f,%.4f alpha=%.3f",
                tag,s.pass,s.slot,bias[0]/4096,bias[1]/4096,bias[2]/4096,alpha/4096);
            emit(msg);
            std::snprintf(msg,sizeof(msg),"HUD delta frame=%u pass=%u t=%u raw=%u/%u/%.4f enc=%u/%u/%.4f dec=%u/%u/%.4f bgr=%u/%u/%.4f",
                tag,s.pass,s.slot,same[0],diff[0],error[0]/12288,same[1],diff[1],error[1]/12288,
                same[2],diff[2],error[2]/12288,same[3],diff[3],error[3]/12288);
            emit(msg);
        }
        return S_OK;
    }
public:
    AlphaBinding binding() const { return selected; }
    bool active() const { return recording; }
    void draw(unsigned pass, ID3D11ShaderResourceView** views, unsigned n, ID3D11Resource* origin) {
        if (!recording) return;
        lastPass=pass;
        const unsigned start=count;
        Own own;
        D11NoPredication guard(ctx.Get());
        Ptr<ID3DDeviceContextState> prev;
        ctx->SwapDeviceContextState(scratch.Get(),&prev);
        for (unsigned i=0;i<n;++i) if (views[i]) {
            if (count==samples.size()) samples.emplace_back();
            auto& s=samples[count++];
            auto reuse=std::move(s.read); s={}; s.read=std::move(reuse);
            s.pass=pass; s.slot=i;
            Ptr<ID3D11Resource> res; views[i]->GetResource(&res);
            s.linked=res.Get()==origin;
            take(s,views[i]);
        }
        ctx->SwapDeviceContextState(prev.Get(),nullptr);
        bindings.emplace_back(pass,count-start);
    }
    void finish(ID3D11Device* dev, ID3D11DeviceContext* context, ID3D11Texture2D* back,
                unsigned passes, bool guides, void (*logger)(const char*)) {
        if (!logger || failed) return;
        emit=logger;
        ++frame;
        if (guides!=guided) {
            selected={};
            if (pending) discard=true;
        }
        if (selected.hits && window.expired(frame)) {
            selected={};
            emit("HUD alpha stale binding expired");
        }
        if (pending) {
            HRESULT hr=ctx->GetData(done.Get(),nullptr,0,D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr==S_OK && !discard) hr=report();
            if (hr!=S_OK) {
                if (window.retry(hr)) {
                    if(window.retries==1) ++deferred;
                    return; // Keep the same staging textures, never block Present.
                }
                ++dropped;
                char msg[160];
                std::snprintf(msg,sizeof(msg),"HUD probe dropped frame=%u hr=%08x locked=%d dropped=%u",
                    tag,unsigned(hr),int(selected.locked()),dropped);
                emit(msg);
            }
            pending=discard=false;
        }
        if (recording) {
            recording=false;
            tag=frame; guided=guides; writes=passes;
            Own own;
            D11NoPredication guard(ctx.Get());
            D3D11_TEXTURE2D_DESC td{}; back->GetDesc(&td);
            td.Format=dx11::copyFormat(td.Format);
            td.BindFlags=D3D11_BIND_SHADER_RESOURCE; td.MiscFlags=td.CPUAccessFlags=0;
            td.Usage=D3D11_USAGE_DEFAULT;
            Ptr<ID3D11Texture2D> copy;
            Ptr<ID3D11ShaderResourceView> view;
            if (FAILED(dev->CreateTexture2D(&td,nullptr,&copy)) ||
                FAILED(dev->CreateShaderResourceView(copy.Get(),nullptr,&view))) {
                emit("HUD probe reference copy failed"); return;
            }
            Ptr<ID3DDeviceContextState> prev;
            ctx->SwapDeviceContextState(scratch.Get(),&prev);
            ctx->CopyResource(copy.Get(),back);
            reference.measured=false;
            take(reference,view.Get());
            ctx->SwapDeviceContextState(prev.Get(),nullptr);
            ctx->End(done.Get()); window.retries=0; pending=true;
        }
        if (!pending && (selected.misses || frame%(selected.locked()?45:12)==1 || guides!=guided)) {
            if (!device && !setup(dev,context)) { failed=true; emit("HUD probe setup failed"); return; }
            count=lastPass=0; ids.clear(); bindings.clear(); recording=true;
        }
    }
};
}
