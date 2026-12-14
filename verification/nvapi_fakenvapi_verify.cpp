// nvapi_fakenvapi_verify.cpp -- End-to-end verification of nr_real_nvapi.h
// Tests both modes in separate child processes:
//   --mode=nohijack : simulates Dual-NVIDIA / UseFakenvapi=false (verifies zero hooks & zero shadow files)
//   --mode=hijack   : simulates OptiScaler UseFakenvapi=true hijacking LoadLibrary* & ntdll!LdrLoadDll
//                     to return mock_fakenvapi.dll (driver 999.99), then verifies:
//                       1) outside RealNvapi::Scope -> game/Streamline still gets fakenvapi (999.99)
//                       2) inside RealNvapi::Scope  -> LoadLibraryA/W/ExA/ExW, GetModuleHandleA/W/ExW,
//                                                      ntdll!LdrLoadDll all return real shadow (621.40)
//                                                      and dxgi.dll returns System32\dxgi.dll
//                       3) tracked NGX DLL background thread (outside Scope) still gets real shadow (621.40)
//                       4) LOAD_LIBRARY_AS_DATAFILE passes through untouched

#include <windows.h>
#include <winternl.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "MinHook.h"
#include "nr_real_nvapi.h"

namespace fs = std::filesystem;

static void TraceLog(const char* msg) {
    printf("[trace] %s\n", msg);
    fflush(stdout);
}

static unsigned QueryDriverVer(HMODULE mod, std::string& branchOut) {
    branchOut.clear();
    if (!mod) return 0;
    using PFN_QI = void*(__cdecl*)(unsigned int);
    auto qi = reinterpret_cast<PFN_QI>(GetProcAddress(mod, "nvapi_QueryInterface"));
    if (!qi) return 0;
    using PFN_Init = int(__cdecl*)();
    using PFN_GetVer = int(__cdecl*)(unsigned*, char*);
    auto init = reinterpret_cast<PFN_Init>(qi(0x0150E828u));
    if (!init || init() != 0) return 0;
    auto getVer = reinterpret_cast<PFN_GetVer>(qi(0x2926AAADu));
    if (!getVer) return 0;
    unsigned v = 0;
    char buf[64]{};
    if (getVer(&v, buf) != 0) return 0;
    buf[63] = '\0';
    branchOut = buf;
    return v;
}

static int Fail(const char* msg) {
    fprintf(stderr, "[FAIL] %s\n", msg);
    return 1;
}

// ---------- OptiScaler-like fakenvapi host simulator (lives in separate mock_opti_host.dll,
//            just like OptiScaler's dxgi.dll has its own Detours/MinHook instance!) ----------
namespace FakeOptiHost {
static bool InstallFromDll(HMODULE hostDll, HMODULE fakeNvapi, HMODULE fakeDxgi) {
    using PFN_Install = int(__cdecl*)(HMODULE, HMODULE);
    auto fn = reinterpret_cast<PFN_Install>(GetProcAddress(hostDll, "MockOptiHostInstall"));
    if (!fn) return false;
    const int n = fn(fakeNvapi, fakeDxgi);
    printf("[host] mock_opti_host.dll installed %d OptiScaler-like fakenvapi hijack hooks\n", n);
    return n >= 4;
}
} // namespace FakeOptiHost

