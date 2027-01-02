#include "ngx_nvidia_backend.h"
#include "f5_engine/f5_engine_adapter.h"
#include "nr_r3_trace.h"
#include <cstdio>
#include "nr_ngx_param.h"
#include "nr_real_nvapi.h"
#include <stdexcept>
namespace NvidiaNR {
namespace fs=std::filesystem;
// NO1950/Neural-coprocessor V45/V46: the worker needs a separate image
// even when Streamline has already bound the game's copy to the render GPU.
static HMODULE loadPrivateModel(const fs::path& path, void (*trace)(const char*)){
    auto describe=[&](HMODULE mod,const char* label){
        std::wstring buf(32768,L'\0');
        DWORD n=GetModuleFileNameW(mod,buf.data(),DWORD(buf.size()));
        if(!n || n>=buf.size()) throw std::runtime_error("Cannot identify NR module");
        buf.resize(n);
        fs::path actual(buf);
        if(trace){
            auto utf8=actual.u8string();
            char prefix[100];
            sprintf_s(prefix,"NR-private1 %s module=%p path=",label,(void*)mod);
            trace((std::string(prefix)+reinterpret_cast<const char*>(utf8.c_str())).c_str());
        }
        return actual;
    };
    if(!path.is_absolute()) throw std::runtime_error("Expected absolute NR path");
    HMODULE resident=GetModuleHandleW(path.filename().c_str());
    if(resident && fs::equivalent(describe(resident,"resident"),path))
        throw std::runtime_error("Private NR image already occupied");
    if(GetModuleHandleW(path.c_str())) throw std::runtime_error("Private NR path already loaded");
    // Match the forwarder's absolute path and search mode. Keep a process
    // reference so its later LoadLibraryEx and NVAPI tracking use this image.
    HMODULE own=LoadLibraryExW(path.c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
    if(!own) throw std::system_error(GetLastError(),std::system_category(),"Private NR LoadLibraryEx");
    try{
        auto actual=describe(own,"worker");
        if(own==resident || !fs::equivalent(actual,path) || GetModuleHandleW(path.c_str())!=own)
            throw std::runtime_error("Private NR isolation failed");
    }catch(...){ FreeLibrary(own); throw; }
    return own;
}
static HMODULE load(const fs::path& p){
    if(!p.is_absolute() || !fs::is_regular_file(p)) throw std::runtime_error("Missing "+p.string());
    if(GetModuleHandleW(p.filename().c_str())) throw std::runtime_error("Module already in use");
    auto mod=LoadLibraryExW(p.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!mod) throw std::system_error(GetLastError(),std::system_category(),"LoadLibraryEx");
    wchar_t name[32768]{};
    if(!GetModuleFileNameW(mod,name,32768) || !fs::equivalent(p,name)) throw std::runtime_error("Module path conflict");
    printf("module=%ls\n",name);
    return mod;
}
template<class T> static void resolve(HMODULE mod,const char* name,T& result){
    auto ptr=GetProcAddress(mod,name);
    if(!ptr) throw std::runtime_error(std::string("Missing export: ")+name);
    static_assert(sizeof(result)==sizeof(ptr));
    memcpy(&result,&ptr,sizeof(ptr));
}
static void check(int rc,const char* stage){
    if(rc!=1){
        printf("%s NGX=0x%08X\n",stage,unsigned(rc));
        char msg[192]; sprintf_s(msg,"%s NGX=0x%08X",stage,unsigned(rc)); throw std::runtime_error(msg);
    }
}
static void* initCore(ID3D12Device* dev,const fs::path& data){
    fs::create_directories(data);
    void* caps=nullptr;
    fs::path path;
    wchar_t dir[32768]{};
    DWORD bytes=sizeof(dir);
    if(RegGetValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",L"FullPath",
                    RRF_RT_REG_SZ,nullptr,dir,&bytes)==ERROR_SUCCESS)
        path=fs::path(dir)/L"_nvngx.dll";
    if(!fs::is_regular_file(path)){
        if(!GetSystemDirectoryW(dir,32768)) throw std::runtime_error("System directory unavailable");
        path=fs::path(dir)/L"_nvngx.dll";
    }
    auto core=load(path);
    int (*init)(unsigned long long,const wchar_t*,ID3D12Device*,unsigned,const void*);
    int (*get)(void**);
    resolve(core,"NVSDK_NGX_D3D12_Init_Ext",init);
    resolve(core,"NVSDK_NGX_D3D12_GetCapabilityParameters",get);
    check(init(0x24480451ull,data.c_str(),dev,0x15,nullptr),"Init_Ext");
    check(get(&caps),"GetCapabilityParameters");
    if(!caps) throw std::runtime_error("Null capabilities");
    return caps;
}
void* initializeProbeRenderDevice(ID3D12Device* dev,fs::path cache){
    auto block=static_cast<NgxParam*>(initCore(dev,fs::absolute(cache)));
    block->Set("DLSSNR.Intensity",0.8125f);
    return block;
}
bool verifyProbeRenderParams(void* params){
    float marker=0;
    return static_cast<NgxParam*>(params)->Get("DLSSNR.Intensity",&marker)==1 && marker==0.8125f;
}
int discoverFloatSlot(HMODULE fw,void* caps){
    int floatSlot=-1;
    // Use the typed SDK-compatible getter. MSVC overload ordering differs from declaration order.
    void (*probe)(void*,const char*,float,int);
    void (*selectSlot)(int);
    resolve(fw,"dlssnr_call_probe_float",probe);
    resolve(fw,"dlssnr_call_set_float_slot",selectSlot);
    constexpr char key[]="DLSSNR.2RadeonNR.FloatProbe";
    for(int slot:{1,2,5,6,7,4,3,0}){
        bool valid=true;
        for(float expected:{0.375f,-0.625f}){
            float value=0;
            probe(caps,key,expected,slot);
            if(static_cast<NgxParam*>(caps)->Get(key,&value)!=1 || value!=expected){
                valid=false;
                break;
            }
        }
        if(valid){
            selectSlot(slot);
            floatSlot=slot;
            printf("NGX float slot=%d roundtrip=OK\n",slot);
            break;
        }
    }
    if(floatSlot<0) throw std::runtime_error("NGX float roundtrip failed");
    return floatSlot;
}
void Session::bind(ID3D12Device* device,fs::path runtime,fs::path cache){
    if(dev || !device) throw std::runtime_error("Invalid device or session already bound");
    dev=device;
    data=fs::absolute(cache);
    fs::create_directories(data);
    RealNvapi::Ensure(data,trace);
    RealNvapi::Scope realNvapiScope;
    auto root=fs::canonical(runtime);
    model=root/L"nvngx_dlssnr.dll";
    if(!fs::is_regular_file(model)) throw std::runtime_error("Missing nvngx_dlssnr.dll");
    auto fw=load(root/L"nvngx.dll_dlssnr.dll");
    RealNvapi::TrackModule(fw);
    resolve(fw,"dlssnr_call_create",create);
    resolve(fw,"dlssnr_call_evaluate_v2",eval);
    resolve(fw,"dlssnr_call_release",release);
    resolve(fw,"dlssnr_call_error",error);
    resolve(fw,"dlssnr_call_last_init",lastInit);
    resolve(fw,"dlssnr_call_last_create",lastCreate);
    if(GetModuleHandleW(L"_nvngx.dll")){
        // The render device owns the capability block. Do not overwrite its keys
        // or reinitialize/shut down an already active core from the worker.
        HMODULE core=nullptr;
        if(!GetModuleHandleExW(0,L"_nvngx.dll",&core)) throw std::runtime_error("Lost NGX core");
        adoptedCore=core;
        RealNvapi::TrackModule(core);
        int (*allocate)(void**);
        resolve(core,"NVSDK_NGX_D3D12_AllocateParameters",allocate);
        check(allocate(&caps),"AllocateParameters");
        if(!caps) throw std::runtime_error("Empty private block");
        puts("NGX adopted existing core with private parameters");
    }else{
        caps=initCore(dev,data);
        RealNvapi::TrackModule(GetModuleHandleW(L"_nvngx.dll"));
    }
    floatSlot=discoverFloatSlot(fw,caps);
    RealNvapi::TrackModule(loadPrivateModel(model,trace));
    try{
        void* driverQuery=nullptr;
        if(auto nvapi=RealNvapi::RealNvapiHandle())
            driverQuery=reinterpret_cast<void*>(GetProcAddress(nvapi,"nvapi_QueryInterface"));
        const DlssNr::EngineRouter::Forwarder forwarder{create,eval,release,error};
        f5=F5Engine::Route::Open(root,root.parent_path()/L"2radeonnr.backend.ini",dev,forwarder,
                                 hasDualModels(model),driverQuery,trace,&RealNvapi::TrackModule);
    }catch(const std::exception& e){
        f5=nullptr;
        if(trace) trace((std::string("F5 optional path disabled: ")+e.what()).c_str());
    }
    if(trace){
        const auto luid=dev->GetAdapterLuid();
        char msg[100];
        sprintf_s(msg,"NR-private1 ready worker LUID=%08X:%08X",unsigned(luid.HighPart),unsigned(luid.LowPart));
        trace(msg);
    }
    puts("NGX parameters ready");
}
// Inspect resources without executing the model or keeping a loader reference.
// Expose experimental switching only for the known SF 310.9.16 resource layout.
bool hasDualModels(const fs::path& file){
    HMODULE data=LoadLibraryExW(file.c_str(),nullptr,LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE|LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if(!data) return false;
    auto size=[&](const wchar_t* name){
        auto r=FindResourceW(data,name,MAKEINTRESOURCEW(10));
        return r ? SizeofResource(data,r) : 0ul;
    };
    const bool both=size(L"WEIGHTS_HT")==147695410 && size(L"WEIGHTS_CC_SMALL_FP8")==113893343;
    FreeLibrary(data);
    return both;
}
Feature Session::make(Cmd cmd,U w,U h,Controls c,ModelPreset preset){
    if(!caps) throw std::runtime_error("NGX not bound");
    RealNvapi::Scope realNvapiScope;
    auto attempt=[&](){
        NrR3::log("nv.create.begin net=%ux%u",w,h);
        auto hnd=create(model.c_str(),data.c_str(),dev,cmd,caps,w,h,int(preset),c.intensity,c.style,c.structure,c.tone,c.skin,c.mask,0);
        if(trace){
            char msg[180];
            sprintf_s(msg,"NR %ux%u snippetInit=0x%08X lastCreate=0x%08X handle=%d",w,h,unsigned(*lastInit),unsigned(*lastCreate),int(hnd!=nullptr));
            trace(msg);
        }
        return hnd;
    };
    const bool eligible=firstAttempt && amdRender && adoptedCore;
    firstAttempt=false;
    auto handle=attempt();
    if(eligible && !handle && *lastInit!=1 && error() && !strcmp(error(),"model initialization failed")){
        int (*get)(void**);
        resolve(adoptedCore,"NVSDK_NGX_D3D12_GetCapabilityParameters",get);
        void* existing=nullptr;
        const auto status=unsigned(get(&existing));
        char msg[160];
        sprintf_s(msg,"AMD render: preloaded NGX GetCapabilityParameters=0x%08X",status);
        if(trace) trace(msg);
        if(status==0xBAD00007u && !existing){
            int (*init)(unsigned long long,const wchar_t*,ID3D12Device*,unsigned,const void*);
            resolve(adoptedCore,"NVSDK_NGX_D3D12_Init_Ext",init);
            check(init(0x24480451ull,data.c_str(),dev,0x15,nullptr),"worker Init_Ext");
            void* fresh=nullptr;
            check(get(&fresh),"worker GetCapabilityParameters");
            if(!fresh) throw std::runtime_error("Empty worker capabilities");
            caps=fresh;
            if(trace) trace("worker Init_Ext OK: retry snippet once");
            handle=attempt();
        }
    }
    NrR3::log("nv.create.end handle=%p net=%ux%u rc=%x",handle,w,h,unsigned(*lastCreate));
    printf("create %ux%u init=%08X create=%08X\n",w,h,unsigned(*lastInit),unsigned(*lastCreate));
    if(!handle || *lastCreate!=1){
        const char* msg=error();
        throw std::runtime_error(msg && *msg ? msg : "Feature 18 create failed");
    }
    float value=-999;
    const int rc=static_cast<NgxParam*>(caps)->Get("DLSSNR.Intensity",&value);
    printf("intensity requested=%f get=%08X actual=%f\n",c.intensity,unsigned(rc),value);
    return {handle,w,h,c,preset};
}
Feature Session::makeCandidate(Cmd cmd,U workW,U workH,U capacityW,U capacityH,Controls c,ModelPreset preset){
    if(!f5) return make(cmd,capacityW,capacityH,c,preset);
    if(!caps) throw std::runtime_error("NGX not bound");
    RealNvapi::Scope realNvapiScope;
    U createdW=0,createdH=0;
    NrR3::log("nv.f5.create.begin work=%ux%u capacity=%ux%u",workW,workH,capacityW,capacityH);
    auto handle=f5->Create(model.c_str(),data.c_str(),dev,cmd,caps,workW,workH,int(preset),
                           c.intensity,c.style,c.structure,c.tone,c.skin,c.mask,0,
                           capacityW,capacityH,createdW,createdH);
    if(!handle){
        const auto msg=f5->LastError();
        throw std::runtime_error(msg.empty()?"F5 and forwarder create failed":msg);
    }
    const bool engine=f5->Owns(handle);
    const bool createOk=engine || *lastCreate==1;
    NrR3::log("nv.f5.create.end handle=%p engine=%d created=%ux%u rc=%x",handle,int(engine),createdW,createdH,unsigned(*lastCreate));
    return {handle,createdW,createdH,c,preset,0,0,createOk,f5->ConfigGen()};
}
bool Session::standalone(const Feature& f){
    return f5 && f.handle && f5->Owns(f.handle);
}
bool Session::routeStandalone(int preset){
    return f5 && f5->PassRunsOnEngine(unsigned(preset));
}
bool Session::hasPendingF5Switch() const {
    return f5 && f5->HasPendingSwitch();
}
bool Session::hasLiveF5Features() const {
    return f5 && f5->HasLiveEngineFeatures();
}
bool Session::applyPendingF5Switch() {
    return f5 && f5->ApplyPendingOnWorker();
}
std::uint64_t Session::f5ConfigGen() const {
    return f5 ? f5->ConfigGen() : 0;
}
bool Session::canRecord(const Feature& f,U w,U h) const {
    if(!f.handle || !f.createOk || !w || !h) return false;
    if(f5 && f5->Owns(f.handle)) return w==f.w && h==f.h;
    return w<=f.w && h<=f.h;
}
void Session::record(Cmd cmd,const Feature& f,Res color,Res motion,Res depth,Res output,bool reset,bool inverted,float sx,float sy){
    RealNvapi::Scope realNvapiScope;
    const bool fixed=!f.workW && !f.workH;
    const U w=fixed?f.w:f.workW, h=fixed?f.h:f.workH;
    if(!f.createOk) throw std::runtime_error("Feature 18 create failed");
    if(f5 && f5->Owns(f.handle)){
        if(w!=f.w || h!=f.h) throw std::runtime_error("F5 evaluation size differs from feature size");
    }else if(!w || !h || w>f.w || h>f.h) throw std::runtime_error("NR evaluation outside feature capacity");
    const auto& c=f.controls;
    if(f5){
        const int rc=f5->Evaluate(cmd,f.handle,caps,color,depth,motion,output,w,h,w,h,w,h,0,0,0,0,
                                  inverted,reset,c.intensity,c.style,c.structure,c.tone,c.skin,c.mask,sx,sy);
        if(rc!=1){
            const auto msg=f5->LastError();
            throw std::runtime_error(msg.empty()?"F5 or forwarder evaluate failed":msg);
        }
        return;
    }
    int rc=eval(cmd,f.handle,caps,color,depth,motion,output,w,h,w,h,w,h,0,0,0,0,inverted,reset,
                c.intensity,c.style,c.structure,c.tone,c.skin,c.mask,sx,sy);
    if(rc!=1 && error()) printf("Forwarder: %s\n",error());
    check(rc,"Evaluate");
}
void Session::retire(Feature& f){
    RealNvapi::Scope realNvapiScope;
    if(f.handle) {
        NrR3::log("nv.release.begin handle=%p net=%ux%u",f.handle,f.w,f.h);
        if(f5) f5->Release(f.handle);
        else release(f.handle);
        NrR3::log("nv.release.end");
    }
    f={};
}
void Session::collect(){
    if(f5) f5->Collect();
}
}
