#pragma once
// nr_gpu_telemetry.h -- Low-overhead background GPU telemetry sampler for 2RadeonNR.
// Samples primary (render) and secondary (NR/XeFG worker) GPUs on a dedicated
// THREAD_PRIORITY_BELOW_NORMAL thread without touching the render/present critical path:
//   - NVIDIA GPUs: NVML (nvml.dll, dynamically loaded, immune to fakenvapi) -> GPU util + Power (W)
//   - AMD GPUs:    ADL2 (atiadlxx.dll, dynamically loaded) -> GPU util + TBP/ASIC Power (W)
//   - All GPUs:    Windows PDH (pdh.dll, dynamically loaded) -> PCIe/DMA Copy Engine util (%)
//                  + universal 3D/Compute util fallback when vendor API is unavailable.
// Outputs aligned CSV rows (2radeonnr_perf.csv) alongside frame-generation FPS & NR eval_ms,
// plus periodic concise summary lines to the main diagnostic log.

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "nr_identity.h"

namespace NrGpuTelemetry {

struct GpuTarget {
    LUID luid{};
    unsigned vendorId = 0;
    unsigned deviceId = 0;
    NrIdentity::BusAddr bus{};
    bool valid = false;

    const char* VendorName() const {
        if (vendorId == 0x10de) return "NVIDIA";
        if (vendorId == 0x1002) return "AMD";
        if (vendorId == 0x8086) return "INTEL";
        return "GPU";
    }

    std::string PciString() const {
        if (!bus.pci) return "?";
        char buf[32]{};
        sprintf_s(buf, "%u:%u:%u", bus.bus, bus.device, bus.function);
        return buf;
    }
};

struct FrameMetrics {
    double inFps = 0.0;
    double outFps = 0.0;
    double outMs = 0.0;
    double nrEvalMs = 0.0;
    bool diagLogEnabled = false;
    bool needUtilSampling = false;
};

struct GpuSample {
    double utilPct = -1.0;   // Core GPU utilization (%), -1 if unavailable
    double copyPct = -1.0;   // PCIe/DMA Copy engine peak utilization (%), -1 if unavailable
    double powerW  = -1.0;   // Board / ASIC power (W), -1 if unavailable
};

namespace detail {

// ---------------- NVML dynamic loader ----------------
struct NvmlUtil {
    unsigned int gpu;
    unsigned int memory;
};

struct NvmlPciInfo {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

class NvmlBackend {
public:
    using nvmlDevice_t = void*;
    using pfn_init = int(*)();
    using pfn_shutdown = int(*)();
    using pfn_by_pci = int(*)(const char*, nvmlDevice_t*);
    using pfn_count = int(*)(unsigned int*);
    using pfn_by_idx = int(*)(unsigned int, nvmlDevice_t*);
    using pfn_pci_info = int(*)(nvmlDevice_t, NvmlPciInfo*);
    using pfn_util = int(*)(nvmlDevice_t, NvmlUtil*);
    using pfn_power = int(*)(nvmlDevice_t, unsigned int*);

    bool Init() {
        if (ready_) return true;
        if (attempted_) return false;
        attempted_ = true;

        mod_ = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod_) mod_ = LoadLibraryW(L"nvml.dll");
        if (!mod_) mod_ = LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
        if (!mod_) return false;

        init_ = reinterpret_cast<pfn_init>(GetProcAddress(mod_, "nvmlInit_v2"));
        if (!init_) init_ = reinterpret_cast<pfn_init>(GetProcAddress(mod_, "nvmlInit"));
        shutdown_ = reinterpret_cast<pfn_shutdown>(GetProcAddress(mod_, "nvmlShutdown"));
        byPci_ = reinterpret_cast<pfn_by_pci>(GetProcAddress(mod_, "nvmlDeviceGetHandleByPciBusId_v2"));
        count_ = reinterpret_cast<pfn_count>(GetProcAddress(mod_, "nvmlDeviceGetCount_v2"));
        byIdx_ = reinterpret_cast<pfn_by_idx>(GetProcAddress(mod_, "nvmlDeviceGetHandleByIndex_v2"));
        pciInfo_ = reinterpret_cast<pfn_pci_info>(GetProcAddress(mod_, "nvmlDeviceGetPciInfo_v3"));
        if (!pciInfo_) pciInfo_ = reinterpret_cast<pfn_pci_info>(GetProcAddress(mod_, "nvmlDeviceGetPciInfo_v2"));
        util_ = reinterpret_cast<pfn_util>(GetProcAddress(mod_, "nvmlDeviceGetUtilizationRates"));
        power_ = reinterpret_cast<pfn_power>(GetProcAddress(mod_, "nvmlDeviceGetPowerUsage"));

