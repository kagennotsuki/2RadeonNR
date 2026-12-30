// Deterministic command-stream tests. The real Present probe separately verifies GPU pixels.
namespace HudProbe {
using namespace VkHud;
static unsigned blits;
static void VKAPI_CALL barrier(VkCommandBuffer,VkPipelineStageFlags,VkPipelineStageFlags,VkDependencyFlags,
    uint32_t,const VkMemoryBarrier*,uint32_t,const VkBufferMemoryBarrier*,uint32_t,const VkImageMemoryBarrier*) {}
static void VKAPI_CALL copy(VkCommandBuffer,VkImage,VkImageLayout,VkImage,VkImageLayout,uint32_t,const VkImageCopy*){++blits;}
static VkResult VKAPI_CALL begin(VkCommandBuffer,const VkCommandBufferBeginInfo*){return VK_SUCCESS;}
static void VKAPI_CALL render(VkCommandBuffer,const VkRenderingInfo*){}
static void VKAPI_CALL drawCall(VkCommandBuffer,uint32_t,uint32_t,uint32_t,uint32_t){}
static VkResult VKAPI_CALL queue(VkQueue,uint32_t,const VkSubmitInfo*,VkFence){return VK_SUCCESS;}
template<class P>P hook(const char* name,P p){return reinterpret_cast<P>(wrap(name,reinterpret_cast<PFN_vkVoidFunction>(p)));}
bool verify(){
    unsigned checks=0,errors=0;
    auto check=[&](bool ok,const char* what){++checks;if(!ok){++errors;std::printf("FAIL: %s\n",what);}};
    check(choose(0,true)==Source::off,"off even with tag");
    check(choose(1,true)==Source::native,"native-only present");
    check(choose(1,false)==Source::off,"native-only missing");
    check(choose(2,true)==Source::search,"heuristic ignores native tag");
    check(choose(2,false)==Source::search,"heuristic without native tag");
    auto cb=VkCommandBuffer(1);auto image=VkImage(2);auto snap=VkImage(3);
    auto view=VkImageView(4);auto pipe=VkPipeline(5);
    st.device=VkDevice(6);st.queue=VkQueue(7);st.swap=VkSwapchainKHR(8);
    st.backs[image].snap=snap;st.order={image};st.size={3840,2160};st.format=VK_FORMAT_R8G8B8A8_UNORM;
    st.views[view]=image;st.pipes[pipe]={true,false,false};st.barrier=barrier;st.copy=copy;
    uint32_t index=0;
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.swapchainCount=1;present.pImageIndices=&index;
    TwoRadeonNrVkPresentInfo frame{};frame.device=st.device;frame.queue=st.queue;frame.swapchain=st.swap;frame.present=&present;frame.format=st.format;frame.extent=st.size;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView=view;a.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;a.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};info.layerCount=1;info.colorAttachmentCount=1;info.pColorAttachments=&a;
    auto start=hook("vkBeginCommandBuffer",&begin);auto beginUi=hook("vkCmdBeginRenderingKHR",&render);
    auto drawUi=hook("vkCmdDraw",&drawCall);auto send=hook("vkQueueSubmit",&queue);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=1;si.pCommandBuffers=&cb;
    auto setup=[&](){start(cb,&bi);transfer(cb,image,true);st.lists[cb].pipe=pipe;};
    auto overlay=[&](){beginUi(cb,&info);drawUi(cb,6,1,0,0);endPass(cb);};
    auto finish=[&](){send(st.queue,1,&si,nullptr);return take(frame).image;};
    start(cb,&bi);beginUi(cb,&info);check(!blits && st.lists.empty(),"off");
    st.armed=true;setup();overlay();check(!take(frame).image,"not submitted");
    check(finish()==snap,"dynamic");check(!take(frame).image,"single use");
    setup();auto n=blits;overlay();overlay();check(finish()==snap && blits==n+1,"two overlays");
    setup();overlay();transfer(cb,image,true);check(!finish(),"scene overwritten");
    setup();a.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;overlay();check(!finish(),"same pass");
    a.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;setup();info.flags=VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
    n=blits;overlay();check(!finish() && n==blits,"secondary");info.flags=0;
    setup();overlay();submit(st.queue,cb,false);check(!take(frame).image,"failed submission");
    setup();overlay();submit(VkQueue(44),cb,true);check(!take(frame).image,"foreign queue");
    setup();overlay();start(cb,&bi);check(!finish(),"re-recorded");
    setup();overlay();st.lists[cb].invalid=true;check(!finish(),"unknown work");
    setup();overlay();disarm();st.armed=true;check(!finish(),"epoch");
    VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rp.renderPass=VkRenderPass(9);rp.framebuffer=VkFramebuffer(10);
    st.frames[rp.framebuffer]={view};st.passes[rp.renderPass]={a.imageLayout,true,false,false,0};
    setup();beginPass(cb,&rp,false);drawUi(cb,3,1,0,0);endPass(cb);check(finish()==snap,"traditional");
    setup();a.imageLayout=VK_IMAGE_LAYOUT_UNDEFINED;overlay();check(!finish(),"unknown layout");
    a.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    setup();overlay();frame.swapchain=VkSwapchainKHR(99);check(!finish(),"wrong swap");
    frame.swapchain=st.swap;check(!take(frame).image,"no stale frame");

