// Shared panel and the two final presentation targets of the Vulkan provider.
#include "vulkan_present_host.h"
#include "vulkan_b_worker.h"
#include "backends/imgui_impl_vulkan.h"
#include "vulkan_menu_spv.h"
#include <stdexcept>

namespace {

std::mutex g_vkMenuRenderMutex;
std::atomic<HWND> g_vkMenuWindow{nullptr};
std::atomic<bool> g_vkMenuNrOn{false};
std::atomic<int> g_vkMenuNrRequest{-1};
std::atomic<bool> g_vkMenuWanted{false};
ImGuiContext* g_vkBMenuContext = nullptr;
ImGuiContext* g_vkLastMenuContext = nullptr;
ImVec2 g_vkMenuPosition{40, 40};
ImVec2 g_vkMenuSize{900, 780};
float g_vkMenuScale = 1.0f;

struct VkMenuContextScope {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ~VkMenuContextScope() { ImGui::SetCurrentContext(previous); }
};

void VkDrawNativeHud(const TwoRadeonHud::HudPayload& p, unsigned width, unsigned height) {
    ImFont* font = ImGui::GetFont();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (!font || !dl || p.lineCount <= 0 || width < 64 || height < 64) return;

    const float sc = std::clamp(p.scale, 0.6f, 2.0f);
    const float fontPx = std::round((height >= 1600 ? 22.0f : 18.0f) * sc);
    const float padX = 10.0f * sc;
    const float padY = 8.0f * sc;
    const float accentW = 3.0f * sc;
    const float margin = 14.0f * sc;
    const float lineGap = 4.0f * sc;

    const int lines = std::clamp(p.lineCount, 1, TwoRadeonHud::HudPayload::kMaxLines);
    float maxW = 0.0f;
    float totalH = 0.0f;
    float lineH[TwoRadeonHud::HudPayload::kMaxLines]{};
    for (int i = 0; i < lines; ++i) {
        const ImVec2 sz = p.lines[i].text[0]
            ? font->CalcTextSizeA(fontPx, 4096.0f, 0.0f, p.lines[i].text)
            : ImVec2(0.0f, fontPx);
        maxW = std::max(maxW, sz.x);
        lineH[i] = std::max(sz.y, fontPx);
        totalH += lineH[i];
        if (i + 1 < lines) totalH += lineGap;
    }
    if (maxW <= 0.0f) return;

    const float boxW = accentW + padX * 2.0f + maxW;
    const float boxH = padY * 2.0f + totalH;
    float boxX = margin;
    float boxY = margin;
    if (p.corner == 1 || p.corner == 3) boxX = std::max(margin, static_cast<float>(width) - boxW - margin);
    if (p.corner == 2 || p.corner == 3) boxY = std::max(margin, static_cast<float>(height) - boxH - margin);

    const float rounding = 2.0f * sc;
    dl->AddRectFilled(ImVec2(boxX, boxY), ImVec2(boxX + boxW, boxY + boxH), IM_COL32(13, 15, 20, 189), rounding);
    dl->AddRect(ImVec2(boxX, boxY), ImVec2(boxX + boxW, boxY + boxH), IM_COL32(71, 87, 107, 217), rounding, 0, 1.0f);
    dl->AddRectFilled(ImVec2(boxX, boxY), ImVec2(boxX + accentW, boxY + boxH),
                      (p.accentRgba & 0x00FFFFFFu) | 0xF2000000u, 0.0f);

    float y = boxY + padY;
    const float x = boxX + accentW + padX;
    for (int i = 0; i < lines; ++i) {
        const char* s = p.lines[i].text;
        if (s[0]) {
            dl->AddText(font, fontPx, ImVec2(x + 1.0f, y + 1.0f), IM_COL32(0, 0, 0, 224), s);
            dl->AddText(font, fontPx, ImVec2(x, y), p.lines[i].rgba, s);
        }
        y += lineH[i] + lineGap;
    }
}

void VkBuildMenuFrame(HWND window, unsigned width, unsigned height, bool& open,
                      bool drawHud = false, int hdrMode = 0) {
    const bool wasOpen = open;
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    if (wasOpen) {
        POINT point{};
        RECT client{};
        if (NrMenuInputHook::RawGetCursorPos(&point) && ScreenToClient(window, &point) && GetClientRect(window, &client) &&
            client.right > 0 && client.bottom > 0) {
            io.AddMousePosEvent(point.x * io.DisplaySize.x / client.right, point.y * io.DisplaySize.y / client.bottom);
        }
        io.AddMouseButtonEvent(0, (NrMenuInputHook::RawGetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
        io.AddMouseButtonEvent(1, (NrMenuInputHook::RawGetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
        const int wheel = g_vkMenuWheel.exchange(0, std::memory_order_relaxed);
        if (wheel) io.AddMouseWheelEvent(0, static_cast<float>(wheel) / WHEEL_DELTA);
        io.MouseDrawCursor = NrMenuInputHook::ShouldDrawImGuiCursor();
    } else {
        io.MouseDrawCursor = false;
    }
    const auto now = std::chrono::steady_clock::now();
    static auto previous = now;
    io.DeltaTime = std::clamp(std::chrono::duration<float>(now - previous).count(), 0.001f, 0.25f);
    previous = now;
    if (io.FontGlobalScale != g_vkMenuScale) {
        ImGuiStyle style;
        ImGui::StyleColorsDark(&style);
        style.ScaleAllSizes(1.6f * g_vkMenuScale);
        ImGui::GetStyle() = style;
        io.FontGlobalScale = g_vkMenuScale;
    }

    const int nrOn = g_vkMenuNrOn.load(std::memory_order_acquire) ? 1 : 0;
    int requestedNr = nrOn;
    ImGui::NewFrame();
    if (wasOpen) {
        if (g_vkLastMenuContext != ImGui::GetCurrentContext()) {
            g_vkLastMenuContext = ImGui::GetCurrentContext();
            ImGui::SetNextWindowPos(ImVec2(std::clamp(g_vkMenuPosition.x, 0.0f, std::max(0.0f, io.DisplaySize.x - 80.0f)),
                                         std::clamp(g_vkMenuPosition.y, 0.0f, std::max(0.0f, io.DisplaySize.y - 40.0f))));
            ImGui::SetNextWindowSize(ImVec2(std::min(g_vkMenuSize.x, io.DisplaySize.x * 0.92f),
                                          std::min(g_vkMenuSize.y, io.DisplaySize.y * 0.92f)));
        }
        char winTitle[160];
        FormatTwoRadeonNrMenuTitle(winTitle, sizeof(winTitle));
        if (ImGui::Begin(winTitle, &open, ImGuiWindowFlags_NoCollapse)) {
            DrawTwoRadeonNrOptiMenu(&kLegacyMenuApi, nullptr, &requestedNr, nullptr);
            ImGui::Separator();
            ImGui::SliderFloat("界面缩放", &g_vkMenuScale, 0.6f, 2.5f, "%.2f");
            ImGui::SetItemTooltip("缩放整个菜单的文字与控件大小（不影响游戏画面）。默认 1.00");
        }
        g_vkMenuPosition = ImGui::GetWindowPos();
        g_vkMenuSize = ImGui::GetWindowSize();
        ImGui::End();
    }
    if (drawHud) {
        const TwoRadeonHud::HudPayload hudPayload = BformBuildHudPayload(false, hdrMode, width, height);
        VkDrawNativeHud(hudPayload, width, height);
    }
    ImGui::Render();
    if (wasOpen && requestedNr != nrOn) g_vkMenuNrRequest.store(requestedNr, std::memory_order_release);
    if (wasOpen && !open) {
        g_hotkeys.CancelCapture();
        g_vkMenuWanted.store(false, std::memory_order_release);
        g_menuOpen.store(false, std::memory_order_release);
        RestoreCursorClipAfterMenuClose(window);
    }
}

} // namespace

extern "C" void TwoRadeonNrVulkanMenuInput(HWND window, BOOL allowed, int* ioNrOn) {
    if (!ioNrOn) return;
    EnsureStartupSavedParamsLoaded();
    EnsureCursorHook();
    static bool s_hkInit = false;
    static bool menuPressed = false;
    static bool hudPressed = false;
    static bool hudDetPressed = false;
    static bool xefgPressed = false;
    static int prevMenuVk = 0;
    static int prevHudVk = 0;
    static int prevHudDetVk = 0;
    static int prevXefgVk = 0;
    if (!s_hkInit) {
        prevMenuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
        prevHudVk = g_hotkeys.hudVk.load(std::memory_order_relaxed);
        prevHudDetVk = g_hotkeys.hudDetailVk.load(std::memory_order_relaxed);
        prevXefgVk = g_hotkeys.xefgVk.load(std::memory_order_relaxed);
        s_hkInit = true;
    }

    const bool captureBusy = g_hotkeys.IsCaptureBusy();

    const int xefgVk = g_hotkeys.xefgVk.load(std::memory_order_relaxed);
    const bool xefgDown = (xefgVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(xefgVk) & 0x8000) != 0);
    if (captureBusy || xefgVk != prevXefgVk) {
        xefgPressed = xefgDown;
    } else if (allowed && xefgDown && !xefgPressed) {
        BformToggleXeFgHotkey(xefgVk);
    }
    xefgPressed = xefgDown;
    prevXefgVk = xefgVk;

    const int hudVk = g_hotkeys.hudVk.load(std::memory_order_relaxed);
    const bool hudDown = (hudVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(hudVk) & 0x8000) != 0);
    if (captureBusy || hudVk != prevHudVk) {
        hudPressed = hudDown;
    } else if (allowed && hudDown && !hudPressed) {
        const bool next = !g_hudOn.load(std::memory_order_relaxed);
        g_hudOn.store(next, std::memory_order_relaxed);
        Log("*** %s: 角落帧率浮层 %s ***", TwoRadeonNrKeyName(hudVk).c_str(), next ? "开" : "关");
    }
    hudPressed = hudDown;
    prevHudVk = hudVk;

    const int hudDetVk = g_hotkeys.hudDetailVk.load(std::memory_order_relaxed);
    const bool hudDetDown = (hudDetVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(hudDetVk) & 0x8000) != 0);
    if (captureBusy || hudDetVk != prevHudDetVk) {
        hudDetPressed = hudDetDown;
    } else if (allowed && hudDetDown && !hudDetPressed) {
        const bool next = !g_hudDetail.load(std::memory_order_relaxed);
        g_hudDetail.store(next, std::memory_order_relaxed);
        Log("*** %s: 角落浮层切换为 %s ***", TwoRadeonNrKeyName(hudDetVk).c_str(), next ? "详细模式" : "精简模式");
    }
    hudDetPressed = hudDetDown;
    prevHudDetVk = hudDetVk;

    const int menuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
    const bool down = (menuVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(menuVk) & 0x8000) != 0);
    if (captureBusy || menuVk != prevMenuVk) {
        menuPressed = down;
    } else if (allowed && down && !menuPressed) {
        g_vkMenuWanted.store(!g_vkMenuWanted.load(std::memory_order_acquire), std::memory_order_release);
    }
    menuPressed = down;
    prevMenuVk = menuVk;
    if (const int requested = g_vkMenuNrRequest.exchange(-1); requested >= 0) *ioNrOn = requested;
    const bool nrOnNow = (*ioNrOn != 0);
    g_vkMenuNrOn.store(nrOnNow, std::memory_order_release);
    g_nrOn = nrOnNow;

