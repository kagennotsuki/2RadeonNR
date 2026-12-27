#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#if __has_include("MinHook.h")
#include "MinHook.h"
#define NR_MENU_HAS_MINHOOK 1
#else
#define NR_MENU_HAS_MINHOOK 0
#endif

namespace NrMenuInputHook {

using FnClipCursor           = BOOL(WINAPI*)(const RECT*);
using FnSetCursorPos         = BOOL(WINAPI*)(int, int);
using FnSetCapture           = HWND(WINAPI*)(HWND);
using FnGetCursorPos         = BOOL(WINAPI*)(LPPOINT);
using FnGetPhysicalCursorPos = BOOL(WINAPI*)(LPPOINT);
using FnGetCursorInfo        = BOOL(WINAPI*)(PCURSORINFO);
using FnGetMessagePos        = DWORD(WINAPI*)();
using FnGetAsyncKeyState     = SHORT(WINAPI*)(int);
using FnGetKeyState          = SHORT(WINAPI*)(int);
using FnGetKeyboardState     = BOOL(WINAPI*)(PBYTE);
using FnGetRawInputData      = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using FnGetRawInputBuffer    = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using FnPeekMessageW         = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using FnPeekMessageA         = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using FnGetMessageW          = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
using FnGetMessageA          = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);

using ClipObservedFn = void (*)(const RECT*);
using LogFn          = void (*)(const char*);

struct State {
    std::mutex initMtx;
    bool installAttempted = false;
    bool coreInlineReady  = false;
    std::atomic<bool> skipInlineHooks{ false };

    const std::atomic<bool>* menuOpenFlag = nullptr;
    std::atomic<int>*        wheelAccum   = nullptr;
    ClipObservedFn           onClipObserved = nullptr;
    LogFn                    logFn          = nullptr;

    std::atomic<HWND>  targetHwnd{ nullptr };
    std::atomic<LONG>  frozenX{ 0 };
    std::atomic<LONG>  frozenY{ 0 };
    std::atomic<bool>  hasFrozenPos{ false };
    std::atomic<bool>  needMainThreadReleaseCapture{ false };

    FnClipCursor           origClipCursor           = nullptr;
    FnSetCursorPos         origSetCursorPos         = nullptr;
    FnSetCapture           origSetCapture           = nullptr;
    FnGetCursorPos         origGetCursorPos         = nullptr;
    FnGetPhysicalCursorPos origGetPhysicalCursorPos = nullptr;
    FnGetCursorInfo        origGetCursorInfo        = nullptr;
    FnGetMessagePos        origGetMessagePos        = nullptr;
    FnGetAsyncKeyState     origGetAsyncKeyState     = nullptr;
    FnGetKeyState          origGetKeyState          = nullptr;
    FnGetKeyboardState     origGetKeyboardState     = nullptr;
    FnGetRawInputData      origGetRawInputData      = nullptr;
    FnGetRawInputBuffer    origGetRawInputBuffer    = nullptr;
    FnPeekMessageW         origPeekMessageW         = nullptr;
    FnPeekMessageA         origPeekMessageA         = nullptr;
    FnGetMessageW          origGetMessageW          = nullptr;
    FnGetMessageA          origGetMessageA          = nullptr;
};

inline State& S() {
    static State* const st = new State;
    return *st;
}

inline bool IsMenuOpen() {
    const auto* flag = S().menuOpenFlag;
    return flag && flag->load(std::memory_order_acquire);
}

inline void SetSkipInlineHooks(bool skip) {
    S().skipInlineHooks.store(skip, std::memory_order_release);
}

inline void BindCallbacks(const std::atomic<bool>* menuOpenFlag,
                          std::atomic<int>* wheelAccum,
                          ClipObservedFn onClipObserved,
                          LogFn logFn) {
    auto& s = S();
    s.menuOpenFlag   = menuOpenFlag;
    s.wheelAccum     = wheelAccum;
    s.onClipObserved = onClipObserved;
    s.logFn          = logFn;
}

// ---- Raw trampoline channels for internal 2RadeonNR calls (never self-blocked) ----

inline SHORT RawGetAsyncKeyState(int vk) {
    auto fn = S().origGetAsyncKeyState;
    return fn ? fn(vk) : GetAsyncKeyState(vk);
}

inline BOOL RawGetCursorPos(POINT* pt) {
    auto fn = S().origGetCursorPos;
    return fn ? fn(pt) : GetCursorPos(pt);
}