        if (!init_ || init_() != 0) {
            FreeLibrary(mod_);
            mod_ = nullptr;
            return false;
        }
        ready_ = true;
        return true;
    }

    nvmlDevice_t FindDevice(const GpuTarget& t) {
        if (!ready_ || !t.valid || t.vendorId != 0x10de || !t.bus.pci) return nullptr;
        nvmlDevice_t dev = nullptr;
        if (byPci_) {
            char pciStr[32]{};
            sprintf_s(pciStr, "0000:%02X:%02X.%u", t.bus.bus, t.bus.device, t.bus.function);
            if (byPci_(pciStr, &dev) == 0 && dev) return dev;
        }
        if (count_ && byIdx_ && pciInfo_) {
            unsigned int n = 0;
            if (count_(&n) == 0) {
                for (unsigned int i = 0; i < n; ++i) {
                    nvmlDevice_t cand = nullptr;
                    NvmlPciInfo info{};
                    if (byIdx_(i, &cand) == 0 && cand && pciInfo_(cand, &info) == 0) {
                        if (info.bus == t.bus.bus && info.device == t.bus.device) return cand;
                    }
                }
            }
        }
        return nullptr;
    }

    void Query(nvmlDevice_t dev, GpuSample& out) const {
        if (!ready_ || !dev) return;
        if (util_) {
            NvmlUtil u{};
            if (util_(dev, &u) == 0) {
                out.utilPct = std::clamp(static_cast<double>(u.gpu), 0.0, 100.0);
            }
        }
        if (power_) {
            unsigned int mw = 0;
            if (power_(dev, &mw) == 0) {
                out.powerW = static_cast<double>(mw) / 1000.0;
            }
        }
    }

    void Shutdown() {
        if (ready_ && shutdown_) shutdown_();
        ready_ = false;
        if (mod_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
        }
    }

    ~NvmlBackend() { Shutdown(); }

private:
    HMODULE mod_ = nullptr;
    bool attempted_ = false;
    bool ready_ = false;
    pfn_init init_ = nullptr;
    pfn_shutdown shutdown_ = nullptr;
    pfn_by_pci byPci_ = nullptr;
    pfn_count count_ = nullptr;
    pfn_by_idx byIdx_ = nullptr;
    pfn_pci_info pciInfo_ = nullptr;
    pfn_util util_ = nullptr;
    pfn_power power_ = nullptr;
};

// ---------------- AMD ADL2 dynamic loader ----------------
struct AdlAdapterInfo {
    int iSize;
    int iAdapterIndex;
    char strUDID[256];
    int iBusNumber;
    int iDeviceNumber;
    int iFunctionNumber;
    int iVendorID;
    char strAdapterName[256];
    char strDisplayName[256];
    int iPresent;
    int iExist;
    char strDriverPath[256];
    char strDriverPathExt[256];
    char strPNPString[256];
    int iOSDisplayIndex;
};

struct AdlSingleSensorData {
    int supported;
    int value;
};

struct AdlPmLogDataOutput {
    int size;
    AdlSingleSensorData sensors[256];
};

// Standard ADL_PMLOG_SENSORS indices (ADL SDK 16+/17+, verified on RDNA3/RDNA4)
constexpr int kAdlSensorActivityGfx       = 19;
constexpr int kAdlSensorGfxPower          = 26;
constexpr int kAdlSensorAsicPower         = 29;
constexpr int kAdlSensorLegacyBoardPower  = 39;
constexpr int kAdlSensorBoardPower        = 73; // ADL_PMLOG_BOARD_POWER (TBP, W) on RDNA3/RDNA4

class AdlBackend {
public:
    using ADL_CONTEXT_HANDLE = void*;
    using ADL_MAIN_MALLOC_CALLBACK = void* (__stdcall*)(int);
    using pfn_create = int(*)(ADL_MAIN_MALLOC_CALLBACK, int, ADL_CONTEXT_HANDLE*);
    using pfn_destroy = int(*)(ADL_CONTEXT_HANDLE);
    using pfn_num = int(*)(ADL_CONTEXT_HANDLE, int*);
    using pfn_info = int(*)(ADL_CONTEXT_HANDLE, AdlAdapterInfo*, int);
    using pfn_pmlog = int(*)(ADL_CONTEXT_HANDLE, int, AdlPmLogDataOutput*);

