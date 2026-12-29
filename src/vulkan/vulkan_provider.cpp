#include "optiscaler_plugin.h"
#include "vulkan_b_worker.h"
#include "vulkan_interop.h"
#include "vulkan_present_host.h"

#include <windows.h>
#include <intrin.h>
#include <cstring>
#pragma intrinsic(_ReturnAddress)

namespace {

// Keep the registered plugin name so the OptiScaler Vulkan host can resolve
// OptiGetVulkanPresentCallbacks without exposing a custom Vulkan upscaler backend.
constexpr char providerName[] = "2RadeonNR Vulkan";

const OptiPluginApi* hostApi = nullptr;
OptiPlugin* hostPlugin = nullptr;

void Log(OptiLogLevel level, const char* message) {
    if (hostApi && OPTI_API_HAS(hostApi, Log) && hostApi->Log) {
        hostApi->Log(hostPlugin, level, message);
    }
    OutputDebugStringA(message);
    OutputDebugStringA("\n");
}

void LogInfoLine(const char* details) {
    Log(OptiLog_Info, details);
}

const TwoRadeonNrVkPresentCallbacks* GetPresentCallbacks() {
    return TwoRadeonNrVk::PresentCallbacks(LogInfoLine);
}

void* Resolve(void*, const char* name) {
    if (!name) return nullptr;
    if (std::strcmp(name, "OptiGetVulkanPresentCallbacks") == 0) {
        return reinterpret_cast<void*>(GetPresentCallbacks);
    }
    return nullptr;
}

using PFN_CoGpuSlHudlessCallback = void(__cdecl*)(int api, void* resource, void* cmdBuffer,
                                                  uint32_t resState, uint32_t width, uint32_t height,
                                                  uint32_t format, uint32_t frameId, int lifecycle);
using PFN_OptiRegisterCoGpuSlHudlessCallback = void(__cdecl*)(PFN_CoGpuSlHudlessCallback cb);

void __cdecl OnCoGpuSlHudlessThunk(int api, void* resource, void* cmdBuffer,
                                   uint32_t resState, uint32_t width, uint32_t height,
                                   uint32_t format, uint32_t frameId, int lifecycle) {
    (void)cmdBuffer;
    if (api != 1) return; // Vulkan only; forward null resource so empty-tag invalidation clears stale HUDLess
    TwoRadeonNrVk::OnStreamlineHudless(resource, resState, width, height, format, frameId, lifecycle);
}

} // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    hostApi = api;
    hostPlugin = plugin;
    if (!api || !OPTI_API_HAS(api, RegisterProvider) || !api->RegisterProvider) {
        Log(OptiLog_Error, "[2RadeonNR Vulkan] OptiScaler does not offer the provider API");
        return false;
    }

    HMODULE caller = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(_ReturnAddress()), &caller) && caller) {
        auto regSl = reinterpret_cast<PFN_OptiRegisterCoGpuSlHudlessCallback>(
            GetProcAddress(caller, "OptiRegisterCoGpuSlHudlessCallback"));
        if (regSl) {
            regSl(&OnCoGpuSlHudlessThunk);
            Log(OptiLog_Info, "[2RadeonNR Vulkan] registered OptiRegisterCoGpuSlHudlessCallback");
        }
    }

    const bool registered = api->RegisterProvider(plugin, providerName, OptiProvider_FfxVk, Resolve, nullptr);
    Log(registered ? OptiLog_Info : OptiLog_Error,
        registered ? "[2RadeonNR Vulkan] registered Vulkan host callback plugin"
                   : "[2RadeonNR Vulkan] host rejected Vulkan callback plugin registration");
    return registered;
}
