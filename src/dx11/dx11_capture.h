#pragma once

#include <cstdint>
#include <d3d11.h>
#include <dxgi1_6.h>

struct TwoRadeonNrDx11Rect {
    uint32_t x, y, width, height;
};

struct TwoRadeonNrDx11Guides {
    uint32_t size;
    ID3D11DeviceContext* context;
    uintptr_t feature;
    ID3D11Resource* motion;
    ID3D11Resource* depth;
    TwoRadeonNrDx11Rect motionRect, depthRect;
    uint32_t renderWidth, renderHeight, allocationWidth, allocationHeight;
    uint32_t ngxFlags, reset;
    float jitterX, jitterY, motionScaleX, motionScaleY;
};

using TwoRadeonNrDx11Record = uint64_t (*)(const TwoRadeonNrDx11Guides*);
using TwoRadeonNrDx11Finish = void (*)(uint64_t capture, bool success);
using TwoRadeonNrDx11Present = void (*)(IDXGISwapChain* swapchain, HWND window, DXGI_COLOR_SPACE_TYPE colorSpace, bool allowed);
using TwoRadeonNrDx11AfterPresent = void (*)(IDXGISwapChain* swapchain, HRESULT result);
using TwoRadeonNrDx11Detach = void (*)(IDXGISwapChain* swapchain);

extern "C" __declspec(dllexport) uint64_t TwoRadeonNrDx11RecordGuides(const TwoRadeonNrDx11Guides* guides);
extern "C" __declspec(dllexport) void TwoRadeonNrDx11FinishGuides(uint64_t capture, bool success);
extern "C" __declspec(dllexport) void TwoRadeonNrDx11BeforePresent(IDXGISwapChain* swapchain, HWND window,
                                                                 DXGI_COLOR_SPACE_TYPE colorSpace, bool allowed);
extern "C" __declspec(dllexport) void TwoRadeonNrDx11PresentResult(IDXGISwapChain* swapchain, HRESULT result);
extern "C" __declspec(dllexport) void TwoRadeonNrDx11ReleaseSwapchain(IDXGISwapChain* swapchain);
