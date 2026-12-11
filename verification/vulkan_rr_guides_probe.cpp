#include "vulkan_compute.h"
#include "vulkan_present_host.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;
using TwoRadeonNrVk::VulkanComputeBridge;

struct InputImage {
    VkDevice device{};
    VkImage image{};
    VkImageView view{};
    VkDeviceMemory memory{};
    ~InputImage() {
        if (view) vkDestroyImageView(device, view, nullptr);
        if (image) vkDestroyImage(device, image, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
    }

    bool Init(VkDevice dev, const VkPhysicalDeviceMemoryProperties& props, VkFormat format) {
        device = dev;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {96, 80, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (vkCreateImage(device, &ci, nullptr, &image) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, image, &req);
        uint32_t index = 0;
        while (index < props.memoryTypeCount && !(req.memoryTypeBits & (1u << index))) ++index;
        if (index == props.memoryTypeCount) return false;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, index};
        if (vkAllocateMemory(device, &ai, nullptr, &memory) != VK_SUCCESS ||
            vkBindImageMemory(device, image, memory, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return vkCreateImageView(device, &vi, nullptr, &view) == VK_SUCCESS;
    }

    void Clear(VkCommandBuffer cmd, const VkClearColorValue& color, bool initialized) const {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = initialized ? VK_ACCESS_SHADER_READ_BIT : 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, nullptr, 0, nullptr, 1, &b);
        vkCmdClearColorImage(cmd, image, b.newLayout, &color, 1, &b.subresourceRange);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = b.newLayout;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 0, nullptr, 1, &b);
    }
};

static bool ReadFirstPixel(ID3D12Device* device, ID3D12Resource* input, uint32_t expected) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 total{};
    const auto texture = input->GetDesc();
    device->GetCopyableFootprints(&texture, 0, 1, 0, &layout, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC readback{};
    readback.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readback.Width = total;
    readback.Height = 1;
    readback.DepthOrArraySize = 1;
    readback.MipLevels = 1;
    readback.SampleDesc.Count = 1;
    readback.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> output;
    D3D12_COMMAND_QUEUE_DESC q{D3D12_COMMAND_LIST_TYPE_COPY};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &readback, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&output))) || FAILED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
    D3D12_TEXTURE_COPY_LOCATION src{input, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst{output.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = layout;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool complete = event && SUCCEEDED(queue->Signal(fence.Get(), 1)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1, event)) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
    if (event) CloseHandle(event);
    if (!complete) return false;
    D3D12_RANGE range{0, sizeof(uint32_t)};
    void* mapped{};
    if (FAILED(output->Map(0, &range, &mapped))) return false;
    uint32_t actual{};
    std::memcpy(&actual, mapped, sizeof(actual));
    const D3D12_RANGE noWrite{0, 0};
    output->Unmap(0, &noWrite);
    std::printf("guide pixel %08x (expected %08x)\n", actual, expected);
    return actual == expected;
}

