#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include "f5_engine_adapter.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace NvidiaNR::F5Engine {
namespace {
namespace fs = std::filesystem;
namespace EngineRules = DlssNr::EngineRules;
using DlssNr::EngineRouter::Plugin;

thread_local Route* routeForCall = nullptr;

struct CallRoute {
    Route* previous;
    explicit CallRoute(Route* next) : previous(routeForCall) { routeForCall = next; }
    ~CallRoute() { routeForCall = previous; }
};

template <class T>
void Resolve(HMODULE module, const char* name, T& result) {
    const auto address = GetProcAddress(module, name);
    if (!address) throw std::runtime_error(std::string("Missing export: ") + name);
    static_assert(sizeof(result) == sizeof(address));
    std::memcpy(&result, &address, sizeof(address));
}

template <class T>
void Optional(HMODULE module, const char* name, T& result) {
    const auto address = GetProcAddress(module, name);
    static_assert(sizeof(result) == sizeof(address));
    std::memcpy(&result, &address, sizeof(address));
}

std::string Utf8(const wchar_t* text) {
    if (!text || !*text) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string result(size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring Wide(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (size <= 1) return {};
    std::wstring result(size - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, result.data(), size);
    return result;
}

std::string AdapterName(ID3D12Device* device, unsigned& vendor) {
    vendor = 0;
    if (!device) return {};
    const auto luid = device->GetAdapterLuid();
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
    std::string name;
    for (unsigned i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.AdapterLuid.HighPart == luid.HighPart &&
            desc.AdapterLuid.LowPart == luid.LowPart) {
            vendor = desc.VendorId;
            name = Utf8(desc.Description);
            adapter->Release();
            break;
        }
        adapter->Release();
    }
    factory->Release();
    return name;
}

void Log(void (*trace)(const char*), const std::string& line) {
    if (trace) trace(line.c_str());
}

fs::path ConfiguredPath(const fs::path& runtime, const wchar_t* value) {
    fs::path path(value);
    return path.is_absolute() ? path : runtime / path;
}

bool ParseKind(const std::string& text, EngineRules::Kind& out) {
    if (!_stricmp(text.c_str(), "int8")) {
        out = EngineRules::Kind::Int8;
        return true;
    }
    if (!_stricmp(text.c_str(), "fp8")) {
        out = EngineRules::Kind::Fp8;
        return true;
    }
    if (!_stricmp(text.c_str(), "nvfp4")) {
        out = EngineRules::Kind::Nvfp4;
        return true;
    }
    return false;
}

bool ValidWeights(EngineRules::Kind kind, int weights) {
    if (kind == EngineRules::Kind::Nvfp4) return weights == 0 || weights == 10 || weights == 11;
    if (kind == EngineRules::Kind::Int8) return weights >= 1 && weights <= 4;
    return weights == 5 || weights == 6;
}

std::vector<std::pair<std::string, int>> DefaultWeightsForKind(EngineRules::Kind kind) {
    if (kind == EngineRules::Kind::Nvfp4) {
        return {
            { "默认 NVFP4 (0)", 0 },
            { "NVFP4 档位 10", 10 },
            { "NVFP4 档位 11", 11 },
        };
    }
    if (kind == EngineRules::Kind::Int8) {
        return {
            { "INT8 档位 1", 1 },
            { "INT8 档位 2", 2 },
            { "INT8 档位 3", 3 },
            { "INT8 档位 4", 4 },
        };
    }
    return {
        { "FP8 档位 5", 5 },
        { "FP8 档位 6", 6 },
    };
}

std::string ReadTextFile(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool DirectoryHasPayloadFiles(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) return true;
        if (entry.is_directory(ec)) {
            for (const auto& sub : fs::directory_iterator(entry.path(), ec)) {
                if (ec) break;
                if (sub.is_regular_file(ec)) return true;
            }
        }
    }
    return false;
}

std::wstring MakeConfigPathValue(const fs::path& runtime, const fs::path& target) {
    std::error_code ec;
    fs::path rel = fs::relative(target, runtime, ec);
    if (!ec && !rel.empty()) {
        const std::wstring relStr = rel.wstring();
        if (relStr.rfind(L"..", 0) != 0) return relStr;
    }
    return target.wstring();
}

bool TryAddManifestPack(const fs::path& setDir, const fs::path& runtime, const fs::path& osFolder,
                        const std::string& gpuName, unsigned gpuVendor,
                        std::set<std::wstring>& seenDirs, std::vector<PackOption>& out) {
    std::error_code ec;
    const fs::path manifestFile = setDir / L"set.txt";
    if (!fs::is_regular_file(manifestFile, ec)) return false;
    const std::string text = ReadTextFile(manifestFile);
    if (text.empty() || !EngineRules::IsEngineManifest(text)) return false;
    const EngineRules::Manifest m = EngineRules::ParseManifest(text);
    if (!m.valid) return false;

    const fs::path effectivePack = !m.filesFrom.empty()
                                       ? (osFolder / Wide(m.filesFrom))
                                       : (fs::is_directory(setDir / Wide(EngineRules::KindName(m.kind)), ec)
                                              ? (setDir / Wide(EngineRules::KindName(m.kind)))
                                              : setDir);
    if (!fs::is_directory(effectivePack, ec)) return false;

    std::wstring normKey = fs::weakly_canonical(effectivePack, ec).wstring();
    if (normKey.empty()) normKey = effectivePack.wstring();
    std::transform(normKey.begin(), normKey.end(), normKey.begin(), ::towlower);
    if (!seenDirs.insert(normKey).second) return false;

    PackOption opt;
    opt.hasManifest = true;
    opt.kindName = EngineRules::KindName(m.kind);
    opt.label = std::string(EngineRules::KindLabel(m.kind)) + " · " +
                (!m.name.empty() ? m.name : Utf8(setDir.filename().c_str()));
    opt.packDir = effectivePack.wstring();
    opt.configPackValue = MakeConfigPathValue(runtime, effectivePack);
    if (!m.weights.empty()) {
        for (const auto& w : m.weights) {
            if (ValidWeights(m.kind, w.second)) opt.weights.push_back(w);
        }
    }
    if (opt.weights.empty()) opt.weights = DefaultWeightsForKind(m.kind);
    if (m.hasModelB && m.kind == EngineRules::Kind::Int8 && m.modelB >= 1 && m.modelB <= 7) {
        const fs::path mbDir = setDir / L"modelB";
        if (fs::is_directory(mbDir, ec)) {
            opt.hasModelB = true;
            opt.modelBDir = mbDir.wstring();
            opt.configModelBValue = MakeConfigPathValue(runtime, mbDir);
            opt.modelBWeights = m.modelB;
        }
    }
    if (!gpuName.empty()) {
        opt.gpuRefusal = EngineRules::GpuRefusal(gpuName, m.kind, gpuVendor);
    }
    out.push_back(std::move(opt));
    return true;
}

void TryAddPlainKindPack(const fs::path& dir, EngineRules::Kind kind, const fs::path& runtime,
                         const std::string& gpuName, unsigned gpuVendor,
                         std::set<std::wstring>& seenDirs, std::vector<PackOption>& out,
                         const std::string& customSuffix = {}) {
    std::error_code ec;
    if (!DirectoryHasPayloadFiles(dir)) return;
    std::wstring normKey = fs::weakly_canonical(dir, ec).wstring();
    if (normKey.empty()) normKey = dir.wstring();
    std::transform(normKey.begin(), normKey.end(), normKey.begin(), ::towlower);
    if (!seenDirs.insert(normKey).second) return;

    PackOption opt;
    opt.hasManifest = false;
    opt.kindName = EngineRules::KindName(kind);
    opt.label = std::string(EngineRules::KindLabel(kind)) + " · " +
                (!customSuffix.empty() ? customSuffix : Utf8(dir.filename().c_str()));
    opt.packDir = dir.wstring();
    opt.configPackValue = MakeConfigPathValue(runtime, dir);
    opt.weights = DefaultWeightsForKind(kind);
    if (!gpuName.empty()) {
        opt.gpuRefusal = EngineRules::GpuRefusal(gpuName, kind, gpuVendor);
    }
    out.push_back(std::move(opt));
}

SwitchRequest ReadConfigRequest(const fs::path& runtime, const fs::path& config) {
    SwitchRequest req;
    req.enabled = GetPrivateProfileIntW(L"NR", L"F5Engine", 0, config.c_str()) == 1;
    wchar_t kindText[32]{};
    GetPrivateProfileStringW(L"NR", L"F5EngineKind", L"nvfp4", kindText, 32, config.c_str());
    req.kindName = Utf8(kindText);
    req.weights = GetPrivateProfileIntW(L"NR", L"F5EngineWeights", 0, config.c_str());
    wchar_t packText[32768]{};
    GetPrivateProfileStringW(L"NR", L"F5EnginePack", kindText[0] ? kindText : L"nvfp4", packText,
                             32768, config.c_str());
    req.configPackValue = packText;
    req.packDir = ConfiguredPath(runtime, packText).wstring();
    wchar_t modelBText[32768]{};
    GetPrivateProfileStringW(L"NR", L"F5EngineModelB", L"", modelBText, 32768, config.c_str());
    if (*modelBText) {
        req.configModelBValue = modelBText;
        req.modelBDir = ConfiguredPath(runtime, modelBText).wstring();
        req.modelBWeights = GetPrivateProfileIntW(L"NR", L"F5EngineModelBWeights", 0, config.c_str());
    }
    return req;
}

bool WriteConfigRequest(const fs::path& config, const SwitchRequest& req) {
    if (config.empty()) return false;
    const wchar_t* enabledVal = req.enabled ? L"1" : L"0";
    if (!WritePrivateProfileStringW(L"NR", L"F5Engine", enabledVal, config.c_str())) return false;
    if (req.enabled) {
        const std::wstring kindW = Wide(req.kindName);
        const std::wstring weightsW = std::to_wstring(req.weights);
        const std::wstring packW = !req.configPackValue.empty() ? req.configPackValue : req.packDir;
        WritePrivateProfileStringW(L"NR", L"F5EngineKind", kindW.c_str(), config.c_str());
        WritePrivateProfileStringW(L"NR", L"F5EngineWeights", weightsW.c_str(), config.c_str());
        WritePrivateProfileStringW(L"NR", L"F5EnginePack", packW.c_str(), config.c_str());
        if (!req.modelBDir.empty() && req.modelBWeights >= 1 && req.modelBWeights <= 7) {
            const std::wstring mbW = !req.configModelBValue.empty() ? req.configModelBValue : req.modelBDir;
            const std::wstring mbWeightsW = std::to_wstring(req.modelBWeights);
            WritePrivateProfileStringW(L"NR", L"F5EngineModelB", mbW.c_str(), config.c_str());
            WritePrivateProfileStringW(L"NR", L"F5EngineModelBWeights", mbWeightsW.c_str(), config.c_str());
        } else {
            WritePrivateProfileStringW(L"NR", L"F5EngineModelB", nullptr, config.c_str());
            WritePrivateProfileStringW(L"NR", L"F5EngineModelBWeights", nullptr, config.c_str());
        }
    }
    return true;
}
} // namespace

