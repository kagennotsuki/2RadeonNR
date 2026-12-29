#include "vulkan_shared_resources.h"
#include "vulkan_present_copy.h"
#include "vulkan_b_worker.h"
#include "vulkan_interop.h"
#include "vulkan_compute.h"
#ifdef NR_VK_HUD_PROBE
#include "vulkan_hud_auto.h"
#include "vulkan_hud_auto_verify.inl"
#endif

#include <dxgi1_6.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

class VulkanInstance {
public:
    ~VulkanInstance() {
        if (device && destroyDevice) destroyDevice(device, nullptr);
        if (instance && destroyInstance) destroyInstance(instance, nullptr);
        if (loader) FreeLibrary(loader);
    }

    template<class Fn>
    Fn Proc(const char* name) const {
        return reinterpret_cast<Fn>(getInstanceProc(instance, name));
    }

    HMODULE loader{};
    PFN_vkGetInstanceProcAddr getInstanceProc{};
    VkInstance instance{};
    PFN_vkDestroyInstance destroyInstance{};
    VkDevice device{};
    PFN_vkDestroyDevice destroyDevice{};
    uint32_t queueFamily{};
};

bool CheckVk(VkResult result, const char* where) {
    if (result == VK_SUCCESS) return true;
    std::printf("%s: VkResult=%d\n", where, int(result));
    return false;
}

bool CheckDx(HRESULT result, const char* where) {
    if (SUCCEEDED(result)) return true;
    std::printf("%s: HRESULT=0x%08lx\n", where, static_cast<unsigned long>(result));
    return false;
}

bool CheckInterop(const TwoRadeonNrVk::InteropResult& result) {
    if (result) return true;
    std::printf("%s: VkResult=%d HRESULT=0x%08lx\n", result.operation, int(result.vk),
                static_cast<unsigned long>(result.dx));
    return false;
}

bool InitVulkan(VulkanInstance& vk, bool presentProbe) {
    vk.loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!vk.loader) {
        std::printf("Vulkan loader unavailable: Win32=%lu\n", GetLastError());
        return false;
    }
    vk.getInstanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(vk.loader, "vkGetInstanceProcAddr"));
    if (!vk.getInstanceProc) return false;
    const auto createInstance = vk.Proc<PFN_vkCreateInstance>("vkCreateInstance");
    if (!createInstance) return false;

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "2RadeonNR Vulkan interop probe";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    constexpr const char* wsi[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    if (presentProbe) {
        info.enabledExtensionCount = ARRAYSIZE(wsi);
        info.ppEnabledExtensionNames = wsi;
    }
    if (!CheckVk(createInstance(&info, nullptr, &vk.instance), "vkCreateInstance")) return false;
    vk.destroyInstance = vk.Proc<PFN_vkDestroyInstance>("vkDestroyInstance");
    return vk.destroyInstance != nullptr;
}

VkPhysicalDevice FindPhysical(const VulkanInstance& vk, const LUID& luid) {
    const auto enumerate = vk.Proc<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
    const auto properties = vk.Proc<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2");
    if (!enumerate || !properties) return VK_NULL_HANDLE;
    uint32_t count = 0;
    if (!CheckVk(enumerate(vk.instance, &count, nullptr), "enumerate Vulkan physical devices") ||
        !count) return VK_NULL_HANDLE;
    std::vector<VkPhysicalDevice> devices(count);
    if (!CheckVk(enumerate(vk.instance, &count, devices.data()), "read Vulkan physical devices")) {
        return VK_NULL_HANDLE;
    }
    devices.resize(count);
    for (auto device : devices) {
        VkPhysicalDeviceIDProperties identity{};
        identity.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props.pNext = &identity;
        properties(device, &props);
        std::printf("Vulkan physical device: %s LUID valid=%u\n", props.properties.deviceName, identity.deviceLUIDValid);
        if (identity.deviceLUIDValid && std::memcmp(identity.deviceLUID, &luid, sizeof(luid)) == 0) {
            std::printf("Vulkan render adapter: %s\n", props.properties.deviceName);
            return device;
        }
    }
    return VK_NULL_HANDLE;
}

bool InitDevice(VulkanInstance& vk, VkPhysicalDevice physical, TwoRadeonNrVk::InteropDevice& access,
                bool presentProbe) {
    const auto queues =
        vk.Proc<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
    const auto enumerateExtensions =
        vk.Proc<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    const auto features = vk.Proc<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2");
    const auto memory = vk.Proc<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
    const auto create = vk.Proc<PFN_vkCreateDevice>("vkCreateDevice");
    access.deviceProc = vk.Proc<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    if (!queues || !enumerateExtensions || !features || !memory || !create || !access.deviceProc) return false;

    constexpr const char* required[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                                        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
                                        VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const uint32_t requiredCount = presentProbe ? ARRAYSIZE(required) : ARRAYSIZE(required) - 1;
    uint32_t count = 0;
    if (!CheckVk(enumerateExtensions(physical, nullptr, &count, nullptr), "enumerate Vulkan extensions") ||
        !count) return false;
    std::vector<VkExtensionProperties> extensions(count);
    if (!CheckVk(enumerateExtensions(physical, nullptr, &count, extensions.data()), "read Vulkan extensions")) {
        return false;
    }
    extensions.resize(count);
    for (uint32_t i = 0; i < requiredCount; ++i) {
        const auto* name = required[i];
        if (std::none_of(extensions.begin(), extensions.end(), [name](const auto& extension) {
                return std::strcmp(extension.extensionName, name) == 0;
            })) {
            std::printf("Missing Vulkan device extension: %s\n", name);
            return false;
        }
    }

    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{};
    timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    VkPhysicalDeviceFeatures2 hardware{};
    hardware.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    hardware.pNext = &timeline;
    features(physical, &hardware);
    if (!timeline.timelineSemaphore) {
        std::puts("Vulkan timeline semaphores unavailable");
        return false;
    }

    count = 0;
    queues(physical, &count, nullptr);
    if (!count) return false;
    std::vector<VkQueueFamilyProperties> families(count);
    queues(physical, &count, families.data());
    families.resize(count);
    const auto family = std::find_if(families.begin(), families.end(), [](const auto& value) {
        return value.queueCount && (value.queueFlags & VK_QUEUE_GRAPHICS_BIT);
    });
    if (family == families.end()) return false;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    vk.queueFamily = static_cast<uint32_t>(family - families.begin());
    queue.queueFamilyIndex = vk.queueFamily;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &timeline;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = requiredCount;
    info.ppEnabledExtensionNames = required;
    if (!CheckVk(create(physical, &info, nullptr, &vk.device), "vkCreateDevice")) return false;

    vk.destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(access.deviceProc(vk.device, "vkDestroyDevice"));
    if (!vk.destroyDevice) return false;
    access.device = vk.device;
    memory(physical, &access.memoryProperties);
    return true;
}

ComPtr<ID3D12Resource> CreateSharedTexture(ID3D12Device* render, DXGI_FORMAT format, UINT height, UINT width = 64,
                                           D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    properties.CreationNodeMask = properties.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    ComPtr<ID3D12Resource> texture;
    if (!CheckDx(render->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_SHARED, &desc,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)),
                 "create same-adapter D3D12 texture")) return nullptr;
    return texture;
}

bool ProbeTexture(ID3D12Device* render, const TwoRadeonNrVk::InteropDevice& access, DXGI_FORMAT dxFormat,
                  VkFormat vkFormat, const char* label) {
    const auto texture = CreateSharedTexture(render, dxFormat, 32);
    if (!texture) return false;
    TwoRadeonNrVk::SharedImage image;
    if (!CheckInterop(image.Open(access, texture.Get(), vkFormat,
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))) return false;
    std::printf("Shared image imported: %s\n", label);
    return true;
}

bool ProbeFence(ID3D12Device* render, const TwoRadeonNrVk::InteropDevice& access) {
    ComPtr<ID3D12Fence> fence;
    if (!CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)),
                 "create same-adapter D3D12 fence")) return false;
    TwoRadeonNrVk::SharedFence bridge;
    if (!CheckInterop(bridge.Open(access, fence.Get()))) return false;

    const auto read = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(
        access.deviceProc(access.device, "vkGetSemaphoreCounterValue"));
    const auto signal = reinterpret_cast<PFN_vkSignalSemaphore>(
        access.deviceProc(access.device, "vkSignalSemaphore"));
    if (!read || !signal) return false;
    uint64_t value = 0;
    if (!CheckDx(fence->Signal(1), "D3D12 host signal") ||
        !CheckVk(read(access.device, bridge.Semaphore(), &value), "Vulkan read imported fence") || value != 1) {
        std::printf("D3D12 to Vulkan fence value: %llu (expected 1)\n", static_cast<unsigned long long>(value));
        return false;
    }

    VkSemaphoreSignalInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
    info.semaphore = bridge.Semaphore();
    info.value = 2;
    if (!CheckVk(signal(access.device, &info), "Vulkan host signal") || fence->GetCompletedValue() != 2) {
        std::printf("Vulkan to D3D12 fence value: %llu (expected 2)\n",
                    static_cast<unsigned long long>(fence->GetCompletedValue()));
        return false;
    }

    std::puts("Imported fence values passed 1 -> 2 in both directions.");
    return true;
}

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heap,
                                       D3D12_RESOURCE_STATES initialState, UINT64 bytes) {
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = heap;
    properties.CreationNodeMask = properties.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> result;
    if (!CheckDx(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, initialState,
                                                 nullptr, IID_PPV_ARGS(&result)), "allocate probe buffer")) {
        return nullptr;
    }
    return result;
}

struct CopyQueue {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;