inline BOOL RawGetCursorInfo(CURSORINFO* ci) {
    auto fn = S().origGetCursorInfo;
    return fn ? fn(ci) : GetCursorInfo(ci);
}

inline BOOL RawClipCursor(const RECT* r) {
    auto fn = S().origClipCursor;
    return fn ? fn(r) : ClipCursor(r);
}

inline BOOL RawSetCursorPos(int x, int y) {
    auto fn = S().origSetCursorPos;
    return fn ? fn(x, y) : SetCursorPos(x, y);
}

inline bool IsPassThroughHotkey(int vk) {
    return vk == VK_INSERT;
}

inline bool IsTargetWindowMsg(HWND msgHwnd) {
    if (!msgHwnd) return false;
    const HWND target = S().targetHwnd.load(std::memory_order_relaxed);
    if (!target) {
        DWORD pid = 0;
        GetWindowThreadProcessId(msgHwnd, &pid);
        return pid == GetCurrentProcessId();
    }
    if (msgHwnd == target) return true;
    const HWND root = GetAncestor(msgHwnd, GA_ROOT);
    return root == target;
}

inline void MaybeReleaseCaptureOnWindowThread(HWND msgHwnd) {
    auto& s = S();
    if (!s.needMainThreadReleaseCapture.load(std::memory_order_relaxed)) return;
    const HWND target = s.targetHwnd.load(std::memory_order_relaxed);
    const DWORD curTid = GetCurrentThreadId();
    bool onUiThread = false;
    if (target) {
        onUiThread = (GetWindowThreadProcessId(target, nullptr) == curTid);
    } else if (msgHwnd) {
        onUiThread = (GetWindowThreadProcessId(msgHwnd, nullptr) == curTid);
    }
    if (onUiThread && s.needMainThreadReleaseCapture.exchange(false, std::memory_order_acq_rel)) {
        ReleaseCapture();
    }
}

inline void FilterRemovedMessage(LPMSG lpMsg) {
    if (!lpMsg || !IsMenuOpen()) return;
    MaybeReleaseCaptureOnWindowThread(lpMsg->hwnd);
    if (lpMsg->message == WM_QUIT || lpMsg->message == WM_NULL) return;
    if (!IsTargetWindowMsg(lpMsg->hwnd)) return;

    switch (lpMsg->message) {
    case WM_MOUSEWHEEL: {
        if (S().wheelAccum) {
            S().wheelAccum->fetch_add(GET_WHEEL_DELTA_WPARAM(lpMsg->wParam), std::memory_order_relaxed);
        }
        lpMsg->message = WM_NULL;
        lpMsg->wParam = 0;
        lpMsg->lParam = 0;
        return;
    }
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP: {
        if (IsPassThroughHotkey(static_cast<int>(lpMsg->wParam))) return;
        lpMsg->message = WM_NULL;
        lpMsg->wParam = 0;
        lpMsg->lParam = 0;
        return;
    }
    case WM_INPUT: {
        DefWindowProcW(lpMsg->hwnd, lpMsg->message, lpMsg->wParam, lpMsg->lParam);
        lpMsg->message = WM_NULL;
        lpMsg->wParam = 0;
        lpMsg->lParam = 0;
        return;
    }
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_MOUSEHWHEEL:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_CHAR:
    case WM_DEADCHAR:
    case WM_SYSCHAR:
    case WM_SYSDEADCHAR:
    case WM_UNICHAR: {
        lpMsg->message = WM_NULL;
        lpMsg->wParam = 0;
        lpMsg->lParam = 0;
        return;
    }
    default:
        return;
    }
}

// ---- Detours ----

inline BOOL WINAPI DetourClipCursor(const RECT* r) {
    if (S().onClipObserved) S().onClipObserved(r);
    if (IsMenuOpen()) return TRUE;
    auto fn = S().origClipCursor;
    return fn ? fn(r) : TRUE;
}

inline BOOL WINAPI DetourSetCursorPos(int x, int y) {
    if (IsMenuOpen()) return TRUE;
    auto fn = S().origSetCursorPos;
    return fn ? fn(x, y) : TRUE;
}

inline HWND WINAPI DetourSetCapture(HWND hWnd) {
    if (IsMenuOpen()) return nullptr;
    auto fn = S().origSetCapture;
    return fn ? fn(hWnd) : nullptr;
}

