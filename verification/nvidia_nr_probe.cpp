#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <dxcore.h>
#include <wrl/client.h>
#include "../src/ngx_nvidia_backend.h"
#include "../src/nr_backend_config.h"
#include "../src/nr_ngx_param.h"
#include <string>
#include <vector>
#include <fstream>
#include <array>
#include <stdexcept>
#include <algorithm>

using Microsoft::WRL::ComPtr;
using namespace NvidiaNR;
namespace fs=std::filesystem;
using Resource=ComPtr<ID3D12Resource>;
static void require(bool ok,const char* msg){ if(!ok) throw std::runtime_error(msg); }
static void ok(HRESULT hr){
    if(FAILED(hr)) {
        printf("HRESULT=%08X\n",unsigned(hr));
        throw std::runtime_error("D3D12/DXCore failure");
    }
}
static std::wstring id(LUID luid){
    wchar_t buf[32];
    swprintf_s(buf,L"%08X:%08X",U(luid.HighPart),U(luid.LowPart));
    return buf;
}
struct Card {
    ComPtr<IDXCoreAdapter> adapter;
    std::wstring luid;
    U vendor;
};
static std::vector<Card> enumerate(){
    ComPtr<IDXCoreAdapterFactory> factory;
    ComPtr<IDXCoreAdapterList> list;
    ok(DXCoreCreateAdapterFactory(IID_PPV_ARGS(&factory)));
    ok(factory->CreateAdapterList(1,&DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS,IID_PPV_ARGS(&list)));
    std::vector<Card> cards;
    for(U i=0;i<list->GetAdapterCount();++i){
        ComPtr<IDXCoreAdapter> a;
        ok(list->GetAdapter(i,IID_PPV_ARGS(&a)));
        bool hw=false;
        DXCoreHardwareID info{};
        LUID luid{};
        if(FAILED(a->GetProperty(DXCoreAdapterProperty::IsHardware,&hw)) || !hw) continue;
        ok(a->GetProperty(DXCoreAdapterProperty::HardwareID,&info));
        ok(a->GetProperty(DXCoreAdapterProperty::InstanceLuid,&luid));
        char name[1024]{};
        a->GetProperty(DXCoreAdapterProperty::DriverDescription,sizeof(name),name);
        printf("%ls vendor=%04X device=%04X %s\n",id(luid).c_str(),info.vendorID,info.deviceID,name);
        cards.push_back({a,id(luid),info.vendorID});
    }
    return cards;
}
struct Gpu {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12Fence> fence;
    UINT64 serial=0;
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    ~Gpu(){if(event) CloseHandle(event);}
    void init(Card& card){
        require(event!=nullptr,"Event creation failed");
        ok(D3D12CreateDevice(card.adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev)));
        require(id(dev->GetAdapterLuid())==card.luid,"Wrong D3D12 device");
        D3D12_COMMAND_QUEUE_DESC desc{};
        ok(dev->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)));
        ok(dev->CreateCommandAllocator(desc.Type,IID_PPV_ARGS(&alloc)));
        ok(dev->CreateCommandList(0,desc.Type,alloc.Get(),nullptr,IID_PPV_ARGS(&cl)));
        ok(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    }
    void submit(){
        ok(cl->Close());
        ID3D12CommandList* cmds[]={cl.Get()};
        queue->ExecuteCommandLists(1,cmds);
        ok(queue->Signal(fence.Get(),++serial));
        ok(fence->SetEventOnCompletion(serial,event));
        require(WaitForSingleObject(event,30000)==WAIT_OBJECT_0,"Fence timeout");
        ok(dev->GetDeviceRemovedReason());
        ok(alloc->Reset());
        ok(cl->Reset(alloc.Get(),nullptr));
    }
    Resource make(U w,U h,DXGI_FORMAT fmt,D3D12_HEAP_TYPE heap,D3D12_RESOURCE_STATES state,bool uav=false){
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type=heap;
        hp.CreationNodeMask=hp.VisibleNodeMask=1;
        D3D12_RESOURCE_DESC d{};
        d.Dimension=fmt==DXGI_FORMAT_UNKNOWN ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=w; d.Height=h; d.DepthOrArraySize=d.MipLevels=1;
        d.Layout=fmt==DXGI_FORMAT_UNKNOWN ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Format=fmt; d.SampleDesc.Count=1;
        if(uav) d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Resource res;
        ok(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,state,nullptr,IID_PPV_ARGS(&res)));
        return res;
    }
    void barrier(Res r,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){
        D3D12_RESOURCE_BARRIER b{};
        b.Transition={r,0,from,to};
        cl->ResourceBarrier(1,&b);
    }
};
static void save(const char* path,const U* p,U w,U h){
    std::ofstream file(path,std::ios::binary);
    file<<"P6\n"<<w<<" "<<h<<"\n255\n";
    for(U i=0;i<w*h;i++) file.write(reinterpret_cast<const char*>(p+i),3);
    require(file.good(),"Image save failed");
}
static std::vector<U> firstNormal;
static void test(Gpu& g,Session* session,U w,U h,U frames,bool combined,bool capture,float strength=1,
                 ModelPreset preset=ModelPreset::Default,std::vector<U>* sample=nullptr,Feature* shared=nullptr){
    printf("case=%ux%u frames=%u combined=%d\n",w,h,frames,int(combined));
    constexpr auto rgba=DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto dst=D3D12_RESOURCE_STATE_COPY_DEST,src=D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    U pixels=w*h,bytes=pixels*4;
    require(w%64==0,"Pitch alignment");
    auto upload=g.make(bytes*4,1,DXGI_FORMAT_UNKNOWN,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
    auto read=g.make(bytes,1,DXGI_FORMAT_UNKNOWN,D3D12_HEAP_TYPE_READBACK,dst);
    DXGI_FORMAT formats[]={rgba,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT,rgba};
    Resource t[4];
    for(U i=0;i<4;i++) t[i]=g.make(w,h,formats[i],D3D12_HEAP_TYPE_DEFAULT,dst,i==3);
    Feature local;
    auto& f=shared?*shared:local;
    if(session && !shared){
        auto start=GetTickCount64();
        f=session->make(g.cl.Get(),w,h,Controls{strength},preset);
        printf("preset=%d create_cpu_ms=%llu\n",int(preset),GetTickCount64()-start);
        if(!combined) g.submit();
    }
    if(shared){
        require(w<=shared->w && h<=shared->h,"Work size exceeds capacity");
        shared->workW=w;shared->workH=h;
    }
    U* in=nullptr;
    D3D12_RANGE none{};
    ok(upload->Map(0,&none,reinterpret_cast<void**>(&in)));
    std::fill_n(in+pixels,pixels,0u);
    std::fill_n(in+2*pixels,pixels,0x3f000000u);
    std::fill_n(in+3*pixels,pixels,0xffff00ffu);
    std::vector<U> original(pixels);
    UINT64 prev=0;
    U changed=0;
    double totalDiff=0;
    ULONGLONG started=GetTickCount64();
    for(U frame=0;frame<frames;frame++){
        // Preset suite: one static segment followed by a matched pan.
        const U shiftX=sample ? (frame<8 ? 0 : frame-7) : frame;
        for(U y=0;y<h;y++) for(U x=0;x<w;x++){
            U xx=(x+w-shiftX%w)%w;
            original[y*w+x]=0xff000000u|(xx*255/w)|((y*255/h)<<8)|((((xx/48)^(y/48))&1?200u:50u)<<16);
        }
        memcpy(in,original.data(),bytes);
        if(shiftX==1) std::fill_n(in+pixels,pixels,0x0000bc00u); // -1 pixel x
        D3D12_TEXTURE_COPY_LOCATION tex{},buf{};
        buf.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        for(U i=0;i<4;i++){
            tex.pResource=t[i].Get();
            buf.pResource=upload.Get();
            buf.PlacedFootprint={UINT64(bytes)*i,{formats[i],w,h,1,w*4}};
            g.cl->CopyTextureRegion(&tex,0,0,0,&buf,nullptr);
        }
        if(session){
            for(U i=0;i<3;i++) g.barrier(t[i].Get(),dst,srv);
            g.barrier(t[3].Get(),dst,uav);
            session->record(g.cl.Get(),f,t[0].Get(),t[1].Get(),t[2].Get(),t[3].Get(),frame==0,false,1,1);
            g.submit();
            for(U i=0;i<3;i++) g.barrier(t[i].Get(),srv,dst);
            g.barrier(t[3].Get(),uav,src);
        }else{
            g.barrier(t[0].Get(),dst,src);
            g.cl->CopyResource(t[3].Get(),t[0].Get());
            g.barrier(t[0].Get(),src,dst);
            g.barrier(t[3].Get(),dst,src);
        }
        buf.pResource=read.Get();
        buf.PlacedFootprint.Offset=0;
        g.cl->CopyTextureRegion(&buf,0,0,0,&tex,nullptr);
        g.barrier(t[3].Get(),src,dst);
        g.submit();
        U* out=nullptr;
        ok(read->Map(0,nullptr,reinterpret_cast<void**>(&out)));
        UINT64 hash=1469598103934665603ull,diff=0;
        bool varied=false;
        U sentinels=0;
        for(U i=0;i<pixels;i++){
            U rgb=out[i]&0xffffff;
            sentinels+=rgb==0xff00ff;
            varied|=rgb!=(out[0]&0xffffff);
            hash=(hash^rgb)*1099511628211ull;
            for(U shift=0;shift<24;shift+=8)
                diff+=abs(int((rgb>>shift)&255)-int((original[i]>>shift)&255));
        }
        if(sample && (frame==7 || frame+1==frames)){
            sample->insert(sample->end(),out,out+pixels);
            printf("preset=%d frame=%u rgb_hash=%016llX\n",int(preset),frame,hash);
        }
        if(sample && frame==0){
            printf("first_frame_with_readback_ms=%llu\n",GetTickCount64()-started);
            started=GetTickCount64();
        }
        if(capture && !frame && session) firstNormal.assign(out,out+pixels);
        if(!strength && !frame && firstNormal.size()==pixels){
            U differing=0;
            for(U i=0;i<pixels;i++) differing+=((out[i]^firstNormal[i])&0xffffff)!=0;
            printf("strength_AB changed_pixels=%u/%u result=%s\n",differing,pixels,
                   differing?"DIFFERENT":"WARNING_IDENTICAL");
        }
        if(!strength && !frame) save("zero-strength.ppm",out,w,h);
        if(capture && (frame==0 || frame==frames-1)){
            save(frame?"last-in.ppm":"first-in.ppm",original.data(),w,h);
            save(frame?"last-out.ppm":"first-out.ppm",out,w,h);
            if(!frame){
                auto delta=original;
                auto a=reinterpret_cast<unsigned char*>(delta.data());
                auto b=reinterpret_cast<const unsigned char*>(out);
                for(U i=0;i<bytes;i++) a[i]=static_cast<unsigned char>(abs(a[i]-b[i]));
                save("first-diff.ppm",delta.data(),w,h);
            }
        }
        read->Unmap(0,&none);
        require(varied && sentinels<pixels/100,"Constant or unwritten output");
        if(!session) require(!diff,"Copy mismatch");
        if(frame && prev!=hash) changed++;
        prev=hash;
        totalDiff+=double(diff)/(3*pixels);
    }
    if(sample) printf("steady_cpu_plus_readback_ms=%.2f\n",double(GetTickCount64()-started)/(frames-1));
    upload->Unmap(0,nullptr);
    if(session && !shared) session->retire(f);
    printf("changed=%u mean_abs_rgb=%.6f\n",changed,totalDiff/frames);
    require(changed>0,"Output not changing");
    if(session && strength) require(totalDiff>0,"All frames identical to input");
}
// Exercise the real forwarder against a local MSVC ABI fixture, without a driver.
struct FloatFixture final : NgxParam {
    float value=0;
    void Set(const char*,float v) override {value=v;}
    int Get(const char*,float* v) const override {*v=value;return 1;}
    void Reset() override {}
#define OTHER(T) void Set(const char*,T) override {} int Get(const char*,T*) const override {return 0;}
    OTHER(unsigned long long)
    OTHER(double)
    OTHER(unsigned)
    OTHER(int)
    OTHER(ID3D11Resource*)
    OTHER(ID3D12Resource*)
    OTHER(void*)
#undef OTHER
};
static int run(int argc,wchar_t** argv){
    if(argc==3 && std::wstring(argv[1])==L"--float-test"){
        auto file=fs::canonical(fs::path(argv[2])/L"nvngx.dll_dlssnr.dll");
        auto fw=LoadLibraryExW(file.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(fw!=nullptr,"Forwarder unavailable");
        FloatFixture block;
        discoverFloatSlot(fw,&block);
        require(block.value==-0.625f,"Float roundtrip mismatch");
        puts("PASS MSVC fixture only");
        return 0;
    }
    if(argc==3 && std::wstring(argv[1])==L"--config-test"){
        using namespace NrBackend;
        auto c=read(fs::absolute(argv[2]));
        LUID a{1,0},b{2,0};
        require(!matches(c,0x1002,a,a) && !matches(c,0x10de,a,a),"Same card accepted");
        printf("config=%d AMD=%d NVIDIA=%d\n",int(c),matches(c,0x1002,a,b),matches(c,0x10de,a,b));
        return c==Choice::Invalid ? 1 : 0;
    }
    if(argc==3 && std::wstring(argv[1])==L"--model-check"){
        const bool dual=hasDualModels(fs::absolute(argv[2])/L"nvngx_dlssnr.dll");
        puts(dual?"SF dual resource layout detected":"Unknown or missing dual resource layout");
        return dual?0:1;
    }
    auto cards=enumerate();
    if(argc==2 && std::wstring(argv[1])==L"--list") return 0;
    std::wstring worker,render,suite=L"smoke";
    fs::path runtime=L"runtime";
    bool copy=false,debug=false;
    for(int i=1;i<argc;i++){
        std::wstring arg=argv[i];
        if(arg==L"--copy-test"){copy=true;continue;}
        if(arg==L"--debug"){debug=true;continue;}
        require(++i<argc,"Missing argument");
        if(arg==L"--render") render=argv[i];
        else if(arg==L"--worker") worker=argv[i];
        else if(arg==L"--runtime-dir") runtime=argv[i];
        else if(arg==L"--suite") suite=argv[i];
        else throw std::runtime_error("Unknown argument");
    }
    require(suite==L"dynamic" || suite==L"presets" || suite==L"shared" || suite==L"smoke" || suite==L"resize" || suite==L"lifetime","Unknown suite");
    Card* target=nullptr;
    bool found=render.empty();
    for(auto& c:cards){
        if(!_wcsicmp(c.luid.c_str(),render.c_str())) found=true;
        if(!_wcsicmp(c.luid.c_str(),render.c_str())) continue;
        if(!worker.empty() && _wcsicmp(c.luid.c_str(),worker.c_str())) continue;
        if(!copy && c.vendor!=0x10de) continue;
        require(!target || copy,"Multiple NVIDIA cards: specify --worker and --render");
        if(!target) target=&c;
    }
    require(found,"Render LUID not found");
    require(target,"No matching distinct hardware worker");
    printf("mode=%s worker=%ls render_exclusion=%ls suite=%ls\n",copy?"COPY_ONLY":"NVIDIA_NR",target->luid.c_str(),render.c_str(),suite.c_str());
    if(debug){
        ComPtr<ID3D12Debug> layer;
        ok(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)));
        layer->EnableDebugLayer();
    }
    Gpu primary;
    void* marker=nullptr;
    if(suite==L"shared"){
        require(!copy,"Shared suite requires NVIDIA");
        for(auto& card:cards){
            if(card.vendor!=0x10de || _wcsicmp(render.c_str(),card.luid.c_str())) continue;
            primary.init(card);
            marker=initializeProbeRenderDevice(primary.dev.Get(),L"primary-cache");
            break;
        }
        require(marker && verifyProbeRenderParams(marker),"Primary NGX marker unavailable; specify NVIDIA --render");
        puts("primary device NGX marker OK");
    }
    Gpu gpu;
    gpu.init(*target);
    ComPtr<ID3D12InfoQueue> info;
    if(debug) ok(gpu.dev.As(&info));
    Session session;
    if(!copy) session.bind(gpu.dev.Get(),runtime,L"cache");
    auto s=copy?nullptr:&session;
    if(suite==L"dynamic"){
        auto memory=[&](const char* phase){
            DXCoreAdapterMemoryBudgetNodeSegmentGroup key{0,DXCoreSegmentGroup::Local};
            DXCoreAdapterMemoryBudget m{};
            if(SUCCEEDED(target->adapter->QueryState(DXCoreAdapterState::AdapterMemoryBudget,&key,&m)))
                printf("dynamic %s localMiB=%llu budgetMiB=%llu\n",phase,m.currentUsage>>20,m.budget>>20);
        };
        memory("before");
        Feature shared{};
        shared.w=3840;shared.h=2160;
        if(s){
            shared=s->make(gpu.cl.Get(),3840,2160);
            gpu.submit();
        }
        memory("created");
        for(int round=0;round<3;++round){
            for(auto [w,h]:std::array<std::pair<U,U>,4>{{{1920,1080},{1280,720},{2560,1440},{3840,2160}}}){
                test(gpu,s,w,h,4,false,false,1,ModelPreset::Default,nullptr,&shared);
                memory("after-readback");
            }
        }
        if(s) s->retire(shared);
        memory("retired");
    }else if(suite==L"presets"){
        require(s && hasDualModels(fs::absolute(runtime)/L"nvngx_dlssnr.dll"),"Preset suite requires supported SF dual model DLL");
        constexpr U pixels=1920*1080;
        std::vector<U> images[6];
        const int sequence[]={0,1,2,1,0,2};
        for(int i=0;i<6;++i) test(gpu,s,1920,1080,20,false,false,1,ModelPreset(sequence[i]),&images[i]);
        auto error=[&](int a,int b,U offset){
            UINT64 sum=0;
            for(U i=offset;i<offset+pixels;i++) for(U j=0;j<24;j+=8)
                sum+=abs(int((images[a][i]>>j)&255)-int((images[b][i]>>j)&255));
            return double(sum)/(pixels*3);
        };
        bool distinct=false;
        for(U off:{0u,pixels}){
            double noise=(std::max)({error(0,4,off),error(1,3,off),error(2,5,off)});
            double ab=(std::min)(error(1,2,off),error(3,5,off));
            printf("%s RGB_MAE A_B=%.7f repeat_max=%.7f default_B=%.7f default_A=%.7f\n",
                   off?"moving":"static",ab,noise,error(0,2,off),error(0,1,off));
            distinct|=ab>3*noise+0.0001;
        }
        require(distinct,"A/B inconclusive: no difference above repeat noise");
    }else if(suite==L"smoke" || suite==L"shared"){
        test(gpu,s,1920,1080,120,false,true);
        test(gpu,s,1920,1080,3,true,false);
        if(s) test(gpu,s,1920,1080,3,false,false,0);
    }else if(suite==L"lifetime"){
        for(int i=0;i<20;i++) test(gpu,s,1920,1080,3,false,false);
    }else{
        std::array<std::pair<U,U>,9> sizes={{{1280,720},{1600,900},{1920,1080},{2560,1440},{3840,2160},{960,544},{1280,720},{1472,808},{1920,1080}}};
        for(int pass=0;pass<6;pass++){
            for(auto [w,h]:sizes) test(gpu,s,w,h,60,false,false);
            std::reverse(sizes.begin(),sizes.end());
        }
    }
    if(marker){
        ok(primary.dev->GetDeviceRemovedReason());
        require(verifyProbeRenderParams(marker),"Primary capability block changed");
        puts("primary device and NGX marker preserved");
    }
    if(info){
        bool clean=true;
        for(UINT64 i=0;i<info->GetNumStoredMessages();i++){
            SIZE_T bytes=0;
            ok(info->GetMessage(i,nullptr,&bytes));
            std::vector<char> storage(bytes);
            auto msg=reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            ok(info->GetMessage(i,msg,&bytes));
            printf("D3D12 %d %s\n",int(msg->Severity),msg->pDescription);
            if(msg->Severity<=D3D12_MESSAGE_SEVERITY_ERROR) clean=false;
        }
        require(clean,"D3D12 validation failed");
    }
    puts(copy?"PASS COPY ONLY (no inference)":"PASS NVIDIA NR synthetic checks");
    return 0;
}
int wmain(int argc,wchar_t** argv){
    setvbuf(stdout,nullptr,_IONBF,0);
    try{return run(argc,argv);}
    catch(const std::exception& e){printf("FAIL %s\n",e.what());return 1;}
}