    bool Init(ID3D12Device* device) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        return CheckDx(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "create copy queue") &&
               CheckDx(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)), "create copy allocator") &&
               CheckDx(device->CreateCommandList(0, desc.Type, allocator.Get(), nullptr,
                                                  IID_PPV_ARGS(&list)), "create copy list");
    }

    bool Submit() const {
        if (!CheckDx(list->Close(), "close copy list")) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        return true;
    }
};

bool WaitForCopy(ID3D12Fence* fence, uint64_t value = 1) {
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    const HRESULT r = fence->SetEventOnCompletion(value, event);
    const bool completed = SUCCEEDED(r) && WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 &&
                           fence->GetCompletedValue() == value;
    CloseHandle(event);
    if (!completed) std::puts("Worker readback fence did not complete.");
    return completed;
}

struct PixelTransfer {
    ID3D12Resource* texture;
    ID3D12Fence* ready;
    const unsigned char* pixel;
    size_t pixelSize;
    uint64_t readyValue = 1;
};

bool ProbeCrossAdapter(ID3D12Device* sender, ID3D12Device* receiver, const char* direction,
                       const PixelTransfer* pixels = nullptr) {
    D3D12_HEAP_DESC heapDesc{};
    heapDesc.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    heapDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heapDesc.Properties.CreationNodeMask = heapDesc.Properties.VisibleNodeMask = 1;
    heapDesc.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
    ComPtr<ID3D12Heap> sendHeap;
    if (!CheckDx(sender->CreateHeap(&heapDesc, IID_PPV_ARGS(&sendHeap)), "create cross-adapter heap")) return false;
    HANDLE handle = nullptr;
    if (!CheckDx(sender->CreateSharedHandle(sendHeap.Get(), nullptr, GENERIC_ALL, nullptr, &handle),
                 "share cross-adapter heap")) return false;
    ComPtr<ID3D12Heap> receiveHeap;
    const HRESULT opened = receiver->OpenSharedHandle(handle, IID_PPV_ARGS(&receiveHeap));
    CloseHandle(handle);
    if (!CheckDx(opened, "open cross-adapter heap on receiver")) return false;

    constexpr UINT64 bytes = 4096;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    ComPtr<ID3D12Resource> sendBuffer, receiveBuffer;
    if (!CheckDx(sender->CreatePlacedResource(sendHeap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                                               nullptr, IID_PPV_ARGS(&sendBuffer)), "place sender buffer") ||
        !CheckDx(receiver->CreatePlacedResource(receiveHeap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_PPV_ARGS(&receiveBuffer)), "place receiver buffer")) {
        return false;
    }
    const auto readback = CreateBuffer(receiver, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, bytes);
    if (!readback) return false;

    unsigned char expected[bytes];
    const D3D12_RANGE noRead{0, 0};
    void* mapped = nullptr;
    ComPtr<ID3D12Resource> upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    if (pixels) {
        const auto imageDesc = pixels->texture->GetDesc();
        UINT64 imageBytes = 0;
        sender->GetCopyableFootprints(&imageDesc, 0, 1, 0, &layout, nullptr, nullptr, &imageBytes);
        if (imageBytes != bytes || layout.Footprint.RowPitch != imageDesc.Width * pixels->pixelSize) {
            std::puts("Unexpected shared image pitch or byte size.");
            return false;
        }
        for (UINT64 i = 0; i < bytes; ++i) expected[i] = pixels->pixel[i % pixels->pixelSize];
    } else {
        upload = CreateBuffer(sender, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, bytes);
        if (!upload) return false;
        for (UINT64 i = 0; i < bytes; ++i) expected[i] = static_cast<unsigned char>((i * 17 + 11) % 251);
        if (!CheckDx(upload->Map(0, &noRead, &mapped), "map probe upload")) return false;
        std::memcpy(mapped, expected, sizeof(expected));
        upload->Unmap(0, nullptr);
    }

    ComPtr<ID3D12Fence> sendFence, receiveFence, done;
    if (!CheckDx(sender->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER,
                                     IID_PPV_ARGS(&sendFence)), "create cross-adapter fence") ||
        !CheckDx(receiver->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)), "create readback fence")) {
        return false;
    }
    handle = nullptr;
    if (!CheckDx(sender->CreateSharedHandle(sendFence.Get(), nullptr, GENERIC_ALL, nullptr, &handle),
                 "share cross-adapter fence")) return false;
    const HRESULT fenceOpened = receiver->OpenSharedHandle(handle, IID_PPV_ARGS(&receiveFence));
    CloseHandle(handle);
    if (!CheckDx(fenceOpened, "open cross-adapter fence on receiver")) return false;

    CopyQueue source, target;
    if (!source.Init(sender) || !target.Init(receiver)) return false;
    if (pixels) {
        D3D12_TEXTURE_COPY_LOCATION input{};
        input.pResource = pixels->texture;
        input.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION output{};
        output.pResource = sendBuffer.Get();
        output.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        output.PlacedFootprint = layout;
        source.list->CopyTextureRegion(&output, 0, 0, 0, &input, nullptr);
        if (!CheckDx(source.queue->Wait(pixels->ready, pixels->readyValue), "wait for Vulkan pixels on sender")) return false;
    } else {
        source.list->CopyBufferRegion(sendBuffer.Get(), 0, upload.Get(), 0, bytes);
    }
    target.list->CopyBufferRegion(readback.Get(), 0, receiveBuffer.Get(), 0, bytes);
    if (!source.Submit() ||
        !CheckDx(source.queue->Signal(sendFence.Get(), 1), "signal sender copy") ||
        !CheckDx(target.queue->Wait(receiveFence.Get(), 1), "wait for sender on receiver") ||
        !target.Submit() || !CheckDx(target.queue->Signal(done.Get(), 1), "signal readback") ||
        !WaitForCopy(done.Get())) return false;

    const D3D12_RANGE readRange{0, bytes};
    if (!CheckDx(readback->Map(0, &readRange, &mapped), "map receiver readback")) return false;
    const bool exact = std::memcmp(mapped, expected, sizeof(expected)) == 0;
    readback->Unmap(0, &noRead);
    std::printf("Cross-adapter GPU copy %s: %s (%llu bytes).\n", direction, exact ? "byte-exact" : "mismatch",
                static_cast<unsigned long long>(bytes));
    return exact;
}
template<class Fn>
Fn DeviceProc(const TwoRadeonNrVk::InteropDevice& access, const char* name) {
    return reinterpret_cast<Fn>(access.deviceProc(access.device, name));
}

bool WriteVulkanPixels(const TwoRadeonNrVk::InteropDevice& access, uint32_t family,
                       VkImage image, VkSemaphore ready) {
    const auto createPool = DeviceProc<PFN_vkCreateCommandPool>(access, "vkCreateCommandPool");
    const auto destroyPool = DeviceProc<PFN_vkDestroyCommandPool>(access, "vkDestroyCommandPool");
    const auto allocate = DeviceProc<PFN_vkAllocateCommandBuffers>(access, "vkAllocateCommandBuffers");
    const auto begin = DeviceProc<PFN_vkBeginCommandBuffer>(access, "vkBeginCommandBuffer");
    const auto barrier = DeviceProc<PFN_vkCmdPipelineBarrier>(access, "vkCmdPipelineBarrier");
    const auto clear = DeviceProc<PFN_vkCmdClearColorImage>(access, "vkCmdClearColorImage");
    const auto end = DeviceProc<PFN_vkEndCommandBuffer>(access, "vkEndCommandBuffer");
    const auto getQueue = DeviceProc<PFN_vkGetDeviceQueue>(access, "vkGetDeviceQueue");
    const auto submit = DeviceProc<PFN_vkQueueSubmit>(access, "vkQueueSubmit");
    const auto queueIdle = DeviceProc<PFN_vkQueueWaitIdle>(access, "vkQueueWaitIdle");
    if (!createPool || !destroyPool || !allocate || !begin || !barrier || !clear || !end ||
        !getQueue || !submit || !queueIdle) return false;

    VkQueue queue{};
    getQueue(access.device, family, 0, &queue);
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = family;
    VkCommandPool pool{};
    if (!CheckVk(createPool(access.device, &poolInfo, nullptr, &pool), "create Vulkan pixel command pool")) {
        return false;
    }

    const bool written = [&] {
        VkCommandBufferAllocateInfo commandInfo{};
        commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        commandInfo.commandPool = pool;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        VkCommandBuffer command{};
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!CheckVk(allocate(access.device, &commandInfo, &command), "allocate Vulkan pixel command") ||
            !CheckVk(begin(command, &beginInfo), "begin Vulkan pixel command")) return false;

        VkImageMemoryBarrier imageBarrier{};
        imageBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        imageBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        imageBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageBarrier.srcQueueFamilyIndex = imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imageBarrier.image = image;
        imageBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, nullptr, 0, nullptr, 1, &imageBarrier);
        const VkClearColorValue color{{0.0f, 1.0f, 0.0f, 1.0f}};
        clear(command, image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &imageBarrier.subresourceRange);

        imageBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        imageBarrier.dstAccessMask = 0;
        imageBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageBarrier.srcQueueFamilyIndex = family;
        imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                0, nullptr, 0, nullptr, 1, &imageBarrier);
        if (!CheckVk(end(command), "end Vulkan pixel command")) return false;

        const uint64_t value = 1;
        VkTimelineSemaphoreSubmitInfo timeline{};
        timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &value;
        VkSubmitInfo submission{};
        submission.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submission.pNext = &timeline;
        submission.commandBufferCount = 1;
        submission.pCommandBuffers = &command;
        submission.signalSemaphoreCount = 1;
        submission.pSignalSemaphores = &ready;
        return CheckVk(submit(queue, 1, &submission, VK_NULL_HANDLE), "submit Vulkan pixel clear") &&
               CheckVk(queueIdle(queue), "retire Vulkan pixel command");
    }();
    destroyPool(access.device, pool, nullptr);
    return written;
}

