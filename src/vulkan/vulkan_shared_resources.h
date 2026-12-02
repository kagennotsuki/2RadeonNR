#pragma once

#include <windows.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>
#include <wrl/client.h>
#include <utility>

namespace CoGpuVk {

struct InteropDevice {
    VkDevice device{};
    PFN_vkGetDeviceProcAddr deviceProc{};
    VkPhysicalDeviceMemoryProperties memoryProperties{};
};

struct InteropResult {
    const char* operation{};
    VkResult vk = VK_SUCCESS;
    HRESULT dx = S_OK;
    explicit operator bool() const { return vk == VK_SUCCESS && SUCCEEDED(dx); }
};

// The caller retires both APIs' GPU work before destroying the image.
class SharedImage {
public:
    SharedImage() = default;
    ~SharedImage();
    SharedImage(const SharedImage&) = delete;
    SharedImage& operator=(const SharedImage&) = delete;
    SharedImage(SharedImage&& other) noexcept
        : device_(std::exchange(other.device_, VkDevice{})),
          image_(std::exchange(other.image_, VkImage{})),
          memory_(std::exchange(other.memory_, VkDeviceMemory{})),
          destroyImage_(std::exchange(other.destroyImage_, nullptr)),
          freeMemory_(std::exchange(other.freeMemory_, nullptr)),
          resource_(std::move(other.resource_)) {}
    SharedImage& operator=(SharedImage&& other) noexcept {
        if (this != &other) {
            if (image_ && destroyImage_) destroyImage_(device_, image_, nullptr);
            if (memory_ && freeMemory_) freeMemory_(device_, memory_, nullptr);
            device_ = std::exchange(other.device_, VkDevice{});
            image_ = std::exchange(other.image_, VkImage{});
            memory_ = std::exchange(other.memory_, VkDeviceMemory{});
            destroyImage_ = std::exchange(other.destroyImage_, nullptr);
            freeMemory_ = std::exchange(other.freeMemory_, nullptr);
            resource_ = std::move(other.resource_);
        }
        return *this;
    }

    InteropResult Open(const InteropDevice& access, ID3D12Resource* resource,
                       VkFormat format, VkImageUsageFlags usage);
    VkImage Image() const { return image_; }

private:
    VkDevice device_{};
    VkImage image_{};
    VkDeviceMemory memory_{};
    PFN_vkDestroyImage destroyImage_{};
    PFN_vkFreeMemory freeMemory_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
};

// Open on a device with timeline semaphores enabled. The owner retires queue
// references before destroying the bridge or the underlying D3D12 fence.
class SharedFence {
public:
    SharedFence() = default;
    ~SharedFence();
    SharedFence(const SharedFence&) = delete;
    SharedFence& operator=(const SharedFence&) = delete;
    SharedFence(SharedFence&& other) noexcept
        : device_(std::exchange(other.device_, VkDevice{})),
          semaphore_(std::exchange(other.semaphore_, VkSemaphore{})),
          destroySemaphore_(std::exchange(other.destroySemaphore_, nullptr)),
          fence_(std::move(other.fence_)) {}
    SharedFence& operator=(SharedFence&& other) noexcept {
        if (this != &other) {
            if (semaphore_ && destroySemaphore_) destroySemaphore_(device_, semaphore_, nullptr);
            device_ = std::exchange(other.device_, VkDevice{});
            semaphore_ = std::exchange(other.semaphore_, VkSemaphore{});
            destroySemaphore_ = std::exchange(other.destroySemaphore_, nullptr);
            fence_ = std::move(other.fence_);
        }
        return *this;
    }

    InteropResult Open(const InteropDevice& access, ID3D12Fence* fence);
    VkSemaphore Semaphore() const { return semaphore_; }

private:
    VkDevice device_{};
    VkSemaphore semaphore_{};
    PFN_vkDestroySemaphore destroySemaphore_{};
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
};

} // namespace CoGpuVk
