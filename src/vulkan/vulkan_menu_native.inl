// Adapted from DLSSNR-AMD 0.1.0-hotfix (c538883), windows/src/pe/nr_pe_menu_vk.inl.
// Copyright (c) 2026 mochizuki0323. MIT, see THIRD_PARTY_NOTICES.md.
namespace {

void vk_check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + ": " + std::to_string(result));
}

struct Encoding { uint32_t mode; float scale; const char* name; };
Encoding encoding_of(VkFormat format, VkColorSpaceKHR space) {
    constexpr float kWhiteNits = 203.f;   // the menu's white in HDR (BT.2408's graphics white)
    if (space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) return {2, kWhiteNits / 80.f, "scRGB, white at 203 nits"};
    if (space == VK_COLOR_SPACE_HDR10_ST2084_EXT) return {3, kWhiteNits / 10000.f, "HDR10 (PQ), white at 203 nits"};
    switch (format) {
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            return {1, 1.f, "sRGB format"};
        default: return {0, 1.f, "SDR"};
    }
}
#define VK_MENU_FUNCTIONS(X) \
    X(vkAllocateCommandBuffers) \
    X(vkAllocateDescriptorSets) \
    X(vkAllocateMemory) \
    X(vkBeginCommandBuffer) \
    X(vkBindImageMemory) \
    X(vkCmdBeginRenderPass) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindPipeline) \
    X(vkCmdDraw) \
    X(vkCmdEndRenderPass) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdPushConstants) \
    X(vkCreateCommandPool) \
    X(vkCreateDescriptorPool) \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreateFence) \
    X(vkCreateFramebuffer) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreateImage) \
    X(vkCreateImageView) \
    X(vkCreatePipelineLayout) \
    X(vkCreateRenderPass) \
    X(vkCreateSampler) \
    X(vkCreateSemaphore) \
    X(vkCreateShaderModule) \
    X(vkDestroyCommandPool) \
    X(vkDestroyDescriptorPool) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkDestroyFence) \
    X(vkDestroyFramebuffer) \
    X(vkDestroyImage) \
    X(vkDestroyImageView) \
    X(vkDestroyPipeline) \
    X(vkDestroyPipelineLayout) \
    X(vkDestroyRenderPass) \
    X(vkDestroySampler) \
    X(vkDestroySemaphore) \
    X(vkDestroyShaderModule) \
    X(vkEndCommandBuffer) \
    X(vkFreeMemory) \
    X(vkGetFenceStatus) \
    X(vkGetImageMemoryRequirements) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetSwapchainImagesKHR) \
    X(vkQueueSubmit) \
    X(vkResetCommandBuffer) \
    X(vkResetFences) \
    X(vkUpdateDescriptorSets)

struct VkMenuDispatch {
#define DECLARE_VK_MENU_PROC(name) PFN_##name name{};
    VK_MENU_FUNCTIONS(DECLARE_VK_MENU_PROC)
#undef DECLARE_VK_MENU_PROC

    static PFN_vkVoidFunction Resolve(const char* name, void* user) {
        const auto& frame = *static_cast<const TwoRadeonNrVkPresentInfo*>(user);
        if (auto proc = frame.deviceProc(frame.device, name)) return proc;
        const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
        const auto instanceProc = loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            GetProcAddress(loader, "vkGetInstanceProcAddr")) : nullptr;
        return instanceProc ? instanceProc(frame.instance, name) : nullptr;
    }

    void load(const TwoRadeonNrVkPresentInfo& frame) {
#define LOAD_VK_MENU_PROC(name) \
        name = reinterpret_cast<PFN_##name>(Resolve(#name, const_cast<TwoRadeonNrVkPresentInfo*>(&frame))); \
        if (!name) throw std::runtime_error("missing " #name);
        VK_MENU_FUNCTIONS(LOAD_VK_MENU_PROC)
#undef LOAD_VK_MENU_PROC
    }
};
#undef VK_MENU_FUNCTIONS

// The swapchain's acquired image permits semaphore reuse. Retired waits remain valid until device teardown.
struct VkMenuPresentWait {
    VkDevice device;
    PFN_vkDestroySemaphore destroy;
    VkSemaphore semaphore;
};
std::vector<VkMenuPresentWait> g_vkMenuWaits;

