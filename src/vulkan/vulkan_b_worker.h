#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdint>

enum CoGpuVulkanFlag : uint32_t {
    COGPU_VK_FLAG_NONE           = 0,
    COGPU_VK_FLAG_DEPTH_INVERTED = 1u << 0,
    COGPU_VK_FLAG_MV_DISPLAY_RES = 1u << 1,
    COGPU_VK_FLAG_METADATA_VALID = 1u << 2,
    COGPU_VK_FLAG_HDR            = 1u << 3,
    COGPU_VK_FLAG_RESET_HISTORY  = 1u << 4,
    COGPU_VK_FLAG_PQ             = 1u << 5,
    COGPU_VK_FLAG_AUTO_EXPOSURE  = 1u << 6,
};

struct CoGpuVulkanGuideRect {
    uint32_t x, y, width, height;
};

struct CoGpuVulkanBInput {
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
    uint32_t size;              // 0 for legacy/probe callers; sizeof(CoGpuVulkanBInput) when HDR fields are populated
    int32_t colorSpace;         // DXGI_COLOR_SPACE_TYPE when size >= sizeof(CoGpuVulkanBInput)
    float windowsWhiteNits;     // Windows SDR content brightness in nits (0 = unknown/SDR)
};

struct CoGpuVulkanRuntimeParams {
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
#ifdef COGPU_VULKAN_WORKER
#define COGPU_VULKAN_B_EXPORT __declspec(dllexport)
#else
#define COGPU_VULKAN_B_EXPORT
#endif
struct CoGpuVulkanExtent {
    UINT renderW, renderH, allocationW, allocationH;
    BOOL allocationPending, renderChanged;
};
extern "C" {
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanBStartWithDevices(ID3D12Device* render, ID3D12Device* worker,
                                     ID3D12Resource* sample, HWND window, DXGI_COLOR_SPACE_TYPE colorSpace);
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanBSubmit(const CoGpuVulkanBInput* input);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanBPoll();
COGPU_VULKAN_B_EXPORT void CoGpuVulkanBSetVisible(BOOL visible);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanBSetPresentAllowed(BOOL allowed);
COGPU_VULKAN_B_EXPORT UINT64 CoGpuVulkanBPresented();
COGPU_VULKAN_B_EXPORT UINT64 CoGpuVulkanBCompletedComposition();
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanBStop();

COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanSelectMode(BOOL nrEnabled, UINT netW, UINT netH);
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanShutdownAll();
// Called at the end of a standalone process. Logical stops keep the NGX session alive.
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanFinalize();
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanGetParams(CoGpuVulkanRuntimeParams* out);
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanSetParams(const CoGpuVulkanRuntimeParams* in);
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanApplyRenderExtent(void* context, UINT renderW, UINT renderH,
    UINT allocationW, UINT allocationH, BOOL settingsChanged, CoGpuVulkanExtent* out);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanForgetRenderExtent(void* context);
COGPU_VULKAN_B_EXPORT HRESULT CoGpuVulkanGetNetDims(UINT refW, UINT refH, UINT* outW, UINT* outH);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanDrawPluginTab(const void* optiApi, void* optiPlugin,
                                                    const char* statusText,
                                                    int* ioNrOn, int* ioRestartRequested);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanMenuInput(HWND window, BOOL allowed, int* ioNrOn);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanGetHotkeys(int* outMenuVk, int* outNrVk, BOOL* outCaptureBusy);
COGPU_VULKAN_B_EXPORT void* CoGpuVulkanMenuPresent(const void* presentInfo, void* priorWait);
COGPU_VULKAN_B_EXPORT void CoGpuVulkanMenuRelease(void* device, void* swapchain);
}

#undef COGPU_VULKAN_B_EXPORT
