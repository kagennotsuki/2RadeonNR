// Standalone verification process only. Install once before XeFG initialization.
// No observations are compiled into the plugin without NR_XEFG_TEST_BINDINGS.
#include "xefg/D3D12Vtables.h"
#include <map>
#include <string_view>

#include <dxcapi.h>
#include "xefg/shaders/XeFGSplatPadded.h"
namespace XeFgBindings {

static void Inspect(const void* bytes, size_t size, const char* label) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDxcCompiler3> compiler;
    ComPtr<IDxcResult> result;
    ComPtr<IDxcBlobUtf8> output;
    DxcBuffer data{bytes,size,0};
    if (FAILED(DxcCreateInstance(CLSID_DxcCompiler,IID_PPV_ARGS(&compiler))) ||
        FAILED(compiler->Disassemble(&data,IID_PPV_ARGS(&result))) ||
        FAILED(result->GetOutput(DXC_OUT_DISASSEMBLY,IID_PPV_ARGS(&output),nullptr)) || !output) return;
    std::string_view str(output->GetStringPointer(),output->GetStringLength());
    printf("Track inspect %s group8=%d\n",label,int(str.find("NumThreads=(8,8,1)")!=str.npos));
    while (!str.empty()) {
        auto end=str.find('\n');
        auto line=str.substr(0,end);
        if (line.find("call ")!=line.npos) {
            auto at=line.find("@dx.op.");
            if(at!=line.npos) {
                auto op=line.substr(at+7);
                op=op.substr(0,op.find_first_of(".("));
                const auto index=line.find(", i32 ",at);
                const int kind=(op=="atomicBinOp" && index!=line.npos && index+6<line.size())
                    ? int(line[index+6]-'0') : -1;
                printf("Track op %s name=%.*s atomicKind=%d\n",label,int(op.size()),op.data(),kind);
            }
        }
        if(end==str.npos) break;
        str.remove_prefix(end+1);
    }
}

using Device = ID3D12Device;
using Queue = ID3D12CommandQueue;
using Resource = ID3D12Resource;
using Handle = D3D12_CPU_DESCRIPTOR_HANDLE;
using Type = D3D12_DESCRIPTOR_HEAP_TYPE;
static std::mutex guard;
static std::map<ID3D12PipelineState*, std::pair<size_t, uint64_t>> pipelines;
static UINT increment;
static constexpr GUID identity = {0xb03cfee7,0x4419,0x4931,{0x95,0x84,0x3d,0x52,0x1b,0xe7,0x25,0x44}};

void Pipeline(ID3D12PipelineState* pso, size_t size, uint64_t hash, const void* blob) {
    if (!increment) return;
    if (size==4004 && hash==0x93ba36c35641a467ULL) {
        static const bool once = [=] {
            Inspect(blob,size,"candidate");
            Inspect(XeFGSplatPadded,sizeof(XeFGSplatPadded),"padded");
            return true;
        }();
    }
    std::lock_guard lock(guard);
    pipelines[pso] = {size, hash};
    printf("Track pipeline pso=%p size=%zu hash=%016llx\n", pso, size, hash);
}

void Dispatch(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso,
              const NetworkPort::DispatchProbe& p, const char* layer, UINT x, UINT y, UINT z) {
    std::lock_guard lock(guard);
    const auto [size, hash] = pipelines[pso];
    printf("Track dispatch cycle=%llu first=%u pos=%u list=%p layer=%s size=%zu hash=%016llx xyz=%u,%u,%u\n",
           p.cycle, p.first, p.seen, list, layer, size, hash, x, y, z);
}

static unsigned Id(ID3D12Object* object) {
    if (!object) return 0;
    static unsigned serial = 0;
    unsigned value = 0, size = sizeof(value);
    if (FAILED(object->GetPrivateData(identity, &size, &value))) {
        value = ++serial;
        if (FAILED(object->SetPrivateData(identity, sizeof(value), &value))) return 0;
    }
    return value;
}

static void View(const char* type, Resource* resource, Handle dest) {
    std::lock_guard lock(guard);
    const auto desc = resource ? resource->GetDesc() : D3D12_RESOURCE_DESC{};
    const auto addr = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? resource->GetGPUVirtualAddress() : 0;
    printf("Track view type=%s cpu=%llu obj=%u resource=%p va=%llu width=%llu height=%u\n",
           type, dest.ptr, Id(resource), resource, addr, desc.Width, desc.Height);
}

static void (STDMETHODCALLTYPE *srv)(Device*,Resource*,const D3D12_SHADER_RESOURCE_VIEW_DESC*,Handle);
static void STDMETHODCALLTYPE Srv(Device* d, Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v, Handle h) {
    srv(d,r,v,h);
    View("srv",r,h);
}

static void (STDMETHODCALLTYPE *uav)(Device*,Resource*,Resource*,const D3D12_UNORDERED_ACCESS_VIEW_DESC*,Handle);
static void STDMETHODCALLTYPE Uav(Device* d, Resource* r, Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v, Handle h) {
    uav(d,r,counter,v,h);
    View("uav",r,h);
}

