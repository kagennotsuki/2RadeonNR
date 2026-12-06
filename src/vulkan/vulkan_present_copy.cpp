#include "vulkan_present_copy.h"
#include "vulkan_fault_trace.h"

#include <windows.h>
#include <evntprov.h>

#include <algorithm>
#include <new>
#include <vector>

#pragma comment(lib, "advapi32.lib")

namespace TwoRadeonNrVk {
namespace {
struct FaultProvider {
    REGHANDLE registration{};

    FaultProvider() {
        constexpr GUID provider{0x786b2aeb, 0x993a, 0x4a79, {0xa6, 0x16, 0x41, 0x4d, 0x99, 0x47, 0xb8, 0x78}};
        EventRegister(&provider, nullptr, nullptr, &registration);
    }

    ~FaultProvider() {
        if (registration) EventUnregister(registration);
    }
};

REGHANDLE FaultProviderHandle() {
    static const FaultProvider provider;
    return provider.registration;
}
} // namespace

bool VulkanFaultTraceEnabled() {
    const auto provider = FaultProviderHandle();
    return provider && EventProviderEnabled(provider, 4, 1);
}

void TraceVulkanFault(VulkanFaultEvent event, std::initializer_list<uint64_t> values) {
    if (!VulkanFaultTraceEnabled()) return;
    const EVENT_DESCRIPTOR descriptor{static_cast<USHORT>(event), 1, 0, 4, 0, 0, 1};
    EVENT_DATA_DESCRIPTOR data{};
    EventDataDescCreate(&data, values.begin(), static_cast<ULONG>(values.size() * sizeof(uint64_t)));
    EventWrite(FaultProviderHandle(), &descriptor, 1, &data);
}

void RecordPresentCopy(const PresentCopyCommands& commands, VkCommandBuffer commandBuffer,
                       const PresentCopyRegion& region) {
    constexpr VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier source{};
    source.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    source.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    source.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    source.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    source.srcQueueFamilyIndex = source.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    source.image = region.source;
    source.subresourceRange = range;

    auto destination = source;
    destination.image = region.destination;
    destination.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    destination.oldLayout = region.reuseDestination ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    destination.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (region.reuseDestination) {
        destination.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        destination.dstQueueFamilyIndex = region.queueFamily;
    }

    const VkImageMemoryBarrier acquire[] = {source, destination};
    commands.barrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                     0, nullptr, 0, nullptr, 2, acquire);

    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {region.extent.width, region.extent.height, 1};
    commands.copyImage(commandBuffer, region.source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       region.destination, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);

    source.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    source.dstAccessMask = 0;
    source.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    source.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    destination.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    destination.dstAccessMask = 0;
    destination.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    destination.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    destination.srcQueueFamilyIndex = region.queueFamily;
    destination.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    const VkImageMemoryBarrier release[] = {source, destination};
    commands.barrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                     0, nullptr, 0, nullptr, 2, release);
}

VkResult SubmitPresentCopy(PFN_vkQueueSubmit submit, VkQueue queue, VkCommandBuffer commandBuffer,
                           const VkPresentInfoKHR& presentInfo, const PresentCopySync& sync) {
    if (!submit || !queue || !commandBuffer || !sync.presentReady || !sync.bridge ||
        sync.presentReady == sync.bridge || !sync.commandDone || !sync.bridgeReady ||
        (sync.bridgeRetired && (!sync.consumer || sync.consumer == sync.bridge || sync.consumer == sync.presentReady)) ||
        presentInfo.swapchainCount != 1 || (presentInfo.waitSemaphoreCount && !presentInfo.pWaitSemaphores)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const uint32_t count = presentInfo.waitSemaphoreCount + (sync.bridgeRetired ? 1u : 0u);
    std::vector<VkSemaphore> waits;
    std::vector<VkPipelineStageFlags> stages;
    std::vector<uint64_t> waitValues;
    try {
        waits.resize(count);
        stages.resize(count, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        waitValues.resize(count);
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    std::copy_n(presentInfo.pWaitSemaphores, presentInfo.waitSemaphoreCount, waits.begin());
    if (sync.bridgeRetired) {
        waits.back() = sync.consumer;
        waitValues.back() = sync.bridgeRetired;
    }

    const VkSemaphore signals[] = {sync.presentReady, sync.bridge};
    const uint64_t signalValues[] = {0, sync.bridgeReady};
    VkTimelineSemaphoreSubmitInfo timeline{};
    timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    timeline.waitSemaphoreValueCount = count;
    timeline.pWaitSemaphoreValues = waitValues.data();
    timeline.signalSemaphoreValueCount = 2;
    timeline.pSignalSemaphoreValues = signalValues;

    VkSubmitInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    info.pNext = &timeline;
    info.waitSemaphoreCount = count;
    info.pWaitSemaphores = waits.data();
    info.pWaitDstStageMask = stages.data();
    info.commandBufferCount = 1;
    info.pCommandBuffers = &commandBuffer;
    info.signalSemaphoreCount = 2;
    info.pSignalSemaphores = signals;
    TraceVulkanFault(VulkanFaultEvent::PresentCopyBegin,
                     {TraceId(queue), TraceId(commandBuffer), TraceId(sync.bridge),
                      sync.bridgeReady, sync.bridgeRetired, TraceId(sync.commandDone)});
    const VkResult result = submit(queue, 1, &info, sync.commandDone);
    TraceVulkanFault(VulkanFaultEvent::PresentCopyEnd,
                     {TraceId(queue), TraceId(commandBuffer), static_cast<uint64_t>(static_cast<int64_t>(result))});
    return result;
}

} // namespace TwoRadeonNrVk
