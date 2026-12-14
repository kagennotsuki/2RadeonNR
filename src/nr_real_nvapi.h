#pragma once
// nr_real_nvapi.h -- Scoped real nvapi64.dll (and System32 dxgi.dll) isolation
// for secondary NVIDIA GPUs running under hosts (e.g. OptiScaler UseFakenvapi=true
// on primary-AMD + secondary-NVIDIA rigs) that redirect nvapi64.dll to fakenvapi.
//
// Invariants:
//   - Only invoked by the NVIDIA native backend (never on Dual-AMD or Primary-N + Secondary-A).
//   - Probes LoadLibraryExW(System32\nvapi64.dll) first; if it already resolves to the real
//     System32\nvapi64.dll (Dual-NVIDIA or UseFakenvapi=false), installs ZERO hooks and copies
//     ZERO files.
//   - When hijacking IS detected, loads a shadow copy of System32\nvapi64.dll under a unique
//     basename that bypasses filename-based fakenvapi hooks while preserving NVIDIA's signature,
//     and installs thread-scoped (+ tracked NVIDIA NGX module) MinHook detours so ONLY our
//     NVIDIA NR backend sees the real nvapi64.dll (and real System32\dxgi.dll), leaving the
//     game's / Streamline's fakenvapi completely untouched.

#include <windows.h>
#include <filesystem>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <string_view>
#include <atomic>
#include <mutex>

#if defined(__has_include)
#if __has_include("MinHook.h")
#define TWO_RADEON_NR_HAS_REAL_NVAPI_BYPASS 1
#endif
#endif

#if defined(TWO_RADEON_NR_HAS_REAL_NVAPI_BYPASS)
#include <intrin.h>
#include <tlhelp32.h>
#include <winternl.h>
#include "MinHook.h"
#pragma intrinsic(_ReturnAddress)

namespace NvidiaNR::RealNvapi {

namespace detail {

struct ModuleRange {
    uintptr_t base = 0;
    uintptr_t end = 0;
};

inline std::mutex g_mu;
inline bool g_initialized = false;
inline HMODULE g_realNvapiMod = nullptr;
inline HMODULE g_realDxgiMod = nullptr;
inline std::atomic<bool> g_hooksActive{false};
inline std::atomic<uint32_t> g_trackedCount{0};
inline ModuleRange g_tracked[8]{};
inline thread_local int g_scopeDepth = 0;

using PFN_LoadLibraryW = HMODULE(WINAPI*)(LPCWSTR);
using PFN_LoadLibraryA = HMODULE(WINAPI*)(LPCSTR);
using PFN_LoadLibraryExW = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using PFN_LoadLibraryExA = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using PFN_GetModuleHandleW = HMODULE(WINAPI*)(LPCWSTR);
using PFN_GetModuleHandleA = HMODULE(WINAPI*)(LPCSTR);
using PFN_GetModuleHandleExW = BOOL(WINAPI*)(DWORD, LPCWSTR, HMODULE*);
using PFN_GetModuleHandleExA = BOOL(WINAPI*)(DWORD, LPCSTR, HMODULE*);
using PFN_LdrLoadDll = NTSTATUS(NTAPI*)(PWSTR, PULONG, PUNICODE_STRING, PHANDLE);

inline PFN_LoadLibraryW o_K32_LoadLibraryW = nullptr;
inline PFN_LoadLibraryA o_K32_LoadLibraryA = nullptr;
inline PFN_LoadLibraryExW o_K32_LoadLibraryExW = nullptr;
inline PFN_LoadLibraryExA o_K32_LoadLibraryExA = nullptr;
inline PFN_LoadLibraryExW o_KB_LoadLibraryExW = nullptr;
inline PFN_LoadLibraryExA o_KB_LoadLibraryExA = nullptr;
inline PFN_GetModuleHandleW o_K32_GetModuleHandleW = nullptr;
inline PFN_GetModuleHandleA o_K32_GetModuleHandleA = nullptr;
inline PFN_GetModuleHandleExW o_K32_GetModuleHandleExW = nullptr;
inline PFN_GetModuleHandleExA o_K32_GetModuleHandleExA = nullptr;
inline PFN_LdrLoadDll o_NT_LdrLoadDll = nullptr;

inline constexpr DWORD kDataFileFlags =
    LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE;

inline std::wstring_view BaseNameW(std::wstring_view s) {
    const size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring_view::npos) ? s : s.substr(pos + 1);
}

inline std::string_view BaseNameA(std::string_view s) {
    const size_t pos = s.find_last_of("\\/");
    return (pos == std::string_view::npos) ? s : s.substr(pos + 1);
}

inline bool EqualsInsensitiveW(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

inline bool EqualsInsensitiveA(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const char la = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca + 32) : static_cast<char>(ca);
        const char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb + 32) : static_cast<char>(cb);
        if (la != lb) return false;
    }
    return true;
}