    static void* __stdcall Alloc(int size) {
        return std::malloc(static_cast<size_t>(size));
    }

    bool Init() {
        if (ready_) return true;
        if (attempted_) return false;
        attempted_ = true;

        mod_ = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod_) mod_ = LoadLibraryW(L"atiadlxx.dll");
        if (!mod_) return false;

        create_ = reinterpret_cast<pfn_create>(GetProcAddress(mod_, "ADL2_Main_Control_Create"));
        destroy_ = reinterpret_cast<pfn_destroy>(GetProcAddress(mod_, "ADL2_Main_Control_Destroy"));
        numAdapters_ = reinterpret_cast<pfn_num>(GetProcAddress(mod_, "ADL2_Adapter_NumberOfAdapters_Get"));
        adapterInfo_ = reinterpret_cast<pfn_info>(GetProcAddress(mod_, "ADL2_Adapter_AdapterInfo_Get"));
        pmLogGet_ = reinterpret_cast<pfn_pmlog>(GetProcAddress(mod_, "ADL2_New_QueryPMLogData_Get"));

        if (!create_ || !destroy_ || !numAdapters_ || !adapterInfo_ || !pmLogGet_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
            return false;
        }
        if (create_(&Alloc, 1, &ctx_) != 0 || !ctx_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
            return false;
        }

        int count = 0;
        if (numAdapters_(ctx_, &count) == 0 && count > 0 && count < 256) {
            adapters_.resize(static_cast<size_t>(count));
            std::memset(adapters_.data(), 0, adapters_.size() * sizeof(AdlAdapterInfo));
            if (adapterInfo_(ctx_, adapters_.data(), static_cast<int>(adapters_.size() * sizeof(AdlAdapterInfo))) != 0) {
                adapters_.clear();
            }
        }
        ready_ = true;
        return true;
    }

    int FindAdapterIndex(const GpuTarget& t) const {
        if (!ready_ || !t.valid || t.vendorId != 0x1002 || !t.bus.pci) return -1;
        int fallback = -1;
        for (const auto& a : adapters_) {
            if (a.iBusNumber == static_cast<int>(t.bus.bus) &&
                a.iDeviceNumber == static_cast<int>(t.bus.device)) {
                if (a.iFunctionNumber == static_cast<int>(t.bus.function)) {
                    return a.iAdapterIndex;
                }
                if (fallback < 0) fallback = a.iAdapterIndex;
            }
        }
        return fallback;
    }

    void Query(int adapterIdx, GpuSample& out) const {
        if (!ready_ || adapterIdx < 0 || !pmLogGet_) return;
        AdlPmLogDataOutput pm{};
        pm.size = sizeof(pm);
        if (pmLogGet_(ctx_, adapterIdx, &pm) != 0) return;

        if (pm.sensors[kAdlSensorActivityGfx].supported) {
            out.utilPct = std::clamp(static_cast<double>(pm.sensors[kAdlSensorActivityGfx].value), 0.0, 100.0);
        }
        // Prefer Total Board Power (TBP, sensor 73 on RDNA3/4), then legacy board/ASIC/GFX power.
        if (pm.sensors[kAdlSensorBoardPower].supported && pm.sensors[kAdlSensorBoardPower].value > 0) {
            out.powerW = static_cast<double>(pm.sensors[kAdlSensorBoardPower].value);
        } else if (pm.sensors[kAdlSensorLegacyBoardPower].supported && pm.sensors[kAdlSensorLegacyBoardPower].value > 0) {
            out.powerW = static_cast<double>(pm.sensors[kAdlSensorLegacyBoardPower].value);
        } else if (pm.sensors[kAdlSensorAsicPower].supported && pm.sensors[kAdlSensorAsicPower].value > 0) {
            out.powerW = static_cast<double>(pm.sensors[kAdlSensorAsicPower].value);
        } else if (pm.sensors[kAdlSensorGfxPower].supported && pm.sensors[kAdlSensorGfxPower].value > 0) {
            out.powerW = static_cast<double>(pm.sensors[kAdlSensorGfxPower].value);
        }
    }

