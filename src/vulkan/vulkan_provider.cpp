#include "ffx_api_min.h"
#include "optiscaler_plugin.h"
#include "vulkan_b_worker.h"
#include "vulkan_fault_trace.h"
#include "vulkan_interop.h"
#include "vulkan_present_host.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>

namespace {

constexpr char providerName[] = "2RadeonNR Vulkan";
constexpr ffxStructType_t backendVkV2 = 0x01000003u;

struct VulkanBackend {
    ffxApiHeader header;
    VkDevice device;
    VkPhysicalDevice physicalDevice;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
};

struct FidelityFx {
    HMODULE module{};
    PfnFfxCreateContext create{};
    PfnFfxDestroyContext destroy{};
    PfnFfxConfigure configure{};
    PfnFfxQuery query{};
    PfnFfxDispatch dispatch{};
};

const OptiPluginApi* hostApi = nullptr;
OptiPlugin* hostPlugin = nullptr;
FidelityFx ffx;
std::once_flag backendLoad;
std::atomic_uint64_t dispatchCount{};
std::mutex contextMutex;
std::unordered_map<ffxContext, uint32_t> contextFlags;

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

const ffxCreateContextDescUpscale* FindUpscaleCreateDesc(const ffxApiHeader* header) {
    for (unsigned i = 0; header && i != 32; ++i, header = header->pNext) {
        if (header->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) {
            return reinterpret_cast<const ffxCreateContextDescUpscale*>(header);
        }
    }
    return nullptr;
}

void LoadBackend() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&backendLoad), &self)) {
        Log(OptiLog_Error, "[2RadeonNR Vulkan] cannot locate the plugin module");
        return;
    }

    wchar_t moduleName[32768];
    const DWORD length = GetModuleFileNameW(self, moduleName, ARRAYSIZE(moduleName));
    if (length == 0 || length == ARRAYSIZE(moduleName)) {
        Log(OptiLog_Error, "[2RadeonNR Vulkan] cannot resolve the plugin path");
        return;
    }

    const auto optiDir = std::filesystem::path(moduleName).parent_path().parent_path();
    auto path = optiDir / L"amd_fidelityfx_upscaler_vk_2radeonnr.dll";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        path = optiDir / L"amd_fidelityfx_upscaler_vk.dll";
    }
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) {
        char message[160];
        std::snprintf(message, sizeof(message),
                      "[2RadeonNR Vulkan] load amd_fidelityfx_upscaler_vk.dll failed, Win32=%lu",
                      GetLastError());
        Log(OptiLog_Error, message);
        return;
    }

    FidelityFx exports{
        module,
        reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext")),
        reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext")),
        reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure")),
        reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery")),
        reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch")),
    };
    if (!exports.create || !exports.destroy || !exports.configure || !exports.query || !exports.dispatch) {
        FreeLibrary(module);
        Log(OptiLog_Error, "[2RadeonNR Vulkan] incomplete Vulkan FidelityFX exports");
        return;
    }
    ffx = exports;
    Log(OptiLog_Info, "[2RadeonNR Vulkan] SDK Vulkan upscaler resolved");
}

const VulkanBackend* FindVulkanBackend(const ffxApiHeader* header) {
    for (unsigned i = 0; header && i != 32; ++i, header = header->pNext) {
        if (header->type == backendVkV2) {
            return reinterpret_cast<const VulkanBackend*>(header);
        }
    }
    return nullptr;
}

ffxReturnCode_t Create(ffxContext* context, ffxCreateContextDescHeader* desc,
                       const ffxAllocationCallbacks* callbacks) {
    const auto result = ffx.create(context, desc, callbacks);
    char message[256];
    std::snprintf(message, sizeof(message), "[2RadeonNR Vulkan] ffxCreateContext result=%u", result);
    Log(result == FFX_API_RETURN_OK ? OptiLog_Info : OptiLog_Error, message);
    if (result != FFX_API_RETURN_OK || !context || !*context) {
        return result;
    }

    uint32_t createFlags = 0;
    if (const auto* upscaleDesc = FindUpscaleCreateDesc(desc)) {
        createFlags = upscaleDesc->flags;
    }
    {
        std::lock_guard lock(contextMutex);
        contextFlags[*context] = createFlags;
    }

    ffxQueryGetProviderVersion version{};
    version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const auto versionResult = ffx.query(context, &version.header);
    std::snprintf(message, sizeof(message),
                  "[2RadeonNR Vulkan] active provider query=%u id=%llx name=%s",
                  versionResult, static_cast<unsigned long long>(version.versionId),
                  version.versionName ? version.versionName : "(unknown)");
    Log(OptiLog_Info, message);

    if (const auto* backend = FindVulkanBackend(desc)) {
        TwoRadeonNrVk::ReportDevice(backend->physicalDevice, backend->device, backend->getDeviceProcAddr, LogInfoLine);
        TwoRadeonNrVk::OnFfxCreate(*context, backend->physicalDevice, backend->device, backend->getDeviceProcAddr,
                             createFlags, LogInfoLine);
    } else {
        Log(OptiLog_Warn, "[2RadeonNR Vulkan] Vulkan V2 device descriptor absent");
    }
    return result;
}

