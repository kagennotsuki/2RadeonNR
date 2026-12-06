#pragma once

#include <cstdint>
#include <initializer_list>

namespace TwoRadeonNrVk {

// Provider {786B2AEB-993A-4A79-A616-414D9947B878}, keyword 1.
// Event version 1 stores its fields as little-endian uint64_t values.
enum class VulkanFaultEvent : uint16_t {
    PresentCopyBegin = 1, // queue, command, bridge semaphore, ready value, retired value, command fence
    PresentCopyEnd,       // queue, command, VkResult
    SharedImageOpen,      // device, image, memory, D3D12 resource, width, height, format, usage
    SharedImageClose,     // device, image, memory, D3D12 resource
    UpscaleRecord,        // command, FFX context, ordinal, result, input image, output image, 2RadeonNR action, mv image, depth image
    HostSubmitCommand,   // device, queue, command, command index, count
    AuxSubmitBegin,      // batch token, device, queue, signal semaphore, signal value, slot mask
    AuxSubmitEnd,        // batch token, VkResult
    PresentCopyImages,   // queue, command, source image, target image, swapchain, frame, width, height
    PresentError,        // swapchain, VkResult
    SwapchainRelease,    // device, swapchain
};

inline uint64_t TraceId(const void* pointer) {
    return reinterpret_cast<uintptr_t>(pointer);
}

bool VulkanFaultTraceEnabled();
void TraceVulkanFault(VulkanFaultEvent event, std::initializer_list<uint64_t> values);

} // namespace TwoRadeonNrVk