inline bool IsNvapiNameW(std::wstring_view s) {
    const auto base = BaseNameW(s);
    return EqualsInsensitiveW(base, L"nvapi64.dll") || EqualsInsensitiveW(base, L"nvapi64");
}

inline bool IsNvapiNameA(std::string_view s) {
    const auto base = BaseNameA(s);
    return EqualsInsensitiveA(base, "nvapi64.dll") || EqualsInsensitiveA(base, "nvapi64");
}

inline bool IsDxgiNameW(std::wstring_view s) {
    const auto base = BaseNameW(s);
    return EqualsInsensitiveW(base, L"dxgi.dll") || EqualsInsensitiveW(base, L"dxgi");
}

inline bool IsDxgiNameA(std::string_view s) {
    const auto base = BaseNameA(s);
    return EqualsInsensitiveA(base, "dxgi.dll") || EqualsInsensitiveA(base, "dxgi");
}

inline bool IsAddressInTrackedModule(void* addr) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    const uint32_t n = g_trackedCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i) {
        if (p >= g_tracked[i].base && p < g_tracked[i].end) return true;
    }
    return false;
}

inline bool ShouldServeRealNvapi(void* retAddr) {
    if (!g_hooksActive.load(std::memory_order_acquire) || !g_realNvapiMod) return false;
    return g_scopeDepth > 0 || IsAddressInTrackedModule(retAddr);
}

inline bool ShouldServeRealDxgi() {
    return g_hooksActive.load(std::memory_order_acquire) && g_realDxgiMod != nullptr && g_scopeDepth > 0;
}

inline HMODULE AcquireModuleRef(HMODULE mod) {
    if (!mod) return nullptr;
    HMODULE out = nullptr;
    if (o_K32_GetModuleHandleExW) {
        if (o_K32_GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                     reinterpret_cast<LPCWSTR>(mod), &out) && out) {
            return out;
        }
    } else if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                  reinterpret_cast<LPCWSTR>(mod), &out) && out) {
        return out;
    }
    return mod;
}

inline HMODULE WINAPI hk_K32_LoadLibraryW(LPCWSTR lpLibFileName) {
    if (lpLibFileName) {
        const std::wstring_view sv(lpLibFileName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameW(sv))
            return AcquireModuleRef(g_realNvapiMod);
        if (ShouldServeRealDxgi() && IsDxgiNameW(sv))
            return AcquireModuleRef(g_realDxgiMod);
    }
    return o_K32_LoadLibraryW(lpLibFileName);
}

inline HMODULE WINAPI hk_K32_LoadLibraryA(LPCSTR lpLibFileName) {
    if (lpLibFileName) {
        const std::string_view sv(lpLibFileName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameA(sv))
            return AcquireModuleRef(g_realNvapiMod);
        if (ShouldServeRealDxgi() && IsDxgiNameA(sv))
            return AcquireModuleRef(g_realDxgiMod);
    }
    return o_K32_LoadLibraryA(lpLibFileName);
}

inline HMODULE WINAPI hk_K32_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName && (dwFlags & kDataFileFlags) == 0) {
        const std::wstring_view sv(lpLibFileName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameW(sv))
            return AcquireModuleRef(g_realNvapiMod);
        if (ShouldServeRealDxgi() && IsDxgiNameW(sv))
            return AcquireModuleRef(g_realDxgiMod);
    }
    return o_K32_LoadLibraryExW(lpLibFileName, hFile, dwFlags);
}

inline HMODULE WINAPI hk_K32_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName && (dwFlags & kDataFileFlags) == 0) {
        const std::string_view sv(lpLibFileName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameA(sv))
            return AcquireModuleRef(g_realNvapiMod);
        if (ShouldServeRealDxgi() && IsDxgiNameA(sv))
            return AcquireModuleRef(g_realDxgiMod);
    }
    return o_K32_LoadLibraryExA(lpLibFileName, hFile, dwFlags);
}

