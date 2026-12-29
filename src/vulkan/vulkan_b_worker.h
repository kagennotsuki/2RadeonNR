#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdint>

enum TwoRadeonNrVulkanFlag : uint32_t {
    TWO_RADEON_NR_VK_FLAG_NONE           = 0,
    TWO_RADEON_NR_VK_FLAG_DEPTH_INVERTED = 1u << 0,
    TWO_RADEON_NR_VK_FLAG_MV_DISPLAY_RES = 1u << 1,
    TWO_RADEON_NR_VK_FLAG_METADATA_VALID = 1u << 2,
    TWO_RADEON_NR_VK_FLAG_HDR            = 1u << 3,
    TWO_RADEON_NR_VK_FLAG_RESET_HISTORY  = 1u << 4,
    TWO_RADEON_NR_VK_FLAG_PQ             = 1u << 5,
    TWO_RADEON_NR_VK_FLAG_AUTO_EXPOSURE  = 1u << 6,
    TWO_RADEON_NR_VK_FLAG_HUD_ALPHA_MASK = 1u << 16,
};

struct TwoRadeonNrVulkanGuideRect {
    uint32_t x, y, width, height;
};

struct TwoRadeonNrVulkanBInput {
    ID3D12Resource* color;
    ID3D12Fence* ready;
    UINT64 readyValue;
    ID3D12Fence* retired;
    UINT64 retiredValue;
    int frame;
    ID3D12Resource* mv;
    ID3D12Resource* depth;
    float jitterX;
    float jitterY;
    float mvScaleX;
    float mvScaleY;
    uint32_t flags;
    ID3D12Fence* auxReady;
    UINT64 auxReadyValue;
    ID3D12Fence* auxRetired;
    UINT64 auxRetiredValue;
    uint32_t size;              // 0 for legacy/probe callers; sizeof(TwoRadeonNrVulkanBInput) when HDR/hudless fields are populated
    int32_t colorSpace;         // DXGI_COLOR_SPACE_TYPE when size >= offsetof(..., colorSpace)
    float windowsWhiteNits;     // Windows SDR content brightness in nits (0 = unknown/SDR)
    ID3D12Resource* hudless;    // Optional shared HUD-less color texture in COMMON state (same fmt/size as color)
};

struct TwoRadeonNrVulkanRuntimeParams {
    uint32_t size;
    int nrEnabled;
    int nrStyle;
    float nrIntensity;
    float nrTone;
    float nrStructure;
    float nrSkin;
    float residGain;
    float residLimit;
    int ppOn;
    int ppCurve;
    float ppContrast;
    float ppSaturation;
    int diagLogOn;
    int hdrHistAutoExp, detailStability;
    float detailStabAlpha;
    int sdrBlackRestore, hdrBlackRestore;
};

// The Vulkan host serializes these calls. The shared input is in COMMON on
// entry and must survive until retired reaches retiredValue after a successful submit.
#ifdef TWO_RADEON_NR_VULKAN_WORKER
#define TWO_RADEON_NR_VULKAN_B_EXPORT __declspec(dllexport)
#else
#define TWO_RADEON_NR_VULKAN_B_EXPORT
#endif
struct TwoRadeonNrVulkanExtent {
    UINT renderW, renderH, allocationW, allocationH;
    BOOL allocationPending, renderChanged;
};
extern "C" {
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanBStartWithDevices(ID3D12Device* render, ID3D12Device* worker,
                                     ID3D12Resource* sample, HWND window, DXGI_COLOR_SPACE_TYPE colorSpace);
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanBSubmit(const TwoRadeonNrVulkanBInput* input);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanBPoll();
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanBSetVisible(BOOL visible);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanBSetPresentAllowed(BOOL allowed);
TWO_RADEON_NR_VULKAN_B_EXPORT UINT64 TwoRadeonNrVulkanBPresented();
TWO_RADEON_NR_VULKAN_B_EXPORT UINT64 TwoRadeonNrVulkanBCompletedComposition();
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanBStop();

TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanSelectMode(BOOL nrEnabled, UINT netW, UINT netH);
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanShutdownAll();
// Called at the end of a standalone process. Logical stops keep the NGX session alive.
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanFinalize();
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanGetParams(TwoRadeonNrVulkanRuntimeParams* out);
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanSetParams(const TwoRadeonNrVulkanRuntimeParams* in);
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanApplyRenderExtent(void* context, UINT renderW, UINT renderH,
    UINT allocationW, UINT allocationH, BOOL settingsChanged, TwoRadeonNrVulkanExtent* out);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanForgetRenderExtent(void* context);
TWO_RADEON_NR_VULKAN_B_EXPORT HRESULT TwoRadeonNrVulkanGetNetDims(UINT refW, UINT refH, UINT* outW, UINT* outH);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanDrawPluginTab(const void* optiApi, void* optiPlugin,
                                                    const char* statusText,
                                                    int* ioNrOn, int* ioRestartRequested);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanMenuInput(HWND window, BOOL allowed, int* ioNrOn);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanGetHotkeys(int* outMenuVk, int* outNrVk, BOOL* outCaptureBusy);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanGetHudHotkeys(int* outHudVk, int* outHudDetailVk);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanGetXefgHotkey(int* outXefgVk);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanOnPostPresent();
TWO_RADEON_NR_VULKAN_B_EXPORT float TwoRadeonNrVulkanFrameLimit();
TWO_RADEON_NR_VULKAN_B_EXPORT void* TwoRadeonNrVulkanMenuPresent(const void* presentInfo, void* priorWait);
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanMenuRelease(void* device, void* swapchain);
TWO_RADEON_NR_VULKAN_B_EXPORT int TwoRadeonNrVulkanGetHudProtectMode();
TWO_RADEON_NR_VULKAN_B_EXPORT void TwoRadeonNrVulkanSetHudProtectSource(int src);
}

#undef TWO_RADEON_NR_VULKAN_B_EXPORT