    void Shutdown() {
        if (ready_ && ctx_ && destroy_) destroy_(ctx_);
        ctx_ = nullptr;
        ready_ = false;
        adapters_.clear();
        if (mod_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
        }
    }

    ~AdlBackend() { Shutdown(); }

private:
    HMODULE mod_ = nullptr;
    ADL_CONTEXT_HANDLE ctx_ = nullptr;
    bool attempted_ = false;
    bool ready_ = false;
    std::vector<AdlAdapterInfo> adapters_;
    pfn_create create_ = nullptr;
    pfn_destroy destroy_ = nullptr;
    pfn_num numAdapters_ = nullptr;
    pfn_info adapterInfo_ = nullptr;
    pfn_pmlog pmLogGet_ = nullptr;
};

// ---------------- Windows PDH GPU Engine dynamic loader ----------------
class PdhGpuEngineBackend {
public:
    using pfn_open = PDH_STATUS(WINAPI*)(LPCWSTR, DWORD_PTR, PDH_HQUERY*);
    using pfn_add_en = PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*);
    using pfn_collect = PDH_STATUS(WINAPI*)(PDH_HQUERY);
    using pfn_get_arr = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
    using pfn_close = PDH_STATUS(WINAPI*)(PDH_HQUERY);

    bool Init() {
        if (ready_) return true;
        if (attempted_) return false;
        attempted_ = true;

        mod_ = LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod_) mod_ = LoadLibraryW(L"pdh.dll");
        if (!mod_) return false;

