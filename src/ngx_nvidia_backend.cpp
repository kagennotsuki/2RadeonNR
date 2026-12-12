#include "ngx_nvidia_backend.h"
#include <cstdio>
#include "nr_ngx_param.h"
#include <stdexcept>
namespace NvidiaNR {
namespace fs=std::filesystem;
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
    auto root=fs::canonical(runtime);
    model=root/L"nvngx_dlssnr.dll";
    if(!fs::is_regular_file(model)) throw std::runtime_error("Missing nvngx_dlssnr.dll");
    if(GetModuleHandleW(model.filename().c_str())) throw std::runtime_error("Existing NR module");
    auto fw=load(root/L"nvngx.dll_dlssnr.dll");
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
        int (*allocate)(void**);
        resolve(core,"NVSDK_NGX_D3D12_AllocateParameters",allocate);
        check(allocate(&caps),"AllocateParameters");
        if(!caps) throw std::runtime_error("Empty private block");
        puts("NGX adopted existing core with private parameters");
    }else{
        caps=initCore(dev,data);
    }
    floatSlot=discoverFloatSlot(fw,caps);
    puts("NGX parameters ready");
}
Feature Session::make(Cmd cmd,U w,U h,Controls c){
    if(!caps) throw std::runtime_error("NGX not bound");
    auto attempt=[&](){
        auto hnd=create(model.c_str(),data.c_str(),dev,cmd,caps,w,h,0,c.intensity,c.style,c.structure,c.tone,c.skin,c.mask,0);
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
    printf("create %ux%u init=%08X create=%08X\n",w,h,unsigned(*lastInit),unsigned(*lastCreate));
    if(!handle || *lastCreate!=1){
        const char* msg=error();
        throw std::runtime_error(msg && *msg ? msg : "Feature 18 create failed");
    }
    float value=-999;
    const int rc=static_cast<NgxParam*>(caps)->Get("DLSSNR.Intensity",&value);
    printf("intensity requested=%f get=%08X actual=%f\n",c.intensity,unsigned(rc),value);
    return {handle,w,h,c};
}
void Session::record(Cmd cmd,const Feature& f,Res color,Res motion,Res depth,Res output,bool reset,bool inverted,float sx,float sy){
    U w=f.w,h=f.h;
    const auto& c=f.controls;
    int rc=eval(cmd,f.handle,caps,color,depth,motion,output,w,h,w,h,w,h,0,0,0,0,inverted,reset,
                c.intensity,c.style,c.structure,c.tone,c.skin,c.mask,sx,sy);
    if(rc!=1 && error()) printf("Forwarder: %s\n",error());
    check(rc,"Evaluate");
}
void Session::retire(Feature& f){
    if(f.handle) release(f.handle);
    f={};
}
}
