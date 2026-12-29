#pragma once
#include "../vulkan/vulkan_b_worker.h"
#include <algorithm>
namespace dx11 {
struct NrKeyEdge {
    int last{};
    bool pressed{};
    bool poll(int vk, bool down, bool focused, bool busy) {
        const bool toggle = vk > 0 && vk == last && !busy && focused && down && !pressed;
        last = vk;
        pressed = down;
        return toggle;
    }
};
// Current guides are already queued on this context. A color-only reuse must wait for both fences.
template<class Slots>
auto consumeGuides(Slots& slots, uint64_t ticket) {
    auto it = std::find_if(slots.begin(), slots.end(), [ticket](const auto& slot) {
        return ticket && slot.accepted && slot.capture == ticket;
    });
    for (auto& slot : slots) slot.accepted = false;
    return it;
}
template<class Slots>
auto freeColorSlot(Slots& slots, uint64_t produced, uint64_t retired) {
    if (produced == UINT64_MAX || retired == UINT64_MAX) return slots.end();
    return std::find_if(slots.begin(), slots.end(), [&](const auto& slot) {
        return slot.ready <= produced && slot.retired <= retired;
    });
}
inline int attachHud(TwoRadeonNrVulkanBInput& input, int mode, ID3D12Resource* current, bool chain = false) {
    input.hudless = mode == 2 ? current : nullptr;
    return !mode ? 0 : input.hudless ? (chain ? 3 : 2) : 4;
}
inline TwoRadeonNrVulkanBInput frameInput(bool guided, const TwoRadeonNrVulkanBInput& metadata,
        ID3D12Resource* color, ID3D12Resource* motion, ID3D12Resource* depth,
        DXGI_COLOR_SPACE_TYPE space, float whiteNits) {
    auto input = guided ? metadata : TwoRadeonNrVulkanBInput{};
    input.hudless = nullptr; // Never inherit a previous frame's optional texture.
    input.color = color;
    input.mv = guided ? motion : nullptr;
    input.depth = guided ? depth : nullptr;
    input.size = sizeof(input);
    input.colorSpace = space;
    input.windowsWhiteNits = whiteNits;
    return input;
}
}