struct VkNativeMenu {
    VkMenuDispatch vk;
    VkSwapchainKHR swapchain{};
    VkDescriptorPool imguiDescriptors{};
    VkDevice device{};
    VkExtent2D extent{};
    Encoding encoding{};
    std::vector<VkImage> images;   // the swap chain's
    // The menu is drawn by ImGui into an 8-bit image of its own (`menu_*`, `draw_pass`), then laid over the swap chain
    // image in its encoding (`compose_*`, menu_compose.frag): the same menu on SDR, sRGB-format and HDR swap chains.
    VkImage menu_image{};
    VkDeviceMemory menu_memory{};
    VkImageView menu_view{};
    VkFramebuffer menu_frame{};
    VkRenderPass draw_pass{}, compose_pass{};
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> frames;
    VkSampler sampler{};
    VkDescriptorSetLayout set_layout{};
    VkDescriptorPool descriptors{};
    VkDescriptorSet set{};
    VkPipelineLayout layout{};
    VkPipeline compose{};
    ImGuiContext* context{};
    VkPhysicalDevice physical{};
    VkQueue queue{};
    VkCommandPool pool{};
    struct Submit { VkCommandBuffer cmd{}; VkFence fence{}; VkSemaphore done{}; };
    std::vector<Submit> submits;
    VkFormat format{};
    bool failed{};
    void init(const TwoRadeonNrVkPresentInfo& frame) {
        device = frame.device;
        physical = frame.physical;
        queue = frame.queue;
        format = frame.format;
        extent = frame.extent;
        swapchain = frame.swapchain;
        const uint32_t family = frame.queueFamily;
        const auto space = frame.colorSpace;
        vk.load(frame);
        uint32_t count = 0;
        vk_check(vk.vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr), "query menu swapchain count");
        if (count < 2) throw std::runtime_error("menu requires two swapchain images");
        images.resize(count);
        vk_check(vk.vkGetSwapchainImagesKHR(device, swapchain, &count, images.data()), "get menu swapchain images");
        images.resize(count);
        encoding = encoding_of(format, space);
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex=family;
        vk_check(vk.vkCreateCommandPool(device,&pci,nullptr,&pool),"menu command pool");
        submits.resize(images.size());
        g_vkMenuWaits.reserve(g_vkMenuWaits.size() + images.size());
        views.reserve(images.size());
        frames.reserve(images.size());
        for(auto& f:submits) {
            VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ca.commandPool=pool; ca.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; ca.commandBufferCount=1;
            vk_check(vk.vkAllocateCommandBuffers(device,&ca,&f.cmd),"menu command buffer");
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags=VK_FENCE_CREATE_SIGNALED_BIT;
            vk_check(vk.vkCreateFence(device,&fi,nullptr,&f.fence),"menu fence");
            VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vk_check(vk.vkCreateSemaphore(device,&si,nullptr,&f.done),"menu semaphore");
            g_vkMenuWaits.push_back({device, vk.vkDestroySemaphore, f.done});
        }
        // the menu's own image
        constexpr VkFormat kMenuFormat = VK_FORMAT_R8G8B8A8_UNORM;
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = kMenuFormat; ii.extent = {extent.width, extent.height, 1};
        ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vk_check(vk.vkCreateImage(device, &ii, nullptr, &menu_image), "menu image");
        VkMemoryRequirements req{};
        vk.vkGetImageMemoryRequirements(device, menu_image, &req);
        VkPhysicalDeviceMemoryProperties mem{};
        vk.vkGetPhysicalDeviceMemoryProperties(physical, &mem);
        uint32_t type = mem.memoryTypeCount;
        for (uint32_t i = 0; i < mem.memoryTypeCount && type == mem.memoryTypeCount; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
        for (uint32_t i = 0; i < mem.memoryTypeCount && type == mem.memoryTypeCount; ++i)
            if (req.memoryTypeBits & (1u << i)) type = i;
        if (type == mem.memoryTypeCount) throw std::runtime_error("no memory type for the menu image");
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size; ai.memoryTypeIndex = type;
        vk_check(vk.vkAllocateMemory(device, &ai, nullptr, &menu_memory), "menu memory");
        vk_check(vk.vkBindImageMemory(device, menu_image, menu_memory, 0), "menu memory bind");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = menu_image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = kMenuFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vk.vkCreateImageView(device, &vi, nullptr, &menu_view), "menu view");