bool ProbeVulkanPixels(ID3D12Device* render, ID3D12Device* worker, const TwoRadeonNrVk::InteropDevice& access,
                       uint32_t family, DXGI_FORMAT dxFormat, VkFormat vkFormat, const char* direction,
                       const unsigned char* pixel, size_t pixelSize) {
    const auto texture = CreateSharedTexture(render, dxFormat, static_cast<UINT>(4096 / (64 * pixelSize)));
    if (!texture) return false;
    TwoRadeonNrVk::SharedImage image;
    if (!CheckInterop(image.Open(access, texture.Get(), vkFormat, VK_IMAGE_USAGE_TRANSFER_DST_BIT))) return false;

    ComPtr<ID3D12Fence> ready;
    TwoRadeonNrVk::SharedFence fence;
    if (!CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready)), "create Vulkan pixel fence") ||
        !CheckInterop(fence.Open(access, ready.Get())) ||
        !WriteVulkanPixels(access, family, image.Image(), fence.Semaphore())) return false;
    if (ready->GetCompletedValue() < 1 && !WaitForCopy(ready.Get())) {
        std::puts("Vulkan pixel transfer fence did not signal D3D12.");
        return false;
    }
    const PixelTransfer pixels{texture.Get(), ready.Get(), pixel, pixelSize};
    return ProbeCrossAdapter(render, worker, direction, &pixels);
}
// Exercise the provider's submit contract directly, with a host-signalled gate so
// checks before GPU completion are deterministic even on an idle machine.
#ifndef NR_VK_HUD_PROBE
bool ProbeBatchCache(VkPhysicalDevice physical, const TwoRadeonNrVk::InteropDevice& access, uint32_t family,
                     ID3D12Device* render, ID3D12Device* worker) {
    const auto src = CreateSharedTexture(render, DXGI_FORMAT_R8G8B8A8_UNORM, 16);
    const auto dst = CreateSharedTexture(render, DXGI_FORMAT_R8G8B8A8_UNORM, 16);
    TwoRadeonNrVk::SharedImage input, output;
    const auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!src || !dst || !CheckInterop(input.Open(access, src.Get(), VK_FORMAT_R8G8B8A8_UNORM, usage)) ||
        !CheckInterop(output.Open(access, dst.Get(), VK_FORMAT_R8G8B8A8_UNORM, usage))) return false;
    ComPtr<ID3D12Fence> gate;
    TwoRadeonNrVk::SharedFence gateVk;
    if (FAILED(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&gate))) ||
        !CheckInterop(gateVk.Open(access, gate.Get()))) return false;
    TwoRadeonNrVk::VulkanComputeBridge bridge;
    if (!bridge.Init(physical, access.device, access.deviceProc, render, [](const char* s){std::puts(s);})) return false;
    VkQueue queue{};
    DeviceProc<PFN_vkGetDeviceQueue>(access,"vkGetDeviceQueue")(access.device,family,0,&queue);
    VkCommandPool pool{};
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = family;
    const bool ok = [&] {
        if (!CheckVk(DeviceProc<PFN_vkCreateCommandPool>(access,"vkCreateCommandPool")(access.device,&pi,nullptr,&pool),"batch pool")) return false;
        VkCommandBuffer cmd[5]{};
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool=pool;
        ai.commandBufferCount=5;
        ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        if (!CheckVk(DeviceProc<PFN_vkAllocateCommandBuffers>(access,"vkAllocateCommandBuffers")(access.device,&ai,cmd),"batch buffers")) return false;
        const auto begin=DeviceProc<PFN_vkBeginCommandBuffer>(access,"vkBeginCommandBuffer");
        const auto end=DeviceProc<PFN_vkEndCommandBuffer>(access,"vkEndCommandBuffer");
        const auto barrier=DeviceProc<PFN_vkCmdPipelineBarrier>(access,"vkCmdPipelineBarrier");
        const auto clear=DeviceProc<PFN_vkCmdClearColorImage>(access,"vkCmdClearColorImage");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        auto transition = [&](VkCommandBuffer c, VkImage img, bool release) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.image=img;
            b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
            b.oldLayout=release ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout=VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex=release ? family : VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex=release ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
            b.srcAccessMask=release ? VK_ACCESS_MEMORY_WRITE_BIT : 0;
            b.dstAccessMask=release ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier(c,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
        };
        using Batch=TwoRadeonNrVk::VulkanComputeBridge::Batch;
        auto submit = [&](VkCommandBuffer* buffers, uint32_t count, uint64_t waitValue, Batch& batch) {
            VkSemaphore signal{}, wait=gateVk.Semaphore();
            uint64_t value{};
            if (!bridge.PrepareSubmit(queue,count,buffers,&signal,&value,batch)) { std::puts("No completion returned by PrepareSubmit"); return false; }
            VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            timeline.waitSemaphoreValueCount=timeline.signalSemaphoreValueCount=1;
            timeline.pWaitSemaphoreValues=&waitValue;
            timeline.pSignalSemaphoreValues=&value;
            const VkPipelineStageFlags stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.pNext=&timeline;
            si.waitSemaphoreCount=si.signalSemaphoreCount=1;
            si.pWaitSemaphores=&wait;
            si.pWaitDstStageMask=&stage;
            si.pSignalSemaphores=&signal;
            si.commandBufferCount=count;
            si.pCommandBuffers=buffers;
            const auto result=DeviceProc<PFN_vkQueueSubmit>(access,"vkQueueSubmit")(queue,1,&si,VK_NULL_HANDLE);
            bridge.FinishSubmit(batch,result);
            return CheckVk(result,"batch submit");
        };
        auto retire = [&](uint64_t value) {
            return SUCCEEDED(gate->Signal(value)) &&
                CheckVk(DeviceProc<PFN_vkQueueWaitIdle>(access,"vkQueueWaitIdle")(queue),"retire batch");
        };
        ffxDispatchDescUpscale d{};
        d.upscaleSize={64,16};
        d.renderSize={64,16};
        d.output.resource=reinterpret_cast<void*>(input.Image());
        d.output.state=FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        d.output.description.format=FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
        d.color=d.output;
        d.color.description.width=64;
        d.color.description.height=16;
        int captures[2]{};
        for (int i=0;i<2;++i) {
            if (begin(cmd[i],&bi)!=VK_SUCCESS) return false;
            d.commandList=cmd[i];
            if (!i) {
                transition(cmd[i],input.Image(),false);
                const VkClearColorValue green{{0,1,0,1}};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
                clear(cmd[i],input.Image(),VK_IMAGE_LAYOUT_GENERAL,&green,1,&range);
                if (!bridge.CopyOutputToCache(d)) return false;
            }
            captures[i]=bridge.RecordCaptureA(d,0,i+1);
            if (captures[i]<0 || end(cmd[i])!=VK_SUCCESS) return false;
        }
        Batch first{};
        if (bridge.CacheReady()) return false; // recorded only, not yet submitted -> must not be ready
        if (captures[0]==captures[1] || !submit(cmd,2,1,first)) return false;
        for (int i:captures) {
            auto* slot=bridge.Slot(i);
            if (!first.capture[i] || slot->readyValue!=first.value || slot->readyDx!=first.fence) return false;
        }
        std::printf("Pending batch value=%llu completed=%llu cache=%d\n", first.value, first.fence->GetCompletedValue(), bridge.CacheReady());
        // Match DX12 A3::ProcessCache: once submitted on the game queue, same-queue pipelined
        // reads are immediately allowed while the write is still in flight on GPU.
        if (!bridge.CacheReady() || first.fence->GetCompletedValue()>=first.value ||
            !retire(1) || !WaitForCopy(first.fence.Get(),first.value) || !bridge.CacheReady()) return false;
        std::puts("Two captures and cache write share one GPU completion; submitted cache ready for pipelined read.");
        if (begin(cmd[2],&bi)!=VK_SUCCESS) return false;
        d.commandList=cmd[2];
        d.output.resource=reinterpret_cast<void*>(output.Image());
        transition(cmd[2],output.Image(),false);
        // Supply a known completed output, then use the same acquire/release pair as
        // the FSR callback. A transfer read stands in for the opaque SDK dispatch.
        auto* reader=bridge.Slot(captures[0]);
        CopyQueue producer;
        ComPtr<ID3D12Fence> produced;
        if (!producer.Init(render) || FAILED(render->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&produced)))) return false;
        producer.list->CopyResource(reader->aComposedOut.Get(),reader->aColorIn.Get());
        if (!producer.Submit() || FAILED(producer.queue->Signal(produced.Get(),1)) || !WaitForCopy(produced.Get())) return false;
        auto consumer=d;
        bridge.AcquireCompletedAForFsr(cmd[2],captures[0],consumer,false);
        const auto image=reinterpret_cast<VkImage>(consumer.color.resource);
        if (image!=reader->aComposedOutVk.Image()) return false;
        VkImageMemoryBarrier readBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        readBarrier.image=image;
        readBarrier.oldLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        readBarrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        readBarrier.srcQueueFamilyIndex=readBarrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        readBarrier.srcAccessMask=VK_ACCESS_SHADER_READ_BIT;
        readBarrier.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
        readBarrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        barrier(cmd[2],VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&readBarrier);
        VkImageCopy copy{};
        copy.srcSubresource=copy.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.extent={64,16,1};
        DeviceProc<PFN_vkCmdCopyImage>(access,"vkCmdCopyImage")(cmd[2],image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            output.Image(),VK_IMAGE_LAYOUT_GENERAL,1,&copy);
        std::swap(readBarrier.oldLayout,readBarrier.newLayout);
        std::swap(readBarrier.srcAccessMask,readBarrier.dstAccessMask);
        barrier(cmd[2],VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,nullptr,0,nullptr,1,&readBarrier);
        bridge.ReleaseCompletedAAfterFsr(cmd[2],captures[0]);
        VkMemoryBarrier beforeClear{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        beforeClear.srcAccessMask=beforeClear.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier(cmd[2],VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&beforeClear,0,nullptr,0,nullptr);
        const VkClearColorValue red{{1,0,0,1}};
        clear(cmd[2],output.Image(),VK_IMAGE_LAYOUT_GENERAL,&red,1,&readBarrier.subresourceRange);
        if (!bridge.PlaybackCacheToOutput(d)) return false;
        transition(cmd[2],output.Image(),true);
        Batch replay{};
        if (end(cmd[2])!=VK_SUCCESS || !submit(cmd+2,1,2,replay)) return false;
        // Pipelined read must NOT block subsequent reads or a concurrent write into another pool slot.
        if (!replay.read[captures[0]] || replay.capture[captures[0]] || reader->fsrReadFence!=replay.fence ||
            reader->fsrReadValue!=replay.value || replay.fence!=first.fence || replay.value<=first.value ||
            replay.fence->GetCompletedValue()>=replay.value || !bridge.CacheReady()) return false;
        // While replay (read of slot 0) is still blocked on gate=2, record a pipelined write into slot 1.
        d.commandList=cmd[3];
        d.output=d.color;
        if (begin(cmd[3],&bi)!=VK_SUCCESS || !bridge.CopyOutputToCache(d) || end(cmd[3])!=VK_SUCCESS) return false;
        Batch pipelinedWrite{};
        if (!submit(cmd+3,1,2,pipelinedWrite)) return false;
        if (!retire(2) || !WaitForCopy(pipelinedWrite.fence.Get(),pipelinedWrite.value) || !bridge.CacheReady()) return false;
        const unsigned char green[]={0,255,0,255};
        const PixelTransfer pixels{dst.Get(),replay.fence.Get(),green,sizeof(green),replay.value};
        if (!ProbeCrossAdapter(render,worker,"batch cache replay",&pixels)) return false;
        std::puts("Pipelined read + concurrent pool write succeeded without blocking or invalidating cache.");
        // Verify invalidated write, failed submit, and abandoned unsubmitted cmd never publish or deadlock.
        bridge.InvalidateCache();
        if (bridge.CacheReady()) return false;
        d.output=d.color;
        for (int i=3;i<=4;++i) {
            d.commandList=cmd[i];
            if (begin(cmd[i],&bi)!=VK_SUCCESS || !bridge.CopyOutputToCache(d) || end(cmd[i])!=VK_SUCCESS) return false;
            Batch abandoned{};
            if (i==3) {
                if (!submit(cmd+i,1,3,abandoned)) return false;
                bridge.InvalidateCache();
                if (!retire(3) || !WaitForCopy(abandoned.fence.Get(),abandoned.value)) return false;
            } else {
                VkSemaphore sem{};
                uint64_t value{};
                if (!bridge.PrepareSubmit(queue,1,cmd+i,&sem,&value,abandoned)) return false;
                bridge.FinishSubmit(abandoned,VK_ERROR_OUT_OF_HOST_MEMORY);
            }
            if (bridge.CacheReady()) return false;
        }
        // Abandoned unsubmitted cmd[4] followed by InvalidateCache must not deadlock a fresh write on cmd[3].
        d.commandList=cmd[4];
        if (begin(cmd[4],&bi)!=VK_SUCCESS || !bridge.CopyOutputToCache(d) || end(cmd[4])!=VK_SUCCESS) return false;
        bridge.InvalidateCache();
        d.commandList=cmd[3];
        if (begin(cmd[3],&bi)!=VK_SUCCESS || !bridge.CopyOutputToCache(d) || end(cmd[3])!=VK_SUCCESS) return false;
        Batch recovered{};
        if (!submit(cmd+3,1,4,recovered) || !retire(4) || !WaitForCopy(recovered.fence.Get(),recovered.value) || !bridge.CacheReady()) return false;
        std::puts("Read completion tracked without a capture; invalidated, failed, and abandoned writes handled cleanly.");
        return true;
    }();
    gate->Signal(4);
    DeviceProc<PFN_vkQueueWaitIdle>(access,"vkQueueWaitIdle")(queue);
    if (pool) DeviceProc<PFN_vkDestroyCommandPool>(access,"vkDestroyCommandPool")(access.device,pool,nullptr);
    bridge.Shutdown(access.device);
    return ok;
}
#endif
struct PresentProbe {
    explicit PresentProbe(VulkanInstance& instance) : vk(instance) {}
    ~PresentProbe() {
        if (queue) queueIdle(queue);
        for (auto semaphore : rendered) {
            if (semaphore) destroySemaphore(vk.device, semaphore, nullptr);
        }
        if (acquired) destroySemaphore(vk.device, acquired, nullptr);
        if (renderDone) destroySemaphore(vk.device, renderDone, nullptr);
        if (fence) destroyFence(vk.device, fence, nullptr);
        if (pool) destroyPool(vk.device, pool, nullptr);
        if (swapchain) destroySwapchain(vk.device, swapchain, nullptr);
        if (surface) destroySurface(vk.instance, surface, nullptr);
        if (window) DestroyWindow(window);
    }

