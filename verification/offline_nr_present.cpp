// Offline host for the production DX12 C4 -> R28 -> NR -> DComp pipeline.
// Build in isolation, no game injection. The earlier synthetic program supplies Lane and pump only.
#define main SyntheticPresentOnly
#include "dual_present_probe.cpp"
#undef main
#include <atomic>
#include "nr_core_extensions.h"
static std::atomic<unsigned> ran{0},passthrough{0};
static bool offlineProduced(){
    bool success=NgxBackendProducedOutput();
    (success?ran:passthrough).fetch_add(1,std::memory_order_relaxed);return success;
}
// Count only the Worker's existing production check, not internal backend probes.
#define NgxBackendProducedOutput offlineProduced
#include "ffx_core_reuse.cpp"
#undef NgxBackendProducedOutput
#include <filesystem>
#include <array>
extern "C" void NgxBackendShutdown();
namespace Offline {
struct Params72{ void* tex[6]; float jx,jy,exp; UINT reset,w,h; };
static_assert(sizeof(Params72)==72);
static int dispatched(void*,void*,const void*){return 0;} // simulated game output already rendered
void need(bool b,const char* msg){if(!b)throw runtime_error(msg);}
struct Host {
    Lane& a;
    ComPtr<ID3D12Resource> stage[2],guide[3];
    ComPtr<ID3D12CommandAllocator> al[2];
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Fence> fence;
    UINT step=0; UINT64 serial=0;
    double capture=0,slotWait=0,dispatchTime=0,kickTime=0;
    Host(Lane& lane):a(lane){
        auto d=a.dev.Get();auto td=a.bb[0]->GetDesc();
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,8,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        OK(d->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&heap)));step=d->GetDescriptorHandleIncrementSize(hd.Type);
        td.Flags=D3D12_RESOURCE_FLAG_NONE;
        for(int i=0;i<2;i++){
            OK(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&al[i])));
            OK(d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&td,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&stage[i])));
        }
        OK(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
        OK(d->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,al[0].Get(),nullptr,IID_PPV_ARGS(&cl)));OK(cl->Close());
        td.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;td.Width=1920;td.Height=1080;
        DXGI_FORMAT formats[]={DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT};
        for(UINT j=0;j<3;j++){
            td.Format=formats[j];OK(d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&td,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&guide[j])));
        }
        auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
        for(int i=0;i<2;i++){
            d->CreateShaderResourceView(stage[i].Get(),nullptr,cpu);cpu.ptr+=step;
            for(auto& g:guide){d->CreateUnorderedAccessView(g.Get(),nullptr,nullptr,cpu);cpu.ptr+=step;}
        }
        D3D12_DESCRIPTOR_RANGE ranges[]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0},{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,1}};
        D3D12_ROOT_PARAMETER param{};param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;param.DescriptorTable={2,ranges};
        D3D12_ROOT_SIGNATURE_DESC rs{1,&param};
        ComPtr<ID3DBlob> blob,cs;
        OK(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr));
        OK(d->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)));
        const char* shader=R"(
