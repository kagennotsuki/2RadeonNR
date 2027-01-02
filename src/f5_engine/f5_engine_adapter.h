#pragma once

#include "upstream/OptiScaler/dlssnr/DlssNr_EngineRouter.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace NvidiaNR::F5Engine {

struct PackOption {
    std::string label;
    std::string kindName; // "nvfp4", "fp8", "int8"
    std::wstring packDir;
    std::wstring configPackValue;
    std::vector<std::pair<std::string, int>> weights;
    bool hasModelB = false;
    std::wstring modelBDir;
    std::wstring configModelBValue;
    int modelBWeights = 0;
    std::string gpuRefusal;
    bool hasManifest = false;
};

struct SwitchRequest {
    bool enabled = false;
    std::string kindName;
    int weights = 0;
    std::wstring packDir;
    std::wstring configPackValue;
    std::wstring modelBDir;
    std::wstring configModelBValue;
    int modelBWeights = 0;
};

struct StatusSnapshot {
    bool initialized = false;
    bool enabled = false;
    bool ready = false;
    bool active = false;
    bool switching = false;
    bool failed = false;
    bool engineDllPresent = false;
    std::uint64_t configGen = 0;
    std::string gpuName;
    std::string kindName;
    int weights = 0;
    std::string packLabel;
    std::string statusText;
    std::vector<PackOption> packs;
};

// Standalone pack scanner & ini helper usable even before worker session binds.
std::vector<PackOption> ScanKernelPacks(const std::filesystem::path& runtime,
                                        const std::string& gpuName, unsigned gpuVendor);
StatusSnapshot ReadOfflineSnapshot(const std::filesystem::path& runtime,
                                   const std::filesystem::path& config);
bool PersistOfflineSwitch(const std::filesystem::path& config, const SwitchRequest& req);

class Route {
public:
    static Route* Open(const std::filesystem::path& runtime, const std::filesystem::path& config,
                       ID3D12Device* device, const DlssNr::EngineRouter::Forwarder& forwarder,
                       bool dllHasSmall, void* driverQuery, void (*trace)(const char*),
                       void (*trackModule)(HMODULE) = nullptr);

    void* Create(const wchar_t* snippet, const wchar_t* data, ID3D12Device* device,
                 ID3D12GraphicsCommandList* cmd, void* caps, unsigned workW, unsigned workH,
                 int preset, float intensity, int style, float structure, float tone, float skin,
                 int autoMask, int uiCorrection, unsigned capacityW, unsigned capacityH,
                 unsigned& createdW, unsigned& createdH);
    int Evaluate(ID3D12GraphicsCommandList* cmd, void* feature, void* caps, ID3D12Resource* color,
                 ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* output,
                 unsigned width, unsigned height, unsigned guideW, unsigned guideH,
                 unsigned motionW, unsigned motionH, unsigned depthBX, unsigned depthBY,
                 unsigned motionBX, unsigned motionBY, int depthInverted, int reset,
                 float intensity, int style, float structure, float tone, float skin,
                 int autoMask, float mvX, float mvY);
    void Release(void* feature);
    bool Owns(void* feature);
    bool PassRunsOnEngine(unsigned preset);
    std::string LastError();
    void Collect();

    // Thread-safe runtime hot-switching API for in-game menu & worker thread.
    void RequestSwitch(const SwitchRequest& req);
    void RescanPacks();
    bool HasPendingSwitch() const;
    bool HasLiveEngineFeatures() const;
    bool ApplyPendingOnWorker();
    std::uint64_t ConfigGen() const;
    StatusSnapshot Snapshot();

private:
    struct PluginSlot {
        HMODULE module = nullptr;
        DlssNr::EngineRouter::Plugin plugin{};
        int (*setKindFn)(int) = nullptr;
        const char* (*hostVersionFn)() = nullptr;
        bool kindConfigured = false;
    };

    Route() = default;
    bool EnsurePluginLoadedForKind(DlssNr::EngineRules::Kind kind, PluginSlot*& outSlot,
                                   std::string& errorOut);
    void ApplyConfigOnWorker(const SwitchRequest& req, bool persist);
    static void* __cdecl ForwarderCreate(const wchar_t*, const wchar_t*, ID3D12Device*,
                                         ID3D12GraphicsCommandList*, void*, unsigned, unsigned,
                                         int, float, int, float, float, float, int, int);
    static int __cdecl ForwarderEvaluate(ID3D12GraphicsCommandList*, void*, void*, ID3D12Resource*,
                                         ID3D12Resource*, ID3D12Resource*, ID3D12Resource*,
                                         unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                                         unsigned, unsigned, unsigned, unsigned, int, int, float,
                                         int, float, float, float, int, float, float);
    static void __cdecl ForwarderRelease(void*);
    static const char* ForwarderError();

    DlssNr::EngineRouter::Router router;
    DlssNr::EngineRouter::Forwarder forwarder;
    std::filesystem::path runtimeDir;
    std::filesystem::path configPath;
    ID3D12Device* device = nullptr;
    void* driverQuery = nullptr;
    void (*trace)(const char*) = nullptr;
    void (*trackModule)(HMODULE) = nullptr;

    std::array<PluginSlot, 3> pluginSlots{};
    bool primaryDllClaimed = false;

    std::string gpuName;
    unsigned gpuVendor = 0;

    mutable std::mutex stateMutex;
    std::vector<PackOption> scannedPacks;
    SwitchRequest currentReq{};
    SwitchRequest pendingReq{};
    bool currentReady = false;
    std::string currentStatusText;

    std::atomic<std::uint64_t> requestSeq{0};
    std::atomic<std::uint64_t> appliedSeq{0};
    std::atomic<std::uint64_t> configGen{1};
    std::atomic<int> liveEngineFeatures{0};

    unsigned capacityW = 0, capacityH = 0;
    unsigned forwarderW = 0, forwarderH = 0;
};
}
