#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

namespace NrGpuTiming {
constexpr unsigned Window=120, Warmup=8;
struct Key {
    UINT width{},height{},format{},slots{},generation{};
    int preset=-1, hdr=0, method=-1;
    unsigned processing{};
    std::array<char,96> amdModel{};
    bool operator==(const Key&) const = default;
};
inline const char* label(const Key& k){
    if(k.preset>=0) return k.preset==1 ? "NV-A" : k.preset==2 ? "NV-B" : "NV-Def";
    if(strstr(k.amdModel.data(),"SMALL")) return "AMD-Small";
    if(strstr(k.amdModel.data(),"SILVER")) return "AMD-Silver";
    return "AMD";
}
struct Stats {
    Key key{};
    UINT count{};
    double avg{},p50{},p95{},p99{};
    ULONGLONG tick{};
};
struct Samples {
    std::array<double,Window> values{};
    unsigned total=0;
    void add(double ms){
        if(total>=Warmup) values[(total-Warmup)%Window]=ms;
        ++total;
    }
    Stats summarize(const Key& key,ULONGLONG now) const {
        Stats s{};
        s.key=key;
        s.tick=now;
        if(total<=Warmup) return s;
        s.count=(std::min)(total-Warmup,Window);
        auto sorted=values;
        std::sort(sorted.begin(),sorted.begin()+s.count);
        for(unsigned i=0;i<s.count;++i) s.avg+=sorted[i];
        s.avg/=s.count;
        auto pct=[&](unsigned p){return sorted[(s.count*p+99)/100-1];};
        s.p50=pct(50); s.p95=pct(95); s.p99=pct(99);
        return s;
    }
};

// One NgxEval command allocator is reused only after its own fence. The same
// lifetime covers the two queries and 16 bytes of readback. No extra queue wait.
class Timer {
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    UINT64 hz=0, pending=0;
    bool attempted=false, enabled=false, started=false, ended=false;
    Key key{};
    Samples samples;
    ULONGLONG last=0;
    std::mutex lock;
    Stats published{};
    void publish(Stats s){std::lock_guard guard(lock); published=s;}
    bool init(ID3D12Device* dev,ID3D12CommandQueue* q){
        attempted=true;
        if(!dev || !q || FAILED(q->GetTimestampFrequency(&hz)) || !hz) return false;
        D3D12_QUERY_HEAP_DESC desc{};
        desc.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        desc.Count=2;
        if(FAILED(dev->CreateQueryHeap(&desc,IID_PPV_ARGS(&queries)))) return false;
        D3D12_HEAP_PROPERTIES props{};
        props.Type=D3D12_HEAP_TYPE_READBACK;
        props.CreationNodeMask=props.VisibleNodeMask=1;
        D3D12_RESOURCE_DESC buf{};
        buf.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width=sizeof(UINT64)*2;
        buf.Height=buf.DepthOrArraySize=buf.MipLevels=buf.SampleDesc.Count=1;
        buf.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&buf,
                         D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)));
    }
public:
    // Only the HUD and menu read this snapshot. All other methods are worker-only.
    Stats snapshot(){
        std::lock_guard guard(lock);
        if(GetTickCount64()-published.tick>1000) return {};
        return published;
    }
    void clear(){
        samples={}; last=0; publish({});
    }
    // Called after ResetNgxBatch's existing wait. Never overwrite pending data.
    bool collect(ID3D12Fence* fence){
        if(!pending) return false;
        const UINT64 done=fence ? fence->GetCompletedValue() : 0;
        if(done==UINT64_MAX || done<pending) return false;
        pending=0;
        D3D12_RANGE range{0,sizeof(UINT64)*2},none{0,0};
        void* data=nullptr;
        if(FAILED(readback->Map(0,&range,&data))) {clear();return false;}
        UINT64 ticks[2];
        memcpy(ticks,data,sizeof ticks);
        readback->Unmap(0,&none);
        if(ticks[1]<=ticks[0]) return false;
        const auto now=GetTickCount64();
        if(last && now-last>1000) clear();
        last=now;
        samples.add(double(ticks[1]-ticks[0])*1000.0/double(hz));
        if(samples.total<=Warmup || samples.total==Warmup+1 || (samples.total-Warmup)%8==0)
            publish(samples.summarize(key,now));
        return samples.total>Warmup && (samples.total-Warmup)%Window==0;
    }
    bool arm(ID3D12Device* dev,ID3D12CommandQueue* queue,const Key& next){
        enabled=started=ended=false;
        if(pending) return false;
        if(!attempted && !init(dev,queue)) return false;
        if(!readback) return false;
        if(!(key==next)){clear(); key=next;}
        enabled=true;
        return true;
    }
    void off(){
        enabled=started=ended=false;
        if(last) clear();
    }
    void begin(ID3D12GraphicsCommandList* cl){
        if(!enabled || !cl) return;
        cl->EndQuery(queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
        started=true;
    }
    void end(ID3D12GraphicsCommandList* cl){
        if(!started) return;
        cl->EndQuery(queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
        ended=true;
    }
    bool resolve(ID3D12GraphicsCommandList* cl,bool produced){
        const bool valid=ended && produced;
        if(valid) cl->ResolveQueryData(queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,readback.Get(),0);
        enabled=started=ended=false;
        return valid;
    }
    void submitted(UINT64 fenceValue){pending=fenceValue;}
};
inline Timer eval;
} // namespace NrGpuTiming