    VulkanInstance& vk;
    HWND window{};
    VkSurfaceKHR surface{};
    VkSwapchainKHR swapchain{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkSemaphore acquired{}, renderDone{};
    VkFence fence{};
    std::vector<VkSemaphore> rendered;
    PFN_vkDestroySurfaceKHR destroySurface{};
    PFN_vkDestroySwapchainKHR destroySwapchain{};
    PFN_vkDestroyCommandPool destroyPool{};
    PFN_vkDestroySemaphore destroySemaphore{};
    PFN_vkDestroyFence destroyFence{};
    PFN_vkQueueWaitIdle queueIdle{};
};

bool ProbePresentCopy(VulkanInstance& vk, VkPhysicalDevice physical, const TwoRadeonNrVk::InteropDevice& access,
                      ID3D12Device* render, ID3D12Device* worker) {
    PresentProbe probe(vk);
    const auto createSurface = vk.Proc<PFN_vkCreateWin32SurfaceKHR>("vkCreateWin32SurfaceKHR");
    const auto getSupport = vk.Proc<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>("vkGetPhysicalDeviceSurfaceSupportKHR");
    const auto getCaps = vk.Proc<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
        "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    const auto getFormats = vk.Proc<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>("vkGetPhysicalDeviceSurfaceFormatsKHR");
    probe.destroySurface = vk.Proc<PFN_vkDestroySurfaceKHR>("vkDestroySurfaceKHR");
    if (!createSurface || !getSupport || !getCaps || !getFormats || !probe.destroySurface) return false;

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    probe.window = CreateWindowExW(0, L"STATIC", L"2RadeonNR Vulkan present probe", WS_POPUP,
                                   0, 0, 64, 16, nullptr, nullptr, instance, nullptr);
    if (!probe.window) return false;
    VkWin32SurfaceCreateInfoKHR surfaceInfo{};
    surfaceInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    surfaceInfo.hinstance = instance;
    surfaceInfo.hwnd = probe.window;
    if (!CheckVk(createSurface(vk.instance, &surfaceInfo, nullptr, &probe.surface), "create probe surface")) {
        return false;
    }

    VkBool32 supported = VK_FALSE;
    VkSurfaceCapabilitiesKHR caps{};
    constexpr auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!CheckVk(getSupport(physical, vk.queueFamily, probe.surface, &supported), "query present queue") || !supported ||
        !CheckVk(getCaps(physical, probe.surface, &caps), "query surface capabilities") ||
        (caps.supportedUsageFlags & usage) != usage || caps.currentExtent.width != 64 || caps.currentExtent.height != 16) {
        std::printf("Test surface cannot present a 64x16 transfer image (extent=%ux%u, usage=0x%x).\n",
                    caps.currentExtent.width, caps.currentExtent.height, caps.supportedUsageFlags);
        return false;
    }

    uint32_t count = 0;
    if (!CheckVk(getFormats(physical, probe.surface, &count, nullptr), "count swapchain formats") || !count) return false;
    std::vector<VkSurfaceFormatKHR> formats(count);
    if (!CheckVk(getFormats(physical, probe.surface, &count, formats.data()), "query swapchain formats")) return false;
    const auto format = std::find_if(formats.begin(), formats.end(), [](const auto& entry) {
        return entry.format == VK_FORMAT_B8G8R8A8_UNORM || entry.format == VK_FORMAT_R8G8B8A8_UNORM;
    });
    if (format == formats.end()) return false;
    const DXGI_FORMAT dxFormat = format->format == VK_FORMAT_B8G8R8A8_UNORM ?
        DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;

