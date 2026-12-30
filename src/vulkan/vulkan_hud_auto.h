#pragma once
// Vulkan port of DLSSNR-AMD nr_asi_hudcap.cpp (vk_pass/vk_copy_before + generic chain capture).
// Record only primary, one-shot work. Consume in queue submission order.
#include "vulkan_present_host.h"
#include "../nr_hud_capture.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <array>
#include <cstring>
#include <type_traits>

namespace VkHud {
using namespace nr::hudcap;
enum class Source { off, native, search };
inline Source choose(int mode,bool valid){
    if(mode==1)return valid?Source::native:Source::off;
    if(mode==2)return Source::search;
    return Source::off;
}
inline bool compatibleFormat(VkFormat a, VkFormat b) {
    if (a == b) return true;
    if (a == VK_FORMAT_R8G8B8A8_UNORM && b == VK_FORMAT_R8G8B8A8_SRGB) return true;
    if (a == VK_FORMAT_R8G8B8A8_SRGB  && b == VK_FORMAT_R8G8B8A8_UNORM) return true;
    if (a == VK_FORMAT_B8G8R8A8_UNORM && b == VK_FORMAT_B8G8R8A8_SRGB) return true;
    if (a == VK_FORMAT_B8G8R8A8_SRGB  && b == VK_FORMAT_B8G8R8A8_UNORM) return true;
    return false;
}
inline bool isWriteLayout(VkImageLayout l) {
    return l == VK_IMAGE_LAYOUT_GENERAL ||
           l == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
           l == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
}
inline bool isReadLayout(VkImageLayout l) {
    return l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
           l == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}
struct Pass {
    VkImageLayout before{};
    bool load{}, depth{}, unsupported{};
    unsigned color=VK_ATTACHMENT_UNUSED;
    VkAttachmentLoadOp loadOp{};
    VkAttachmentStoreOp storeOp{};
    VkImageLayout after{};
    uint32_t subCnt=1, colCnt=1;
    bool dynamic{};
    // Cached compatible LOAD_OP_LOAD split metadata for single-subpass swapchain passes.
    bool splittable{};
    unsigned depthIdx=VK_ATTACHMENT_UNUSED;
    VkAttachmentReference colorRef{};
    VkAttachmentReference depthRef{};
    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkSubpassDependency> dependencies;
    VkRenderPass resumePass{};
};
struct Pipe {
    bool blend{}, depth{}, unknown{};
    bool depthWrite{};
    uint32_t depthOp{};
    bool dynDepthOp{};
};
struct ImgMeta { uint32_t w{}, h{}, fmt{}, usage{}, samples{}, layers{}, mips{}; };
enum : uint8_t { kPassNone=0, kPassRp1=1, kPassRp2=2, kPassRp2KHR=3, kPassDyn=4, kPassDynKHR=5 };
struct List {
    uint64_t epoch{};
    VkImage target{};
    VkImage offTarget{};
    VkImageLayout offFinalLay{VK_IMAGE_LAYOUT_UNDEFINED};
    VkPipeline pipe{};
    float vp[4]{};
    int32_t sc[4]{};
    uint32_t dynDepthOpVal{};
    bool hasVp{}, hasSc{}, hasDynDepthOp{};
    bool inPass{}, sawSwapPass{};
    bool depth{}, single{}, invalid{};
    // Active swapchain pass split context (cleared on endPass).
    uint8_t passKind{kPassNone};
    bool canSplit{}, didSplit{}, sceneWritten{};
    VkImageLayout splitLayout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkRenderPass rpHandle{};
    VkFramebuffer rpFramebuffer{};
    VkRect2D rpArea{};
    std::vector<VkClearValue> rpClears;
    VkRenderingInfo dynInfo{};
    VkRenderingAttachmentInfo dynColor{};
    VkRenderingAttachmentInfo dynDepth{};
    VkRenderingAttachmentInfo dynStencil{};
    bool hasDynDepth{}, hasDynStencil{};
    std::vector<Rec> writes;
};
struct Back {
    VkImage snap{};
    VkDeviceMemory memory{};
    std::vector<Rec> done;
    bool bad{};
};
struct ChainCheck {
    uint64_t image{};
    uint64_t at{};
    uint32_t ok{}, bad{}, misfits{}, zeroRun{};
    bool trusted{}, fitted{}, zeroDiff{};
};
struct ChainRefused {
    uint64_t image{};
    uint64_t until{};
    uint32_t strikes{};
};
constexpr size_t kChainRing = 3;
struct State {
    std::mutex mutex;
    std::atomic<bool> armed{};
    VkDevice device{};
    VkSwapchainKHR swap{};
    VkQueue queue{};
    VkExtent2D size{};
    VkFormat format{VK_FORMAT_UNDEFINED};
    uint64_t epoch=1;
    PFN_vkGetDeviceProcAddr proc{};
    PFN_vkCmdPipelineBarrier barrier{};
    PFN_vkCmdCopyImage copy{};
    PFN_vkCreateRenderPass createRenderPass{};
    PFN_vkDestroyRenderPass destroyRenderPass{};
    PFN_vkCmdBeginRenderPass beginRenderPass{};
    PFN_vkCmdEndRenderPass endRenderPass{};
    PFN_vkCmdBeginRenderPass2 beginRenderPass2{};
    PFN_vkCmdEndRenderPass2 endRenderPass2{};
    PFN_vkCmdBeginRenderPass2KHR beginRenderPass2KHR{};
    PFN_vkCmdEndRenderPass2KHR endRenderPass2KHR{};
    PFN_vkCmdBeginRendering beginRendering{};
    PFN_vkCmdEndRendering endRendering{};
    PFN_vkCmdBeginRenderingKHR beginRenderingKHR{};
    PFN_vkCmdEndRenderingKHR endRenderingKHR{};
    std::vector<VkImage> order;
    std::unordered_map<VkImage,Back> backs;
    std::unordered_map<VkImage,ImgMeta> images;
    std::unordered_map<VkImageView,VkImage> views;
    std::unordered_map<VkFramebuffer,std::vector<VkImageView>> frames;
    std::unordered_map<VkRenderPass,Pass> passes;
    std::unordered_map<VkPipeline,Pipe> pipes;
    std::unordered_map<VkCommandBuffer,List> lists;
    unsigned copies{}, submissions{}, draws{}, starts{}, splits{}, chainCopies{};
    // Generic Vulkan offscreen chain capture state (lazy VRAM, ring of 3 snapshots).
    std::vector<Back> chainPool;
    size_t chainRing{};
    bool chainActive{};
    VkImage chainTarget{};
    VkImage chainDoneImg{};
    VkImage chainDoneSnap{};
    bool chainDoneOk{};
    uint64_t chainPresentTick{};
    std::vector<VkImage> chainSeenFrame;
    std::vector<VkImage> chainCandidates;
    std::array<ChainCheck, 8> chainChecks{};
    std::vector<ChainRefused> chainRefused;
};
inline State st;
inline thread_local bool internal=false;
struct Scope {
    bool prev=internal;
    Scope(){internal=true;}
    ~Scope(){internal=prev;}
};
template<class F> auto lookup(const char* n) {return reinterpret_cast<F>(st.proc(st.device,n));}
inline void freeImage(Back& b) {
    if(b.snap) lookup<PFN_vkDestroyImage>("vkDestroyImage")(st.device,b.snap,nullptr);
    if(b.memory) lookup<PFN_vkFreeMemory>("vkFreeMemory")(st.device,b.memory,nullptr);
    b={};
}
inline void clearChainRuntime() {
    st.chainActive=false;
    st.chainTarget={};
    st.chainDoneImg={};
    st.chainDoneSnap={};
    st.chainDoneOk=false;
    st.chainSeenFrame.clear();
    st.chainCandidates.clear();
    st.chainChecks={};
    st.chainRefused.clear();
    st.chainCopies=0;
}
inline void destroyResumePass(Pass& p) {
    if(p.resumePass && st.device && st.destroyRenderPass) {
        st.destroyRenderPass(st.device, p.resumePass, nullptr);
    }
    p.resumePass={};
}
inline void release(VkDevice dev,VkSwapchainKHR swap) {
    Scope scope;
    std::lock_guard guard(st.mutex);
    if(st.device==dev && (!swap || st.swap==swap)) {
        st.armed=false;
        for(auto& x:st.backs) freeImage(x.second);
        for(auto& c:st.chainPool) freeImage(c);
        for(auto& p:st.passes) destroyResumePass(p.second);
        st.chainPool.clear();
        st.chainRing=0;
        clearChainRuntime();
        st.backs.clear(); st.order.clear(); st.lists.clear(); st.swap={}; st.device={}; st.format=VK_FORMAT_UNDEFINED; ++st.epoch;
    }
    if(!swap && !st.device) {
        st.images.clear();st.views.clear();st.frames.clear();st.passes.clear();st.pipes.clear();
    }
}
inline bool allocate(const TwoRadeonNrVkPresentInfo& f,Back& b) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType=VK_IMAGE_TYPE_2D;ci.format=f.format;ci.extent={f.extent.width,f.extent.height,1};
    ci.mipLevels=ci.arrayLayers=1;ci.samples=VK_SAMPLE_COUNT_1_BIT;
    ci.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    auto create=lookup<PFN_vkCreateImage>("vkCreateImage");
    PFN_vkGetPhysicalDeviceMemoryProperties props=nullptr;
    if(!props && f.instance) {
        auto loader=GetModuleHandleW(L"vulkan-1.dll");
        auto get=loader?reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader,"vkGetInstanceProcAddr")):nullptr;
        if(get) props=reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get(f.instance,"vkGetPhysicalDeviceMemoryProperties"));
    }
    if(!props || !create || create(f.device,&ci,nullptr,&b.snap)!=VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    lookup<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(f.device,b.snap,&req);
    VkPhysicalDeviceMemoryProperties mp{};props(f.physical,&mp);
    for(uint32_t i=0;i<mp.memoryTypeCount;++i) {
        if(!(req.memoryTypeBits&(1u<<i)) || !(mp.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,req.size,i};
        if(lookup<PFN_vkAllocateMemory>("vkAllocateMemory")(f.device,&ai,nullptr,&b.memory)==VK_SUCCESS) {
            if(lookup<PFN_vkBindImageMemory>("vkBindImageMemory")(f.device,b.snap,b.memory,0)==VK_SUCCESS) return true;
            break;
        }
    }
    freeImage(b);return false;
}
inline bool ensureChainPool(const TwoRadeonNrVkPresentInfo& f) {
    Scope scope;
    std::lock_guard guard(st.mutex);
    if(!st.armed || !st.chainActive || !st.swap || st.swap!=f.swapchain || st.device!=f.device) return false;
    if(!st.chainPool.empty()) return true;
    if(!st.barrier || !st.copy) return false;
    st.chainPool.resize(kChainRing);
    for(auto& slot : st.chainPool) {
        if(!allocate(f, slot)) {
            for(auto& x : st.chainPool) freeImage(x);
            st.chainPool.clear();
            return false;
        }
    }
    st.chainRing=0;
    return true;
}
inline void disarm(){
    std::lock_guard guard(st.mutex);
    st.armed=false; ++st.epoch; st.lists.clear();
    st.starts=st.copies=st.draws=st.submissions=st.splits=0;
    clearChainRuntime();
    for(auto& x:st.backs){x.second.done.clear();x.second.bad=false;}
}
template<class Images>
inline bool arm(const TwoRadeonNrVkPresentInfo& f,const Images& images) {
    Scope scope;
    std::lock_guard guard(st.mutex);
    if(st.swap && (st.swap!=f.swapchain || st.device!=f.device || st.queue!=f.queue)) return false;
    if(!st.swap){
        st.order.assign(images.begin(),images.end());st.swap=f.swapchain;st.device=f.device;st.queue=f.queue;st.size=f.extent;st.format=f.format;st.proc=f.deviceProc;
        st.barrier=lookup<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
        st.copy=lookup<PFN_vkCmdCopyImage>("vkCmdCopyImage");
        st.createRenderPass=lookup<PFN_vkCreateRenderPass>("vkCreateRenderPass");
        st.destroyRenderPass=lookup<PFN_vkDestroyRenderPass>("vkDestroyRenderPass");
        st.beginRenderPass=lookup<PFN_vkCmdBeginRenderPass>("vkCmdBeginRenderPass");
        st.endRenderPass=lookup<PFN_vkCmdEndRenderPass>("vkCmdEndRenderPass");
        st.beginRenderPass2=lookup<PFN_vkCmdBeginRenderPass2>("vkCmdBeginRenderPass2");
        st.endRenderPass2=lookup<PFN_vkCmdEndRenderPass2>("vkCmdEndRenderPass2");
        st.beginRenderPass2KHR=lookup<PFN_vkCmdBeginRenderPass2KHR>("vkCmdBeginRenderPass2KHR");
        st.endRenderPass2KHR=lookup<PFN_vkCmdEndRenderPass2KHR>("vkCmdEndRenderPass2KHR");
        st.beginRendering=lookup<PFN_vkCmdBeginRendering>("vkCmdBeginRendering");
        st.endRendering=lookup<PFN_vkCmdEndRendering>("vkCmdEndRendering");
        st.beginRenderingKHR=lookup<PFN_vkCmdBeginRenderingKHR>("vkCmdBeginRenderingKHR");
        st.endRenderingKHR=lookup<PFN_vkCmdEndRenderingKHR>("vkCmdEndRenderingKHR");
        if(st.barrier && st.copy && images.size()<=8){
            for(auto image:images){
                if(!allocate(f,st.backs[image])){
                    for(auto& x:st.backs) freeImage(x.second);
                    st.backs.clear();break;
                }
            }
        }
    }
    st.armed=!st.backs.empty();return st.armed;
}
inline void write(List& l,VkImage img,uint8_t kind,VkImage dst={}) {
    auto& w=l.writes;
    if(w.size()>=kMaxRecs){l.invalid=true;return;}
    if(kind!=kCopy && kind!=kChain && !w.empty() && w.back().back==uint64_t(img) && w.back().kind==kind)return;
    w.push_back({kind,uint64_t(img),uint64_t(dst)});
}
inline void copyImageSnapshot(VkCommandBuffer cmd,VkImage src,VkImageLayout layout,VkImage dst) {
    VkImageMemoryBarrier b[2]{};
    for(auto& x:b){
        x.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        x.srcQueueFamilyIndex=x.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        x.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    }
    b[0].image=src;b[0].oldLayout=layout;b[0].newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[0].srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT;b[0].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    b[1].image=dst;b[1].oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b[1].newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    st.barrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,2,b);
    VkImageCopy region{};
    region.srcSubresource=region.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    region.extent={st.size.width,st.size.height,1};
    st.copy(cmd,src,b[0].newLayout,dst,b[1].newLayout,1,&region);
    std::swap(b[0].oldLayout,b[0].newLayout);
    b[0].srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT;b[0].dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    b[1].oldLayout=b[1].newLayout;b[1].newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[1].srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b[1].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    st.barrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,2,b);
}
inline void snapshot(VkCommandBuffer cmd,List& l,VkImage img,VkImageLayout layout) {
    auto dst=st.backs.at(img).snap;
    copyImageSnapshot(cmd,img,layout,dst);
    ++st.copies;write(l,img,kCopy,dst);
}
inline bool isChainCandidate(VkImage img) {
    if(!img || st.backs.contains(img) || !st.size.width || !st.size.height) return false;
    auto it=st.images.find(img);
    if(it==st.images.end()) return false;
    const auto& m=it->second;
    if(m.w!=st.size.width || m.h!=st.size.height) return false;
    if(m.samples!=VK_SAMPLE_COUNT_1_BIT || m.layers!=1) return false;
    if((m.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)==0) return false;
    return compatibleFormat(VkFormat(m.fmt), st.format);
}
inline void recordChainCandidate(VkImage img) {
    if(st.chainSeenFrame.size()>=16) return;
    for(auto x:st.chainSeenFrame) if(x==img) return;
    st.chainSeenFrame.push_back(img);
}
inline void maybeSnapshotChain(VkCommandBuffer cmd,List& l,VkImage img,VkImageLayout layout) {
    if(!isChainCandidate(img)) return;
    recordChainCandidate(img);
    if(!st.chainActive || img!=st.chainTarget || st.chainPool.empty() || !st.barrier || !st.copy) return;
    if(!l.single || l.invalid || l.epoch!=st.epoch || l.inPass || l.sawSwapPass) return;
    VkImage snap=st.chainPool[st.chainRing % st.chainPool.size()].snap;
    if(!snap) return;
    Scope scope;
    copyImageSnapshot(cmd,img,layout,snap);
    ++st.chainCopies;
    write(l,img,kChain,snap);
}
inline bool isChainRefused(uint64_t image, uint64_t now) {
    for(const auto& r:st.chainRefused) if(r.image==image && r.until>now) return true;
    return false;
}
inline bool isChainTrusted(uint64_t image) {
    for(const auto& c:st.chainChecks) if(c.image==image && c.trusted) return true;
    return false;
}
inline void forgetChainImage(VkImage img) {
    const uint64_t key=uint64_t(img);
    auto eraseImg=[img](std::vector<VkImage>& v){
        v.erase(std::remove(v.begin(),v.end(),img),v.end());
    };
    eraseImg(st.chainSeenFrame);
    eraseImg(st.chainCandidates);
    if(st.chainTarget==img){st.chainTarget={};st.chainActive=false;}
    if(st.chainDoneImg==img){st.chainDoneImg={};st.chainDoneSnap={};st.chainDoneOk=false;}
    for(auto& c:st.chainChecks) if(c.image==key) c={};
    st.chainRefused.erase(std::remove_if(st.chainRefused.begin(),st.chainRefused.end(),
        [key](const auto& r){return r.image==key;}),st.chainRefused.end());
}
struct ChainCheckResult {
    bool trusted{}, refused{}, zeroDiff{}, fits{};
    uint32_t ok{}, misfits{}, bad{};
};
inline ChainCheckResult chainChecked(uint64_t image, uint32_t hud, uint32_t coarse, uint32_t total, float limitPct=25.0f) {
    ChainCheckResult res{};
    if(!image || !total) return res;
    std::lock_guard guard(st.mutex);
    const uint64_t now=st.chainPresentTick;
    if(isChainRefused(image, now)){res.refused=true;return res;}
    const double clampedPct=std::clamp(double(limitPct),1.0,90.0);
    const uint64_t limitPx=static_cast<uint64_t>(double(total)*clampedPct/100.0);
    const bool fits=(uint64_t(hud)<=limitPx) ||
                    (uint64_t(coarse)<=limitPx && uint64_t(hud)*100ull<uint64_t(total)*95ull);
    const bool isZero=(hud==0 && coarse==0);
    res.fits=fits;
    ChainCheck* c=nullptr;
    for(auto& x:st.chainChecks) if(x.image==image) c=&x;
    if(!c){
        c=&st.chainChecks[0];
        for(auto& x:st.chainChecks) if(!x.image || x.at<c->at) c=&x;
        *c={};
        c->image=image;
        for(const auto& r:st.chainRefused) if(r.image==image && r.strikes==0) c->fitted=true;
    }
    c->at=now;
    auto refuse=[&](uint64_t duration, uint32_t strikes){
        st.chainRefused.erase(std::remove_if(st.chainRefused.begin(),st.chainRefused.end(),
            [image](const auto& r){return r.image==image;}),st.chainRefused.end());
        st.chainRefused.push_back({image, now+duration, strikes});
        if(st.chainRefused.size()>16) st.chainRefused.erase(st.chainRefused.begin());
        if(uint64_t(st.chainTarget)==image) st.chainTarget={};
        res.refused=true;
    };
    if(c->trusted){
        if(fits){c->bad=0;}
        else if(++c->bad>=3){
            c->trusted=false;c->ok=0;c->bad=0;
            refuse(60, 0);
        }
        res.trusted=c->trusted;res.ok=c->ok;res.bad=c->bad;
        return res;
    }
    if(isZero){
        c->ok=0;
        if(++c->zeroRun>=15){
            c->zeroDiff=true;
            res.zeroDiff=true;
            refuse(600, 1);
            *c={};
        }
        return res;
    }
    c->zeroRun=0;c->zeroDiff=false;
    if(fits){
        c->fitted=true;c->misfits=0;
        if(++c->ok>=5) c->trusted=true;
        res.trusted=c->trusted;res.ok=c->ok;
        return res;
    }
    c->ok=0;
    if(++c->misfits>=3){
        if(c->fitted){
            refuse(60, 0);
            c->misfits=0;
        }else{
            uint32_t strikes=1;
            for(const auto& r:st.chainRefused) if(r.image==image) strikes=(std::min)(r.strikes+1u,6u);
            refuse(600ull<<(strikes-1u), strikes);
            *c={};
        }
    }
    res.misfits=c->misfits;
    return res;
}
inline VkRenderPass ensureResumePass(Pass& p) {
    if(p.resumePass) return p.resumePass;
    if(!p.splittable || !st.device || !st.createRenderPass || p.attachments.empty() || p.color>=p.attachments.size())
        return VK_NULL_HANDLE;
    std::vector<VkAttachmentDescription> atts=p.attachments;
    auto& col=atts[p.color];
    col.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
    col.initialLayout=col.finalLayout;
    if(p.depth && p.depthIdx<atts.size()){
        auto& dep=atts[p.depthIdx];
        if(dep.storeOp==VK_ATTACHMENT_STORE_OP_STORE) dep.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        else if(dep.loadOp!=VK_ATTACHMENT_LOAD_OP_CLEAR) dep.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        if(dep.stencilStoreOp==VK_ATTACHMENT_STORE_OP_STORE) dep.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        else if(dep.stencilLoadOp!=VK_ATTACHMENT_LOAD_OP_CLEAR) dep.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        dep.initialLayout=dep.finalLayout;
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount=1;
    sub.pColorAttachments=&p.colorRef;
    if(p.depth) sub.pDepthStencilAttachment=&p.depthRef;
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount=uint32_t(atts.size());
    ci.pAttachments=atts.data();
    ci.subpassCount=1;
    ci.pSubpasses=&sub;
    ci.dependencyCount=uint32_t(p.dependencies.size());
    ci.pDependencies=p.dependencies.empty()?nullptr:p.dependencies.data();
    VkRenderPass out=VK_NULL_HANDLE;
    Scope scope;
    if(st.createRenderPass(st.device,&ci,nullptr,&out)==VK_SUCCESS && out){
        p.resumePass=out;
        return out;
    }
    return VK_NULL_HANDLE;
}
inline bool splitAndSnapshot(VkCommandBuffer cmd, List& l) {
    if(!l.canSplit || l.didSplit || !l.sceneWritten || !l.target || !l.single || l.invalid || l.epoch!=st.epoch) return false;
    if(l.splitLayout==VK_IMAGE_LAYOUT_UNDEFINED || l.splitLayout==VK_IMAGE_LAYOUT_PREINITIALIZED) return false;
    if(!st.barrier || !st.copy || !st.backs.contains(l.target)) return false;
    // Only split right after a kScene write on this backbuffer (no prior kCopy or kOverlay since last kScene).
    bool afterScene=false;
    for(auto i=l.writes.rbegin();i!=l.writes.rend();++i){
        if(i->back!=uint64_t(l.target)) continue;
        afterScene=(i->kind==kScene);
        break;
    }
    if(!afterScene) return false;

    if(l.passKind==kPassRp1 || l.passKind==kPassRp2 || l.passKind==kPassRp2KHR){
        if(l.passKind==kPassRp1 && (!st.endRenderPass || !st.beginRenderPass)) return false;
        if(l.passKind==kPassRp2 && (!st.endRenderPass2 || !st.beginRenderPass2)) return false;
        if(l.passKind==kPassRp2KHR && (!st.endRenderPass2KHR || !st.beginRenderPass2KHR)) return false;
        auto pit=st.passes.find(l.rpHandle);
        if(pit==st.passes.end()) return false;
        VkRenderPass resumeRp=ensureResumePass(pit->second);
        if(!resumeRp) return false;
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass=resumeRp;
        bi.framebuffer=l.rpFramebuffer;
        bi.renderArea=l.rpArea;
        bi.clearValueCount=uint32_t(l.rpClears.size());
        bi.pClearValues=l.rpClears.empty()?nullptr:l.rpClears.data();
        Scope scope;
        if(l.passKind==kPassRp1){
            st.endRenderPass(cmd);
            snapshot(cmd,l,l.target,l.splitLayout);
            st.beginRenderPass(cmd,&bi,VK_SUBPASS_CONTENTS_INLINE);
        }else{
            VkSubpassEndInfo ei{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
            VkSubpassBeginInfo sbi{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO,nullptr,VK_SUBPASS_CONTENTS_INLINE};
            if(l.passKind==kPassRp2){
                st.endRenderPass2(cmd,&ei);
                snapshot(cmd,l,l.target,l.splitLayout);
                st.beginRenderPass2(cmd,&bi,&sbi);
            }else{
                st.endRenderPass2KHR(cmd,&ei);
                snapshot(cmd,l,l.target,l.splitLayout);
                st.beginRenderPass2KHR(cmd,&bi,&sbi);
            }
        }
        l.didSplit=true;
        ++st.splits;
        return true;
    }
    if(l.passKind==kPassDyn || l.passKind==kPassDynKHR){
        if(l.passKind==kPassDyn && (!st.endRendering || !st.beginRendering)) return false;
        if(l.passKind==kPassDynKHR && (!st.endRenderingKHR || !st.beginRenderingKHR)) return false;
        VkRenderingAttachmentInfo col=l.dynColor;
        col.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        VkRenderingAttachmentInfo dep=l.dynDepth;
        if(l.hasDynDepth && dep.storeOp==VK_ATTACHMENT_STORE_OP_STORE) dep.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        VkRenderingAttachmentInfo sten=l.dynStencil;
        if(l.hasDynStencil && sten.storeOp==VK_ATTACHMENT_STORE_OP_STORE) sten.loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
        VkRenderingInfo ri=l.dynInfo;
        ri.pNext=nullptr;
        ri.pColorAttachments=&col;
        ri.pDepthAttachment=l.hasDynDepth?&dep:nullptr;
        ri.pStencilAttachment=l.hasDynStencil?&sten:nullptr;
        Scope scope;
        if(l.passKind==kPassDyn){
            st.endRendering(cmd);
            snapshot(cmd,l,l.target,l.splitLayout);
            st.beginRendering(cmd,&ri);
        }else{
            st.endRenderingKHR(cmd);
            snapshot(cmd,l,l.target,l.splitLayout);
            st.beginRenderingKHR(cmd,&ri);
        }
        l.didSplit=true;
        ++st.splits;
        return true;
    }
    return false;
}
inline void pass(VkCommandBuffer cmd,VkImageView view,const Pass& p,uint8_t passKind=kPassNone) {
    auto it=st.lists.find(cmd);
    if(it==st.lists.end())return;
    auto& l=it->second;
    l.target={};l.offTarget={};l.offFinalLay=VK_IMAGE_LAYOUT_UNDEFINED;
    l.passKind=kPassNone;l.canSplit=false;l.didSplit=false;l.sceneWritten=false;
    l.splitLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    auto v=st.views.find(view);
    if(v==st.views.end()) return;
    if(!st.backs.contains(v->second)) {
        if(!l.sawSwapPass && isChainCandidate(v->second)) {
            l.offTarget=v->second;
            l.offFinalLay=p.after;
            recordChainCandidate(v->second);
        }
        return;
    }
    ++st.starts;
    l.sawSwapPass=true;
    const auto img=v->second;l.target=img;l.depth=p.depth;
    if(l.invalid || !l.single || p.unsupported){write(l,img,kUnknown);return;}
    if(!p.load){
        l.passKind=passKind;
        l.canSplit=p.splittable && (p.after!=VK_IMAGE_LAYOUT_UNDEFINED && p.after!=VK_IMAGE_LAYOUT_PREINITIALIZED);
        l.splitLayout=p.after;
        // CLEAR initializes every pixel; DONT_CARE must wait for at least one real kScene draw before splitting.
        l.sceneWritten=(p.loadOp==VK_ATTACHMENT_LOAD_OP_CLEAR);
        write(l,img,kScene);
        return;
    }
    if(p.before==VK_IMAGE_LAYOUT_UNDEFINED || p.before==VK_IMAGE_LAYOUT_PREINITIALIZED){write(l,img,kUnknown);return;}
    // Keep the earliest snapshot across consecutive overlay passes.
    for(auto i=l.writes.rbegin();i!=l.writes.rend();++i)if(i->back==uint64_t(img)){
        if(i->kind!=kScene)return;
        break;
    }
    Scope scope;snapshot(cmd,l,img,p.before);
}
inline void submit(VkQueue q,VkCommandBuffer cmd,bool ok){
    auto it=st.lists.find(cmd);
    if(it==st.lists.end())return;
    auto& l=it->second;
    if(l.invalid)for(auto& x:st.backs)x.second.bad=true;
    ++st.submissions;
    const bool listOk=ok && q==st.queue && !l.invalid && l.single && l.epoch==st.epoch;
    for(const auto& x:l.writes){
        if(x.kind==kChain){
            if(listOk){
                st.chainDoneImg=VkImage(x.back);
                st.chainDoneSnap=VkImage(x.dst);
                st.chainDoneOk=true;
            }else{
                st.chainDoneOk=false;
            }
            continue;
        }
        auto b=st.backs.find(VkImage(x.back));
        if(b==st.backs.end())continue;
        auto& back=b->second;
        if(!listOk || back.done.size()>=kMaxRecs)
            back.bad=true;
        else back.done.push_back(x);
    }
    st.lists.erase(it);
}
struct Pick {
    VkImage image{};
    std::string why;
    unsigned passes{},copies{},draws{},submits{},splits{},chainCopies{},candidates{};
    bool chain{}, chainTrusted{};
    uint64_t chainKey{};
};
inline Pick take(const TwoRadeonNrVkPresentInfo& f){
    std::lock_guard guard(st.mutex);
    Pick p{};
    if(!st.armed)return p;
    p.passes=st.starts;p.copies=st.copies;p.draws=st.draws;p.submits=st.submissions;p.splits=st.splits;p.chainCopies=st.chainCopies;
    st.starts=st.copies=st.draws=st.submissions=st.splits=st.chainCopies=0;
    const VkImage doneChainImg=st.chainDoneImg;
    const VkImage doneChainSnap=st.chainDoneSnap;
    const bool doneChainOk=st.chainDoneOk;
    st.chainDoneImg={};st.chainDoneSnap={};st.chainDoneOk=false;
    if(!st.chainSeenFrame.empty()) st.chainCandidates=st.chainSeenFrame;
    st.chainSeenFrame.clear();
    p.candidates=unsigned(st.chainCandidates.size());

    bool validPresent=false;
    bool directCaptured=false;
    bool chainEligible=false;
    if(f.swapchain==st.swap && f.device==st.device && f.queue==st.queue && f.present &&
        f.present->swapchainCount==1 && f.present->pImageIndices) {
        if(*f.present->pImageIndices<st.order.size()){
            validPresent=true;
            auto img=st.order[*f.present->pImageIndices];auto it=st.backs.find(img);
            if(it!=st.backs.end()){
                auto& b=it->second;
                const auto v=verdict(b.done,uint64_t(img),b.bad,uint64_t(b.snap),p.why);
                if(v==Verdict::kCaptured){
                    p.image=b.snap;
                    directCaptured=true;
                }else if(v==Verdict::kClean || (v==Verdict::kMissed && !b.bad && p.passes>=1 && p.copies==0)){
                    // Eligible for generic offscreen chain capture when scene+UI share one pass or UI is offscreen.
                    chainEligible=true;
                }
                b.done.clear();b.bad=false;
            }
        }
    }
    if(!validPresent){
        for(auto& x:st.backs){x.second.done.clear();x.second.bad=false;}
        st.lists.clear();++st.epoch;
        st.chainActive=false;st.chainTarget={};
        return p;
    }
    if(directCaptured){
        st.chainActive=false;
        return p;
    }
    if(chainEligible){
        const uint64_t now=++st.chainPresentTick;
        if(doneChainOk && doneChainImg && doneChainSnap && !isChainRefused(uint64_t(doneChainImg), now)){
            if(!st.chainPool.empty()) st.chainRing=(st.chainRing+1)%st.chainPool.size();
            p.image=doneChainSnap;
            p.chain=true;
            p.chainKey=uint64_t(doneChainImg);
            p.chainTrusted=isChainTrusted(p.chainKey);
            if(p.chainTrusted) p.why.clear();
            else p.why="chain: verifying candidate";
        }
        VkImage nextTarget={};
        for(auto c:st.chainCandidates){
            if(!isChainRefused(uint64_t(c), now) && isChainTrusted(uint64_t(c))){ nextTarget=c; break; }
        }
        if(!nextTarget && st.chainTarget && !isChainRefused(uint64_t(st.chainTarget), now)){
            for(auto c:st.chainCandidates) if(c==st.chainTarget){ nextTarget=c; break; }
        }
        if(!nextTarget){
            for(auto c:st.chainCandidates){
                if(!isChainRefused(uint64_t(c), now)){ nextTarget=c; break; }
            }
        }
        st.chainTarget=nextTarget;
        st.chainActive=(nextTarget!=VK_NULL_HANDLE);
        if(!p.image && st.chainActive && p.why.empty()) p.why="chain: waiting candidate snapshot";
    }else{
        st.chainActive=false;
    }
    return p;
}
// A slot keeps the exact next function supplied by each loader/device dispatch table.
// Once published it is never repointed, even if a different device requests this name.
template<class P,class Observer,bool Before,bool Always> struct Route;
template<class R,class... A,class Observer,bool Before,bool Always>
struct Route<R(VKAPI_PTR*)(A...),Observer,Before,Always> {
    using Proc=R(VKAPI_PTR*)(A...);
    inline static std::atomic<Proc> originals[8]{};
    template<size_t N> static R VKAPI_CALL invoke(A... args){
        auto next=originals[N].load();
        if(internal || (!Always && !st.armed.load(std::memory_order_relaxed)))return next(args...);
        auto record=[&](VkResult result){
            std::lock_guard guard(st.mutex);
            Observer{}(result,args...);
        };
        if constexpr(Before)record(VK_SUCCESS);
        if constexpr(std::is_void_v<R>){
            next(args...);
            if constexpr(!Before)record(VK_SUCCESS);
        }else{
            auto result=next(args...);
            if constexpr(!Before)record(result);
            return result;
        }
    }
    template<size_t N=0> static PFN_vkVoidFunction bind(Proc original){
        if constexpr(N==8)return reinterpret_cast<PFN_vkVoidFunction>(original);
        else{
            Proc p=nullptr;
            if(originals[N].compare_exchange_strong(p,original) || p==original)
                return reinterpret_cast<PFN_vkVoidFunction>(&invoke<N>);
            return bind<N+1>(original);
        }
    }
};
template<class T> inline void rememberPass(VkResult result,const T* ci,VkRenderPass* out){
    if(result!=VK_SUCCESS || !ci || !ci->subpassCount)return;
    Pass p{};
    const auto& sub=ci->pSubpasses[0];
    p.subCnt=ci->subpassCount;
    p.colCnt=sub.colorAttachmentCount;
    p.unsupported=ci->subpassCount!=1 || sub.colorAttachmentCount!=1 || sub.pResolveAttachments;
    p.depth=sub.pDepthStencilAttachment && sub.pDepthStencilAttachment->attachment!=VK_ATTACHMENT_UNUSED;
    if(p.depth) p.depthIdx=sub.pDepthStencilAttachment->attachment;
    if(sub.colorAttachmentCount)p.color=sub.pColorAttachments[0].attachment;
    if(p.color<ci->attachmentCount){
        const auto& a=ci->pAttachments[p.color];
        p.before=a.initialLayout;p.after=a.finalLayout;
        p.loadOp=a.loadOp;p.storeOp=a.storeOp;
        p.load=a.loadOp==VK_ATTACHMENT_LOAD_OP_LOAD;
        p.unsupported|=a.samples!=VK_SAMPLE_COUNT_1_BIT || a.storeOp!=VK_ATTACHMENT_STORE_OP_STORE;
    }
    bool noExotic = (ci->pNext == nullptr) && !p.unsupported && !sub.inputAttachmentCount && !sub.preserveAttachmentCount;
    if constexpr (std::is_same_v<T, VkRenderPassCreateInfo2>) {
        if (sub.viewMask != 0 || ci->correlatedViewMaskCount != 0) noExotic = false;
    }
    if(noExotic && p.color<ci->attachmentCount &&
       p.after!=VK_IMAGE_LAYOUT_UNDEFINED && p.after!=VK_IMAGE_LAYOUT_PREINITIALIZED) {
        bool depthOk = true;
        if(p.depth) {
            if(p.depthIdx>=ci->attachmentCount) depthOk=false;
            else {
                const auto& da=ci->pAttachments[p.depthIdx];
                if(da.samples!=VK_SAMPLE_COUNT_1_BIT ||
                   da.finalLayout==VK_IMAGE_LAYOUT_UNDEFINED || da.finalLayout==VK_IMAGE_LAYOUT_PREINITIALIZED)
                    depthOk=false;
            }
        }
        if(depthOk) {
            p.splittable=true;
            p.colorRef={sub.pColorAttachments[0].attachment, sub.pColorAttachments[0].layout};
            if(p.depth) p.depthRef={sub.pDepthStencilAttachment->attachment, sub.pDepthStencilAttachment->layout};
            p.attachments.reserve(ci->attachmentCount);
            for(uint32_t i=0;i<ci->attachmentCount;++i){
                const auto& a=ci->pAttachments[i];
                VkAttachmentDescription d{};
                d.flags=a.flags;d.format=a.format;d.samples=a.samples;
                d.loadOp=a.loadOp;d.storeOp=a.storeOp;
                d.stencilLoadOp=a.stencilLoadOp;d.stencilStoreOp=a.stencilStoreOp;
                d.initialLayout=a.initialLayout;d.finalLayout=a.finalLayout;
                p.attachments.push_back(d);
            }
            p.dependencies.reserve(ci->dependencyCount);
            for(uint32_t i=0;i<ci->dependencyCount;++i){
                const auto& dep=ci->pDependencies[i];
                VkSubpassDependency d{};
                d.srcSubpass=dep.srcSubpass;d.dstSubpass=dep.dstSubpass;
                d.srcStageMask=dep.srcStageMask;d.dstStageMask=dep.dstStageMask;
                d.srcAccessMask=dep.srcAccessMask;d.dstAccessMask=dep.dstAccessMask;
                d.dependencyFlags=dep.dependencyFlags;
                p.dependencies.push_back(d);
            }
        }
    }
    st.passes[*out]=std::move(p);
}
inline void beginPass(VkCommandBuffer c,const VkRenderPassBeginInfo* info,bool secondary,uint8_t kind=kPassRp1){
    auto lit=st.lists.find(c);
    if(lit!=st.lists.end()) lit->second.inPass=true;
    if(!info)return;
    auto p=st.passes.find(info->renderPass);auto fb=st.frames.find(info->framebuffer);
    if(p==st.passes.end() || fb==st.frames.end()){
        if(lit!=st.lists.end()) lit->second.invalid=true;
        return;
    }
    Pass desc=p->second;
    desc.unsupported|=secondary;
    if(secondary || info->pNext!=nullptr) desc.splittable=false;
    if(lit!=st.lists.end()){
        lit->second.rpHandle=info->renderPass;
        lit->second.rpFramebuffer=info->framebuffer;
        lit->second.rpArea=info->renderArea;
        if(info->clearValueCount && info->pClearValues)
            lit->second.rpClears.assign(info->pClearValues, info->pClearValues+info->clearValueCount);
        else lit->second.rpClears.clear();
    }
    if(desc.color<fb->second.size())pass(c,fb->second[desc.color],desc,kind);
}
inline void dynamicPass(VkCommandBuffer c,const VkRenderingInfo* info,uint8_t kind=kPassDyn){
    auto lit=st.lists.find(c);
    if(lit!=st.lists.end()) lit->second.inPass=true;
    if(!info || !info->colorAttachmentCount)return;
    const auto& a=info->pColorAttachments[0];
    Pass desc{};
    desc.before=a.imageLayout;desc.after=a.imageLayout;
    desc.loadOp=a.loadOp;desc.storeOp=a.storeOp;
    desc.load=a.loadOp==VK_ATTACHMENT_LOAD_OP_LOAD;
    desc.depth=info->pDepthAttachment!=nullptr;
    desc.unsupported=info->flags!=0 || info->viewMask!=0 || info->layerCount!=1 || info->colorAttachmentCount!=1 ||
        a.resolveMode!=VK_RESOLVE_MODE_NONE || a.storeOp!=VK_ATTACHMENT_STORE_OP_STORE;
    desc.subCnt=1;desc.colCnt=info->colorAttachmentCount;desc.dynamic=true;
    desc.splittable=!desc.unsupported && info->pNext==nullptr &&
        a.imageLayout!=VK_IMAGE_LAYOUT_UNDEFINED && a.imageLayout!=VK_IMAGE_LAYOUT_PREINITIALIZED;
    if(lit!=st.lists.end() && desc.splittable){
        lit->second.dynInfo=*info;
        lit->second.dynColor=a;
        lit->second.hasDynDepth=info->pDepthAttachment!=nullptr;
        if(lit->second.hasDynDepth) lit->second.dynDepth=*info->pDepthAttachment;
        lit->second.hasDynStencil=info->pStencilAttachment!=nullptr;
        if(lit->second.hasDynStencil) lit->second.dynStencil=*info->pStencilAttachment;
    }
    pass(c,a.imageView,desc,kind);
}
inline void endPass(VkCommandBuffer c){
    auto it=st.lists.find(c);
    if(it==st.lists.end())return;
    auto& l=it->second;
    const VkImage off=l.offTarget;
    const VkImageLayout offLay=l.offFinalLay;
    l.inPass=false;
    l.target={};
    l.offTarget={};
    l.offFinalLay=VK_IMAGE_LAYOUT_UNDEFINED;
    l.passKind=kPassNone;l.canSplit=false;l.didSplit=false;l.sceneWritten=false;
    if(off && isReadLayout(offLay)) maybeSnapshotChain(c,l,off,offLay);
}
inline void draw(VkCommandBuffer c,uint32_t count,uint32_t instances,bool indirect=false){
    auto it=st.lists.find(c);
    if(it==st.lists.end() || !it->second.target)return;
    auto& l=it->second;
    ++st.draws;
    auto p=st.pipes.find(l.pipe);
    if(!count || !instances)return;
    if(indirect || p==st.pipes.end() || p->second.unknown){write(l,l.target,kUnknown);return;}
    Draw d{};
    const bool realDepth=p->second.depth && (!p->second.dynDepthOp || !l.hasDynDepthOp || l.dynDepthOpVal!=VK_COMPARE_OP_ALWAYS);
    d.depth=realDepth;d.dsv=l.depth;d.blend=p->second.blend;
    if(l.hasVp){
        d.vp[0]=l.vp[2]<0.0f ? l.vp[0]+l.vp[2] : l.vp[0];
        d.vp[1]=l.vp[3]<0.0f ? l.vp[1]+l.vp[3] : l.vp[1];
        d.vp[2]=std::abs(l.vp[2]);
        d.vp[3]=std::abs(l.vp[3]);
    }else{
        d.vp[2]=float(st.size.width);d.vp[3]=float(st.size.height);
    }
    if(l.hasSc){
        d.scissor_on=true;
        d.sc[0]=l.sc[0];d.sc[1]=l.sc[1];d.sc[2]=l.sc[2];d.sc[3]=l.sc[3];
    }
    d.vertices=count;d.instances=instances;
    // Conservative full viewport. Do not accept unblended large geometry as UI.
    auto kind=draw_kind(d,st.size.width,st.size.height);
    if(kind==kOverlay && !d.blend)kind=kUnknown;
    if(kind==kScene) l.sceneWritten=true;
    else if(kind==kOverlay) splitAndSnapshot(c,l);
    write(l,l.target,kind);
}
inline void transfer(VkCommandBuffer c,VkImage dst,bool full){
    if(!st.backs.contains(dst))return;
    if(auto it=st.lists.find(c);it!=st.lists.end())write(it->second,dst,full?kScene:kUnknown);
}
inline PFN_vkVoidFunction wrap(const char* name,PFN_vkVoidFunction next){
    if(!next || !name)return next;
#define OBSERVE(fn,before,always,...) if(!strcmp(name,#fn)){auto obs=__VA_ARGS__; \
    using P=PFN_##fn;return Route<P,decltype(obs),before,always>::bind(reinterpret_cast<P>(next));}
    OBSERVE(vkCreateImage,false,true,[](VkResult r,auto,auto ci,auto,auto out){
        if(r==VK_SUCCESS && ci && out && ci->imageType==VK_IMAGE_TYPE_2D)
            st.images[*out]={ci->extent.width,ci->extent.height,uint32_t(ci->format),
                uint32_t(ci->usage),uint32_t(ci->samples),ci->arrayLayers,ci->mipLevels};
    })
    OBSERVE(vkDestroyImage,true,true,[](VkResult,auto,auto img,auto){
        st.images.erase(img);
        forgetChainImage(img);
    })
    OBSERVE(vkCreateImageView,false,true,[](VkResult r,auto,auto ci,auto,auto out){
        if(r==VK_SUCCESS && ci->subresourceRange.aspectMask==VK_IMAGE_ASPECT_COLOR_BIT)st.views[*out]=ci->image;
    })
    OBSERVE(vkDestroyImageView,true,true,[](VkResult,auto,auto v,auto){st.views.erase(v);})
    OBSERVE(vkCreateFramebuffer,false,true,[](VkResult r,auto,auto ci,auto,auto out){
        if(r==VK_SUCCESS && ci->pAttachments && !(ci->flags&VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
            st.frames[*out]=std::vector<VkImageView>(ci->pAttachments,ci->pAttachments+ci->attachmentCount);
    })
    OBSERVE(vkDestroyFramebuffer,true,true,[](VkResult,auto,auto v,auto){st.frames.erase(v);})
#define RP(fn) OBSERVE(fn,false,true,[](VkResult r,auto,auto ci,auto,auto out){rememberPass(r,ci,out);})
    RP(vkCreateRenderPass)
    RP(vkCreateRenderPass2)
    RP(vkCreateRenderPass2KHR)
#undef RP
    OBSERVE(vkDestroyRenderPass,true,true,[](VkResult,auto,auto v,auto){
        if(auto it=st.passes.find(v);it!=st.passes.end()){
            Scope scope;
            destroyResumePass(it->second);
            st.passes.erase(it);
        }
    })
    OBSERVE(vkCreateGraphicsPipelines,false,true,[](VkResult r,auto,auto,auto n,auto ci,auto,auto out){
        if(r!=VK_SUCCESS)return;
        for(uint32_t i=0;i<n;++i){
            auto& x=ci[i];
            if(x.flags&VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)continue;
            Pipe p{};
            if(x.pRasterizationState && x.pRasterizationState->rasterizerDiscardEnable)continue;
            auto blend=x.pColorBlendState;
            p.unknown=!blend || !blend->attachmentCount || !blend->pAttachments;
            if(!p.unknown)p.blend=blend->pAttachments[0].blendEnable!=0;
            // VK_COMPARE_OP_ALWAYS never rejects fragments (e.g. Unity UI pipelines); not a 3D depth test.
            p.depth=x.pDepthStencilState && x.pDepthStencilState->depthTestEnable &&
                    x.pDepthStencilState->depthCompareOp!=VK_COMPARE_OP_ALWAYS;
            p.depthWrite=x.pDepthStencilState && x.pDepthStencilState->depthWriteEnable;
            p.depthOp=x.pDepthStencilState ? uint32_t(x.pDepthStencilState->depthCompareOp) : 0u;
            if(auto dyn=x.pDynamicState)for(uint32_t j=0;j<dyn->dynamicStateCount;++j){
                if(dyn->pDynamicStates[j]==VK_DYNAMIC_STATE_DEPTH_COMPARE_OP){
                    p.dynDepthOp=true;
                    if(x.pDepthStencilState && x.pDepthStencilState->depthTestEnable) p.depth=true;
                }
                if(dyn->pDynamicStates[j]==VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT ||
                   dyn->pDynamicStates[j]==VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE)p.unknown=true;
            }
            st.pipes[out[i]]=p;
        }
    })
    OBSERVE(vkDestroyPipeline,true,true,[](VkResult,auto,auto v,auto){st.pipes.erase(v);})
    OBSERVE(vkAcquireNextImageKHR,false,false,[](VkResult r,auto,auto swap,auto,auto,auto,auto index){
        if((r==VK_SUCCESS || r==VK_SUBOPTIMAL_KHR) && swap==st.swap && *index<st.order.size()){
            auto b=st.backs.find(st.order[*index]);
            if(b!=st.backs.end()){b->second.done.clear();b->second.bad=false;}
        }
    })
    OBSERVE(vkBeginCommandBuffer,false,false,[](VkResult r,auto c,auto info){
        st.lists.erase(c);
        if(r!=VK_SUCCESS)return;
        if(st.lists.size()>=4096){st.lists.clear();for(auto& x:st.backs)x.second.bad=true;}
        auto& l=st.lists[c];l.epoch=st.epoch;
        l.single=(info->flags&VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) &&
            !(info->flags&(VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT|VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT));
    })
    OBSERVE(vkResetCommandBuffer,false,false,[](VkResult,auto c,auto){st.lists.erase(c);})
    OBSERVE(vkFreeCommandBuffers,true,false,[](VkResult,auto,auto,auto n,auto cmds){
        for(uint32_t i=0;i<n;++i)st.lists.erase(cmds[i]);
    })
    OBSERVE(vkCmdBeginRenderPass,true,false,[](VkResult,auto c,auto info,auto contents){beginPass(c,info,contents!=VK_SUBPASS_CONTENTS_INLINE,kPassRp1);})
    OBSERVE(vkCmdBeginRenderPass2,true,false,[](VkResult,auto c,auto info,auto b){beginPass(c,info,b->contents!=VK_SUBPASS_CONTENTS_INLINE,kPassRp2);})
    OBSERVE(vkCmdBeginRenderPass2KHR,true,false,[](VkResult,auto c,auto info,auto b){beginPass(c,info,b->contents!=VK_SUBPASS_CONTENTS_INLINE,kPassRp2KHR);})
    OBSERVE(vkCmdBeginRendering,true,false,[](VkResult,auto c,auto info){dynamicPass(c,info,kPassDyn);})
    OBSERVE(vkCmdBeginRenderingKHR,true,false,[](VkResult,auto c,auto info){dynamicPass(c,info,kPassDynKHR);})
#define END(fn) OBSERVE(fn,false,false,[](VkResult,auto c,auto...){endPass(c);})
    END(vkCmdEndRendering)
    END(vkCmdEndRenderingKHR)
    END(vkCmdEndRenderPass)
    END(vkCmdEndRenderPass2)
    END(vkCmdEndRenderPass2KHR)
#undef END
    OBSERVE(vkCmdBindPipeline,true,false,[](VkResult,auto c,auto point,auto pipeline){
        if(point==VK_PIPELINE_BIND_POINT_GRAPHICS)if(auto it=st.lists.find(c);it!=st.lists.end())it->second.pipe=pipeline;
    })
    OBSERVE(vkCmdSetViewport,true,false,[](VkResult,auto c,auto first,auto count,auto vps){
        if(first==0 && count>0 && vps)if(auto it=st.lists.find(c);it!=st.lists.end()){
            it->second.vp[0]=vps[0].x;it->second.vp[1]=vps[0].y;
            it->second.vp[2]=vps[0].width;it->second.vp[3]=vps[0].height;
            it->second.hasVp=true;
        }
    })
    OBSERVE(vkCmdSetScissor,true,false,[](VkResult,auto c,auto first,auto count,auto scs){
        if(first==0 && count>0 && scs)if(auto it=st.lists.find(c);it!=st.lists.end()){
            it->second.sc[0]=scs[0].offset.x;
            it->second.sc[1]=scs[0].offset.y;
            it->second.sc[2]=scs[0].offset.x+int32_t(scs[0].extent.width);
            it->second.sc[3]=scs[0].offset.y+int32_t(scs[0].extent.height);
            it->second.hasSc=true;
        }
    })
#define SETOP(fn) OBSERVE(fn,true,false,[](VkResult,auto c,auto op){ \
        if(auto it=st.lists.find(c);it!=st.lists.end()){it->second.dynDepthOpVal=uint32_t(op);it->second.hasDynDepthOp=true;}})
    SETOP(vkCmdSetDepthCompareOp)
    SETOP(vkCmdSetDepthCompareOpEXT)
#undef SETOP
    OBSERVE(vkCmdPipelineBarrier,false,false,[](VkResult,auto c,auto,auto,auto,auto,auto,auto,auto,auto n,auto bars){
        auto it=st.lists.find(c);
        if(it==st.lists.end() || !bars)return;
        auto& l=it->second;
        for(uint32_t i=0;i<n;++i){
            if(isWriteLayout(bars[i].oldLayout) && isReadLayout(bars[i].newLayout))
                maybeSnapshotChain(c,l,bars[i].image,bars[i].newLayout);
        }
    })
#define BAR2(fn) OBSERVE(fn,false,false,[](VkResult,auto c,auto info){ \
        auto it=st.lists.find(c); \
        if(it==st.lists.end() || !info || !info->pImageMemoryBarriers)return; \
        auto& l=it->second; \
        for(uint32_t i=0;i<info->imageMemoryBarrierCount;++i){ \
            const auto& b=info->pImageMemoryBarriers[i]; \
            if(isWriteLayout(b.oldLayout) && isReadLayout(b.newLayout)) \
                maybeSnapshotChain(c,l,b.image,b.newLayout); \
        }})
    BAR2(vkCmdPipelineBarrier2)
    BAR2(vkCmdPipelineBarrier2KHR)
#undef BAR2
#define DRAW(fn) OBSERVE(fn,true,false,[](VkResult,auto c,auto n,auto instances,auto...){draw(c,n,instances);})
    DRAW(vkCmdDraw)
    DRAW(vkCmdDrawIndexed)
#undef DRAW
#define UNKNOWN(fn) OBSERVE(fn,true,false,[](VkResult,auto c,auto...){draw(c,1,1,true);})
    UNKNOWN(vkCmdDrawIndirect)
    UNKNOWN(vkCmdDrawIndexedIndirect)
    UNKNOWN(vkCmdDrawIndirectCount)
    UNKNOWN(vkCmdDrawIndexedIndirectCount)
    UNKNOWN(vkCmdDrawIndirectCountKHR)
    UNKNOWN(vkCmdDrawIndexedIndirectCountKHR)
    UNKNOWN(vkCmdClearAttachments)
#undef UNKNOWN
    OBSERVE(vkCmdExecuteCommands,true,false,[](VkResult,auto c,auto...){
        if(auto it=st.lists.find(c);it!=st.lists.end())it->second.invalid=true;
    })
#define COPY(fn) OBSERVE(fn,true,false,[](VkResult,auto c,auto,auto,auto dst,auto,auto n,auto regions){ \
        transfer(c,dst,n==1 && regions[0].extent.width==st.size.width && regions[0].extent.height==st.size.height);})
    COPY(vkCmdCopyImage)
    COPY(vkCmdResolveImage)
