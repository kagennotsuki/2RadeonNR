#include "vulkan_shared_resources.h"
#include "vulkan_fault_trace.h"

#include <limits>

namespace TwoRadeonNrVk {
namespace {

using Microsoft::WRL::ComPtr;

template<class Fn>
Fn Proc(const InteropDevice& access, const char* name) {
    return reinterpret_cast<Fn>(access.deviceProc(access.device, name));
}

class SharedHandle {
public:
    ~SharedHandle() { if (value) CloseHandle(value); }
    SharedHandle() = default;
    SharedHandle(const SharedHandle&) = delete;
    SharedHandle& operator=(const SharedHandle&) = delete;
    HANDLE value = nullptr;
};

uint32_t ChooseMemoryType(const VkPhysicalDeviceMemoryProperties& properties, uint32_t bits) {
    uint32_t fallback = properties.memoryTypeCount;
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        if (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return i;
        if (fallback == properties.memoryTypeCount) fallback = i;
    }
    return fallback;
}

} // namespace

SharedImage::~SharedImage() {
    FreeImage();
}

void SharedImage::FreeImage() {
    if (image_) {
        TraceVulkanFault(VulkanFaultEvent::SharedImageClose,
                         {TraceId(device_), TraceId(image_), TraceId(memory_), TraceId(resource_.Get())});
        if (destroyImage_) destroyImage_(device_, image_, nullptr);
    }
    if (memory_ && freeMemory_) freeMemory_(device_, memory_, nullptr);
}

InteropResult SharedImage::Open(const InteropDevice& access, ID3D12Resource* resource,
                                VkFormat format, VkImageUsageFlags usage) {
    if (!access.device || !access.deviceProc || !resource || image_ || format == VK_FORMAT_UNDEFINED || !usage) {
        return {"shared image arguments", VK_ERROR_INITIALIZATION_FAILED};
    }

    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height ||
        desc.Width > std::numeric_limits<uint32_t>::max()) {
        return {"shared image texture layout", VK_ERROR_FORMAT_NOT_SUPPORTED};
    }

    const auto createImage = Proc<PFN_vkCreateImage>(access, "vkCreateImage");
    const auto destroyImage = Proc<PFN_vkDestroyImage>(access, "vkDestroyImage");
    const auto getRequirements = Proc<PFN_vkGetImageMemoryRequirements>(access, "vkGetImageMemoryRequirements");
    const auto getHandleProperties =
        Proc<PFN_vkGetMemoryWin32HandlePropertiesKHR>(access, "vkGetMemoryWin32HandlePropertiesKHR");
    const auto allocate = Proc<PFN_vkAllocateMemory>(access, "vkAllocateMemory");
    const auto freeMemory = Proc<PFN_vkFreeMemory>(access, "vkFreeMemory");
    const auto bind = Proc<PFN_vkBindImageMemory>(access, "vkBindImageMemory");
    if (!createImage || !destroyImage || !getRequirements || !getHandleProperties || !allocate ||
        !freeMemory || !bind) {
        return {"shared image device functions", VK_ERROR_EXTENSION_NOT_PRESENT};
    }

    ComPtr<ID3D12Device> dxDevice;
    HRESULT dx = resource->GetDevice(IID_PPV_ARGS(&dxDevice));
    if (FAILED(dx)) return {"shared image D3D12 device", VK_SUCCESS, dx};
    SharedHandle handle;
    dx = dxDevice->CreateSharedHandle(resource, nullptr, GENERIC_ALL, nullptr, &handle.value);
    if (FAILED(dx)) return {"shared image NT handle", VK_SUCCESS, dx};

