// Standalone test of the actual chooser and native evaluation path with a fake NGX session.
#include "../src/nr_gpu_selection.h"
#include "../src/ngx_f18_backend.cpp"
#include <cassert>
#include <cstdio>
extern "C" int CoreDiagLogEnabled() { return 0; }
namespace NvidiaNR {
static int creates, records, resets;
static Controls last;
static bool injectFailure=false;
bool hasDualModels(const std::filesystem::path&) { return true; }
void Session::bind(ID3D12Device*,std::filesystem::path,std::filesystem::path) {}
Feature Session::make(Cmd,U w,U h,Controls c, ModelPreset preset) { if(injectFailure) throw std::runtime_error("injected"); ++creates; return {this,w,h,c,preset}; }
void Session::record(Cmd,const Feature& f,Res,Res,Res,Res,bool reset,bool,float,float) {
    ++records;
    resets += reset;
    last=f.controls;
}
void Session::retire(Feature& f) { f={}; }
}
int main() {
    using NrBackend::Choice;
    for (auto a : {0x1002u,0x10deu}) for (auto b : {0x1002u,0x10deu}) {
        NrGpu::Card game, worker;
        game.id.vendorID=a;
        game.luid.LowPart=1;
        worker.id.vendorID=b;
        worker.luid.LowPart=2;
        assert(NrGpu::eligible(Choice::Auto,game,worker,{}));
        assert(!NrGpu::eligible(Choice::Auto,game,game,{}));
        assert(!NrGpu::eligible(b==0x1002 ? Choice::Nvidia : Choice::Amd,game,worker,{}));
        worker.bus.known=true;
        worker.bus.pci=false;
        assert(!NrGpu::eligible(Choice::Auto,game,worker,{}));
        worker.bus.pci=true;
        game.bus=worker.bus;
        assert(!NrGpu::eligible(Choice::Auto,game,worker,{}));
    }
    g_nb.ok=true;
    g_nb.w=g_nb.h=64;
    g_nb.handleCount=1;
    g_nb.out=reinterpret_cast<NvidiaNR::Res>(&g_nb);
    for(int i=0;i<120;++i) {
        float t=i/120.f;
        NvidiaNR::Controls c{t,1-t,t/2,t/3,i%3,i%2};
        NgxNativeControls(c.intensity,c.style,c.tone,c.structure,c.skin,c.mask);
        bool ok=NvEval(nullptr,g_nb.out,nullptr,nullptr,64,64,false,false,1,1,0);
        assert(ok && NvidiaNR::last==c);
        assert(NvidiaNR::creates==1 && NvidiaNR::resets==1 && NvidiaNR::records==i+1);
    }
    using namespace NrNvModel;
    worker.complete();
    assert(applied==0);
    for(unsigned count : {1u,2u,8u}){
        g_nb.handleCount=count;
        for(int preset:{1,2,1,0}){
            request(preset);
            assert(worker.needsChange(requested));
            NgxRetireNvModel();
            worker.begin(requested);
            for(auto& slot:nvSlots) assert(!slot.handle);
            int before=NvidiaNR::creates, resetCount=NvidiaNR::resets;
            for(unsigned i=0;i<count;++i){
                assert(NvEval(nullptr,g_nb.out,nullptr,nullptr,64,64,false,false,1,1,i));
                assert(int(nvSlots[i].preset)==preset);
            }
            assert(NvidiaNR::creates==before+int(count));
            assert(NvidiaNR::resets==resetCount+int(count));
            worker.complete();
            request(preset);
            assert(!worker.needsChange(requested) && forSave()==preset);
        }
    }
    request(1); request(2);
    NgxRetireNvModel();
    worker.begin(requested);
    assert(worker.active==2 && forSave()==0);
    NvidiaNR::injectFailure=true;
    assert(!NvEval(nullptr,g_nb.out,nullptr,nullptr,64,64,false,false,1,1,0));
    assert(worker.rollback() && wanted()==0 && failed==2);
    NvidiaNR::injectFailure=false;
    request(1);
    worker.begin(requested);
    assert(worker.active==0 && !worker.rollback());
    assert(NvEval(nullptr,g_nb.out,nullptr,nullptr,64,64,false,false,1,1,0));
    worker.complete();
    assert(worker.needsChange(requested) && wanted()==1);
    auto old=requested.load();
    request(2);
    worker.reject(old,0);
    assert(wanted()==2);
    worker.reject(requested,0);
    assert(wanted()==0 && failed==2);
    request(2);
    worker.begin(requested);
    worker.complete(0,8);
    assert(!worker.needsProof(0) && worker.needsProof(7));
    assert(worker.rollback() && wanted()==0);
    worker.begin(requested);
    worker.complete(0,8);
    assert(!worker.needsProof(7) && !worker.rollback());
    puts("PASS model switch 1/2/8 slots, same preset, rapid requests, failure and single rollback");
    g_nb.out=nullptr;
    puts("PASS 4 vendor pairs, 120 updates, 1 create, 1 initial reset");
}