    // Verify VK_COMPARE_OP_ALWAYS depth-test exclusion + generic Vulkan chain capture state machine.
    auto alwaysPipe=VkPipeline(11);
    auto createPipe=hook("vkCreateGraphicsPipelines",+[](VkDevice,VkPipelineCache,uint32_t n,const VkGraphicsPipelineCreateInfo*,const VkAllocationCallbacks*,VkPipeline* out){
        for(uint32_t i=0;i<n;++i) out[i]=VkPipeline(static_cast<uintptr_t>(11+i));
        return VK_SUCCESS;
    });
    VkPipelineColorBlendAttachmentState ba{};ba.blendEnable=VK_TRUE;
    VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount=1;bs.pAttachments=&ba;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable=VK_TRUE;ds.depthWriteEnable=VK_FALSE;ds.depthCompareOp=VK_COMPARE_OP_ALWAYS;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pColorBlendState=&bs;gp.pDepthStencilState=&ds;
    createPipe(st.device,nullptr,1,&gp,nullptr,&alwaysPipe);
    check(st.pipes.contains(alwaysPipe) && st.pipes[alwaysPipe].blend && !st.pipes[alwaysPipe].depth,"ALWAYS compareOp not 3D depth");

    // Single-pass mixed swapchain + offscreen chain candidate via vkCmdPipelineBarrier.
    auto offA=VkImage(21), offB=VkImage(22), chainSnap0=VkImage(31), chainSnap1=VkImage(32), chainSnap2=VkImage(33);
    st.images[offA]={3840,2160,uint32_t(VK_FORMAT_R8G8B8A8_UNORM),VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_STORAGE_BIT,1,1,1};
    st.images[offB]={3840,2160,uint32_t(VK_FORMAT_R8G8B8A8_UNORM),VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,1,1,1};
    st.chainPool={{chainSnap0},{chainSnap1},{chainSnap2}};
    auto barHook=hook("vkCmdPipelineBarrier",+[](VkCommandBuffer,VkPipelineStageFlags,VkPipelineStageFlags,VkDependencyFlags,
        uint32_t,const VkMemoryBarrier*,uint32_t,const VkBufferMemoryBarrier*,uint32_t,const VkImageMemoryBarrier*){});
    auto barOff=[&](VkImage off,VkImageLayout oldL,VkImageLayout newL){
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ib.image=off;ib.oldLayout=oldL;ib.newLayout=newL;
        barHook(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&ib);
    };
    auto singlePassMixed=[&](){
        a.loadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;a.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        start(cb,&bi);
        barOff(offA,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        barOff(offB,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        beginUi(cb,&info);
        // Barrier inside render pass must NOT trigger chain snapshot
        barOff(offA,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        st.lists[cb].pipe=alwaysPipe;
        drawUi(cb,6,1,0,0);
        endPass(cb);
        send(st.queue,1,&si,nullptr);
    };
    singlePassMixed();
    auto p1=take(frame);
    check(!p1.image && p1.candidates==2 && st.chainActive && st.chainTarget==offA,"chain discovers candidates");
    auto blitsBefore=blits;
    singlePassMixed();
    auto p2=take(frame);
    check(blits==blitsBefore+1 && p2.chain && p2.image==chainSnap0 && p2.chainKey==uint64_t(offA) && !p2.chainTrusted,"chain snapshots target once outside pass");
    // Reject offA in 3 bad checks -> rotates to offB
    chainChecked(uint64_t(offA), 500000, 500000, 1000000, 25.0f);
    chainChecked(uint64_t(offA), 500000, 500000, 1000000, 25.0f);
    auto r3=chainChecked(uint64_t(offA), 500000, 500000, 1000000, 25.0f);
    check(r3.refused,"bad candidate refused after 3 misfits");
    singlePassMixed();
    take(frame);
    check(st.chainTarget==offB,"rotates to next candidate");
    // Trust offB after 5 valid checks (0 < hud <= 25%)
    ChainCheckResult tr{};
    for(int i=0;i<5;++i) tr=chainChecked(uint64_t(offB), 50000, 40000, 1000000, 25.0f);
    check(tr.trusted,"good candidate trusted after 5 passes");
    singlePassMixed();
    auto p3=take(frame);
    check(p3.chain && p3.chainTrusted && p3.chainKey==uint64_t(offB) && p3.image!=VK_NULL_HANDLE,"returns trusted chain image");
    // Destroy image clears target/trust
    auto destroyImg=hook("vkDestroyImage",+[](VkDevice,VkImage,const VkAllocationCallbacks*){});
    destroyImg(st.device,offB,nullptr);
    check(!st.chainActive && st.chainTarget==VK_NULL_HANDLE,"destroyImage clears chain target");
    st.chainPool.clear();

    // Verify compatible single-pass RenderPass split (traditional + dynamic rendering).
    static unsigned s_rpCreated=0, s_rpEnded=0, s_rpBegun=0, s_dynEnded=0, s_dynBegun=0;
    static VkAttachmentLoadOp s_resumeColorLoad=VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    static VkAttachmentLoadOp s_resumeStencilLoad=VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    s_rpCreated=s_rpEnded=s_rpBegun=s_dynEnded=s_dynBegun=0;
    st.createRenderPass=+[](VkDevice,const VkRenderPassCreateInfo* ci,const VkAllocationCallbacks*,VkRenderPass* out){
        ++s_rpCreated;
        if(ci && ci->attachmentCount>=1) s_resumeColorLoad=ci->pAttachments[0].loadOp;
        if(ci && ci->attachmentCount>=2) s_resumeStencilLoad=ci->pAttachments[1].stencilLoadOp;
        *out=VkRenderPass(uintptr_t(77));
        return VK_SUCCESS;
    };
    st.destroyRenderPass=+[](VkDevice,VkRenderPass,const VkAllocationCallbacks*){};
    st.endRenderPass=+[](VkCommandBuffer){++s_rpEnded;};
    st.beginRenderPass=+[](VkCommandBuffer,const VkRenderPassBeginInfo* bi,VkSubpassContents){
        if(bi && bi->renderPass==VkRenderPass(uintptr_t(77))) ++s_rpBegun;
    };
    st.endRenderingKHR=+[](VkCommandBuffer){++s_dynEnded;};
    st.beginRenderingKHR=+[](VkCommandBuffer,const VkRenderingInfo* ri){
        if(ri && ri->colorAttachmentCount==1 && ri->pColorAttachments[0].loadOp==VK_ATTACHMENT_LOAD_OP_LOAD) ++s_dynBegun;
    };
    auto scenePipe=VkPipeline(uintptr_t(12));
    st.pipes[scenePipe]={false,false,false};
    VkAttachmentDescription atts[2]{};
    atts[0].format=VK_FORMAT_R8G8B8A8_UNORM;atts[0].samples=VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;atts[0].storeOp=VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].initialLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;atts[0].finalLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    atts[1].format=VK_FORMAT_D24_UNORM_S8_UINT;atts[1].samples=VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;atts[1].storeOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;atts[1].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;atts[1].finalLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cRef{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dRef{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subDesc{};subDesc.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    subDesc.colorAttachmentCount=1;subDesc.pColorAttachments=&cRef;subDesc.pDepthStencilAttachment=&dRef;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount=2;rpci.pAttachments=atts;rpci.subpassCount=1;rpci.pSubpasses=&subDesc;
    VkRenderPass splitRp=VkRenderPass(uintptr_t(55));
    rememberPass(VK_SUCCESS,&rpci,&splitRp);
    VkRenderPassBeginInfo splitBi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    splitBi.renderPass=splitRp;splitBi.framebuffer=VkFramebuffer(10);
    // DONT_CARE without scene draw must NOT split on first overlay draw
    start(cb,&bi);beginPass(cb,&splitBi,false,kPassRp1);st.lists[cb].pipe=alwaysPipe;drawUi(cb,6,1,0,0);endPass(cb);send(st.queue,1,&si,nullptr);
    auto sp0=take(frame);
    check(!sp0.image && s_rpEnded==0,"DONT_CARE guards split before scene draw");
    // Scene draw #1 (v=3 unblended) followed by overlay draw #2 (v=6 blended) -> splits cleanly!
    start(cb,&bi);beginPass(cb,&splitBi,false,kPassRp1);
    st.lists[cb].pipe=scenePipe;drawUi(cb,3,1,0,0);
    st.lists[cb].pipe=alwaysPipe;drawUi(cb,6,1,0,0);drawUi(cb,18,1,0,0);
    endPass(cb);send(st.queue,1,&si,nullptr);
    auto sp1=take(frame);
    check(sp1.image==snap && !sp1.chain && sp1.splits==1 && s_rpCreated==1 && s_rpEnded==1 && s_rpBegun==1 &&
          s_resumeColorLoad==VK_ATTACHMENT_LOAD_OP_LOAD && s_resumeStencilLoad==VK_ATTACHMENT_LOAD_OP_CLEAR,
          "traditional single-pass split captures before first overlay");
    // Scene draw AFTER split must be rejected by verdict
    start(cb,&bi);beginPass(cb,&splitBi,false,kPassRp1);
    st.lists[cb].pipe=scenePipe;drawUi(cb,3,1,0,0);
    st.lists[cb].pipe=alwaysPipe;drawUi(cb,6,1,0,0);
    st.lists[cb].pipe=scenePipe;drawUi(cb,3,1,0,0);
    endPass(cb);send(st.queue,1,&si,nullptr);
    auto sp2=take(frame);
    check(!sp2.image,"scene draw after split safely rejected");
    // Dynamic rendering single-pass split
    a.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;a.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    start(cb,&bi);beginUi(cb,&info);
    st.lists[cb].pipe=scenePipe;drawUi(cb,3,1,0,0);
    st.lists[cb].pipe=alwaysPipe;drawUi(cb,6,1,0,0);
    endPass(cb);send(st.queue,1,&si,nullptr);
    auto sp3=take(frame);
    check(sp3.image==snap && sp3.splits==1 && s_dynEnded==1 && s_dynBegun==1,"dynamic single-pass split captures");
    st.createRenderPass=nullptr;st.destroyRenderPass=nullptr;st.beginRenderPass=nullptr;st.endRenderPass=nullptr;
    st.beginRenderingKHR=nullptr;st.endRenderingKHR=nullptr;

    disarm();st.backs.clear();st.images.clear();st.device={};st.swap={};st.frames.clear();st.views.clear();st.pipes.clear();st.passes.clear();
    std::printf("VK HUD rules: %u checks, %u failed\n",checks,errors);
    return !errors;
}
} // namespace HudProbe
