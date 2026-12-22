#include "optiscaler_plugin.h"
#include "vulkan_b_worker.h"
#include "vulkan_interop.h"
#include "vulkan_present_host.h"

#include <windows.h>
#include <cstring>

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

} // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    hostApi = api;
    hostPlugin = plugin;
    if (!api || !OPTI_API_HAS(api, RegisterProvider) || !api->RegisterProvider) {
        Log(OptiLog_Error, "[2RadeonNR Vulkan] OptiScaler does not offer the provider API");
        return false;
    }

    const bool registered = api->RegisterProvider(plugin, providerName, OptiProvider_FfxVk, Resolve, nullptr);
    Log(registered ? OptiLog_Info : OptiLog_Error,
        registered ? "[2RadeonNR Vulkan] registered Vulkan host callback plugin"
                   : "[2RadeonNR Vulkan] host rejected Vulkan callback plugin registration");
    return registered;
}