    const auto createSwapchain = DeviceProc<PFN_vkCreateSwapchainKHR>(access, "vkCreateSwapchainKHR");
    const auto swapImages = DeviceProc<PFN_vkGetSwapchainImagesKHR>(access, "vkGetSwapchainImagesKHR");
    const auto acquire = DeviceProc<PFN_vkAcquireNextImageKHR>(access, "vkAcquireNextImageKHR");
    const auto present = DeviceProc<PFN_vkQueuePresentKHR>(access, "vkQueuePresentKHR");
    const auto createPool = DeviceProc<PFN_vkCreateCommandPool>(access, "vkCreateCommandPool");
    const auto resetPool = DeviceProc<PFN_vkResetCommandPool>(access, "vkResetCommandPool");
    const auto allocate = DeviceProc<PFN_vkAllocateCommandBuffers>(access, "vkAllocateCommandBuffers");
    const auto begin = DeviceProc<PFN_vkBeginCommandBuffer>(access, "vkBeginCommandBuffer");
    const auto end = DeviceProc<PFN_vkEndCommandBuffer>(access, "vkEndCommandBuffer");
    const auto clear = DeviceProc<PFN_vkCmdClearColorImage>(access, "vkCmdClearColorImage");
    const auto getQueue = DeviceProc<PFN_vkGetDeviceQueue>(access, "vkGetDeviceQueue");
    const auto submit = DeviceProc<PFN_vkQueueSubmit>(access, "vkQueueSubmit");
    const auto createSemaphore = DeviceProc<PFN_vkCreateSemaphore>(access, "vkCreateSemaphore");
    const auto createFence = DeviceProc<PFN_vkCreateFence>(access, "vkCreateFence");
    const auto resetFence = DeviceProc<PFN_vkResetFences>(access, "vkResetFences");
    const TwoRadeonNrVk::PresentCopyCommands copy{
        DeviceProc<PFN_vkCmdPipelineBarrier>(access, "vkCmdPipelineBarrier"),
        DeviceProc<PFN_vkCmdCopyImage>(access, "vkCmdCopyImage")};
    probe.destroySwapchain = DeviceProc<PFN_vkDestroySwapchainKHR>(access, "vkDestroySwapchainKHR");
    probe.destroyPool = DeviceProc<PFN_vkDestroyCommandPool>(access, "vkDestroyCommandPool");
    probe.destroySemaphore = DeviceProc<PFN_vkDestroySemaphore>(access, "vkDestroySemaphore");
    probe.destroyFence = DeviceProc<PFN_vkDestroyFence>(access, "vkDestroyFence");
    probe.queueIdle = DeviceProc<PFN_vkQueueWaitIdle>(access, "vkQueueWaitIdle");
    if (!createSwapchain || !swapImages || !acquire || !present || !createPool || !resetPool || !allocate ||
        !begin || !end || !clear || !getQueue || !submit || !createSemaphore || !createFence || !resetFence ||
        !copy.barrier || !copy.copyImage || !probe.destroySwapchain || !probe.destroyPool || !probe.destroySemaphore ||
        !probe.destroyFence || !probe.queueIdle) return false;
    getQueue(vk.device, vk.queueFamily, 0, &probe.queue);

    VkSwapchainCreateInfoKHR swapInfo{};
    swapInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapInfo.surface = probe.surface;
    swapInfo.minImageCount = caps.minImageCount;
    swapInfo.imageFormat = format->format;
    swapInfo.imageColorSpace = format->colorSpace;
    swapInfo.imageExtent = caps.currentExtent;
    swapInfo.imageArrayLayers = 1;
    swapInfo.imageUsage = usage;
    swapInfo.preTransform = caps.currentTransform;
    swapInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swapInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    swapInfo.clipped = VK_TRUE;
    if (!CheckVk(createSwapchain(vk.device, &swapInfo, nullptr, &probe.swapchain), "create probe swapchain") ||
        !CheckVk(swapImages(vk.device, probe.swapchain, &count, nullptr), "count swapchain images") || !count) return false;
    std::vector<VkImage> images(count);
    if (!CheckVk(swapImages(vk.device, probe.swapchain, &count, images.data()), "get swapchain images")) return false;

    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = vk.queueFamily;
    if (!CheckVk(createSemaphore(vk.device, &semInfo, nullptr, &probe.acquired), "create acquire semaphore") ||
        !CheckVk(createSemaphore(vk.device, &semInfo, nullptr, &probe.renderDone), "create render semaphore") ||
        !CheckVk(createFence(vk.device, &fenceInfo, nullptr, &probe.fence), "create capture fence") ||
        !CheckVk(createPool(vk.device, &poolInfo, nullptr, &probe.pool), "create capture command pool")) return false;
    probe.rendered.resize(count);
    for (auto& semaphore : probe.rendered) {
        if (!CheckVk(createSemaphore(vk.device, &semInfo, nullptr, &semaphore), "create per-image present semaphore")) {
            return false;
        }
    }

    VkCommandBufferAllocateInfo commands{};
    commands.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commands.commandPool = probe.pool;
    commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commands.commandBufferCount = 2;
    VkCommandBuffer lists[2]{};
    if (!CheckVk(allocate(vk.device, &commands, lists), "allocate render and capture commands")) return false;

    const auto texture = CreateSharedTexture(render, dxFormat, 16);
    if (!texture) return false;
    TwoRadeonNrVk::SharedImage bridgeImage;
    ComPtr<ID3D12Fence> ready;
    TwoRadeonNrVk::SharedFence bridgeFence;
    ComPtr<ID3D12Fence> consumed;
    TwoRadeonNrVk::SharedFence consumedBridge;
    if (!CheckInterop(bridgeImage.Open(access, texture.Get(), format->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ||
        !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready)), "create present bridge fence") ||
        !CheckInterop(bridgeFence.Open(access, ready.Get())) ||
        !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&consumed)), "create capture retirement fence") ||
        !CheckInterop(consumedBridge.Open(access, consumed.Get()))) return false;

    constexpr VkPipelineStageFlags allCommands = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
#ifdef NR_VK_HUD_PROBE
    TwoRadeonNrVkPresentInfo vf{};
    vf.device=vk.device;vf.physical=physical;vf.deviceProc=access.deviceProc;
    vf.swapchain=probe.swapchain;vf.queue=probe.queue;vf.extent=swapInfo.imageExtent;
    vf.format=swapInfo.imageFormat;vf.instance=vk.instance;
    if(!VkHud::arm(vf,images)){std::puts("HUD arm failed");return false;}
    struct RetireHud {
        PresentProbe& probe;
        VkDevice dev;
        ~RetireHud(){probe.queueIdle(probe.queue);VkHud::release(dev,probe.swapchain);}
    } retireHud{probe,vk.device};
