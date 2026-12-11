#include "dx11/dx11_capture.h"
#include "vulkan/vulkan_b_worker.h"

#include <wrl/client.h>
#include <array>
#include <cstdio>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

static bool Check(HRESULT hr, const char* operation) {
    if (SUCCEEDED(hr)) return true;
    std::printf("%s failed: %08lX\n", operation, static_cast<unsigned long>(hr));
    return false;
}

int main(int argc, char** argv) {
    const bool reshade = argc == 2 && std::string_view(argv[1]) == "--reshade";
    constexpr UINT width = 640, height = 360;
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = L"2RadeonNR DX11 probe";
    RegisterClassW(&wc);
    const HWND window = CreateWindowW(wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, width + 30, height + 60, nullptr, nullptr, instance, nullptr);
    if (!window) return 1;
    SetForegroundWindow(window);

    ComPtr<IDXGIFactory2> factory;
    if (!Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "create DXGI factory")) return 2;
    ComPtr<IDXGIAdapter1> render;
    DXGI_ADAPTER_DESC1 selected{};
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) != S_OK) break;
        DXGI_ADAPTER_DESC1 info{};
        if (FAILED(adapter->GetDesc1(&info)) || (info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || info.VendorId != 0x1002) continue;
        if (!render || info.DeviceId == 0x7550) { render = adapter; selected = info; }
        if (info.DeviceId == 0x7550) break;
    }
    if (!render) return 2;
    std::printf("DX11 render adapter: %ls\n", selected.Description);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (!Check(D3D11CreateDevice(render.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context), "create native D3D11 device")) return 2;

    DXGI_SWAP_CHAIN_DESC1 swapDesc{};
    swapDesc.Width = width;
    swapDesc.Height = height;
    swapDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> swapchain;
    if (!Check(factory->CreateSwapChainForHwnd(device.Get(), window, &swapDesc, nullptr, nullptr, &swapchain), "create swapchain")) return 2;
    ComPtr<ID3D11Texture2D> back;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (!Check(swapchain->GetBuffer(0, IID_PPV_ARGS(&back)), "get game buffer") ||
        !Check(device->CreateRenderTargetView(back.Get(), nullptr, &rtv), "create game render target")) return 2;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32G32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<std::array<float, 2>> mvData(width * height, {0.001f, -0.002f});
    D3D11_SUBRESOURCE_DATA mvSeed{mvData.data(), width * 8, 0};
    ComPtr<ID3D11Texture2D> motion;
    if (!Check(device->CreateTexture2D(&desc, &mvSeed, &motion), "create motion")) return 2;
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_DEPTH_STENCIL_VIEW_DESC depthView{};
    depthView.Format = DXGI_FORMAT_D32_FLOAT;
    depthView.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    if (!Check(device->CreateTexture2D(&desc, nullptr, &depth), "create depth") ||
        !Check(device->CreateDepthStencilView(depth.Get(), &depthView, &dsv), "create depth view")) return 2;

    TwoRadeonNrDx11Record record{};
    TwoRadeonNrDx11Finish finish{};
    TwoRadeonNrDx11Present before{};
    TwoRadeonNrDx11AfterPresent after{};
    TwoRadeonNrDx11Detach release{};
    if (!reshade) {
        HMODULE plugin = LoadLibraryW(L".\\OptiScaler\\plugins\\2radeonnr_dx11.asi");
        if (!plugin) { std::printf("load DX11 ASI failed: %lu\n", GetLastError()); return 3; }
        record = reinterpret_cast<TwoRadeonNrDx11Record>(GetProcAddress(plugin, "TwoRadeonNrDx11RecordGuides"));
        finish = reinterpret_cast<TwoRadeonNrDx11Finish>(GetProcAddress(plugin, "TwoRadeonNrDx11FinishGuides"));
        before = reinterpret_cast<TwoRadeonNrDx11Present>(GetProcAddress(plugin, "TwoRadeonNrDx11BeforePresent"));
        after = reinterpret_cast<TwoRadeonNrDx11AfterPresent>(GetProcAddress(plugin, "TwoRadeonNrDx11PresentResult"));
        release = reinterpret_cast<TwoRadeonNrDx11Detach>(GetProcAddress(plugin, "TwoRadeonNrDx11ReleaseSwapchain"));
        if (!record || !finish || !before || !after || !release) return 3;
    }

    TwoRadeonNrDx11Guides guides{};
    guides.size = sizeof(guides);
    guides.context = context.Get();
    guides.feature = 1;
    guides.motion = motion.Get();
    guides.depth = depth.Get();
    guides.motionRect = guides.depthRect = {4, 6, width - 4, height - 6};
    guides.renderWidth = guides.allocationWidth = width;
    guides.renderHeight = guides.allocationHeight = height;
    guides.motionScaleX = float(width);
    guides.motionScaleY = float(height);
    guides.ngxFlags = 1u << 1;
    int recorded = 0;
    uint64_t presented = 0;
    uint64_t composed = 0;
    int foreground = 0;
    constexpr int rejectionFrame = 2;
    const auto deadline = GetTickCount64() + 45000;
    for (int i = 0; GetTickCount64() < deadline && presented < 8; ++i) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        foreground += GetForegroundWindow() == window;
        const float clear[]{0.2f, float(i % 60) / 59.0f, 0.6f, 1.0f};
        context->ClearRenderTargetView(rtv.Get(), clear);
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
        guides.reset = i == 0;
        if (record) {
            const auto tag = record(&guides);
            if (tag) { ++recorded; finish(tag, i != rejectionFrame); }
            before(swapchain.Get(), window, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, true);
        }
        const auto result = swapchain->Present(1, 0);
        if (after) after(swapchain.Get(), result);
        if (FAILED(result)) { Check(result, "D3D11 Present"); break; }
        if (const auto worker = GetModuleHandleW(L"2radeonnr_vulkan_worker.dll")) {
            auto count = reinterpret_cast<decltype(&TwoRadeonNrVulkanBPresented)>(GetProcAddress(worker, "TwoRadeonNrVulkanBPresented"));
            auto composition = reinterpret_cast<decltype(&TwoRadeonNrVulkanBCompletedComposition)>(
                GetProcAddress(worker, "TwoRadeonNrVulkanBCompletedComposition"));
            if (count) presented = count();
            if (composition) composed = composition();
        }
        Sleep(12);
    }
    std::printf("guide records=%d foreground=%d composed=%llu worker presents=%llu\n", recorded, foreground,
                static_cast<unsigned long long>(composed), static_cast<unsigned long long>(presented));
    if (release) release(swapchain.Get());
    DestroyWindow(window);
    // CompletedComposition can be zero while a newer composition is in flight. Presented counts real outputs.
    return (reshade || recorded >= 8) && presented >= 8 ? 0 : 4;
}