Texture2D<float4> img:register(t0);
RWTexture2D<float4> color:register(u0);
RWTexture2D<float2> mv:register(u1);
RWTexture2D<float> depth:register(u2);
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 uint2 p=id.xy*2;
 float4 c=(img[p]+img[p+uint2(1,0)]+img[p+uint2(0,1)]+img[p+1])*.25;
 color[id.xy]=c;mv[id.xy]=float2(0,0);depth[id.xy]=.1+.7*id.y/1080.;
})";
        OK(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"main","cs_5_0",0,0,&cs,nullptr));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};pd.pRootSignature=root.Get();pd.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
        OK(d->CreateComputePipelineState(&pd,IID_PPV_ARGS(&pso)));
    }
    void frame(bool both,bool nr=true){
        pump();a.draw();
        double t=now();UINT i=UINT(serial%2);
        if(serial>=2)need(WaitFenceBounded(fence.Get(),serial-1,5000),"capture fence timeout");
        slotWait=now()-t;
        auto b=a.bb[a.swap->GetCurrentBackBufferIndex()].Get();auto s=stage[i].Get();
        OK(al[i]->Reset());OK(cl->Reset(al[i].Get(),pso.Get()));auto c=cl.Get();
        constexpr auto common=D3D12_RESOURCE_STATE_COMMON,uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS,srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Barrier(c,b,common,D3D12_RESOURCE_STATE_COPY_SOURCE);Barrier(c,s,common,D3D12_RESOURCE_STATE_COPY_DEST);
        c->CopyResource(s,b);Barrier(c,b,D3D12_RESOURCE_STATE_COPY_SOURCE,common);Barrier(c,s,D3D12_RESOURCE_STATE_COPY_DEST,srv);
        for(auto& g:guide)Barrier(c,g.Get(),common,uav);
        auto h=heap->GetGPUDescriptorHandleForHeapStart();h.ptr+=4ull*i*step;
        ID3D12DescriptorHeap* heaps[]={heap.Get()};c->SetDescriptorHeaps(1,heaps);c->SetComputeRootSignature(root.Get());
        c->SetComputeRootDescriptorTable(0,h);c->Dispatch(240,135,1);
        for(auto& g:guide)Barrier(c,g.Get(),uav,common);
        Barrier(c,s,srv,common);
        Params72 p{{guide[0].Get(),guide[1].Get(),guide[2].Get(),nullptr,nullptr,s},0,0,1,UINT(g_frame==0),1920,1080};
        AdapterFrameDesc ad{};ad.contextToken=this;ad.commandList=c;ad.renderSize={1920,1080};ad.upscaleSize={3840,2160};
        ad.color.resource=p.tex[0];ad.motionVectors.resource=p.tex[1];ad.depth.resource=p.tex[2];ad.output.resource=s;
        ad.reset=!serial;ad.mvScaleX=1;ad.mvScaleY=1;ad.exposure.valid=ad.reactive.valid=false;
        ad.transparencyAndComposition.valid=false;
        double before=now();if(nr)need(ProxyExecute(this,c,&p,1.f,&ad)==0 && g_nrOn && !g_hardFail,"ProxyExecute failed");
        dispatchTime=now()-before;OK(c->Close());ID3D12CommandList* lists[]={c};
        a.q->ExecuteCommandLists(1,lists);
        // The adapter hands over the final texture from a separate Present command list.
        OK(cl->Reset(al[i].Get(),nullptr));OK(cl->Close());
        before=now();if(nr)need(AmdNrBbHandoff(c,s,UINT(serial+1))!=0,"handoff failed");
        a.q->ExecuteCommandLists(1,lists);OK(a.q->Signal(fence.Get(),++serial));
        if(nr)need(g_worker.dev&&g_c4On&&g_bformReady,"worker not ready");
        kickTime=now()-before;capture=now()-t;
        if(both)a.present();
    }
};

