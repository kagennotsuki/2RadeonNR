#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>

// Optional entry returned by the registered 2RadeonNR Vulkan plugin.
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

struct TwoRadeonNrVkRrImage {
    VkImageView view;
    VkExtent2D size;
    VkOffset2D origin;
};

struct TwoRadeonNrVkRrGuides {
    uint32_t size;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkGetDeviceProcAddr deviceProc;
    VkCommandBuffer command;
    uint32_t queueFamily;
    uintptr_t feature;
    TwoRadeonNrVkRrImage motion, depth;
    VkExtent2D renderSize, outputSize, colorSize;
    float jitterX, jitterY, motionScaleX, motionScaleY;
    uint32_t ngxFlags;
    uint32_t reset;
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
    // Optional (v4): record the NGX Ray Reconstruction guides and accept them on successful evaluation.
    int (*recordRrGuides)(const TwoRadeonNrVkRrGuides*);
    void (*finishRrGuides)(VkCommandBuffer command, int capture, bool success);
    void (*discardRrGuides)(VkCommandBuffer command);
    // Optional (v5): read the target for the host's native Vulkan present limiter.
    float (*frameLimit)(VkSwapchainKHR);
};

using TwoRadeonNrGetVkPresentCallbacks = const TwoRadeonNrVkPresentCallbacks* (*)();