#endif
    std::vector<bool> presented(count);
    uint32_t repeated = 0;
    for (uint32_t frame = 0; frame < count + 2; ++frame) {
        uint32_t index = 0;
        const auto acquired = acquire(vk.device, probe.swapchain, 2000000000u, probe.acquired, VK_NULL_HANDLE, &index);
        if (acquired != VK_SUBOPTIMAL_KHR && !CheckVk(acquired, "acquire probe image")) return false;
        if (!CheckVk(resetPool(vk.device, probe.pool, 0), "reset capture command pool") ||
            !CheckVk(resetFence(vk.device, 1, &probe.fence), "reset capture fence")) return false;
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!CheckVk(begin(lists[0], &beginInfo), "begin probe render commands")) return false;
        VkImageMemoryBarrier image{};
        image.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        image.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        image.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        image.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        image.srcQueueFamilyIndex = image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        image.image = images[index];
        image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        copy.barrier(lists[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                     0, nullptr, 0, nullptr, 1, &image);
        const VkClearColorValue color{{0.0f, float(frame % 2), 0.0f, 1.0f}};
        clear(lists[0], image.image, image.newLayout, &color, 1, &image.subresourceRange);
#ifdef NR_VK_HUD_PROBE
        // Capture alternating green/black. Overwrite the actual backbuffer with red.
        // The cross-adapter pixel check below must still see the pre-overlay color.
        VkHud::List list{};
        VkHud::snapshot(lists[0],list,image.image,image.newLayout);
        const VkClearColorValue overlay{{1.f,0.f,0.f,1.f}};
        clear(lists[0],image.image,image.newLayout,&overlay,1,&image.subresourceRange);
#endif
        image.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        image.dstAccessMask = 0;
        image.oldLayout = image.newLayout;
        image.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        copy.barrier(lists[0], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                     0, nullptr, 0, nullptr, 1, &image);
        if (!CheckVk(end(lists[0]), "end probe render commands") ||
            !CheckVk(begin(lists[1], &beginInfo), "begin probe capture commands")) return false;

#ifdef NR_VK_HUD_PROBE
        TwoRadeonNrVk::RecordPresentCopy(copy, lists[1], {VkHud::st.backs.at(images[index]).snap,
            bridgeImage.Image(), swapInfo.imageExtent, vk.queueFamily, frame>0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL});
#else
        TwoRadeonNrVk::RecordPresentCopy(copy, lists[1], {images[index], bridgeImage.Image(), swapInfo.imageExtent,
                                                   vk.queueFamily, frame > 0});
#endif
        if (!CheckVk(end(lists[1]), "end probe capture commands")) return false;
        VkSubmitInfo renderSubmit{};
        renderSubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        renderSubmit.waitSemaphoreCount = 1;
        renderSubmit.pWaitSemaphores = &probe.acquired;
        renderSubmit.pWaitDstStageMask = &allCommands;
        renderSubmit.commandBufferCount = 1;
        renderSubmit.pCommandBuffers = &lists[0];
        renderSubmit.signalSemaphoreCount = 1;
        renderSubmit.pSignalSemaphores = &probe.renderDone;
        if (!CheckVk(submit(probe.queue, 1, &renderSubmit, VK_NULL_HANDLE), "submit probe render")) return false;

        VkPresentInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &probe.renderDone;
        info.swapchainCount = 1;
        info.pSwapchains = &probe.swapchain;
        info.pImageIndices = &index;
        const uint64_t readyValue = frame + 1;
        const TwoRadeonNrVk::PresentCopySync sync{probe.rendered[index], bridgeFence.Semaphore(),
                                            consumedBridge.Semaphore(), readyValue, frame, probe.fence};
        if (!CheckVk(TwoRadeonNrVk::SubmitPresentCopy(submit, probe.queue, lists[1], info, sync), "submit present capture")) {
            return false;
        }
        info.pWaitSemaphores = &probe.rendered[index];
        const auto result = present(probe.queue, &info);
        const auto idle = probe.queueIdle(probe.queue);
        if ((result != VK_SUBOPTIMAL_KHR && !CheckVk(result, "present copied image")) ||
            !CheckVk(idle, "retire probe present queue")) return false;
        if (presented[index]) ++repeated;
        presented[index] = true;

        const unsigned char pixel[] = {0, static_cast<unsigned char>(255 * (frame % 2)), 0, 255};
        const PixelTransfer transfer{texture.Get(), ready.Get(), pixel, sizeof(pixel), readyValue};
        if (ready->GetCompletedValue() < readyValue && !WaitForCopy(ready.Get(), readyValue)) {
            const uint64_t completed = ready->GetCompletedValue();
            std::printf("Present frame %u image %u bridge completed=%llu expected=%llu.\n", frame, index,
                        static_cast<unsigned long long>(completed), static_cast<unsigned long long>(readyValue));
            return false;
        }
        if (!ProbeCrossAdapter(render, worker, "Vulkan swapchain -> 9070 XT", &transfer) ||
            !CheckDx(consumed->Signal(readyValue), "retire D3D12 read of present capture")) return false;
    }

    std::printf("Presented %u captured frames, reused a per-image semaphore %u times.\n", count + 2, repeated);
    return repeated > 0;
}
#ifndef NR_VK_HUD_PROBE
bool ProbeBWorker(VulkanInstance& vk, const TwoRadeonNrVk::InteropDevice& access, ID3D12Device* render,
                  ID3D12Device* worker, bool composeOnly, bool showWindow, int cycles) {
    const HMODULE library = LoadLibraryExW(L"2radeonnr_vulkan_worker.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!library) {
        std::printf("Load B worker failed: Win32=%lu\n", GetLastError());
        return false;
    }
    const auto start = reinterpret_cast<decltype(&TwoRadeonNrVulkanBStartWithDevices)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBStartWithDevices"));
    const auto submit = reinterpret_cast<decltype(&TwoRadeonNrVulkanBSubmit)>(GetProcAddress(library, "TwoRadeonNrVulkanBSubmit"));
    const auto poll = reinterpret_cast<decltype(&TwoRadeonNrVulkanBPoll)>(GetProcAddress(library, "TwoRadeonNrVulkanBPoll"));
    const auto visible = reinterpret_cast<decltype(&TwoRadeonNrVulkanBSetVisible)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBSetVisible"));
    const auto presented = reinterpret_cast<decltype(&TwoRadeonNrVulkanBPresented)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBPresented"));
    const auto composed = reinterpret_cast<decltype(&TwoRadeonNrVulkanBCompletedComposition)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBCompletedComposition"));
    const auto stop = reinterpret_cast<decltype(&TwoRadeonNrVulkanBStop)>(GetProcAddress(library, "TwoRadeonNrVulkanBStop"));
    if (!start || !submit || !poll || !visible || !presented || !stop || (composeOnly && !composed)) {
        FreeLibrary(library);
        return false;
    }

    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"2RadeonNR Vulkan B worker probe",
                                  WS_POPUP, area.right - 40, area.bottom - 32, 32, 18,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
        FreeLibrary(library);
        return false;
    }

    if (showWindow) {
        ShowWindow(window, SW_SHOWNOACTIVATE);
        UpdateWindow(window);
    }
    const auto progress = (composeOnly && !showWindow) ? composed : presented;
    bool allOk = true;
    for (int cycle = 0; cycle < cycles && allOk; ++cycle) {
        const bool ok = [&] {
            const auto texture = CreateSharedTexture(render, DXGI_FORMAT_B8G8R8A8_UNORM, 720, 1280);
            if (!texture) return false;
            ComPtr<ID3D12Fence> ready, retired;
            TwoRadeonNrVk::SharedImage image;
            TwoRadeonNrVk::SharedFence fence;
            if (!CheckInterop(image.Open(access, texture.Get(), VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ||
                !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready)), "create worker input fence") ||
                !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&retired)), "create worker retirement fence") ||
                !CheckInterop(fence.Open(access, ready.Get())) ||
                !WriteVulkanPixels(access, vk.queueFamily, image.Image(), fence.Semaphore()) ||
                !CheckDx(start(render, worker, texture.Get(), window, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709), "start B worker")) {
                return false;
            }
            visible(TRUE);
            bool sent = true;
            int frame = 1;
            const auto modelDeadline = GetTickCount64() + 150000;
            UINT64 last = 0;
            unsigned completions = 0;
            for (; completions < 2 && GetTickCount64() < modelDeadline; ++frame) {
                const TwoRadeonNrVulkanBInput input{texture.Get(), ready.Get(), 1, retired.Get(), static_cast<uint64_t>(frame), frame};
                const HRESULT accepted = submit(&input);
                if (accepted != S_OK || !WaitForCopy(retired.Get(), input.retiredValue)) {
                    std::printf("Submit B frame %d: HRESULT=0x%08lx\n", frame, static_cast<unsigned long>(accepted));
                    sent = false;
                    break;
                }
                const auto deadline = GetTickCount64() + 180;
                while (progress() <= last && GetTickCount64() < deadline) {
                    poll();
                    MSG msg{};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    Sleep(10);
                }
                if (const auto done = progress(); done > last) {
                    last = done;
                    ++completions;
                }
            }
            const UINT64 total = presented();
            const UINT64 compFence = composed ? composed() : 0;
            visible(FALSE);
            const TwoRadeonNrVulkanBInput hidden{texture.Get(), ready.Get(), 1, retired.Get(), static_cast<uint64_t>(frame), frame};
            const bool skipped = submit(&hidden) == S_FALSE;
            const bool stopped = CheckDx(stop(), "stop B worker");
            std::printf("Cycle %d: B worker DComp frames=%llu, hidden input skipped=%u.\n", cycle + 1,
                        static_cast<unsigned long long>(total), static_cast<unsigned>(skipped));
            if (composeOnly) {
                std::printf("Cycle %d: B worker completed real NR compositions=%u, last compose fence=%llu.\n",
                            cycle + 1, completions, static_cast<unsigned long long>(showWindow ? compFence : last));
            }
            return sent && completions >= 2 && ((composeOnly && !showWindow) ? total == 0 : total >= 2) && skipped && stopped;
        }();
        allOk = allOk && ok;
    }

    const auto finalize = reinterpret_cast<decltype(&TwoRadeonNrVulkanFinalize)>(
        GetProcAddress(library, "TwoRadeonNrVulkanFinalize"));
    const bool finalized = finalize && CheckDx(finalize(), "finalize B worker process");
    DestroyWindow(window);
    return allOk && finalized;
}