std::vector<PackOption> ScanKernelPacks(const fs::path& runtime, const std::string& gpuName,
                                        unsigned gpuVendor) {
    std::vector<PackOption> out;
    std::set<std::wstring> seenDirs;
    std::error_code ec;

    const fs::path gameRoot = runtime.parent_path();
    const std::vector<std::pair<fs::path, fs::path>> roots = {
        { runtime / L"nr_kernels", runtime },
        { gameRoot / L"OptiScaler" / L"nr_kernels", gameRoot / L"OptiScaler" },
        { runtime, runtime },
    };

    for (const auto& [scanRoot, osFolder] : roots) {
        if (!fs::is_directory(scanRoot, ec)) continue;
        for (const auto& entry : fs::directory_iterator(scanRoot, ec)) {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            TryAddManifestPack(entry.path(), runtime, osFolder, gpuName, gpuVendor, seenDirs, out);
        }
    }

    const std::pair<const wchar_t*, EngineRules::Kind> plainDirs[] = {
        { L"nvfp4", EngineRules::Kind::Nvfp4 },
        { L"fp8", EngineRules::Kind::Fp8 },
        { L"int8", EngineRules::Kind::Int8 },
    };
    for (const auto& [sub, kind] : plainDirs) {
        TryAddPlainKindPack(runtime / sub, kind, runtime, gpuName, gpuVendor, seenDirs, out);
        TryAddPlainKindPack(runtime / L"nr_kernels" / sub, kind, runtime, gpuName, gpuVendor, seenDirs, out);
    }

    // wilsjo2 v0.10.3.2 ships int8 and fp8 nested inside the nvfp4 folder (nvfp4\int8, nvfp4\fp8)
    // and may be dropped either in 2radeonnr-nvidia\nvfp4 or OptiScaler\nvfp4.
    const std::pair<fs::path, std::string> nestedNvfp4Bases[] = {
        { runtime / L"nvfp4", "nvfp4" },
        { runtime / L"nr_kernels" / L"nvfp4", "nr_kernels/nvfp4" },
        { gameRoot / L"OptiScaler" / L"nvfp4", "OptiScaler/nvfp4" },
    };
    for (const auto& [nvfp4Root, prefix] : nestedNvfp4Bases) {
        if (!fs::is_directory(nvfp4Root, ec)) continue;
        TryAddPlainKindPack(nvfp4Root, EngineRules::Kind::Nvfp4, runtime, gpuName, gpuVendor, seenDirs, out,
                            prefix);
        TryAddPlainKindPack(nvfp4Root / L"int8", EngineRules::Kind::Int8, runtime, gpuName, gpuVendor, seenDirs,
                            out, prefix + "/int8");
        TryAddPlainKindPack(nvfp4Root / L"fp8", EngineRules::Kind::Fp8, runtime, gpuName, gpuVendor, seenDirs,
                            out, prefix + "/fp8");
    }

    return out;
}

