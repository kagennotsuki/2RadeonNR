#pragma once
#include <cstdint>
#include <cstddef>
// Shared layouts from 0bfac60e, native D3D12 uses PortDotDxil.h.
struct PortDotConv { const uint8_t* blob; size_t size; uint32_t OC, PX, LANES, WAVES, KSPLIT; };
struct PortUNetDotVariant { const uint8_t* blob; size_t size; uint32_t OC, PX, LANES, WAVES, OSPLIT, BSPLIT, TW; bool patch, fused; };
