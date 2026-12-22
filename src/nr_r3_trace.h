#pragma once
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cwchar>
namespace NrR3 {
inline std::atomic<int> game{0}, worker{0}, gen{0};
inline thread_local int localFrame=-1;
struct KeepError { DWORD code=GetLastError(); ~KeepError(){ SetLastError(code); } };
inline HANDLE openLog(){
    KeepError guard;
    wchar_t path[1024]={}, prev[1024]={};
    DWORD n=GetModuleFileNameW(nullptr,path,960);
    if(!n || n>=960) return INVALID_HANDLE_VALUE;
    auto name=wcsrchr(path,L'\\');
    if(!name) return INVALID_HANDLE_VALUE;
    ++name;
    wcscpy_s(name,60,L"2radeonnr.r3");
    if(GetFileAttributesW(path)==INVALID_FILE_ATTRIBUTES) return INVALID_HANDLE_VALUE;
    for(int i=3;i>=1;--i){
        swprintf_s(name,60,L"2radeonnr-r3.log.%d",i);
        wcscpy_s(prev,path);
        if(i==1) wcscpy_s(name,60,L"2radeonnr-r3.log");
        else swprintf_s(name,60,L"2radeonnr-r3.log.%d",i-1);
        MoveFileExW(path,prev,MOVEFILE_REPLACE_EXISTING);
    }
    return CreateFileW(path,FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                       nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
}
inline HANDLE file(){ static HANDLE h=openLog();return h; }
inline bool enabled(){return file()!=INVALID_HANDLE_VALUE;}
inline void log(const char* fmt,...){
    if(!enabled())return;
    KeepError guard;
    SYSTEMTIME t;GetSystemTime(&t);
    LARGE_INTEGER q;QueryPerformanceCounter(&q);
    char line[2048];
    int n=snprintf(line,sizeof line,"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ qpc=%lld pid=%lu tid=%lu game=%d worker=%d local=%d gen=%d ",
        t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,q.QuadPart,
        GetCurrentProcessId(),GetCurrentThreadId(),game.load(),worker.load(),localFrame,gen.load());
    if(n<0 || n>300)return;
    va_list args;va_start(args,fmt);
    vsnprintf(line+n,sizeof(line)-n-2,fmt,args);va_end(args);
    size_t len=strlen(line);line[len++]='\r';line[len++]='\n';
    DWORD done;WriteFile(file(),line,(DWORD)len,&done,nullptr);
}
inline void owner(const char* phase,const char* method,void* addr){
    if(!addr)return;
    MEMORY_BASIC_INFORMATION m{};
    VirtualQuery(addr,&m,sizeof m);
    wchar_t path[512]={};char utf[1200]={};
    if(m.Type==MEM_IMAGE && GetModuleFileNameW((HMODULE)m.AllocationBase,path,511))
        WideCharToMultiByte(CP_UTF8,0,path,-1,utf,sizeof utf,nullptr,nullptr);
    log("%s %s=%p base=%p offset=%llx type=%lx protect=%lx module=%s",phase,method,addr,m.AllocationBase,
        (unsigned long long)((uintptr_t)addr-(uintptr_t)m.AllocationBase),m.Type,m.Protect,utf[0]?utf:"unknown");
}
inline void observe(void* cl){
    if(!enabled() || !cl)return;
    KeepError guard;
    auto vt=*static_cast<void***>(cl);
    struct Seen { void* list;void* table;void* close;void* reset; int generation; };
    static thread_local Seen last{};
    if(last.list==cl && last.table==vt && last.close==vt[9] && last.reset==vt[10] && last.generation==gen.load())return;
    last={cl,vt,vt[9],vt[10],gen.load()};
    log("list.raw cl=%p vt=%p Close=%p Reset=%p",cl,vt,vt[9],vt[10]);
    owner("raw","Close",vt[9]);owner("raw","Reset",vt[10]);
}
inline void core(const char* event,unsigned long long feature,int value,const char* why,void* cl,void* closeFn,void* resetFn){
    KeepError guard;
    static std::atomic<bool> seen{false};
    bool first=strcmp(event,"fallback")==0 && !seen.exchange(true);
    log("core.%s feature=%llu value=%d firstFallback=%d reason=%s cl=%p Close=%p Reset=%p",
        event,feature,value,int(first),why?why:"",cl,closeFn,resetFn);
    owner(event,"Close",closeFn);owner(event,"Reset",resetFn);
}
}