    constexpr auto handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = handleType;
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.pNext = &external;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {static_cast<uint32_t>(desc.Width), desc.Height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image{};
    VkResult vk = createImage(access.device, &imageInfo, nullptr, &image);
    if (vk != VK_SUCCESS) return {"vkCreateImage", vk};

    VkMemoryWin32HandlePropertiesKHR properties{};
    properties.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    vk = getHandleProperties(access.device, handleType, handle.value, &properties);
    if (vk != VK_SUCCESS) {
        destroyImage(access.device, image, nullptr);
        return {"vkGetMemoryWin32HandlePropertiesKHR", vk};
    }
    VkMemoryRequirements requirements{};
    getRequirements(access.device, image, &requirements);
    const uint32_t memoryType =
        ChooseMemoryType(access.memoryProperties, requirements.memoryTypeBits & properties.memoryTypeBits);
    if (memoryType == access.memoryProperties.memoryTypeCount) {
        destroyImage(access.device, image, nullptr);
        return {"shared image memory type", VK_ERROR_INVALID_EXTERNAL_HANDLE};
    }

    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = image;
    VkImportMemoryWin32HandleInfoKHR imported{};
    imported.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    imported.pNext = &dedicated;
    imported.handleType = handleType;
    imported.handle = handle.value;
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.pNext = &imported;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    VkDeviceMemory memory{};
    vk = allocate(access.device, &allocation, nullptr, &memory);
    if (vk != VK_SUCCESS) {
        destroyImage(access.device, image, nullptr);
        return {"vkAllocateMemory external image", vk};
    }
    vk = bind(access.device, image, memory, 0);
    if (vk != VK_SUCCESS) {
        destroyImage(access.device, image, nullptr);
        freeMemory(access.device, memory, nullptr);
        return {"vkBindImageMemory external image", vk};
    }

    device_ = access.device;
    image_ = image;
    memory_ = memory;
    destroyImage_ = destroyImage;
    freeMemory_ = freeMemory;
    resource_ = resource;
    TraceVulkanFault(VulkanFaultEvent::SharedImageOpen,
                     {TraceId(device_), TraceId(image_), TraceId(memory_), TraceId(resource),
                      desc.Width, desc.Height, static_cast<uint64_t>(format), usage});
    return {};
}

SharedFence::~SharedFence() {
    if (semaphore_) destroySemaphore_(device_, semaphore_, nullptr);
}

InteropResult SharedFence::Open(const InteropDevice& access, ID3D12Fence* fence) {
    if (!access.device || !access.deviceProc || !fence || semaphore_) {
        return {"shared fence arguments", VK_ERROR_INITIALIZATION_FAILED};
    }

    const auto createSemaphore = Proc<PFN_vkCreateSemaphore>(access, "vkCreateSemaphore");
    const auto destroySemaphore = Proc<PFN_vkDestroySemaphore>(access, "vkDestroySemaphore");
    const auto importSemaphore =
        Proc<PFN_vkImportSemaphoreWin32HandleKHR>(access, "vkImportSemaphoreWin32HandleKHR");
    if (!createSemaphore || !destroySemaphore || !importSemaphore) {
        return {"shared fence device functions", VK_ERROR_EXTENSION_NOT_PRESENT};
    }

    ComPtr<ID3D12Device> dxDevice;
    HRESULT dx = fence->GetDevice(IID_PPV_ARGS(&dxDevice));
    if (FAILED(dx)) return {"shared fence D3D12 device", VK_SUCCESS, dx};
    SharedHandle handle;
    dx = dxDevice->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, &handle.value);
    if (FAILED(dx)) return {"shared fence NT handle", VK_SUCCESS, dx};

    VkSemaphoreTypeCreateInfo type{};
    type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = &type;
    VkSemaphore semaphore{};
    VkResult vk = createSemaphore(access.device, &info, nullptr, &semaphore);
    if (vk != VK_SUCCESS) return {"vkCreateSemaphore timeline", vk};

    VkImportSemaphoreWin32HandleInfoKHR imported{};
    imported.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
    imported.semaphore = semaphore;
    imported.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    imported.handle = handle.value;
    vk = importSemaphore(access.device, &imported);
    if (vk != VK_SUCCESS) {
        destroySemaphore(access.device, semaphore, nullptr);
        return {"vkImportSemaphoreWin32HandleKHR", vk};
    }

    device_ = access.device;
    semaphore_ = semaphore;
    destroySemaphore_ = destroySemaphore;
    fence_ = fence;
    return {};
}

} // namespace TwoRadeonNrVk
