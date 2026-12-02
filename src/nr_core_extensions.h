#pragma once

#include <cstdint>
#include "nr_processing_params.h"

// Optional exports from the CoGPU headless 0.1.0 core.
struct CoGpuNrStatus {
    std::uint32_t size;
    std::uint32_t flags;
    std::uint32_t unavailableModels;
    char running[96];
    char requested[96];
    char reason[240];
};

inline constexpr std::uint32_t kCoGpuNrRdn3 = 1u;
inline constexpr std::uint32_t kCoGpuNrBuilding = 2u;
inline constexpr std::uint32_t kCoGpuNrRdn4 = 4u;

bool NgxBackendHas010();
bool NgxBackendHasProcessing();
bool NgxBackendHasHdrProcessing();
bool NgxBackendHasOutputStatus();
bool NgxBackendProducedOutput();
bool NgxBackendGetCoreStatus(CoGpuNrStatus& status);
void NgxBackendSetTemporalControls(bool preHistory, float postHistory, bool newNoise);
