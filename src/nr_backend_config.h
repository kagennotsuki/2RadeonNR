#pragma once
#include <windows.h>
#include <filesystem>
#include <atomic>
namespace NrBackend {
enum class Choice { LegacyAmd, Amd, Nvidia, Auto, Invalid };
inline Choice read(const std::filesystem::path& root) {
    const auto file=root/L"2radeonnr.backend.ini";
    if(!file.is_absolute()) return Choice::Invalid;
    if(GetFileAttributesW(file.c_str())==INVALID_FILE_ATTRIBUTES)
        return GetLastError()==ERROR_FILE_NOT_FOUND ? Choice::LegacyAmd : Choice::Invalid;
    wchar_t value[32]{};
    GetPrivateProfileStringW(L"NR",L"Backend",L"",value,32,file.c_str());
    if(!_wcsicmp(value,L"Auto")) return Choice::Auto;
    if(!_wcsicmp(value,L"AMD")) return Choice::Amd;
    if(!_wcsicmp(value,L"NVIDIA")) return Choice::Nvidia;
    return Choice::Invalid;
}
inline std::filesystem::path root(){
    wchar_t path[32768]{};
    const auto len=GetModuleFileNameW(nullptr,path,32768);
    if(!len || len>=32768) return {};
    auto dir=std::filesystem::path(path).parent_path();
    return !_wcsicmp(dir.filename().c_str(),L"_storage_") ? dir.parent_path() : dir;
}
inline Choice requested(){
    static const Choice value=read(root());
    return value;
}
inline std::atomic<Choice> selected{Choice::Invalid};
inline Choice current(){
    return requested()==Choice::Auto ? selected.load() : requested();
}
inline bool nvidia(){ return current()==Choice::Nvidia; }
inline bool matches(Choice choice,unsigned vendor,LUID render,LUID candidate) {
    if(render.LowPart==candidate.LowPart && render.HighPart==candidate.HighPart) return false;
    if(vendor==0x10de) return choice==Choice::Auto || choice==Choice::Nvidia;
    return vendor==0x1002 && (choice==Choice::Auto || choice==Choice::Amd || choice==Choice::LegacyAmd);
}
inline bool bind(unsigned vendor){
    if(vendor!=0x1002 && vendor!=0x10de) return false;
    Choice want=vendor==0x10de ? Choice::Nvidia : Choice::Amd;
    if(requested()!=Choice::Auto) return current()==want || (current()==Choice::LegacyAmd && want==Choice::Amd);
    Choice empty=Choice::Invalid;
    return selected.compare_exchange_strong(empty,want) || empty==want;
}
}
