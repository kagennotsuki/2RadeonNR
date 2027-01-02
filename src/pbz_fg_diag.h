#pragma once
#ifdef NR_PBZ_FG_DIAG
#include <windows.h>
#include <cstdio>
#include <atomic>
#include <cwchar>
namespace PbzFg {
inline std::atomic<unsigned> jobs{0};
inline thread_local bool sample = false;
struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    File() {
        wchar_t path[1024]{};
        DWORD n = GetModuleFileNameW(nullptr,path,960);
        if (!n || n>=960) return;
        auto base = wcsrchr(path,L'\\');
        if (!base) return;
        wcscpy_s(base+1,60,L"2radeonnr-pbz-fg.log");
        h = CreateFileW(path,FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                        nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    }
    ~File(){ if(h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
};
inline File& file(){ static File f; return f; }
template<class... A> inline void mark(const char* fmt,A... args) {
    DWORD saved = GetLastError();
    static_assert(sizeof...(args)<16);
    char buf[768];
    SYSTEMTIME t; GetLocalTime(&t);
    int n = snprintf(buf,sizeof buf,"%04u-%02u-%02u %02u:%02u:%02u.%03u PBZ-D1 pid=%lu tid=%lu ",
        t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,GetCurrentProcessId(),GetCurrentThreadId());
    if(n>0 && n<700) {
        int m = snprintf(buf+n,sizeof(buf)-n-2,fmt,args...);
        if(m>0 && m<int(sizeof(buf)-n-2)) {
            n+=m; buf[n++]='\r'; buf[n++]='\n';
            static File& f = file();
            DWORD written;
            if(f.h!=INVALID_HANDLE_VALUE) WriteFile(f.h,buf,n,&written,nullptr);
        }
    }
    SetLastError(saved);
}
inline int fault(EXCEPTION_POINTERS* ep) {
    auto r=ep->ExceptionRecord;
    mark("exception code=%08lX pc=%p",r->ExceptionCode,r->ExceptionAddress);
    MEMORY_BASIC_INFORMATION mem{};
    if(VirtualQuery(r->ExceptionAddress,&mem,sizeof mem) && mem.Type==MEM_IMAGE) {
        wchar_t name[MAX_PATH]{};
        GetModuleFileNameW((HMODULE)mem.AllocationBase,name,MAX_PATH);
        auto p=wcsrchr(name,L'\\');
        mark("module=%ls RVA=0x%llX",p?p+1:name,
             (unsigned long long)r->ExceptionAddress-(unsigned long long)mem.AllocationBase);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
}
#define PBZ_MARK(...) PbzFg::mark(__VA_ARGS__)
#define PBZ_FRAME(...) do { if(PbzFg::sample) PBZ_MARK(__VA_ARGS__); } while(0)
#else
#define PBZ_MARK(...) ((void)0)
#define PBZ_FRAME(...) ((void)0)
#endif
