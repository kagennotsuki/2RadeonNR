// Standalone SDR two-adapter Present isolation. Build command in accompanying report directory.
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include "../src/nr_identity.h"
#include <dxgi1_6.h>
#include <dcomp.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <vector>
#include <numeric>
#include <stdexcept>
#include <string>
using Microsoft::WRL::ComPtr;
using namespace std;
#pragma comment(lib,"user32")
#pragma comment(lib,"d3d12")
#pragma comment(lib,"dxgi")
#pragma comment(lib,"dcomp")
#pragma comment(lib,"d3dcompiler")
void check(HRESULT h,int line){if(FAILED(h)){printf("HRESULT %08X line %d\n",unsigned(h),line);throw runtime_error("API failure");}}
#define OK(x) check((x),__LINE__)
double now(){LARGE_INTEGER q;QueryPerformanceCounter(&q);static double hz=[](){LARGE_INTEGER x;QueryPerformanceFrequency(&x);return double(x.QuadPart);}();return 1000.*q.QuadPart/hz;}
struct Card{ComPtr<IDXGIAdapter1> ad;DXGI_ADAPTER_DESC1 desc{};RECT area{};NrIdentity::BusAddr bus;bool primary=false;};
struct Sample{double wait=0,submit=0,present=0,gpu=0;};
UINT flags=0;
struct Lane {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<IDXGISwapChain3> swap;
    ComPtr<ID3D12Resource> bb[2],readback;
    ComPtr<ID3D12CommandAllocator> alloc[2];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12QueryHeap> times;
    ComPtr<ID3D12Fence> fence;
    HANDLE event=CreateEvent(nullptr,FALSE,FALSE,nullptr);
    UINT64 last[2]{},serial=0,freq=0;
    UINT stride=0,loops=8;
    vector<Sample> rows;
    ~Lane(){CloseHandle(event);}
    void init(IDXGIFactory4* fac,Card& card,HWND window){
        OK(D3D12CreateDevice(card.ad.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&dev)));
        D3D12_COMMAND_QUEUE_DESC qd{};OK(dev->CreateCommandQueue(&qd,IID_PPV_ARGS(&q)));
        OK(q->GetTimestampFrequency(&freq));OK(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
        DXGI_SWAP_CHAIN_DESC1 sd{};sd.Width=3840;sd.Height=2160;sd.SampleDesc.Count=1;
        sd.Format=DXGI_FORMAT_R8G8B8A8_UNORM;sd.BufferCount=2;sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.SwapEffect=window?DXGI_SWAP_EFFECT_FLIP_DISCARD:DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sd.AlphaMode=DXGI_ALPHA_MODE_IGNORE;sd.Flags=flags?DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING:0;
        ComPtr<IDXGISwapChain1> sc;
        if(window)OK(fac->CreateSwapChainForHwnd(q.Get(),window,&sd,nullptr,nullptr,&sc));
        else OK(fac->CreateSwapChainForComposition(q.Get(),&sd,nullptr,&sc));
        OK(sc.As(&swap));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,2};
        OK(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&heap)));
        stride=dev->GetDescriptorHandleIncrementSize(hd.Type);
        for(UINT i=0;i<2;i++){
            OK(swap->GetBuffer(i,IID_PPV_ARGS(&bb[i])));
            auto h=heap->GetCPUDescriptorHandleForHeapStart();h.ptr+=stride*i;
            dev->CreateRenderTargetView(bb[i].Get(),nullptr,h);
            OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&alloc[i])));
        }
        OK(dev->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,alloc[0].Get(),nullptr,IID_PPV_ARGS(&list)));OK(list->Close());
        D3D12_QUERY_HEAP_DESC th{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,4};
        OK(dev->CreateQueryHeap(&th,IID_PPV_ARGS(&times)));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=32;rd.Height=1;rd.DepthOrArraySize=rd.MipLevels=1;rd.SampleDesc.Count=1;
        rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        OK(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)));
        D3D12_ROOT_PARAMETER param{};param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;param.Constants.Num32BitValues=2;
        D3D12_ROOT_SIGNATURE_DESC rs{1,&param};
        ComPtr<ID3DBlob> blob,vs,ps;
        OK(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr));
        OK(dev->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)));
        const char* shader=R"(
