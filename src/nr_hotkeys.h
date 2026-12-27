#pragma once

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

inline constexpr int TwoRadeonNrDefaultMenuHotkey(bool /*isVulkan*/) {
    return VK_DELETE; // Del
}
inline constexpr int TwoRadeonNrDefaultNrHotkey(bool /*isVulkan*/) {
    return VK_END; // End
}
inline constexpr int TwoRadeonNrDefaultHudHotkey(bool /*isVulkan*/) {
    return VK_PRIOR; // Page Up
}
inline constexpr int TwoRadeonNrDefaultHudDetailHotkey(bool /*isVulkan*/) {
    return VK_NEXT; // Page Down
}
inline constexpr int TwoRadeonNrDefaultXefgHotkey(bool /*isVulkan*/) {
    return VK_HOME; // Home
}

inline int TwoRadeonNrNormalizeHotkey(int vk) {
    if (vk == 0) return 0;
    if (vk >= 0x08 && vk <= 0xFE &&
        vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU &&
        vk != VK_LWIN && vk != VK_RWIN && vk != VK_APPS &&
        vk != VK_PROCESSKEY && vk != VK_PACKET) {
        return vk;
    }
    return 0;
}

// Ported from OptiScaler Keybind::KeyNameFromVirtualKeyCode (menu_common.cpp)
inline std::string TwoRadeonNrKeyName(int virtualKey) {
    if (virtualKey <= 0) return "未绑定";
    if (virtualKey == VK_PAUSE) return "Pause";
    if (virtualKey == VK_SNAPSHOT) return "Print Screen";

    UINT scanCode = MapVirtualKeyW(static_cast<UINT>(virtualKey), MAPVK_VK_TO_VSC);
    switch (virtualKey) {
    case VK_INSERT:
    case VK_DELETE:
    case VK_HOME:
    case VK_END:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_NUMLOCK:
    case VK_DIVIDE:
    case VK_RCONTROL:
    case VK_RMENU:
        scanCode |= 0xE000;
        break;
    default:
        break;
    }

    LONG lParam = static_cast<LONG>((scanCode & 0xFF) << 16);
    if (scanCode & 0xE000) lParam |= (1L << 24);

    wchar_t buf[64] = {};
    if (GetKeyNameTextW(lParam, buf, static_cast<int>(_countof(buf))) != 0) {
        int needed = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
        if (needed > 1) {
            std::string utf8(static_cast<size_t>(needed - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, buf, -1, utf8.data(), needed, nullptr, nullptr);
            return utf8;
        }
    }

    char hex[16];
    std::snprintf(hex, sizeof(hex), "VK_0x%02X", virtualKey & 0xFF);
    return hex;
}

inline void TwoRadeonNrLoadHotkeysFromIni(const std::string& path, int& menuVk, int& nrVk,
                                          int* hudVk = nullptr, int* hudDetailVk = nullptr,
                                          int* xefgVk = nullptr) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "r") != 0 || !f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* k = line;
        while (*k == ' ' || *k == '\t') ++k;
        const int iv = std::atoi(eq + 1);
        if (!std::strcmp(k, "hotkey_menu")) menuVk = TwoRadeonNrNormalizeHotkey(iv);
        else if (!std::strcmp(k, "hotkey_nr")) nrVk = TwoRadeonNrNormalizeHotkey(iv);
        else if (hudVk && !std::strcmp(k, "hotkey_hud")) *hudVk = TwoRadeonNrNormalizeHotkey(iv);
        else if (hudDetailVk && !std::strcmp(k, "hotkey_hud_detail")) *hudDetailVk = TwoRadeonNrNormalizeHotkey(iv);
        else if (xefgVk && !std::strcmp(k, "hotkey_xefg")) *xefgVk = TwoRadeonNrNormalizeHotkey(iv);
    }
    fclose(f);
}

struct TwoRadeonNrHotkeyState {
    std::atomic<int> menuVk;
    std::atomic<int> nrVk;
    std::atomic<int> hudVk;
    std::atomic<int> hudDetailVk;
    std::atomic<int> xefgVk;
    std::atomic<bool> captureActive{false};
    std::atomic<ULONGLONG> cooldownUntil{0};

    int capturingSlot = -1;
    bool prevDown[256]{};

    explicit TwoRadeonNrHotkeyState(bool isVulkan)
        : menuVk(TwoRadeonNrDefaultMenuHotkey(isVulkan)),
          nrVk(TwoRadeonNrDefaultNrHotkey(isVulkan)),
          hudVk(TwoRadeonNrDefaultHudHotkey(isVulkan)),
          hudDetailVk(TwoRadeonNrDefaultHudDetailHotkey(isVulkan)),
          xefgVk(TwoRadeonNrDefaultXefgHotkey(isVulkan)) {}

    bool IsCaptureBusy() const {
        return captureActive.load(std::memory_order_acquire) ||
               GetTickCount64() < cooldownUntil.load(std::memory_order_acquire);
    }

    void BeginCapture(int slot, SHORT(WINAPI* queryKeyState)(int) = nullptr) {
        auto query = queryKeyState ? queryKeyState : &::GetAsyncKeyState;
        capturingSlot = slot;
        for (int vk = 0x08; vk <= 0xFE; ++vk) {
            prevDown[vk] = (query(vk) & 0x8000) != 0;
        }
        captureActive.store(true, std::memory_order_release);
    }

    void CancelCapture() {
        capturingSlot = -1;
        captureActive.store(false, std::memory_order_release);
    }

    static bool IsCapturableVk(int vk) {
        if (vk < 0x08 || vk > 0xFE) return false;
        switch (vk) {
        case VK_SHIFT:
        case VK_CONTROL:
        case VK_MENU:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
        case VK_PROCESSKEY:
        case VK_PACKET:
            return false;
        default:
            return true;
        }
    }

    bool PollCapture(int& outVk, SHORT(WINAPI* queryKeyState)(int) = nullptr) {
        if (capturingSlot < 0) return false;
        auto query = queryKeyState ? queryKeyState : &::GetAsyncKeyState;
        for (int vk = 0x08; vk <= 0xFE; ++vk) {
            if (!IsCapturableVk(vk)) continue;
            const bool nowDown = (query(vk) & 0x8000) != 0;
            if (prevDown[vk] && !nowDown) {
                outVk = vk;
                capturingSlot = -1;
                cooldownUntil.store(GetTickCount64() + 250, std::memory_order_release);
                captureActive.store(false, std::memory_order_release);
                return true;
            }
            prevDown[vk] = nowDown;
        }
        return false;
    }
};