#undef COPY
    OBSERVE(vkCmdBlitImage,true,false,[](VkResult,auto c,auto,auto,auto dst,auto,auto n,auto regions,auto){
        transfer(c,dst,n==1 && !regions[0].dstOffsets[0].x && !regions[0].dstOffsets[0].y &&
            regions[0].dstOffsets[1].x==int(st.size.width) && regions[0].dstOffsets[1].y==int(st.size.height));
    })
#define COPY2(fn) OBSERVE(fn,true,false,[](VkResult,auto c,auto info){ \
        transfer(c,info->dstImage,info->regionCount==1 && info->pRegions[0].extent.width==st.size.width && \
            info->pRegions[0].extent.height==st.size.height);})
    COPY2(vkCmdCopyImage2)
    COPY2(vkCmdCopyImage2KHR)
    COPY2(vkCmdResolveImage2)
    COPY2(vkCmdResolveImage2KHR)
#undef COPY2
#define BLIT2(fn) OBSERVE(fn,true,false,[](VkResult,auto c,auto info){ \
        auto r=info->pRegions;transfer(c,info->dstImage,info->regionCount==1 && !r->dstOffsets[0].x && \
            !r->dstOffsets[0].y && r->dstOffsets[1].x==int(st.size.width) && r->dstOffsets[1].y==int(st.size.height));})
    BLIT2(vkCmdBlitImage2)
    BLIT2(vkCmdBlitImage2KHR)
#undef BLIT2
    OBSERVE(vkCmdClearColorImage,true,false,[](VkResult,auto c,auto dst,auto...){transfer(c,dst,true);})
    OBSERVE(vkQueueSubmit,false,false,[](VkResult r,auto q,auto n,auto infos,auto){
        for(uint32_t i=0;i<n;++i)for(uint32_t j=0;j<infos[i].commandBufferCount;++j)
            submit(q,infos[i].pCommandBuffers[j],r==VK_SUCCESS);
    })
#define SUBMIT2(fn) OBSERVE(fn,false,false,[](VkResult r,auto q,auto n,auto infos,auto){ \
        for(uint32_t i=0;i<n;++i)for(uint32_t j=0;j<infos[i].commandBufferInfoCount;++j) \
            submit(q,infos[i].pCommandBufferInfos[j].commandBuffer,r==VK_SUCCESS);})
    SUBMIT2(vkQueueSubmit2)
    SUBMIT2(vkQueueSubmit2KHR)
#undef SUBMIT2
#undef OBSERVE
    return next;
}
} // namespace VkHud