struct Counts{
    unsigned produced=ran.load(),bypass=passthrough.load();
    UINT shown=0;
    LONG incomplete=g_r28CntNoComp,recycled=g_r28CntReclaimReady,done=g_r28CntAckWater,drop=g_r28CntDropFull;
    int worker=g_worker.processed.load();
    Counts(){if(g_bpSc)OK(g_bpSc->GetLastPresentCount(&shown));}
};
void shutdown(){
    {lock_guard lock(g_worker.m);g_worker.quit=true;}
    g_worker.cv.notify_all();
    if(g_worker.th.joinable()){
        double start=now();
        for(;;){
            { lock_guard lock(g_worker.m);if(g_worker.exited)break; }
            if(now()-start>12000)throw runtime_error("worker exit timeout");
            pump();Sleep(1);
        }
        g_worker.th.join();
    }
    if(g_worker.q&&g_worker.fe){
        OK(g_worker.q->Signal(g_worker.fe.Get(),++g_worker.fv));
        need(WaitFenceBounded(g_worker.fe.Get(),g_worker.fv,10000),"worker drain");
    }
    BformDrainPresentForResize();
    NgxBackendShutdown();
}
int run(int argc,char**argv){

    setvbuf(stdout,nullptr,_IONBF,0);SetProcessDPIAware();
    ComPtr<IDXGIFactory5> fac;OK(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));
    BOOL tear=FALSE;OK(fac->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,&tear,sizeof(tear)));
    flags=tear?DXGI_PRESENT_ALLOW_TEARING:0;
    vector<Card> cards;int worker=-1,render=-1;
    for(UINT i=0;;i++){
        Card c;HRESULT hr=fac->EnumAdapters1(i,&c.ad);if(hr==DXGI_ERROR_NOT_FOUND)break;OK(hr);
        OK(c.ad->GetDesc1(&c.desc));auto& d=c.desc;
        for(UINT j=0;;j++){
            ComPtr<IDXGIOutput> o;hr=c.ad->EnumOutputs(j,&o);if(hr==DXGI_ERROR_NOT_FOUND)break;OK(hr);
            DXGI_OUTPUT_DESC out{};OK(o->GetDesc(&out));
            if(!out.AttachedToDesktop)continue;
            c.area=out.DesktopCoordinates;
            if(c.area.left==0&&c.area.top==0){c.primary=true;break;}
        }
        printf("%u %ls %04x:%04x LUID=%08x:%08x VRAM=%lluMiB primary=%d desktop=%ldx%ld\n",i,d.Description,d.VendorId,d.DeviceId,
          unsigned(d.AdapterLuid.HighPart),d.AdapterLuid.LowPart,d.DedicatedVideoMemory>>20,c.primary,c.area.right-c.area.left,c.area.bottom-c.area.top);
        c.bus=NrIdentity::queryBus(d.AdapterLuid);printf("  PCI %s %u:%u:%u\n",c.bus.pci?"valid":c.bus.known?"invalid":"unknown",c.bus.bus,c.bus.device,c.bus.function);cards.push_back(c);if(c.primary)worker=int(i);
    }
    if(argc>1 && string(argv[1])=="--list")return 0;
    const bool quick=argc>3 && string(argv[3])=="--quick";
    if(argc>2){render=stoi(argv[1]);worker=stoi(argv[2]);}
    if(worker<0||worker>=int(cards.size())||IsRectEmpty(&cards[worker].area))throw runtime_error("Worker must own a desktop monitor");
    if(render<0){
        for(int i=0;i<int(cards.size());i++)if(i!=worker&&(!cards[i].bus.known||cards[i].bus.pci)&&cards[i].desc.DedicatedVideoMemory>=(2ull<<30)&&!(cards[i].desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)){
            if(render>=0)throw runtime_error("Multiple possible render GPUs. Specify render and worker indices.");
            render=i;
        }
    }
    if(render<0||render==worker||render>=int(cards.size()))throw runtime_error("Need two distinct GPUs");
    auto xBus=cards[render].bus,yBus=cards[worker].bus;
    if((xBus.known&&!xBus.pci)||(yBus.known&&!yBus.pci)||(xBus.pci&&yBus.pci&&xBus.bus==yBus.bus&&xBus.device==yBus.device&&xBus.function==yBus.function))throw runtime_error("Invalid or identical physical adapters");
    printf("render=%d display=%d 3840x2160 SDR sync=0 tearing=%d quick=%d\n",render,worker,tear,quick);
    auto r=cards[worker].area;int w=r.right-r.left,h=r.bottom-r.top;
    if(quick){w=min(w,960);h=min(h,540);}
    window=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,L"STATIC",L"Offline NR",WS_POPUP,r.left,r.top,w,h,nullptr,nullptr,GetModuleHandle(nullptr),nullptr);
    if(!window)throw runtime_error("CreateWindow");

    Lane a;a.init(fac.Get(),cards[render],window);
    ShowWindow(window,SW_SHOWNOACTIVATE);pump();
    a.loops=64;
    for(int j=0;j<4;j++){
        for(int i=0;i<20;i++){pump();a.draw();a.present();}
        a.drain();
        double ms=0;for(size_t i=a.rows.size()-12;i<a.rows.size();i++)ms+=a.rows[i].gpu/12;
        a.loops=UINT(clamp(a.loops*clamp(16./max(ms,.01),.25,6.),1.,4096.));
    }
    bool reverse=argc>3&&string(argv[3])=="--reverse";
    if(argc>4){int fixed=stoi(argv[4]);need(fixed>=1&&fixed<=4096,"loops 1..4096");a.loops=UINT(fixed);}
    printf("calibrated loops=%u reverse=%d\n",a.loops,reverse);
    Host host(a);
    // Same draw and guides plus original Present. No NR capture or worker yet.
    for(int j=0;j<60;j++)host.frame(true,false);
    auto startBase=now();auto baseRow=a.rows.size();
    do{host.frame(true,false);}while(now()-startBase<(quick?1000.:8000.));
    auto baseMs=now()-startBase;a.drain();double baseGPU=0;
    for(size_t j=baseRow;j<a.rows.size();j++)baseGPU+=a.rows[j].gpu;
    auto baseCount=a.rows.size()-baseRow;
    printf("baseline NR-off n=%zu fps=%.3f mean=%.3f renderGPU=%.3f\n",baseCount,1000.*baseCount/baseMs,baseMs/baseCount,baseGPU/baseCount);
    DiagLogInit();g_gameHwnd=window;
    g_realDispatchFn=reinterpret_cast<void*>(&dispatched);
    SetEnvironmentVariableW(L"DLSS5_MULTI_PASS",L"1");
    EnsureStartupSavedParamsLoaded();g_nrOn=true;g_hudOn=true;g_xefgMult=0;g_xefgFpsCapMode=0;g_nrScaleMode=0;
    UiGateInit(0,200);
    AmdNrSetSwapChainHdrInfo(DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,0);
    AmdNrSetPresentQueue(a.q.Get());
    double begin=now();
    for(int j=0;;j++){
        host.frame(true);
        if(!j){
            auto id=g_worker.dev->GetAdapterLuid(),want=cards[worker].desc.AdapterLuid;
            need(id.LowPart==want.LowPart && id.HighPart==want.HighPart,"Worker LUID mismatch");
        }
        auto stat=NrGpuTiming::eval.snapshot();
        if(j%120==0)printf("warmup %d processed=%d gpuN=%u overlay=%ld xfer=%llu\n",j,g_worker.processed.load(),stat.count,g_overlayApplied,g_xqFv2);
        if(stat.count==120&&g_overlayApplied&&g_bPresTick>0)break;
        need(now()-begin<90000&&!(j>220&&g_xqFv2==0),"no sustained NR output");
    }
    need(g_bHdrMode==0&&g_xefgMult==0&&kNetW==1920&&kNetH==1080,"unexpected settings");
    FILE* csv=nullptr;need(!fopen_s(&csv,"frames.csv","w")&&csv,"cannot open CSV");
    fprintf(csv,"pass,dual,frame,elapsed_ms,render_gpu_ms,render_wait_ms,capture_cpu_ms,present_cpu_ms,slot_wait_ms,proxy_cpu_ms,handoff_cpu_ms\n");
    double sum[2]{},out[2]{};
    for(int pass=0;pass<4;pass++){
        bool both=(pass==0||pass==3)!=reverse;
        for(int k=0;k<(quick?12:90);k++)host.frame(both);
        size_t first=a.rows.size();vector<double> ends,capture,dt,pres,waits,dispatch,kicks;
        Counts pre;double start=now();
        do{
            host.frame(both);ends.push_back(now()-start);capture.push_back(host.capture);waits.push_back(host.slotWait);dispatch.push_back(host.dispatchTime);kicks.push_back(host.kickTime);
        }while(ends.back()<(quick?1100.:10000.));
        Counts post;auto gpu=NrGpuTiming::eval.snapshot();a.drain();
        double ga=0,wa=0;size_t n=ends.size();
        for(size_t i=0;i<n;i++){
            const auto& x=a.rows[first+i];ga+=x.gpu;wa+=x.wait;
            pres.push_back(x.present);dt.push_back(ends[i]-(i?ends[i-1]:0));
            fprintf(csv,"%d,%d,%zu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",pass+1,int(both),i,ends[i],x.gpu,x.wait,capture[i],x.present,waits[i],dispatch[i],kicks[i]);
        }
        fflush(csv);double sec=ends.back()/1000,ms=ends.back()/n;double fps=(post.shown-pre.shown)/sec;
        sum[both]+=ms;out[both]+=fps;
        printf("pass=%d %s n=%zu sourceFPS=%.2f outputFPS=%.2f mean=%.3f p95=%.3f renderGPU=%.3f waitCPU=%.3f captureCpuP95=%.3f presentCpuP95=%.3f NR=%s avg120=%.3f p95=%.3f noComp=%ld reclaim=%ld ack=%ld drop=%ld processed=%d\n",
            pass+1,both?"dual":"overlay-only",n,n/sec,fps,ms,p95(dt),ga/n,wa/n,p95(capture),p95(pres),NrGpuTiming::label(gpu.key),gpu.avg,gpu.p95,
            post.incomplete-pre.incomplete,post.recycled-pre.recycled,post.done-pre.done,post.drop-pre.drop,post.worker-pre.worker);
        printf("network valid=%u bypass=%u slotWaitP95=%.3f proxyCpuP95=%.3f handoffCpuP95=%.3f\n",post.produced-pre.produced,post.bypass-pre.bypass,p95(waits),p95(dispatch),p95(kicks));
        need(post.produced>pre.produced&&post.bypass==pre.bypass&&post.shown>pre.shown&&post.done>pre.done&&gpu.count==120&&GetTickCount64()-gpu.tick<1500&&g_overlayApplied,"invalid sample");
    }
    fclose(csv);
    printf("dual minus overlay-only: source %.3f ms/frame; output %.2f FPS. %s\n",(sum[1]-sum[0])/2,(out[1]-out[0])/2,quick?"smoke":"");
    shutdown();DestroyWindow(window);puts("PASS");return 0;
}
}
int main(int argc,char**argv){
    SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
    try{return Offline::run(argc,argv);}
    catch(const std::exception& e){fprintf(stderr,"FAIL: %s\n",e.what());fflush(nullptr);ExitProcess(1);}
}