StatusSnapshot ReadOfflineSnapshot(const fs::path& runtime, const fs::path& config) {
    StatusSnapshot snap;
    std::error_code ec;
    snap.initialized = false;
    snap.engineDllPresent = fs::is_regular_file(runtime / L"nr_engine.dll", ec);
    const SwitchRequest req = ReadConfigRequest(runtime, config);
    snap.enabled = req.enabled;
    snap.kindName = req.kindName;
    snap.weights = req.weights;
    snap.packLabel = Utf8(req.configPackValue.c_str());
    snap.packs = ScanKernelPacks(runtime, {}, 0);
    if (!snap.engineDllPresent) {
        snap.statusText = "未找到 2radeonnr-nvidia\\nr_engine.dll";
    } else if (snap.enabled) {
        snap.statusText = "已预约启用 F5（启动 NR 后自动加载）";
    } else {
        snap.statusText = "默认 NGX 转发（启动 NR 后可在菜单随时热切）";
    }
    return snap;
}

bool PersistOfflineSwitch(const fs::path& config, const SwitchRequest& req) {
    return WriteConfigRequest(config, req);
}

void* __cdecl Route::ForwarderCreate(const wchar_t* snippet, const wchar_t* data,
                                     ID3D12Device* device, ID3D12GraphicsCommandList* cmd,
                                     void* caps, unsigned w, unsigned h, int preset,
                                     float intensity, int style, float structure, float tone,
                                     float skin, int autoMask, int uiCorrection) {
    auto* self = routeForCall;
    if (!self || !self->forwarder.create) return nullptr;
    if (self->capacityW && self->capacityH) {
        w = self->capacityW;
        h = self->capacityH;
    }
    self->forwarderW = w;
    self->forwarderH = h;
    return self->forwarder.create(snippet, data, device, cmd, caps, w, h, preset, intensity,
                                  style, structure, tone, skin, autoMask, uiCorrection);
}