inline HMODULE WINAPI hk_KB_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName && (dwFlags & kDataFileFlags) == 0) {
        const std::wstring_view sv(lpLibFileName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameW(sv))
            return AcquireModuleRef(g_realNvapiMod);
        if (ShouldServeRealDxgi() && IsDxgiNameW(sv))
            return AcquireModuleRef(g_realDxgiMod);
    }
    return o_KB_LoadLibraryExW(lpLibFileName, hFile, dwFlags);
}

inline HMODULE WINAPI hk_KB_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName && (dwFlags & kDataFileFlags) == 0) {
        const std::string_view sv(lpLibFileName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameA(sv))
            return AcquireModuleRef(g_realNvapiMod);
        if (ShouldServeRealDxgi() && IsDxgiNameA(sv))
            return AcquireModuleRef(g_realDxgiMod);
    }
    return o_KB_LoadLibraryExA(lpLibFileName, hFile, dwFlags);
}

inline HMODULE WINAPI hk_K32_GetModuleHandleW(LPCWSTR lpModuleName) {
    if (lpModuleName) {
        const std::wstring_view sv(lpModuleName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameW(sv))
            return g_realNvapiMod;
        if (ShouldServeRealDxgi() && IsDxgiNameW(sv))
            return g_realDxgiMod;
    }
    return o_K32_GetModuleHandleW(lpModuleName);
}

inline HMODULE WINAPI hk_K32_GetModuleHandleA(LPCSTR lpModuleName) {
    if (lpModuleName) {
        const std::string_view sv(lpModuleName);
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameA(sv))
            return g_realNvapiMod;
        if (ShouldServeRealDxgi() && IsDxgiNameA(sv))
            return g_realDxgiMod;
    }
    return o_K32_GetModuleHandleA(lpModuleName);
}

inline BOOL WINAPI hk_K32_GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule) {
    if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) == 0 && lpModuleName && phModule) {
        const std::wstring_view sv(lpModuleName);
        HMODULE target = nullptr;
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameW(sv))
            target = g_realNvapiMod;
        else if (ShouldServeRealDxgi() && IsDxgiNameW(sv))
            target = g_realDxgiMod;
        if (target) {
            if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) != 0) {
                *phModule = target;
                return TRUE;
            }
            const DWORD fwdFlags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   (dwFlags & GET_MODULE_HANDLE_EX_FLAG_PIN);
            return o_K32_GetModuleHandleExW(fwdFlags, reinterpret_cast<LPCWSTR>(target), phModule);
        }
    }
    return o_K32_GetModuleHandleExW(dwFlags, lpModuleName, phModule);
}

inline BOOL WINAPI hk_K32_GetModuleHandleExA(DWORD dwFlags, LPCSTR lpModuleName, HMODULE* phModule) {
    if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) == 0 && lpModuleName && phModule) {
        const std::string_view sv(lpModuleName);
        HMODULE target = nullptr;
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameA(sv))
            target = g_realNvapiMod;
        else if (ShouldServeRealDxgi() && IsDxgiNameA(sv))
            target = g_realDxgiMod;
        if (target) {
            if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) != 0) {
                *phModule = target;
                return TRUE;
            }
            const DWORD fwdFlags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   (dwFlags & GET_MODULE_HANDLE_EX_FLAG_PIN);
            return o_K32_GetModuleHandleExA(fwdFlags, reinterpret_cast<LPCSTR>(target), phModule);
        }
    }
    return o_K32_GetModuleHandleExA(dwFlags, lpModuleName, phModule);
}

inline NTSTATUS NTAPI hk_NT_LdrLoadDll(PWSTR PathToFile, PULONG Flags, PUNICODE_STRING ModuleFileName,
                                       PHANDLE ModuleHandle) {
    const ULONG f = Flags ? *Flags : 0ul;
    if (ModuleFileName && ModuleFileName->Buffer && ModuleFileName->Length > 0 && ModuleHandle &&
        (f & kDataFileFlags) == 0) {
        const std::wstring_view sv(ModuleFileName->Buffer, ModuleFileName->Length / sizeof(wchar_t));
        if (ShouldServeRealNvapi(_ReturnAddress()) && IsNvapiNameW(sv)) {
            *ModuleHandle = static_cast<HANDLE>(AcquireModuleRef(g_realNvapiMod));
            return 0; // STATUS_SUCCESS
        }
        if (ShouldServeRealDxgi() && IsDxgiNameW(sv)) {
            *ModuleHandle = static_cast<HANDLE>(AcquireModuleRef(g_realDxgiMod));
            return 0; // STATUS_SUCCESS
        }
    }
    return o_NT_LdrLoadDll(PathToFile, Flags, ModuleFileName, ModuleHandle);
}

