#include "vulkan_interop.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dxcore.h>
#include <wrl/client.h>
#include "../nr_backend_config.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace TwoRadeonNrVk {
namespace {

using Microsoft::WRL::ComPtr;

ComPtr<IDXGIAdapter1> FindAdapter(const uint8_t (&luid)[VK_LUID_SIZE], HRESULT& result) {
    static_assert(sizeof(LUID) == VK_LUID_SIZE);
    LUID id{};
    std::memcpy(&id, luid, sizeof(id));
    ComPtr<IDXGIFactory4> factory;
    result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(result)) {
        result = factory->EnumAdapterByLuid(id, IID_PPV_ARGS(&adapter));
    }
    return adapter;
}

void ReportFormats(PFN_vkGetPhysicalDeviceImageFormatProperties2 query, VkPhysicalDevice physical,
                   LogLine log) {
    if (!query) {
        log("[2RadeonNR Vulkan] physical device format query unavailable");
        return;
    }

    for (VkFormat format : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
                            VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT,
                            VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_SFLOAT}) {
        VkPhysicalDeviceExternalImageFormatInfo external{};
        external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;

        VkPhysicalDeviceImageFormatInfo2 image{};
        image.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        image.pNext = &external;
        image.format = format;
        image.type = VK_IMAGE_TYPE_2D;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

        VkExternalImageFormatProperties sharing{};
        sharing.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        VkImageFormatProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        properties.pNext = &sharing;

        const VkResult result = query(physical, &image, &properties);
        char message[256];
        std::snprintf(message, sizeof(message),
                      "[2RadeonNR Vulkan] D3D12 resource format=%u query=%d features=0x%x compatible=0x%x "
                      "max=%ux%u",
                      unsigned(format), int(result), sharing.externalMemoryProperties.externalMemoryFeatures,
                      sharing.externalMemoryProperties.compatibleHandleTypes,
                      properties.imageFormatProperties.maxExtent.width,
                      properties.imageFormatProperties.maxExtent.height);
        log(message);
    }
}

} // namespace

HRESULT CreateInteropDevices(VkInstance instance, VkPhysicalDevice physical,
                             ID3D12Device** render, ID3D12Device** worker, LogLine log) {
    if (!instance || !physical || !render || !worker) return E_INVALIDARG;
    *render = *worker = nullptr;
    HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    if (!loader) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        GetProcAddress(loader, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        GetProcAddress(loader, "vkGetPhysicalDeviceProperties2"));
    if (!enumerate || !properties) return E_NOINTERFACE;

    const auto identity = [properties](VkPhysicalDevice device, LUID& luid) {
        VkPhysicalDeviceIDProperties id{};
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 info{};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        info.pNext = &id;
        properties(device, &info);
        if (!id.deviceLUIDValid) return false;
        std::memcpy(&luid, id.deviceLUID, sizeof(luid));
        return true;
    };
    const auto same = [](const LUID& a, const LUID& b) {
        return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
    };

    LUID renderId{};
    if (!identity(physical, renderId)) return DXGI_ERROR_UNSUPPORTED;
    uint32_t count = 0;
    if (enumerate(instance, &count, nullptr) != VK_SUCCESS || !count) return DXGI_ERROR_NOT_FOUND;
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance, &count, devices.data()) != VK_SUCCESS) return E_FAIL;
    devices.resize(count);

    ComPtr<IDXCoreAdapterFactory> core;
    HRESULT hr = DXCoreCreateAdapterFactory(IID_PPV_ARGS(&core));
    if (FAILED(hr)) return hr;
    const auto hardware = [&core](const LUID& luid, DXCoreHardwareID& id) {
        ComPtr<IDXCoreAdapter> adapter;
        bool physicalAdapter = false;
        return SUCCEEDED(core->GetAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::IsHardware, &physicalAdapter)) &&
            physicalAdapter && SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::HardwareID, &id));
    };

    DXCoreHardwareID renderHardware{};
    if (!hardware(renderId, renderHardware)) return DXGI_ERROR_NOT_FOUND;

    LUID workerId{};
    DXCoreHardwareID workerHardware{};
    int preferred = 0;
    bool renderVisible = false;
    for (const auto gpu : devices) {
        LUID luid{};
        if (!identity(gpu, luid)) continue;
        if (same(luid, renderId)) {
            renderVisible = true;
            continue;
        }
        DXCoreHardwareID id{};
        if (!hardware(luid, id) || !NrBackend::matches(NrBackend::current(),id.vendorID,renderId,luid)) continue;
        const int rank = NrBackend::nvidia() ? 1 : id.deviceID == 0x7550 ? 3 : (id.deviceID & 0xff00) == 0x7500 ? 2 : 1;
        if (rank <= preferred) continue;
        preferred = rank;
        workerId = luid;
        workerHardware = id;
    }

    if (!renderVisible || !preferred) {
        if (log) log("[2RadeonNR Vulkan] no verified distinct target worker in the game's Vulkan device list");
        return DXGI_ERROR_NOT_FOUND;
    }

    HMODULE sysD3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto sysCreateDevice = sysD3d12
        ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(sysD3d12, "D3D12CreateDevice"))
        : nullptr;
    const auto create = [&same, sysCreateDevice](const LUID& luid, ComPtr<ID3D12Device>& device) -> HRESULT {
        if (!sysCreateDevice) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        uint8_t bytes[VK_LUID_SIZE]{};
        std::memcpy(bytes, &luid, sizeof(luid));
        HRESULT result = E_FAIL;
        auto adapter = FindAdapter(bytes, result);
        if (!adapter) return FAILED(result) ? result : DXGI_ERROR_NOT_FOUND;
        result = sysCreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        if (FAILED(result)) return result;
        return same(device->GetAdapterLuid(), luid) ? S_OK : DXGI_ERROR_INVALID_CALL;
    };
    ComPtr<ID3D12Device> renderDevice, workerDevice;
    hr = create(renderId, renderDevice);
    if (SUCCEEDED(hr)) hr = create(workerId, workerDevice);
    if (FAILED(hr)) return hr;

    if (log) {
        char message[256]{};
        std::snprintf(message, sizeof(message),
                      "[2RadeonNR Vulkan] verified render=%04x:%04x LUID=%08lx:%08lx "
                      "worker=%04x:%04x LUID=%08lx:%08lx",
                      renderHardware.vendorID, renderHardware.deviceID,
                      static_cast<unsigned long>(renderId.HighPart), static_cast<unsigned long>(renderId.LowPart),
                      workerHardware.vendorID, workerHardware.deviceID,
                      static_cast<unsigned long>(workerId.HighPart), static_cast<unsigned long>(workerId.LowPart));
        log(message);
    }
    *render = renderDevice.Detach();
    *worker = workerDevice.Detach();
    return S_OK;
}

