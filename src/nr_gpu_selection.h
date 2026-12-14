#pragma once
#include "nr_backend_config.h"
#include "nr_identity.h"
#include <dxgi1_6.h>
#include <dxcore.h>
#include <wrl/client.h>
#include <bit>
#include <charconv>
#include <fstream>
#include <tuple>
#include <vector>
#include <algorithm>
#include <string>
#include <cstdio>

namespace NrGpu {
using Microsoft::WRL::ComPtr;
inline bool same(LUID a,LUID b) { return a.LowPart==b.LowPart && a.HighPart==b.HighPart; }
struct Card {
    ComPtr<IDXCoreAdapter> adapter;
    LUID luid{};
    DXCoreHardwareID id{};
    NrIdentity::BusAddr bus{};
    UINT64 memory{};
    bool discrete{};
};
struct Pin {
    enum Type { None, Device, Subsystem, Index, Id, Bus, Bad } type=None;
    unsigned a{},b{},c{};
    bool accepts(const Card& x) const {
        switch(type){
        case None: return true;
        case Device: return x.id.deviceID==a;
        case Subsystem: return x.id.subSysID==a;
        case Id: return unsigned(x.luid.HighPart)==a && x.luid.LowPart==b;
        case Bus: return x.bus.known && x.bus.pci && x.bus.bus==a && x.bus.device==b && x.bus.function==c;
        default: return false;
        }
    }
};
inline Pin parsePin(std::istream& in){
    Pin p;
    std::string line;
    while(std::getline(in,line)){
        if(line.starts_with("\xEF\xBB\xBF")) line.erase(0,3);
        line.erase(0,line.find_first_not_of(" \t"));
        line.erase(line.find_last_not_of(" \t\r")+1);
        if(line.empty() || line[0]=='#' || line[0]==';') continue;
        if(_strnicmp(line.c_str(),"nr=",3)!=0) continue;
        if(p.type!=Pin::None) return {Pin::Bad};
        std::string_view v(line);
        v.remove_prefix(3);
        auto key=[&](const char* k){
            size_t len=strlen(k);
            if(v.size()<len || _strnicmp(v.data(),k,len)) return false;
            v.remove_prefix(len);
            return true;
        };
        auto number=[&](unsigned& n,int base){
            if(base==16 && (v.starts_with("0x") || v.starts_with("0X"))) v.remove_prefix(2);
            auto r=std::from_chars(v.data(),v.data()+v.size(),n,base);
            if(r.ec!=std::errc()) return false;
            v.remove_prefix(r.ptr-v.data());
            return true;
        };
        if(key("luid:") && number(p.a,16) && key(":") && number(p.b,16)) p.type=Pin::Id;
        else if(key("bus:") && number(p.a,10) && key(":") && number(p.b,10) && key(":") && number(p.c,10)
                && p.a<=255 && p.b<=31 && p.c<=7) p.type=Pin::Bus;
        else if(key("idx:") && number(p.a,10)) p.type=Pin::Index;
        else if(key("dev:") && number(p.a,16) && p.a) p.type=Pin::Device;
        else if(key("sub:") && number(p.a,16) && p.a) p.type=Pin::Subsystem;
        else return {Pin::Bad};
        if(!v.empty()) return {Pin::Bad};
    }
    return in.bad() ? Pin{Pin::Bad} : p;
}
inline Pin readPin(){
    auto file=NrBackend::root()/L"xess_proxy.gpu.txt";
    std::ifstream in(file);
    if(!in){
        std::error_code error;
        bool exists=std::filesystem::exists(file,error);
        return (exists || error) ? Pin{Pin::Bad} : Pin{};
    }
    return parsePin(in);
}
// DX12 diagnostic build only. Log the original calls, never retry a failed lookup.
#if defined(NR_GPU_DIAGNOSTICS) && defined(TWO_RADEON_NR_ASI_BUILD)
#define NR_PICK_LOG(...) ::Log("[GPU-D1] " __VA_ARGS__)
inline HRESULT traceResult(const char* stage,HRESULT hr){
    NR_PICK_LOG("%s hr=0x%08X",stage,unsigned(hr));
    return hr;
}
#define NR_PICK_HR(name,expr) traceResult(name,(expr))
inline void traceBus(const char* stage,LUID id, NrIdentity::BusAddr b){
    NR_PICK_LOG("%s LUID=%08X:%08X pci=%s bus=%u:%u:%u",stage,unsigned(id.HighPart),id.LowPart,
        !b.known?"unknown":b.pci?"valid":"invalid",b.bus,b.device,b.function);
}
#else
#define NR_PICK_LOG(...) ((void)0)
#define NR_PICK_HR(name,expr) (expr)
#endif
inline bool describe(IDXCoreAdapter* adapter,Card& out){
    bool physical=false,integrated=false;
#if defined(NR_GPU_DIAGNOSTICS) && defined(TWO_RADEON_NR_ASI_BUILD)
    if(!adapter){ NR_PICK_LOG("null adapter"); return false; }
    auto hw=NR_PICK_HR("IsHardware",adapter->GetProperty(DXCoreAdapterProperty::IsHardware,&physical));
    NR_PICK_LOG("hardware=%d",int(physical));
    if(FAILED(hw) || !physical ||
#else
    if(!adapter || FAILED(NR_PICK_HR("IsHardware",adapter->GetProperty(DXCoreAdapterProperty::IsHardware,&physical))) || !physical ||
#endif
       FAILED(NR_PICK_HR("InstanceLuid",adapter->GetProperty(DXCoreAdapterProperty::InstanceLuid,&out.luid))) ||
       FAILED(NR_PICK_HR("HardwareID",adapter->GetProperty(DXCoreAdapterProperty::HardwareID,&out.id)))) return false;
    out.adapter=adapter;
    adapter->GetProperty(DXCoreAdapterProperty::DedicatedAdapterMemory,&out.memory);
    out.discrete=SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::IsIntegrated,&integrated)) ? !integrated : out.memory!=0;
    out.bus=NrIdentity::queryBus(out.luid);
#if defined(NR_GPU_DIAGNOSTICS) && defined(TWO_RADEON_NR_ASI_BUILD)
    traceBus("DXCore",out.luid,out.bus);
    NR_PICK_LOG("core id=%04X:%04X sub=%08X discrete=%d vramMB=%llu",out.id.vendorID,out.id.deviceID,
                out.id.subSysID,int(out.discrete),out.memory>>20);
#endif
    return true;
}
inline bool eligible(NrBackend::Choice mode,const Card& render,const Card& c,const Pin& pin){
    if(!NrBackend::matches(mode,c.id.vendorID,render.luid,c.luid) || !pin.accepts(c)) return false;
    if(c.bus.known && !c.bus.pci) return false;
    if(render.bus.pci && c.bus.pci && render.bus.bus==c.bus.bus &&
       render.bus.device==c.bus.device && render.bus.function==c.bus.function) return false;
    return true;
}
inline auto rank(const Card& c){
    return std::tuple{c.discrete, c.bus.pci, c.memory};
}
// GPU-F1: only resolve the observed non-PCI alias, never replace the game's device.
inline const Card* physicalRender(const DXGI_ADAPTER_DESC1& alias,const NrIdentity::BusAddr& bus,
                                  const std::vector<Card>& inventory) {
    if(!bus.known || bus.pci || bus.bus!=0xffffffffu || bus.device!=0xffffu || bus.function!=0xffffu ||
       (alias.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE|DXGI_ADAPTER_FLAG_REMOTE)) ||
       (alias.VendorId!=0x1002 && alias.VendorId!=0x10de) || !alias.DeviceId || !alias.SubSysId)
        return nullptr;
    const Card* match=nullptr;
    for(const Card& c:inventory){
        if(same(c.luid,alias.AdapterLuid)) return nullptr;
        if(c.id.vendorID!=alias.VendorId || c.id.deviceID!=alias.DeviceId ||
           c.id.subSysID!=alias.SubSysId) continue;
        if(c.bus.known && !c.bus.pci) continue;
        if(!c.bus.known || !c.bus.pci || match) return nullptr;
        match=&c;
    }
    return match;
}
struct Options {
    Card render;
    std::vector<Card> cards;
    Pin pin;
    const char* error=nullptr;
};
inline Options enumerate(LUID renderId,const std::vector<LUID>* visible=nullptr,IDXGIFactory1* dxgi=nullptr){
    Options result;
#if defined(NR_GPU_DIAGNOSTICS) && defined(TWO_RADEON_NR_ASI_BUILD)
    traceBus("render",renderId,NrIdentity::queryBus(renderId));
#endif
    auto fail=[&](const char* why){ NR_PICK_LOG("STOP %s",why); result.cards.clear(); result.error=why; return result; };
    const auto mode=NrBackend::requested();
    if(mode==NrBackend::Choice::Invalid) return fail("invalid Backend");
    Pin& pin=result.pin;
    pin=readPin();
    NR_PICK_LOG("mode=%d (legacy/AMD/NVIDIA/Auto=0/1/2/3) pin=%d a=%08X b=%08X c=%08X",
                int(mode),int(pin.type),pin.a,pin.b,pin.c);
    if(pin.type==Pin::Bad) return fail("invalid GPU binding");
    using FactoryFn=HRESULT(WINAPI*)(REFIID,void**);
    static HMODULE lib=LoadLibraryExW(L"dxcore.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto create=lib ? std::bit_cast<FactoryFn>(GetProcAddress(lib,"DXCoreCreateAdapterFactory")) : nullptr;
    ComPtr<IDXCoreAdapterFactory> factory;
    if(!create || FAILED(NR_PICK_HR("DXCore factory",create(IID_PPV_ARGS(&factory))))) return fail("DXCore unavailable");
    HRESULT renderHr=E_FAIL;
    auto lookup=[&](LUID id,Card& c,HRESULT* status=nullptr){
        ComPtr<IDXCoreAdapter> a;
        NR_PICK_LOG("lookup %08X:%08X",unsigned(id.HighPart),id.LowPart);
        const HRESULT hr=NR_PICK_HR("GetAdapterByLuid",factory->GetAdapterByLuid(id,IID_PPV_ARGS(&a)));
        if(status) *status=hr;
        if(FAILED(hr) || !describe(a.Get(),c))
            return false;
        NR_PICK_LOG("sameLuid=%d",int(same(c.luid,id)));
        return same(c.luid,id);
    };
    const bool renderOk=lookup(renderId,result.render,&renderHr);
    NR_PICK_LOG("GPU-F1 renderVerified=%d",int(renderOk));
#if defined(TWO_RADEON_NR_ASI_BUILD) && !defined(TWO_RADEON_NR_VULKAN_WORKER)
    const bool tryAlias=!renderOk && renderHr==E_INVALIDARG && !visible && !dxgi;
#else
    constexpr bool tryAlias=false;
#endif
    if(!renderOk && !tryAlias) return fail("unverified render LUID");
    // DXGI identifies the exact game LUID. Only DXCore supplies the resolved hardware identity.
    DXGI_ADAPTER_DESC1 alias{};
    unsigned aliasCount=0;
    bool dxgiComplete=false, graphicsComplete=false;
    std::vector<LUID> graphics;
    ComPtr<IDXGIFactory1> local;
    if(!dxgi && SUCCEEDED(NR_PICK_HR("DXGI factory",CreateDXGIFactory1(IID_PPV_ARGS(&local))))) dxgi=local.Get();
    std::vector<Card> all;
    auto add=[&](const Card& c){
        for(const auto& old:all) if(same(old.luid,c.luid)){ NR_PICK_LOG("duplicate LUID"); return; }
        all.push_back(c);
    };
    for(UINT i=0;dxgi;++i){
        ComPtr<IDXGIAdapter1> a;
        const HRESULT enumHr=dxgi->EnumAdapters1(i,&a);
        if(enumHr!=S_OK){ dxgiComplete=enumHr==DXGI_ERROR_NOT_FOUND; break; }
        DXGI_ADAPTER_DESC1 d{};
        if(FAILED(NR_PICK_HR("GetDesc1",a->GetDesc1(&d)))) continue;
#if defined(NR_GPU_DIAGNOSTICS) && defined(TWO_RADEON_NR_ASI_BUILD)
        NR_PICK_LOG("DXGI[%u] id=%04X:%04X sub=%08X flags=%X sameRenderLuid=%d",i,d.VendorId,d.DeviceId,
                    d.SubSysId,d.Flags,int(same(d.AdapterLuid,renderId)));
        traceBus("DXGI",d.AdapterLuid,NrIdentity::queryBus(d.AdapterLuid));
#endif
        if(tryAlias && same(d.AdapterLuid,renderId)){ alias=d; ++aliasCount; }
        if(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if(pin.type==Pin::Index && pin.a==i) pin={Pin::Id,unsigned(d.AdapterLuid.HighPart),d.AdapterLuid.LowPart};
        Card c;
        if(lookup(d.AdapterLuid,c)) add(c);
    }
    if(pin.type==Pin::Index) return fail("DXGI index unavailable");
    const GUID attr=DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS;
    ComPtr<IDXCoreAdapterList> list;
    if(SUCCEEDED(NR_PICK_HR("graphics list",factory->CreateAdapterList(1,&attr,IID_PPV_ARGS(&list))))){
        graphicsComplete=true;
        for(UINT i=0;i<list->GetAdapterCount();++i){
            ComPtr<IDXCoreAdapter> a;
            Card c;
            NR_PICK_LOG("graphics[%u]",i);
            if(FAILED(NR_PICK_HR("GetAdapter",list->GetAdapter(i,IID_PPV_ARGS(&a)))) || !a){
                graphicsComplete=false;
                continue;
            }
            if(!describe(a.Get(),c)){
                bool hw=false;
                if(tryAlias && (FAILED(a->GetProperty(DXCoreAdapterProperty::IsHardware,&hw)) || hw))
                    graphicsComplete=false;
                continue;
            }
            if(tryAlias) graphics.push_back(c.luid);
            add(c);
        }
    }
    NR_PICK_LOG("inventory complete unique=%zu",all.size());
    auto inGraphics=[&](LUID id){
        return std::any_of(graphics.begin(),graphics.end(),[&](LUID g){return same(g,id);});
    };
    if(tryAlias){
        if(!dxgiComplete || !graphicsComplete || aliasCount!=1 || !list || list->IsStale())
            return fail("unverified render LUID");
        // Under OptiScaler Spoofing.Dxgi=auto/true, DXGI GetDesc1 spoofs AMD VendorId/DeviceId
        // to NVIDIA RTX 4090 (10DE:2684). Restore true kernel WDDM IDs so alias matching against
        // DXCore's real hardware inventory succeeds even when DXGI spoofing is active.
        const auto trueIds = NrIdentity::queryDeviceIds(renderId);
        if(trueIds.known){
            alias.VendorId = trueIds.vendorId;
            alias.DeviceId = trueIds.deviceId;
            if(trueIds.subSysId) alias.SubSysId = trueIds.subSysId;
            NR_PICK_LOG("GPU-F1 kernel IDs for alias %08X:%08X -> %04X:%04X sub=%08X",
                        unsigned(renderId.HighPart),renderId.LowPart,
                        alias.VendorId,alias.DeviceId,alias.SubSysId);
        }
        const Card* mapped=physicalRender(alias,NrIdentity::queryBus(renderId),all);
        if(!mapped || !inGraphics(mapped->luid)) return fail("render alias missing or ambiguous");
        result.render=*mapped;
        NR_PICK_LOG("GPU-F1 mapped render %08X:%08X -> %08X:%08X PCI=%u:%u:%u",
                    unsigned(renderId.HighPart),renderId.LowPart,unsigned(mapped->luid.HighPart),mapped->luid.LowPart,
                    mapped->bus.bus,mapped->bus.device,mapped->bus.function);
    }
    for(const auto& c:all){
        if(tryAlias && (same(c.luid,renderId) || !c.bus.known || !c.bus.pci || !inGraphics(c.luid))){
            NR_PICK_LOG("GPU-F1 rejected unverified worker %08X:%08X",unsigned(c.luid.HighPart),c.luid.LowPart);
            continue;
        }
        NR_PICK_LOG("candidate %08X:%08X sameRender=%d vendorAndLuidOK=%d pinOK=%d eligible=%d",
            unsigned(c.luid.HighPart),c.luid.LowPart,int(same(c.luid,result.render.luid)),
            int(NrBackend::matches(mode,c.id.vendorID,result.render.luid,c.luid)),int(pin.accepts(c)),
            int(eligible(mode,result.render,c,pin)));
        if(!eligible(mode,result.render,c,pin)) continue;
        if(visible && std::none_of(visible->begin(),visible->end(),[&](LUID id){return same(id,c.luid);})) continue;
        result.cards.push_back(c);
    }
    if(pin.type!=Pin::None && result.cards.size()!=1) return fail("GPU binding missing, ambiguous or rejected");
    if(result.cards.empty()) return fail("no verified distinct worker");
    std::stable_sort(result.cards.begin(),result.cards.end(),[](const Card& a,const Card& b){
        if(rank(a)!=rank(b)) return rank(a)>rank(b);
        return std::tie(a.luid.HighPart,a.luid.LowPart)<std::tie(b.luid.HighPart,b.luid.LowPart);
    });
    return result;
}
#undef NR_PICK_LOG
#undef NR_PICK_HR
} // namespace NrGpu