int __cdecl Route::ForwarderEvaluate(ID3D12GraphicsCommandList* cmd, void* feature, void* caps,
                                     ID3D12Resource* color, ID3D12Resource* depth,
                                     ID3D12Resource* motion, ID3D12Resource* output,
                                     unsigned width, unsigned height, unsigned guideW,
                                     unsigned guideH, unsigned motionW, unsigned motionH,
                                     unsigned depthBX, unsigned depthBY, unsigned motionBX,
                                     unsigned motionBY, int depthInverted, int reset,
                                     float intensity, int style, float structure, float tone,
                                     float skin, int autoMask, float mvX, float mvY) {
    auto* self = routeForCall;
    if (!self || !self->forwarder.evaluate) return 0;
    return self->forwarder.evaluate(cmd, feature, caps, color, depth, motion, output, width, height,
                                    guideW, guideH, motionW, motionH, depthBX, depthBY, motionBX,
                                    motionBY, depthInverted, reset, intensity, style, structure,
                                    tone, skin, autoMask, mvX, mvY);
}

void __cdecl Route::ForwarderRelease(void* feature) {
    auto* self = routeForCall;
    if (self && self->forwarder.release) self->forwarder.release(feature);
}

const char* Route::ForwarderError() {
    auto* self = routeForCall;
    return self && self->forwarder.error ? self->forwarder.error() : nullptr;
}