inline bool GetModuleBounds(HMODULE mod, uintptr_t& baseOut, uintptr_t& endOut) {
    if (!mod) return false;
    const auto* base = reinterpret_cast<const unsigned char*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    baseOut = reinterpret_cast<uintptr_t>(base);
    endOut = baseOut + nt->OptionalHeader.SizeOfImage;
    return endOut > baseOut;
}

inline HMODULE FindLoadedModuleByPath(const std::filesystem::path& targetPath) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    HMODULE found = nullptr;
    if (Module32FirstW(snap, &me)) {
        do {
            std::error_code ec;
            if (std::filesystem::equivalent(std::filesystem::path(me.szExePath), targetPath, ec) && !ec) {
                found = me.hModule;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

inline bool PathsEquivalentNoThrow(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec;
    return std::filesystem::equivalent(a, b, ec) && !ec;
}

inline std::filesystem::path PrepareShadowCopy(const std::filesystem::path& srcPath,
                                               const std::filesystem::path& cacheDir) {
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (!GetFileAttributesExW(srcPath.c_str(), GetFileExInfoStandard, &attr)) return {};
    const uint64_t fsize = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
    const uint64_t mtime = (static_cast<uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32) |
                           attr.ftLastWriteTime.dwLowDateTime;
    wchar_t name[96]{};
    swprintf_s(name, L"2r_nvapi64_%llx_%llx.dll",
               static_cast<unsigned long long>(fsize),
               static_cast<unsigned long long>(mtime));
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);
    const std::filesystem::path dst = cacheDir / name;

    WIN32_FILE_ATTRIBUTE_DATA dstAttr{};
    if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &dstAttr)) {
        const uint64_t dstSize = (static_cast<uint64_t>(dstAttr.nFileSizeHigh) << 32) | dstAttr.nFileSizeLow;
        if (dstSize == fsize) return dst;
    }

    wchar_t tmpName[128]{};
    swprintf_s(tmpName, L"2r_nvapi64_%llx_%llx.tmp.%lu.%lu",
               static_cast<unsigned long long>(fsize),
               static_cast<unsigned long long>(mtime),
               static_cast<unsigned long>(GetCurrentProcessId()),
               static_cast<unsigned long>(GetCurrentThreadId()));
    const std::filesystem::path tmp = cacheDir / tmpName;
    if (!CopyFileW(srcPath.c_str(), tmp.c_str(), FALSE)) return {};
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &dstAttr)) {
            const uint64_t dstSize = (static_cast<uint64_t>(dstAttr.nFileSizeHigh) << 32) | dstAttr.nFileSizeLow;
            if (dstSize == fsize) return dst;
        }
        return {};
    }
    return dst;
}

inline void QueryNvapiVersionForLog(HMODULE mod, unsigned& driverVerOut, char (&branchOut)[64]) {
    driverVerOut = 0;
    branchOut[0] = '\0';
    if (!mod) return;
    using PFN_QI = void*(__cdecl*)(unsigned int);
    auto qi = reinterpret_cast<PFN_QI>(GetProcAddress(mod, "nvapi_QueryInterface"));
    if (!qi) return;
    using PFN_Init = int(__cdecl*)();
    using PFN_GetVer = int(__cdecl*)(unsigned*, char*);
    auto nvInit = reinterpret_cast<PFN_Init>(qi(0x0150E828u));
    if (nvInit && nvInit() == 0) {
        auto nvVer = reinterpret_cast<PFN_GetVer>(qi(0x2926AAADu));
        if (nvVer) {
            unsigned v = 0;
            char b[64]{};
            if (nvVer(&v, b) == 0) {
                driverVerOut = v;
                b[63] = '\0';
                std::memcpy(branchOut, b, sizeof(branchOut));
            }
        }
    }
}

