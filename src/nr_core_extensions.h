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

struct TwoRadeonNrBuildProgress {
    std::uint32_t size;
    std::uint32_t building;
    std::uint32_t stage;
    std::uint32_t pipesDone;
    std::uint32_t pipesTotal;
    float progress;
    float seconds;
    char network[96];
    char phase[128];
};

inline constexpr std::uint32_t kTwoRadeonNrRdn3 = 1u;
inline constexpr std::uint32_t kTwoRadeonNrBuilding = 2u;
inline constexpr std::uint32_t kTwoRadeonNrRdn4 = 4u;

struct TwoRadeonNrLayerControls {
    float intensity;
    unsigned style;
    float localTone;
    float localStruct;
    float skinStruct;
    unsigned useAutoMask;
};

struct ID3D12Resource;
bool NgxBackendHas010();
bool NgxBackendHasProcessing();
bool NgxBackendHasHdrProcessing();
bool NgxBackendHasOutputStatus();
bool NgxBackendProducedOutput();
bool NgxBackendGetCoreStatus(TwoRadeonNrStatus& status);
bool NgxBackendGetBuildProgress(TwoRadeonNrBuildProgress& progress);
bool NgxBackendGetLastLayerNet(char* outBuf, std::uint32_t outCap);
void NgxBackendSetTemporalControls(bool preHistory, float postHistory, bool newNoise);
ID3D12Resource* NgxBackendPrimaryOutput();
ID3D12Resource* NgxBackendEnsureAltOutput();
void NgxBackendSetLastOutput(ID3D12Resource* out);
void NgxBackendSetLayerOverride(const TwoRadeonNrLayerControls* ctrl, ID3D12Resource* outputOverride,
                                const NrProcessing::LayerExtra* extra = nullptr, int nvPresetOverride = -1);