bool Route::EnsurePluginLoadedForKind(EngineRules::Kind kind, PluginSlot*& outSlot,
                                      std::string& errorOut) {
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= pluginSlots.size()) {
        errorOut = "unknown F5 engine kind index";
        return false;
    }
    auto& slot = pluginSlots[idx];
    if (slot.module && slot.plugin.Usable()) {
        outSlot = &slot;
        return true;
    }

    const fs::path srcDll = runtimeDir / L"nr_engine.dll";
    std::error_code ec;
    if (!fs::is_regular_file(srcDll, ec)) {
        errorOut = "nr_engine.dll missing in " + Utf8(runtimeDir.c_str());
        return false;
    }

    fs::path loadPath = srcDll;
    if (primaryDllClaimed) {
        // Each loaded nr_engine.dll copy locks to one kind once nr_engine_set_kind runs;
        // materialize an isolated per-kind copy in %TEMP%\2radeonnr_f5 so cross-kind
        // hot-switching (NVFP4 <-> FP8 <-> INT8) works in the same session without
        // leaving extra DLLs inside the game directory.
        const fs::path cacheDir = fs::temp_directory_path(ec) / L"2radeonnr_f5";
        fs::create_directories(cacheDir, ec);
        const std::wstring kindW = Wide(EngineRules::KindName(kind));
        fs::path copyPath = cacheDir / (L"nr_engine_" + kindW + L".dll");
        bool needCopy = !fs::is_regular_file(copyPath, ec);
        if (!needCopy) {
            const auto srcSize = fs::file_size(srcDll, ec);
            const auto dstSize = fs::file_size(copyPath, ec);
            const auto srcTime = fs::last_write_time(srcDll, ec);
            const auto dstTime = fs::last_write_time(copyPath, ec);
            if (ec || srcSize != dstSize || srcTime != dstTime) needCopy = true;
        }
        if (needCopy) {
            if (!CopyFileW(srcDll.c_str(), copyPath.c_str(), FALSE)) {
                copyPath = cacheDir / (L"nr_engine_" + kindW + L"_" +
                                       std::to_wstring(GetCurrentProcessId()) + L".dll");
                if (!CopyFileW(srcDll.c_str(), copyPath.c_str(), FALSE)) {
                    errorOut = "failed to stage isolated nr_engine copy for " +
                               std::string(EngineRules::KindName(kind));
                    return false;
                }
            }
        }
        loadPath = copyPath;
    }

    HMODULE module = nullptr;
    Plugin plugin{};
    int (*setKind)(int) = nullptr;
    const char* (*hostVersion)() = nullptr;
    try {
        module = LoadLibraryExW(loadPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module) {
            throw std::system_error(GetLastError(), std::system_category(), "nr_engine LoadLibraryEx");
        }
        Resolve(module, "dlssnr_call_create", plugin.create);
        Resolve(module, "dlssnr_call_evaluate_v2", plugin.evaluate);
        Resolve(module, "dlssnr_call_release", plugin.release);
        Resolve(module, "dlssnr_call_error", plugin.error);
        Resolve(module, "nr_engine_configure", plugin.configure);
        Resolve(module, "nr_engine_set_reuse", plugin.setReuse);
        Resolve(module, "nr_engine_release_device", plugin.releaseDevice);
        Optional(module, "nr_engine_configure_b", plugin.configureB);
        Optional(module, "nr_engine_retire_idle", plugin.retireIdle);
        Optional(module, "nr_engine_free_retired", plugin.freeRetired);
        if (!plugin.retireIdle || !plugin.freeRetired) {
            plugin.retireIdle = nullptr;
            plugin.freeRetired = nullptr;
        }
        plugin.id = reinterpret_cast<uintptr_t>(module);
        plugin.reuse = EngineRules::KindHasReuse(kind);
        plugin.holdsWeights = EngineRules::KindHoldsWeights(kind);
        Optional(module, "nr_engine_set_kind", setKind);
        Optional(module, "nr_engine_host_version", hostVersion);

        void (*setDriverQuery)(void*) = nullptr;
        Optional(module, "nr_engine_set_driver_query", setDriverQuery);
        if (setDriverQuery) setDriverQuery(driverQuery);
        void (*setLog)(void (*)(const char*)) = nullptr;
        Optional(module, "nr_engine_set_log", setLog);
        if (setLog && trace) setLog(trace);
    } catch (const std::exception& e) {
        if (module) FreeLibrary(module);
        errorOut = e.what();
        return false;
    }

    if (loadPath == srcDll) primaryDllClaimed = true;
    slot.module = module;
    slot.plugin = plugin;
    slot.setKindFn = setKind;
    slot.hostVersionFn = hostVersion;
    slot.kindConfigured = false;
    if (trackModule) trackModule(slot.module);
    outSlot = &slot;
    return true;
}

