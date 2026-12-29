#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

namespace TwoRadeonNrVk {

struct PresentCopyCommands {
    PFN_vkCmdPipelineBarrier barrier{};
    PFN_vkCmdCopyImage copyImage{};
};

// The source must be owned by this queue family or concurrently shared with it.
// The destination is a D3D12 resource imported for VK_IMAGE_USAGE_TRANSFER_DST_BIT.
struct PresentCopyRegion {
    VkImage source{};
    VkImage destination{};
    VkExtent2D extent{};
    uint32_t queueFamily{};
    bool reuseDestination{};
    VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
};

void RecordPresentCopy(const PresentCopyCommands& commands, VkCommandBuffer commandBuffer,
                       const PresentCopyRegion& region);

// The host supplies an acquired image's binary semaphore and a freshly reset
// command fence. Reusing the binary semaphore requires an acquire of the same
// image, followed by a wait ordered before this submit.
struct PresentCopySync {
    VkSemaphore presentReady{};
    VkSemaphore bridge{};
    VkSemaphore consumer{};
    uint64_t bridgeReady{};
    uint64_t bridgeRetired{};
    VkFence commandDone{};
};

// On VK_SUCCESS, the caller must present waiting only on sync.presentReady.
// On any failure, presentInfo and its wait list have not been modified.
VkResult SubmitPresentCopy(PFN_vkQueueSubmit submit, VkQueue queue, VkCommandBuffer commandBuffer,
                           const VkPresentInfoKHR& presentInfo, const PresentCopySync& sync);

} // namespace TwoRadeonNrVk
