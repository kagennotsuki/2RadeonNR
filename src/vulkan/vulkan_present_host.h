#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>

// Optional entry returned by a registered OptiScaler Vulkan FFX provider.
struct TwoRadeonNrVkPresentInfo {
    uint32_t size;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkGetDeviceProcAddr deviceProc;
    VkQueue queue;
    uint32_t queueFamily;
    VkSwapchainKHR swapchain;
    VkFormat format;
    VkColorSpaceKHR colorSpace;
    VkExtent2D extent;
    void* window;
    const VkPresentInfoKHR* present;
    bool captureAllowed;
    VkInstance instance;
    uint32_t menuAllowed;
};

struct TwoRadeonNrVkPresentCallbacks {
    uint32_t size;
    VkSemaphore (*capture)(const TwoRadeonNrVkPresentInfo*);
    void (*result)(VkSwapchainKHR, VkResult);
    void (*release)(VkDevice, VkSwapchainKHR);
    // Optional (v2): intercept queue submissions containing tracked ffxDispatch command buffers.
    bool (*prepareSubmit)(VkDevice device, VkQueue queue, uint32_t cmdCount, const VkCommandBuffer* cmds,
                          VkSemaphore* outSignalSem, uint64_t* outSignalValue, void** outToken);
    void (*finishSubmit)(void* token, VkResult result);
    // Optional (v3): release swapchain image views before the host destroys their images.
    void (*releaseMenu)(VkDevice device, VkSwapchainKHR swapchain);
};

using TwoRadeonNrGetVkPresentCallbacks = const TwoRadeonNrVkPresentCallbacks* (*)();