    const bool open = allowed && window && g_vkMenuWanted.load(std::memory_order_acquire);
    const bool wasOpen = g_menuOpen.load(std::memory_order_acquire);
    if (!open) g_hotkeys.CancelCapture();
    if (open && !wasOpen) {
        EnsureMenuInputHooksInstalled();
        if (!g_origWndProc)
            g_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC,
                                                                       reinterpret_cast<LONG_PTR>(ProxyWndProc)));
        SaveCursorClipBeforeMenuOpen();
        NrMenuInputHook::OnMenuOpened(window);
        g_vkMenuWheel.store(0, std::memory_order_relaxed);
    }
    g_vkMenuWindow.store(window, std::memory_order_release);
    g_menuOpen.store(open, std::memory_order_release);
    if (!open && wasOpen) {
        NrMenuInputHook::OnMenuClosed(window);
        RestoreCursorClipAfterMenuClose(window);
    }
}

static ImguiGpuResources g_vkBMenuGpu;

static bool VkStandaloneMenuDrawB(ID3D12GraphicsCommandList* cl, ID3D12Resource* buffer) {
    if (!g_menuOpen.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(g_vkMenuRenderMutex, std::try_to_lock);
    if (!lock || !g_menuOpen.load(std::memory_order_acquire)) return false;
    VkMenuContextScope scope;
    ImGui::SetCurrentContext(g_vkBMenuContext);
    auto* dev = g_worker.dev.Get();
    if (!g_vkBMenuContext) {
        IMGUI_CHECKVERSION();
        g_vkBMenuContext = ImGui::CreateContext();
        ImGui::SetCurrentContext(g_vkBMenuContext);
        if (!InitMenuGpu(g_vkBMenuGpu, dev, 4)) {
            if (ImGui::GetIO().BackendRendererUserData) ImGui_ImplDX12_Shutdown();
            ImGui::DestroyContext(g_vkBMenuContext);
            g_vkBMenuContext = nullptr;
            g_vkBMenuGpu = {};
            g_vkMenuWanted.store(false, std::memory_order_release);
            g_menuOpen.store(false, std::memory_order_release);
            return false;
        }
        ImGui::StyleColorsDark();
        ImGui::GetStyle().ScaleAllSizes(1.6f);
        PatchInputIAT();
    }
    const auto desc = buffer->GetDesc();
    if (!EnsureImguiOffscreenTarget(g_vkBMenuGpu, dev, static_cast<UINT>(desc.Width), desc.Height) ||
        !EnsureImguiComposePso(g_vkBMenuGpu, dev, ImGuiUnwrapRtvFmt(desc.Format))) {
        g_vkMenuWanted.store(false, std::memory_order_release);
        g_menuOpen.store(false, std::memory_order_release);
        return false;
    }
    ImGui_ImplDX12_NewFrame();
    bool open = true;
    VkBuildMenuFrame(g_vkMenuWindow.load(std::memory_order_acquire), static_cast<unsigned>(desc.Width), desc.Height, open);
    if (open) DrawImguiOffscreenAndComposite(g_vkBMenuGpu, dev, cl, buffer, D3D12_RESOURCE_STATE_COMMON,
                                            g_bOutHdrMode.load(std::memory_order_relaxed), 203.0f);
    return open;
}

static void VkStandaloneMenuResetB() {
    std::lock_guard lock(g_vkMenuRenderMutex);
    VkMenuContextScope scope;
    if (g_vkBMenuContext) {
        ImGui::SetCurrentContext(g_vkBMenuContext);
        if (ImGui::GetIO().BackendRendererUserData) ImGui_ImplDX12_Shutdown();
        if (g_vkLastMenuContext == g_vkBMenuContext) g_vkLastMenuContext = nullptr;
        ImGui::DestroyContext(g_vkBMenuContext);
        g_vkBMenuContext = nullptr;
    }
    g_vkBMenuGpu = {};
}

#include "vulkan_menu_native.inl"