inline int InstallHooksLocked() {
    const MH_STATUS stInit = MH_Initialize();
    if (stInit != MH_OK && stInit != MH_ERROR_ALREADY_INITIALIZED) return 0;

    void* hookedAddrs[16]{};
    int hookedCount = 0;
    auto hookOne = [&](HMODULE mod, const char* fnName, void* detour, void** origSlot) {
        if (!mod) return;
        void* target = reinterpret_cast<void*>(GetProcAddress(mod, fnName));
        if (!target) return;
        for (int i = 0; i < hookedCount; ++i) {
            if (hookedAddrs[i] == target) return;
        }
        if (MH_CreateHook(target, detour, origSlot) == MH_OK) {
            if (MH_EnableHook(target) == MH_OK) {
                hookedAddrs[hookedCount++] = target;
            }
        }
    };

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");

    hookOne(k32, "LoadLibraryW", reinterpret_cast<void*>(&hk_K32_LoadLibraryW),
            reinterpret_cast<void**>(&o_K32_LoadLibraryW));
    hookOne(k32, "LoadLibraryA", reinterpret_cast<void*>(&hk_K32_LoadLibraryA),
            reinterpret_cast<void**>(&o_K32_LoadLibraryA));
    hookOne(k32, "LoadLibraryExW", reinterpret_cast<void*>(&hk_K32_LoadLibraryExW),
            reinterpret_cast<void**>(&o_K32_LoadLibraryExW));
    hookOne(k32, "LoadLibraryExA", reinterpret_cast<void*>(&hk_K32_LoadLibraryExA),
            reinterpret_cast<void**>(&o_K32_LoadLibraryExA));
    hookOne(kb, "LoadLibraryExW", reinterpret_cast<void*>(&hk_KB_LoadLibraryExW),
            reinterpret_cast<void**>(&o_KB_LoadLibraryExW));
    hookOne(kb, "LoadLibraryExA", reinterpret_cast<void*>(&hk_KB_LoadLibraryExA),
            reinterpret_cast<void**>(&o_KB_LoadLibraryExA));
    hookOne(k32, "GetModuleHandleW", reinterpret_cast<void*>(&hk_K32_GetModuleHandleW),
            reinterpret_cast<void**>(&o_K32_GetModuleHandleW));
    hookOne(k32, "GetModuleHandleA", reinterpret_cast<void*>(&hk_K32_GetModuleHandleA),
            reinterpret_cast<void**>(&o_K32_GetModuleHandleA));
    hookOne(k32, "GetModuleHandleExW", reinterpret_cast<void*>(&hk_K32_GetModuleHandleExW),
            reinterpret_cast<void**>(&o_K32_GetModuleHandleExW));
    hookOne(k32, "GetModuleHandleExA", reinterpret_cast<void*>(&hk_K32_GetModuleHandleExA),
            reinterpret_cast<void**>(&o_K32_GetModuleHandleExA));
    hookOne(nt, "LdrLoadDll", reinterpret_cast<void*>(&hk_NT_LdrLoadDll),
            reinterpret_cast<void**>(&o_NT_LdrLoadDll));

    if (hookedCount > 0) {
        g_hooksActive.store(true, std::memory_order_release);
    }
    return hookedCount;
}

inline void TrackModuleLocked(HMODULE mod) {
    uintptr_t base = 0, end = 0;
    if (!GetModuleBounds(mod, base, end)) return;
    const uint32_t n = g_trackedCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i) {
        if (g_tracked[i].base == base) return;
    }
    if (n < 8u) {
        g_tracked[n] = {base, end};
        g_trackedCount.store(n + 1u, std::memory_order_release);
    }
}

} // namespace detail

