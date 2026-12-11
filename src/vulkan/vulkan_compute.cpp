#include "vulkan_compute.h"
#include "vulkan_present_host.h"
#include "vulkan_shaders_spv.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace TwoRadeonNrVk {
namespace {

bool IsUnityVulkanProcess() {
    static const bool isUnity = [] {
        wchar_t exe[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (!len || len >= MAX_PATH) return false;
        const auto dir = std::filesystem::path(exe).parent_path();
        return GetFileAttributesW((dir / L"UnityPlayer.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
               GetFileAttributesW((dir / L"GameAssembly.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    }();
    return isUnity;
}

template<class Fn>
Fn VulkanLoaderProc(const char* name) {
    HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    if (!loader) loader = LoadLibraryW(L"vulkan-1.dll");
    return loader ? reinterpret_cast<Fn>(GetProcAddress(loader, name)) : nullptr;
}

bool IsColorFormatHdr(uint32_t ffxFmt) {
    switch (ffxFmt) {
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_TYPELESS:
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_TYPELESS:
    case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT:
    case FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP:
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM:
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS:
        return true;
    default:
        return false;
    }
}

} // namespace

DXGI_FORMAT UnwrapUavDxgi(DXGI_FORMAT fmt) {
    if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return fmt;
}

VkFormat FfxSurfaceFormatToVk(uint32_t ffxFmt) {
    switch (ffxFmt) {
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_TYPELESS: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_TYPELESS: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R32G32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32G32_TYPELESS:       return VK_FORMAT_R32G32_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R16G16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16G16_TYPELESS:       return VK_FORMAT_R16G16_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16_TYPELESS:          return VK_FORMAT_R16_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R16_UNORM:             return VK_FORMAT_R16_UNORM;
    case FFX_API_SURFACE_FORMAT_R16_SNORM:             return VK_FORMAT_R16_SNORM;
    case FFX_API_SURFACE_FORMAT_R32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32_TYPELESS:          return VK_FORMAT_R32_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM:
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_TYPELESS:     return VK_FORMAT_R8G8B8A8_UNORM;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB:         return VK_FORMAT_R8G8B8A8_SRGB;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_SNORM:        return VK_FORMAT_R8G8B8A8_SNORM;
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM:
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_TYPELESS:     return VK_FORMAT_B8G8R8A8_UNORM;
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB:         return VK_FORMAT_B8G8R8A8_SRGB;
    case FFX_API_SURFACE_FORMAT_R8G8_UNORM:
    case FFX_API_SURFACE_FORMAT_R8G8_TYPELESS:         return VK_FORMAT_R8G8_UNORM;
    case FFX_API_SURFACE_FORMAT_R8_UNORM:
    case FFX_API_SURFACE_FORMAT_R8_TYPELESS:           return VK_FORMAT_R8_UNORM;
    case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT:       return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM:
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP:    return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

DXGI_FORMAT FfxSurfaceFormatToDxgi(uint32_t ffxFmt) {
    switch (ffxFmt) {
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case FFX_API_SURFACE_FORMAT_R32G32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
    case FFX_API_SURFACE_FORMAT_R16G16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case FFX_API_SURFACE_FORMAT_R16_FLOAT:
    case FFX_API_SURFACE_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
    case FFX_API_SURFACE_FORMAT_R16_UNORM:             return DXGI_FORMAT_R16_UNORM;
    case FFX_API_SURFACE_FORMAT_R8G8_UNORM:
    case FFX_API_SURFACE_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
    case FFX_API_SURFACE_FORMAT_R8_UNORM:
    case FFX_API_SURFACE_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
    case FFX_API_SURFACE_FORMAT_R32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT:       return DXGI_FORMAT_R11G11B10_FLOAT;
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM:
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM:
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB:         return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM:
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB:         return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

VkImageLayout FfxStateToVkLayout(uint32_t ffxState, bool isDepth) {
    if (ffxState & FFX_API_RESOURCE_STATE_UNORDERED_ACCESS) return VK_IMAGE_LAYOUT_GENERAL;
    if (ffxState & FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT) {
        return (ffxState & (FFX_API_RESOURCE_STATE_COMPUTE_READ | FFX_API_RESOURCE_STATE_PIXEL_READ))
                   ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                   : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
    if (ffxState & (FFX_API_RESOURCE_STATE_COMPUTE_READ | FFX_API_RESOURCE_STATE_PIXEL_READ)) {
        return isDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COPY_SRC) return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (ffxState & FFX_API_RESOURCE_STATE_COPY_DEST) return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (ffxState & FFX_API_RESOURCE_STATE_RENDER_TARGET) return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (ffxState & FFX_API_RESOURCE_STATE_PRESENT) return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    return VK_IMAGE_LAYOUT_GENERAL;
}

bool VulkanComputeBridge::Init(VkPhysicalDevice physical, VkDevice device, PFN_vkGetDeviceProcAddr proc,
                               ID3D12Device* renderDx, LogLine logFn) {
    if (ready_ && device_ == device && renderDx_ == renderDx) return true;
    if (ready_) Shutdown(device_);
    if (!physical || !device || !proc || !renderDx) return false;

    physical_ = physical;
    device_ = device;
    getProc_ = proc;
    renderDx_ = renderDx;
    log_ = logFn;

    uint32_t qCount = 0;
    const auto getQProps = VulkanLoaderProc<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        "vkGetPhysicalDeviceQueueFamilyProperties");
    if (getQProps) getQProps(physical, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    if (qCount && getQProps) getQProps(physical, &qCount, qProps.data());
    queueFamily_ = 0;
    for (uint32_t i = 0; i < qCount; ++i) {
        if ((qProps[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            queueFamily_ = i;
            break;
        }
    }

    auto load = [&](auto& fn, const char* name) -> bool {
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(proc(device, name));
        return fn != nullptr;
    };
    const bool procsOk =
        load(vkGetDeviceQueue_, "vkGetDeviceQueue") &&
        load(vkCreateShaderModule_, "vkCreateShaderModule") &&
        load(vkDestroyShaderModule_, "vkDestroyShaderModule") &&
        load(vkCreateDescriptorSetLayout_, "vkCreateDescriptorSetLayout") &&
        load(vkDestroyDescriptorSetLayout_, "vkDestroyDescriptorSetLayout") &&
        load(vkCreatePipelineLayout_, "vkCreatePipelineLayout") &&
        load(vkDestroyPipelineLayout_, "vkDestroyPipelineLayout") &&
        load(vkCreateComputePipelines_, "vkCreateComputePipelines") &&
        load(vkDestroyPipeline_, "vkDestroyPipeline") &&
        load(vkCreateDescriptorPool_, "vkCreateDescriptorPool") &&
        load(vkDestroyDescriptorPool_, "vkDestroyDescriptorPool") &&
        load(vkAllocateDescriptorSets_, "vkAllocateDescriptorSets") &&
        load(vkUpdateDescriptorSets_, "vkUpdateDescriptorSets") &&
        load(vkCreateImageView_, "vkCreateImageView") &&
        load(vkDestroyImageView_, "vkDestroyImageView") &&
        load(vkCmdBindPipeline_, "vkCmdBindPipeline") &&
        load(vkCmdBindDescriptorSets_, "vkCmdBindDescriptorSets") &&
        load(vkCmdPushConstants_, "vkCmdPushConstants") &&
        load(vkCmdDispatch_, "vkCmdDispatch") &&
        load(vkCmdPipelineBarrier_, "vkCmdPipelineBarrier");

    if (!procsOk || !CreatePipelines(logFn)) {
        Shutdown(device_);
        return false;
    }

    ready_ = true;
    if (log_) log_("[2RadeonNR Vulkan] compute bridge ready (B aux)");
    return true;
}

bool VulkanComputeBridge::CreatePipelines(LogLine logFn) {
    VkDescriptorSetLayoutBinding auxB[2] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = 2;
    dci.pBindings = auxB;
    if (vkCreateDescriptorSetLayout_(device_, &dci, nullptr, &dslPackAux_) != VK_SUCCESS) return false;

    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t) * 9};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dslPackAux_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout_(device_, &plci, nullptr, &plPackAux_) != VK_SUCCESS) return false;

    auto mkPipe = [&](const uint32_t* spv, size_t bytes, VkPipelineLayout layout, VkPipeline& out) -> bool {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = bytes;
        smci.pCode = spv;
        VkShaderModule sm = VK_NULL_HANDLE;
        if (vkCreateShaderModule_(device_, &smci, nullptr, &sm) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                      VK_SHADER_STAGE_COMPUTE_BIT, sm, "CSMain", nullptr};
        cpci.layout = layout;
        const VkResult r = vkCreateComputePipelines_(device_, VK_NULL_HANDLE, 1, &cpci, nullptr, &out);
        vkDestroyShaderModule_(device_, sm, nullptr);
        return r == VK_SUCCESS;
    };
    if (!mkPipe(kSpvPackMv, sizeof(kSpvPackMv), plPackAux_, pipePackMv_) ||
        !mkPipe(kSpvPackDepth, sizeof(kSpvPackDepth), plPackAux_, pipePackDepth_)) {
        if (logFn) logFn("[2RadeonNR Vulkan] create aux pack compute pipelines failed");
        return false;
    }

    const VkDescriptorPoolSize poolSizes[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, static_cast<uint32_t>(kAuxRingCount * 2)},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, static_cast<uint32_t>(kAuxRingCount * 2)},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = static_cast<uint32_t>(kAuxRingCount * 2);
    dpci.poolSizeCount = ARRAYSIZE(poolSizes);
    dpci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool_(device_, &dpci, nullptr, &descPool_) != VK_SUCCESS) return false;

    for (int i = 0; i < kAuxRingCount; ++i) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descPool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dslPackAux_;
        if (vkAllocateDescriptorSets_(device_, &ai, &setsMv_[i]) != VK_SUCCESS ||
            vkAllocateDescriptorSets_(device_, &ai, &setsDepth_[i]) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

bool VulkanComputeBridge::EnsureBFences(int idx, LogLine logFn) {
    auto& slot = slots_[idx];
    if (slot.retiredDx) return true;
    Microsoft::WRL::ComPtr<ID3D12Fence> retired;
    if (FAILED(renderDx_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&retired)))) {
        if (logFn) logFn("[2RadeonNR Vulkan] create consumer fence failed");
        return false;
    }
    slot.retiredDx = retired;
    return true;
}

static bool CaptureProducerComplete(const AuxPackSlot& slot) {
    if (slot.captureSubmitting) return false;
    if (!slot.readyValue) return true;
    if (!slot.readyDx) return false;
    const UINT64 completed = slot.readyDx->GetCompletedValue();
    return completed != UINT64_MAX && completed >= slot.readyValue;
}

bool VulkanComputeBridge::EnsureBResources(int idx, uint32_t netW, uint32_t netH, LogLine logFn) {
    if (!EnsureBFences(idx, logFn)) return false;
    const auto getMemProps = VulkanLoaderProc<PFN_vkGetPhysicalDeviceMemoryProperties>(
        "vkGetPhysicalDeviceMemoryProperties");
    if (!getMemProps) return false;
    if (!netW || !netH) { netW = kAuxNetW; netH = kAuxNetH; }
    auto& slot = slots_[idx];
    if (slot.mv1080 && slot.depth1080 && slot.mvOutView && slot.depthOutView &&
        slot.bAuxW == netW && slot.bAuxH == netH) return true;
    DestroyImageView(slot.mvOutView);
    DestroyImageView(slot.depthOutView);
    slot.mvVk = SharedImage{};
    slot.depthVk = SharedImage{};
    slot.mv1080.Reset();
    slot.depth1080.Reset();
    slot.initialized = false;

    auto mkTex = [&](DXGI_FORMAT dxFmt, VkFormat vkFmt, UINT w, UINT h,
                     Microsoft::WRL::ComPtr<ID3D12Resource>& dxRes, SharedImage& vkImg) -> bool {
        if (dxRes) return true;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = dxFmt; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(renderDx_->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_SHARED, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dxRes)))) {
            return false;
        }
        InteropDevice access{device_, getProc_, {}};
        getMemProps(physical_, &access.memoryProperties);
        const auto ir = vkImg.Open(access, dxRes.Get(), vkFmt,
                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        if (!ir) {
            if (logFn) logFn(ir.operation);
            dxRes.Reset();
            return false;
        }
        return true;
    };
    if (mkTex(DXGI_FORMAT_R16G16_FLOAT, VK_FORMAT_R16G16_SFLOAT, netW, netH, slot.mv1080, slot.mvVk) &&
        mkTex(DXGI_FORMAT_R32_FLOAT, VK_FORMAT_R32_SFLOAT, netW, netH, slot.depth1080, slot.depthVk)) {
        slot.mvOutView = CreateImageView(slot.mvVk.Image(), VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT);
        slot.depthOutView = CreateImageView(slot.depthVk.Image(), VK_FORMAT_R32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT);
        if (slot.mvOutView && slot.depthOutView) {
            slot.bAuxW = netW;
            slot.bAuxH = netH;
            return true;
        }
        DestroyImageView(slot.mvOutView);
        DestroyImageView(slot.depthOutView);
    }
    return false;
}

VkImageView VulkanComputeBridge::CreateImageView(VkImage img, VkFormat fmt, VkImageAspectFlags aspect) {
    if (!img || fmt == VK_FORMAT_UNDEFINED || !vkCreateImageView_) return VK_NULL_HANDLE;
    VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    iv.image = img;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = fmt;
    iv.subresourceRange = {aspect, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    return (vkCreateImageView_(device_, &iv, nullptr, &view) == VK_SUCCESS) ? view : VK_NULL_HANDLE;
}

void VulkanComputeBridge::DestroyImageView(VkImageView& view) {
    if (view != VK_NULL_HANDLE) {
        if (vkDestroyImageView_ && device_ != VK_NULL_HANDLE) {
            vkDestroyImageView_(device_, view, nullptr);
        }
        view = VK_NULL_HANDLE;
    }
}

int VulkanComputeBridge::RecordDispatchPack(const ffxDispatchDescUpscale& desc, uint32_t createFlags,
                                            int frameNumber, uint32_t netW, uint32_t netH,
                                            const TwoRadeonNrVkRrGuides* rr) {
    if (!ready_ || !desc.commandList) return -1;
    if (rr && rr->queueFamily != queueFamily_) return -1;
    const bool mvDisp = (createFlags & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) != 0;
    const auto mvExtent = mvDisp ? desc.upscaleSize : desc.renderSize;
    const uint32_t mvX = rr ? static_cast<uint32_t>(rr->motion.origin.x) : 0u;
    const uint32_t mvY = rr ? static_cast<uint32_t>(rr->motion.origin.y) : 0u;
    const uint32_t depthX = rr ? static_cast<uint32_t>(rr->depth.origin.x) : 0u;
    const uint32_t depthY = rr ? static_cast<uint32_t>(rr->depth.origin.y) : 0u;
    const uint32_t mvWidth = std::min(mvExtent.width, desc.motionVectors.description.width - mvX);
    const uint32_t mvHeight = std::min(mvExtent.height, desc.motionVectors.description.height - mvY);
    const uint32_t depthWidth = rr ? std::min(desc.renderSize.width, rr->depth.size.width - depthX) : desc.renderSize.width;
    const uint32_t depthHeight = rr ? std::min(desc.renderSize.height, rr->depth.size.height - depthY) : desc.renderSize.height;
    const auto cmd = reinterpret_cast<VkCommandBuffer>(desc.commandList);
    if (!netW || !netH) { netW = kAuxNetW; netH = kAuxNetH; }

    for (auto& s : slots_) {
        if (s.readyForSubmit && !s.captureSubmitting && s.pendingCmd == cmd) {
            if (rr || s.fromRr) return -1;
            s.readyForSubmit = false;
            s.pendingCmd = VK_NULL_HANDLE;
            DestroyImageView(s.mvInView);
            DestroyImageView(s.depInView);
        }
    }

    int idx = -1;
    for (int offset = 0; offset < kAuxRingCount; ++offset) {
        const int cand = (nextSlot_ + offset) % kAuxRingCount;
        auto& s = slots_[cand];
        if (s.readyForSubmit || !CaptureProducerComplete(s)) continue;
        if (s.retiredDx && s.retiredValue > 0) {
            const UINT64 ret = s.retiredDx->GetCompletedValue();
            if (ret == UINT64_MAX || ret < s.retiredValue) continue;
        }
        idx = cand;
        break;
    }
    if (idx < 0 && !rr) {
        // Reclaim any abandoned unsubmitted command buffer older than a full ring window.
        for (int offset = 0; offset < kAuxRingCount; ++offset) {
            const int cand = (nextSlot_ + offset) % kAuxRingCount;
            auto& s = slots_[cand];
            if (!s.readyForSubmit || s.captureSubmitting || s.fromRr || (frameNumber - s.frame) < kAuxRingCount) continue;
            if (!CaptureProducerComplete(s)) continue;
            if (s.retiredDx && s.retiredValue > 0) {
                const UINT64 ret = s.retiredDx->GetCompletedValue();
                if (ret == UINT64_MAX || ret < s.retiredValue) continue;
            }
            s.readyForSubmit = false;
            s.pendingCmd = VK_NULL_HANDLE;
            idx = cand;
            break;
        }
    }
    if (idx < 0) return -1;
    auto& slot = slots_[idx];
    // Destroy previous frame's external input views only after this slot's GPU work has retired.
    DestroyImageView(slot.mvInView);
    DestroyImageView(slot.depInView);
    if (!EnsureBResources(idx, netW, netH, log_)) return -1;

    const bool haveMv = rr || (desc.motionVectors.resource != nullptr &&
                         desc.motionVectors.description.width > 0 &&
                         desc.motionVectors.description.height > 0 &&
                         FfxSurfaceFormatToVk(desc.motionVectors.description.format) != VK_FORMAT_UNDEFINED);
    const bool haveDep = rr || (desc.depth.resource != nullptr &&
                          desc.depth.description.width > 0 &&
                          desc.depth.description.height > 0 &&
                          FfxSurfaceFormatToVk(desc.depth.description.format) != VK_FORMAT_UNDEFINED);
    if (!haveMv && !haveDep) return -1;

    nextSlot_ = (idx + 1) % kAuxRingCount;

    auto barrierImg = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags srcA, VkAccessFlags dstA,
                          VkImageAspectFlags aspect, uint32_t srcQ, uint32_t dstQ,
                          VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = srcA; b.dstAccessMask = dstA;
        b.oldLayout = oldL; b.newLayout = newL;
        b.srcQueueFamilyIndex = srcQ; b.dstQueueFamilyIndex = dstQ;
        b.image = img;
        b.subresourceRange = {aspect, 0, 1, 0, 1};
        vkCmdPipelineBarrier_(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    const uint32_t gx = (netW + 7) / 8;
    const uint32_t gy = (netH + 7) / 8;
    if (rr) {
        // Mochizuki reads the NGX views as shader inputs, including their mip, layer and swizzle.
        const VkMemoryBarrier guideRead{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
        vkCmdPipelineBarrier_(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 1, &guideRead, 0, nullptr, 0, nullptr);
    }

    slot.hasMv = false;
    if (haveMv) {
        const VkImage mvImg = reinterpret_cast<VkImage>(desc.motionVectors.resource);
        const VkFormat mvFmt = FfxSurfaceFormatToVk(desc.motionVectors.description.format);
        const VkImageLayout mvOrig = rr ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : FfxStateToVkLayout(desc.motionVectors.state, false);
        if (!rr) slot.mvInView = CreateImageView(mvImg, mvFmt, VK_IMAGE_ASPECT_COLOR_BIT);
        const VkImageView mvInView = rr ? rr->motion.view : slot.mvInView;
        const VkImageView mvOutView = slot.mvOutView;
        if (mvInView && mvOutView) {
            if (mvOrig != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                barrierImg(mvImg, mvOrig, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT, VK_QUEUE_FAMILY_IGNORED,
                           VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            }
            barrierImg(slot.mvVk.Image(),
                       slot.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                       slot.initialized ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
                       slot.initialized ? queueFamily_ : VK_QUEUE_FAMILY_IGNORED,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

            VkDescriptorImageInfo inInfo{VK_NULL_HANDLE, mvInView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, mvOutView, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet writes[2]{};
            writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setsMv_[idx], 0, 0, 1,
                         VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &inInfo, nullptr, nullptr};
            writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setsMv_[idx], 1, 0, 1,
                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outInfo, nullptr, nullptr};
            vkUpdateDescriptorSets_(device_, 2, writes, 0, nullptr);

            const uint32_t flipY = IsUnityVulkanProcess() ? 1u : 0u;
            const uint32_t pc[9] = {netW, netH, desc.motionVectors.description.width,
                                    desc.motionVectors.description.height, mvX, mvY, mvWidth, mvHeight, flipY};
            vkCmdBindPipeline_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipePackMv_);
            vkCmdBindDescriptorSets_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, plPackAux_, 0, 1, &setsMv_[idx], 0, nullptr);
            vkCmdPushConstants_(cmd, plPackAux_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
            vkCmdDispatch_(cmd, gx, gy, 1);

            barrierImg(slot.mvVk.Image(), VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, 0, VK_IMAGE_ASPECT_COLOR_BIT,
                       queueFamily_, VK_QUEUE_FAMILY_EXTERNAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            if (mvOrig != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                barrierImg(mvImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, mvOrig, VK_ACCESS_SHADER_READ_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            }
            slot.hasMv = true;
        }
    } else {
        slot.hasMv = false;
    }

    slot.hasDepth = false;
    if (haveDep) {
        const VkImage depImg = reinterpret_cast<VkImage>(desc.depth.resource);
        const VkFormat depFmt = FfxSurfaceFormatToVk(desc.depth.description.format);
        const bool isDepthAspect = (desc.depth.description.usage & FFX_API_RESOURCE_USAGE_DEPTHTARGET) != 0;
        const VkImageAspectFlags depAspect = isDepthAspect ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        const VkImageLayout depOrig = FfxStateToVkLayout(desc.depth.state, isDepthAspect);
        const VkImageLayout depRead = isDepthAspect ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (!rr) slot.depInView = CreateImageView(depImg, depFmt, depAspect);
        const VkImageView depInView = rr ? rr->depth.view : slot.depInView;
        const VkImageView depOutView = slot.depthOutView;
        if (depInView && depOutView) {
            if (!rr && depOrig != depRead) {
                barrierImg(depImg, depOrig, depRead, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                           depAspect, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            }
            barrierImg(slot.depthVk.Image(),
                       slot.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                       slot.initialized ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
                       slot.initialized ? queueFamily_ : VK_QUEUE_FAMILY_IGNORED,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

            VkDescriptorImageInfo inInfo{VK_NULL_HANDLE, depInView, depRead};
            VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, depOutView, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet writes[2]{};
            writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setsDepth_[idx], 0, 0, 1,
                         VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &inInfo, nullptr, nullptr};
            writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setsDepth_[idx], 1, 0, 1,
                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outInfo, nullptr, nullptr};
            vkUpdateDescriptorSets_(device_, 2, writes, 0, nullptr);

            const uint32_t flipY = IsUnityVulkanProcess() ? 1u : 0u;
            const uint32_t pc[9] = {netW, netH, desc.depth.description.width, desc.depth.description.height,
                                    depthX, depthY, depthWidth, depthHeight, flipY};
            vkCmdBindPipeline_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipePackDepth_);
            vkCmdBindDescriptorSets_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, plPackAux_, 0, 1, &setsDepth_[idx], 0, nullptr);
            vkCmdPushConstants_(cmd, plPackAux_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
            vkCmdDispatch_(cmd, gx, gy, 1);

            barrierImg(slot.depthVk.Image(), VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, 0, VK_IMAGE_ASPECT_COLOR_BIT,
                       queueFamily_, VK_QUEUE_FAMILY_EXTERNAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            if (!rr && depOrig != depRead) {
                barrierImg(depImg, depRead, depOrig, VK_ACCESS_SHADER_READ_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, depAspect,
                           VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            }
            slot.hasDepth = true;
        }
    } else {
        slot.hasDepth = false;
    }

    slot.readyForSubmit = true;
    slot.submitted = false;
    slot.usable = !rr;
    slot.fromRr = rr != nullptr;
    slot.pendingCmd = cmd;
    slot.frame = frameNumber;
    const uint32_t flipY = IsUnityVulkanProcess() ? 1u : 0u;
    slot.createFlags = createFlags;
    slot.jitterX = desc.jitterOffset.x;
    slot.jitterY = flipY ? -desc.jitterOffset.y : desc.jitterOffset.y;

    slot.mvScaleX = mvWidth && std::isfinite(desc.motionVectorScale.x)
        ? desc.motionVectorScale.x * float(netW) / float(mvWidth) : 0.0f;
    slot.mvScaleY = mvHeight && std::isfinite(desc.motionVectorScale.y)
        ? desc.motionVectorScale.y * float(netH) / float(mvHeight) : 0.0f;

    if (log_ && (frameNumber <= 3 || frameNumber % 300 == 0)) {
        char msg[384];
        std::snprintf(msg, sizeof(msg),
                      "[2RadeonNR Vulkan] B-Aux frame=%d colTex=%ux%u mvTex=%ux%u depTex=%ux%u render=%ux%u up=%ux%u mvRect=%ux%u "
                      "rawMvScale=(%.4f, %.4f) netMvScale=(%.4f, %.4f) flags=0x%X flipY=%u",
                      frameNumber,
                      desc.color.description.width, desc.color.description.height,
                      desc.motionVectors.description.width, desc.motionVectors.description.height,
                      desc.depth.description.width, desc.depth.description.height,
                      desc.renderSize.width, desc.renderSize.height,
                      desc.upscaleSize.width, desc.upscaleSize.height,
                      mvWidth, mvHeight,
                      desc.motionVectorScale.x, desc.motionVectorScale.y,
                      slot.mvScaleX, slot.mvScaleY, createFlags, flipY);
        log_(msg);
    }

    uint32_t f = 4u;
    if (createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) f |= 1u;
    if (mvDisp) f |= 2u;
    if (IsColorFormatHdr(desc.color.description.format) || (createFlags & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE)) f |= 8u;
    if (desc.flags & FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ) f |= 32u;
    if (desc.reset) f |= 16u;
    if (rr && (createFlags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE)) f |= 64u;
    slot.flags = f;
    return idx;
}

void VulkanComputeBridge::FinishRrGuides(VkCommandBuffer command, int capture, bool success) {
    auto* slot = Slot(capture);
    if (slot && slot->fromRr && slot->readyForSubmit && slot->pendingCmd == command) slot->usable = success;
}

void VulkanComputeBridge::DiscardRrGuides(VkCommandBuffer command) {
    for (auto& slot : slots_) {
        if (slot.fromRr && slot.readyForSubmit && !slot.captureSubmitting && slot.pendingCmd == command) {
            slot.readyForSubmit = false;
            slot.pendingCmd = VK_NULL_HANDLE;
        }
    }
}

bool VulkanComputeBridge::PrepareSubmit(VkQueue queue, uint32_t count, const VkCommandBuffer* cmds,
                                        VkSemaphore* signal, uint64_t* value, Batch& batch) {
    if (!ready_ || !queue || !count || !cmds) return false;
    auto contains = [&](VkCommandBuffer cmd) {
        return cmd && std::find(cmds, cmds + count, cmd) != cmds + count;
    };
    bool matched = false;
    for (int i = 0; i < kAuxRingCount; ++i) {
        const auto& s = slots_[i];
        batch.capture[i] = s.readyForSubmit && !s.captureSubmitting && contains(s.pendingCmd);
        matched |= batch.capture[i];
    }
    if (!matched) return false;
    auto& timeline = timelines_[queue];
    if (!timeline.fence) {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        if (FAILED(renderDx_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
            !timeline.semaphore.Open({device_, getProc_, {}}, fence.Get())) return false;
        timeline.fence = fence;
    }
    batch.fence = timeline.fence;
    batch.value = ++timeline.value;
    *value = batch.value;
    *signal = timeline.semaphore.Semaphore();
    for (int i = 0; i < kAuxRingCount; ++i) {
        if (batch.capture[i]) slots_[i].captureSubmitting = true;
    }
    return true;
}

void VulkanComputeBridge::FinishSubmit(const Batch& batch, VkResult result) {
    const bool success = result == VK_SUCCESS;
    for (int i = 0; i < kAuxRingCount; ++i) {
        auto& s = slots_[i];
        if (batch.capture[i]) {
            s.readyForSubmit = false;
            s.captureSubmitting = false;
            s.pendingCmd = VK_NULL_HANDLE;
            s.submitted = success && s.usable;
            if (success) {
                s.initialized = true;
                s.readyDx = batch.fence;
                s.readyValue = batch.value;
                latestSubmittedSlot_ = i;
            }
        }
    }
}

AuxPackSlot* VulkanComputeBridge::FindSubmittedBSlot(int lastConsumedFrame, int maxFrame,
                                                     uint32_t netW, uint32_t netH) {
    // FIFO pairing: Unity/Vulkan often records & submits ffxDispatch 1 frame ahead of
    // vkQueuePresentKHR. Grabbing the newest frame causes a 1-frame Color/MV mismatch
    // (visible as surface flicker on camera pan) and starves the next Present (mv=zero).
    // Pick the oldest unconsumed submitted B-Aux slot within a 2-frame catch-up window.
    int newestFrame = -1;
    for (const auto& s : slots_) {
        if (s.submitted && s.frame > lastConsumedFrame &&
            s.frame <= maxFrame && s.bAuxW == netW && s.bAuxH == netH) {
            if (s.frame > newestFrame) newestFrame = s.frame;
        }
    }
    if (newestFrame < 0) return nullptr;
    const int minKeepFrame = newestFrame - 2;
    AuxPackSlot* best = nullptr;
    for (auto& s : slots_) {
        if (s.submitted && s.frame > lastConsumedFrame &&
            s.frame >= minKeepFrame && s.frame <= newestFrame &&
            s.bAuxW == netW && s.bAuxH == netH) {
            if (!best || s.frame < best->frame) best = &s;
        }
    }
    return best;
}

void VulkanComputeBridge::Shutdown(VkDevice device) {
    if (!device_ || (device && device != device_)) return;

    timelines_.clear();
    for (auto& s : slots_) {
        DestroyImageView(s.mvInView);
        DestroyImageView(s.depInView);
        DestroyImageView(s.mvOutView);
        DestroyImageView(s.depthOutView);
        s = {};
    }
    if (vkDestroyPipeline_) {
        if (pipePackMv_) vkDestroyPipeline_(device_, pipePackMv_, nullptr);
        if (pipePackDepth_) vkDestroyPipeline_(device_, pipePackDepth_, nullptr);
    }
    pipePackMv_ = pipePackDepth_ = VK_NULL_HANDLE;
    if (plPackAux_ && vkDestroyPipelineLayout_) vkDestroyPipelineLayout_(device_, plPackAux_, nullptr);
    plPackAux_ = VK_NULL_HANDLE;
    if (dslPackAux_ && vkDestroyDescriptorSetLayout_) vkDestroyDescriptorSetLayout_(device_, dslPackAux_, nullptr);
    dslPackAux_ = VK_NULL_HANDLE;
    if (descPool_ && vkDestroyDescriptorPool_) vkDestroyDescriptorPool_(device_, descPool_, nullptr);
    descPool_ = VK_NULL_HANDLE;

    ready_ = false;
    device_ = VK_NULL_HANDLE;
    renderDx_ = nullptr;
    latestSubmittedSlot_ = -1;
}

} // namespace TwoRadeonNrVk