inline BOOL WINAPI DetourGetCursorPos(LPPOINT lpPoint) {
    if (IsMenuOpen() && lpPoint && S().hasFrozenPos.load(std::memory_order_relaxed)) {
        lpPoint->x = S().frozenX.load(std::memory_order_relaxed);
        lpPoint->y = S().frozenY.load(std::memory_order_relaxed);
        return TRUE;
    }
    auto fn = S().origGetCursorPos;
    return fn ? fn(lpPoint) : FALSE;
}

inline BOOL WINAPI DetourGetPhysicalCursorPos(LPPOINT lpPoint) {
    if (IsMenuOpen() && lpPoint && S().hasFrozenPos.load(std::memory_order_relaxed)) {
        lpPoint->x = S().frozenX.load(std::memory_order_relaxed);
        lpPoint->y = S().frozenY.load(std::memory_order_relaxed);
        return TRUE;
    }
    auto fn = S().origGetPhysicalCursorPos;
    return fn ? fn(lpPoint) : FALSE;
}

inline BOOL WINAPI DetourGetCursorInfo(PCURSORINFO pci) {
    auto fn = S().origGetCursorInfo;
    const BOOL ok = fn ? fn(pci) : FALSE;
    if (ok && IsMenuOpen() && pci && S().hasFrozenPos.load(std::memory_order_relaxed)) {
        pci->ptScreenPos.x = S().frozenX.load(std::memory_order_relaxed);
        pci->ptScreenPos.y = S().frozenY.load(std::memory_order_relaxed);
    }
    return ok;
}

inline DWORD WINAPI DetourGetMessagePos() {
    if (IsMenuOpen() && S().hasFrozenPos.load(std::memory_order_relaxed)) {
        const SHORT x = static_cast<SHORT>(S().frozenX.load(std::memory_order_relaxed));
        const SHORT y = static_cast<SHORT>(S().frozenY.load(std::memory_order_relaxed));
        return static_cast<DWORD>(MAKELPARAM(x, y));
    }
    auto fn = S().origGetMessagePos;
    return fn ? fn() : 0u;
}

inline SHORT WINAPI DetourGetAsyncKeyState(int vKey) {
    if (IsMenuOpen() && !IsPassThroughHotkey(vKey)) return 0;
    auto fn = S().origGetAsyncKeyState;
    return fn ? fn(vKey) : 0;
}

inline SHORT WINAPI DetourGetKeyState(int nVirtKey) {
    if (IsMenuOpen() && !IsPassThroughHotkey(nVirtKey)) return 0;
    auto fn = S().origGetKeyState;
    return fn ? fn(nVirtKey) : 0;
}

inline BOOL WINAPI DetourGetKeyboardState(PBYTE lpKeyState) {
    auto fn = S().origGetKeyboardState;
    const BOOL ok = fn ? fn(lpKeyState) : FALSE;
    if (ok && IsMenuOpen() && lpKeyState) {
        const BYTE ins = lpKeyState[VK_INSERT];
        std::memset(lpKeyState, 0, 256);
        lpKeyState[VK_INSERT] = ins;
    }
    return ok;
}

inline UINT WINAPI DetourGetRawInputData(HRAWINPUT hRawInput, UINT uiCommand,
                                        LPVOID pData, PUINT pcbSize, UINT cbSizeHeader) {
    auto fn = S().origGetRawInputData;
    const UINT ret = fn ? fn(hRawInput, uiCommand, pData, pcbSize, cbSizeHeader) : static_cast<UINT>(-1);
    if (IsMenuOpen() && uiCommand == RID_INPUT && pData != nullptr &&
        ret != static_cast<UINT>(-1) && ret >= sizeof(RAWINPUTHEADER)) {
        auto* raw = reinterpret_cast<RAWINPUT*>(pData);
        if (raw->header.dwType == RIM_TYPEMOUSE) {
            raw->data.mouse.lLastX = 0;
            raw->data.mouse.lLastY = 0;
            raw->data.mouse.usButtonFlags = 0;
            raw->data.mouse.usButtonData = 0;
            raw->data.mouse.ulRawButtons = 0;
            raw->data.mouse.ulButtons = 0;
        } else if (raw->header.dwType == RIM_TYPEKEYBOARD) {
            raw->data.keyboard.VKey = 0xFF;
            raw->data.keyboard.MakeCode = 0;
            raw->data.keyboard.Message = 0;
            raw->data.keyboard.Flags = RI_KEY_BREAK;
        }
    }
    return ret;
}

