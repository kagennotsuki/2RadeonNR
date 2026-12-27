#pragma once

#include <cstdint>
#include <dxgiformat.h>
#include "adapter_frame_desc.h"

struct C4ColorReuseInput {
    bool bformOn = false;
    bool bformReady = false;
    bool c4DevLost = false;
    bool c4HandoffSeen = false;
    uint32_t inputWidth = 0;
    uint32_t inputHeight = 0;
    DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    uint32_t allocColorW = 0;
    uint32_t allocColorH = 0;
    DXGI_FORMAT allocColorFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t allocOutW = 0;
    uint32_t allocOutH = 0;
    uint32_t upW = 0;
    uint32_t upH = 0;
};

// DX12 B4K+C4 samples the handed-off present texture (BbHandoff) instead of pColor.
// When C4 is active and output extents are unchanged, transient pColor pool-extent
// changes (e.g. UE5 RenderTargetPool 1280x720 <-> 1280x1024) and compatible HDR
// format toggles (R11G11B10F <-> R16G16B16A16F) can safely reuse existing slots
// without triggering a full pipeline rebuild.
static inline bool CanReuseC4ColorSlotsPolicy(const C4ColorReuseInput& in) {
    if (!in.bformOn || !in.bformReady || in.c4DevLost || !in.c4HandoffSeen) {
        return false;
    }
    if (in.inputWidth == 0 || in.inputHeight == 0) {
        return false;
    }
    if (in.outputWidth != in.allocOutW || in.outputHeight != in.allocOutH ||
        in.upW != in.allocOutW || in.upH != in.allocOutH) {
        return false;
    }
    if (in.inputFormat == in.allocColorFormat) {
        return true;
    }
    return (in.allocColorFormat == DXGI_FORMAT_R11G11B10_FLOAT &&
            in.inputFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) ||
           (in.allocColorFormat == DXGI_FORMAT_R16G16B16A16_FLOAT &&
            in.inputFormat == DXGI_FORMAT_R11G11B10_FLOAT);
}

static inline AdapterExtent ResolveEffectiveRenderSizePolicy(
    const AdapterExtent* adapterRenderSize,
    uint32_t xessInputW,
    uint32_t xessInputH,
    uint32_t colorPhysW,
    uint32_t colorPhysH) {
    if (adapterRenderSize && adapterRenderSize->width > 0 && adapterRenderSize->height > 0) {
        return *adapterRenderSize;
    }
    if (xessInputW > 0 && xessInputH > 0 && xessInputW <= colorPhysW && xessInputH <= colorPhysH) {
        return AdapterExtent{ xessInputW, xessInputH };
    }
    return AdapterExtent{ colorPhysW, colorPhysH };
}