struct Scope {
    Scope() { ++detail::g_scopeDepth; }
    ~Scope() { --detail::g_scopeDepth; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

inline void TrackModule(HMODULE mod) {
    if (!mod) return;
    std::lock_guard<std::mutex> lock(detail::g_mu);
    detail::TrackModuleLocked(mod);
}

inline bool EnsureEx(const std::filesystem::path& cacheDir, void (*trace)(const char*),
                     const std::filesystem::path& systemNvapiOverride) {
    std::lock_guard<std::mutex> lock(detail::g_mu);
    if (detail::g_initialized) return detail::g_hooksActive.load(std::memory_order_acquire);
    detail::g_initialized = true;

    std::filesystem::path sysNvapi = systemNvapiOverride;
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (sysNvapi.empty()) {
        if (sysLen == 0 || sysLen >= MAX_PATH) return false;
        sysNvapi = std::filesystem::path(sysDir) / L"nvapi64.dll";
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(sysNvapi, ec) || ec) {
        if (trace) trace("NVIDIA nvapi64: system file missing, skip bypass");
        return false;
    }

    // Probe whether standard LoadLibraryExW resolves directly to the real System32\nvapi64.dll.
    // On Dual-NVIDIA or UseFakenvapi=false rigs, this succeeds cleanly and installs ZERO hooks.
    HMODULE probed = LoadLibraryExW(sysNvapi.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    std::wstring probedPath;
    if (probed) {
        wchar_t buf[32768]{};
        const DWORD len = GetModuleFileNameW(probed, buf, 32768);
        if (len > 0) probedPath.assign(buf, len);
        if (!probedPath.empty() && detail::PathsEquivalentNoThrow(probedPath, sysNvapi)) {
            FreeLibrary(probed);
            if (trace) trace("NVIDIA nvapi64: system direct OK (no fakenvapi hijack)");
            return false;
        }
    }

    // Hijack detected (e.g., OptiScaler fakenvapi returned dxgi.dll / OptiScaler.dll).
    // Never FreeLibrary(probed) since the host returned its own module handle.
    std::string hijackName = "null";
    if (!probedPath.empty()) {
        const auto base = detail::BaseNameW(probedPath);
        hijackName.clear();
        for (wchar_t ch : base) hijackName.push_back(ch < 128 ? static_cast<char>(ch) : '?');
    }

    const std::filesystem::path shadow = detail::PrepareShadowCopy(sysNvapi, cacheDir);
    if (shadow.empty()) {
        if (trace) {
            char msg[256]{};
            sprintf_s(msg, "NVIDIA nvapi64: hijack=%s detected, shadow copy failed err=%lu",
                      hijackName.c_str(), static_cast<unsigned long>(GetLastError()));
            trace(msg);
        }
        return false;
    }

    HMODULE realMod = LoadLibraryExW(shadow.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!realMod) {
        if (trace) {
            char msg[256]{};
            sprintf_s(msg, "NVIDIA nvapi64: hijack=%s detected, shadow load failed err=%lu",
                      hijackName.c_str(), static_cast<unsigned long>(GetLastError()));
            trace(msg);
        }
        return false;
    }

    // Pin so external FreeLibrary calls can never unload it while NGX caches function pointers.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(realMod), &pinned);
    detail::g_realNvapiMod = realMod;
    detail::TrackModuleLocked(realMod);

    // Also locate the already-loaded real System32\dxgi.dll so NGX never sees spoofed adapters.
    if (sysLen > 0 && sysLen < MAX_PATH) {
        const std::filesystem::path sysDxgi = std::filesystem::path(sysDir) / L"dxgi.dll";
        HMODULE realDxgi = detail::FindLoadedModuleByPath(sysDxgi);
        if (realDxgi) {
            HMODULE pinnedDxgi = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               reinterpret_cast<LPCWSTR>(realDxgi), &pinnedDxgi);
            detail::g_realDxgiMod = realDxgi;
        }
    }

    unsigned driverVer = 0;
    char branch[64]{};
    detail::QueryNvapiVersionForLog(realMod, driverVer, branch);

    const int hooked = detail::InstallHooksLocked();
    if (trace) {
        char msg[256]{};
        if (driverVer > 0) {
            sprintf_s(msg, "NVIDIA nvapi64: bypassed hijack=%s realDriver=%u.%02u (%s) dxgi=%d hooks=%d",
                      hijackName.c_str(), driverVer / 100u, driverVer % 100u,
                      branch[0] ? branch : "ok", int(detail::g_realDxgiMod != nullptr), hooked);
        } else {
            sprintf_s(msg, "NVIDIA nvapi64: bypassed hijack=%s shadowLoaded=1 dxgi=%d hooks=%d",
                      hijackName.c_str(), int(detail::g_realDxgiMod != nullptr), hooked);
        }
        trace(msg);
    }
    return hooked > 0;
}

inline bool Ensure(const std::filesystem::path& cacheDir, void (*trace)(const char*)) {
    return EnsureEx(cacheDir, trace, {});
}

inline HMODULE RealNvapiHandle() { return detail::g_realNvapiMod; }
inline HMODULE RealDxgiHandle() { return detail::g_realDxgiMod; }
inline bool IsActive() { return detail::g_hooksActive.load(std::memory_order_acquire); }

} // namespace NvidiaNR::RealNvapi

#else // !TWO_RADEON_NR_HAS_REAL_NVAPI_BYPASS

namespace NvidiaNR::RealNvapi {
struct Scope {
    Scope() noexcept {}
    ~Scope() noexcept {}
};
inline void TrackModule(HMODULE) {}
inline bool Ensure(const std::filesystem::path&, void (*)(const char*)) { return false; }
inline bool EnsureEx(const std::filesystem::path&, void (*)(const char*), const std::filesystem::path&) { return false; }
inline HMODULE RealNvapiHandle() { return nullptr; }
inline HMODULE RealDxgiHandle() { return nullptr; }
inline bool IsActive() { return false; }
} // namespace NvidiaNR::RealNvapi

#endif
