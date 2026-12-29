#pragma once

#include <vulkan/vulkan.h>
#include <d3d12.h>
#include <cstdint>
#include "ffx_api_min.h"

struct TwoRadeonNrVkPresentCallbacks;
struct TwoRadeonNrVulkanRuntimeParams;
struct ffxDispatchDescUpscale;

namespace TwoRadeonNrVk {

using LogLine = void (*)(const char* message);

enum class DispatchAction : int {
    Native = 0,
};

struct DispatchRestoreState {
    int captureSlot = -1;
};

HRESULT CreateInteropDevices(VkInstance instance, VkPhysicalDevice physical,
                             ID3D12Device** render, ID3D12Device** worker, LogLine log);
const TwoRadeonNrVkPresentCallbacks* PresentCallbacks(LogLine log);

void ReportDevice(VkPhysicalDevice physical, VkDevice device, PFN_vkGetDeviceProcAddr deviceProc,
                  LogLine log);

void OnFfxCreate(void* ctx, VkPhysicalDevice physical, VkDevice device, PFN_vkGetDeviceProcAddr deviceProc,
                 uint32_t createFlags, LogLine log);
void OnFfxDestroy(void* ctx);
DispatchAction BeforeFfxDispatch(void* ctx, ffxDispatchDescUpscale& desc, DispatchRestoreState& outRestore);
void AfterFfxDispatch(void* ctx, ffxDispatchDescUpscale& desc, const DispatchRestoreState& restore, uint32_t ffxResult);
void DrawPluginTabHost(const void* optiApi, void* optiPlugin);
void GetRuntimeStatus(bool& outNrEnabled, bool& outBReady,
                      uint64_t& outPresented, uint64_t& outFfxDispatches);
void OnStreamlineHudless(void* resource, uint32_t layout, uint32_t width, uint32_t height,
                         uint32_t format, uint32_t frameId, int lifecycle);

} // namespace TwoRadeonNrVk