void Route::ApplyConfigOnWorker(const SwitchRequest& req, bool persist) {
    router.Retry();
    if (!req.enabled) {
        router.SetState(false, false, L"");
        if (persist) WriteConfigRequest(configPath, req);
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            currentReq = req;
            currentReady = false;
            currentStatusText = "默认 NGX 转发（未启用 F5 引擎）";
        }
        configGen.fetch_add(1, std::memory_order_release);
        Log(trace, "F5 engine switched to default NGX forwarder");
        return;
    }

    EngineRules::Kind kind = EngineRules::Kind::Nvfp4;
    auto failApply = [&](const std::string& reason, const std::wstring& packPath) {
        Log(trace, "F5 engine disabled: " + reason);
        router.SetState(true, false, packPath);
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            currentReq = req;
            currentReady = false;
            currentStatusText = "F5 未生效（已回退 NGX 转发）：" + reason;
        }
        configGen.fetch_add(1, std::memory_order_release);
    };

    if (!ParseKind(req.kindName, kind)) {
        failApply("F5EngineKind must be nvfp4, int8 or fp8", L"");
        return;
    }

    const fs::path pack = !req.packDir.empty()
                              ? fs::path(req.packDir)
                              : ConfiguredPath(runtimeDir, !req.configPackValue.empty()
                                                               ? req.configPackValue.c_str()
                                                               : Wide(req.kindName).c_str());
    router.SetWeights(req.weights);

    std::error_code ec;
    const auto gpuRefusal = EngineRules::GpuRefusal(gpuName, kind, gpuVendor);
    if (!ValidWeights(kind, req.weights)) {
        failApply("invalid weights number for its kind", pack.wstring());
        return;
    }
    if (!fs::is_directory(pack, ec)) {
        failApply("kernel pack directory is missing: " + Utf8(pack.c_str()), pack.wstring());
        return;
    }
    if (!gpuRefusal.empty()) {
        failApply(EngineRules::GpuLine(kind, gpuRefusal), pack.wstring());
        return;
    }

    std::string loadErr;
    PluginSlot* slot = nullptr;
    if (!EnsurePluginLoadedForKind(kind, slot, loadErr) || !slot) {
        failApply(loadErr, pack.wstring());
        return;
    }

    Plugin activePlugin = slot->plugin;
    activePlugin.reuse = EngineRules::KindHasReuse(kind);
    activePlugin.holdsWeights = EngineRules::KindHoldsWeights(kind);

    std::string reason;
    if (!slot->kindConfigured) {
        reason = EngineRules::CheckPluginKind(kind, slot->setKindFn, activePlugin.error, "nr_engine.dll");
        if (reason.empty()) {
            reason = EngineRules::CheckHostVersion("v0.10.3.2", slot->hostVersionFn, "nr_engine.dll");
        }
        if (!reason.empty()) {
            failApply(reason, pack.wstring());
            return;
        }
        slot->kindConfigured = true;
    }

    router.SetPlugin(activePlugin);
    router.SetState(true, true, pack.wstring());

    if (!req.modelBDir.empty() && kind == EngineRules::Kind::Int8 && activePlugin.configureB) {
        const fs::path modelB(req.modelBDir);
        if (req.modelBWeights >= 1 && req.modelBWeights <= 7 && fs::is_directory(modelB, ec)) {
            router.SetModelB(true, modelB.wstring(), req.modelBWeights);
        } else {
            Log(trace, "F5 Model B disabled: invalid directory or weights number");
        }
    }

    if (persist) {
        SwitchRequest toSave = req;
        toSave.kindName = EngineRules::KindName(kind);
        toSave.packDir = pack.wstring();
        if (toSave.configPackValue.empty()) {
            toSave.configPackValue = MakeConfigPathValue(runtimeDir, pack);
        }
        WriteConfigRequest(configPath, toSave);
    }

    const std::string readyMsg = std::string("F5 ") + EngineRules::KindLabel(kind) +
                                 " 已就绪（权重=" + std::to_string(req.weights) + "）";
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        currentReq = req;
        currentReq.kindName = EngineRules::KindName(kind);
        currentReq.packDir = pack.wstring();
        if (currentReq.configPackValue.empty()) {
            currentReq.configPackValue = MakeConfigPathValue(runtimeDir, pack);
        }
        currentReady = true;
        currentStatusText = readyMsg;
    }
    configGen.fetch_add(1, std::memory_order_release);
    Log(trace, std::string("F5 engine ready: ") + EngineRules::KindLabel(kind) +
                   ", weights=" + std::to_string(req.weights) + ", pack=" + Utf8(pack.c_str()));
}