        open_ = reinterpret_cast<pfn_open>(GetProcAddress(mod_, "PdhOpenQueryW"));
        addEn_ = reinterpret_cast<pfn_add_en>(GetProcAddress(mod_, "PdhAddEnglishCounterW"));
        collect_ = reinterpret_cast<pfn_collect>(GetProcAddress(mod_, "PdhCollectQueryData"));
        getArr_ = reinterpret_cast<pfn_get_arr>(GetProcAddress(mod_, "PdhGetFormattedCounterArrayW"));
        close_ = reinterpret_cast<pfn_close>(GetProcAddress(mod_, "PdhCloseQuery"));
        if (!open_ || !addEn_ || !collect_ || !getArr_ || !close_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
            return false;
        }
        if (open_(nullptr, 0, &query_) != ERROR_SUCCESS) {
            FreeLibrary(mod_);
            mod_ = nullptr;
            return false;
        }
        // Wildcard counters track all PIDs and engines dynamically across LUIDs.
        addEn_(query_, L"\\GPU Engine(*engtype_Copy*)\\Utilization Percentage", 0, &copyCounter_);
        addEn_(query_, L"\\GPU Engine(*engtype_3D*)\\Utilization Percentage", 0, &gfx3dCounter_);
        addEn_(query_, L"\\GPU Engine(*engtype_Compute*)\\Utilization Percentage", 0, &computeCounter_);
        if (!copyCounter_ && !gfx3dCounter_ && !computeCounter_) {
            close_(query_);
            query_ = nullptr;
            FreeLibrary(mod_);
            mod_ = nullptr;
            return false;
        }
        // First collect primes the rate delta baseline.
        collect_(query_);
        ready_ = true;
        return true;
    }

    struct LuidEngineUtil {
        double copyPct = -1.0;
        double fallbackUtilPct = -1.0;
    };

    void Collect(LUID priLuid, bool hasPri, LuidEngineUtil& priOut,
                 LUID secLuid, bool hasSec, LuidEngineUtil& secOut) {
        if (!ready_ || !query_) return;
        if (collect_(query_) != ERROR_SUCCESS) return;

        auto readPeak = [&](PDH_HCOUNTER counter, double& priPct, double& secPct) {
            if (!counter) return;
            DWORD bufSize = 0, itemCount = 0;
            PDH_STATUS st = getArr_(counter, PDH_FMT_DOUBLE, &bufSize, &itemCount, nullptr);
            if (st != static_cast<PDH_STATUS>(PDH_MORE_DATA) || bufSize == 0 || itemCount == 0) return;

            buf_.resize(bufSize);
            auto* items = reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(buf_.data());
            st = getArr_(counter, PDH_FMT_DOUBLE, &bufSize, &itemCount, items);
            if (st != ERROR_SUCCESS) return;

            // Sum per physical engine across all PIDs, then take peak across engines (matches Task Manager).
            std::map<unsigned, double> priEngSum, secEngSum;
            bool priSeen = false, secSeen = false;
            for (DWORD i = 0; i < itemCount; ++i) {
                if (items[i].FmtValue.CStatus != ERROR_SUCCESS && items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA)
                    continue;
                const wchar_t* name = items[i].szName;
                if (!name) continue;
                LUID luid{};
                unsigned eng = 0;
                if (!ParseLuidAndEngine(name, luid, eng)) continue;
                const double v = items[i].FmtValue.doubleValue;
                if (!(v >= 0.0 && v <= 1000.0)) continue;
                if (hasPri && luid.LowPart == priLuid.LowPart && luid.HighPart == priLuid.HighPart) {
                    priEngSum[eng] += v;
                    priSeen = true;
                }
                if (hasSec && luid.LowPart == secLuid.LowPart && luid.HighPart == secLuid.HighPart) {
                    secEngSum[eng] += v;
                    secSeen = true;
                }
            }
            if (priSeen) {
                double peak = 0.0;
                for (const auto& kv : priEngSum) peak = (std::max)(peak, kv.second);
                priPct = std::clamp(peak, 0.0, 100.0);
            }
            if (secSeen) {
                double peak = 0.0;
                for (const auto& kv : secEngSum) peak = (std::max)(peak, kv.second);
                secPct = std::clamp(peak, 0.0, 100.0);
            }
        };

        readPeak(copyCounter_, priOut.copyPct, secOut.copyPct);

        double pri3d = -1.0, sec3d = -1.0;
        double priComp = -1.0, secComp = -1.0;
        readPeak(gfx3dCounter_, pri3d, sec3d);
        readPeak(computeCounter_, priComp, secComp);
        if (pri3d >= 0.0 || priComp >= 0.0) priOut.fallbackUtilPct = (std::max)(pri3d, priComp);
        if (sec3d >= 0.0 || secComp >= 0.0) secOut.fallbackUtilPct = (std::max)(sec3d, secComp);
    }

    void Shutdown() {
        if (query_ && close_) close_(query_);
        query_ = nullptr;
        copyCounter_ = gfx3dCounter_ = computeCounter_ = nullptr;
        ready_ = false;
        if (mod_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
        }
    }

    ~PdhGpuEngineBackend() { Shutdown(); }

private:
    static bool ParseLuidAndEngine(const wchar_t* s, LUID& outLuid, unsigned& outEng) {
        // Expected substring: "_luid_0xHHHHHHHH_0xLLLLLLLL_phys_P_eng_E_"
        const wchar_t* p = wcsstr(s, L"luid_0x");
        if (!p) return false;
        p += 7;
        wchar_t* end1 = nullptr;
        unsigned long hi = wcstoul(p, &end1, 16);
        if (!end1 || wcsncmp(end1, L"_0x", 3) != 0) return false;
        wchar_t* end2 = nullptr;
        unsigned long lo = wcstoul(end1 + 3, &end2, 16);
        if (!end2) return false;
        outLuid.HighPart = static_cast<LONG>(hi);
        outLuid.LowPart = static_cast<DWORD>(lo);

        const wchar_t* e = wcsstr(end2, L"_eng_");
        if (!e) return false;
        wchar_t* end3 = nullptr;
        outEng = static_cast<unsigned>(wcstoul(e + 5, &end3, 10));
        return end3 != (e + 5);
    }

    HMODULE mod_ = nullptr;
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER copyCounter_ = nullptr;
    PDH_HCOUNTER gfx3dCounter_ = nullptr;
    PDH_HCOUNTER computeCounter_ = nullptr;
    bool attempted_ = false;
    bool ready_ = false;
    std::vector<uint8_t> buf_;
    pfn_open open_ = nullptr;
    pfn_add_en addEn_ = nullptr;
    pfn_collect collect_ = nullptr;
    pfn_get_arr getArr_ = nullptr;
    pfn_close close_ = nullptr;
};

} // namespace detail

