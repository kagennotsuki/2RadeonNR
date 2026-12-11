#pragma once

#include "ffx_api_min.h"
#include "vulkan_interop.h"
#include "vulkan_shared_resources.h"

#include <d3d12.h>
#include <vulkan/vulkan.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

struct TwoRadeonNrVkRrGuides;

namespace TwoRadeonNrVk {

inline constexpr uint32_t kAuxNetW = 1920;
inline constexpr uint32_t kAuxNetH = 1080;
inline constexpr int kAuxRingCount = 12;

struct AuxPackSlot {
    bool initialized = false;
    bool readyForSubmit = false;
    bool submitted = false;
    bool hasMv = false;
    bool hasDepth = false;
    bool usable = true;
    bool fromRr = false;
    int frame = 0;
    uint32_t flags = 0;
    uint32_t createFlags = 0;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float mvScaleX = 0.0f;
    float mvScaleY = 0.0f;

    bool captureSubmitting = false;
    VkCommandBuffer pendingCmd = VK_NULL_HANDLE;
    UINT64 readyValue = 0;
    UINT64 retiredValue = 0;

    // External input views are created per-slot and destroyed only after slot GPU work retires.
    VkImageView mvInView = VK_NULL_HANDLE;
    VkImageView depInView = VK_NULL_HANDLE;

    // B-mode aux pack resources (MV + Depth downsampled to NR network resolution)
    uint32_t bAuxW = 0, bAuxH = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> mv1080;
    Microsoft::WRL::ComPtr<ID3D12Resource> depth1080;
    SharedImage mvVk;
    SharedImage depthVk;
    VkImageView mvOutView = VK_NULL_HANDLE;
    VkImageView depthOutView = VK_NULL_HANDLE;

    // Shared DX12 <-> Vulkan timeline sync fences
    Microsoft::WRL::ComPtr<ID3D12Fence> readyDx;
    Microsoft::WRL::ComPtr<ID3D12Fence> retiredDx;
};

class VulkanComputeBridge {
public:
    bool Init(VkPhysicalDevice physical, VkDevice device, PFN_vkGetDeviceProcAddr proc,
              ID3D12Device* renderDx, LogLine logFn);
    void Shutdown(VkDevice device);

    bool IsReady() const { return ready_; }

    // B-mode: record MV + Depth downsample/pack.
    int RecordDispatchPack(const ffxDispatchDescUpscale& desc, uint32_t createFlags, int frameNumber,
                           uint32_t netW = kAuxNetW, uint32_t netH = kAuxNetH,
                           const TwoRadeonNrVkRrGuides* rr = nullptr);
    void FinishRrGuides(VkCommandBuffer command, int capture, bool success);
    void DiscardRrGuides(VkCommandBuffer command);

    // B-mode: strictly match an already-submitted aux slot by exact frame number.
    AuxPackSlot* FindSubmittedBSlot(int lastConsumedFrame, int maxFrame, uint32_t netW, uint32_t netH);

    struct Batch {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 value{};
        std::array<bool, kAuxRingCount> capture{};
    };
    bool PrepareSubmit(VkQueue queue, uint32_t cmdCount, const VkCommandBuffer* cmds,
                       VkSemaphore* signal, uint64_t* value, Batch& batch);
    void FinishSubmit(const Batch& batch, VkResult result);

    AuxPackSlot* Slot(int idx) { return (idx >= 0 && idx < kAuxRingCount) ? &slots_[idx] : nullptr; }
    int LatestCompletedSlot() const { return latestSubmittedSlot_; }
    uint32_t QueueFamily() const { return queueFamily_; }
    VkDevice Device() const { return device_; }

private:
    bool CreatePipelines(LogLine logFn);
    bool EnsureBFences(int idx, LogLine logFn);
    bool EnsureBResources(int idx, uint32_t netW, uint32_t netH, LogLine logFn);
    VkImageView CreateImageView(VkImage img, VkFormat fmt, VkImageAspectFlags aspect);
    void DestroyImageView(VkImageView& view);

    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr getProc_ = nullptr;
    ID3D12Device* renderDx_ = nullptr;
    LogLine log_ = nullptr;
    uint32_t queueFamily_ = 0;
    bool ready_ = false;

    PFN_vkGetDeviceQueue vkGetDeviceQueue_ = nullptr;
    PFN_vkCreateShaderModule vkCreateShaderModule_ = nullptr;
    PFN_vkDestroyShaderModule vkDestroyShaderModule_ = nullptr;
    PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout_ = nullptr;
    PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout_ = nullptr;
    PFN_vkCreatePipelineLayout vkCreatePipelineLayout_ = nullptr;
    PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout_ = nullptr;
    PFN_vkCreateComputePipelines vkCreateComputePipelines_ = nullptr;
    PFN_vkDestroyPipeline vkDestroyPipeline_ = nullptr;
    PFN_vkCreateDescriptorPool vkCreateDescriptorPool_ = nullptr;
    PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool_ = nullptr;
    PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets_ = nullptr;
    PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets_ = nullptr;
    PFN_vkCreateImageView vkCreateImageView_ = nullptr;
    PFN_vkDestroyImageView vkDestroyImageView_ = nullptr;
    PFN_vkCmdBindPipeline vkCmdBindPipeline_ = nullptr;
    PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets_ = nullptr;
    PFN_vkCmdPushConstants vkCmdPushConstants_ = nullptr;
    PFN_vkCmdDispatch vkCmdDispatch_ = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier_ = nullptr;

    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslPackAux_ = VK_NULL_HANDLE;
    VkPipelineLayout plPackAux_ = VK_NULL_HANDLE;
    VkPipeline pipePackMv_ = VK_NULL_HANDLE;
    VkPipeline pipePackDepth_ = VK_NULL_HANDLE;
    VkDescriptorSet setsMv_[kAuxRingCount]{};
    VkDescriptorSet setsDepth_[kAuxRingCount]{};

    std::array<AuxPackSlot, kAuxRingCount> slots_{};
    int nextSlot_ = 0;
    int latestSubmittedSlot_ = -1;

    struct Timeline {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        SharedFence semaphore;
        UINT64 value{};
    };
    std::unordered_map<VkQueue, Timeline> timelines_;
};

VkFormat FfxSurfaceFormatToVk(uint32_t ffxFmt);
DXGI_FORMAT FfxSurfaceFormatToDxgi(uint32_t ffxFmt);
DXGI_FORMAT UnwrapUavDxgi(DXGI_FORMAT fmt);
VkImageLayout FfxStateToVkLayout(uint32_t ffxState, bool isDepth);

} // namespace TwoRadeonNrVk