        // ImGui draws into it from transparent black; the composite pass reads it
        VkAttachmentDescription a{};
        a.format = kMenuFormat; a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkAttachmentReference colour{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1; sub.pColorAttachments = &colour;
        VkSubpassDependency deps[2]{};
        // after the previous frame's composite has read it; before this frame's composite reads it
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL; deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; deps[0].srcAccessMask = 0;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        deps[1].srcSubpass = 0; deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = 1; rp.pAttachments = &a; rp.subpassCount = 1; rp.pSubpasses = &sub;
        rp.dependencyCount = 2; rp.pDependencies = deps;
        vk_check(vk.vkCreateRenderPass(device, &rp, nullptr, &draw_pass), "menu render pass");
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = draw_pass; fi.attachmentCount = 1; fi.pAttachments = &menu_view;
        fi.width = extent.width; fi.height = extent.height; fi.layers = 1;
        vk_check(vk.vkCreateFramebuffer(device, &fi, nullptr, &menu_frame), "menu framebuffer");

        // the composite pass: over the swap chain image as the game left it
        a.format = format;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        rp.dependencyCount = 0; rp.pDependencies = nullptr;
        vk_check(vk.vkCreateRenderPass(device, &rp, nullptr, &compose_pass), "composite render pass");
        for (VkImage image : images) {
            vi.image = image; vi.format = format;
            VkImageView view{};
            vk_check(vk.vkCreateImageView(device, &vi, nullptr, &view), "image view");
            views.push_back(view);
            fi.renderPass = compose_pass; fi.pAttachments = &views.back();
            VkFramebuffer fb{};
            vk_check(vk.vkCreateFramebuffer(device, &fi, nullptr, &fb), "framebuffer");
            frames.push_back(fb);
        }

        // the composite pipeline
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vk_check(vk.vkCreateSampler(device, &si, nullptr, &sampler), "sampler");
        VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &sampler};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 1; li.pBindings = &binding;
        vk_check(vk.vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout), "descriptor set layout");
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 1; pi.poolSizeCount = 1; pi.pPoolSizes = &size;
        vk_check(vk.vkCreateDescriptorPool(device, &pi, nullptr, &descriptors), "descriptor pool");
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        da.descriptorPool = descriptors; da.descriptorSetCount = 1; da.pSetLayouts = &set_layout;
        vk_check(vk.vkAllocateDescriptorSets(device, &da, &set), "descriptor set");
        VkDescriptorImageInfo image_info{sampler, menu_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &image_info;
        vk.vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1; pl.pSetLayouts = &set_layout; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &push;
        vk_check(vk.vkCreatePipelineLayout(device, &pl, nullptr, &layout), "pipeline layout");
        VkShaderModule modules[2]{};
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof kMenuComposeVert; mi.pCode = kMenuComposeVert;
        vk_check(vk.vkCreateShaderModule(device, &mi, nullptr, &modules[0]), "vertex shader");
        mi.codeSize = sizeof kMenuComposeFrag; mi.pCode = kMenuComposeFrag;
        const VkResult fr = vk.vkCreateShaderModule(device, &mi, nullptr, &modules[1]);
        if (fr != VK_SUCCESS) { vk.vkDestroyShaderModule(device, modules[0], nullptr); vk_check(fr, "fragment shader"); }
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = modules[0]; stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = modules[1]; stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
        VkRect2D scissor{{0, 0}, extent};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1; vp.pViewports = &viewport; vp.scissorCount = 1; vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.blendEnable = VK_TRUE;   // premultiplied over the game's colour; the game's alpha kept
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE; blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.colorBlendOp = VK_BLEND_OP_ADD;
        blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO; blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.alphaBlendOp = VK_BLEND_OP_ADD;
        blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1; cb.pAttachments = &blend;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.stageCount = 2; gp.pStages = stages; gp.pVertexInputState = &vin; gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb;
        gp.layout = layout; gp.renderPass = compose_pass; gp.subpass = 0;
        const VkResult pr = vk.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gp, nullptr, &compose);
        vk.vkDestroyShaderModule(device, modules[0], nullptr);
        vk.vkDestroyShaderModule(device, modules[1], nullptr);
        vk_check(pr, "composite pipeline");
        VkDescriptorPoolSize uiSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
        pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pi.maxSets = uiSize.descriptorCount;
        pi.pPoolSizes = &uiSize;
        vk_check(vk.vkCreateDescriptorPool(device, &pi, nullptr, &imguiDescriptors), "ImGui descriptor pool");

        context = ImGui::CreateContext();
        ImGui::SetCurrentContext(context);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = io.LogFilename = nullptr;
        if (!AddMenuChineseFont(io)) io.Fonts->AddFontDefault();
        ImGui::StyleColorsDark();
        ImGui::GetStyle().ScaleAllSizes(1.6f);
        if (!ImGui_ImplVulkan_LoadFunctions(VkMenuDispatch::Resolve, const_cast<TwoRadeonNrVkPresentInfo*>(&frame)))
            throw std::runtime_error("ImGui Vulkan functions unavailable");
        ImGui_ImplVulkan_InitInfo init{};
        init.Instance = frame.instance;
        init.PhysicalDevice = physical;
        init.Device = device;
        init.QueueFamily = family;
        init.Queue = queue;
        init.RenderPass = draw_pass;
        init.MinImageCount = 2;
        init.ImageCount = static_cast<uint32_t>(images.size());
        init.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        init.DescriptorPool = imguiDescriptors;
        init.CheckVkResultFn = [](VkResult result) { vk_check(result, "ImGui Vulkan"); };
        if (!ImGui_ImplVulkan_Init(&init)) throw std::runtime_error("ImGui Vulkan initialization failed");
    }

    ~VkNativeMenu() {
        VkMenuContextScope scope;
        if (context) {
            ImGui::SetCurrentContext(context);
            if (ImGui::GetIO().BackendRendererUserData) ImGui_ImplVulkan_Shutdown();
            if (g_vkLastMenuContext == context) g_vkLastMenuContext = nullptr;
            ImGui::DestroyContext(context);
        }
        for (auto& submission : submits)
            if (submission.fence) vk.vkDestroyFence(device, submission.fence, nullptr);
        if (pool) vk.vkDestroyCommandPool(device, pool, nullptr);
        if (compose) vk.vkDestroyPipeline(device, compose, nullptr);
        if (layout) vk.vkDestroyPipelineLayout(device, layout, nullptr);
        if (imguiDescriptors) vk.vkDestroyDescriptorPool(device, imguiDescriptors, nullptr);
        if (descriptors) vk.vkDestroyDescriptorPool(device, descriptors, nullptr);
        if (set_layout) vk.vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
        if (sampler) vk.vkDestroySampler(device, sampler, nullptr);
        for (auto framebuffer : frames) vk.vkDestroyFramebuffer(device, framebuffer, nullptr);
        for (auto view : views) vk.vkDestroyImageView(device, view, nullptr);
        if (menu_frame) vk.vkDestroyFramebuffer(device, menu_frame, nullptr);
        if (compose_pass) vk.vkDestroyRenderPass(device, compose_pass, nullptr);
        if (draw_pass) vk.vkDestroyRenderPass(device, draw_pass, nullptr);
        if (menu_view) vk.vkDestroyImageView(device, menu_view, nullptr);
        if (menu_image) vk.vkDestroyImage(device, menu_image, nullptr);
        if (menu_memory) vk.vkFreeMemory(device, menu_memory, nullptr);
    }

    void record(VkCommandBuffer cmd, uint32_t index) {
        VkClearValue clear{};
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = draw_pass; rb.framebuffer = menu_frame; rb.renderArea = {{0, 0}, extent};
        rb.clearValueCount = 1; rb.pClearValues = &clear;
        vk.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
        vk.vkCmdEndRenderPass(cmd);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.image = images[index];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                              nullptr, 0, nullptr, 1, &b);
        rb.renderPass = compose_pass; rb.framebuffer = frames[index];
        rb.clearValueCount = 0; rb.pClearValues = nullptr;
        vk.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, compose);
        vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        const struct { uint32_t mode; float scale; } push{encoding.mode, encoding.scale};
        vk.vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
        vk.vkCmdDraw(cmd, 3, 1, 0, 0);
        vk.vkCmdEndRenderPass(cmd);
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; b.dstAccessMask = 0;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                              nullptr, 0, nullptr, 1, &b);
    }

    VkSemaphore present(HWND window, const VkPresentInfoKHR& info, VkSemaphore prior) {
        const uint32_t index = info.pImageIndices[0];
        if (index >= submits.size()) return VK_NULL_HANDLE;
        const uint32_t waitCount = prior ? 1u : info.waitSemaphoreCount;
        const VkSemaphore* waits = prior ? &prior : info.pWaitSemaphores;
        // TheAutomatic v0.1.0m9 checks every menu signal against the effective Present waits.
        if (waitCount && !waits) return VK_NULL_HANDLE;
        if (waits) {
            for (uint32_t wi = 0; wi < waitCount; ++wi) {
                const VkSemaphore ws = waits[wi];
                for (const auto& s : submits)
                    if (s.done && s.done == ws) return VK_NULL_HANDLE;
            }
        }
        auto& submission = submits[index];
        const VkResult status = vk.vkGetFenceStatus(device, submission.fence);
        if (status == VK_NOT_READY) return VK_NULL_HANDLE;
        vk_check(status, "menu fence status");
        const bool wantMenu = g_menuOpen.load(std::memory_order_acquire);
        const bool wantHud = g_hudOn.load(std::memory_order_acquire);
        if (!wantMenu && !wantHud) return VK_NULL_HANDLE;
        ImGui::SetCurrentContext(context);
        ImGui_ImplVulkan_NewFrame();
        bool open = wantMenu;
        const int hdrMode = (encoding.mode == 2) ? 1 : (encoding.mode == 3 ? 2 : 0);
        VkBuildMenuFrame(window, extent.width, extent.height, open, wantHud, hdrMode);
        if (!open && !wantHud) return VK_NULL_HANDLE;

        vk_check(vk.vkResetCommandBuffer(submission.cmd, 0), "menu reset command buffer");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_check(vk.vkBeginCommandBuffer(submission.cmd, &begin), "menu begin");
        record(submission.cmd, index);
        vk_check(vk.vkEndCommandBuffer(submission.cmd), "menu end");
        const std::vector<VkPipelineStageFlags> stages(waitCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = waitCount;
        submit.pWaitSemaphores = waits;
        submit.pWaitDstStageMask = stages.data();
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &submission.cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &submission.done;
        vk_check(vk.vkResetFences(device, 1, &submission.fence), "menu reset fence");
        vk_check(vk.vkQueueSubmit(queue, 1, &submit, submission.fence), "menu submit");
        return submission.done;
    }
};