class Sampler {
public:
    using MetricsFn = std::function<FrameMetrics()>;
    using LogFn = std::function<void(const char*)>;

    void ConfigureGpus(const GpuTarget& primary, const GpuTarget& secondary) {
        std::lock_guard<std::mutex> lk(mu_);
        primary_ = primary;
        secondary_ = secondary;
        gpuGeneration_.fetch_add(1, std::memory_order_release);
    }

    // Optional config file: xess_proxy.telemetry.txt
    //   "0" / "off" -> disabled
    //   "1" / "on"  -> enabled (default 1000ms)
    //   100..10000  -> enabled with custom sampling interval (ms)
    static void ReadConfigFile(const std::string& cfgPath, bool& outEnabled, unsigned& outPeriodMs) {
        outEnabled = true;
        outPeriodMs = 1000;
        FILE* f = nullptr;
        if (fopen_s(&f, cfgPath.c_str(), "rb") != 0 || !f) return;
        char buf[128]{};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        const char* p = buf;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (_strnicmp(p, "off", 3) == 0 || _strnicmp(p, "false", 5) == 0) {
            outEnabled = false;
            return;
        }
        if (_strnicmp(p, "on", 2) == 0 || _strnicmp(p, "true", 4) == 0) {
            outEnabled = true;
            return;
        }
        char* end = nullptr;
        long val = strtol(p, &end, 10);
        if (end != p) {
            if (val <= 0) {
                outEnabled = false;
            } else if (val == 1) {
                outEnabled = true;
                outPeriodMs = 1000;
            } else {
                outEnabled = true;
                outPeriodMs = static_cast<unsigned>(std::clamp<long>(val, 100, 10000));
            }
        }
    }

    void Start(const std::string& moduleDir, MetricsFn metricsFn, LogFn logFn) {
        std::lock_guard<std::mutex> lk(mu_);
        if (thread_) return;
        moduleDir_ = moduleDir;
        metricsFn_ = std::move(metricsFn);
        logFn_ = std::move(logFn);
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent_) return;
        thread_ = CreateThread(nullptr, 0, &Sampler::ThreadProc, this, 0, nullptr);
        if (thread_) {
            SetThreadPriority(thread_, THREAD_PRIORITY_BELOW_NORMAL);
        } else {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
    }

    void Stop() {
        HANDLE th = nullptr;
        HANDLE ev = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            th = thread_;
            ev = stopEvent_;
            thread_ = nullptr;
            stopEvent_ = nullptr;
        }
        if (ev) SetEvent(ev);
        if (th) {
            WaitForSingleObject(th, 2000);
            CloseHandle(th);
        }
        if (ev) CloseHandle(ev);
    }

    // Lock-free query for the latest sampled primary & secondary GPU core utilization (%).
    // Returns true if either GPU reached >= thresholdPct within the last 5 seconds.
    bool EitherGpuUtilAtLeast(double thresholdPct, double* outPri = nullptr, double* outSec = nullptr) const {
        const ULONGLONG tick = latestSampleTick_.load(std::memory_order_acquire);
        const ULONGLONG now = GetTickCount64();
        const bool fresh = (tick != 0 && now >= tick && (now - tick) <= 5000ULL);
        const double pri = fresh ? latestPrimaryUtilPct_.load(std::memory_order_relaxed) : -1.0;
        const double sec = fresh ? latestSecondaryUtilPct_.load(std::memory_order_relaxed) : -1.0;
        if (outPri) *outPri = pri;
        if (outSec) *outSec = sec;
        return fresh && ((pri >= thresholdPct) || (sec >= thresholdPct));
    }

    ~Sampler() { Stop(); }

