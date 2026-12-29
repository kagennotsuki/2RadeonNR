// Offline D3D12 GPU/WARP verification for TwoRadeonHudFix::Engine (ported from upstream hudfix.comp).
// Verifies:
//   1. SDR RGB diff mask (HudMode=2): scene -> Enhanced, HUD -> Back
//   2. UI.a alpha blend (HudMode=1): Back + (1 - a) * (Enhanced - Hudless)
//   3. UI.r alpha blend (HudMode=0)
//   4. scRGB FP16 HDR relative tolerance (>1.0 values)
//   5. HudLimit pause-menu fallback (s_hud > HudLimit && s_coarse > HudLimit -> Back whole)
//   6. Film-grain tolerance (Residual=1, s_hud > HudLimit && s_coarse <= HudLimit -> residual on grain, Back on coarse HUD)
//   7. Chain capture pick (HudMode=5) + ShowMask=1 visualization
//   8. [Regression] Same-command-list dual RGBA8->BGRA8 conversion with isolated SRV slots + ShowMask=1

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cmath>
#include <DirectXPackedVector.h>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "../src/nr_hudfix_d3d12.h"
#include "../src/nr_re9_pair.h"
#include "../src/nr_d3d12_hudcap.h"
static void NoLog(const char*, ...) {}

using Microsoft::WRL::ComPtr;

struct Rgba32f { float r, g, b, a; };

static bool Near(float a, float b, float eps = 0.01f) { return std::fabs(a - b) <= eps; }
static bool Near4(const Rgba32f& x, float r, float g, float b, float a, float eps = 0.015f) {
    return Near(x.r, r, eps) && Near(x.g, g, eps) && Near(x.b, b, eps) && Near(x.a, a, eps);
}

struct GpuCtx {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fe;
    HANDLE ev = nullptr;
    UINT64 fv = 0;