Route* Route::Open(const fs::path& runtime, const fs::path& config, ID3D12Device* device,
                   const DlssNr::EngineRouter::Forwarder& forwarder, bool dllHasSmall,
                   void* driverQuery, void (*trace)(const char*), void (*trackModule)(HMODULE)) {
    auto* self = new Route;
    self->runtimeDir = runtime;
    self->configPath = config;
    self->device = device;
    self->forwarder = forwarder;
    self->driverQuery = driverQuery;
    self->trace = trace;
    self->trackModule = trackModule;
    self->gpuName = AdapterName(device, self->gpuVendor);

    self->router.SetForwarder({ ForwarderCreate, ForwarderEvaluate, ForwarderRelease, ForwarderError });
    self->router.SetWatcher(nullptr, [](ID3D12Device* referenced) {
        if (referenced) referenced->AddRef();
    });
    self->router.SetDllSmall(dllHasSmall);

    self->scannedPacks = ScanKernelPacks(runtime, self->gpuName, self->gpuVendor);
    const SwitchRequest initial = ReadConfigRequest(runtime, config);
    self->ApplyConfigOnWorker(initial, false);
    return self;
}

void Route::RequestSwitch(const SwitchRequest& req) {
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        pendingReq = req;
    }
    requestSeq.fetch_add(1, std::memory_order_release);
}

void Route::RescanPacks() {
    auto packs = ScanKernelPacks(runtimeDir, gpuName, gpuVendor);
    std::lock_guard<std::mutex> lock(stateMutex);
    scannedPacks = std::move(packs);
}

bool Route::HasPendingSwitch() const {
    return requestSeq.load(std::memory_order_acquire) != appliedSeq.load(std::memory_order_acquire);
}

bool Route::HasLiveEngineFeatures() const {
    return liveEngineFeatures.load(std::memory_order_acquire) > 0;
}

bool Route::ApplyPendingOnWorker() {
    const std::uint64_t targetSeq = requestSeq.load(std::memory_order_acquire);
    if (targetSeq == appliedSeq.load(std::memory_order_acquire)) return false;
    if (HasLiveEngineFeatures()) return false;

    SwitchRequest req;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        req = pendingReq;
    }
    ApplyConfigOnWorker(req, true);
    appliedSeq.store(targetSeq, std::memory_order_release);
    return true;
}

std::uint64_t Route::ConfigGen() const {
    return configGen.load(std::memory_order_acquire);
}