void ReportDevice(VkPhysicalDevice physical, VkDevice device, PFN_vkGetDeviceProcAddr deviceProc,
                  LogLine log) {
    HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
    if (!vulkan || !physical || !device || !deviceProc) {
        log("[2RadeonNR Vulkan] Vulkan device information unavailable");
        return;
    }

    const auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        GetProcAddress(vulkan, "vkGetPhysicalDeviceProperties2"));
    if (!getProperties) {
        log("[2RadeonNR Vulkan] vkGetPhysicalDeviceProperties2 unavailable");
        return;
    }

    VkPhysicalDeviceIDProperties id{};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &id;
    getProperties(physical, &properties);

    HRESULT adapterResult = E_NOINTERFACE;
    auto adapter = id.deviceLUIDValid ? FindAdapter(id.deviceLUID, adapterResult) : nullptr;
    DXGI_ADAPTER_DESC1 desc{};
    const HRESULT descResult = adapter ? adapter->GetDesc1(&desc) : adapterResult;
    char message[384];
    std::snprintf(message, sizeof(message),
                  "[2RadeonNR Vulkan] device=%s vendor=0x%x pciDevice=0x%x api=%u.%u LUID=%08lx:%08lx "
                  "luidValid=%u dxgiMatch=0x%08lx",
                  properties.properties.deviceName, properties.properties.vendorID,
                  properties.properties.deviceID, VK_API_VERSION_MAJOR(properties.properties.apiVersion),
                  VK_API_VERSION_MINOR(properties.properties.apiVersion),
                  static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                  static_cast<unsigned long>(desc.AdapterLuid.LowPart), id.deviceLUIDValid,
                  static_cast<unsigned long>(descResult));
    log(message);

    const auto queryFormat = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        GetProcAddress(vulkan, "vkGetPhysicalDeviceImageFormatProperties2"));
    ReportFormats(queryFormat, physical, log);

    const auto querySemaphore = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        GetProcAddress(vulkan, "vkGetPhysicalDeviceExternalSemaphoreProperties"));
    VkSemaphoreTypeCreateInfo type{};
    type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkPhysicalDeviceExternalSemaphoreInfo external{};
    external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
    external.pNext = &type;
    external.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    VkExternalSemaphoreProperties semaphore{};
    semaphore.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
    if (querySemaphore) querySemaphore(physical, &external, &semaphore);
    std::snprintf(message, sizeof(message),
                  "[2RadeonNR Vulkan] fence query=%s features=0x%x importProc=%u memoryProc=%u",
                  querySemaphore ? "available" : "missing", semaphore.externalSemaphoreFeatures,
                  unsigned(deviceProc(device, "vkImportSemaphoreWin32HandleKHR") != nullptr),
                  unsigned(deviceProc(device, "vkGetMemoryWin32HandlePropertiesKHR") != nullptr));
    log(message);
}

} // namespace TwoRadeonNrVk