ffxReturnCode_t Destroy(ffxContext* context, const ffxAllocationCallbacks* callbacks) {
    if (context && *context) {
        TwoRadeonNrVk::OnFfxDestroy(*context);
        std::lock_guard lock(contextMutex);
        contextFlags.erase(*context);
    }
    return ffx.destroy(context, callbacks);
}

ffxReturnCode_t Dispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    if (desc && desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE && context && *context) {
        ffxDispatchDescUpscale localDesc = *reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
        TwoRadeonNrVk::DispatchRestoreState restore{};
        const auto action = TwoRadeonNrVk::BeforeFfxDispatch(*context, localDesc, restore);
        const ffxReturnCode_t result = ffx.dispatch(context, desc);
        TwoRadeonNrVk::AfterFfxDispatch(*context, localDesc, restore, result);

        const uint64_t frame = dispatchCount.fetch_add(1, std::memory_order_relaxed) + 1;
        TwoRadeonNrVk::TraceVulkanFault(TwoRadeonNrVk::VulkanFaultEvent::UpscaleRecord,
                                 {TwoRadeonNrVk::TraceId(localDesc.commandList), TwoRadeonNrVk::TraceId(*context),
                                  frame, result, TwoRadeonNrVk::TraceId(localDesc.color.resource),
                                  TwoRadeonNrVk::TraceId(localDesc.output.resource), static_cast<uint64_t>(action),
                                  TwoRadeonNrVk::TraceId(localDesc.motionVectors.resource),
                                  TwoRadeonNrVk::TraceId(localDesc.depth.resource)});
        if (frame <= 3 || frame % 300 == 0) {
            char message[320];
            std::snprintf(message, sizeof(message),
                          "[2RadeonNR Vulkan] ffxDispatch frame=%llu result=%u render=%ux%u output=%ux%u "
                          "format=%u/%u mv=%s depth=%s reset=%u action=%d",
                          static_cast<unsigned long long>(frame), result, localDesc.renderSize.width,
                          localDesc.renderSize.height, localDesc.upscaleSize.width, localDesc.upscaleSize.height,
                          localDesc.color.description.format, localDesc.output.description.format,
                          localDesc.motionVectors.resource ? "yes" : "missing",
                          localDesc.depth.resource ? "yes" : "missing", static_cast<unsigned>(localDesc.reset),
                          static_cast<int>(action));
            Log(result == FFX_API_RETURN_OK ? OptiLog_Info : OptiLog_Error, message);
        }
        return result;
    }
    return ffx.dispatch(context, desc);
}

HMODULE GetFfxBackendModule() {
    return ffx.module;
}

const TwoRadeonNrVkPresentCallbacks* GetPresentCallbacks() {
    return TwoRadeonNrVk::PresentCallbacks(LogInfoLine);
}

void* Resolve(void*, const char* name) {
    if (!name) return nullptr;
    if (std::strcmp(name, "OptiGetVulkanPresentCallbacks") == 0) return reinterpret_cast<void*>(GetPresentCallbacks);
    std::call_once(backendLoad, LoadBackend);
    if (!ffx.create) return nullptr;
    if (std::strcmp(name, "OptiGetFfxBackendModule") == 0) return reinterpret_cast<void*>(GetFfxBackendModule);
    if (std::strcmp(name, "ffxCreateContext") == 0) return reinterpret_cast<void*>(Create);
    if (std::strcmp(name, "ffxDispatch") == 0) return reinterpret_cast<void*>(Dispatch);
    if (std::strcmp(name, "ffxDestroyContext") == 0) return reinterpret_cast<void*>(Destroy);
    if (std::strcmp(name, "ffxConfigure") == 0) return reinterpret_cast<void*>(ffx.configure);
    if (std::strcmp(name, "ffxQuery") == 0) return reinterpret_cast<void*>(ffx.query);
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
        registered ? "[2RadeonNR Vulkan] registered Vulkan FidelityFX provider"
                   : "[2RadeonNR Vulkan] host rejected Vulkan FidelityFX provider registration");
    return registered;
}
