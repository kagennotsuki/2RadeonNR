#pragma once
#include <windows.h>
#include <filesystem>
namespace NrBackend {
enum class Choice { LegacyAmd, Amd, Nvidia, Invalid };
inline Choice read(const std::filesystem::path& root) {
    const auto file=root/L"2radeonnr.backend.ini";
    if(!file.is_absolute()) return Choice::Invalid;
    if(GetFileAttributesW(file.c_str())==INVALID_FILE_ATTRIBUTES)
        return GetLastError()==ERROR_FILE_NOT_FOUND ? Choice::LegacyAmd : Choice::Invalid;
    wchar_t value[32]{};
    GetPrivateProfileStringW(L"NR",L"Backend",L"",value,32,file.c_str());
    if(!_wcsicmp(value,L"AMD")) return Choice::Amd;
    if(!_wcsicmp(value,L"NVIDIA")) return Choice::Nvidia;
    return Choice::Invalid;
}
inline std::filesystem::path root(){
    wchar_t path[32768]{};
    const auto len=GetModuleFileNameW(nullptr,path,32768);
    return len && len<32768 ? std::filesystem::path(path).parent_path() : std::filesystem::path{};
}
inline Choice current(){
    static const Choice value=read(root());
    return value;
}
inline bool nvidia(){ return current()==Choice::Nvidia; }
inline unsigned vendor(){ return nvidia()?0x10deu:0x1002u; }
inline bool matches(Choice choice,unsigned vendor,LUID render,LUID candidate) {
    if(render.LowPart==candidate.LowPart && render.HighPart==candidate.HighPart) return false;
    if(choice==Choice::Nvidia) return vendor==0x10de;
    return (choice==Choice::Amd || choice==Choice::LegacyAmd) && vendor==0x1002;
}
}