    bool Init(const wchar_t* adapter=nullptr) {
        ComPtr<IDXGIFactory4> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
        ComPtr<IDXGIAdapter> warp;
        if(adapter) {
            for(UINT i=0;;++i) {
                ComPtr<IDXGIAdapter1> hw;
                if(FAILED(fac->EnumAdapters1(i,&hw))) return false;
                DXGI_ADAPTER_DESC1 desc{};
                if(FAILED(hw->GetDesc1(&desc)) || !wcsstr(desc.Description,adapter))continue;
                if(FAILED(D3D12CreateDevice(hw.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev))))return false;
                std::printf("Physical adapter: %ls\n",desc.Description);
                break;
            }
        }
        HRESULT hr = adapter ? S_FALSE : fac->EnumWarpAdapter(IID_PPV_ARGS(&warp));
        if (SUCCEEDED(hr) && warp) {
            hr = D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
        }
        if (FAILED(hr) || !dev) {
            hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
        }
        if (FAILED(hr) || !dev) return false;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)))) return false;
        cl->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)))) return false;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return ev != nullptr;
    }

    ~GpuCtx() { if (ev) CloseHandle(ev); }

    bool RunAndWait() {
        if (FAILED(cl->Close())) return false;
        ID3D12CommandList* lists[] = { cl.Get() };
        q->ExecuteCommandLists(1, lists);
        const UINT64 target = ++fv;
        if (FAILED(q->Signal(fe.Get(), target))) return false;
        if (fe->GetCompletedValue() < target) {
            fe->SetEventOnCompletion(target, ev);
            WaitForSingleObject(ev, 10000);
        }
        const auto done=fe->GetCompletedValue();
        return done!=UINT64_MAX && done>=target;
    }

    ComPtr<ID3D12Resource> MakeTex(uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool uav) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = fmt; td.SampleDesc.Count = 1;
        td.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    // Exercise the same placed-buffer layout as BformEnsureHudlessXfer.
    // Wait on the CPU in the test only; production uses its per-slot queue fences.
    bool CrossCheck(GpuCtx& other,ID3D12Resource* packed,UINT w,UINT h,UINT pitch) {
        const UINT64 bytes=UINT64(pitch)*h;
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes=(bytes+65535)&~65535ull;
        hd.Alignment=65536;hd.Properties.Type=D3D12_HEAP_TYPE_DEFAULT;
        hd.Properties.CreationNodeMask=hd.Properties.VisibleNodeMask=1;
        hd.Flags=D3D12_HEAP_FLAG_SHARED|D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
        ComPtr<ID3D12Heap> ha,hb;
        if(FAILED(dev->CreateHeap(&hd,IID_PPV_ARGS(&ha))))return false;
        HANDLE handle=nullptr;
        if(FAILED(dev->CreateSharedHandle(ha.Get(),nullptr,GENERIC_ALL,nullptr,&handle)))return false;
        auto hr=other.dev->OpenSharedHandle(handle,IID_PPV_ARGS(&hb)); CloseHandle(handle);
        if(FAILED(hr))return false;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;bd.Width=hd.SizeInBytes;bd.Height=1;
        bd.MipLevels=bd.DepthOrArraySize=bd.SampleDesc.Count=1;bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags=D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        ComPtr<ID3D12Resource> a,b,readback;
        if(FAILED(dev->CreatePlacedResource(ha.Get(),0,&bd,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&a))) ||
           FAILED(other.dev->CreatePlacedResource(hb.Get(),0,&bd,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&b))))return false;
        auto fmt=packed->GetDesc().Format;
        auto copy=other.MakeTex(w,h,fmt,true);
        D3D12_HEAP_PROPERTIES props{};props.Type=D3D12_HEAP_TYPE_READBACK;
        bd.Flags=D3D12_RESOURCE_FLAG_NONE;
        if(!copy || FAILED(other.dev->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&bd,
           D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback))))return false;
        D3D12_TEXTURE_COPY_LOCATION tex{},buf{};
        tex.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;tex.pResource=packed;
        buf.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;buf.pResource=a.Get();
        buf.PlacedFootprint.Footprint={fmt,w,h,1,pitch};
        if(FAILED(alloc->Reset())||FAILED(cl->Reset(alloc.Get(),nullptr)))return false;
        // RunCase leaves packed in COPY_SOURCE. Buffers promote from COMMON.
        cl->CopyTextureRegion(&buf,0,0,0,&tex,nullptr);
        if(!RunAndWait() || FAILED(other.alloc->Reset()) ||
           FAILED(other.cl->Reset(other.alloc.Get(),nullptr)))return false;
        buf.pResource=b.Get();tex.pResource=copy.Get();
        other.cl->CopyTextureRegion(&tex,0,0,0,&buf,nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition={copy.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE};
        other.cl->ResourceBarrier(1,&barrier);
        buf.pResource=readback.Get();
        other.cl->CopyTextureRegion(&buf,0,0,0,&tex,nullptr);
        if(!other.RunAndWait())return false;
        void* mapped=nullptr;
        if(FAILED(readback->Map(0,nullptr,&mapped)))return false;
        bool good=true;
        for(UINT y=0;y<h && good;++y) for(UINT x=0;x<w;++x) {
            const UINT c=reinterpret_cast<UINT*>(static_cast<BYTE*>(mapped)+y*pitch)[x];
            for(UINT shift:{0u,10u,20u}) if(!Near(((c>>shift)&1023)/1023.f,.50808f,.002f))good=false;
        }
        readback->Unmap(0,nullptr);
        return good && SUCCEEDED(dev->GetDeviceRemovedReason()) && SUCCEEDED(other.dev->GetDeviceRemovedReason());
    }
    GpuCtx* peer=nullptr;
    bool RunCase(TwoRadeonHudFix::Engine& eng,
                 uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                 const std::vector<Rgba32f>& backPx,
                 const std::vector<Rgba32f>& hudlessPx,
                 const std::vector<Rgba32f>& enhPx,
                 const std::vector<Rgba32f>& uiPx,
                 const TwoRadeonHudFix::Params& params,
                 std::vector<Rgba32f>& outPx, bool tenBitInput = false) {
        if (tenBitInput && fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return false;
        const uint32_t bpp = 16; // R32G32B32A32_FLOAT for exact test precision (also tests FP16/RGBA8 via fmt)
        (void)bpp;
        const uint32_t pxBytes = (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16u : 4u;
        const bool pq = fmt==DXGI_FORMAT_R10G10B10A2_UNORM;
        const bool mixed = pq && params.hudMode==7;
        const uint32_t pitch = (w * (mixed?8: pxBytes) + 255u) & ~255u;
        const uint64_t bufSize = uint64_t(pitch) * h;

        auto makeBuf = [&](D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st) {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = ht;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = bufSize; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> r;
            dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
            return r;
        };

        auto fillBuf = [&](ID3D12Resource* buf, const std::vector<Rgba32f>& src) {
            uint8_t* p = nullptr;
            buf->Map(0, nullptr, reinterpret_cast<void**>(&p));
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const Rgba32f& v = src[y * w + x];
                    if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                        std::memcpy(p + y * pitch + x * 16, &v, 16);
                    } else if(pq) {
                        auto q=[](float f){return uint32_t(std::lround(std::clamp(f,0.f,1.f)*1023.f));};
                        uint32_t bits=q(v.r)|(q(v.g)<<10)|(q(v.b)<<20)|(3u<<30);
                        std::memcpy(p+y*pitch+x*4,&bits,4);
                    } else {
                        uint8_t* dst = p + y * pitch + x * 4;
                        auto q8 = [](float f) -> uint8_t {
                            int iv = int(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f));
                            return uint8_t(std::clamp(iv, 0, 255));
                        };
                        dst[0] = q8(v.r); dst[1] = q8(v.g); dst[2] = q8(v.b); dst[3] = q8(v.a);
                    }
                }
            }
            buf->Unmap(0, nullptr);
        };

        auto tBack = MakeTex(w, h, fmt, false);
        auto tHud  = MakeTex(w, h, mixed ? DXGI_FORMAT_R16G16B16A16_FLOAT : tenBitInput ? DXGI_FORMAT_R10G10B10A2_UNORM : fmt, false);
        auto tEnh  = MakeTex(w, h, fmt, false);
        auto tUi   = uiPx.empty() ? ComPtr<ID3D12Resource>{} : MakeTex(w, h, fmt, false);
        auto tOut  = MakeTex(w, h, fmt, true);

        auto uBack = makeBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto uHud  = makeBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto uEnh  = makeBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto uUi   = uiPx.empty() ? ComPtr<ID3D12Resource>{} : makeBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto rbOut = makeBuf(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        fillBuf(uBack.Get(), backPx);
        if(mixed) {
            uint8_t* data=nullptr;
            if(FAILED(uHud->Map(0,nullptr,reinterpret_cast<void**>(&data))))return false;
            for(unsigned y=0;y<h;++y) for(unsigned x=0;x<w;++x) {
                const auto& c=hudlessPx[y*w+x];
                DirectX::PackedVector::XMHALF4 val(c.r,c.g,c.b,c.a);
                std::memcpy(data+y*pitch+x*8,&val,8);
            }
            uHud->Unmap(0,nullptr);
        } else if (tenBitInput) {
            uint8_t* buf = nullptr;
            if (FAILED(uHud->Map(0, nullptr, reinterpret_cast<void**>(&buf)))) return false;
            auto q = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 1023.f)); };
            for (unsigned y=0; y<h; ++y) for (unsigned x=0; x<w; ++x) {
                const auto& c = hudlessPx[y*w+x];
                uint32_t v = q(c.r) | (q(c.g)<<10) | (q(c.b)<<20) | (3u<<30);
                std::memcpy(buf + y*pitch + x*4, &v, sizeof(v));
            }
            uHud->Unmap(0, nullptr);
        } else fillBuf(uHud.Get(), hudlessPx);
        fillBuf(uEnh.Get(), enhPx);
        if (uUi) fillBuf(uUi.Get(), uiPx);

        alloc->Reset();
        cl->Reset(alloc.Get(), nullptr);

        auto uploadTex = [&](ID3D12Resource* dst, ID3D12Resource* src) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION d{ dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
            D3D12_TEXTURE_COPY_LOCATION s{};
            s.pResource = src;
            s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            s.PlacedFootprint.Footprint = { dst->GetDesc().Format, w, h, 1, pitch };
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            b.Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
            cl->ResourceBarrier(1, &b);
        };

        uploadTex(tBack.Get(), uBack.Get());
        uploadTex(tHud.Get(), uHud.Get());
        uploadTex(tEnh.Get(), uEnh.Get());
        if (tUi) uploadTex(tUi.Get(), uUi.Get());

        if (!eng.Apply(dev.Get(), cl.Get(), tBack.Get(), tHud.Get(), tEnh.Get(), tUi.Get(), tOut.Get(), fmt, w, h, params, 0))
            return false;

        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { tOut.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
        cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = rbOut.Get();
        d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        d.PlacedFootprint.Footprint = { fmt, w, h, 1, pitch };
        D3D12_TEXTURE_COPY_LOCATION s{ tOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);

        if (!RunAndWait()) return false;

        outPx.resize(size_t(w) * h);
        uint8_t* p = nullptr;
        rbOut->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                Rgba32f v{};
                if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                    std::memcpy(&v, p + y * pitch + x * 16, 16);
                } else if(pq) {
                    uint32_t c;
                    std::memcpy(&c,p+y*pitch+x*4,4);
                    v={float(c&1023)/1023,float((c>>10)&1023)/1023,float((c>>20)&1023)/1023,1.f};
                } else {
                    const uint8_t* sp = p + y * pitch + x * 4;
                    v = { sp[0] / 255.0f, sp[1] / 255.0f, sp[2] / 255.0f, sp[3] / 255.0f };
                }
                outPx[y * w + x] = v;
            }
        }
        rbOut->Unmap(0, nullptr);
        if(peer && mixed) return CrossCheck(*peer,tOut.Get(),w,h,(w*4+255u)&~255u);
        return true;
    }
};