cbuffer C:register(b0){uint steps;float phase;}
float4 vs(uint id:SV_VertexID):SV_Position{return float4(id==1?3:-1,id==2?3:-1,0,1);}
float4 ps(float4 p:SV_Position):SV_Target{
 float2 uv=p.xy/float2(3840,2160);
 float4 x=float4(uv,phase,uv.x+uv.y);
 [loop]for(uint j=0;j<steps;j++){x=frac(x.wxyz*1.7123+x.yzwx*1.065+0.312);}
 return float4(.08+.23*float3(uv.x,uv.y,phase)+.035*x.xyz,1);
})";
        OK(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"vs","vs_5_0",0,0,&vs,nullptr));
        OK(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,&ps,nullptr));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=root.Get();
        pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable=TRUE;pd.SampleMask=UINT_MAX;
        auto& rt=pd.BlendState.RenderTarget[0];rt.RenderTargetWriteMask=15;
        rt.SrcBlend=rt.SrcBlendAlpha=D3D12_BLEND_ONE;rt.DestBlend=rt.DestBlendAlpha=D3D12_BLEND_ZERO;
        rt.BlendOp=rt.BlendOpAlpha=D3D12_BLEND_OP_ADD;rt.LogicOp=D3D12_LOGIC_OP_NOOP;
        pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;
        pd.RTVFormats[0]=sd.Format;pd.SampleDesc.Count=1;
        OK(dev->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&pso)));
    }
    void collect(UINT slot){
        if(!last[slot])return;
        if(fence->GetCompletedValue()<last[slot]){
            OK(fence->SetEventOnCompletion(last[slot],event));
            if(WaitForSingleObject(event,5000)!=WAIT_OBJECT_0)throw runtime_error("GPU timeout");
        }
        UINT64* t=nullptr;D3D12_RANGE range{16ull*slot,16ull*(slot+1)};
        OK(readback->Map(0,&range,(void**)&t));
        rows[last[slot]-1].gpu=(t[2*slot+1]-t[2*slot])*1000./freq;
        D3D12_RANGE empty{};readback->Unmap(0,&empty);last[slot]=0;
    }
    void draw(){
        const double start=now();const UINT slot=UINT(serial%2),i=swap->GetCurrentBackBufferIndex();
        collect(slot);double t=now();rows.emplace_back();auto& r=rows.back();r.wait=t-start;
        OK(alloc[slot]->Reset());OK(list->Reset(alloc[slot].Get(),pso.Get()));
        auto c=list.Get();c->EndQuery(times.Get(),D3D12_QUERY_TYPE_TIMESTAMP,slot*2);
        D3D12_RESOURCE_BARRIER b{};b.Transition={bb[i].Get(),0,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET};
        c->ResourceBarrier(1,&b);auto h=heap->GetCPUDescriptorHandleForHeapStart();h.ptr+=stride*i;
        c->OMSetRenderTargets(1,&h,FALSE,nullptr);
        D3D12_VIEWPORT v{0,0,3840,2160,0,1};D3D12_RECT rect{0,0,3840,2160};
        c->RSSetViewports(1,&v);c->RSSetScissorRects(1,&rect);
        c->SetGraphicsRootSignature(root.Get());struct {UINT n;float phase;} constants{loops,float(serial%256)/256};
        c->SetGraphicsRoot32BitConstants(0,2,&constants,0);
        c->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);c->DrawInstanced(3,1,0,0);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);c->ResourceBarrier(1,&b);
        c->EndQuery(times.Get(),D3D12_QUERY_TYPE_TIMESTAMP,slot*2+1);
        c->ResolveQueryData(times.Get(),D3D12_QUERY_TYPE_TIMESTAMP,slot*2,2,readback.Get(),slot*16);
        OK(c->Close());ID3D12CommandList* cl=c;q->ExecuteCommandLists(1,&cl);
        OK(q->Signal(fence.Get(),++serial));last[slot]=serial;r.submit=now()-t;
    }
    void present(){
        double t=now();auto hr=swap->Present(0,flags);rows.back().present=now()-t;
        OK(hr);if(hr!=S_OK)throw runtime_error("Present not visible / non-S_OK");
    }
    void drain(){collect(0);collect(1);}
};
HWND window;
void pump(){
    MSG msg;
    while(PeekMessage(&msg,nullptr,0,0,PM_REMOVE)){
        if(msg.message==WM_CLOSE||msg.message==WM_QUIT)throw runtime_error("cancelled");
        TranslateMessage(&msg);DispatchMessage(&msg);
    }
    if(!IsWindow(window)||IsIconic(window)||(GetAsyncKeyState(VK_ESCAPE)&0x8000))throw runtime_error("cancelled");
}
double p95(vector<double> v){sort(v.begin(),v.end());return v[size_t((v.size()-1)*.95)];}
int main(int argc,char**argv)try{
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
    const bool quick=argc>1 && string(argv[1])=="--quick";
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
    window=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,L"STATIC",L"Dual Present test",WS_POPUP,r.left,r.top,w,h,nullptr,nullptr,GetModuleHandle(nullptr),nullptr);
    if(!window)throw runtime_error("CreateWindow");
    Lane a,b;a.init(fac.Get(),cards[render],window);b.init(fac.Get(),cards[worker],nullptr);
    ComPtr<IDCompositionDevice> dc;ComPtr<IDCompositionTarget> target;ComPtr<IDCompositionVisual> vis;
    OK(DCompositionCreateDevice(nullptr,IID_PPV_ARGS(&dc)));OK(dc->CreateTargetForHwnd(window,TRUE,&target));
    OK(dc->CreateVisual(&vis));OK(vis->SetContent(b.swap.Get()));OK(target->SetRoot(vis.Get()));OK(dc->Commit());
    ShowWindow(window,SW_SHOWNOACTIVATE);pump();
    auto frame=[&](bool both){
        pump();a.draw();b.draw();if(both)a.present();b.present();
    };
    auto drain=[&](){a.drain();b.drain();};
    a.loops=64;b.loops=32;
    for(int j=0;j<4;j++){
        for(int i=0;i<(quick?10:28);i++)frame(true);
        drain();
        auto tune=[](Lane& l,double targetMs){
            double ms=0;for(size_t i=l.rows.size()-8;i<l.rows.size();i++)ms+=l.rows[i].gpu/8;
            l.loops=UINT(clamp(l.loops*clamp(targetMs/max(ms,.01),.25,6.),1.,4096.));
        };
        tune(a,16);tune(b,4);
    }
    printf("Fixed shader loops render=%u worker=%u\n",a.loops,b.loops);
    FILE* csv=nullptr;if(fopen_s(&csv,"frames.csv","w")||!csv)throw runtime_error("frames.csv");
    fprintf(csv,"pass,original_present,seq,elapsed_ms,render_gpu_ms,worker_gpu_ms,render_wait_ms,worker_wait_ms,render_submit_ms,worker_submit_ms,original_present_ms,overlay_present_ms\n");
    double sum[2]{};
    for(int pass=0;pass<4;pass++){
        bool both=pass==0||pass==3;
        for(int i=0;i<(quick?8:60);i++)frame(both);
        drain();size_t first=a.rows.size();
        vector<double> ends,pa,pb,dt;
        double t=now();
        do{frame(both);ends.push_back(now()-t);}while(ends.back()<(quick?550.:8000.));
        drain();double ga=0,gb=0,wa=0,wb=0;
        for(size_t i=0;i<ends.size();i++){
            auto& x=a.rows[first+i];auto& y=b.rows[first+i];
            pa.push_back(x.present);pb.push_back(y.present);dt.push_back(ends[i]-(i?ends[i-1]:0));
            ga+=x.gpu;gb+=y.gpu;wa+=x.wait;wb+=y.wait;
            fprintf(csv,"%d,%d,%zu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
                pass+1,int(both),i,ends[i],x.gpu,y.gpu,x.wait,y.wait,x.submit,y.submit,x.present,y.present);
        }
        fflush(csv);double n=double(ends.size()),ms=ends.back()/n;sum[both]+=ms;
        printf("pass=%d %s n=%.0f fps=%.2f mean=%.3fms p95=%.3fms gpuMean(A/B)=%.3f/%.3f waitMean=%.3f/%.3f presentP95=%.3f/%.3f\n",
            pass+1,both?"dual":"overlay-only",n,1000/ms,ms,p95(dt),ga/n,gb/n,wa/n,wb/n,p95(pa),p95(pb));
    }
    fclose(csv);OK(vis->SetContent(nullptr));OK(dc->Commit());DestroyWindow(window);
    printf("dual-minus-overlay-only=%.3f ms/frame. Positive = dual slower. Synthetic draw only, no NR or shared input. %s\n",
        (sum[1]-sum[0])/2,quick?"SMOKE ONLY":"");
    return 0;
}catch(const exception& e){printf("FAILED: %s\n",e.what());return 1;}

