// Unified DX11 worker exports compiled exclusively into TWO_RADEON_NR_VULKAN_WORKER.
#ifdef TWO_RADEON_NR_VULKAN_WORKER

extern "C" __declspec(dllexport) float TwoRadeonNrDx11AlphaLimit() {
    return AmdNrGetHudProtectLimitPct();
}

#include <d3d11.h>
#include "imgui_impl_dx11.h"

extern "C" __declspec(dllexport) BOOL TwoRadeonNrDx11KeyDown(int vk) {
    return vk > 0 && (NrMenuInputHook::RawGetAsyncKeyState(vk) & 0x8000) != 0;
}

// The caller isolates the immediate context with SwapDeviceContextState.
// No render-target view may survive ResizeBuffers.
extern "C" __declspec(dllexport) HRESULT TwoRadeonNrDx11DrawMenu(
    ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* back) {
    if (!g_menuOpen.load(std::memory_order_acquire)) return S_FALSE;
    std::unique_lock lock(g_vkMenuRenderMutex, std::try_to_lock);
    if (!lock || !g_menuOpen.load(std::memory_order_acquire)) return S_FALSE;
    VkMenuContextScope scope;
    static ImGuiContext* panel{};
    static ID3D11Device* owner{};
    if (panel && owner != device) {
        ImGui::SetCurrentContext(panel);
        ImGui_ImplDX11_Shutdown();
        ImGui::DestroyContext(panel);
        panel = nullptr;
    }
    if (!panel) {
        panel = ImGui::CreateContext();
        ImGui::SetCurrentContext(panel);
        ImGui::GetIO().IniFilename = nullptr;
        AddMenuChineseFont(ImGui::GetIO());
        ImGui::StyleColorsDark();
        ImGui::GetStyle().ScaleAllSizes(1.6f);
        if (!ImGui_ImplDX11_Init(device,ctx)) {
            ImGui::DestroyContext(panel);
            panel = nullptr;
            return E_FAIL;
        }
        owner = device;
    }
    ImGui::SetCurrentContext(panel);
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    HRESULT hr = device->CreateRenderTargetView(back,nullptr,&target);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc{};
    back->GetDesc(&desc);
    ImGui_ImplDX11_NewFrame();
    bool open = true;
    VkBuildMenuFrame(g_vkMenuWindow.load(std::memory_order_acquire),desc.Width,desc.Height,open);
    if (open) {
        ctx->OMSetRenderTargets(1,target.GetAddressOf(),nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        ctx->OMSetRenderTargets(0,nullptr,nullptr);
    }
    return S_OK;
}

#endif