// Optional replay: final.dds candidateA.dds candidateB.dds. No game or file-name assumptions.
struct FrameDDS {
    unsigned w=0,h=0,pitch=0;
    DXGI_FORMAT format{};
    std::vector<unsigned char> pixels;
    bool load(const wchar_t* path) {
        FILE* f=nullptr;
        if (_wfopen_s(&f,path,L"rb")) return false;
        uint32_t a[37]{};
        bool ok=fread(a,sizeof a,1,f)==1 && a[0]==0x20534444 && a[21]==0x30315844 && a[35]==1;
        w=a[4];h=a[3];pitch=a[5];format=DXGI_FORMAT(a[32]);
        if(ok && w && h && w<=8192 && h<=8192 &&
           TwoRadeonD3D12HudCap::Detail::SceneColor(format) &&
           pitch==w*(format==DXGI_FORMAT_R16G16B16A16_FLOAT?8:4)){
            pixels.resize(size_t(pitch)*h);
            ok=fread(pixels.data(),pixels.size(),1,f)==1;
        } else ok=false;
        fclose(f); return ok;
    }
};

bool Replay(GpuCtx& gpu,TwoRadeonHudFix::Engine& eng,wchar_t** argv,bool reject) {
    FrameDDS d[3];
    for(unsigned i=0;i<3;++i)
        if(!d[i].load(argv[i+1]) || d[i].w!=d[0].w || d[i].h!=d[0].h) return false;
    const unsigned w=d[0].w,h=d[0].h;
    auto buffer=[&](size_t bytes,bool rb) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type=rb?D3D12_HEAP_TYPE_READBACK:D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC r{};r.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;r.Width=bytes;
        r.Height=r.MipLevels=r.DepthOrArraySize=r.SampleDesc.Count=1;r.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> result;
        gpu.dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&r,rb?D3D12_RESOURCE_STATE_COPY_DEST:
            D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&result));
        return result;
    };
    auto cl=gpu.cl.Get();
    auto barrier=[&](ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b){
        D3D12_RESOURCE_BARRIER t{};t.Transition={r,0,a,b};cl->ResourceBarrier(1,&t);
    };
    gpu.alloc->Reset();cl->Reset(gpu.alloc.Get(),nullptr);
    ComPtr<ID3D12Resource> tex[3],up[3];
    for(unsigned i=0;i<3;++i){
        const unsigned pitch=(d[i].pitch+255)&~255u;
        tex[i]=gpu.MakeTex(w,h,d[i].format,false);up[i]=buffer(size_t(pitch)*h,false);
        void* dst=nullptr;
        if(!tex[i]||!up[i]||FAILED(up[i]->Map(0,nullptr,&dst)))return false;
        for(unsigned y=0;y<h;++y)std::memcpy((char*)dst+y*pitch,d[i].pixels.data()+y*d[i].pitch,d[i].pitch);
        up[i]->Unmap(0,nullptr);
        D3D12_TEXTURE_COPY_LOCATION from{},to{};
        from.pResource=up[i].Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Footprint={d[i].format,w,h,1,pitch};to.pResource=tex[i].Get();
        barrier(to.pResource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        barrier(to.pResource,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    }
    auto out=gpu.MakeTex(w,h,d[0].format,true);
    const unsigned pitch=(d[0].pitch+255)&~255u;
    auto rb=buffer(512+size_t(pitch)*h,true);
    if(!out||!rb)return false;
    unsigned direction=0;
    const unsigned hudLimit=std::max(1u,unsigned(double(w)*h*0.125));
    const unsigned learnTotal=((w+3u)/4u)*((h+3u)/4u);
    for(unsigned pass=0;pass<2;++pass){
        if(pass){gpu.alloc->Reset();cl->Reset(gpu.alloc.Get(),nullptr);}
        TwoRadeonHudFix::Params p{}; p.hudMode=6;p.pairDirection=direction;p.limitPct=12.5f;p.hudLimit=hudLimit;
        if(!eng.Apply(gpu.dev.Get(),cl,tex[0].Get(),tex[1].Get(),tex[2].Get(),nullptr,out.Get(),
                      d[0].format,w,h,p,0))return false;
        auto read=[&](ID3D12Resource* src,D3D12_RESOURCE_STATES state,bool stats){
            D3D12_TEXTURE_COPY_LOCATION from{},to{};
            from.pResource=src;to.pResource=rb.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Offset=stats?0:512;
            to.PlacedFootprint.Footprint={stats?DXGI_FORMAT_R32_UINT:d[0].format,stats?8u:w,stats?1u:h,1,stats?256u:pitch};
            D3D12_BOX box{0,0,0,8,1,1};
            barrier(src,state,D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->CopyTextureRegion(&to,0,0,0,&from,stats?&box:nullptr);
            barrier(src,D3D12_RESOURCE_STATE_COPY_SOURCE,state);
        };
        read(eng.StatsTexture(0),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,true);
        read(out.Get(),D3D12_RESOURCE_STATE_COMMON,false);
        if(!gpu.RunAndWait())return false;
        void* ptr=nullptr;if(FAILED(rb->Map(0,nullptr,&ptr)))return false;
        const auto* v=(uint32_t*)ptr;
        const bool useCoarse=(v[0]>hudLimit) && (uint64_t(v[4])*4ull>=uint64_t(learnTotal)*3ull);
        const unsigned effN=useCoarse?v[5]:v[0], effA=useCoarse?v[6]:v[1], effB=useCoarse?v[7]:v[2];
        const unsigned agreePct=learnTotal?unsigned(100ull*v[4]/learnTotal):0u;
        unsigned changed=0,outside=0;
        const auto size=d[0].pitch/w,srcSize=d[1].pitch/w;
        for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x){
            const unsigned i=y*w+x;
            if(std::memcmp(d[0].pixels.data()+i*size,(char*)ptr+512+y*pitch+x*size,size)){
                ++changed;
                if(d[1].format==d[2].format && !std::memcmp(d[1].pixels.data()+i*srcSize,d[2].pixels.data()+i*srcSize,srcSize))++outside;
            }
        }
        std::printf("Replay pass=%u mode=%s agree=%u%% diff=%u votes=%u/%u sceneMismatch=%u changed=%u outside=%u\n",
            pass,useCoarse?"coarse":"exact",agreePct,effN,effA,effB,v[3],changed,outside);
        direction=effA>effB?1:2;
        rb->Unmap(0,nullptr);
        if(outside || ((!pass || reject) ? changed!=0 : changed==0))return false;
    }
    return true;
}

int wmain(int argc,wchar_t** argv) {
    GpuCtx gpu;
    const bool physical=(argc==3 || argc==4) && std::wstring(argv[1])==L"--adapter";
    if (!gpu.Init(physical?argv[2]:nullptr)) {
        std::printf("FAIL: D3D12 device init failed\n");
        return 1;
    }
    TwoRadeonHudFix::Engine eng;
    int passed = 0, failed = 0;
    auto check = [&](const char* name, bool ok) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        if (ok) ++passed; else ++failed;
    };

    const uint32_t W = 16, H = 16;
    const size_t N = W * H;

    // 1. SDR RGB diff mask (HudMode=2): first 16 px are HUD, rest are 3D scene
    {
        std::vector<Rgba32f> back(N, {0.2f, 0.3f, 0.4f, 1.0f});
        std::vector<Rgba32f> hudless(N, {0.2f, 0.3f, 0.4f, 1.0f});
        std::vector<Rgba32f> enh(N, {0.5f, 0.6f, 0.7f, 1.0f});
        for (size_t i = 0; i < 16; ++i) back[i] = {1.0f, 1.0f, 0.0f, 1.0f}; // yellow HUD text
        TwoRadeonHudFix::Params p{}; p.hudMode = 2; p.epsilon = 0.01f; p.limitPct = 25.0f;
        std::vector<Rgba32f> out;
        bool ok = gpu.RunCase(eng, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, back, hudless, enh, {}, p, out) &&
                  Near4(out[0], 1.0f, 1.0f, 0.0f, 1.0f) &&
                  Near4(out[100], 0.5f, 0.6f, 0.7f, 1.0f);
        check("1. SDR RGB diff mask (HudMode=2)", ok);
    }

    // 2. Independent UI.a semi-transparent blend (HudMode=1)
    {
        std::vector<Rgba32f> back(N, {0.4f, 0.4f, 0.4f, 1.0f});
        std::vector<Rgba32f> hudless(N, {0.2f, 0.2f, 0.2f, 1.0f});
        std::vector<Rgba32f> enh(N, {0.6f, 0.6f, 0.6f, 1.0f}); // delta = +0.4
        std::vector<Rgba32f> ui(N, {0.0f, 0.0f, 0.0f, 0.5f});  // alpha = 0.5 -> Final = 0.4 + 0.5*0.4 = 0.6
        ui[0].a = 1.0f; // opaque UI -> Final = Back = 0.4
        TwoRadeonHudFix::Params p{}; p.hudMode = 1;
        std::vector<Rgba32f> out;
        bool ok = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, ui, p, out) &&
                  Near4(out[0], 0.4f, 0.4f, 0.4f, 1.0f) &&
                  Near4(out[10], 0.6f, 0.6f, 0.6f, 1.0f);
        check("2. UI.a semi-transparent residual blend (HudMode=1)", ok);
    }

    // 3. Independent UI.r blend (HudMode=0)
    {
        std::vector<Rgba32f> back(N, {0.3f, 0.3f, 0.3f, 1.0f});
        std::vector<Rgba32f> hudless(N, {0.1f, 0.1f, 0.1f, 1.0f});
        std::vector<Rgba32f> enh(N, {0.5f, 0.5f, 0.5f, 1.0f}); // delta = +0.4
        std::vector<Rgba32f> ui(N, {0.25f, 0.0f, 0.0f, 0.0f}); // alpha = 0.25 -> Final = 0.3 + 0.75*0.4 = 0.6
        TwoRadeonHudFix::Params p{}; p.hudMode = 0;
        std::vector<Rgba32f> out;
        bool ok = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, ui, p, out) &&
                  Near4(out[5], 0.6f, 0.6f, 0.6f, 1.0f);
        check("3. UI.r residual blend (HudMode=0)", ok);
    }

    // 4. scRGB HDR relative tolerance (>1.0 values)
    {
        std::vector<Rgba32f> back(N, {10.0f, 10.0f, 10.0f, 1.0f});
        std::vector<Rgba32f> hudless(N, {10.05f, 10.0f, 10.0f, 1.0f}); // diff=0.05 <= 0.01*10.05 -> scene!
        std::vector<Rgba32f> enh(N, {12.0f, 12.0f, 12.0f, 1.0f});
        back[0] = {12.0f, 10.0f, 10.0f, 1.0f}; // diff=1.95 > 0.01*10.05 -> HUD!
        TwoRadeonHudFix::Params p{}; p.hudMode = 2; p.epsilon = 0.01f; p.limitPct = 25.0f;
        std::vector<Rgba32f> out;
        bool ok = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, {}, p, out) &&
                  Near4(out[0], 12.0f, 10.0f, 10.0f, 1.0f) &&
                  Near4(out[10], 12.0f, 12.0f, 12.0f, 1.0f);
        check("4. scRGB HDR relative tolerance (>1.0)", ok);
    }

    // 5. Fullscreen pause menu HudLimit fallback (s_hud > HudLimit && s_coarse > HudLimit -> Back whole)
    {
        std::vector<Rgba32f> back(N, {0.9f, 0.9f, 0.9f, 1.0f});
        std::vector<Rgba32f> hudless(N, {0.1f, 0.1f, 0.1f, 1.0f}); // 100% coarse diff
        std::vector<Rgba32f> enh(N, {0.3f, 0.3f, 0.3f, 1.0f});
        TwoRadeonHudFix::Params p{}; p.hudMode = 2; p.epsilon = 0.01f; p.limitPct = 25.0f; p.residual = 1;
        std::vector<Rgba32f> out;
        bool ok = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, {}, p, out) &&
                  Near4(out[0], 0.9f, 0.9f, 0.9f, 1.0f) &&
                  Near4(out[200], 0.9f, 0.9f, 0.9f, 1.0f);
        check("5. Pause menu HudLimit fallback (Back whole)", ok);
    }

    // 6. Film grain tolerance (Residual=1, s_hud > HudLimit, s_coarse <= HudLimit)
    {
        std::vector<Rgba32f> back(N, {0.22f, 0.22f, 0.22f, 1.0f});    // +0.02 grain (>0.01 eps, <1/16 coarse)
        std::vector<Rgba32f> hudless(N, {0.20f, 0.20f, 0.20f, 1.0f});
        std::vector<Rgba32f> enh(N, {0.50f, 0.50f, 0.50f, 1.0f});     // delta = +0.30 -> grain px gets 0.22+0.30 = 0.52
        back[0] = {0.90f, 0.90f, 0.90f, 1.0f};                        // coarse HUD px (>1/16) -> keeps Back 0.90
        TwoRadeonHudFix::Params p{}; p.hudMode = 2; p.epsilon = 0.01f; p.limitPct = 25.0f; p.residual = 1;
        std::vector<Rgba32f> out;
        bool ok = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, {}, p, out) &&
                  Near4(out[0], 0.90f, 0.90f, 0.90f, 1.0f) &&
                  Near4(out[10], 0.52f, 0.52f, 0.52f, 1.0f);
        check("6. Film-grain tolerance (Residual=1, kGrainTolerance=1/16)", ok);
    }

    // 7. Chain capture pick (HudMode=5) + ShowMask visualization
    {
        std::vector<Rgba32f> back(N, {0.2f, 0.2f, 0.2f, 1.0f});
        std::vector<Rgba32f> hudless(N, {0.2f, 0.2f, 0.2f, 1.0f});
        std::vector<Rgba32f> enh(N, {0.8f, 0.8f, 0.8f, 1.0f});
        back[0] = {1.0f, 0.0f, 0.0f, 1.0f}; // only 1 px diff <= HudLimit -> pick Hudless
        TwoRadeonHudFix::Params p5{}; p5.hudMode = 5; p5.epsilon = 0.01f; p5.limitPct = 25.0f;
        std::vector<Rgba32f> out5;
        bool ok5 = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, {}, p5, out5) &&
                   Near4(out5[0], 0.2f, 0.2f, 0.2f, 1.0f);

        TwoRadeonHudFix::Params pm{}; pm.hudMode = 2; pm.epsilon = 0.01f; pm.limitPct = 25.0f; pm.showMask = 1;
        std::vector<Rgba32f> outm;
        bool okm = gpu.RunCase(eng, W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, back, hudless, enh, {}, pm, outm) &&
                   Near4(outm[0], 1.0f, 1.0f, 1.0f, 1.0f) &&
                   Near4(outm[10], 0.0f, 0.0f, 0.0f, 1.0f);
        check("7. Chain capture pick (HudMode=5) & ShowMask=1", ok5 && okm);
    }

    // 8. [Regression] Same-command-list dual format conversion (fmt=28 -> fmt=87) using isolated SRV slots
    //    Reproduces 2077 C4KickLocked bug where reusing the same SRV slot for Back & Hudless made both
    //    dispatches read Hudless -> ShowMask all-black. Verifies distinct slots keep Back != Hudless -> ShowMask lights white!
    {
        const uint32_t pitch = (W * 4u + 255u) & ~255u;
        const uint64_t bufSize = uint64_t(pitch) * H;
        auto makeBuf = [&](D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st) {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = ht;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = bufSize; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> r;
            gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
            return r;
        };
        // Compile minimal RGBA8 -> BGRA8 pass (identical to g_psoFmt8)
        static const char kFmtHlsl[] = R"(
            Texture2D<float4>   gS : register(t0);
            RWTexture2D<float4> gD : register(u0);
            [numthreads(8,8,1)]
            void main(uint3 id : SV_DispatchThreadID) {
                uint w, h; gD.GetDimensions(w, h);
                if (id.x >= w || id.y >= h) return;
                gD[id.xy] = gS.Load(int3(id.xy, 0));
            }
        )";
        D3D12_DESCRIPTOR_RANGE rSrv{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_DESCRIPTOR_RANGE rUav{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rp[2]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[0].DescriptorTable = { 1, &rSrv };
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable = { 1, &rUav };
        D3D12_ROOT_SIGNATURE_DESC rsd{ 2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> sigBlob, errBlob, csBlob;
        ComPtr<ID3D12RootSignature> rs;
        ComPtr<ID3D12PipelineState> pso;
        bool prepOk = SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) &&
                      SUCCEEDED(gpu.dev->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&rs))) &&
                      SUCCEEDED(D3DCompile(kFmtHlsl, sizeof(kFmtHlsl) - 1, "fmt8.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob));
        if (prepOk) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs.Get();
            pd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
            prepOk = SUCCEEDED(gpu.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        ComPtr<ID3D12DescriptorHeap> heap;
        prepOk = prepOk && SUCCEEDED(gpu.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        auto tBackIn    = gpu.MakeTex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, false);
        auto tHudlessIn = gpu.MakeTex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, false);
        auto tOutp8     = gpu.MakeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        auto tBackB     = gpu.MakeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        auto tHudlessB  = gpu.MakeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        auto tMaskOut   = gpu.MakeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        auto upBack     = makeBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto upHud      = makeBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto rbMask     = makeBuf(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        auto fillRgba8 = [&](ID3D12Resource* b, bool withHud) {
            uint8_t* p = nullptr;
            b->Map(0, nullptr, reinterpret_cast<void**>(&p));
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    uint8_t* dst = p + y * pitch + x * 4u;
                    if (withHud && y == 0 && x < 4) { dst[0] = 255; dst[1] = 255; dst[2] = 0; dst[3] = 255; }
                    else { dst[0] = 50; dst[1] = 80; dst[2] = 110; dst[3] = 255; }
                }
            }
            b->Unmap(0, nullptr);
        };
        fillRgba8(upBack.Get(), true);
        fillRgba8(upHud.Get(), false);

        const UINT inc = gpu.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpuAt = [&](UINT i) { auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * inc; return h; };
        auto gpuAt = [&](UINT i) { auto h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(i) * inc; return h; };
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        // Dedicated slots: slot 0 = Back, slot 1 = Hudless, slot 2 = shared outp8 UAV
        gpu.dev->CreateShaderResourceView(tBackIn.Get(), &sd, cpuAt(0));
        gpu.dev->CreateShaderResourceView(tHudlessIn.Get(), &sd, cpuAt(1));
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        gpu.dev->CreateUnorderedAccessView(tOutp8.Get(), nullptr, &ud, cpuAt(2));

        bool ok8 = false;
        if (prepOk && SUCCEEDED(gpu.alloc->Reset()) && SUCCEEDED(gpu.cl->Reset(gpu.alloc.Get(), nullptr))) {
            auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                D3D12_RESOURCE_BARRIER x{};
                x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
                gpu.cl->ResourceBarrier(1, &x);
            };
            auto uploadTex = [&](ID3D12Resource* dstTex, ID3D12Resource* srcBuf) {
                bar(dstTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION d{ dstTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
                D3D12_TEXTURE_COPY_LOCATION s{};
                s.pResource = srcBuf; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                s.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, pitch };
                gpu.cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
                bar(dstTex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            };
            uploadTex(tBackIn.Get(), upBack.Get());
            uploadTex(tHudlessIn.Get(), upHud.Get());

            // Same command list: Dispatch #1 reads slot 0 -> tOutp8 -> tBackB; Dispatch #2 reads slot 1 -> tOutp8 -> tHudlessB
            ID3D12DescriptorHeap* hs[] = { heap.Get() };
            gpu.cl->SetDescriptorHeaps(1, hs);
            gpu.cl->SetComputeRootSignature(rs.Get());
            gpu.cl->SetPipelineState(pso.Get());
            bar(tOutp8.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.cl->SetComputeRootDescriptorTable(0, gpuAt(0));
            gpu.cl->SetComputeRootDescriptorTable(1, gpuAt(2));
            gpu.cl->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
            bar(tOutp8.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(tBackB.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.cl->CopyResource(tBackB.Get(), tOutp8.Get());
            bar(tBackB.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);

            bar(tOutp8.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.cl->SetComputeRootDescriptorTable(0, gpuAt(1));
            gpu.cl->SetComputeRootDescriptorTable(1, gpuAt(2));
            gpu.cl->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
            bar(tOutp8.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(tHudlessB.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.cl->CopyResource(tHudlessB.Get(), tOutp8.Get());
            bar(tHudlessB.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);

            TwoRadeonHudFix::Params pm{}; pm.hudMode = 2; pm.epsilon = 0.008f; pm.limitPct = 25.0f; pm.showMask = 1;
            const bool applied = eng.Apply(gpu.dev.Get(), gpu.cl.Get(),
                tBackB.Get(), tHudlessB.Get(), tHudlessB.Get(), nullptr, tMaskOut.Get(),
                DXGI_FORMAT_B8G8R8A8_UNORM, W, H, pm, 0, D3D12_RESOURCE_STATE_COMMON);
            bar(tMaskOut.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION rd{};
            rd.pResource = rbMask.Get(); rd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            rd.PlacedFootprint.Footprint = { DXGI_FORMAT_B8G8R8A8_UNORM, W, H, 1, pitch };
            D3D12_TEXTURE_COPY_LOCATION rsLoc{ tMaskOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
            gpu.cl->CopyTextureRegion(&rd, 0, 0, 0, &rsLoc, nullptr);
            if (applied && gpu.RunAndWait()) {
                uint8_t* p = nullptr;
                rbMask->Map(0, nullptr, reinterpret_cast<void**>(&p));
                const uint8_t* pxHud = p + 0;
                const uint8_t* pxScene = p + 10 * 4u;
                ok8 = (pxHud[0] == 255 && pxHud[1] == 255 && pxHud[2] == 255) &&
                      (pxScene[0] == 0 && pxScene[1] == 0 && pxScene[2] == 0);
                rbMask->Unmap(0, nullptr);
            }
        }
        check("8. [Regression] Same-CL dual RGBA8->BGRA8 isolated SRV slots -> ShowMask white on HUD", ok8);
    }

    // 9. [Regression] Film-grain tolerance in HudMode=5 and coarse ShowMask in HudMode=2
    {
        // Case A: 50% pixels have film grain (+0.03f < kGrainTolerance=0.0625f), 6.25% (16/256) have real HUD (+0.75f)
        std::vector<Rgba32f> back(N, {0.20f, 0.20f, 0.20f, 1.0f});
        std::vector<Rgba32f> hudless(N, {0.20f, 0.20f, 0.20f, 1.0f});
        std::vector<Rgba32f> enh(N, {0.40f, 0.40f, 0.40f, 1.0f});
        for (size_t i = 0; i < 16; ++i) back[i] = {0.95f, 0.95f, 0.95f, 1.0f};      // real HUD
        for (size_t i = 16; i < 144; ++i) back[i] = {0.23f, 0.23f, 0.23f, 1.0f};    // subtle film grain (50% total > 25%)
        hudless[200] = {0.20f, 0.20f, 0.20f, 1.0f};
        back[200]    = {0.20f, 0.20f, 0.20f, 1.0f};
        // Distinguish hudless vs back at pixel 0: HudMode=5 should pick hudless (0.20) instead of back (0.95)
        TwoRadeonHudFix::Params p5{}; p5.hudMode = 5; p5.epsilon = 0.008f; p5.limitPct = 25.0f; p5.residual = 1;
        std::vector<Rgba32f> out5a;
        const bool ok5a = gpu.RunCase(eng, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, back, hudless, back, {}, p5, out5a) &&
                          Near4(out5a[0], 0.20f, 0.20f, 0.20f, 1.0f, 0.02f);

        // Case B: 50% pixels have huge coarse diff (+0.60f > kGrainTolerance) -> HudMode=5 must reject and return back
        std::vector<Rgba32f> badBack = back;
        for (size_t i = 0; i < 128; ++i) badBack[i] = {0.80f, 0.80f, 0.80f, 1.0f};
        std::vector<Rgba32f> out5b;
        const bool ok5b = gpu.RunCase(eng, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, badBack, hudless, badBack, {}, p5, out5b) &&
                          Near4(out5b[0], 0.80f, 0.80f, 0.80f, 1.0f, 0.02f);

        // Case C: HudMode=2 + ShowMask=1 in film-grain mode -> white on real HUD (px 0), black on film grain (px 50)
        TwoRadeonHudFix::Params p2{}; p2.hudMode = 2; p2.epsilon = 0.008f; p2.limitPct = 25.0f; p2.residual = 1; p2.showMask = 1;
        std::vector<Rgba32f> out2;
        const bool ok2 = gpu.RunCase(eng, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, back, hudless, enh, {}, p2, out2) &&
                         Near4(out2[0], 1.0f, 1.0f, 1.0f, 1.0f, 0.02f) &&
                         Near4(out2[50], 0.0f, 0.0f, 0.0f, 1.0f, 0.02f);

        check("9. [Regression] Film-grain HudMode=5 accept/reject + HudMode=2 coarse ShowMask",
              ok5a && ok5b && ok2);
        std::vector<Rgba32f> converted;
        check("10. Typed 10-bit scene to RGBA8 via mask shader",
              gpu.RunCase(eng,W,H,DXGI_FORMAT_R8G8B8A8_UNORM,back,hudless,back,{},p5,converted,true) &&
              Near4(converted[0],0.20f,0.20f,0.20f,1.0f,0.02f));
        check("11. Unrelated 10-bit input returns original RGBA8",
              gpu.RunCase(eng,W,H,DXGI_FORMAT_R8G8B8A8_UNORM,badBack,hudless,badBack,{},p5,converted,true) &&
              Near4(converted[0],0.80f,0.80f,0.80f,1.0f,0.02f));
    }

    {
        using namespace TwoRadeonD3D12HudCap::Detail;
        auto& state = S();
        state.w=65; state.h=99; state.device=gpu.dev.Get();
        state.hudlessFmt=DXGI_FORMAT_R10G10B10A2_UNORM;
        auto target=gpu.MakeTex(65,99,DXGI_FORMAT_R10G10B10A2_UNORM,false);
        auto src=gpu.MakeTex(65,99,DXGI_FORMAT_R11G11B10_FLOAT,false);
        auto half=gpu.MakeTex(65,99,DXGI_FORMAT_R16G16B16A16_FLOAT,false);
        gpu.alloc->Reset(); gpu.cl->Reset(gpu.alloc.Get(),nullptr);
        ListState list;
        list.back=reinterpret_cast<uint64_t>(target.Get());
        list.readable.push_back({src,D3D12_RESOURCE_STATE_COMMON,state.chainStamp.load()});
        list.readable.push_back({half,D3D12_RESOURCE_STATE_COMMON,state.chainStamp.load()});
        ProbeFinalInputs(gpu.cl.Get(),list);
        check("12. Diagnostics off by default", !list.probe);
        state.trace.requestProbe=true;
        ProbeFinalInputs(gpu.cl.Get(),list);
        check("13. Candidate leases stay out of production records", list.probe && list.probe->images.size()==2 && list.recs.empty());
        if (!list.probe) return 1;
        auto& imgs=list.probe->images;
        HudCandidates::Capture dump;
        char tmp[MAX_PATH]{};
        GetTempPathA(MAX_PATH,tmp);
        std::string prefix=std::string(tmp)+"hudtest_"+std::to_string(GetCurrentProcessId())+"_"+std::to_string(GetTickCount64());
        std::vector<HudCandidates::Input> ins={{target.Get(),0,"final"}};
        for(const auto& x:imgs) ins.push_back({x.snapshot->dst.Get(),x.address,"test"});
        if(!dump.record(gpu.dev.Get(),gpu.cl.Get(),ins,prefix,NoLog) || !gpu.RunAndWait()) return 1;
        dump.fenceValue=gpu.fv;
        auto entries=dump.entries;
        dump.pump(gpu.fv-1,NoLog);
        check("14. No CPU read before fence",dump.index==0 && dump.row==0 && !dump.file);
        for (int k=0;k<10 && dump.buffer;++k) dump.pump(gpu.fv,NoLog);
        bool good=!dump.buffer && entries.size()==3;
        for(const auto& e:entries){
            FILE* fp=nullptr;
            if(fopen_s(&fp,e.path.c_str(),"rb")) {good=false;continue;}
            uint32_t header[37]{};
            good &= fread(header,sizeof(header),1,fp)==1 && header[0]==0x20534444 &&
                    header[32]==uint32_t(e.fp.Footprint.Format) && header[3]==99 && header[4]==65;
            fseek(fp,0,SEEK_END);
            good &= ftell(fp)==long(148+99*e.rowBytes);
            fclose(fp);std::remove(e.path.c_str());
        }
        check("15. Mixed typed DDS export, row alignment, chunking and headers",good);
        state.trace.requestProbe=false;
        state.trace.seekPair=true;
        list.probe.reset();
        list.pso=reinterpret_cast<ID3D12PipelineState*>(uintptr_t(0x5000));
        gpu.alloc->Reset();gpu.cl->Reset(gpu.alloc.Get(),nullptr);
        ProbeFinalInputs(gpu.cl.Get(),list);
        check("16. Different formats are not paired",!list.probe);
        auto other=gpu.MakeTex(65,99,DXGI_FORMAT_R11G11B10_FLOAT,false);
        list.readable.push_back({other,D3D12_RESOURCE_STATE_COMMON,state.chainStamp.load()+1});
        ProbeFinalInputs(gpu.cl.Get(),list);
        check("17. Stale candidate cannot complete pair",!list.probe);
        list.readable.back().stamp=state.chainStamp.load();
        ProbeFinalInputs(gpu.cl.Get(),list);
        check("18. Pair is copied from two distinct same-frame live textures",
              list.probe && list.probe->key.count==1 && list.probe->images.size()==2 &&
              list.probe->images[0].address!=list.probe->images[1].address && gpu.RunAndWait());
        state.trace.seekPair=false;
    }
    // 19-20. [Regression] Mode 6 PairCompose translucent HUD box acceptance & sparse-vote rejection
    {
        const uint32_t PW = 256, PH = 256, PN = PW * PH;
        // Two-tone scene so both dark (0.10) and bright (0.85) bins are densely learned by PairLearn (4x4 stride).
        std::vector<Rgba32f> scene(PN);
        for (uint32_t y = 0; y < PH; ++y) {
            for (uint32_t x = 0; x < PW; ++x) {
                float v = (x < PW / 2) ? 0.10f : 0.85f;
                scene[y * PW + x] = {v, v, v, 1.0f};
            }
        }
        std::vector<Rgba32f> hudBox = scene;
        // Place a 4000-px box on the dark half (y=0..199, x=0..19 -> base 0.10).
        for (uint32_t y = 0; y < 200; ++y) {
            for (uint32_t x = 0; x < 20; ++x) {
                const uint32_t idx = y * PW + x;
                const uint32_t k = y * 20 + x;
                if (k < 300) hudBox[idx] = {0.85f, 0.85f, 0.85f, 1.0f}; // strong HUD glyphs (7.5% of box)
                else hudBox[idx] = {0.104f, 0.104f, 0.104f, 1.0f};      // faint translucent backdrop (<0.009)
            }
        }
        TwoRadeonHudFix::Params p6{};
        p6.hudMode = 6; p6.pairDirection = 1; p6.hudLimit = PN / 8; p6.limitPct = 12.5f;
        std::vector<Rgba32f> out19;
        const bool ok19 = gpu.RunCase(eng, PW, PH, DXGI_FORMAT_R8G8B8A8_UNORM, hudBox, hudBox, scene, {}, p6, out19) &&
                          Near4(out19[0], 0.10f, 0.10f, 0.10f, 1.0f, 0.02f) &&
                          Near4(out19[PN - 1], 0.85f, 0.85f, 0.85f, 1.0f, 0.02f);
        check("19. Mode 6 PairCompose accepts translucent HUD box (300/4000 unanimous votes)", ok19);

        std::vector<Rgba32f> sparseBox = scene;
        for (uint32_t y = 0; y < 200; ++y) {
            for (uint32_t x = 0; x < 20; ++x) {
                const uint32_t idx = y * PW + x;
                const uint32_t k = y * 20 + x;
                if (k < 100) sparseBox[idx] = {0.85f, 0.85f, 0.85f, 1.0f}; // below minVotes=256
                else sparseBox[idx] = {0.104f, 0.104f, 0.104f, 1.0f};
            }
        }
        std::vector<Rgba32f> out20;
        const bool ok20 = gpu.RunCase(eng, PW, PH, DXGI_FORMAT_R8G8B8A8_UNORM, sparseBox, sparseBox, scene, {}, p6, out20) &&
                          Near4(out20[0], 0.85f, 0.85f, 0.85f, 1.0f, 0.02f);
        check("20. Mode 6 PairCompose rejects sparse low-vote diff (100/4000)", ok20);

        // 21. Sharpening/grain-tolerant coarse Mode 6: 100% pixels differ slightly (+0.004),
        //     >=75% agree within PairAgree, 400 px HUD -> must accept and remove HUD only.
        std::vector<Rgba32f> sharpened = scene;
        for (uint32_t y = 0; y < PH; ++y) {
            for (uint32_t x = 0; x < PW; ++x) {
                const uint32_t i = y * PW + x;
                float v = std::clamp(scene[i].r + 0.004f, 0.0f, 1.0f);
                sharpened[i] = {v, v, v, 1.0f};
            }
        }
        std::vector<Rgba32f> sharpHud = sharpened;
        for (uint32_t i = 0; i < 400; ++i) sharpHud[i] = {0.85f, 0.85f, 0.85f, 1.0f};
        std::vector<Rgba32f> out21;
        const bool ok21 = gpu.RunCase(eng, PW, PH, DXGI_FORMAT_R8G8B8A8_UNORM, sharpHud, sharpHud, scene, {}, p6, out21) &&
                          Near4(out21[0], 0.10f, 0.10f, 0.10f, 1.0f, 0.02f) &&
                          Near4(out21[PN - 1], sharpHud[PN - 1].r, sharpHud[PN - 1].g, sharpHud[PN - 1].b, 1.0f, 0.02f);
        check("21. Mode 6 coarse fallback accepts sharpened pair (>=75% agreement) and removes HUD", ok21);

        // 22. Low-agreement pair (55% agree < 75% threshold, 45% wildly different) -> must reject!
        std::vector<Rgba32f> halfBad = sharpened;
        for (uint32_t y = 0; y < PH; ++y) {
            if (y < PH * 45 / 100) {
                for (uint32_t x = 0; x < PW; ++x) halfBad[y * PW + x] = {0.85f, 0.85f, 0.85f, 1.0f};
            }
        }
        std::vector<Rgba32f> out22;
        const bool ok22 = gpu.RunCase(eng, PW, PH, DXGI_FORMAT_R8G8B8A8_UNORM, halfBad, halfBad, scene, {}, p6, out22) &&
                          Near4(out22[0], 0.85f, 0.85f, 0.85f, 1.0f, 0.02f);
        check("22. Mode 6 rejects low-agreement pair (55% < 75% threshold)", ok22);
    }
    {
        constexpr auto fmt=DXGI_FORMAT_R10G10B10A2_UNORM;
        TwoRadeonHudFix::Params pack{}; pack.hudMode=7;
        std::vector<Rgba32f> back(N,{.50808f,.50808f,.50808f,1}),native(N,{1.25f,1.25f,1.25f,1}),out;
        back[0]={.85f,.3f,.2f,1};
        auto run=[&](){return gpu.RunCase(eng,W,H,fmt,back,native,back,{},pack,out);};
        check("23. Linear 100 nit FP16 to PQ10 behind HUD",run() && Near4(out[0],.50808f,.50808f,.50808f,1,.002f));
        std::vector<Rgba32f> enhanced(N,{.65f,.65f,.65f,1}),result;
        TwoRadeonHudFix::Params comp{};comp.hudMode=2;
        check("24. PQ10 second pass restores HUD only",out.size()==N &&
            gpu.RunCase(eng,W,H,fmt,back,out,enhanced,{},comp,result) &&
            Near4(result[0],.85f,.3f,.2f,1,.002f) && Near4(result[1],.65f,.65f,.65f,1,.002f));
        native.assign(N,{.50808f,.50808f,.50808f,1});
        check("25. PQ in FP16 container is not encoded twice",run() && Near4(out[0],.50808f,.50808f,.50808f,1,.002f));
        native.assign(N,{.01f,.01f,.01f,1});
        check("26. Unrelated FP16 frame retains actual back",run() && Near4(out[0],.85f,.3f,.2f,1,.002f));
        check("27. Device healthy after repeated mixed-format draws",gpu.dev->GetDeviceRemovedReason()==S_OK);
        if(physical) {
            constexpr unsigned w=3840,h=2160;
            back.assign(w*h,{.50808f,.50808f,.50808f,1});
            native.assign(w*h,{1.25f,1.25f,1.25f,1});
            for(unsigned i=0;i<w*h/10;++i) back[i]={.8f,.4f,.2f,1};
            GpuCtx peer;
            if(argc==4) {
                if(!peer.Init(argv[3]))return 1;
                gpu.peer=&peer;
            }
            bool ok=gpu.RunCase(eng,w,h,fmt,back,native,back,{},pack,out) &&
                Near4(out[0],.50808f,.50808f,.50808f,1,.002f);
            check(gpu.peer?"28. 4K FP16 to HDR10 + cross-adapter full pixel check":"28. 4K FP16 to HDR10 with 10% HUD",ok);
            gpu.peer=nullptr;
            enhanced.assign(w*h,{.65f,.65f,.65f,1});
            check("29. 4K PQ10 HUD restoration and device health",ok &&
                gpu.RunCase(eng,w,h,fmt,back,out,enhanced,{},comp,result) &&
                Near4(result[0],.8f,.4f,.2f,1,.002f) && Near4(result.back(),.65f,.65f,.65f,1,.002f)
                && gpu.dev->GetDeviceRemovedReason()==S_OK);
        }
    }
    if(!physical && (argc==4 || argc==5)) {
        const bool reject=argc==5 && std::wstring(argv[4])==L"--reject";
        check(reject ? "DDS replay: reject unrelated or empty pair" : "DDS replay: validate then remove HUD only",
              Replay(gpu,eng,argv,reject));
    }
    std::printf("Summary: %d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