bool ProbeABSwitch(VulkanInstance& vk, const TwoRadeonNrVk::InteropDevice& access, ID3D12Device* render,
                   ID3D12Device* worker) {
    const HMODULE library = LoadLibraryExW(L"2radeonnr_vulkan_worker.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!library) {
        std::printf("Load worker failed for A/B switch probe: Win32=%lu\n", GetLastError());
        return false;
    }
    const auto bStart = reinterpret_cast<decltype(&TwoRadeonNrVulkanBStartWithDevices)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBStartWithDevices"));
    const auto bSubmit = reinterpret_cast<decltype(&TwoRadeonNrVulkanBSubmit)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBSubmit"));
    const auto bPoll = reinterpret_cast<decltype(&TwoRadeonNrVulkanBPoll)>(GetProcAddress(library, "TwoRadeonNrVulkanBPoll"));
    const auto bVisible = reinterpret_cast<decltype(&TwoRadeonNrVulkanBSetVisible)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBSetVisible"));
    const auto bComposed = reinterpret_cast<decltype(&TwoRadeonNrVulkanBCompletedComposition)>(
        GetProcAddress(library, "TwoRadeonNrVulkanBCompletedComposition"));
    const auto aStart = reinterpret_cast<decltype(&TwoRadeonNrVulkanAStartWithDevices)>(
        GetProcAddress(library, "TwoRadeonNrVulkanAStartWithDevices"));
    const auto aSubmit = reinterpret_cast<decltype(&TwoRadeonNrVulkanASubmit)>(
        GetProcAddress(library, "TwoRadeonNrVulkanASubmit"));
    const auto aPoll = reinterpret_cast<decltype(&TwoRadeonNrVulkanAPollAnswer)>(
        GetProcAddress(library, "TwoRadeonNrVulkanAPollAnswer"));
    const auto selectMode = reinterpret_cast<decltype(&TwoRadeonNrVulkanSelectMode)>(
        GetProcAddress(library, "TwoRadeonNrVulkanSelectMode"));
    const auto shutdownAll = reinterpret_cast<decltype(&TwoRadeonNrVulkanShutdownAll)>(
        GetProcAddress(library, "TwoRadeonNrVulkanShutdownAll"));
    if (!bStart || !bSubmit || !bPoll || !bVisible || !bComposed ||
        !aStart || !aSubmit || !aPoll || !selectMode || !shutdownAll) {
        std::puts("Missing worker exports for --ab-switch probe.");
        FreeLibrary(library);
        return false;
    }

    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"2RadeonNR Vulkan A/B switch probe",
                                  WS_POPUP, area.right - 40, area.bottom - 32, 32, 18,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
        FreeLibrary(library);
        return false;
    }

    bool ok = [&] {
        const auto texB = CreateSharedTexture(render, DXGI_FORMAT_B8G8R8A8_UNORM, 720, 1280);
        const auto texAIn = CreateSharedTexture(render, DXGI_FORMAT_R11G11B10_FLOAT, 720, 1280);
        const auto texAOut = CreateSharedTexture(render, DXGI_FORMAT_R11G11B10_FLOAT, 720, 1280,
                                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!texB || !texAIn || !texAOut) return false;

        // Seed texAIn with non-zero R11G11B10_FLOAT HDR pixels (~0.5, 0.5, 0.5 -> 0x70380380) and prepare readback of texAOut.
        const UINT aPitch = (1280u * 4u + 255u) & ~255u;
        const UINT64 aBytes = static_cast<UINT64>(aPitch) * 720u;
        const auto aUpload = CreateBuffer(render, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, aBytes);
        const auto aReadback = CreateBuffer(render, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, aBytes);
        CopyQueue cq{};
        if (!aUpload || !aReadback || !cq.Init(render)) return false;
        void* pUp = nullptr;
        if (!CheckDx(aUpload->Map(0, nullptr, &pUp), "map A upload")) return false;
        auto* rowPtr = static_cast<uint8_t*>(pUp);
        for (UINT y = 0; y < 720u; ++y) {
            auto* px = reinterpret_cast<uint32_t*>(rowPtr + static_cast<size_t>(y) * aPitch);
            for (UINT x = 0; x < 1280u; ++x) px[x] = 0x70380380u;
        }
        aUpload->Unmap(0, nullptr);
        {
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = aUpload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Footprint = {DXGI_FORMAT_R11G11B10_FLOAT, 1280, 720, 1, aPitch};
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = texAIn.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cq.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            ComPtr<ID3D12Fence> upFe;
            if (!CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&upFe)), "upFe") ||
                !cq.Submit() || !CheckDx(cq.queue->Signal(upFe.Get(), 1), "sig upload") ||
                !WaitForCopy(upFe.Get(), 1)) return false;
        }

        ComPtr<ID3D12Fence> readyB, retiredB, readyA, retiredA, composedReadyA;
        TwoRadeonNrVk::SharedImage imgB;
        TwoRadeonNrVk::SharedFence fenB;
        if (!CheckInterop(imgB.Open(access, texB.Get(), VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ||
            !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&readyB)), "B ready") ||
            !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&retiredB)), "B retired") ||
            !CheckInterop(fenB.Open(access, readyB.Get())) ||
            !WriteVulkanPixels(access, vk.queueFamily, imgB.Image(), fenB.Semaphore()) ||
            !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&readyA)), "A ready") ||
            !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&retiredA)), "A retired") ||
            !CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&composedReadyA)), "A composedReady")) {
            return false;
        }
        // Phase 1: Start B and verify real B composition works
        if (!CheckDx(bStart(render, worker, texB.Get(), window, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709), "start B")) {
            return false;
        }
        bVisible(TRUE);
        UINT64 lastB = bComposed();
        int frameB = 1;
        unsigned bDone = 0;
        const auto deadB1 = GetTickCount64() + 150000;
        for (; bDone < 2 && GetTickCount64() < deadB1; ++frameB) {
            const TwoRadeonNrVulkanBInput in{texB.Get(), readyB.Get(), 1, retiredB.Get(), static_cast<uint64_t>(frameB), frameB};
            if (bSubmit(&in) != S_OK || !WaitForCopy(retiredB.Get(), in.retiredValue)) return false;
            const auto d = GetTickCount64() + 180;
            while (bComposed() <= lastB && GetTickCount64() < d) { bPoll(); Sleep(10); }
            if (const auto c = bComposed(); c > lastB) { lastB = c; ++bDone; }
        }
        std::printf("AB-Switch Phase 1 (Form B): completions=%u\n", bDone);
        if (bDone < 2) return false;

        // Phase 2: Start Form A (R11G11B10_FLOAT HDR) alongside B, verify bridgeSlot propagation & non-black output
        if (!CheckDx(aStart(render, worker, 0, 0, 1280, 720, DXGI_FORMAT_R11G11B10_FLOAT), "start A alongside B") ||
            !CheckDx(selectMode(FALSE, TRUE, 0, 0), "switch B -> A")) {
            return false;
        }
        int frameA = 1;
        unsigned aDone = 0;
        int lastAFrame = -1;
        int lastBridgeSlot = -1;
        const auto deadA = GetTickCount64() + 30000;
        for (; aDone < 2 && GetTickCount64() < deadA; ++frameA) {
            TwoRadeonNrVulkanAInput in{};
            in.color = texAIn.Get();
            in.composedOut = texAOut.Get();
            in.ready = readyA.Get();
            in.readyValue = static_cast<uint64_t>(frameA);
            in.retired = retiredA.Get();
            in.retiredValue = static_cast<uint64_t>(frameA);
            in.composedReady = composedReadyA.Get();
            in.composedReadyValue = static_cast<uint64_t>(frameA);
            in.frame = frameA;
            in.preExposure = 1.0f;
            in.exposureScale = 1.0f;
            in.flags = TWO_RADEON_NR_VK_FLAG_HDR | TWO_RADEON_NR_VK_FLAG_METADATA_VALID;
            in.bridgeSlot = 4;
            if (!CheckDx(readyA->Signal(in.readyValue), "signal A input ready")) return false;
            const HRESULT sr = aSubmit(&in);
            if (FAILED(sr)) { std::printf("ASubmit failed 0x%08lx\n", sr); return false; }
            if (sr == S_OK && !WaitForCopy(retiredA.Get(), in.retiredValue)) return false;
            const auto d = GetTickCount64() + 250;
            while (GetTickCount64() < d) {
                TwoRadeonNrVulkanAAnswer ans{};
                if (aPoll(&ans) == S_OK && ans.frame > lastAFrame) {
                    lastAFrame = ans.frame;
                    lastBridgeSlot = ans.slot;
                    ++aDone;
                    break;
                }
                Sleep(10);
            }
        }
        // Verify texAOut (R11G11B10_FLOAT HDR composed output) contains non-zero pixels
        uint32_t centerPixel = 0;
        if (aDone >= 2 && lastBridgeSlot == 4) {
            if (!CheckDx(cq.allocator->Reset(), "reset readback alloc") ||
                !CheckDx(cq.list->Reset(cq.allocator.Get(), nullptr), "reset readback cl")) return false;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = texAOut.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = aReadback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R11G11B10_FLOAT, 1280, 720, 1, aPitch};
            cq.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            ComPtr<ID3D12Fence> rbFe;
            if (!CheckDx(render->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rbFe)), "rbFe") ||
                !cq.Submit() || !CheckDx(cq.queue->Signal(rbFe.Get(), 1), "sig rb") ||
                !WaitForCopy(rbFe.Get(), 1)) return false;
            void* pRb = nullptr;
            const D3D12_RANGE rr{0, aBytes};
            if (!CheckDx(aReadback->Map(0, &rr, &pRb), "map A readback")) return false;
            centerPixel = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pRb) + 360ull * aPitch)[640];
            const D3D12_RANGE wr{0, 0};
            aReadback->Unmap(0, &wr);
        }
        std::printf("AB-Switch Phase 2 (Form A after B->A): answers=%u lastFrame=%d bridgeSlot=%d centerPixel=0x%08x\n",
                    aDone, lastAFrame, lastBridgeSlot, centerPixel);
        if (aDone < 2 || lastBridgeSlot != 4 || centerPixel == 0) return false;

        // Hold the newer input at its producer fence while the consumer polls one frame late.
        const auto nextOut = CreateSharedTexture(render, DXGI_FORMAT_R11G11B10_FLOAT, 720, 1280,
                                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!nextOut) return false;
        TwoRadeonNrVulkanAInput delayed{};
        delayed.color = texAIn.Get();
        delayed.composedOut = nextOut.Get();
        delayed.ready = readyA.Get();
        delayed.retired = retiredA.Get();
        delayed.composedReady = composedReadyA.Get();
        delayed.frame = frameA;
        delayed.readyValue = delayed.retiredValue = delayed.composedReadyValue = UINT64(frameA);
        delayed.bridgeSlot = 3;
        delayed.preExposure = delayed.exposureScale = 1.0f;
        delayed.flags = TWO_RADEON_NR_VK_FLAG_HDR | TWO_RADEON_NR_VK_FLAG_METADATA_VALID;
        if (aSubmit(&delayed) != S_OK) return false;
        TwoRadeonNrVulkanAAnswer previous{};
        const HRESULT pollHr = aPoll(&previous);
        if (FAILED(readyA->Signal(delayed.readyValue)) || !WaitForCopy(retiredA.Get(), delayed.retiredValue)) return false;
        if (pollHr != S_OK || previous.frame != lastAFrame || previous.composedOut != texAOut.Get()) return false;
        std::printf("A delayed consumer: completed frame=%d while frame=%d pending.\n", previous.frame, frameA);

        // Phase 3: Switch A -> B and verify B continues cleanly without NgxBackendShutdown
        if (!CheckDx(selectMode(TRUE, TRUE, 0, 0), "switch A -> B")) return false;
        bVisible(TRUE);
        unsigned bDone2 = 0;
        const auto deadB2 = GetTickCount64() + 15000;
        for (; bDone2 < 2 && GetTickCount64() < deadB2; ++frameB) {
            const TwoRadeonNrVulkanBInput in{texB.Get(), readyB.Get(), 1, retiredB.Get(), static_cast<uint64_t>(frameB), frameB};
            if (bSubmit(&in) != S_OK || !WaitForCopy(retiredB.Get(), in.retiredValue)) return false;
            const auto d = GetTickCount64() + 180;
            while (bComposed() <= lastB && GetTickCount64() < d) { bPoll(); Sleep(10); }
            if (const auto c = bComposed(); c > lastB) { lastB = c; ++bDone2; }
        }
        std::printf("AB-Switch Phase 3 (Form B after A->B): completions=%u\n", bDone2);
        if (bDone2 < 2) return false;
        LARGE_INTEGER hz{}, begin{}, end{};
        QueryPerformanceFrequency(&hz);
        QueryPerformanceCounter(&begin);
        if (selectMode(TRUE, FALSE, 0, 0) != S_OK) return false;
        QueryPerformanceCounter(&end);
        const double offMs = 1000.0 * (end.QuadPart - begin.QuadPart) / hz.QuadPart;
        TwoRadeonNrVulkanBInput disabled{texB.Get(), readyB.Get(), 1, retiredB.Get(), UINT64(frameB), frameB};
        if (bSubmit(&disabled) != S_FALSE || selectMode(TRUE, TRUE, 0, 0) != S_OK) return false;
        std::printf("Same-mode NR OFF CPU duration %.3f ms, disabled input skipped.\n", offMs);
        ComPtr<ID3D12Fence> auxRetired;
        if (FAILED(render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&auxRetired)))) return false;
        for (const UINT width : {1920u, 3840u, 1920u}) {
            const UINT height = width * 9 / 16;
            if (selectMode(TRUE, TRUE, width, height) != S_OK) return false;
            auto mv = CreateSharedTexture(render, DXGI_FORMAT_R16G16_FLOAT, height, width);
            auto depth = CreateSharedTexture(render, DXGI_FORMAT_R32_FLOAT, height, width);
            if (!mv || !depth) return false;
            for (bool guides : {true, false}) {
                UINT64 before = bComposed();
                const auto deadline = GetTickCount64() + 150000;
                unsigned sent = 0;
                while (GetTickCount64() < deadline && (bComposed() <= before || sent < 3)) {
                    ++frameB;
                    TwoRadeonNrVulkanBInput in{texB.Get(), readyB.Get(), 1, retiredB.Get(), UINT64(frameB), frameB};
                    if (guides) {
                        in.mv = mv.Get();
                        in.depth = depth.Get();
                        in.auxReady = readyB.Get();
                        in.auxReadyValue = 1;
                        in.auxRetired = auxRetired.Get();
                        in.auxRetiredValue = UINT64(frameB);
                    }
                    const HRESULT hr = bSubmit(&in);
                    if (FAILED(hr)) return false;
                    if (hr == S_OK) {
                        if (!WaitForCopy(retiredB.Get(), in.retiredValue) ||
                            (guides && !WaitForCopy(auxRetired.Get(), in.auxRetiredValue))) return false;
                        ++sent;
                    }
                    bPoll();
                    Sleep(20);
                }
                std::printf("Resize %ux%u guides=%d accepted=%u fence=%llu->%llu\n",
                            width, height, int(guides), sent, before, bComposed());
                if (!sent || bComposed() <= before) return false;
            }
        }
        return CheckDx(shutdownAll(), "shutdownAll");
    }();

    DestroyWindow(window);
    return ok;
}
#endif
} // namespace

