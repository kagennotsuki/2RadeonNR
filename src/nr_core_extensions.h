#pragma once

#include <cstdint>
#include "nr_processing_params.h"

// Optional exports from the 2RadeonNR headless 0.1.0 core.
struct TwoRadeonNrStatus {
    std::uint32_t size;
    std::uint32_t flags;
    std::uint32_t unavailableModels;
    char running[96];
    char requested[96];
    char reason[240];
};

inline constexpr std::uint32_t kTwoRadeonNrRdn3 = 1u;
inline constexpr std::uint32_t kTwoRadeonNrBuilding = 2u;
inline constexpr std::uint32_t kTwoRadeonNrRdn4 = 4u;

bool NgxBackendHas010();
bool NgxBackendHasProcessing();
bool NgxBackendHasHdrProcessing();
bool NgxBackendHasOutputStatus();
bool NgxBackendProducedOutput();
bool NgxBackendGetCoreStatus(TwoRadeonNrStatus& status);
void NgxBackendSetTemporalControls(bool preHistory, float postHistory, bool newNoise);