private:
    static DWORD WINAPI ThreadProc(LPVOID param) {
        static_cast<Sampler*>(param)->Run();
        return 0;
    }

    void EmitLog(const char* msg) {
        LogFn fn;
        {
            std::lock_guard<std::mutex> lk(mu_);
            fn = logFn_;
        }
        if (fn && msg) fn(msg);
    }

    void Run() {
        bool cfgEnabled = true;
        unsigned periodMs = 1000;
        ReadConfigFile(moduleDir_ + "xess_proxy.telemetry.txt", cfgEnabled, periodMs);
        if (!cfgEnabled) {
            EmitLog("GPU-TELEM: 已按 xess_proxy.telemetry.txt 配置关闭遥测采样");
            return;
        }

        detail::NvmlBackend nvml;
        detail::AdlBackend adl;
        detail::PdhGpuEngineBackend pdh;

        bool pdhOk = pdh.Init();
        uint64_t boundGen = 0;
        GpuTarget pri{}, sec{};
        detail::NvmlBackend::nvmlDevice_t priNvml = nullptr, secNvml = nullptr;
        int priAdl = -1, secAdl = -1;

        FILE* csv = nullptr;
        const std::string csvPath = moduleDir_ + "2radeonnr_perf.csv";
        const ULONGLONG startTick = GetTickCount64();
        unsigned sampleIndex = 0;
        uint64_t csvBytes = 0;
        bool csvLimitReached = false;

        auto closeCsv = [&]() {
            if (csv) {
                fflush(csv);
                fclose(csv);
                csv = nullptr;
            }
        };

        auto ensureCsv = [&]() -> bool {
            if (csv) return true;
            if (csvLimitReached || fopen_s(&csv, csvPath.c_str(), "wb") != 0 || !csv) return false;
            static constexpr char kHeader[] =
                "time,uptime_s,in_fps,out_fps,out_ms,nr_eval_ms,"
                "primary_vendor,primary_pci,primary_util_pct,primary_copy_pct,primary_power_w,"
                "secondary_vendor,secondary_pci,secondary_util_pct,secondary_copy_pct,secondary_power_w\r\n";
            const size_t wrote = fwrite(kHeader, 1, sizeof(kHeader) - 1, csv);
            csvBytes = wrote;
            fflush(csv);
            return wrote == sizeof(kHeader) - 1;
        };

        while (WaitForSingleObject(stopEvent_, periodMs) == WAIT_TIMEOUT) {
            const uint64_t gen = gpuGeneration_.load(std::memory_order_acquire);
            if (gen != boundGen) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    pri = primary_;
                    sec = secondary_;
                }
                boundGen = gen;
                priNvml = secNvml = nullptr;
                priAdl = secAdl = -1;

                if ((pri.valid && pri.vendorId == 0x10de) || (sec.valid && sec.vendorId == 0x10de)) {
                    nvml.Init();
                    priNvml = nvml.FindDevice(pri);
                    secNvml = nvml.FindDevice(sec);
                }
                if ((pri.valid && pri.vendorId == 0x1002) || (sec.valid && sec.vendorId == 0x1002)) {
                    adl.Init();
                    priAdl = adl.FindAdapterIndex(pri);
                    secAdl = adl.FindAdapterIndex(sec);
                }
                char initMsg[320]{};
                sprintf_s(initMsg,
                    "GPU-TELEM: 遥测就绪 (%ums -> 2radeonnr_perf.csv) | Pri=%s(%s) nvml=%d adl=%d | Sec=%s(%s) nvml=%d adl=%d | PDH-Copy=%d",
                    periodMs,
                    pri.valid ? pri.VendorName() : "NONE", pri.PciString().c_str(), priNvml ? 1 : 0, priAdl >= 0 ? 1 : 0,
                    sec.valid ? sec.VendorName() : "NONE", sec.PciString().c_str(), secNvml ? 1 : 0, secAdl >= 0 ? 1 : 0,
                    pdhOk ? 1 : 0);
                EmitLog(initMsg);
            }

            if (!pri.valid && !sec.valid) continue;

            FrameMetrics fm{};
            {
                MetricsFn fn;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    fn = metricsFn_;
                }
                if (fn) fm = fn();
            }

            if (!fm.diagLogEnabled) {
                closeCsv();
                if (!fm.needUtilSampling) {
                    latestSampleTick_.store(0, std::memory_order_release);
                    continue;
                }
            }

            GpuSample priS{}, secS{};
            if (priNvml) nvml.Query(priNvml, priS);
            else if (priAdl >= 0) adl.Query(priAdl, priS);

            if (secNvml) nvml.Query(secNvml, secS);
            else if (secAdl >= 0) adl.Query(secAdl, secS);

            if (pdhOk) {
                detail::PdhGpuEngineBackend::LuidEngineUtil priPdh{}, secPdh{};
                pdh.Collect(pri.luid, pri.valid, priPdh, sec.luid, sec.valid, secPdh);
                priS.copyPct = priPdh.copyPct;
                secS.copyPct = secPdh.copyPct;
                if (priS.utilPct < 0.0 && priPdh.fallbackUtilPct >= 0.0) priS.utilPct = priPdh.fallbackUtilPct;
                if (secS.utilPct < 0.0 && secPdh.fallbackUtilPct >= 0.0) secS.utilPct = secPdh.fallbackUtilPct;
            }

            latestPrimaryUtilPct_.store(priS.utilPct, std::memory_order_relaxed);
            latestSecondaryUtilPct_.store(secS.utilPct, std::memory_order_relaxed);
            latestSampleTick_.store(GetTickCount64(), std::memory_order_release);

            if (!fm.diagLogEnabled) {
                continue;
            }

            SYSTEMTIME st{};
            GetLocalTime(&st);
            const double uptimeS = static_cast<double>(GetTickCount64() - startTick) / 1000.0;

            if (ensureCsv()) {
                char row[1024]{};
                const int rowLen = snprintf(row, sizeof(row),
                    "%02u:%02u:%02u.%03u,%.3f,%.2f,%.2f,%.3f,%.3f,"
                    "%s,%s,%.1f,%.1f,%.2f,"
                    "%s,%s,%.1f,%.1f,%.2f\r\n",
                    st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, uptimeS,
                    fm.inFps, fm.outFps, fm.outMs, fm.nrEvalMs,
                    pri.valid ? pri.VendorName() : "NONE", pri.PciString().c_str(),
                    priS.utilPct, priS.copyPct, priS.powerW,
                    sec.valid ? sec.VendorName() : "NONE", sec.PciString().c_str(),
                    secS.utilPct, secS.copyPct, secS.powerW);
                if (rowLen > 0 && static_cast<size_t>(rowLen) < sizeof(row)) {
                    constexpr uint64_t kCsvMaxBytes = 100ull * 1024ull * 1024ull;
                    if (csvBytes + static_cast<uint64_t>(rowLen) > kCsvMaxBytes) {
                        closeCsv();
                        csvLimitReached = true;
                        EmitLog("GPU-TELEM: 2radeonnr_perf.csv 已达 100MB 上限，本次运行停止写入");
                    } else {
                        const size_t wrote = fwrite(row, 1, static_cast<size_t>(rowLen), csv);
                        csvBytes += wrote;
                        if ((sampleIndex % 5) == 0) fflush(csv);
                    }
                }
            }

            // Every 5 samples (~5s at default 1000ms), emit a concise line to xess_proxy.log.
            if ((sampleIndex % 5) == 0) {
                char line[320]{};
                sprintf_s(line,
                    "GPU-TELEM: FPS %.1f->%.1f (%.1fms) NR=%.2fms | Pri(%s) util=%.0f%% copy=%.0f%% pwr=%.1fW | Sec(%s) util=%.0f%% copy=%.0f%% pwr=%.1fW",
                    fm.inFps, fm.outFps, fm.outMs, fm.nrEvalMs,
                    pri.valid ? pri.VendorName() : "-", priS.utilPct, priS.copyPct, priS.powerW,
                    sec.valid ? sec.VendorName() : "-", secS.utilPct, secS.copyPct, secS.powerW);
                EmitLog(line);
            }
            ++sampleIndex;
        }

        closeCsv();
    }

    std::mutex mu_;
    std::string moduleDir_;
    MetricsFn metricsFn_;
    LogFn logFn_;
    GpuTarget primary_{};
    GpuTarget secondary_{};
    std::atomic<uint64_t> gpuGeneration_{0};
    std::atomic<double> latestPrimaryUtilPct_{-1.0};
    std::atomic<double> latestSecondaryUtilPct_{-1.0};
    std::atomic<ULONGLONG> latestSampleTick_{0};
    HANDLE stopEvent_ = nullptr;
    HANDLE thread_ = nullptr;
};

inline Sampler& Global() {
    static Sampler s;
    return s;
}

} // namespace NrGpuTelemetry
