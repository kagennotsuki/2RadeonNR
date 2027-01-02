// Standalone menu regression harness. No core DLL, disk INI or GPU needed.
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "../src/nr_core_extensions.h"
using std::string;
static std::map<string,string> mockIni;
static bool loaded=true, query=true, writable=true;
static int writes=0;
static TwoRadeonNrStatus reported{};
bool NgxBackendHas010(){return loaded;}
bool NgxBackendHasOutputStatus(){return true;}
bool NgxBackendGetCoreStatus(TwoRadeonNrStatus& status){status=reported;return query;}
static string ModuleDir(){return "";}
static bool IniReadAll(string,string&){return true;}
static bool IniGetValue(const string&,const char* section,const char* key,string& value){
    auto it=mockIni.find(string(section)+"/"+key);
    if(it==mockIni.end())return false;
    value=it->second;
    return true;
}
static bool IniSetValue(const char* section,const char* key,const string& value){
    ++writes;
    if(writable) mockIni[string(section)+"/"+key]=value;
    return writable;
}
static std::atomic<bool> g_nrPreHistory{},g_nrNewNoise{},g_nrRequireBMotion{};
static std::atomic<float> g_nrPostHistory{},g_nrMvMultiplierX{},g_nrMvMultiplierY{};
static std::atomic<int> g_nrDepthMode{};
#include "../src/nr_network_menu.h"

struct Screen {
    std::map<string,int> sizes,indices;
    string notes;
};
static Screen draw(bool reload=true,string action="",int choice=0){
    Screen page;
    DrawNrNetworkMenu([&](const char* name,int& index,const char*const* labels,int n){
        assert(index>=0 && index<n && labels[index]);
        page.sizes[name]=n; page.indices[name]=index;
        if(action!=name)return false;
        index=choice;return true;
    },[](const char*,bool&){return false;},[](const char*,float&,float,float){return false;},
    [&](const char* s){page.notes+=s;},[&](const char*){return reload;});
    return page;
}
int main(){
    const string model="Network/Model",silver="Silver 优化档位",fp8="FP8 优化档位";
    string settings=string(kNrModels010[2])+"/Layers";
    mockIni[model]=kNrModels010[2];
    // Captured m6 status masks from the two real adapters in levels.json.
    reported.flags=kTwoRadeonNrRdn4;reported.unavailableModels=2020;
    for(unsigned mask:{2020u,1536u,0u,0x60u}) for(int i=0;i<=4;i++){
        reported.unavailableModels=mask;
        writes=0;
        mockIni[settings]=std::to_string(i);
        auto p=draw(true,silver,2);
        assert(!p.sizes.count(silver) && p.notes.find("固定质量档")!=string::npos);
        assert(p.sizes["NR 网络模型"]==4 && mockIni[settings]=="0");
        draw(false);
        assert(writes==(i!=0));
    }
    reported.unavailableModels=1u<<4;
    assert(!NrMenuLevels(reported,2).count && NrMenuModels(reported,true).count==4);
    reported.unavailableModels=0;
    mockIni[settings]="performance";
    writable=false; writes=0;
    assert(draw().notes.find("未保存")!=string::npos);
    draw(false); assert(writes==1);
    writable=true;
    draw(); assert(mockIni[settings]=="0" && writes==2);
    mockIni[model]=kNrModels010[0];
    mockIni[string(kNrModels010[0])+"/Layers"]="1";
    assert(draw().notes.find("FP8 优化 · 固定质量档")!=string::npos);
    assert(mockIni[string(kNrModels010[0])+"/Layers"]=="0");
    mockIni[settings]="4";
    writes=0;
    auto layer=NrMenuModels(reported,true);
    assert(layer.count==5 && layer.values[3]==2);
    int expect[]={-1,0,1,2,3,2,2,2,3,3};
    for(int i=-1;i<=8;++i) assert(NrMenuFamily(i)==expect[i+1]);
    query=false;
    assert(!draw(false,"NR 网络模型",2).sizes.count("NR 网络模型") && !writes);
    query=true;reported.flags=0;
    assert(!draw().sizes.count("NR 网络模型"));
    loaded=false;reported.flags=kTwoRadeonNrRdn3;
    assert(!draw().sizes.count("NR 网络模型"));
    loaded=true;reported.unavailableModels=1536;
    assert(draw().sizes[fp8]==3);
    draw(false,fp8,1);
    assert(mockIni[string(kNrModels010[0])+"/Layers"]=="2" && writes==1);
    draw(false,fp8,2);
    assert(mockIni[string(kNrModels010[0])+"/Layers"]=="3" && writes==2);
    mockIni[model]=kNrModels010[2];
    auto stale=draw();
    assert(stale.indices[silver]==4 && writes==2);
    draw(false,silver,1);
    assert(mockIni[settings]=="1" && writes==3);
    assert(draw().sizes[silver]==4);
    writable=false;
    assert(draw(false,silver,3).notes.find("失败")!=string::npos);
    writable=true;
    assert(draw(false).indices[silver]==1);
    reported.unavailableModels|=(1u<<2);
    draw(false,silver,1);
    assert(mockIni[settings]=="2");
    reported.unavailableModels=0xffffffffu;
    auto none=draw();
    assert(!none.sizes.count(silver) && !none.sizes.count("NR 网络模型"));
    assert(NrMenuModels(reported,true).count==1);
    // Exhaustively exercise every m6 family mask and filtered index.
    for(unsigned mask=0;mask<512;++mask){
        reported.unavailableModels=mask;
        const unsigned familyBits[]={1,2,0x74,0x188};
        for(int f:{2,3}){
            auto levels=NrMenuLevels(reported,f);
            unsigned available=0;
            for(int i=0;i<levels.count;++i){
                int v=levels.values[i];
                assert(v>=0 && v<=3 && !(f==3 && v==1));
                int id=f==2?std::array<int,4>{4,2,5,6}[v]:std::array<int,4>{3,-1,7,8}[v];
                available|=1u<<id;
            }
            assert(available==(familyBits[f]&~mask));
        }
        for(bool multi:{false,true}){
            auto m=NrMenuModels(reported,multi);
            int expectedCount=multi?1:0;
            for(unsigned bits:familyBits) if(bits&~mask) ++expectedCount;
            assert(m.count==expectedCount);
            if(multi)assert(m.values[0]==-1);
            for(int i=0;i<m.count;++i){
                int result=99;
                assert(m.select([i](auto,int& idx,auto,int){idx=i;return true;},"",99,result));
                assert(result==m.values[i]);
                int f=multi?result:std::array<int,4>{3,0,2,1}[result];
                if(f>=2)assert(NrMenuLevels(reported,f).count);
                else if(f>=0)assert(!(mask&(1u<<f)));
            }
        }
    }
    puts("PASS m6 menu, 512 masks, global/layer, legacy settings, status loss and write failure");
}
