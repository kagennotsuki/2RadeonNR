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

void VkBuildMenuFrame(HWND window, unsigned width, unsigned height, bool& open) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    POINT point{};
    RECT client{};
    if (GetCursorPos(&point) && ScreenToClient(window, &point) && GetClientRect(window, &client) &&
        client.right > 0 && client.bottom > 0) {
        io.AddMousePosEvent(point.x * io.DisplaySize.x / client.right, point.y * io.DisplaySize.y / client.bottom);
    }
    io.AddMouseButtonEvent(0, (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
    io.AddMouseButtonEvent(1, (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
    const int wheel = g_vkMenuWheel.exchange(0, std::memory_order_relaxed);
    if (wheel) io.AddMouseWheelEvent(0, static_cast<float>(wheel) / WHEEL_DELTA);
    io.MouseDrawCursor = true;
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
    ImGui::Render();
    if (requestedNr != nrOn) g_vkMenuNrRequest.store(requestedNr, std::memory_order_release);
    if (!open) {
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
    static bool menuPressed = false;
    static int prevMenuVk = TwoRadeonNrDefaultMenuHotkey(true);
    const int menuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
    const bool down = (menuVk > 0) && ((GetAsyncKeyState(menuVk) & 0x8000) != 0);
    if (g_hotkeys.IsCaptureBusy() || menuVk != prevMenuVk) {
        menuPressed = down;
    } else if (allowed && down && !menuPressed) {
        g_vkMenuWanted.store(!g_vkMenuWanted.load(std::memory_order_acquire), std::memory_order_release);
    }
    menuPressed = down;
    prevMenuVk = menuVk;
    if (const int requested = g_vkMenuNrRequest.exchange(-1); requested >= 0) *ioNrOn = requested;
    g_vkMenuNrOn.store(*ioNrOn != 0, std::memory_order_release);

    const bool open = allowed && window && g_vkMenuWanted.load(std::memory_order_acquire);
    const bool wasOpen = g_menuOpen.load(std::memory_order_acquire);
    if (!open) g_hotkeys.CancelCapture();
    if (open && !wasOpen) {
        EnsureCursorHook();
        PatchInputIAT();
        if (!g_origWndProc)
            g_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC,
                                                                       reinterpret_cast<LONG_PTR>(ProxyWndProc)));
        SaveCursorClipBeforeMenuOpen();
        ReleaseCapture();
        g_vkMenuWheel.store(0, std::memory_order_relaxed);
    }
    g_vkMenuWindow.store(window, std::memory_order_release);
    g_menuOpen.store(open, std::memory_order_release);
    if (!open && wasOpen) {
        RestoreCursorClipAfterMenuClose(window);
    }
}

static bool VkStandaloneMenuDrawB(ID3D12GraphicsCommandList* cl, ID3D12Resource* buffer) {
    if (!g_menuOpen.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(g_vkMenuRenderMutex, std::try_to_lock);
    if (!lock || !g_menuOpen.load(std::memory_order_acquire)) return false;
    VkMenuContextScope scope;
    ImGui::SetCurrentContext(g_vkBMenuContext);
    const bool initialized = ProxyImGuiInit();
    g_vkBMenuContext = ImGui::GetCurrentContext();
    if (!initialized) {
        g_vkMenuWanted.store(false, std::memory_order_release);
        g_menuOpen.store(false, std::memory_order_release);
        return false;
    }
    const auto desc = buffer->GetDesc();
    if (!EnsureImguiOffscreenTarget(static_cast<UINT>(desc.Width), desc.Height) ||
        !EnsureImguiComposePso(ImGuiUnwrapRtvFmt(desc.Format))) {
        g_vkMenuWanted.store(false, std::memory_order_release);
        g_menuOpen.store(false, std::memory_order_release);
        return false;
    }
    ImGui_ImplDX12_NewFrame();
    bool open = true;
    VkBuildMenuFrame(g_vkMenuWindow.load(std::memory_order_acquire), static_cast<unsigned>(desc.Width), desc.Height, open);
    if (open) DrawImguiOffscreenAndComposite(cl, buffer, D3D12_RESOURCE_STATE_COMMON);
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
    g_imguiTex.Reset();
    g_imguiComposePso.Reset();
    g_imguiComposeRs.Reset();
    g_imguiSrvHeap.Reset();
    g_imguiRtvHeap.Reset();
    g_imguiTexW = g_imguiTexH = 0;
    g_imguiComposeFmt = DXGI_FORMAT_UNKNOWN;
    g_imguiInited = g_imguiFail = false;
}

#include "vulkan_menu_native.inl"