// Destroy only through the host's retirement callback, never from DLL teardown.
VkNativeMenu* g_vkNativeMenu = nullptr;

} // namespace

extern "C" void* TwoRadeonNrVulkanMenuPresent(const void* presentInfo, void* priorWait) {
    if (!g_menuOpen.load(std::memory_order_acquire) && !g_hudOn.load(std::memory_order_acquire)) return nullptr;
    const auto& frame = *static_cast<const TwoRadeonNrVkPresentInfo*>(presentInfo);
    if (!frame.device || !frame.instance || !frame.physical || !frame.deviceProc || !frame.queue ||
        !frame.present || frame.present->swapchainCount != 1 || !frame.present->pImageIndices ||
        !frame.extent.width || !frame.extent.height) return nullptr;
    const auto hasBOutput = [] {
        return g_vkMenuNrOn.load(std::memory_order_acquire) &&
               g_vkBVisible.load(std::memory_order_acquire) &&
               InterlockedCompareExchange(&g_overlayApplied, 0, 0);
    };
    if (hasBOutput()) return nullptr;

    std::unique_lock lock(g_vkMenuRenderMutex, std::try_to_lock);
    if (!lock || (!g_menuOpen.load(std::memory_order_acquire) && !g_hudOn.load(std::memory_order_acquire)) ||
        hasBOutput()) {
        return nullptr;
    }
    VkMenuContextScope scope;
    try {
        if (!g_vkNativeMenu) {
            g_vkNativeMenu = new VkNativeMenu;
            g_vkNativeMenu->init(frame);
            Log("VK menu: native swapchain %ux%u, %s", frame.extent.width, frame.extent.height,
                g_vkNativeMenu->encoding.name);
        }
        if (g_vkNativeMenu->swapchain != frame.swapchain || g_vkNativeMenu->device != frame.device ||
            g_vkNativeMenu->queue != frame.queue) return nullptr;
        if (!g_vkNativeMenu->failed)
            return g_vkNativeMenu->present(static_cast<HWND>(frame.window), *frame.present,
                                          static_cast<VkSemaphore>(priorWait));
    } catch (const std::exception& error) {
        if (g_vkNativeMenu) g_vkNativeMenu->failed = true;
        LogError("VK menu: %s", error.what());
        g_vkMenuWanted.store(false, std::memory_order_release);
        g_menuOpen.store(false, std::memory_order_release);
    }
    if (g_vkNativeMenu && g_vkNativeMenu->failed) {
        g_vkMenuWanted.store(false, std::memory_order_release);
        g_menuOpen.store(false, std::memory_order_release);
    }
    return nullptr;
}

extern "C" void TwoRadeonNrVulkanMenuRelease(void* nativeDevice, void* nativeSwapchain) {
    const auto device = static_cast<VkDevice>(nativeDevice);
    const auto swapchain = static_cast<VkSwapchainKHR>(nativeSwapchain);
    std::lock_guard lock(g_vkMenuRenderMutex);
    if (g_vkNativeMenu && g_vkNativeMenu->device == device &&
        (!swapchain || g_vkNativeMenu->swapchain == swapchain)) {
        delete g_vkNativeMenu;
        g_vkNativeMenu = nullptr;
    }
    if (!swapchain) {
        std::erase_if(g_vkMenuWaits, [&](const VkMenuPresentWait& wait) {
            if (wait.device != device) return false;
            wait.destroy(device, wait.semaphore, nullptr);
            return true;
        });
    }
}