static int RunNoHijackMode(const fs::path& dir) {
    printf("=== Mode: nohijack (Dual-N / UseFakenvapi=false simulation) ===\n");
    const fs::path realNvapi = dir / L"nvapi64.dll";
    const fs::path cacheDir = dir / L"cache_nohijack";
    std::error_code ec;
    fs::remove_all(cacheDir, ec);

    const bool bypassed = NvidiaNR::RealNvapi::EnsureEx(cacheDir, TraceLog, realNvapi);
    if (bypassed) return Fail("nohijack: EnsureEx unexpectedly returned true");
    if (NvidiaNR::RealNvapi::IsActive()) return Fail("nohijack: hooks unexpectedly active");
    if (fs::exists(cacheDir)) return Fail("nohijack: cacheDir should not even have shadow copy");

    HMODULE h = LoadLibraryExW(realNvapi.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    std::string branch;
    const unsigned ver = QueryDriverVer(h, branch);
    if (ver != 62140u) return Fail("nohijack: direct load did not return real driver 621.40");
    FreeLibrary(h);
    printf("[PASS] nohijack: zero hooks installed, zero shadow copy, direct load driver=%u.%02u (%s)\n",
           ver / 100u, ver % 100u, branch.c_str());
    return 0;
}

static int RunHijackMode(const fs::path& dir) {
    printf("=== Mode: hijack (Primary-AMD + Secondary-NVIDIA with UseFakenvapi=true simulation) ===\n");
    // Pre-load real System32\dxgi.dll just like OptiScaler does at startup
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    const fs::path sysDxgi = fs::path(sysDir) / L"dxgi.dll";
    HMODULE realSysDxgi = LoadLibraryW(sysDxgi.c_str());
    if (!realSysDxgi) return Fail("hijack: failed to preload System32\\dxgi.dll");

    // Load mock fakenvapi.dll, mock_opti_host.dll, and mock_ngx_worker.dll BEFORE installing hijack hooks
    HMODULE fakeMod = LoadLibraryW((dir / L"mock_fakenvapi.dll").c_str());
    if (!fakeMod) return Fail("hijack: failed to load mock_fakenvapi.dll");
    HMODULE hostMod = LoadLibraryW((dir / L"mock_opti_host.dll").c_str());
    if (!hostMod) return Fail("hijack: failed to load mock_opti_host.dll");
    HMODULE ngxMod = LoadLibraryW((dir / L"mock_ngx_worker.dll").c_str());
    if (!ngxMod) return Fail("hijack: failed to load mock_ngx_worker.dll");

    // Simulate OptiScaler hooking LoadLibrary* + LdrLoadDll from a separate DLL (returning fakeMod for nvapi64.dll and dxgi.dll)
    if (!FakeOptiHost::InstallFromDll(hostMod, fakeMod, fakeMod)) return Fail("hijack: failed to install host hooks");

    // Verify hijack works before our bypass
    {
        HMODULE h = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        std::string br;
        const unsigned v = QueryDriverVer(h, br);
        if (h != fakeMod || v != 99999u) return Fail("hijack: pre-check expected fakenvapi 999.99");
        printf("[ok] pre-bypass LoadLibraryExW(nvapi64.dll) -> fakenvapi %u.%02u (%s)\n",
               v / 100u, v % 100u, br.c_str());
    }

    const fs::path realNvapi = dir / L"nvapi64.dll";
    const fs::path cacheDir = dir / L"cache_hijack";
    std::error_code ec;
    fs::remove_all(cacheDir, ec);

    // Run production bypass logic (MinHook chaining on top of OptiScaler's hooks!)
    const bool bypassed = NvidiaNR::RealNvapi::EnsureEx(cacheDir, TraceLog, realNvapi);
    if (!bypassed || !NvidiaNR::RealNvapi::IsActive()) return Fail("hijack: EnsureEx did not activate bypass");
    HMODULE realShadow = NvidiaNR::RealNvapi::RealNvapiHandle();
    if (!realShadow || realShadow == fakeMod) return Fail("hijack: invalid real shadow handle");

    // 1. Game / Streamline calls (OUTSIDE Scope, OUTSIDE tracked modules) MUST still get fakenvapi!
    {
        HMODULE h1 = LoadLibraryW(L"nvapi64.dll");
        HMODULE h2 = LoadLibraryA("nvapi64.dll");
        HMODULE h3 = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE hDx = LoadLibraryW(L"dxgi.dll");
        std::string br;
        if (h1 != fakeMod || h2 != fakeMod || h3 != fakeMod || QueryDriverVer(h1, br) != 99999u)
            return Fail("hijack: game call outside Scope did not preserve fakenvapi 999.99!");
        if (hDx != fakeMod)
            return Fail("hijack: game dxgi.dll call outside Scope did not preserve host dxgi!");
        printf("[ok] game/Streamline outside Scope still gets fakenvapi 999.99 & host dxgi\n");
    }

    // 2. Inside RealNvapi::Scope -> ALL load paths MUST get real shadow nvapi64 (621.40) & real System32 dxgi!
    {
        NvidiaNR::RealNvapi::Scope scope;
        std::string br;
        HMODULE hW = LoadLibraryW(L"nvapi64.dll");
        HMODULE hA = LoadLibraryA("nvapi64.dll");
        HMODULE hExW = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE hExA = LoadLibraryExA("nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE hGmW = GetModuleHandleW(L"nvapi64.dll");
        HMODULE hGmA = GetModuleHandleA("nvapi64.dll");
        HMODULE hGmEx = nullptr;
        const BOOL okEx = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"nvapi64.dll", &hGmEx);

        if (hW != realShadow || hA != realShadow || hExW != realShadow || hExA != realShadow ||
            hGmW != realShadow || hGmA != realShadow || !okEx || hGmEx != realShadow) {
            return Fail("hijack: in-Scope LoadLibrary/GetModuleHandle did not return real shadow!");
        }
        if (QueryDriverVer(hExW, br) != 62140u) {
            return Fail("hijack: in-Scope driver version mismatch (expected 621.40)");
        }
        FreeLibrary(hW); FreeLibrary(hA); FreeLibrary(hExW); FreeLibrary(hExA);

        // Also test ntdll!LdrLoadDll directly
        using PFN_RtlInit = void(NTAPI*)(PUNICODE_STRING, PCWSTR);
        using PFN_LdrLoad = NTSTATUS(NTAPI*)(PWSTR, PULONG, PUNICODE_STRING, PHANDLE);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        auto rtlInit = reinterpret_cast<PFN_RtlInit>(GetProcAddress(nt, "RtlInitUnicodeString"));
        auto ldrLoad = reinterpret_cast<PFN_LdrLoad>(GetProcAddress(nt, "LdrLoadDll"));
        UNICODE_STRING us{};
        rtlInit(&us, L"nvapi64.dll");
        HANDLE hLdr = nullptr;
        if (ldrLoad(nullptr, nullptr, &us, &hLdr) != 0 || hLdr != realShadow) {
            return Fail("hijack: in-Scope ntdll!LdrLoadDll did not return real shadow!");
        }
        FreeLibrary(static_cast<HMODULE>(hLdr));

        // Also test dxgi.dll inside Scope returns real System32\dxgi.dll
        HMODULE hDx = LoadLibraryW(L"dxgi.dll");
        if (hDx != realSysDxgi) return Fail("hijack: in-Scope dxgi.dll did not return real System32\\dxgi.dll");
        FreeLibrary(hDx);

        // Also test LOAD_LIBRARY_AS_DATAFILE passes through without returning shadow
        HMODULE hData = LoadLibraryExW((dir / L"mock_fakenvapi.dll").c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
        if (!hData || hData == realShadow) return Fail("hijack: DATAFILE load broken");
        FreeLibrary(hData);

        printf("[ok] in-Scope LoadLibrary*/GetModuleHandle*/LdrLoadDll all returned real shadow 621.40 (%s) + System32 dxgi\n",
               br.c_str());
    }

    // 3. After exiting Scope -> game still gets fakenvapi
    {
        HMODULE h = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (h != fakeMod) return Fail("hijack: post-Scope leak! expected fakenvapi");
    }

    // 4. Tracked NGX worker DLL calling from a SEPARATE background thread (OUTSIDE Scope!)
    {
        NvidiaNR::RealNvapi::TrackModule(ngxMod);
        using PFN_BgQuery = unsigned(__cdecl*)(HMODULE* outMod);
        auto bgQuery = reinterpret_cast<PFN_BgQuery>(GetProcAddress(ngxMod, "MockNgxBackgroundLoadNvapi"));
        if (!bgQuery) return Fail("hijack: missing export MockNgxBackgroundLoadNvapi");
        HMODULE seenMod = nullptr;
        unsigned seenVer = 0;
        std::thread t([&]() { seenVer = bgQuery(&seenMod); });
        t.join();
        if (seenMod != realShadow || seenVer != 62140u) {
            return Fail("hijack: tracked NGX DLL background thread did not get real shadow 621.40!");
        }
        printf("[ok] tracked NGX DLL background thread (outside Scope) got real shadow 621.40\n");
    }

    printf("[PASS] hijack: ALL assertions passed!\n");
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: nvapi_fakenvapi_verify.exe <nohijack|hijack> <workdir>\n");
        return 2;
    }
    const std::wstring mode = argv[1];
    const fs::path dir = argv[2];
    if (mode == L"nohijack") return RunNoHijackMode(dir);
    if (mode == L"hijack") return RunHijackMode(dir);
    return 2;
}