int main(int argc, char* argv[]) {
#ifdef NR_VK_HUD_PROBE
    if(!HudProbe::verify())return 1;
    if(argc==2 && !std::strcmp(argv[1],"--hud-rules"))return 0;
    if(argc!=2 || std::strcmp(argv[1],"--present"))return 2;
#endif
    const bool batchProbe = argc == 2 && std::strcmp(argv[1], "--batch-cache") == 0;
    const bool presentProbe = argc == 2 && std::strcmp(argv[1], "--present") == 0;
    const bool abSwitchProbe = argc == 2 && std::strcmp(argv[1], "--ab-switch") == 0;
    const bool composeRepeat = argc == 2 && std::strcmp(argv[1], "--b-compose-repeat") == 0;
    const bool composeVisible = argc == 2 && std::strcmp(argv[1], "--b-compose-visible") == 0;
    const bool composeProbe = composeRepeat || composeVisible || (argc == 2 && std::strcmp(argv[1], "--b-compose") == 0);
    const bool workerProbe = composeProbe || (argc == 2 && std::strcmp(argv[1], "--b-worker") == 0);
    const bool adapterProbe = argc == 2 && std::strcmp(argv[1], "--adapter-pair") == 0;
    ComPtr<IDXGIFactory1> factory;
    if (!CheckDx(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1")) return 2;
    ComPtr<IDXGIAdapter1> renderAdapter, workerAdapter;
    std::vector<std::pair<ComPtr<IDXGIAdapter1>, LUID>> renderCandidates, workerCandidates;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != 0x1002 ||
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        std::printf("AMD DXGI adapter: %ls pciDevice=0x%x LUID=%08lx:%08lx\n", desc.Description, desc.DeviceId,
                    static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                    static_cast<unsigned long>(desc.AdapterLuid.LowPart));
        if (desc.DeviceId == 0x744c && wcscmp(desc.Description, L"AMD Radeon RX 7900 XT") == 0) {
            renderCandidates.emplace_back(adapter, desc.AdapterLuid);
        } else if (desc.DeviceId == 0x7550 && wcscmp(desc.Description, L"AMD Radeon RX 9070 XT") == 0) {
            workerCandidates.emplace_back(adapter,desc.AdapterLuid);
        }
    }
    if (renderCandidates.empty() || workerCandidates.empty()) {
        std::puts("The RX 7900 XT and RX 9070 XT are both required for this probe.");
        return 2;
    }

    VulkanInstance vk;
    if (!InitVulkan(vk, presentProbe)) return 2;
    // DXGI may expose multiple virtual adapters with the same PCI device ID.
    for(const auto& [candidate,luid]:workerCandidates) {
        if(FindPhysical(vk,luid)){workerAdapter=candidate;break;}
    }
    if(!workerAdapter)return 2;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    for (const auto& [candidate, luid] : renderCandidates) {
        physical = FindPhysical(vk, luid);
        if (!physical) continue;
        renderAdapter = candidate;
        break;
    }
    if (!physical) {
        std::puts("The render adapter has no matching Vulkan device LUID.");
        return 2;
    }
    ComPtr<ID3D12Device> render, worker;
    if (!CheckDx(D3D12CreateDevice(renderAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&render)),
                 "create render D3D12 device") ||
        !CheckDx(D3D12CreateDevice(workerAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&worker)),
                 "create worker D3D12 device")) return 2;
    if (batchProbe || adapterProbe || workerProbe || presentProbe || abSwitchProbe) {
        ComPtr<ID3D12Device> selectedRender, selectedWorker;
        if (!CheckDx(TwoRadeonNrVk::CreateInteropDevices(vk.instance, physical, &selectedRender, &selectedWorker,
                                                  [](const char* line) { std::puts(line); }),
                     "verify real Vulkan/DXCore adapters")) return 2;
        const LUID expectedRender = render->GetAdapterLuid();
        const LUID expectedWorker = worker->GetAdapterLuid();
        const LUID verifiedRender = selectedRender->GetAdapterLuid();
        const LUID verifiedWorker = selectedWorker->GetAdapterLuid();
        if (std::memcmp(&expectedRender, &verifiedRender, sizeof(LUID)) ||
            std::memcmp(&expectedWorker, &verifiedWorker, sizeof(LUID))) {
            std::puts("The production selector did not return the known physical adapter pair.");
            return 1;
        }
        std::puts("Production selector paired the real 7900 XT and 9070 XT.");
        if (adapterProbe) return 0;
        render = selectedRender;
        worker = selectedWorker;
    }
    TwoRadeonNrVk::InteropDevice access{};
    if (!InitDevice(vk, physical, access, presentProbe)) return 2;

#ifndef NR_VK_HUD_PROBE
    if (batchProbe) return ProbeBatchCache(physical, access, vk.queueFamily, render.Get(), worker.Get()) ? 0 : 1;
#endif
    bool ok = ProbeTexture(render.Get(), access, DXGI_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R8G8B8A8_UNORM, "RGBA8");
    ok = ProbeTexture(render.Get(), access, DXGI_FORMAT_R16G16B16A16_FLOAT,
                      VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F") && ok;
    ok = ProbeFence(render.Get(), access) && ok;
    ok = ProbeCrossAdapter(render.Get(), worker.Get(), "7900 XT -> 9070 XT") && ok;
    ok = ProbeCrossAdapter(worker.Get(), render.Get(), "9070 XT -> 7900 XT") && ok;
    const unsigned char rgba8[] = {0, 255, 0, 255};
    const unsigned char rgba16f[] = {0, 0, 0, 0x3c, 0, 0, 0, 0x3c};
    const unsigned char r11g11b10[] = {0, 0, 0x1e, 0};
    ok = ProbeVulkanPixels(render.Get(), worker.Get(), access, vk.queueFamily, DXGI_FORMAT_R11G11B10_FLOAT,
                           VK_FORMAT_B10G11R11_UFLOAT_PACK32, "Vulkan R11G11B10 7900 XT -> 9070 XT",
                           r11g11b10, sizeof(r11g11b10)) && ok;
    ok = ProbeVulkanPixels(render.Get(), worker.Get(), access, vk.queueFamily, DXGI_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R8G8B8A8_UNORM, "Vulkan RGBA8 7900 XT -> 9070 XT", rgba8, sizeof(rgba8)) && ok;
    ok = ProbeVulkanPixels(render.Get(), worker.Get(), access, vk.queueFamily, DXGI_FORMAT_R16G16B16A16_FLOAT,
                           VK_FORMAT_R16G16B16A16_SFLOAT, "Vulkan RGBA16F 7900 XT -> 9070 XT",
                           rgba16f, sizeof(rgba16f)) && ok;
    if (presentProbe) ok = ProbePresentCopy(vk, physical, access, render.Get(), worker.Get()) && ok;
#ifndef NR_VK_HUD_PROBE
    if (workerProbe) ok = ProbeBWorker(vk, access, render.Get(), worker.Get(), composeProbe, composeVisible || !composeProbe, composeRepeat ? 2 : 1) && ok;
    if (abSwitchProbe) ok = ProbeABSwitch(vk, access, render.Get(), worker.Get()) && ok;
#endif
    return ok ? 0 : 1;
}