inline UINT WINAPI DetourGetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader) {
    auto fn = S().origGetRawInputBuffer;
    const UINT ret = fn ? fn(pData, pcbSize, cbSizeHeader) : static_cast<UINT>(-1);
    if (IsMenuOpen() && pData != nullptr && ret != static_cast<UINT>(-1)) {
        return 0;
    }
    return ret;
}

inline BOOL WINAPI DetourPeekMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin,
                                      UINT wMsgFilterMax, UINT wRemoveMsg) {
    auto fn = S().origPeekMessageW;
    const BOOL ok = fn ? fn(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) : FALSE;
    if (ok && (wRemoveMsg & PM_REMOVE) && IsMenuOpen()) {
        FilterRemovedMessage(lpMsg);
    }
    return ok;
}

inline BOOL WINAPI DetourPeekMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin,
                                      UINT wMsgFilterMax, UINT wRemoveMsg) {
    auto fn = S().origPeekMessageA;
    const BOOL ok = fn ? fn(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) : FALSE;
    if (ok && (wRemoveMsg & PM_REMOVE) && IsMenuOpen()) {
        FilterRemovedMessage(lpMsg);
    }
    return ok;
}

inline BOOL WINAPI DetourGetMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax) {
    auto fn = S().origGetMessageW;
    const BOOL ok = fn ? fn(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax) : FALSE;
    if (ok > 0 && IsMenuOpen()) {
        FilterRemovedMessage(lpMsg);
    }
    return ok;
}

inline BOOL WINAPI DetourGetMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax) {
    auto fn = S().origGetMessageA;
    const BOOL ok = fn ? fn(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax) : FALSE;
    if (ok > 0 && IsMenuOpen()) {
        FilterRemovedMessage(lpMsg);
    }
    return ok;
}

// ---- Lifecycle ----

struct ModuleSpan {
    uintptr_t start = 0;
    uintptr_t end   = 0;
    bool Contains(uintptr_t addr) const { return start != 0 && addr >= start && addr < end; }
};