StatusSnapshot Route::Snapshot() {
    StatusSnapshot snap;
    std::error_code ec;
    snap.initialized = true;
    snap.engineDllPresent = fs::is_regular_file(runtimeDir / L"nr_engine.dll", ec);
    snap.gpuName = gpuName;
    snap.switching = HasPendingSwitch();
    snap.configGen = ConfigGen();
    snap.active = router.WouldRun();
    snap.failed = router.FailedEarlier();
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        snap.enabled = currentReq.enabled;
        snap.ready = currentReady;
        snap.kindName = currentReq.kindName;
        snap.weights = currentReq.weights;
        snap.packLabel = Utf8(!currentReq.configPackValue.empty() ? currentReq.configPackValue.c_str()
                                                                  : currentReq.packDir.c_str());
        snap.statusText = currentStatusText;
        snap.packs = scannedPacks;
    }
    if (snap.failed) {
        const std::string err = router.FailureReason();
        snap.statusText = "F5 运行异常（已安全回退 NGX 转发）：" + (!err.empty() ? err : "unknown error");
    } else if (snap.switching) {
        snap.statusText = "正在等待当前帧围栏完成并热切换引擎…";
    }
    return snap;
}

void* Route::Create(const wchar_t* snippet, const wchar_t* data, ID3D12Device* device,
                    ID3D12GraphicsCommandList* cmd, void* caps, unsigned workW, unsigned workH,
                    int preset, float intensity, int style, float structure, float tone,
                    float skin, int autoMask, int uiCorrection, unsigned capacityW,
                    unsigned capacityH, unsigned& createdW, unsigned& createdH) {
    CallRoute call(this);
    const unsigned oldCapacityW = this->capacityW, oldCapacityH = this->capacityH;
    this->capacityW = capacityW;
    this->capacityH = capacityH;
    forwarderW = forwarderH = 0;
    void* feature = nullptr;
    try {
        feature = router.Create(snippet, data, device, cmd, caps, workW, workH, preset, intensity,
                                style, structure, tone, skin, autoMask, uiCorrection);
    } catch (...) {
        this->capacityW = oldCapacityW;
        this->capacityH = oldCapacityH;
        throw;
    }
    this->capacityW = oldCapacityW;
    this->capacityH = oldCapacityH;
    const bool engine = feature && router.Owns(feature);
    if (engine) liveEngineFeatures.fetch_add(1, std::memory_order_acq_rel);
    createdW = engine ? workW : (forwarderW ? forwarderW : workW);
    createdH = engine ? workH : (forwarderH ? forwarderH : workH);
    return feature;
}

int Route::Evaluate(ID3D12GraphicsCommandList* cmd, void* feature, void* caps,
                    ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motion,
                    ID3D12Resource* output, unsigned width, unsigned height, unsigned guideW,
                    unsigned guideH, unsigned motionW, unsigned motionH, unsigned depthBX,
                    unsigned depthBY, unsigned motionBX, unsigned motionBY, int depthInverted,
                    int reset, float intensity, int style, float structure, float tone,
                    float skin, int autoMask, float mvX, float mvY) {
    CallRoute call(this);
    return router.Evaluate(cmd, feature, caps, color, depth, motion, output, width, height, guideW,
                           guideH, motionW, motionH, depthBX, depthBY, motionBX, motionBY,
                           depthInverted, reset, intensity, style, structure, tone, skin, autoMask,
                           mvX, mvY);
}

void Route::Release(void* feature) {
    CallRoute call(this);
    const bool wasEngine = feature && router.Owns(feature);
    router.Release(feature);
    if (wasEngine) liveEngineFeatures.fetch_sub(1, std::memory_order_acq_rel);
}

bool Route::Owns(void* feature) {
    return router.Owns(feature);
}

bool Route::PassRunsOnEngine(unsigned preset) {
    return router.PassRunsOnEngine(preset);
}

std::string Route::LastError() {
    CallRoute call(this);
    return router.LastError();
}

void Route::Collect() {
    for (const auto& retired : router.TakeRetired()) {
        if (retired.plugin.freeRetired) retired.plugin.freeRetired(retired.device, retired.ticket);
        if (retired.device) retired.device->Release();
    }
    for (const auto& owned : router.TakeIdleDevices()) {
        if (owned.plugin.releaseDevice) owned.plugin.releaseDevice(owned.device);
        router.DeviceReleased(owned);
        const auto dropped = router.DropRetiredFor(owned.device, owned.plugin.id);
        for (size_t i = 0; i < dropped; ++i)
            if (owned.device) owned.device->Release();
        if (owned.device) owned.device->Release();
    }
}
}