static bool Run(VkDevice device, VkPhysicalDevice physical, uint32_t family, ID3D12Device* render) {
    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    InputImage motion, depth;
    if (!motion.Init(device, memory, VK_FORMAT_R32G32_SFLOAT) || !depth.Init(device, memory, VK_FORMAT_R32_SFLOAT)) return false;
    VulkanComputeBridge bridge;
    if (!bridge.Init(physical, device, vkGetDeviceProcAddr, render, [](const char* line) { std::puts(line); })) return false;
    VkCommandPool pool{};
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    bool ok = vkCreateCommandPool(device, &pi, nullptr, &pool) == VK_SUCCESS;
    const auto exercise = [&]() {
        VkCommandBuffer cmd{};
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (vkAllocateCommandBuffers(device, &ai, &cmd) != VK_SUCCESS) return false;
        TwoRadeonNrVkRrGuides rr{};
        rr.queueFamily = family;
        rr.command = cmd;
        rr.motion = {motion.view, {96, 80}, {32, 16}};
        rr.depth = {depth.view, {96, 80}, {32, 16}};
        ffxDispatchDescUpscale desc{};
        desc.commandList = cmd;
        desc.renderSize = {64, 64};
        desc.motionVectors.description.width = desc.depth.description.width = 96;
        desc.motionVectors.description.height = desc.depth.description.height = 80;
        desc.motionVectorScale = {64.0f, 32.0f};
        desc.reset = true;
        for (int frame = 1; frame <= 3; ++frame) {
            const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                  VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return false;
            motion.Clear(cmd, VkClearColorValue{{0.5f, -0.25f, 0.0f, 1.0f}}, frame == 3);
            depth.Clear(cmd, VkClearColorValue{{0.25f, 0.0f, 0.0f, 1.0f}}, frame == 3);
            const int capture = bridge.RecordDispatchPack(desc, FFX_UPSCALE_ENABLE_DEPTH_INVERTED, frame, 64, 64, &rr);
            if (capture < 0 || vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
            if (frame == 1) {
                if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) return false;
                bridge.DiscardRrGuides(cmd);
                VulkanComputeBridge::Batch abandoned{};
                VkSemaphore sem{};
                uint64_t value{};
                if (bridge.PrepareSubmit(queue, 1, &cmd, &sem, &value, abandoned)) return false;
                continue;
            }
            bridge.FinishRrGuides(cmd, capture, frame == 3);
            VulkanComputeBridge::Batch batch{};
            VkSemaphore sem{};
            uint64_t value{};
            if (!bridge.PrepareSubmit(queue, 1, &cmd, &sem, &value, batch)) return false;
            VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 0, nullptr, 1, &value};
            const VkSubmitInfo info[]{
                {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr},
                {VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline, 0, nullptr, nullptr, 0, nullptr, 1, &sem}
            };
            const auto submitted = vkQueueSubmit(queue, 2, info, VK_NULL_HANDLE);
            bridge.FinishSubmit(batch, submitted);
            if (submitted != VK_SUCCESS || vkQueueWaitIdle(queue) != VK_SUCCESS) return false;
            const auto* received = bridge.FindSubmittedBSlot(0, 3, 64, 64);
            if (frame == 2) { if (received) return false; continue; }
            if (received) {
                std::printf("frame=%d motion=%d depth=%d scale=(%.2f, %.2f) flags=%x fence=%llu/%llu\n",
                            received->frame, received->hasMv, received->hasDepth, received->mvScaleX, received->mvScaleY,
                            received->flags, received->readyDx->GetCompletedValue(), received->readyValue);
            }
            if (!received || received->frame != 3 || !received->hasMv || !received->hasDepth ||
                received->mvScaleX != 64.0f || received->mvScaleY != 32.0f || (received->flags & 17u) != 17u) return false;
            HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const bool signaled = ready && SUCCEEDED(received->readyDx->SetEventOnCompletion(received->readyValue, ready)) &&
                                  WaitForSingleObject(ready, 3000) == WAIT_OBJECT_0;
            if (ready) CloseHandle(ready);
            if (!signaled) {
                std::puts("Vulkan signal did not reach the D3D12 fence");
                return false;
            }
            if (!ReadFirstPixel(render, received->mv1080.Get(), 0xb4003800u) ||
                !ReadFirstPixel(render, received->depth1080.Get(), 0x3e800000u)) return false;
        }
        return true;
    };
    ok = ok && exercise();
    vkDeviceWaitIdle(device);
    if (pool) vkDestroyCommandPool(device, pool, nullptr);
    bridge.Shutdown(device);
    return ok;
}

int main() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
    VkInstance instance{};
    if (vkCreateInstance(&instanceInfo, nullptr, &instance) != VK_SUCCESS) return 2;
    const auto run = [&]() {
        uint32_t count{};
        if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS) return false;
        std::vector<VkPhysicalDevice> adapters(count);
        if (vkEnumeratePhysicalDevices(instance, &count, adapters.data()) != VK_SUCCESS) return false;
        for (auto physical : adapters) {
            ComPtr<ID3D12Device> render, worker;
            if (FAILED(TwoRadeonNrVk::CreateInteropDevices(instance, physical, &render, &worker, nullptr))) continue;
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
            uint32_t family = 0;
            constexpr uint32_t required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            while (family < count && (families[family].queueFlags & required) != required) ++family;
            if (family == count) continue;
            const float priority = 1;
            VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority};
            VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, nullptr, VK_TRUE};
            VkPhysicalDeviceFeatures features{};
            features.shaderStorageImageExtendedFormats = VK_TRUE;
            constexpr const char* extensions[]{VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
            VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &timeline, 0, 1, &queue,
                                    0, nullptr, 2, extensions, &features};
            VkDevice device{};
            if (vkCreateDevice(physical, &info, nullptr, &device) != VK_SUCCESS) continue;
            const bool ok = Run(device, physical, family, render.Get());
            vkDestroyDevice(device, nullptr);
            return ok;
        }
        return false;
    };
    const bool ok = run();
    vkDestroyInstance(instance, nullptr);
    std::puts(ok ? "RR guide transport PASS" : "RR guide transport FAILED");
    return ok ? 0 : 1;
}