inline ModuleSpan QueryModuleSpan(HMODULE mod) {
    ModuleSpan span{};
    if (!mod) return span;
    __try {
        const auto base = reinterpret_cast<uintptr_t>(mod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return span;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (nt->Signature != IMAGE_NT_SIGNATURE) return span;
        span.start = base;
        span.end   = base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        span = {};
    }
    return span;
}

inline bool IsAddrInSysModule(uintptr_t addr, const ModuleSpan& u32, const ModuleSpan& w32u) {
    return u32.Contains(addr) || w32u.Contains(addr);
}

inline bool IsPrologueAlreadyHooked(const void* fn, const ModuleSpan& u32, const ModuleSpan& w32u) {
    if (!fn) return true;
    const auto* b = reinterpret_cast<const unsigned char*>(fn);
    __try {
        // E9 rel32 (near jmp): treat as hooked if it leaves user32/win32u
        if (b[0] == 0xE9) {
            int32_t rel = 0;
            std::memcpy(&rel, b + 1, sizeof(rel));
            const uintptr_t dst = reinterpret_cast<uintptr_t>(b) + 5 + static_cast<intptr_t>(rel);
            return !IsAddrInSysModule(dst, u32, w32u);
        }
        // EB rel8 (short jmp): negative offset (classic -5 hotpatch detour) or out-of-module jump
        if (b[0] == 0xEB) {
            const int8_t rel = static_cast<int8_t>(b[1]);
            if (rel < 0) return true;
            const uintptr_t dst = reinterpret_cast<uintptr_t>(b) + 2 + static_cast<intptr_t>(rel);
            return !IsAddrInSysModule(dst, u32, w32u);
        }
        // E8 rel32 (call detour) leaving system DLLs
        if (b[0] == 0xE8) {
            int32_t rel = 0;
            std::memcpy(&rel, b + 1, sizeof(rel));
            const uintptr_t dst = reinterpret_cast<uintptr_t>(b) + 5 + static_cast<intptr_t>(rel);
            return !IsAddrInSysModule(dst, u32, w32u);
        }
        // FF 25 [rip+disp32]: disp32==0 is a 14-byte inline abs-jmp detour;
        // non-zero disp32 is allowed only if both the IAT slot and its target stay in user32/win32u.
        if (b[0] == 0xFF && b[1] == 0x25) {
            int32_t disp = 0;
            std::memcpy(&disp, b + 2, sizeof(disp));
            if (disp == 0) return true;
            const uintptr_t slot = reinterpret_cast<uintptr_t>(b) + 6 + static_cast<intptr_t>(disp);
            if (!IsAddrInSysModule(slot, u32, w32u)) return true;
            uintptr_t dst = 0;
            std::memcpy(&dst, reinterpret_cast<const void*>(slot), sizeof(dst));
            return !IsAddrInSysModule(dst, u32, w32u);
        }
        // 64-bit register load + indirect jump detours (mov rax/r10/r11, imm64)
        if ((b[0] == 0x48 && b[1] == 0xB8) ||
            (b[0] == 0x49 && (b[1] == 0xBA || b[1] == 0xBB))) {
            return true;
        }
        // Hotpatch 2-byte NOP followed immediately by an inline jump
        if (((b[0] == 0x8B && b[1] == 0xFF) || (b[0] == 0x66 && b[1] == 0x90)) &&
            (b[2] == 0xE9 || b[2] == 0xEB || (b[2] == 0xFF && b[3] == 0x25))) {
            return IsPrologueAlreadyHooked(b + 2, u32, w32u);
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

inline bool EnsureInstalled() {
    auto& s = S();
    std::lock_guard<std::mutex> lk(s.initMtx);
    if (s.installAttempted) return s.coreInlineReady;
    s.installAttempted = true;

    if (s.skipInlineHooks.load(std::memory_order_acquire)) {
        if (s.logFn) {
            s.logFn("MENU-INPUT-HOOK: skipped inline hooks (host conflict guard), falling back to IAT");
        }
        return false;
    }

#if NR_MENU_HAS_MINHOOK
    const MH_STATUS stInit = MH_Initialize();
    if (stInit != MH_OK && stInit != MH_ERROR_ALREADY_INITIALIZED) {
        if (s.logFn) {
            char msg[160];
            _snprintf_s(msg, sizeof(msg), _TRUNCATE, "MENU-INPUT-HOOK: MH_Initialize failed (%d)", (int)stInit);
            s.logFn(msg);
        }
        return false;
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) user32 = LoadLibraryW(L"user32.dll");
    if (!user32) return false;
    const ModuleSpan u32Span  = QueryModuleSpan(user32);
    const ModuleSpan w32uSpan = QueryModuleSpan(GetModuleHandleW(L"win32u.dll"));

    void* hookedTargets[16]{};
    void* hookedOrigs[16]{};
    int hookedCount = 0;
    int installedCount = 0;
    int skippedCount = 0;

    auto installOne = [&](const char* name, void* detour, void** origOut) -> int {
        void* target = reinterpret_cast<void*>(GetProcAddress(user32, name));
        if (!target) return 0;
        for (int i = 0; i < hookedCount; ++i) {
            if (hookedTargets[i] == target) {
                if (origOut) *origOut = hookedOrigs[i];
                ++installedCount;
                return 1;
            }
        }
        if (IsPrologueAlreadyHooked(target, u32Span, w32uSpan)) {
            ++skippedCount;
            return 0;
        }
        void* orig = nullptr;
        const MH_STATUS cr = MH_CreateHook(target, detour, &orig);
        if (cr != MH_OK && cr != MH_ERROR_ALREADY_CREATED) return 0;
        const MH_STATUS en = MH_EnableHook(target);
        if (en != MH_OK && en != MH_ERROR_ENABLED) return 0;
        if (origOut) *origOut = orig;
        if (hookedCount < 16) {
            hookedTargets[hookedCount] = target;
            hookedOrigs[hookedCount] = orig;
            ++hookedCount;
        }
        ++installedCount;
        return 1;
    };

    const int hClip    = installOne("ClipCursor",           reinterpret_cast<void*>(&DetourClipCursor),           reinterpret_cast<void**>(&s.origClipCursor));
    const int hSetPos  = installOne("SetCursorPos",         reinterpret_cast<void*>(&DetourSetCursorPos),         reinterpret_cast<void**>(&s.origSetCursorPos));
    const int hSetCap  = installOne("SetCapture",           reinterpret_cast<void*>(&DetourSetCapture),           reinterpret_cast<void**>(&s.origSetCapture));
    const int hGetPos  = installOne("GetCursorPos",         reinterpret_cast<void*>(&DetourGetCursorPos),         reinterpret_cast<void**>(&s.origGetCursorPos));
    const int hGetPhys = installOne("GetPhysicalCursorPos", reinterpret_cast<void*>(&DetourGetPhysicalCursorPos), reinterpret_cast<void**>(&s.origGetPhysicalCursorPos));
    const int hGetInfo = installOne("GetCursorInfo",        reinterpret_cast<void*>(&DetourGetCursorInfo),        reinterpret_cast<void**>(&s.origGetCursorInfo));
    const int hMsgPos  = installOne("GetMessagePos",        reinterpret_cast<void*>(&DetourGetMessagePos),        reinterpret_cast<void**>(&s.origGetMessagePos));
    const int hGaks    = installOne("GetAsyncKeyState",     reinterpret_cast<void*>(&DetourGetAsyncKeyState),     reinterpret_cast<void**>(&s.origGetAsyncKeyState));
    const int hGks     = installOne("GetKeyState",          reinterpret_cast<void*>(&DetourGetKeyState),          reinterpret_cast<void**>(&s.origGetKeyState));
    const int hKbst    = installOne("GetKeyboardState",     reinterpret_cast<void*>(&DetourGetKeyboardState),     reinterpret_cast<void**>(&s.origGetKeyboardState));
    const int hRid     = installOne("GetRawInputData",      reinterpret_cast<void*>(&DetourGetRawInputData),      reinterpret_cast<void**>(&s.origGetRawInputData));
    const int hRib     = installOne("GetRawInputBuffer",    reinterpret_cast<void*>(&DetourGetRawInputBuffer),    reinterpret_cast<void**>(&s.origGetRawInputBuffer));
    const int hPeekW   = installOne("PeekMessageW",         reinterpret_cast<void*>(&DetourPeekMessageW),         reinterpret_cast<void**>(&s.origPeekMessageW));
    const int hPeekA   = installOne("PeekMessageA",         reinterpret_cast<void*>(&DetourPeekMessageA),         reinterpret_cast<void**>(&s.origPeekMessageA));
    const int hGetW    = installOne("GetMessageW",          reinterpret_cast<void*>(&DetourGetMessageW),          reinterpret_cast<void**>(&s.origGetMessageW));
    const int hGetA    = installOne("GetMessageA",          reinterpret_cast<void*>(&DetourGetMessageA),          reinterpret_cast<void**>(&s.origGetMessageA));

    s.coreInlineReady = (hClip != 0) && (hSetPos != 0) && (hGaks != 0) && (hRid != 0);

    if (s.logFn) {
        char msg[360];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
            "MENU-INPUT-HOOK: inline=%d/16 skipped=%d (clip=%d setpos=%d setcap=%d getpos=%d getphys=%d getinfo=%d msgpos=%d gaks=%d gks=%d kbst=%d rid=%d rib=%d peekW=%d peekA=%d getW=%d getA=%d)",
            installedCount, skippedCount, hClip, hSetPos, hSetCap, hGetPos, hGetPhys, hGetInfo, hMsgPos,
            hGaks, hGks, hKbst, hRid, hRib, hPeekW, hPeekA, hGetW, hGetA);
        s.logFn(msg);
    }
    return s.coreInlineReady;
#else
    return false;
#endif
}

inline void OnMenuOpened(HWND gameHwnd) {
    auto& s = S();
    s.targetHwnd.store(gameHwnd, std::memory_order_relaxed);
    POINT pt{};
    if (RawGetCursorPos(&pt)) {
        s.frozenX.store(pt.x, std::memory_order_relaxed);
        s.frozenY.store(pt.y, std::memory_order_relaxed);
        s.hasFrozenPos.store(true, std::memory_order_relaxed);
    } else {
        s.hasFrozenPos.store(false, std::memory_order_relaxed);
    }
    s.needMainThreadReleaseCapture.store(true, std::memory_order_release);
}

inline void OnMenuClosed(HWND gameHwnd) {
    auto& s = S();
    s.needMainThreadReleaseCapture.store(false, std::memory_order_release);
    if (s.hasFrozenPos.exchange(false, std::memory_order_relaxed)) {
        HWND fg = GetForegroundWindow();
        DWORD fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        const bool fgOk = !gameHwnd || fg == gameHwnd || (fgPid != 0 && fgPid == GetCurrentProcessId());
        if (fgOk) {
            RawSetCursorPos(s.frozenX.load(std::memory_order_relaxed),
                            s.frozenY.load(std::memory_order_relaxed));
        }
    }
}

inline bool ShouldDrawImGuiCursor() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (RawGetCursorInfo(&ci) && ((ci.flags & CURSOR_SHOWING) != 0) && ci.hCursor != nullptr) {
        return false;
    }
    return true;
}

} // namespace NrMenuInputHook