static HRESULT (STDMETHODCALLTYPE *heap)(Device*,const D3D12_DESCRIPTOR_HEAP_DESC*,REFIID,void**);
static HRESULT STDMETHODCALLTYPE Heap(Device* d,const D3D12_DESCRIPTOR_HEAP_DESC* desc,REFIID iid,void** result) {
    const auto hr = heap(d,desc,iid,result);
    if (SUCCEEDED(hr) && result && *result && desc->Type==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        auto* h = static_cast<ID3D12DescriptorHeap*>(*result);
        printf("Track heap cpu=%llu gpu=%llu count=%u stride=%u\n", h->GetCPUDescriptorHandleForHeapStart().ptr,
               h->GetGPUDescriptorHandleForHeapStart().ptr, desc->NumDescriptors,increment);
    }
    return hr;
}

static void (STDMETHODCALLTYPE *simple)(Device*,UINT,Handle,Handle,Type);
static void STDMETHODCALLTYPE Simple(Device* d,UINT n,Handle dst,Handle src,Type t) {
    simple(d,n,dst,src,t);
    if (t==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        printf("Track copy dst=%llu src=%llu count=%u\n",dst.ptr,src.ptr,n);
}

static void (STDMETHODCALLTYPE *copy)(Device*,UINT,const Handle*,const UINT*,UINT,const Handle*,const UINT*,Type);
static void STDMETHODCALLTYPE Copy(Device* d,UINT nd,const Handle* dst,const UINT* dn,UINT ns,const Handle* src,const UINT* sn,Type t) {
    copy(d,nd,dst,dn,ns,src,sn,t);
    if (t!=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
    UINT i=0,j=0,a=0,b=0;
    while (i<nd && j<ns) {
        const UINT left=(dn?dn[i]:1)-a, right=(sn?sn[j]:1)-b;
        const UINT n=(std::min)(left,right);
        if (n) printf("Track copy dst=%llu src=%llu count=%u\n",dst[i].ptr+a*increment,src[j].ptr+b*increment,n);
        a+=n;
        b+=n;
        if (left==n) { ++i; a=0; }
        if (right==n) { ++j; b=0; }
    }
}

static void (STDMETHODCALLTYPE *execute)(Queue*,UINT,ID3D12CommandList* const*);
static void STDMETHODCALLTYPE Execute(Queue* q,UINT n,ID3D12CommandList* const* lists) {
    for (UINT i=0;i<n;++i)
        printf("Track execute queue=%p list=%p tid=%lu\n",q,lists[i],GetCurrentThreadId());
    execute(q,n,lists);
}

using FenceFn=HRESULT (STDMETHODCALLTYPE *)(Queue*,ID3D12Fence*,UINT64);
static FenceFn signal,wait;
static HRESULT Fence(FenceFn fn,const char* action,Queue* q,ID3D12Fence* f,UINT64 value) {
    const HRESULT hr=fn(q,f,value);
    std::lock_guard lock(guard);
    printf("Track %s queue=%p fence=%u value=%llu hr=%ld tid=%lu\n",action,q,Id(f),value,hr,GetCurrentThreadId());
    return hr;
}
static HRESULT STDMETHODCALLTYPE Signal(Queue* q,ID3D12Fence* f,UINT64 v) { return Fence(signal,"signal",q,f,v); }
static HRESULT STDMETHODCALLTYPE Wait(Queue* q,ID3D12Fence* f,UINT64 v) { return Fence(wait,"wait",q,f,v); }

template<size_t N, class Fn>
static void Observe(void* object,const char* const (&names)[N],std::string_view name,Fn replacement,Fn& original) {
    auto table=*static_cast<void***>(object);
    size_t slot=0;
    while (slot<N && name!=names[slot]) ++slot;
    DWORD old=0;
    if (slot==N || !VirtualProtect(table+slot,sizeof(void*),PAGE_READWRITE,&old)) std::abort();
    original=reinterpret_cast<Fn>(table[slot]);
    table[slot]=reinterpret_cast<void*>(replacement);
    if (!VirtualProtect(table+slot,sizeof(void*),old,&old)) std::abort();
}

void Install(Device* d,Queue* q) {
    using namespace D3D12Vtables;
    increment=d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    printf("Track owner queue=%p stride=%u\n",q,increment);
    Observe(d,DeviceMethods,"CreateDescriptorHeap",Heap,heap);
    Observe(d,DeviceMethods,"CreateShaderResourceView",Srv,srv);
    Observe(d,DeviceMethods,"CreateUnorderedAccessView",Uav,uav);
    Observe(d,DeviceMethods,"CopyDescriptorsSimple",Simple,simple);
    Observe(d,DeviceMethods,"CopyDescriptors",Copy,copy);
    Observe(q,CommandQueueMethods,"ExecuteCommandLists",Execute,execute);
    Observe(q,CommandQueueMethods,"Signal",Signal,signal);
    Observe(q,CommandQueueMethods,"Wait",Wait,wait);
}
}
