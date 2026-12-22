#pragma once
#include <d3d12.h>
#include <filesystem>
namespace NvidiaNR {
using Cmd=ID3D12GraphicsCommandList*;
using Res=ID3D12Resource*;
using U=unsigned;
enum class ModelPreset : int { Default=0, A=1, B=2 };
bool hasDualModels(const std::filesystem::path& file);
struct Controls {
    float intensity=1,structure=1,tone=1,skin=-1;
    int style=0,mask=1;
    bool operator==(const Controls&) const = default;
};
struct Feature {
    void* handle{};
    U w{},h{}; // creation capacity, immutable until retirement
    Controls controls{};
    ModelPreset preset{};
    U workW{},workH{}; // zero pair: fixed-size standalone callers
};
// Core references are retained for the process. Never shut down the game's session.
int discoverFloatSlot(HMODULE,void*);
void* initializeProbeRenderDevice(ID3D12Device*,std::filesystem::path cache);
bool verifyProbeRenderParams(void* params);
class Session {
    ID3D12Device* dev{};
    void* caps{};
    std::filesystem::path model,data;
    void* (*create)(const wchar_t*,const wchar_t*,ID3D12Device*,Cmd,void*,U,U,int,float,int,float,float,float,int,int){};
    int (*eval)(Cmd,void*,void*,Res,Res,Res,Res,U,U,U,U,U,U,U,U,U,U,int,int,float,int,float,float,float,int,float,float){};
    void (*release)(void*){};
    const char* (*error)(){};
    int *lastInit{},*lastCreate{};
public:
    HMODULE adoptedCore{};
    bool amdRender=false, firstAttempt=true;
    void (*trace)(const char*){};
    int floatSlot=-1;
    void bind(ID3D12Device*,std::filesystem::path runtime,std::filesystem::path cache);
    Feature make(Cmd,U,U,Controls controls={},ModelPreset preset=ModelPreset::Default);
    void record(Cmd,const Feature&,Res color,Res motion,Res depth,Res output,bool reset,bool inverted,float sx,float sy);
    void retire(Feature&);
};
}
