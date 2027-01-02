// libxess.dll 代理 v9 —— 方案 B：槽位队列 + 延迟呈现
//
// 目标：让整条链（NR + 上采样器）按 NR 的节奏跑，宁可变慢，也不丢帧、不错位。
//
// 每帧流程（K=4 槽位，延迟 3 帧）：
//   ① [CPU] 阻塞等待 slot[N-3] 的答案（无条件等待）
//   ② [CPU] Map 上一帧记录的降采样回读 → 喂 worker（对应 slot[N-1]）
//   ③ [GPU] 把本帧原始 pColor / MV / depth 拷进 slot[N]
//   ④ [GPU] 把 slot[N-1] 的 color 降采样到 1080p → 回读到缓冲
//   ⑤ [GPU] 把 slot[N-3] 的残差叠回它的原图 → g_pre → 写进 pColor
//   ⑥ 调真 XeSS，传入 slot[N-3] 的 MV/depth/jitter（关键：让上采样器看到自洽序列）
//
// 残差处理参考 AMDNR：限幅 0.2 / 边缘保护 0.6 / 输出平滑 0.8

#include <windows.h>
#include "nr_r3_trace.h"
#include "nr_hud_capture.h"
#include <dxgi1_6.h>
#include <dxcore.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <tlhelp32.h>
#include "imgui.h"
#include "backends/imgui_impl_dx12.h"
#include <wrl/client.h>
#include <dcomp.h>              // S1 镜像叠层：合成交换链 + DComp 视觉（不建独立窗口，不抢焦点）
#include <d3d11.h>              // 仅用于「D3D12 设备不能当 IDXGIDevice」时的降级路径
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3d11.lib")
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <array>
#include <condition_variable>
#include <chrono>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <bit>
#include <memory>
#include <tuple>
#include <type_traits>
#include <share.h>
#include <sys/stat.h>
#include "b_ui_trace.h"
#include "bform_xefg.h"
#include "bform_hud.h"
#include "nr_hudfix_d3d12.h"
#include "nr_hotkeys.h"
#include "nr_input_capture.h"
#include "nr_d3d12_direct_state.h"
#include "wm_probe_common.h"
#include "camera_filters/filter.h"
#include "camera_filters/histogram.h"
#include "camera_filters/perf_stats.h"
#include "camera_filters/preset_store.h"
#include "camera_filters/presets.h"
#include "camera_filters/settings.h"
#include "camera_filters/logg.h"
#include "camera_filters/version.h"
#include "camera_filters/d3d12_worker_filter.h"
#include "../third_party/optiscaler-plugin-sdk/optiscaler_plugin.h"
#include "nr_diag_log_writer.h"
#include "nr_menu_input_hook.h"

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::high_resolution_clock;

#ifdef TWO_RADEON_NR_VULKAN_WORKER
#include "vulkan/vulkan_xefg_guide_samples.h"
static ID3D12Device* g_vkExternalWorkerDevice = nullptr;
static std::atomic<bool> g_vkBVisible{false};
// Bit 0 is permission to present. Higher bits change on every permission transition.
static std::atomic<UINT64> g_vkBPresentGate{1};
static thread_local bool g_vkOnWorkerThread = false;
static UINT64 g_vkBLastPresentedGate = 0; // Worker-owned, or reset while paused.
static std::atomic<ULONGLONG> g_vkBLastFreshPresent{0};
static ULONGLONG g_vkBPresentRetryAfter = 0;
static ULONGLONG g_vkBNextPresentSample = 0;
static std::optional<UINT> g_vkBLastOccludedPresentCount;
static UINT64 g_vkBMenuFence = 0;
static bool VkStandaloneMenuDrawB(ID3D12GraphicsCommandList*, ID3D12Resource*);
static void VkStandaloneMenuResetB();
static LONG g_vkBLastPresentedModeEpoch = -1;
static std::atomic<UINT64> g_vkModeResetSeq{0}, g_vkModeResetAckSeq{0};
static std::atomic<UINT64> g_vkBComposeFence{0}, g_vkBPresented{0};
static bool g_vkNetResourcesValid = false; // Accessed by the Vulkan control path with the worker paused.
static HANDLE g_vkXferWaitEv = nullptr;
static HANDLE g_vkWakeEv = nullptr;
#endif
static std::atomic<int> g_vkMenuWheel{0};
static HMODULE g_self = nullptr, g_runtimeBaseMod = nullptr;
extern "C" void CoreSetRuntimeBaseModule(HMODULE mod) { g_runtimeBaseMod = mod; }
static volatile bool g_nrOn = false;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
static TwoRadeonNrHotkeyState g_hotkeys{true};
#else
static TwoRadeonNrHotkeyState g_hotkeys{false};
#endif
static bool g_disabled = false;
// （SRV 槽位映射见 K 声明之后的 kSrv* 常量）
static ComPtr<ID3D12Resource> g_ansLocal;      // S5-4：本地中转 buffer（跨卡 buffer 不能建 SRV）
static inline UINT64 AnsBytes();             // 随 kNetW × kNetH 动态计算
static volatile bool g_useGpuResid = true;   // S5-5：残差改用 GPU 计算（读本地中转 buffer）
static ComPtr<ID3D12Heap> g_xHeapIn, g_xHeapOut, g_xHeapInW, g_xHeapOutW;
static ComPtr<ID3D12Resource> g_xBufIn, g_xBufOut, g_xBufInW, g_xBufOutW;
// NGX backend only: motion-vector & depth cross-card channels (1080p = 8.3MB each). Built only when backend=ngx.
static ComPtr<ID3D12Heap> g_xHeapVel, g_xHeapVelW;
static ComPtr<ID3D12Resource> g_xBufVel, g_xBufVelW;
static ComPtr<ID3D12Heap> g_xHeapDep, g_xHeapDepW;
static ComPtr<ID3D12Resource> g_xBufDep, g_xBufDepW;
static std::atomic<bool> g_depthInverted{true};
static ComPtr<ID3D12Fence> g_xFence;
static ComPtr<ID3D12Fence> g_xFenceW;
static bool g_xOk = false;
static volatile bool g_xWrite = true;
static volatile bool g_xRead  = true;
static bool g_cpuIn = false;   // xess_proxy.cpuin.txt=1 → 强制 CPU 回读路径    // R4：worker 从共享 buffer 读输入    // R3：游戏侧是否写共享 buffer
static ComPtr<ID3D12Resource> g_xHdrUp;  // 头部上传缓冲
static const UINT64 XHDR = 512;

static std::atomic<bool> g_menuOpen{false};
static long g_cntCompose = 0, g_cntSkip = 0, g_cntMiss = 0;   // 速率统计用
static volatile int g_frameNow = 0;           // 当前帧号（超分节点写，Present 钩子读）
static void EnsurePresentHook();
static ID3D12Resource* PresentGrabQuery(int* frameOut, int* w, int* h, int* fmt);
static HRESULT STDMETHODCALLTYPE Detour_Present(IDXGISwapChain* self, UINT sync, UINT flags);
static HRESULT STDMETHODCALLTYPE Detour_Present1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp);
static inline long long QpcNow() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
// ★ 底图行探针：把"合成用的底图"的中间那一行拷到回读缓冲，下一帧在 CPU 上判黑条位置
static ComPtr<ID3D12Resource> g_rowRb;      // 1920x1 FP16 回读
static UINT g_rowW = 0;   // 底图行探针本次实际读取的像素宽度
static int  g_rowPendingSlot = -1;          // 有待读的槽号（-1 = 无）
static int  g_rowPendingFrame = -1;
static long g_cntPaint = 0, g_cntPaintSkip = 0, g_cntPaintNoUav = 0, g_cntPaintNoPso = 0;   // 跑马灯涂标计数   // 菜单是否打开（提前声明，供 IAT hook 使用）
static volatile float g_uiScale = 1.0f;          // 菜单界面缩放（0.6~2.5）
static volatile float g_transfer = 1.0f;          // 官方细节强度 0..1（+64）
static volatile float g_colorStr = 1.0f;          // 官方色彩强度 0..1（+68）
static volatile bool  g_dejitter = false;      // NR 输入去抖动（用该帧 jitter 反向偏移降采样）
static volatile float g_dejitterSign = 1.0f;   // 符号：+1 或 -1，试错用
static volatile float g_curJitX = 0.0f, g_curJitY = 0.0f;   // 本帧 jitter（像素）
static volatile float g_jitterScale = 0.5f;   // 实测 0.5 为闪/锐度折中点（1.0 抖、0 太软）   // XeSS jitter 缩放（实验：0=不抖，稳定但无时域增益）
static volatile int   g_debugView = 0;            // 0=正常 1=代理 2=纯网络 3=差异x20 4=着色
static volatile bool  g_bypass = false;           // 直出运行时输出（配合 debug_view 使用）

static std::mutex g_logMtx;   // ★ Log 可能被多个线程（渲染/Present/worker）调用
static volatile LONG g_diagLogOn = 1;   // 默认开启诊断日志；0=关闭写盘（菜单一键 / xess_proxy.log.txt / saved.ini）
extern "C" int CoreDiagLogEnabled() { return g_diagLogOn ? 1 : 0; }

static constexpr size_t kLogMaxBytes         = 100u * 1024u * 1024u;
static constexpr size_t kLogCompactThreshold = 98u * 1024u * 1024u;
static constexpr size_t kLogHeadKeep         = 64u * 1024u;
static constexpr size_t kLogTailKeep         = 50u * 1024u * 1024u;
static NrDiagLogWriter  g_logWriter(kLogMaxBytes, kLogCompactThreshold, kLogHeadKeep, kLogTailKeep);
static std::string      g_logPath;
static FILETIME         g_logCfgFt           = {};
static bool             g_logCfgHasFile      = false;

static std::string ModuleDir();

static void OpenLogLocked(bool appendMode) {
    if (g_logPath.empty()) g_logPath = ModuleDir() + "xess_proxy.log";
    g_logWriter.Open(g_logPath, appendMode);
}

static void Log(const char* fmt, ...) {
    if (!g_diagLogOn) return;
    char local[4096];
    va_list ap;
    va_start(ap, fmt);
    const int needed = vsnprintf(local, sizeof(local), fmt, ap);
    va_end(ap);
    if (needed < 0) return;
    std::string line;
    const char* text = local;
    if ((size_t)needed >= sizeof(local)) {
        line.resize((size_t)needed + 1);
        va_start(ap, fmt);
        vsnprintf(line.data(), line.size(), fmt, ap);
        va_end(ap);
        text = line.c_str();
    }
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_diagLogOn) return;
    if (g_logWriter.Stopped()) return;
    if (!g_logWriter.Opened()) OpenLogLocked(true);
    if (needed == 0) return;
    if ((size_t)needed < sizeof(local)) {
        local[needed] = '\n';
    } else {
        line[needed] = '\n';
    }
    g_logWriter.Write(text, (size_t)needed + 1);
}

// BTRACE1 的发射者只有启动时的 SESSION 和之后的 HotkeyThread。
// 每批最多 BATCH 条轨迹加 STATS / LOSS；先无锁攒批，和普通日志只在一次写入时串行。
static char g_btLogBatch[(BTRACE1_FLUSH_BATCH + 2) * BTRACE1_REC_MAX];
static size_t g_btLogUsed = 0;
static void FlushBtLogBatch() {
    if (!g_diagLogOn) { g_btLogUsed = 0; return; }
    if (!g_btLogUsed) return;
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (g_diagLogOn && !g_logWriter.Stopped()) {
        if (!g_logWriter.Opened()) OpenLogLocked(true);
        g_logWriter.Write(g_btLogBatch, g_btLogUsed);
    }
    g_btLogUsed = 0;
}
static void StageBtLogLine(const char* line) {
    if (!g_diagLogOn) return;
    const size_t bytes = strlen(line);
    if (bytes >= sizeof(g_btLogBatch)) { FlushBtLogBatch(); Log("%s", line); return; }
    if (bytes + 1 > sizeof(g_btLogBatch) - g_btLogUsed) FlushBtLogBatch();
    memcpy(g_btLogBatch + g_btLogUsed, line, bytes);
    g_btLogUsed += bytes;
    g_btLogBatch[g_btLogUsed++] = '\n';
}
static std::string NormalizeStorageDir(std::string dir) {
    if (dir.size() > 11) {
        const char* tail = dir.c_str() + (dir.size() - 11);
        if (_stricmp(tail, "\\_storage_\\") == 0 || _stricmp(tail, "/_storage_/") == 0 ||
            _stricmp(tail, "\\_storage_/") == 0 || _stricmp(tail, "/_storage_\\") == 0) {
            dir.resize(dir.size() - 10);
        }
    }
    return dir;
}
static std::string ModuleDir() {
    char p[MAX_PATH] = { 0 };
#ifdef TWO_RADEON_NR_ASI_BUILD
    HMODULE dirMod = g_runtimeBaseMod;
#else
    HMODULE dirMod = g_self;
#endif
    DWORD n = GetModuleFileNameA(dirMod, p, MAX_PATH);
    if (!n) return std::string();
    std::string s(p); size_t q = s.find_last_of("\\/");
    return (q == std::string::npos) ? std::string() : NormalizeStorageDir(s.substr(0, q + 1));
}
static bool ReadDiagFlagFile(const std::string& path, bool& outOn, FILETIME& outFt) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    outFt = fad.ftLastWriteTime;
    FILE* f = _fsopen(path.c_str(), "rb", _SH_DENYNO);
    if (!f) return false;
    char buf[64] = { 0 };
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    unsigned char* u = (unsigned char*)buf;
    if (n >= 3 && u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) u += 3;
    while (*u == ' ' || *u == '\t' || *u == '\r' || *u == '\n') ++u;
    outOn = (*u != '\0') && (atoi((const char*)u) != 0 ||
                             _strnicmp((const char*)u, "on", 2) == 0 ||
                             _strnicmp((const char*)u, "true", 4) == 0);
    return true;
}

static void WriteDiagFlagFile(bool on) {
    std::string path = ModuleDir() + "xess_proxy.log.txt";
    FILE* f = _fsopen(path.c_str(), "w", _SH_DENYNO);
    if (f) {
        fprintf(f, "%d\n", on ? 1 : 0);
        fclose(f);
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) {
        g_logCfgFt = fad.ftLastWriteTime;
        g_logCfgHasFile = true;
    }
}

static bool ReadSavedIniDiagFlag(bool& outOn, FILETIME& outFt) {
    std::string path = ModuleDir() + "xess_proxy.saved.ini";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    outFt = fad.ftLastWriteTime;
    FILE* f = _fsopen(path.c_str(), "rb", _SH_DENYNO);
    if (!f) return false;
    char line[256];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* k = line;
        while (*k == ' ' || *k == '\t') ++k;
        if (!strcmp(k, "diag_log")) {
            outOn = (atoi(eq + 1) != 0);
            found = true;
        }
    }
    fclose(f);
    return found;
}

static void SetDiagLogEnabled(bool on, bool persistFlagFile, const char* reason, bool freshTruncate = false) {
    const bool prev = (g_diagLogOn != 0);
    if (persistFlagFile) WriteDiagFlagFile(on);
    if (on) {
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            InterlockedExchange(&g_diagLogOn, 1L);
            OpenLogLocked(!freshTruncate);
        }
        if (!prev || freshTruncate) {
            Log("=== 诊断日志已开启（%s · 体积上限 100MB）===", reason ? reason : "manual");
        }
    } else {
        if (prev) Log("=== 诊断日志已关闭（%s）===", reason ? reason : "manual");
        InterlockedExchange(&g_diagLogOn, 0L);
        std::lock_guard<std::mutex> lk(g_logMtx);
        g_btLogUsed = 0;
        g_logWriter.Close();
    }
}

static void DiagLogInit() {
    std::string cfgPath = ModuleDir() + "xess_proxy.log.txt";
    bool cfgOn = false, iniOn = false;
    FILETIME cfgFt{}, iniFt{};
    const bool hasCfg = ReadDiagFlagFile(cfgPath, cfgOn, cfgFt);
    const bool hasIni = ReadSavedIniDiagFlag(iniOn, iniFt);
    if (hasCfg) { g_logCfgFt = cfgFt; g_logCfgHasFile = true; }

    bool startOn = true;
    const char* src = "默认开启";
    if (hasCfg && hasIni) {
        if (CompareFileTime(&iniFt, &cfgFt) > 0) { startOn = iniOn; src = "xess_proxy.saved.ini"; }
        else { startOn = cfgOn; src = "xess_proxy.log.txt"; }
    } else if (hasCfg) {
        startOn = cfgOn; src = "xess_proxy.log.txt";
    } else if (hasIni) {
        startOn = iniOn; src = "xess_proxy.saved.ini";
    }
    SetDiagLogEnabled(startOn, false, src, true /*freshTruncate*/);
}

static void DiagLogPollConfig() {
    static ULONGLONG lastPoll = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastPoll < 1000) return;
    lastPoll = now;

    std::string cfgPath = ModuleDir() + "xess_proxy.log.txt";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(cfgPath.c_str(), GetFileExInfoStandard, &fad)) {
        g_logCfgHasFile = false;
        return;
    }
    if (!g_logCfgHasFile || CompareFileTime(&fad.ftLastWriteTime, &g_logCfgFt) != 0) {
        bool wantOn = false;
        FILETIME ft{};
        if (ReadDiagFlagFile(cfgPath, wantOn, ft)) {
            g_logCfgFt = ft;
            g_logCfgHasFile = true;
            if (wantOn != (g_diagLogOn != 0)) {
                SetDiagLogEnabled(wantOn, false, "xess_proxy.log.txt 热重载");
            }
        }
    }
}

// ============ dlssnr-amd.ini 的 [Preprocess] 读写 ============
//   ★ 实测 2026-10-31：核心会监视 dlssnr-amd.ini，外部改写后约 1 秒内热生效，日志打
//     [nr] preprocess on: exposure auto, ExposureBias +0.00 EV, curve aces, contrast 1.00, saturation 1.20
//     ⇒ 菜单只需要"把键写进文件"，不用通知核心、不用重建网络。
//   ★ 这条是 NGX 后端下【唯一】能动到画面的参数面（风格组在 OptiScaler 路由上不可控，已实测）。
static bool IniReadAll(const std::string& path, std::string& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return false; }
    out.assign((size_t)n, '\0');
    size_t got = n ? fread(&out[0], 1, (size_t)n, f) : 0;
    fclose(f);
    out.resize(got);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF)
        out.erase(0, 3);
    return true;
}
static std::string IniTrim(std::string s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}
static bool IniGetValue(const std::string& text, const char* section, const char* key, std::string& val) {
    std::string want = std::string("[") + section + "]";
    bool inSec = false;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = IniTrim(text.substr(pos, (nl == std::string::npos ? text.size() : nl) - pos));
        if (!line.empty() && line[0] == '[') {
            inSec = (_stricmp(line.c_str(), want.c_str()) == 0);
        } else if (inSec && !line.empty() && line[0] != ';') {
            size_t eq = line.find('=');
            if (eq != std::string::npos && _stricmp(IniTrim(line.substr(0, eq)).c_str(), key) == 0) {
                val = IniTrim(line.substr(eq + 1));
                return true;
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return false;
}
// 改写 [section] 里的 key；返回是否写成功（写盘用临时文件 + 原子替换，避免核心读到半个文件）
static bool IniSetValue(const char* section, const char* key, const std::string& val) {
    const std::string path = ModuleDir() + "dlssnr-amd.ini";
    std::string text;
    if (!IniReadAll(path, text)) { Log("菜单(PP): 读不到 dlssnr-amd.ini"); return false; }
    std::string want = std::string("[") + section + "]";
    // 拆行（保留原行内容，不改动别的键与注释）
    std::vector<std::string> lines; std::string eol = "\r\n";
    {
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t nl = text.find('\n', pos);
            std::string line;
            if (nl == std::string::npos) { line = text.substr(pos); pos = text.size() + 1; }
            else { line = text.substr(pos, nl - pos); pos = nl + 1; }
            if (!line.empty() && line.back() == '\r') { line.pop_back(); }
            lines.push_back(line);
            if (nl == std::string::npos) break;
        }
        if (lines.size() >= 2 && lines.back().empty()) lines.pop_back();
    }
    int secIdx = -1, secEnd = (int)lines.size();
    for (int i = 0; i < (int)lines.size(); ++i) {
        std::string t = IniTrim(lines[i]);
        if (!t.empty() && t[0] == '[') {
            if (secIdx >= 0) { secEnd = i; break; }
            if (_stricmp(t.c_str(), want.c_str()) == 0) secIdx = i;
        }
    }
    if (secIdx < 0) {
        lines.push_back({});
        secIdx = static_cast<int>(lines.size());
        lines.push_back(want);
        secEnd = static_cast<int>(lines.size());
    }
    int hit = -1;
    for (int i = secIdx + 1; i < secEnd; ++i) {
        std::string t = IniTrim(lines[i]);
        if (t.empty() || t[0] == ';') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        if (_stricmp(IniTrim(t.substr(0, eq)).c_str(), key) == 0) { hit = i; break; }
    }
    std::string newLine = std::string(key) + " = " + val;
    if (hit >= 0) lines[hit] = newLine;
    else lines.insert(lines.begin() + secEnd, newLine);
    std::string out;
    out.reserve(text.size() + 64);
    for (size_t i = 0; i < lines.size(); ++i) { out += lines[i]; out += eol; }
    std::string tmp = path + ".tmp-menu";
    FILE* f = nullptr;
    if (fopen_s(&f, tmp.c_str(), "wb") != 0 || !f) { Log("菜单(PP): 写临时文件失败"); return false; }
    const bool written = fwrite(out.data(), 1, out.size(), f) == out.size();
    const int closed = fclose(f);
    if (!written || closed != 0) {
        DeleteFileA(tmp.c_str());
        Log("菜单: 写入 dlssnr-amd.ini 失败");
        return false;
    }
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(tmp.c_str());
        Log("菜单(PP): 替换 dlssnr-amd.ini 失败 err=%lu", GetLastError());
        return false;
    }
    return true;
}

static bool  g_ppOn = false;
static bool  g_ppInverse = false;
static int   g_ppExpMode = 1;       // 0 off / 1 auto / 2 fixed
static float g_ppBias = 0.0f;
static int   g_ppCurve = 6;         // 0 none /1 neutral /2 reinhard /3 filmic /4 gt /5 aces /6 agx
static float g_ppContrast = 1.0f;
static float g_ppSat = 1.0f;
static bool  g_ppLoaded = false;
static const char* kPpExpName[3] = { "off", "auto", "fixed" };
static const char* kPpCurveName[7] = { "none", "neutral", "reinhard", "filmic", "gt", "aces", "agx" };

static void LoadPreprocessFromIni() {
    g_ppLoaded = true;
    std::string t, v;
    if (!IniReadAll(ModuleDir() + "dlssnr-amd.ini", t)) return;
    if (IniGetValue(t, "Preprocess", "Enabled", v)) g_ppOn = (v == "1");
    if (IniGetValue(t, "Preprocess", "Inverse", v)) g_ppInverse = (v == "1");
    if (IniGetValue(t, "Preprocess", "Exposure", v)) {
        g_ppExpMode = 1;
        for (int i = 0; i < 3; ++i) if (_stricmp(v.c_str(), kPpExpName[i]) == 0) g_ppExpMode = i;
    }
    if (IniGetValue(t, "Preprocess", "ExposureBias", v)) g_ppBias = (float)atof(v.c_str());
    if (IniGetValue(t, "Preprocess", "Curve", v)) {
        g_ppCurve = 3;
        for (int i = 0; i < 7; ++i) if (_stricmp(v.c_str(), kPpCurveName[i]) == 0) g_ppCurve = i;
    }
    if (IniGetValue(t, "Preprocess", "Contrast", v)) g_ppContrast = (float)atof(v.c_str());
    if (IniGetValue(t, "Preprocess", "Saturation", v)) g_ppSat = (float)atof(v.c_str());
}
static void EnsurePreprocessLoadedFromIni() {
    if (!g_ppLoaded) LoadPreprocessFromIni();
}
static bool PpWillModify() {
    EnsurePreprocessLoadedFromIni();
    if (!g_ppOn) return false;
    const float gain = (g_ppExpMode == 0) ? 1.0f : exp2f((float)g_ppBias);
    return (fabsf(gain - 1.0f) > 1e-4f) || (g_ppCurve != 0) ||
           (fabsf(g_ppContrast - 1.0f) > 1e-4f) || (fabsf(g_ppSat - 1.0f) > 1e-4f);
}
static void SavePreprocessToIni() {
    char buf[32];
    const int em = (g_ppExpMode >= 0 && g_ppExpMode < 3) ? g_ppExpMode : 1;
    const int cv = (g_ppCurve >= 0 && g_ppCurve < 7) ? g_ppCurve : 3;
    IniSetValue("Preprocess", "Enabled", g_ppOn ? "1" : "0");
    IniSetValue("Preprocess", "Inverse", g_ppInverse ? "1" : "0");
    IniSetValue("Preprocess", "Exposure", kPpExpName[em]);
    snprintf(buf, sizeof(buf), "%.2f", g_ppBias);
    IniSetValue("Preprocess", "ExposureBias", buf);
    IniSetValue("Preprocess", "Curve", kPpCurveName[cv]);
    snprintf(buf, sizeof(buf), "%.2f", g_ppContrast);
    IniSetValue("Preprocess", "Contrast", buf);
    snprintf(buf, sizeof(buf), "%.2f", g_ppSat);
    IniSetValue("Preprocess", "Saturation", buf);
}

static UINT kNetW = 1920, kNetH = 1080;
static inline UINT64 AnsBytes() { return (UINT64)kNetW * (UINT64)kNetH * 4ull; }
static volatile int  g_nrScaleMode = 0;      // 0=1080p, 1=50%, 2=67%, 3=75%, 4=100%, 5=720p, 6=900p, 7=1440p, 8=4K(2160p)
static std::atomic<bool> g_netRebuilding{false};
static void ComputeNetDims(int mode, UINT refW, UINT refH, UINT& outW, UINT& outH) {
    switch (mode) {
    case 5: outW = 1280; outH = 720; return;
    case 6: outW = 1600; outH = 900; return;
    case 7: outW = 2560; outH = 1440; return;
    case 8: outW = 3840; outH = 2160; return;
    case 1: case 2: case 3: case 4: {
        if (refW < 320 || refH < 180) { refW = 1920; refH = 1080; }
        static const float kPct[4] = { 0.50f, 0.6667f, 0.75f, 1.00f };
        float sc = kPct[mode - 1];
        UINT rw = (UINT)lroundf((float)refW * sc);
        UINT rh = (UINT)lroundf((float)refH * sc);
        rw = ((rw + 32u) / 64u) * 64u;
        rh = ((rh + 4u) / 8u) * 8u;
        if (rw < 640u)  rw = 640u;  if (rw > 3840u) rw = 3840u;
        if (rh < 360u)  rh = 360u;  if (rh > 2160u) rh = 2160u;
        outW = rw; outH = rh; return;
    }
    default: outW = 1920; outH = 1080; return;
    }
}
// FP16 → float（底图行探针用）
static inline float HalfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    if (e == 0) return (m == 0) ? 0.0f : ((s ? -1.0f : 1.0f) * ((float)m / 1024.0f) * powf(2.0f, -14.0f));
    if (e == 31) return m ? 0.0f : (s ? -1e30f : 1e30f);
    float v = (1.0f + (float)m / 1024.0f) * powf(2.0f, (float)e - 15.0f);
    return s ? -v : v;
}

#include "f9_frame_identity.h"

static const int  K = 6;                       // 槽位数（与 RE2 完全一致）
// 呈现延迟固定 3、喂帧滞后固定 2 —— 这两个不是"可调参数"，是结构事实：
//   · 降采样在帧 N 录制、结果要帧 N+1 才能从回读缓冲读出 ⇒ 能拿到的最新小图永远是第 N-2 帧的
//     （实测把滞后写成 1 只是标签改错：内容仍是 N-2、答案被写进 N-1 ⇒ 错位，而等待均值照样 0.8ms）
//   · 再由 kDelay ≥ 滞后+1 且 kDelay ≤ K-1（K=4）⇒ kDelay 只能是 3
// 要余量（kDelay − 滞后）> 1 必须先加槽位（主文档 §56）
// ---- SRV/UAV 槽位映射：全部按 K 算，禁止写死（K>4 时旧版会撞车）----
// 颜色 [0,K) / 残差 K / netS K+1 / pre K+2 / smooth K+3 / MV [K+4,2K+3) / fed [2K+4,3K+3) / 答案 3K+4
static const UINT kSrvRes     = (UINT)K;
static const UINT kSrvNetS    = (UINT)K + 1;
static const UINT kSrvPre     = (UINT)K + 2;
static const UINT kSrvSmooth  = (UINT)K + 3;
static const UINT kSrvMvBase  = (UINT)K + 4;
static const UINT kSrvFed     = 2u * (UINT)K + 4u;
static const UINT kSrvAns     = 3u * (UINT)K + 4u;
static const UINT kSrvCount   = 3u * (UINT)K + 5u;
// ---- 路线 B / B1：残差改在 4K 上叠加 ----
//   kSrvOutp    : outp 的 SRV（旧 B 形态格式转换输入）
static const UINT kSrvOutp    = kSrvCount;
static const UINT kSrvMvCur   = kSrvCount + 3u;    // 当前帧原始 MV 的 SRV（打包用）
static const UINT kSrvMvPacked= kSrvCount + 4u;    // 打包后的 MV（1080p RG16F）UAV
static const UINT kSrvCount2  = kSrvCount + 5u;
static const UINT kSrvOutp8   = kSrvCount2;        // 4K 后置：8bit 转换目标（UAV）
static const UINT kSrvCount3  = kSrvCount2 + 1u;
static const UINT kSrvOutp8b  = kSrvCount3;        // 第二缓冲的 UAV（双缓冲必须各一个描述符）
static const UINT kSrvCount4  = kSrvCount3 + 1u;
// 跑马灯：涂标记用的临时 UAV 槽（每帧把当前槽位底图挂上去，用完即弃）
static const UINT kSrvMark    = kSrvCount4;
static const UINT kSrvBbSrc0  = kSrvCount4 + 1u;   // C4-S3: T_src[0] SRV（28/10 转换源）
static const UINT kSrvBbSrc1  = kSrvCount4 + 2u;   // C4-S3: T_src[1] SRV（双缓冲）
static const UINT kSrvBbSrc2  = kSrvCount4 + 3u;   // 2026-11-13 c4srv：第 3 个 T_src SRV（与 C4 三套 allocator/list 一一对应，按套号 ai 索引）
static const UINT kSrvOutp8c  = kSrvCount4 + 4u;   // 2026-11-14 c4outp3：第 3 个 outp8 UAV（三套 C4 allocator 对齐）
static const UINT kSrvA2Mv      = kSrvCount4 + 5u;   // dedicated A2 MV scratch, never B/mvpair
static const UINT kSrvDepCur    = kSrvCount4 + 6u;   // current frame depth SRV
static const UINT kSrvDepPacked = kSrvCount4 + 7u;   // packed depth (kNetW x kNetH R32F) UAV
static const UINT kSrvA2Dep     = kSrvCount4 + 8u;   // dedicated A2 depth scratch UAV
static const UINT kSrvRrGuides  = kSrvA2Dep + 1u;     // four descriptors per Present command list
static const UINT kSrvBbHudBase = kSrvRrGuides + 3u * 4u; // 3 dedicated Hudless SRV slots (1 per C4 ai, never clobbering C4BbSrcSlot)
static constexpr UINT kGuideSrvRingCount = 4u;
static const UINT kSrvMvCurRing  = kSrvBbHudBase + 3u;                   // 4 rotating MV SRV slots (no GPU descriptor race on MV rotation)
static const UINT kSrvDepCurRing = kSrvMvCurRing + kGuideSrvRingCount;   // 4 rotating Depth SRV slots (no GPU descriptor race on Depth rotation)
#include <memory>
#include "adapter_frame_desc.h"
#include "nr_c4_color_reuse.h"
#include "nr_target_probe_dedup.h"

// ---------------- backend select: NGX feature 18 ----------------
// Only when xess_proxy.backend.txt says "ngx". Missing file or anything else = today's behaviour.
// The backend itself lives in ngx_f18_backend.cpp (load + hand over textures + Evaluate).
#include "nr_backend_config.h"
#include "nr_core_extensions.h"
#include "nr_multilayer_inspect.h"
extern "C" void NgxNativeControls(float,unsigned,float,float,float,bool);
extern "C" bool NgxBackendLoad(ID3D12Device* dev, bool amdRender);
extern "C" bool NgxBackendWorkerDirect();
extern "C" void NgxBackendBindWorker(ID3D12CommandQueue*, ID3D12GraphicsCommandList*);
extern "C" void NgxNvWillSubmit(ID3D12Fence*,UINT64);
extern "C" void NgxNvNativeSize(unsigned,unsigned);
extern "C" void NgxBackendListOpened(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*);
extern "C" void NgxBackendSubmitted(ID3D12CommandQueue*, ID3D12GraphicsCommandList*);
extern "C" bool NgxBackendEnsure(ID3D12GraphicsCommandList* cl, unsigned w, unsigned h,
                                 DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM, unsigned slotCount = 1u);
extern "C" bool NgxBackendEval(ID3D12GraphicsCommandList* cl, ID3D12Resource* color, ID3D12Resource* mv,
                               ID3D12Resource* depth, unsigned w, unsigned h, bool reset,
                               bool depthInverted, float mvScaleX, float mvScaleY, unsigned slotIndex,
                               const NrProcessing::Frame* processing,
                               const NrProcessing::HdrPayload* hdr = nullptr);
extern "C" void NgxBackendSetControls(float intensity, unsigned style, float localTone,
                                      float localStruct, float skinStruct, unsigned useAutoMask);
extern "C" void NgxBackendSetNeutralOverride(bool neutral);
extern "C" void* NgxBackendOutput();
extern "C" DXGI_FORMAT NgxBackendFormat();
extern "C" bool  NgxBackendActive();
#include "fast_passes.h"
static std::mutex g_processingMutex;
static NrProcessing::Profile g_processing;
static std::atomic<unsigned> g_processingLive{0};
static constexpr unsigned kProcessingHdr = 4u;
static constexpr unsigned kProcessingRunning = 8u;

static NrProcessing::Profile CurrentProcessing() {
    std::lock_guard<std::mutex> lock(g_processingMutex);
    return g_processing;
}

static void SetProcessing(const NrProcessing::Profile& value) {
    std::lock_guard<std::mutex> lock(g_processingMutex);
    g_processing = value;
}
static std::atomic<bool> g_nrPreHistory{true}, g_nrNewNoise{true};
static std::atomic<float> g_nrPostHistory{1.0f};
static std::atomic<float> g_nrMvMultiplierX{1.0f}, g_nrMvMultiplierY{1.0f};
static std::atomic<int> g_nrDepthMode{0};  // Game flags, normal Z, reversed Z.
static std::atomic<bool> g_nrRequireBMotion{false};
#include "nr_network_menu.h"
static FastPasses::Engine g_fastEngine;
static bool  g_fastOn           = false;
static int   g_fastMethod       = 0;      // 0=Interleaved, 1=Extrapolation, 2=Feedback, 3=Hybrid, 4=Edit strength
static int   g_fastIlPasses     = 3;
static std::atomic<bool> g_fastIlDepthDisocclusion{true};
static std::atomic<int> g_fastIlPreset{1};
static std::atomic<int> g_detailStability{1};
static std::atomic<float> g_detailStabAlpha{0.15f};
struct FastMethodTuning {
    float passes = 3.0f, fine = 1.0f;
    bool haloLimit = false;
};
static std::mutex g_fastTuningMutex;
static std::array<FastMethodTuning, 3> g_fastTuning{};
static size_t FastMethodIndex(int method) {
    return static_cast<size_t>(std::clamp(method - FastPasses::kExtrapolation, 0, 2));
}
static FastMethodTuning ReadFastTuning(int method) {
    const std::lock_guard lock(g_fastTuningMutex);
    return g_fastTuning[FastMethodIndex(method)];
}
static void WriteFastTuning(int method, const FastMethodTuning& tuning) {
    const std::lock_guard lock(g_fastTuningMutex);
    g_fastTuning[FastMethodIndex(method)] = tuning;
}
static float g_fastEditStrength = 2.0f;
static int   g_fastEffMethod    = -1;
static bool  g_fastNeutralLive  = false;
static constexpr bool g_backendNgx = true;
static std::atomic<bool> g_keepBOverlayUnfocused{false};
static bool           g_r28CfgExplicit = false;
static bool           g_queueHookCfgExplicitOff = false;
static std::atomic<bool> g_c4HandoffSeen{false};
// ---------------- worker ----------------
enum NgxBatch { NgxEval, NgxReadback, NgxCompose, NgxBatchCount };
static UINT g_outW = 0, g_outH = 0;
static constexpr DWORD kWorkerWaitMs = 300;
struct Worker {
    std::thread th; std::mutex m; std::condition_variable cv; std::condition_variable cvOut;
    std::condition_variable pausedCv;
    bool pauseReq = false, pausedAck = false, exited = false;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    bool overlayUpdate = false;
#endif
    std::vector<uint8_t> inBuf, outBuf;
    bool hasIn = false, hasOut = false, quit = false;
    int inIndex = -1, outIndex = -1;
    int inFrame = -1;
    int f9Dispatch = -1;
    std::atomic<int> processed{0};  // Successful NGX submissions.
    double lastMs = 0;
    ULONGLONG lastEvalDoneTick = 0;
    bool forceHistoryReset = false;
    ComPtr<ID3D12Device> dev; ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12GraphicsCommandList> cl;
    struct NgxSubmission {
        ComPtr<ID3D12CommandAllocator> al;
        ComPtr<ID3D12GraphicsCommandList> cl;
        UINT64 lastFv = 0;
    } ngx[NgxBatchCount];
    HANDLE waitEvent = nullptr;
    UINT64 waitEventFv = 0;  // A timeout does not cancel SetEventOnCompletion's registration.
    ~Worker() {
        quit = true;
        if (th.joinable()) th.detach();
        if (waitEvent) { CloseHandle(waitEvent); waitEvent = nullptr; }
    }
    ComPtr<ID3D12Fence> fe; UINT64 fv = 0;
    ComPtr<ID3D12Fence> xferFe;   // 跨卡共享围栏
    ComPtr<ID3D12Resource> color, colorFp16, colorPq, up, rb, rbPriv;
    ComPtr<ID3D12Resource> vel;      // NGX only: network-res RG16F motion vectors
    ComPtr<ID3D12Resource> depth;    // NGX only: network-res R32F depth
    ComPtr<ID3D12Resource> exposure; // NGX only: 1x1 R32F game exposure
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}, fpPriv{};
    UINT64 bytes = 0, bytesPriv = 0;
    void* upPtr = nullptr;
    bool ok = false;
    D3D12_RESOURCE_STATES ngxColState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES ngxColFp16State = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES ngxColPqState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES ngxMvState  = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES ngxDepState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES ngxExpState = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> bMvZeroUp;
    UINT ngxMvDimW = 0, ngxMvDimH = 0;
    float ngxMvX = 1920.0f, ngxMvY = 1080.0f;
    AdapterFloat2 ngxMvOverride;
    bool hasNgxMvOverride = false;
    ComPtr<ID3D12RootSignature> detRs;
    ComPtr<ID3D12PipelineState> detPso;
    ComPtr<ID3D12DescriptorHeap> detHeap;
    ComPtr<ID3D12Resource> detHist[2], detOut;
    UINT detHistIdx = 0;
    bool detHistValid = false;
    bool detDispatchLogged = false;
};
static Worker g_worker;
static NrInputCapture::Window g_inputCaptureWindow;
struct HdrHistorySettings { int curve, exposureSource, histogram; };
static HdrHistorySettings WorkerHdrSettings();
static char g_statusLine[256] = { 0 };   // 运行时自报状态（GetStatus），菜单里显示
static volatile int g_modelSel = 1;      // 模型请求：1 = Original 71-block，0 = 31-block Small
// ---- mochizuki 风格化控制块（S4）：布局来自交接包 §九.3（反汇编 parse 得到）----
// 0x00 size(0x20C) / 0x08 intensity / 0x0C style / 0x10 tone / 0x14 structure /
// 0x18 skin / 0x1C automask / 0x20 grade / 0x2C 总闸（必须非 0，否则整块无效）
static volatile float g_nrIntensity = 1.0f, g_nrTone = 1.0f, g_nrStruct = 1.0f;
static volatile float g_nrSkin = -1.0f, g_nrGrade = 2.0f;
static volatile int   g_nrStyle = 0;                 // 0 Default / 1 Natural / 2 Cinematic
static volatile bool  g_nrAutoMask = false, g_nrCtrlOn = true;
static volatile bool  g_ctrlDirty = true;            // 让 worker 下一帧重新下发
static FastPasses::Settings CurrentFastSettings() {
    FastPasses::Settings s{};
    const bool ctrlOn = (bool)g_nrCtrlOn;
    const int st = (int)g_nrStyle;
    const float inten = (float)g_nrIntensity;
    s.enabled      = g_fastOn;
    s.method       = std::clamp(g_fastMethod, 0, 4);
    const FastMethodTuning tuning = ReadFastTuning(s.method);
    s.passes       = tuning.passes;
    s.ilPasses     = std::clamp(g_fastIlPasses, 2, 8);
    s.ilDepthDisocclusion = g_fastIlDepthDisocclusion.load(std::memory_order_relaxed);
    s.ilPreset = g_fastIlPreset.load(std::memory_order_relaxed);
    s.haloLimit    = tuning.haloLimit;
    s.fine         = tuning.fine;
    s.editStrength = std::clamp(g_fastEditStrength, 0.0f, 4.0f);
    s.style        = (ctrlOn && st >= 0 && st <= 2) ? (uint32_t)st : 0u;
    s.intensity    = ctrlOn ? std::clamp(inten, 0.0f, 2.0f) : 1.0f;
    return s;
}

// ============ BTRACE1 观测接缝（纯观测，不改 GPU 调用次数/顺序/参数） ============

static volatile long g_workerIter = 0;   // 单调 worker 迭代号（跨恢复仍递增，避免同 frame 误配）
static unsigned int  g_workerDevId = 0;  // ★ D1：worker 适配器 DeviceId（建卡且核对 LUID 后记录，只读）

static thread_local long        g_tlIter = 0;
static thread_local int         g_tlFrame = -1;
static thread_local const char* g_tlPhase = "?";
static thread_local HRESULT     g_tlResetHr = S_OK;      // list Reset HRESULT
static thread_local HRESULT     g_tlAllocResetHr = S_OK; // allocator Reset HRESULT
static thread_local HRESULT     g_tlCloseHr = S_OK;      // Close HRESULT
static thread_local int         g_tlDecodeWaitEnqueued = -1;  // -1=unknown / 0=NGX 无等待 / 1=lmxxf 有等待

// ============ G0 探针：UIGate 观察全局状态（只读，无日志输出于此） ============
static volatile LONGLONG  g_g0LastTick  = 0;      // 上次 ProxyExecute 调用 tick（只走 InterlockedExchange64）
static volatile LONGLONG  g_uiGamePresentTick = 0; // 最近一次游戏主交换链 Present tick（区分真进 UI 与引擎卡顿）
static volatile LONG      g_uiPresentsSinceProxy = 0; // 自上次 ProxyExecute 以来推进的游戏 Present 帧数
static inline void UiGateNoteGamePresent() {
    const LONGLONG now = (LONGLONG)GetTickCount64();
    const LONGLONG prev = InterlockedExchange64(&g_uiGamePresentTick, now);
    // 同一帧内若 AmdNrOnPostPresent 与 Detour_Present 双重触发（间隔 < 3ms），只计 1 帧
    if (prev == 0 || (now - prev) >= 3) {
        InterlockedIncrement(&g_uiPresentsSinceProxy);
    }
}
static std::atomic<int>   g_uiGateBusyDepth{0}; // 首次 Init / 首次菜单 shader 编译期间暂停 UI 空档误判
static inline bool IsUiGateBusy() { return g_uiGateBusyDepth.load(std::memory_order_acquire) > 0; }
using OptiMenuOpenFn = bool (*)();
static std::atomic<OptiMenuOpenFn> g_optiMenuOpenFn{nullptr};
extern "C" void AmdNrBindOptiMenuOpen(bool (*fn)()) {
    g_optiMenuOpenFn.store(fn, std::memory_order_release);
}
static std::atomic<bool> g_skipMenuInlineHooks{false};
extern "C" void AmdNrSetSkipMenuInlineHooks(int skip) {
    g_skipMenuInlineHooks.store(skip != 0, std::memory_order_release);
}
static inline bool IsOptiScalerMenuOpen() {
    auto fn = g_optiMenuOpenFn.load(std::memory_order_acquire);
    return fn ? fn() : false;
}
static volatile LONGLONG  g_g0Seq       = 0;      // 调用序列号（InterlockedIncrement64；读侧不读清）
static volatile LONGLONG  g_g0MaxIv     = 0;      // 本秒最大间隔 ms（入口 CAS 原子 max；热键线程读清）
static volatile LONGLONG  g_g0Count     = 0;      // 本秒调用计数（热键线程读清）
static volatile LONGLONG  g_g0EarlyNull = 0;      // 本秒 early-null 次数（热键线程读清）
static volatile LONGLONG  g_g0EarlyOff  = 0;      // 本秒 early-off 次数（热键线程读清）
static volatile LONGLONG  g_g0Pass      = 0;      // 本秒正常往下走次数（热键线程读清）
static volatile LONG      g_g0Mode      = 0;      // 0=关闭 1=观察（热键线程重读；非 1 一律当 0）
static volatile LONGLONG  g_g0ThrMs     = 150;    // 间隔阈值 ms（热键线程重读）
// ★ G0 观察版第二轮：配置只在热键线程启动时读一次，跨线程共享只走 Interlocked。
static volatile LONG      g_g0ModeShared = 0;     // 启动时读到的 mode（InterlockedExchange 写入）
static volatile LONGLONG  g_g0ThrMsShared = 0;    // 启动时读到的阈值 ms；0=未初始化（mode≠1 保持 0）
static volatile LONGLONG  g_g0GapLastMs  = 0;     // 生产侧算出的最近一次大空档时长 ms（InterlockedExchange64）
static volatile LONGLONG  g_g0GapEndTick = 0;     // 该空档结束 tick（InterlockedExchange64）
static volatile LONGLONG  g_g0GapCount   = 0;     // 大空档累计次数（InterlockedIncrement64；热键线程只读）

static void BtWorkerExec(const char* phase) {
    if (!BtIsEnabled()) return;
    Worker& W = g_worker;
    g_tlPhase = phase;
    BtTrace("WORKER_EXECUTE", g_tlFrame, phase,
            "iter=%ld list=0x%llx queue=0x%llx fence=0x%llx side=w fv_pre=%llu reset_hr=0x%08lX allocator_reset_hr=0x%08lX close_hr=0x%08lX",
            g_tlIter, BtPtr(W.cl.Get()), BtPtr(W.q.Get()), BtPtr(W.fe.Get()),
            (unsigned long long)W.fv, (unsigned long)g_tlResetHr, (unsigned long)g_tlAllocResetHr, (unsigned long)g_tlCloseHr);
}

static void BtWaitEnd(Worker& W, UINT64 required, bool result) {
    if (!BtIsEnabled()) return;
    UINT64 comp = W.fe->GetCompletedValue();
    int removed = (comp == UINT64_MAX) ? 1 : 0;
    BtTrace("WAITW_END", g_tlFrame, g_tlPhase,
            "iter=%ld required=%llu completed=%llu result=%d valid=%d device_removed=%d fence=0x%llx side=w",
            g_tlIter, (unsigned long long)required, (unsigned long long)comp,
            result ? 1 : 0, removed ? 0 : 1, removed, BtPtr(W.fe.Get()));
}

static HRESULT SignalW() {
    Worker& W = g_worker;
    HRESULT hr = W.q->Signal(W.fe.Get(), ++W.fv);
    BtTrace("WORKER_SIGNAL", g_tlFrame, g_tlPhase, "iter=%ld fence=0x%llx side=w value=%llu hr=0x%08lX",
            g_tlIter, BtPtr(W.fe.Get()), (unsigned long long)W.fv, (unsigned long)hr);
    return hr;
}

static bool WaitWFence(UINT64 required, DWORD ms) {
    Worker& W = g_worker;
    if (!W.fe) return false;
    const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        const UINT64 completed = W.fe->GetCompletedValue();
        if (completed == UINT64_MAX || completed >= required || Clock::now() >= deadline) break;
        if (!W.waitEvent) W.waitEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!W.waitEvent || W.waitEventFv > required) { SwitchToThread(); continue; }
        // Never register a second target on an event that can still receive an old completion.
        if (!W.waitEventFv) {
            if (FAILED(W.fe->SetEventOnCompletion(required, W.waitEvent))) { SwitchToThread(); continue; }
            W.waitEventFv = required;
        }
        const auto now = Clock::now();
        if (now >= deadline) break;
        const DWORD left = (DWORD)std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        const DWORD wr = WaitForSingleObjectEx(W.waitEvent, left, FALSE);
        if (wr == WAIT_OBJECT_0) W.waitEventFv = 0;
        else if (wr != WAIT_TIMEOUT) break;
    }
    const UINT64 completed = W.fe->GetCompletedValue();
    const bool ok = completed != UINT64_MAX && completed >= required;
    if (!ok) {
        static unsigned missed = 0;
        if ((missed++ % 20) == 0)
            Log("!! worker fence wait failed (%u, required=%llu completed=%llu timeout_ms=%lu removed=%d)",
                missed, (unsigned long long)required, (unsigned long long)completed,
                (unsigned long)ms, completed == UINT64_MAX ? 1 : 0);
    }
    BtWaitEnd(W, required, ok);
    return ok;
}

static bool WaitW() {
    Worker& W = g_worker;
    if (SUCCEEDED(SignalW())) return WaitWFence(W.fv, kWorkerWaitMs);
    BtWaitEnd(W, W.fv, false);
    return false;
}

// These waits are on control/rebuild paths. Polling avoids registering a fence
// event that would have to stay open after the caller times out.
static bool WaitFenceBounded(ID3D12Fence* fence, UINT64 required, DWORD timeoutMs) {
    if (!required) return true;
    if (!fence) return false;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        const UINT64 done = fence->GetCompletedValue();
        if (done == UINT64_MAX) return false;
        if (done >= required) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(1);
    }
}

static bool ResetNgxBatch(Worker& W, NgxBatch batch, const char* phase) {
    auto& sub = W.ngx[batch];
    g_tlPhase = phase;
    const auto unsubmitted = [&] {
        W.forceHistoryReset = true;
        return false;
    };
    if (sub.lastFv && !WaitWFence(sub.lastFv, kWorkerWaitMs)) return unsubmitted();
    W.cl = sub.cl;
    g_tlAllocResetHr = sub.al->Reset();
    g_tlResetHr = SUCCEEDED(g_tlAllocResetHr) ? W.cl->Reset(sub.al.Get(), nullptr) : E_PENDING;
    if (SUCCEEDED(g_tlResetHr)) {
        if (batch == NgxEval) NgxBackendListOpened(W.cl.Get(), sub.al.Get());
        return true;
    }
    BtTrace("WORKER_RESET_SKIP", g_tlFrame, phase,
            "iter=%ld allocator_reset_hr=0x%08lX reset_hr=0x%08lX",
            g_tlIter, (unsigned long)g_tlAllocResetHr, (unsigned long)g_tlResetHr);
    return unsubmitted();
}

static bool SubmitNgxBatch(Worker& W, NgxBatch batch, const char* phase) {
    BtWorkerExec(phase);
    if (NrBackend::nvidia()) NgxNvWillSubmit(W.fe.Get(),W.fv+1);
    ID3D12CommandList* lists[] = { W.cl.Get() };
    W.q->ExecuteCommandLists(1, lists);
    if (batch == NgxEval) NgxBackendSubmitted(W.q.Get(), W.cl.Get());
    if (FAILED(SignalW())) {
        BtWaitEnd(W, W.fv, false);
        return false;
    }
    W.ngx[batch].lastFv = W.fv;
    return true;
}
static ComPtr<ID3D12Resource> MakeTex(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                      D3D12_RESOURCE_STATES st, bool uav, bool shared = false) {
    D3D12_HEAP_PROPERTIES dh{};
    dh.Type = D3D12_HEAP_TYPE_DEFAULT;
    dh.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    dh.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    dh.CreationNodeMask = 1; dh.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> r;
    dev->CreateCommittedResource(&dh, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE,
                                &td, st, nullptr, IID_PPV_ARGS(r.GetAddressOf()));
    return r;
}


static bool WorkerAllocNetResources() {
    Worker& W = g_worker;
    if (!W.dev) return false;
    D3D12_HEAP_PROPERTIES dh{};
    dh.Type = D3D12_HEAP_TYPE_DEFAULT;
    dh.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    dh.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    dh.CreationNodeMask = 1; dh.VisibleNodeMask = 1;
    D3D12_HEAP_PROPERTIES uh = dh; uh.Type = D3D12_HEAP_TYPE_UPLOAD;

    // mochizuki 是 Vulkan 后端：它要把我们给的 D3D12 纹理导入 Vulkan（CreateSharedHandle），
    // 所以这张输入纹理必须带 D3D12_HEAP_FLAG_SHARED；否则导入失败、首帧就卡住（本机实测现象）。
    W.color = MakeTex(W.dev.Get(), kNetW, kNetH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON, false, true);
    if (g_backendNgx) {
        W.colorFp16 = MakeTex(W.dev.Get(), kNetW, kNetH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_COMMON, false, true);
        W.colorPq = MakeTex(W.dev.Get(), kNetW, kNetH, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_STATE_COMMON, false, true);
        W.vel = MakeTex(W.dev.Get(), kNetW, kNetH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COMMON, false, true);
        W.depth = MakeTex(W.dev.Get(), kNetW, kNetH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON, false, true);
        W.exposure = MakeTex(W.dev.Get(), 1u, 1u, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON, false, true);
        Log("worker: FP16 shared color (%s) | PQ (%s) | MV (%ux%u RG16F %s) | Depth (%ux%u R32F %s) | Exp (1x1 R32F %s)",
            W.colorFp16 ? "ready" : "FAILED", W.colorPq ? "ready" : "FAILED", kNetW, kNetH, W.vel ? "ready" : "FAILED",
            kNetW, kNetH, W.depth ? "ready" : "FAILED", W.exposure ? "ready" : "FAILED");
    }
    if (!W.color || (g_backendNgx && !W.colorFp16)) { Log("worker: 纹理失败"); return false; }
    D3D12_RESOURCE_DESC cd = W.color->GetDesc();
    D3D12_RESOURCE_DESC plain = cd; plain.Flags = D3D12_RESOURCE_FLAG_NONE;
    UINT rows = 0; UINT64 rs = 0, total = 0;
    W.dev->GetCopyableFootprints(&plain, 0, 1, 0, &W.fp, &rows, &rs, &total);
    W.bytes = total;

    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = W.bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    W.up.Reset(); W.upPtr = nullptr;
    W.dev->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(W.up.GetAddressOf()));
    {
        D3D12_RANGE zr{ 0, 0 };
        if (W.up && SUCCEEDED(W.up->Map(0, &zr, &W.upPtr)) && W.upPtr) Log("worker: 上传缓冲持久映射 ok (%ux%u, %llu B)", kNetW, kNetH, (unsigned long long)W.bytes);
    }
    W.inBuf.assign((size_t)W.bytes, 0);
    W.outBuf.assign((size_t)W.bytes, 0);
    W.ngxColState = D3D12_RESOURCE_STATE_COMMON;
    W.ngxColFp16State = D3D12_RESOURCE_STATE_COMMON;
    W.ngxColPqState = D3D12_RESOURCE_STATE_COMMON;
    W.ngxMvState  = D3D12_RESOURCE_STATE_COMMON;
    W.ngxDepState = D3D12_RESOURCE_STATE_COMMON;
    W.ngxExpState = D3D12_RESOURCE_STATE_COMMON;
    W.bMvZeroUp.Reset();
    W.ngxMvDimW = W.ngxMvDimH = 0;
    return true;
}

#include "nr_nv_model.h"
#include "nr_gpu_timing.h"
extern "C" bool NgxRetireNvModel();
static constexpr UINT kWorkerAmdVendor = 0x1002;
static constexpr UINT kWorkerNvidiaVendor = 0x10DE;

static bool SameWorkerLuid(const LUID& a, const LUID& b) {
    return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
}

#include "nr_gpu_selection.h"
#include "nr_gpu_telemetry.h"
static void StartGpuTelemetryIfReady(const NrGpu::Card& renderCard, const NrGpu::Card& workerCard);
static bool nrAmdRender=false;
static volatile LONG nrStartupError=0;
static std::mutex g_wiringLock;
static std::string g_renderLabel, g_workerLabel, g_pickError;
static void LoadResolvedNetworkSettings();

static std::string DescribeNrGpu(const NrGpu::Card& c) {
    char line[180]{}, bus[48]="?";
    if(c.bus.pci) sprintf_s(bus,"%u:%u:%u",c.bus.bus,c.bus.device,c.bus.function);
    sprintf_s(line,"%s %04X:%04X  LUID %08X:%08X  PCI %s",
        c.id.vendorID==0x1002 ? "AMD" : c.id.vendorID==0x10de ? "NVIDIA" : "GPU",
        c.id.vendorID,c.id.deviceID,unsigned(c.luid.HighPart),unsigned(c.luid.LowPart),bus);
    return line;
}
static bool CreateWorkerDevice(ID3D12Device* gameDev, ComPtr<ID3D12Device>& device,
                               ID3D12Device* external=nullptr) {
    if(!gameDev) return false;
    const LUID game=gameDev->GetAdapterLuid();
    auto options=NrGpu::enumerate(game);
    auto fail=[](const char* why){
        Log("worker: %s",why);
        std::lock_guard guard(g_wiringLock);
        g_pickError=why;
        return false;
    };
    if(options.error) return fail(options.error);
    for(const auto& c:options.cards){
        if(external && !SameWorkerLuid(c.luid,external->GetAdapterLuid())) continue;
        Log("worker: DXCore candidate %s",DescribeNrGpu(c).c_str());
        ComPtr<ID3D12Device> candidate=external;
        if(!candidate && FAILED(D3D12CreateDevice(c.adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&candidate)))) continue;
        if(!candidate || !SameWorkerLuid(c.luid,candidate->GetAdapterLuid()) ||
           SameWorkerLuid(game,candidate->GetAdapterLuid())) continue;
        if(!NrBackend::bind(c.id.vendorID)) return fail("backend mismatch");
        nrAmdRender=options.render.id.vendorID==kWorkerAmdVendor;
        g_workerDevId=c.id.deviceID;
        device=candidate;
        std::lock_guard guard(g_wiringLock);
        g_renderLabel=DescribeNrGpu(options.render);
        g_workerLabel=DescribeNrGpu(c);
        g_pickError.clear();
        Log("worker: render=%s worker=%s backend=%s",g_renderLabel.c_str(),g_workerLabel.c_str(),
            NrBackend::nvidia()?"NVIDIA":"AMD");
        StartGpuTelemetryIfReady(options.render, c);
        return true;
    }
    return fail("worker creation or LUID verification failed");
}
static bool WorkerInit(ID3D12Device* gameDev) {
    nr::hudcap::WorkerScope excludeWorkerInit;
    Worker& W = g_worker;
    ID3D12Device* external=nullptr;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    external=g_vkExternalWorkerDevice;
#endif
    if(!CreateWorkerDevice(gameDev,W.dev,external)){
        InterlockedExchange(&nrStartupError,1);
        return false;
    }
    nr::hudcap::SetWorkerDevice(W.dev.Get());
    LoadResolvedNetworkSettings();
    D3D12_COMMAND_QUEUE_DESC qd{};
    W.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(W.q.GetAddressOf()));
    if (!W.q || !NgxBackendLoad(W.dev.Get(),nrAmdRender)) {
        InterlockedExchange(&nrStartupError,2); Log("!! NGX backend failed to load");
        return false;
    }
    for (auto& sub : W.ngx) {
        if (FAILED(W.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sub.al))) ||
            FAILED(W.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sub.al.Get(), nullptr, IID_PPV_ARGS(&sub.cl))) ||
            FAILED(sub.cl->Close())) {
            Log("!! worker: NGX command allocator/list setup failed");
            return false;
        }
    }
    NgxBackendBindWorker(W.q.Get(), W.ngx[NgxEval].cl.Get());
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (FAILED(W.dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER,
                                  IID_PPV_ARGS(W.fe.GetAddressOf())))) return false;
    if (!g_vkXferWaitEv) g_vkXferWaitEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_vkWakeEv) g_vkWakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#else
    if (FAILED(W.dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(W.fe.GetAddressOf())))) return false;
#endif

    // mochizuki 是 Vulkan 后端：输入纹理与上传缓冲统一由 WorkerAllocNetResources() 按 kNetW×kNetH 创建
    if (!WorkerAllocNetResources()) return false;
    W.ok = true;
    Log("worker: NGX feature 18 后端初始化完成");
    return true;
}

// ---- B 形态：这几个定义在文件前半部分（WorkerMain 要用），其余定义在后面 ----
static constexpr bool g_bformOn = true;
static constexpr int  kBCompSlots = 6;   // 6 槽环形池：WorkerMain 与官方 XeFG 呈交线程零拷贝接力
static std::atomic<int> g_xefgMult{0};   // 0=关(1x), 2..6=官方 XeFG 多倍帧生成（默认关）
static std::atomic<bool> g_nrBypass{false}; // true=NR 环节直通（副卡跳过网络计算，省去 NR 开销，可开 XeFG）
static constexpr int kMaxNrStackLayers = NrMultiLayer::kMaxLayers; // 真实叠加多层 NR 最大层数（每层独立句柄与历史态）
static std::atomic<int> g_nrStackCount{1};  // 1=单层(默认), 2..4=真实串行叠加 2..4 层 NR
static std::mutex g_nrStackMutex;
static std::array<TwoRadeonNrLayerControls, kMaxNrStackLayers> g_nrStackLayers = {{
    { 1.0f, 0u, 1.0f, 1.0f, -1.0f, 0u },
    { 1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u },
    { 1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u },
    { 1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u },
}};

static void SyncGlobalsToLayer0() {
    const auto proc = CurrentProcessing();
    std::array<FastMethodTuning, 3> ft{};
    {
        const std::lock_guard<std::mutex> lock(g_fastTuningMutex);
        ft = g_fastTuning;
    }
    std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
    auto& l0 = NrMultiLayer::g_chain.layers[0];
    l0.ctrl.intensity = float(g_nrIntensity);
    l0.ctrl.style = unsigned(std::clamp(int(g_nrStyle), 0, 2));
    l0.ctrl.localTone = float(g_nrTone);
    l0.ctrl.localStruct = float(g_nrStruct);
    l0.ctrl.skinStruct = float(g_nrSkin);
    l0.ctrl.useAutoMask = g_nrAutoMask ? 1u : 0u;
    l0.preHistory = g_nrPreHistory.load(std::memory_order_relaxed);
    l0.postHistory = g_nrPostHistory.load(std::memory_order_relaxed);
    l0.newNoise = g_nrNewNoise.load(std::memory_order_relaxed);
    l0.processing = proc;
    l0.fastEnabled = g_fastOn;
    l0.fastMethod = std::clamp(g_fastMethod, 0, 4);
    l0.fastIlPasses = std::clamp(g_fastIlPasses, 2, 8);
    l0.fastIlPreset = std::clamp(g_fastIlPreset.load(std::memory_order_relaxed), 1, 2);
    l0.fastIlDepthDisocclusion = g_fastIlDepthDisocclusion.load(std::memory_order_relaxed);
    l0.fastEditStrength = std::clamp(g_fastEditStrength, 0.0f, 4.0f);
    for (int i = 0; i < 3; ++i) {
        l0.fastPasses[i] = ft[i].passes;
        l0.fastHaloLimit[i] = ft[i].haloLimit;
        l0.fastFine[i] = ft[i].fine;
    }
    NrMultiLayer::g_chain.count = std::clamp(g_nrStackCount.load(std::memory_order_relaxed), 1, kMaxNrStackLayers);
}

static void SyncLayer0ToGlobals() {
    NrMultiLayer::LayerConfig l0{};
    int cnt = 1;
    {
        std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
        l0 = NrMultiLayer::g_chain.layers[0];
        cnt = std::clamp(NrMultiLayer::g_chain.count, 1, kMaxNrStackLayers);
    }
    g_nrStackCount.store(cnt, std::memory_order_relaxed);
    g_nrIntensity = l0.ctrl.intensity;
    g_nrStyle = int(std::clamp(l0.ctrl.style, 0u, 2u));
    g_nrTone = l0.ctrl.localTone;
    g_nrStruct = l0.ctrl.localStruct;
    g_nrSkin = l0.ctrl.skinStruct;
    g_nrAutoMask = l0.ctrl.useAutoMask != 0u;
    g_nrPreHistory.store(l0.preHistory, std::memory_order_relaxed);
    g_nrPostHistory.store(std::clamp(l0.postHistory, 0.0f, 1.0f), std::memory_order_relaxed);
    g_nrNewNoise.store(l0.newNoise, std::memory_order_relaxed);
    SetProcessing(l0.processing);
    g_fastOn = l0.fastEnabled;
    g_fastMethod = std::clamp(l0.fastMethod, 0, 4);
    g_fastIlPasses = std::clamp(l0.fastIlPasses, 2, 8);
    g_fastIlPreset.store(std::clamp(l0.fastIlPreset, 1, 2), std::memory_order_relaxed);
    g_fastIlDepthDisocclusion.store(l0.fastIlDepthDisocclusion, std::memory_order_relaxed);
    g_fastEditStrength = std::clamp(l0.fastEditStrength, 0.0f, 4.0f);
    {
        const std::lock_guard<std::mutex> lock(g_fastTuningMutex);
        for (int i = 0; i < 3; ++i) {
            g_fastTuning[i].passes = l0.fastPasses[i];
            g_fastTuning[i].haloLimit = l0.fastHaloLimit[i];
            g_fastTuning[i].fine = l0.fastFine[i];
        }
    }
    g_ctrlDirty = true;
    NgxBackendSetControls(float(g_nrIntensity), unsigned(std::clamp(int(g_nrStyle), 0, 2)),
                          float(g_nrTone), float(g_nrStruct), float(g_nrSkin), g_nrAutoMask ? 1u : 0u);
}

static std::array<TwoRadeonNrLayerControls, kMaxNrStackLayers> SnapshotNrStackLayers() {
    std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
    std::array<TwoRadeonNrLayerControls, kMaxNrStackLayers> out{};
    for (int i = 0; i < kMaxNrStackLayers; ++i) out[i] = NrMultiLayer::g_chain.layers[i].ctrl;
    return out;
}
static std::atomic<int>  g_xefgFpsCapMode{0};    // 原帧锁帧模式: 0=关闭, 1=自动锁帧(按喂帧连续性), 2=手动固定
static std::atomic<int>  g_xefgFpsCapManual{30}; // 手动固定锁帧上限 (20..120 FPS)
static std::atomic<int>  g_xefgLastMult{2};   // 上次开启的非 1x 补帧倍率（2..6，默认 2x）
static TwoRadeonXeFg::GameFpsLimiter g_gameFpsLimiter;
using OptiFrameLimitSetter = float (__cdecl*)(float);
static bool g_useOptiFrameLimit = false;
static OptiFrameLimitSetter g_optiFrameLimitSetter = nullptr;
static std::atomic<int> g_bSlotPin[kBCompSlots]{};
static bool g_xefgInitAttempted = false;
static bool BformEnsureOfficialXeFg(int mult);
static std::atomic<bool>  g_hudOn{false};      // 角落帧率/延迟浮层开关（默认关，PgUp 切换）
static std::atomic<bool>  g_hudDetail{false};  // 浮层信息量：false=精简, true=详细（PgDn 切换）
static std::atomic<int>   g_hudCorner{0};      // 0=左上角(默认), 1=右上, 2=左下, 3=右下
static std::atomic<float> g_hudScale{1.0f};    // 0.6..2.0
static std::atomic<bool>  g_firstWarmupDone{false};  // 本局首次开启 NR 的暖机是否已完成
static std::atomic<bool>  g_firstWarmupArmed{false}; // 本局是否已首次开启过 NR
static std::mutex         g_warmupHudMutex;
static TwoRadeonNrBuildProgress g_warmupSnap{};
static ULONGLONG          g_warmupStartTick = 0;
static ULONGLONG          g_warmupLastPollTick = 0;

static void BformUpdateWarmupProgress(bool produced, bool forcePoll = false) {
    if (g_firstWarmupDone.load(std::memory_order_acquire)) return;
    if (produced) {
        g_firstWarmupDone.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk(g_warmupHudMutex);
        g_warmupSnap = {};
        return;
    }
    if (!g_nrOn) return;
    g_firstWarmupArmed.store(true, std::memory_order_release);
    const ULONGLONG now = GetTickCount64();
    TwoRadeonNrBuildProgress queried{};
    bool got = false;
    {
        std::lock_guard<std::mutex> lk(g_warmupHudMutex);
        if (g_warmupStartTick == 0) g_warmupStartTick = now;
        if (!forcePoll && g_warmupLastPollTick != 0 && (now - g_warmupLastPollTick) < 100ULL) return;
        g_warmupLastPollTick = now;
    }
    got = NgxBackendGetBuildProgress(queried);
    std::lock_guard<std::mutex> lk(g_warmupHudMutex);
    if (g_firstWarmupDone.load(std::memory_order_acquire)) return;
    if (got && queried.building) {
        g_warmupSnap = queried;
    } else if (!g_warmupSnap.building) {
        g_warmupSnap.size = sizeof(g_warmupSnap);
        g_warmupSnap.building = 1u;
        g_warmupSnap.progress = 0.02f;
        g_warmupSnap.seconds = float(now - g_warmupStartTick) / 1000.0f;
        snprintf(g_warmupSnap.phase, sizeof(g_warmupSnap.phase), "starting, %.0f s", double(g_warmupSnap.seconds));
    }
}

static bool BformWarmupHudVisible() {
    return !g_firstWarmupDone.load(std::memory_order_acquire) &&
           g_firstWarmupArmed.load(std::memory_order_acquire) &&
           g_nrOn &&
           !g_nrBypass.load(std::memory_order_relaxed);
}

static bool BformShouldDrawHud() {
    return g_hudOn.load(std::memory_order_relaxed) || BformWarmupHudVisible();
}
static TwoRadeonHud::FpsCounter     g_hudInFps;
static TwoRadeonHud::FpsCounter     g_hudOutFps;

static void StartGpuTelemetryIfReady(const NrGpu::Card& renderCard, const NrGpu::Card& workerCard) {
    NrGpuTelemetry::GpuTarget pri{};
    pri.luid = renderCard.luid;
    pri.vendorId = renderCard.id.vendorID;
    pri.deviceId = renderCard.id.deviceID;
    pri.bus = renderCard.bus;
    pri.valid = (renderCard.id.vendorID != 0);

    NrGpuTelemetry::GpuTarget sec{};
    sec.luid = workerCard.luid;
    sec.vendorId = workerCard.id.vendorID;
    sec.deviceId = workerCard.id.deviceID;
    sec.bus = workerCard.bus;
    sec.valid = (workerCard.id.vendorID != 0);

    auto& telem = NrGpuTelemetry::Global();
    telem.ConfigureGpus(pri, sec);
    telem.Start(
        ModuleDir(),
        []() -> NrGpuTelemetry::FrameMetrics {
            NrGpuTelemetry::FrameMetrics m{};
            const double inFps = g_hudInFps.Fps();
            const double outRaw = g_hudOutFps.Fps();
            m.inFps = inFps;
            m.outFps = (outRaw > 0.1) ? outRaw : inFps;
            m.outMs = (outRaw > 0.1) ? g_hudOutFps.FrameMs() : g_hudInFps.FrameMs();
            const auto nrSnap = NrGpuTiming::eval.snapshot();
            m.nrEvalMs = (nrSnap.count > 0) ? nrSnap.avg : 0.0;
            m.diagLogEnabled = (g_diagLogOn != 0);
            const int fgMult = g_xefgMult.load(std::memory_order_relaxed);
            m.needUtilSampling = (g_xefgFpsCapMode.load(std::memory_order_relaxed) == 1 && fgMult >= 2 && fgMult <= 6);
            return m;
        },
        [](const char* msg) {
            if (msg && msg[0]) Log("%s", msg);
        });
}
static TwoRadeonHud::LatencyTracker g_hudAddLat;
static TwoRadeonHud::FgWaitTracker g_hudFgWait;
static TwoRadeonHud::Overlay        g_bHudOverlay;
static TwoRadeonHud::Overlay        g_aHudOverlay;
static TwoRadeonHud::HudPayload     BformBuildHudPayload(bool bFormActive, int hdrMode,
                                                         UINT outWOverride = 0, UINT outHOverride = 0);
static void BformXeFgStatusText(char* out, size_t cap);
static bool BformBpThreadDrain();
static void BformBpThreadStop();
static void BformXeFgShutdown();
static bool BformBpThreadEnqueue(int slot, UINT64 composeFv, int mult);
static int  BformNormalizeXeFgMult(int v) { return (v >= 2 && v <= 6) ? v : 0; }
static bool g_bformReady = false;
static void BformToggleXeFgHotkey(int vk) {
    const int cur = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
    if (cur >= 2) {
        g_xefgLastMult.store(cur, std::memory_order_relaxed);
        g_xefgMult.store(0, std::memory_order_relaxed);
        NrR3::log("xefg.request mult=%d",int(g_xefgMult.load()));
        Log("*** %s: XeFG 帧生成 关 (1x · 下次开启将恢复 %dx) ***",
            TwoRadeonNrKeyName(vk).c_str(), cur);
    } else {
        int target = BformNormalizeXeFgMult(g_xefgLastMult.load(std::memory_order_relaxed));
        if (target < 2) target = 2;
        PBZ_MARK("Home request mult=%d",target);
#ifdef NR_PBZ_FG_DIAG
        PbzFg::jobs.store(0);
#endif
        g_xefgMult.store(target, std::memory_order_relaxed);
        NrR3::log("xefg.request mult=%d",int(g_xefgMult.load()));
        Log("*** %s: XeFG 帧生成 开 (%dx) ***",
            TwoRadeonNrKeyName(vk).c_str(), target);
    }
}
static int  g_upSlot = 0;
static ComPtr<ID3D12Resource> g_upBufW;
static DXGI_FORMAT BformCompFormat();
static bool BformBDecode(ID3D12GraphicsCommandList* cl, int slot, int bSlot = 0, bool* outHudlessOk = nullptr);   // ★ v4fix2：返回是否"真的解出了有效新帧"
static bool BformEnsureHudlessComp(ID3D12Device* dev, int slot);
static bool BformBEnsureDS(ID3D12Device* dev);
static bool BformBDownsample(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst1080,
                            D3D12_RESOURCE_STATES dstState, bool rawUpstreamHdr = false,
                            ID3D12Resource* srcColorOverride = nullptr);
// ★ 2026-10-31 N2：把槽位解出的 MV（g_bTexM[bSlot]，普通纹理）拷进共享纹理 W.vel（核心要 import 到 Vulkan）
//   curDst = velDst 当前所处的状态（由调用方跟踪，核心 eval 之后它会停在 SRV 态）
static bool BformSlotMvToShared(ID3D12GraphicsCommandList* cl, ID3D12Resource* velDst,
                                D3D12_RESOURCE_STATES curDst, int bSlot = 0);
static bool BformSlotDepthToShared(ID3D12GraphicsCommandList* cl, ID3D12Resource* depDst,
                                   D3D12_RESOURCE_STATES curDst, int bSlot = 0);
static bool g_bCompReady = false;
static bool g_bUpReady = false;
static int  g_bformStage = 6;   // 1..5：只开到第 N 步
static bool g_diagSkipNgxEval = false; // 离线分阶段排查 T3 用：保留解码/下采样，仅跳过 NR 推理（默认关闭）
static int  g_diagForceFifo = -1;      // 离线 T7 取帧策略对照用：-1 默认，0 强制最新帧优先，1 强制 FIFO
static bool BformBEnsureComp(ID3D12Device* dev);
static bool BformBCompose(ID3D12GraphicsCommandList* cl, ID3D12Resource* ansTex, int slot = 0,
                          bool rawUpstreamHdr = false, ID3D12Resource* srcColorOverride = nullptr);
static bool BformBDirectCopyToComp(ID3D12GraphicsCommandList* cl, int slot = 0, ID3D12Resource* srcColorOverride = nullptr);
static bool BformBEnsureUp(ID3D12Device* dev);
static UINT g_diagCnt = 1;
static ComPtr<ID3D12Resource> g_bUp4k[kBCompSlots], g_bTexC, g_bTexHudless, g_bTexM[kBCompSlots], g_bTexD[kBCompSlots];
static ComPtr<ID3D12Resource> g_bCompWithHud[kBCompSlots];
static TwoRadeonHudFix::Engine g_hudFixEngine;
static std::atomic<int>   g_hudProtectMode{0};        // 0=Off, 1=NativeHudless (Streamline DLSSG), 2=Heuristic
static std::atomic<bool>  g_hudProtectShowMask{false};
static std::atomic<float> g_hudProtectLimitPct{25.0f};
static std::atomic<float> g_hudProtectEpsilon{0.008f};
static std::atomic<int>   g_hudProtectSource{0};      // TwoRadeonHudFix::ActiveSource
static ComPtr<ID3D12Heap>     g_upHudHeap, g_upHudHeapW;
static ComPtr<ID3D12Resource> g_upHudBuf, g_upHudBufW;
static UINT64 g_upHudSlotBytes = 0;
static std::mutex g_bbHudlessMtx;
static ID3D12Resource* g_bbHudlessPendingTex = nullptr;
static unsigned g_bbHudlessPendingTag = 0;
static ID3D12Resource* g_bbPairedHudlessTex = nullptr; // guarded by g_c4Lock, paired with g_bbTex by frameTag

extern "C" int AmdNrGetHudProtectMode() {
    return g_hudProtectMode.load(std::memory_order_relaxed);
}
extern "C" float AmdNrGetHudProtectLimitPct() {
    return g_hudProtectLimitPct.load(std::memory_order_relaxed);
}
extern "C" void AmdNrSetHudProtectSource(int src) {
    g_hudProtectSource.store(src, std::memory_order_relaxed);
}
extern "C" void AmdNrHudlessHandoff(void* tex, unsigned frameTag) {
    std::lock_guard<std::mutex> lk(g_bbHudlessMtx);
    g_bbHudlessPendingTex = reinterpret_cast<ID3D12Resource*>(tex);
    g_bbHudlessPendingTag = tex ? frameTag : 0u;
}
static void BformDiagEnqueue(Worker& W, ID3D12Resource* ans, int slot = 0, bool upWritten = true);   // 五源同块对照（挂 worker 自己的 list）
static void BformDiagReadback(Worker& W);   // 回读 + 打一行数字
static bool BformBUpscale(ID3D12GraphicsCommandList* cl, int slot = 0);
static bool BformResetWorkerResources();
static int  BformResolveInputHdrMode();
static HWND g_gameHwnd = nullptr;
// ★ 取句柄不能依赖菜单：B 形态出画（DComp 贴到游戏窗口）必须要 HWND，
//   而以前唯一的取句柄入口在 Del 菜单里 → 不开一次菜单就永远 g_gameHwnd == nullptr
//   → B 形态永远不初始化出画（现象：进游戏后 NR 画面不出现，开一次菜单才出现）
static HWND ResolveGameHwnd();
static volatile int g_upLastSlot = 0;   // 主卡最近写入的槽号（R28 未启用时回退基准）
// ★ 2026-11-08 HOTDIAG：热诊断总开关（默认 0=关；游戏内 F6 边沿切换）。只门控低频日志/计数，不改任何执行路径。
static volatile LONG g_hotDiagOn = 0;
static volatile LONG g_c4LastOkFrame = -1;   // 最近一次成功 C4Kick 的帧号（仅 HOTDIAG 读取）
static volatile LONG g_c4LastOkSlot = -1;    // 同上：槽号
static volatile bool g_bStarved = false; // 防饿死门：本轮 B 落后太多 → 跳过合成（保持上一帧，不要撕裂帧）
// 槽位"面单"：记录每个槽位里装的是【第几帧】+ 该帧的 jitter。
//   A 写、B 读，都在同一个进程里 → 不需要过显卡、也不需要回读，直接 CPU 侧共享。
//   用途：① 让 B 知道自己解得的是第几帧（以前完全不知道）② 给 TAA 做抖动补偿
// ★ v4 P4：槽位令牌 = 身份三字段（epoch / attempt / frame）+ 资源字段 + 发布门 valid。
//   原来只有 frame/jx/jy（"面单"）。新增字段全部由 UiPublishSlot / UiTokenValid 读写：
//   发布端先清 valid → 写全部字段 → MemoryBarrier → 置 valid=1；消费端先查 valid 再校验三字段。
//   注意：valid 是【发布代际门】，不是单次消费锁 —— 消费端不清 0（本链路没有"任务队列"，
//   同一槽在一次发布内可能被 B 连续读两轮，清 0 会让第二轮误判为"未发布"）。
struct BformSlotTag {
    volatile int   frame;        // 游戏帧号（身份字段 3）
    volatile float jx, jy;       // 该帧 jitter（面单原有用途）
    volatile UINT  epoch;        // 换代计数（身份字段 1）
    volatile UINT  attempt;      // 批次序号（身份字段 2）
    volatile UINT64 readyFence;  // GPU 完成围栏值（只记录，等待仍走 g_slotReadyFv）
    ID3D12Resource* outputTex;   // 输出纹理（原生指针，不持有引用）
    volatile LONG  valid;        // 0=未发布 / 1=已发布
};
static BformSlotTag g_slotTag[K];
static std::atomic<AdapterFloat2> g_bLegacyGuideMvScale[K]{};
// ===== r28 票据环数据结构 =====
enum : uint8_t { R_FREE = 0, R_RESV, R_COLW, R_READY, R_LEASED, R_RETIRING, R_SEALED };
// gate = epoch:16 | gen:8 | state:8，一次 32 位 CAS 完成状态迁移
struct R28Slot {
    volatile LONG gate;      // InterlockedCompareExchange
    std::atomic<int>    T;       // R_RESV 起有效；READY 扫描可能与 A 回收并发，认领仍须校验 gate
    std::atomic<UINT64> fvColor; // g_xqFe2 的 Signal 值（Signal hr 成功才非 0）
    UINT64  bvProducer;          // g_bbFe 的值：A 侧这次写槽的 list 完成以后才允许回收（SEALED 退休用）
    std::atomic<UINT64> leaseRv; // B worker 本轮 W.fv+1；B 的拷贝完成 = W.fe >= leaseRv
    UINT    mvOk;            // 块4：MV 段与 T 同帧 = 1；块2/3 恒为 0
    UINT    depOk;           // 深度段与 T 同帧 = 1
    UINT    hudlessOk;       // HUD 保护：本槽带有效无游戏 HUD 底图 = 1
    UINT    uiOk;            // HUD 保护：本槽带独立 UI 纹理 = 1（预留）
    std::atomic<INT64> pubQpc; // 主卡封槽（真实游戏出帧）QPC 时间戳，供 XeFG PhaseClock 准确跟踪原生帧率
    AdapterFloat2 guideMvScale;
};
static R28Slot g_r28[K];
static volatile LONG g_r28Epoch = 1;          // 只在 CPU 侧使用，不进像素（D1=A）
static volatile LONG g_r28EpochFirstT = 0;    // epoch 起点的 g_frame；T < 它的捕获一律丢弃（块2）
static volatile LONG g_r28LastPubT = -1;      // A：已 READY 的最大 T（判 DUP，块2）
static std::atomic<UINT64> g_r28LastConsT{0}; // 高 32 位 epoch，低 32 位该代已 LEASE 的最大 T；0 表示尚无消费
static volatile LONG g_r28Mode = 0;           // xess_proxy.r28.txt：0 旧 / 1 影子诊断 / 2 票据环选槽（块1 中等同 1）
// r28 块2 统计计数（原子；R28TK: 日志打印）
static volatile LONG g_r28CntDup      = 0;   // A：DUP（T <= LastPubT）
static volatile LONG g_r28CntDropFull = 0;   // A：环满无可回收槽
static volatile LONG g_r28CntOldEpoch = 0;   // A：T < EpochFirstT
static volatile LONG g_r28CntSealSig  = 0;   // A：Signal(g_xqFe2) 失败 → SEALED
static volatile LONG g_r28CntWaitFail = 0;   // B：Wait(xferFe,fvColor) 失败
static volatile LONG g_r28CntNoNew    = 0;   // B：BClaimSnapshot 无可认领的新票
static volatile LONG g_r28CntNoComp   = 0;   // B：有同代新 READY，但生产 GPU 尚未写完
static volatile LONG g_r28CntReclaimReady = 0; // A：成功回收已完成且可替代的 READY
static volatile LONG g_r28CntAckWater = 0;   // B：RETIRING→FREE 累计水位
static volatile LONG g_r28CntDevRem   = 0;   // B：fence UINT64_MAX（设备移除）
// r28 MV 计数
static volatile LONG g_r28MvEn        = 1;   // r28.txt 第二个数：1=拷 MV（默认）；0=mvOk 恒 0
static volatile LONG g_r28CntMvOkZero = 0;   // B 端 mvOk=0 次数计数
// 2026-11-19 mvpair：MV 暂存入槽的"提交身份配对"计数（R28TK 行尾 mvPair 段打印；定义/用法检索 MvPair）
static volatile LONG g_mvPairCntReg     = 0;   // ProxyExecute 登记待提交记录次数
static volatile LONG g_mvPairCntRaw     = 0;   // XferMaybeKick 命中：lists[i] == 登记 cl 原指针
static volatile LONG g_mvPairCntCanon   = 0;   // 命中：lists[i] == 登记 cl 的 ReShade 解包指针（lists 已是裸对象）
static volatile LONG g_mvPairCntDeep    = 0;   // 命中：解包(lists[i]) == 登记 cl 的解包指针（中间还有别的包装层）
static volatile LONG g_mvPairCntSigFail = 0;   // 命中但该次 Signal 失败 → 该帧围栏记 0
static volatile LONG g_mvPairCntEvict   = 0;   // 待提交记录未被任何提交命中就被淘汰（环位复用 / 同 cl 重录）
static volatile LONG g_mvPairCntC4Ok    = 0;   // C4 命中本帧且等待已满足或成功排队
static volatile LONG g_mvPairCntC4Rej   = 0;   // C4 开启 MV 却无有效源 / 等待失败 → mvOk=0
static volatile LONG g_mvPairCntWaitFail = 0;  // C4 有围栏但设备移除或 Wait 失败
static volatile LONG g_mvPairDeepMode   = 0;   // 0=未定（深比对开）/ 1=浅比对已证实（深比对关）/ 2=已确认深命中 / 3=淘汰后恢复深比对（2、3 都保持开启）
static volatile LONG g_r28LastUiEp    = -1;  // 被动 epoch bump（D6=B）：上次检测到的 g_uiState.epoch
static bool g_bpReady = false;
static bool g_bpFailed = false;
// B 形态纯单向异步出画（主卡不回传、不阻塞），切回直通时卸载 DComp 覆盖层
static int    g_pendIdx = -1;      // 保留字段（历史），未使用
static int    g_pendFrame = -1;
static UINT64 g_pendFv = 0;
static bool   g_pendValid = false;
static bool BformPresentInit();
static bool BformPresentFrame(int slot, UINT64 composeFv, bool keepalive = false);
#ifndef TWO_RADEON_NR_VULKAN_WORKER
static constexpr int kDiscardMenuCommands = -2;
static std::atomic<ULONGLONG> g_dx12MenuFrameTick{0};
static int DrawDx12BformMenu(ID3D12GraphicsCommandList* cl, ID3D12Resource* buffer, UINT64 completed);
static void SignalDx12BformMenu(int slot, UINT64 fenceValue);
#endif
// 覆盖层可见性：关闭/切直通时把 DComp 视觉卸掉，避免留下一张冻结的 B 画面遮挡原生画面
static void BformPresentShow(bool show);
static void BformPresentRetarget();

// =====================================================================================
// 【UI 自动开关状态机】声明与全局状态
//   三条硬约束：
//     ① 原子发布：整个 UiGateStatePacket 由 SRWLOCK 保护（独占写 / 共享读），不分步 CAS；
//     ② 租约配对：游戏线程每帧 +1，UiGateAutoLeave 析构时 -1（RAII 覆盖所有 return 路径）；
//     ③ 令牌完整：BformSlotTag 的 epoch + attempt + frame 三字段都校验。
//   默认开启 UI 自动直通：xess_proxy.uigate.txt 不存在时按 mode=2；显式设 mode=0 可关闭状态机。
// =====================================================================================
enum UiGateState {
    UIG_OFF = 0,    // 功能关闭（NR 不走我们的链，直通 real()）
    UIG_OBSERVE,    // 观察模式（只记日志/统计，不改行为）
    UIG_RUNNING,    // 正常运行（B-NR on）
    UIG_STOPPING,   // 正在停止（等租约排空）
    UIG_STOPPED,    // 已停止（A-NR on / 画面走 game 自己的 present）
    UIG_STARTING    // 正在启动（预热 primeLeft 帧）
};

// 状态包（唯一原子发布单元）；minFrame 为本代允许的最小帧号下限，用于让上一代旧令牌整体过期。
struct UiGateStatePacket {
    LONG   state;       // UiGateState
    UINT   epoch;       // 换代计数（STOPPING / STARTING / F10 / 热更新时 ++）
    LONG   inFlight;    // 租约计数（==0 即"已排空"，双重职责）
    UINT   attempt;     // 当前批次序号
    LONG   primeLeft;   // 预热剩余帧数（仅 STARTING 有效）
    UINT64 timestamp;   // 状态切换 tick（cooldown / 排空超时用）
    UINT   minFrame;    // 本代允许的最小帧号（令牌 frame 下限）
};
static __declspec(align(64)) UiGateStatePacket g_uiState = { UIG_OFF, 0, 0, 0, 0, 0, 0 };
static SRWLOCK g_uiStateLock = SRWLOCK_INIT;   // 保护 g_uiState（独占写 / 共享读）
static SRWLOCK g_c4Lock      = SRWLOCK_INIT;   // 保护 C4 pending（BbHandoff ⇄ C4Kick ⇄ ClearC4State）

// v4 §6.1 / §7.1 / §8.1 的全局量
static volatile LONG g_c4Enabled      = 1;   // 1=启用 0=禁用（停止期间置 0）
static volatile LONG g_hardFail       = 0;   // 0=正常 1=硬错（只记录第一次原因）
static volatile LONG g_overlayDesired = 0;   // 覆盖层期望：0=隐藏 1=显示
static volatile LONG g_overlayApplied = 0;   // 覆盖层已生效状态（失败不更新 → 下次重试）
static std::atomic<bool> g_bOutputBypassed{false};
// 模式矩阵（P21/P22）：feature=0 完全直通；mode=1 观察；mode=2 自动
static volatile LONG g_uiFeatureOn  = 0;     // 0=未启用（旧行为） / 1=启用状态机
static volatile LONG g_uiAutoOn     = 0;     // 1=真的改行为（mode 2）
static volatile LONG g_uiModeCfg    = 0;     // 热更新读到的 mode（0/1/2）
static volatile LONG g_uiOpenThrMs    = kDefaultUiGateOpenThrMs;  // UI 打开判定阈值（ProxyExecute 调用间隔；默认 800ms 防 OptiScaler DLSSD 500ms 重建及 UE5 短卡顿误触发）
static constexpr LONG     kUiFastOpenMinGapMs    = 150; // 快速 UI 判定最小空档（ms；覆盖正常帧与多倍插帧间隔）
static constexpr LONG     kUiFastOpenMinPresents = 4;   // 空档期间游戏主交换链连续 Present 帧数下限（证明在画 UI 而非卡死）
static constexpr LONGLONG kUiFastPresentFreshMs  = 120; // 最近一次游戏 Present 活跃时限（ms；超时说明当前处于阻塞/卡顿）
static volatile LONG g_uiResumeCoolMs = 300;  // STOPPED → STARTING 冷却（ms；避免短切闪屏同时快速恢复）
static volatile LONG g_uiDrainWarnMs  = 3000; // 排空告警/边界等待上限（设计 §5.2：3 秒）
static volatile LONG g_uiPrimeFrames  = 4;    // 预热帧数（设计 §5.3：4 帧）

// ===== B 出画身份传播 + 单一显示闸门 =====
//   热路径只许 Hide；Show 经 OnBPresentSuccess -> OverlayGateTick，仅在同 epoch 有效新帧
//   完成预热且出画 fence 落地后才 ApplyOverlay，避免退出 UI 时闪出旧交换链冻结画面。
static volatile LONG     g_bDecSeq = 0;            // 有效解码序号（令牌通过且是新帧才 ++）
static volatile LONG     g_bDecFrame = -1;         // 最近一次有效解码的槽位帧号
static volatile LONG     g_bDecEpoch = -1;         // 最近一次有效解码的槽位 epoch
static volatile LONG     g_bDecAttempt = -1;       // 最近一次有效解码的槽位 attempt
static volatile LONGLONG g_bDecTick = 0;           // 最近一次有效解码时刻（GetTickCount64）
static volatile LONGLONG g_bPresFv = 0;            // 最近一次有效 B 出画的出画围栏值（g_bpFv）
static volatile LONGLONG g_bPresTick = 0;          // 最近一次有效 B 出画时刻
static volatile LONG     g_uiPrimeLastSeq = -1;    // 已计入预热的解码序号（同一帧不重复计数）
static volatile LONG     g_ovGateArm = 0;          // 1=显示闸门已武装（等下一次有效出画 + fence）
static volatile LONG     g_ovGateEpoch = 0;        // 武装时所属 epoch（旧回调晚到的判据）
static volatile LONGLONG g_ovGateFence = 0;        // 需要等到的出画围栏值（0=还没看到武装后的有效出画）
static volatile LONGLONG g_ovGateArmTick = 0;      // 武装时刻（兜底时限）
static volatile LONG     g_ovGateShownEpoch = -1;  // 本代已显示过的 epoch（同一代不反复武装）
static SRWLOCK           g_ovLock = SRWLOCK_INIT;  // 串行化 显示/卸载 与 DComp Commit（防旧回调晚到）
static volatile LONG     g_uiPrimeDeadlineMs = 3000;  // STARTING 长时间无有效新帧的兜底（ms）
static volatile LONG     g_uiGateWaitMs = 500;        // 等出画 fence 落地的兜底（ms）

// ---- 前置声明（定义集中在 C4 全局量之后的那一段，见"B1~B6 实现"）----
static void LogInfo(const char* fmt, ...);
static void LogWarn(const char* fmt, ...);
static void LogError(const char* fmt, ...);
static bool UiGateEnter(UiGateStatePacket* snap);
static void UiGateLeave();
static void UiGateTick();
static void UiGateInit(LONG mode, LONG thrMs);
static bool UiGateAllowsNr();
static void NrHardFail(const char* reason);
static void ShowOverlay();
static void HideOverlay();
static void ApplyOverlay();
static void UiOpenDetected();
static void UiCloseDetected();
static void CheckDrained();
static bool CaptureStopBoundary();
static void ClearC4State();
static void UiGateHotkeyToggle();
static volatile LONG g_wmtOff = 0;   // 水印已整体关闭（保留，供 R28 路径检查）
static void UiPublishSlot(int slot, int frame, ID3D12Resource* outputTex, UINT64 readyFence, float jx, float jy);
static bool UiTokenValid(int slot);
static void OnPresentSuccess();
static void OnBPresentSuccess();
static void UiPrimeStep(bool fromB);
static void OverlayGateArm(UINT epoch);
static void OverlayGateCancel(const char* why);
static void OverlayGateTick();
static bool C4GateAllows();
static bool C4TakePending();
static void C4RestorePending();
static void C4DropPending();
static bool HrIsDeviceLost(HRESULT hr);

// 租约 RAII：构造点紧跟在 UiGateEnter 之后（Enter 内已 +1），析构统一 -1；
// 这样 ProxyExecute 后面几十个 return 分支都不用各自配对（设计 §3.1 配对铁律）。
struct UiGateAutoLeave {
    ~UiGateAutoLeave() { UiGateLeave(); }
};

// ---- 4K 后置：跨卡格式转换（SDR=B8G8R8A8_UNORM，HDR=R10G10B10A2_UNORM PQ BT.2020）----
static const char* kBformFmt8 = R"(
cbuffer P : register(b0) { float4 gC[5]; };
Texture2D<float4>   gS : register(t0);
RWTexture2D<float4> gD : register(u0);
static const float kFmtPqM1 = 2610.0 / 16384.0;
static const float kFmtPqM2 = 2523.0 / 32.0;
static const float kFmtPqC1 = 3424.0 / 4096.0;
static const float kFmtPqC2 = 2413.0 / 128.0;
static const float kFmtPqC3 = 2392.0 / 128.0;
float3 FmtBt709To2020(float3 c) {
    return float3(
        dot(c, float3(0.6274040, 0.3292830, 0.0433130)),
        dot(c, float3(0.0690970, 0.9195400, 0.0113620)),
        dot(c, float3(0.0163914, 0.0880133, 0.8955950))
    );
}
float3 FmtCleanRgb(float3 texel) {
    return ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
}
float3 FmtLinToPQ(float3 linNorm) {
    float3 x = max(FmtCleanRgb(linNorm), 0.0);
    float3 lm = pow(max(x, 1e-7), kFmtPqM1);
    float3 pq = pow(max((kFmtPqC1 + kFmtPqC2 * lm) / max(1.0 + kFmtPqC3 * lm, 1e-6), 1e-7), kFmtPqM2);
    return lerp(float3(0.0, 0.0, 0.0), saturate(pq), step(1e-7, x));
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; gD.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float3 c = FmtCleanRgb(gS.Load(int3(id.xy, 0)).rgb);
    int hdrMode = (int)(gC[0].w + 0.5);
    if (gC[4].w < 0.5 && hdrMode == 1) {
        float3 sc = clamp(c, 0.0, 125.0);
        c = FmtLinToPQ(max(FmtBt709To2020(sc) * (80.0 / 10000.0), 0.0));
    } else if (gC[4].w < 0.5 && hdrMode == 2) {
        c = saturate(c);
    }
    gD[id.xy] = float4(c, 1.0);
}
)";
static ComPtr<ID3D12Resource> g_outp8[3];   // 4K 转换结果（SDR=B8G8R8A8, HDR=R10G10B10A2_UNORM；三缓冲与 C4 三套 allocator 对齐）
static ComPtr<ID3D12PipelineState> g_psoFmt8;
static bool g_outp8Ready[3] = { false, false, false };
static std::atomic<UINT> g_scBbFmt{0};
static std::atomic<int>  g_scColorSpace{-1};
static std::atomic<UINT> g_scOutputHdr{0};
static std::atomic<float> g_scWindowsWhiteNits{0.0f};
// Verbatim Windows SDR white level query from DLSSNR-AMD 0.1.0-hotfix (MIT, Copyright (c) 2026 mochizuki0323)
// windows/src/pe/nr_asi_main.cpp:1894-1923
static float TwoRadeonNrQueryWindowsSdrWhiteByDevice(const wchar_t* deviceName) {
    if (!deviceName || !deviceName[0]) return 0.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    UINT32 path_count = 0;
    while (result == ERROR_INSUFFICIENT_BUFFER) {
        UINT32 mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return 0.0f;
        paths.resize(path_count);
        modes.resize(mode_count);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
    }
    if (result != ERROR_SUCCESS) return 0.0f;
    for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, deviceName) != 0)
            continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) return 0.0f;
        const float nits = float(white.SDRWhiteLevel) / 1000.0f * 80.0f;
        return nits == 200.0f ? 203.0f : nits;
    }
    return 0.0f;
}
static volatile int       g_bHdrMode = 0;         // 0=SDR, 1=scRGB FP16, 2=PQ HDR10
static std::atomic<int>  g_bOutHdrMode{0};        // DComp 输出模式: 0=SDR, 1=scRGB FP16, 2=PQ HDR10
static DXGI_FORMAT       g_bpFmt = DXGI_FORMAT_UNKNOWN;
static std::atomic<UINT> g_bHdrRebuildGen{0};     // B 形态 HDR 模式变更重连世代
static bool               g_bCompFailNgx = false;
extern "C" __declspec(dllexport) void AmdNrSetSwapChainHdrInfo(unsigned int bbFmt, int colorSpace, unsigned int outputHdr) {
    if (bbFmt) g_scBbFmt.store((UINT)bbFmt, std::memory_order_relaxed);
    if (colorSpace >= 0) g_scColorSpace.store(colorSpace, std::memory_order_relaxed);
    g_scOutputHdr.store((UINT)(outputHdr ? 1u : 0u), std::memory_order_relaxed);
}
static ComPtr<ID3D12CommandQueue>        g_xqQ;
static ComPtr<ID3D12CommandAllocator>    g_xqAl[3];   // 3 组轮转（单组会在上一份拷贝没跑完时 Reset 失败 → 半帧不更新 → 画面交替）
static ComPtr<ID3D12GraphicsCommandList> g_xqCl[3];
static int      g_xqAi = 0;                        // 3 组轮转指针
static UINT64   g_xqFvUsed[3] = { 0, 0, 0 };        // 每组上次的完成围栏值
static ComPtr<ID3D12Fence>               g_xqFe;    // 游戏提交后的记号（A 内部排序）
static ComPtr<ID3D12Fence>               g_xqFe2;   // 拷贝完成（共享给 B）
static UINT64        g_xqFv = 0, g_xqFv2 = 0;
static HANDLE        g_xqShare = nullptr;
static volatile UINT64 g_slotReadyFv[K] = { 0,0,0,0,0,0 };   // 每槽：B 解码前要等的围栏值
static ComPtr<ID3D12Fence> g_bpFe;   // B 出画围栏（提前声明：COMPOSE_BEGIN_SAMPLE 在 BformBCompose 里采样）
static UINT64 g_bpFv = 0;
static volatile bool g_xferOwn = false;                       // true = 颜色由我们的队列拷
static volatile LONG g_xferKick = 0, g_xferSkip = 0;
static volatile UINT64 g_lastSigV = 0;   // 最近一次"提交记号"的值（拷贝等它）
static volatile UINT64 g_xferPendSig = 0;   // 登记 pending 时的记号值
static volatile int g_xferPendFrameTag = 0;   // 待拷那一帧的帧号（拷贝成功后用它发布面单）
// ★ 待拷队列（4 坑 FIFO）：以前只有 1 个坑，某帧没及时触发就被下一帧覆盖 → 那个槽位永远没颜色
struct XferPend { volatile bool valid; int slot; int parity; unsigned long long sig; int frameTag; };
static XferPend g_pend[4];
static volatile LONG g_pendW = 0;
static volatile bool g_xferPendValid = false;
static volatile int  g_xferPendParity = -1;                   // 钩子里要拷的缓冲奇偶
static volatile UINT g_xferPendSlot = 0;
static ID3D12GraphicsCommandList* g_ourList = nullptr;        // 本帧我们录过转换的那条 list
static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,  // 前沿声明（worker 里的 4K 直通要用）
                    D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to);
static ComPtr<ID3D12Resource> g_outpRes;    // 本帧的 pOutput（每帧在 hook 里赋值，供 B4K+C4 路径取帧与尺寸）
static ID3D12Resource* BformPresentSrc(int slot, bool direct4k);

// ===== r28 块1：影子选槽 + 屏上帧号诊断（只记账/打日志；不改 slot、decSlot、发布、等待） =====
#include "r28_shadow.h"   // R28Pick / R28EpochAccept：纯函数，主机单测 _r28_test.cpp 共用
struct BlackRestoreBindings {
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> blockMean;
};
static void R28ReadCfg() {
    static bool done = false;
    if (done) return;
    done = true;
    std::string p = ModuleDir() + "xess_proxy.r28.txt";
    FILE* f = nullptr; char b[16] = { 0 };
    if (fopen_s(&f, p.c_str(), "r") != 0 || !f) return;
    bool ok = false; long v = 0;
    if (fgets(b, sizeof(b), f)) {
        for (char* q = b; *q; ++q) if (*q == '\r' || *q == '\n') { *q = 0; break; }
        char* nb = b;
        if ((unsigned char)nb[0] == 0xEF && (unsigned char)nb[1] == 0xBB && (unsigned char)nb[2] == 0xBF) nb += 3;
        char* end = nullptr;
        v = strtol(nb, &end, 10);
        while (end && (*end == ' ' || *end == '\t')) ++end;
        // 原 while 已把 end 推过第一个数后的空白，end 现在指向第一个非空白字符
        // "2\0"→end='\0'; "2 1\0"（行已裁剪）→after while→end='1'
        ok = (end && end != nb && v >= 0 && v <= 2);
        // r28 块4：解析可选第二个数（MV 入槽开关）：格式 "2 1" 或 "2 0"，单 "2" 等同 "2 1"
        if (ok && v == 2 && end && *end != 0 && *end != '\r' && *end != '\n') {
            char* end2 = nullptr;
            long mv2 = strtol(end, &end2, 10);
            while (end2 && (*end2 == ' ' || *end2 == '\t')) ++end2;
            if (end2 && end2 != end && (!*end2 || *end2 == '\r' || *end2 == '\n') && (mv2 == 0 || mv2 == 1)) {
                InterlockedExchange(&g_r28MvEn, mv2);
                end = end2;   // 推进 end 以便下面的 ok 判断
            } else {
                Log("R28CFG: 第二个数 \"%s\" 不是 0/1，按 1（拷 MV）", end);
                ok = false;
            }
        }
        ok = ok && (!end || *end == 0 || *end == '\r' || *end == '\n');
    }
    fclose(f);
    if (!ok) { Log("R28CFG: xess_proxy.r28.txt 首行 \"%s\" 不是 0~2 的整数，按 0（旧路径）", b); return; }
    g_r28CfgExplicit = true;
    if (v == 0) return;
    InterlockedExchange(&g_r28Mode, v);
    Log("R28CFG: r28=%ld mvEn=%ld", v, (long)InterlockedCompareExchange(&g_r28MvEn, 0, 0));
}
// A 侧（present 线程，C4KickLocked 内，C4 有重入守卫 ⇒ 单写者）。published=false 表示解码失败（空洞）。
// ===== r28 块2（2026-11-16）：票据环选槽（颜色单面）+ LEASE/ack + 块C =====
// 只在 r28=2 && B-4K+C4+NGX 时有效；r28<2 时调用点全部走旧路径，不执行任何函数体。
static inline bool g_r28Mode_live() {
    return InterlockedCompareExchange(&g_r28Mode, 0, 0) >= 2
        && g_bformOn && g_backendNgx;
}
// gate = epoch:16 | gen:8 | state:8
static inline uint8_t  R28GateState(LONG g) { return (uint8_t)(g & 0xFF); }
static inline uint8_t  R28GateGen(LONG g)   { return (uint8_t)((g >> 8) & 0xFF); }
static inline uint16_t R28GateEpoch(LONG g) { return (uint16_t)((g >> 16) & 0xFFFF); }
static inline LONG     R28MakeGate(uint16_t ep, uint8_t gen, uint8_t st) {
    return (LONG)((ULONG)ep << 16 | (ULONG)gen << 8 | (ULONG)st);
}
// r28 块2 辅助：通过指针延迟访问尚未定义的全局量（避免向前引用）
// g_frame 在约 :2330 定义；g_bbFe 在约 :5711 定义
// 在 R28BumpEpoch / R28Claim 内通过这两个函数读取，而不是直接引用变量名
static int     R28GetFrame();
static UINT64  R28GetBbDone();
// 实现放在 g_frame / g_bbFe 定义之后（文件尾附近，见 "R28BumpEpoch 延迟实现" 注释）

static LONG R28LastConsForEpoch(LONG epoch) {
    const UINT64 stamp = g_r28LastConsT.load();
    return (uint32_t)(stamp >> 32) == (uint32_t)epoch ? (LONG)(uint32_t)stamp : -1;
}

// 切代仅封存旧 READY；正由 A 写入或 B 租用/退休的槽保留所有权，由各自线程收尾。
static void R28BumpEpoch(const char* reason) {
    if (InterlockedCompareExchange(&g_r28Mode, 0, 0) == 0) return;
    const LONG ep = InterlockedIncrement(&g_r28Epoch);
    const uint16_t ep16 = (uint16_t)(ep & 0xFFFF);
    InterlockedExchange(&g_r28EpochFirstT, (LONG)R28GetFrame());
    InterlockedExchange(&g_r28LastPubT, -1);
    for (int i = 0; i < K; ++i) {
        LONG old = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
        if (R28GateState(old) == R_READY && R28GateEpoch(old) != ep16) {
            LONG want = R28MakeGate(ep16, R28GateGen(old), R_SEALED);
            InterlockedCompareExchange(&g_r28[i].gate, want, old);
        }
    }
    static LONG bumpN = 0;
    Log("R28TK: BUMP#%ld reason=%s epoch=%ld EpochFirstT=%ld", InterlockedIncrement(&bumpN),
        reason ? reason : "-", (long)ep, (long)R28GetFrame());
}

// R28PublishStats：每 300 轮打一行 R28TK: 计数（块3：补 xqFv2/bbFe/W.fe 完成值）
static void R28PublishStats() {
    static volatile LONG sn = 0;
    LONG n = InterlockedIncrement(&sn);
    if (n == 1 || (n % 300) == 0) {
        const UINT64 xqFv2snap = (UINT64)InterlockedCompareExchange64((volatile LONG64*)&g_xqFv2, 0, 0);
        const UINT64 bbDone    = R28GetBbDone();
        const UINT64 wfDone    = g_worker.fe ? g_worker.fe->GetCompletedValue() : 0;
        Log("R28TK: n=%ld DUP=%ld DROP_FULL=%ld OLD_EPOCH=%ld SEAL_SIG=%ld WAIT_FAIL=%ld NO_NEW=%ld noComp=%ld reclaimReady=%ld ACK_WATER=%ld DEV_REMOVED=%ld mvOkZero=%ld | xqFv2=%llu bbFe=%llu W.fe=%llu",
            n,
            InterlockedCompareExchange(&g_r28CntDup,      0,0),
            InterlockedCompareExchange(&g_r28CntDropFull, 0,0),
            InterlockedCompareExchange(&g_r28CntOldEpoch, 0,0),
            InterlockedCompareExchange(&g_r28CntSealSig,  0,0),
            InterlockedCompareExchange(&g_r28CntWaitFail, 0,0),
            InterlockedCompareExchange(&g_r28CntNoNew,    0,0),
            InterlockedCompareExchange(&g_r28CntNoComp,   0,0),
            InterlockedCompareExchange(&g_r28CntReclaimReady, 0,0),
            InterlockedCompareExchange(&g_r28CntAckWater, 0,0),
            InterlockedCompareExchange(&g_r28CntDevRem,   0,0),
            InterlockedCompareExchange(&g_r28CntMvOkZero, 0,0),
            (unsigned long long)xqFv2snap,
            (unsigned long long)bbDone,
            (unsigned long long)wfDone);
        // 2026-11-19 mvpair：同频（首条 + 每 300 轮）补一行配对统计，不进热路径
        Log("R28TK: mvPair reg=%ld hit(raw/canon/deep)=%ld/%ld/%ld sigFail=%ld evict=%ld c4(ok/rej)=%ld/%ld waitFail=%ld deepMode=%ld",
            InterlockedCompareExchange(&g_mvPairCntReg,     0,0),
            InterlockedCompareExchange(&g_mvPairCntRaw,     0,0),
            InterlockedCompareExchange(&g_mvPairCntCanon,   0,0),
            InterlockedCompareExchange(&g_mvPairCntDeep,    0,0),
            InterlockedCompareExchange(&g_mvPairCntSigFail, 0,0),
            InterlockedCompareExchange(&g_mvPairCntEvict,   0,0),
            InterlockedCompareExchange(&g_mvPairCntC4Ok,    0,0),
            InterlockedCompareExchange(&g_mvPairCntC4Rej,   0,0),
            InterlockedCompareExchange(&g_mvPairCntWaitFail,0,0),
            InterlockedCompareExchange(&g_mvPairDeepMode,   0,0));
    }
}

// R28Seal：Signal 失败时把槽置 SEALED（A 端 present 线程）
static void R28Seal(int slot, UINT64 bv) {
    if (slot < 0 || slot >= K) return;
    LONG old = InterlockedCompareExchange(&g_r28[slot].gate, 0, 0);
    uint8_t st = R28GateState(old);
    if (st != R_COLW && st != R_RESV) return;
    g_r28[slot].bvProducer = bv;
    InterlockedExchange(&g_r28[slot].gate,
        R28MakeGate(R28GateEpoch(old), R28GateGen(old), R_SEALED));
    InterlockedIncrement(&g_r28CntSealSig);
}

// R28PublishReady：Signal 成功后发布（A 端 present 线程）
// 只在持有 COLW 且 CAS 成功时才置 READY；CAS 失败不改状态（B 可能已抢走，视为 SEALED）
static void R28PublishReady(int slot, UINT64 fvColor) {
    if (slot < 0 || slot >= K) return;
    LONG old = InterlockedCompareExchange(&g_r28[slot].gate, 0, 0);
    if (R28GateState(old) != R_COLW) return;   // 不在 COLW → 不改
    g_r28[slot].fvColor = fvColor;
    g_r28[slot].pubQpc.store(TwoRadeonXeFg::NowQpc(), std::memory_order_release);
    MemoryBarrier();
    LONG want = R28MakeGate(R28GateEpoch(old), R28GateGen(old), R_READY);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    const int64_t traceFrame = g_r28[slot].T;
    const LONG observed = InterlockedCompareExchange(&g_r28[slot].gate, want, old);
    VulkanXeFgTrace::Stage("source_publish", {-1, traceFrame, 0}, fvColor,
                            observed == old ? S_OK : E_FAIL);
#else
    InterlockedCompareExchange(&g_r28[slot].gate, want, old);   // CAS 失败则放弃（B 已介入）
#endif
}

// R28Claim：A 端 present 线程。返回槽号 (0..K-1) 或 -1（DUP/DROP_FULL/旧epoch）。
static int R28Claim(int frame, LONG* colwGate) {
    // 被动 epoch bump（D6=B）：g_uiState.epoch 变化时 bump
    {
        LONG curUiEp = (LONG)g_uiState.epoch;
        LONG prev = InterlockedCompareExchange(&g_r28LastUiEp, curUiEp, curUiEp);
        if (prev != curUiEp) {
            InterlockedExchange(&g_r28LastUiEp, curUiEp);
            R28BumpEpoch("uiEpoch");
        }
    }
    const LONG curEpochFirstT = InterlockedCompareExchange(&g_r28EpochFirstT, 0, 0);
    if (!R28EpochAccept(frame, (int)curEpochFirstT)) {
        InterlockedIncrement(&g_r28CntOldEpoch); return -1;
    }
    const LONG lastPub = InterlockedCompareExchange(&g_r28LastPubT, 0, 0);
    if (frame <= (int)lastPub) {
        InterlockedIncrement(&g_r28CntDup); return -1;
    }
    const LONG  curEp  = InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    const uint16_t ep16 = (uint16_t)(curEp & 0xFFFF);
    const UINT64 bbDone = R28GetBbDone();
    const UINT64 xqDone = g_xqFe2 ? g_xqFe2->GetCompletedValue() : 0;
    const bool fencesValid = bbDone != UINT64_MAX && xqDone != UINT64_MAX;
    const auto tryReserve = [&](int i, LONG gate) {
        const uint8_t newGen = (uint8_t)(R28GateGen(gate) + 1);
        const LONG want = R28MakeGate(ep16, newGen, R_RESV);
        if (InterlockedCompareExchange(&g_r28[i].gate, want, gate) != gate) return false;
        g_r28[i].T = frame; g_r28[i].fvColor = 0; g_r28[i].leaseRv = 0; g_r28[i].mvOk = 0; g_r28[i].depOk = 0;
        g_r28[i].hudlessOk = 0; g_r28[i].uiOk = 0;
        InterlockedExchange(&g_r28LastPubT, (LONG)frame);
        *colwGate = R28MakeGate(ep16, newGen, R_COLW);
        InterlockedExchange(&g_r28[i].gate, *colwGate);
        return true;
    };

    // 先用 FREE/已退休 SEALED。B 的 RETIRING 只能由 B 在自己的围栏完成后释放。
    for (int i = 0; i < K; ++i) {
        const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
        const uint8_t st = R28GateState(gate);
        if ((st == R_FREE || (st == R_SEALED && fencesValid &&
             bbDone >= g_r28[i].bvProducer && g_r28[i].leaseRv == 0)) && tryReserve(i, gate))
            return i;
    }

    if (fencesValid) {
        const LONG lastCons = R28LastConsForEpoch(curEp);
        int protectSlot = -1, protectT = (int)lastCons;
        // 同一轮完成快照；先找本代最新且未消费的已完成票。
        for (int i = 0; i < K; ++i) {
            const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
            if (R28GateState(gate) != R_READY || R28GateEpoch(gate) != ep16) continue;
            const UINT64 fv = g_r28[i].fvColor;
            const int t = g_r28[i].T;
            if (fv && fv <= xqDone && t > protectT) { protectSlot = i; protectT = t; }
        }
        int oldestSlot = -1, oldestT = 0;
        LONG oldestGate = 0;
        for (int i = 0; i < K; ++i) {
            if (i == protectSlot) continue;
            const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
            if (R28GateState(gate) != R_READY) continue;
            const UINT64 fv = g_r28[i].fvColor;
            if (!fv || fv > xqDone) continue;
            const int t = g_r28[i].T;
            if (R28GateEpoch(gate) == ep16 && t > lastCons && (protectSlot < 0 || t >= protectT)) continue;
            if (oldestSlot < 0 || t < oldestT) { oldestSlot = i; oldestT = t; oldestGate = gate; }
        }
        if (oldestSlot >= 0 && tryReserve(oldestSlot, oldestGate)) {
            InterlockedIncrement(&g_r28CntReclaimReady);
            return oldestSlot;
        }
    }
    InterlockedIncrement(&g_r28CntDropFull); return -1;
}

// C4 建套/录制失败时，只有本次尚未提交的 COLW 可以直接释放。
struct R28UnsubmittedClaim {
    int slot = -1;
    LONG gate = 0;
    ~R28UnsubmittedClaim() {
        if (slot < 0) return;
        const LONG want = R28MakeGate(R28GateEpoch(gate), R28GateGen(gate), R_FREE);
        InterlockedCompareExchange(&g_r28[slot].gate, want, gate);
    }
};

// B worker 线程用的 lease 快照（栈上分配，不跨线程）
struct R28BSnapshot { int slot; int T; UINT64 fvColor; LONG leaseGate; };

// 尚未录制/提交任何读取该槽的 GPU 命令，按本次租约精确退租。
static void R28BReleaseUnused(const R28BSnapshot& s) {
    if (s.slot < 0) return;
    const LONG want = R28MakeGate(R28GateEpoch(s.leaseGate), R28GateGen(s.leaseGate), R_FREE);
    InterlockedCompareExchange(&g_r28[s.slot].gate, want, s.leaseGate);
}

// R28BClaimSnapshot：B worker 线程。只选生产 GPU 已完成的本代新票。
static int R28BClaimSnapshot(Worker& W, R28BSnapshot* s) {
    *s = { -1, -1, 0, 0 };
    const UINT64 prodDone = W.xferFe ? W.xferFe->GetCompletedValue() : 0;
    if (prodDone == UINT64_MAX) {
        InterlockedIncrement(&g_r28CntDevRem);
        NrHardFail("Fence device lost (r28 producer)");
        return -1;
    }
    const LONG curEp = InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    const uint16_t ep16 = (uint16_t)(curEp & 0xFFFF);
    const LONG lastCons = R28LastConsForEpoch(curEp);
    const bool fifoOrder = (g_diagForceFifo >= 0)
        ? (g_diagForceFifo != 0)
        : (BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed)) >= 2);
    // 浅传送带上限（<= 2 帧）：开启 XeFG 时按顺序取帧，但如果 R28 里已堆积 >= 3 帧未读完，
    // 主动跳到最新前 1 帧（maxReadyT - 1），既避免积压滚雪球导致 100ms 延迟，又让连续性检测立刻察觉掉帧并触发自动降锁帧。
    int minTargetT = (int)lastCons + 1;
    if (fifoOrder) {
        int maxReadyT = -1;
        for (int i = 0; i < K; ++i) {
            const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
            if (R28GateState(gate) != R_READY || R28GateEpoch(gate) != ep16) continue;
            const int t = g_r28[i].T;
            if (t <= (int)lastCons) continue;
            const UINT64 fv = g_r28[i].fvColor;
            if (!fv || fv > prodDone) continue;
            if (t > maxReadyT) maxReadyT = t;
        }
        if (maxReadyT > (int)lastCons + 2) {
            minTargetT = maxReadyT - 1;
        }
    }
    int bestSlot = -1, bestT = (int)lastCons;
    LONG bestGate = 0;
    UINT64 bestFv = 0;
    bool hasIncomplete = false;
    for (int i = 0; i < K; ++i) {
        const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
        if (R28GateState(gate) != R_READY || R28GateEpoch(gate) != ep16) continue;
        const int t = g_r28[i].T;
        if (t < minTargetT) continue;
        if (!fifoOrder && bestSlot >= 0 && t <= bestT) continue;
        if (fifoOrder && bestSlot >= 0 && t >= bestT) continue;
        const UINT64 fv = g_r28[i].fvColor;
        if (!fv || fv > prodDone) { hasIncomplete = true; continue; }
        bestT = t; bestSlot = i; bestGate = gate; bestFv = fv;
    }
    if (bestSlot < 0) {
        if (hasIncomplete) InterlockedIncrement(&g_r28CntNoComp);
        InterlockedIncrement(&g_r28CntNoNew);
        return -1;
    }
    // 用扫描时的 gate 做 CAS 期望值；A 同时回收时不可误租新一代内容。
    const LONG want = R28MakeGate(ep16, R28GateGen(bestGate), R_LEASED);
    if (InterlockedCompareExchange(&g_r28[bestSlot].gate, want, bestGate) != bestGate) {
        InterlockedIncrement(&g_r28CntNoNew); return -1;
    }
    const R28BSnapshot claimed = { bestSlot, bestT, bestFv, want };
    if (InterlockedCompareExchange(&g_r28Epoch, 0, 0) != curEp) {
        R28BReleaseUnused(claimed);
        InterlockedIncrement(&g_r28CntNoNew);
        return -1;
    }
    g_r28LastConsT.store(((UINT64)(uint32_t)curEp << 32) | (uint32_t)bestT);
    *s = claimed;
    return bestSlot;
}

#ifdef TWO_RADEON_NR_VULKAN_WORKER
static UINT64 R28BNextPendingFv(const Worker& W) {
    const UINT64 prodDone = W.xferFe ? W.xferFe->GetCompletedValue() : 0;
    if (prodDone == UINT64_MAX) return 0;
    const LONG curEp = InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    const uint16_t ep16 = (uint16_t)(curEp & 0xFFFF);
    const LONG lastCons = R28LastConsForEpoch(curEp);
    UINT64 earliestFv = 0;
    for (int i = 0; i < K; ++i) {
        const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
        if (R28GateState(gate) != R_READY || R28GateEpoch(gate) != ep16) continue;
        if (g_r28[i].T <= (int)lastCons) continue;
        const UINT64 fv = g_r28[i].fvColor;
        if (!fv || fv <= prodDone) return 0;
        if (!earliestFv || fv < earliestFv) earliestFv = fv;
    }
    return earliestFv;
}

static bool R28BHasUnconsumedReady() {
    const LONG curEp = InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    const uint16_t ep16 = (uint16_t)(curEp & 0xFFFF);
    const LONG lastCons = R28LastConsForEpoch(curEp);
    for (int i = 0; i < K; ++i) {
        const LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
        if (R28GateState(gate) == R_READY && R28GateEpoch(gate) == ep16 &&
            g_r28[i].T > (int)lastCons && g_r28[i].fvColor != 0)
            return true;
    }
    return false;
}
#endif

// R28BPollAck：B worker 每轮开头调用。处理 RETIRING→FREE 和 UINT64_MAX→NrHardFail
static void R28BPollAck() {
    if (InterlockedCompareExchange(&g_r28Mode, 0, 0) < 2) return;
    for (int i = 0; i < K; ++i) {
        LONG gate = InterlockedCompareExchange(&g_r28[i].gate, 0, 0);
        uint8_t st = R28GateState(gate);
        // 处理 RETIRING → FREE
        if (st == R_RETIRING) {
            UINT64 lr = g_r28[i].leaseRv;
            if (lr == 0) continue;
            Worker& W = g_worker;
            UINT64 done = W.fe ? W.fe->GetCompletedValue() : 0;
            if (done == UINT64_MAX) {
                InterlockedIncrement(&g_r28CntDevRem);
                NrHardFail("Fence device lost (r28 B)");
                return;
            }
            if (done >= lr) {
                LONG want = R28MakeGate(R28GateEpoch(gate), R28GateGen(gate), R_FREE);
                if (InterlockedCompareExchange(&g_r28[i].gate, want, gate) == gate) {
                    g_r28[i].leaseRv = 0;
                    InterlockedIncrement(&g_r28CntAckWater);
                }
            }
            continue;
        }
        // 防御性处理带 B 租约的 SEALED：B 确认自己的围栏后清 leaseRv，A 再判生产退休。
        if (st == R_SEALED) {
            UINT64 lr = g_r28[i].leaseRv;
            if (lr == 0) continue;
            Worker& W = g_worker;
            UINT64 done = W.fe ? W.fe->GetCompletedValue() : 0;
            if (done == UINT64_MAX) {
                InterlockedIncrement(&g_r28CntDevRem);
                NrHardFail("Fence device lost (r28 B sealed)");
                return;
            }
            if (done >= lr) {
                // gen+1 防止 ABA；保留 SEALED 状态（A 侧会按 bvProducer 决定是否回收）
                g_r28[i].leaseRv = 0;   // 清零后 A 才能用 leaseRv==0 条件回收
            }
        }
    }
    R28PublishStats();
}

// Worker-owned metadata. A mode switch also bumps r28's epoch; B1 only reads the generations.
static void UiGateFillSnap(UiGateStatePacket* snap);
struct BCompStamp {
    unsigned modelGeneration = 0;
    UINT64 composeFv = 0;
    UINT64 lastPresentFv = 0;    // any submitted copy/XeFG read on g_bpQ, even if DXGI Present later fails
    UINT uiEpoch = 0;
    LONG modeEpoch = 0;
    bool direct4k = false;
    bool hadValidPresent = false;
    // XeFG post-NR handoff metadata
    INT64 realFrameId = -1;
    INT64 srcArrivalQpc = 0;   // 主卡封槽 QPC，仅用于 PhaseClock/步调对齐真实游戏帧节拍
    INT64 hudStartQpc = 0;     // 副卡在 xferFe 完成后认领槽位的 QPC，用于纯实测 B+FG 附加延迟（避免重复计入主卡渲染时间）
    float realDtMs = 16.6f;
    float jx = 0.0f, jy = 0.0f;
    float mvScaleX = 1.0f, mvScaleY = 1.0f;
    bool depInv = false;
    int hdrMode = 0;
    bool mvOk = false;
    bool depOk = false;
    bool hasGameHudless = false;
    UINT depW = 0, depH = 0;
    UINT mvW = 0, mvH = 0;
};
static BCompStamp g_bCompStamp[kBCompSlots];
static std::atomic<bool> g_bpSyncBroken{false};

static UINT BformUiEpoch() {
    UiGateStatePacket snap{};
    UiGateFillSnap(&snap);
    return snap.epoch;
}

static int BformPickFreeCompSlot(int lastCompSlot) {
    const UINT64 bpDone = g_bpFe ? g_bpFe->GetCompletedValue() : UINT64_MAX;
    int unpinnedFallback = -1;
    for (int step = 1; step <= kBCompSlots; ++step) {
        const int cand = (lastCompSlot + step) % kBCompSlots;
        if (g_bSlotPin[cand].load(std::memory_order_acquire) != 0) continue;
        if (unpinnedFallback < 0) unpinnedFallback = cand;
        const UINT64 need = g_bCompStamp[cand].lastPresentFv;
        if (!need || bpDone == UINT64_MAX || bpDone >= need) return cand;
    }
    return (unpinnedFallback >= 0) ? unpinnedFallback : ((lastCompSlot + 1) % kBCompSlots);
}

static bool BformWaitPresentReads(Worker& W, int slot, bool useUpscaled) {
    (void)useUpscaled;
    if (g_bpSyncBroken) return false;
    // Wait until PresentThread releases its CPU pin on this slot (never silently overwrite a live XeFG slot)
    if (g_bSlotPin[slot].load(std::memory_order_acquire) > 0) {
        const ULONGLONG t0 = GetTickCount64();
        while (g_bSlotPin[slot].load(std::memory_order_acquire) > 0 &&
               !g_bpSyncBroken && !W.quit &&
               (GetTickCount64() - t0) < 500) {
            Sleep(1);
        }
        if (g_bSlotPin[slot].load(std::memory_order_acquire) > 0) {
            LogWarn("BFORM-SYNC: slot %d still pinned by PresentThread after 500ms, skipping overwrite", slot);
            return false;
        }
    }
    // Present may have failed to signal while the worker was waiting for the pin.
    if (g_bpSyncBroken) return false;
    const UINT64 need = g_bCompStamp[slot].lastPresentFv;
    if (!need) return true;
    if (g_bpFe) {
        const UINT64 completed = g_bpFe->GetCompletedValue();
        if (completed != UINT64_MAX &&
            (completed >= need || SUCCEEDED(W.q->Wait(g_bpFe.Get(), need)))) return true;
    }
    g_bpSyncBroken = true;
    NrHardFail("B1: worker wait for present copy failed");
    return false;
}

static int BformCompletedSlot(Worker& W, UINT uiEpoch, LONG modeEpoch) {
    const UINT64 completed = W.fe->GetCompletedValue();
    if (completed == UINT64_MAX) return -1;
    int best = -1;
    for (int i = 0; i < kBCompSlots; ++i) {
        const auto& s = g_bCompStamp[i];
        if (!s.hadValidPresent || !s.composeFv || s.composeFv > completed ||
            s.uiEpoch != uiEpoch || s.modeEpoch != modeEpoch || !s.direct4k) continue;
        if (best < 0 || s.composeFv > g_bCompStamp[best].composeFv) best = i;
    }
    return best;
}

static const char* kDetailStabHlsl = R"(
Texture2D<float4> Proxy : register(t0);
Texture2D<float4> Network : register(t1);
Texture2D<float2> Motion : register(t2);
Texture2D<float4> HistoryIn : register(t3);
RWTexture2D<float4> HistoryOut : register(u0);
RWTexture2D<float4> Output : register(u1);
cbuffer DetailStability : register(b0) {
  float Alpha;
  uint HistoryValid;
  float2 MotionScale;  // network pixels per MV unit
};

static const float3 kW = float3(0.212639, 0.715169, 0.072192);
float3 SrgbEncode(float3 color) {
  color = saturate(color);
  return color <= 0.0031308
      ? color * 12.92
      : 1.055 * pow(color, 1.0 / 2.4) - 0.055;
}

float3 SrgbDecode(float3 color) {
  color = saturate(color);
  return color <= 0.04045
      ? color / 12.92
      : pow((color + 0.055) / 1.055, 2.4);
}

float ProxyFloorTrust(float3 proxy_linear) {
  const float m = max(proxy_linear.x, max(proxy_linear.y, proxy_linear.z));
  return smoothstep(1.0 / 1024.0, 1.0 / 64.0, m);
}

float3 CleanRgb(float3 texel) {
    return ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
}

float4 ReadDetail(int2 pixel, out float3 pLin, out float3 nLin, out float4 n) {
  pLin = SrgbDecode(CleanRgb(Proxy.Load(int3(pixel, 0)).rgb));
  n = Network.Load(int3(pixel, 0));
  nLin = SrgbDecode(CleanRgb(n.rgb));
  const float3 edit = log2(max(nLin, 1.0 / 1024.0)) - log2(max(pLin, 1.0 / 1024.0));
  return float4(edit, log2(max(dot(pLin, kW), 1e-8)));
}

groupshared float4 g_value[18][18];

[numthreads(16, 16, 1)]
void DetailStabCS(uint3 dispatch_id : SV_DispatchThreadID, uint3 group_thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
  uint2 NrSize;
  Network.GetDimensions(NrSize.x, NrSize.y);
  const int2 pixel = int2(dispatch_id.xy);
  const bool clip = HistoryValid != 0u;
  float3 pLin, nLin;
  float4 n;
  const float4 current = ReadDetail(clamp(pixel, 0, int2(NrSize) - 1), pLin, nLin, n);
  if (clip) {
    g_value[group_thread.y + 1u][group_thread.x + 1u] = current;
    const uint k = group_thread.y * 16u + group_thread.x;
    if (k < 68u) {
      const int2 at = k < 18u ? int2(k, 0) : k < 36u ? int2(k - 18u, 17) : k < 52u ? int2(0, k - 35u) : int2(17, k - 51u);
      const int2 origin = int2(group.xy) * 16 - 1;
      const int2 neighbour = clamp(origin + at, 0, int2(NrSize) - 1);
      float3 unusedP, unusedN;
      float4 unusedRaw;
      g_value[at.y][at.x] = ReadDetail(neighbour, unusedP, unusedN, unusedRaw);
    }
    GroupMemoryBarrierWithGroupSync();
  }
  if (any(dispatch_id.xy >= NrSize)) return;
  float4 filtered = current;
  if (clip) {
      float2 previous = float2(pixel);
      float2 mv = Motion.Load(int3(pixel, 0));
      if ((asuint(mv.x) & 0x7F800000u) == 0x7F800000u) mv.x = 0.0;
      if ((asuint(mv.y) & 0x7F800000u) == 0x7F800000u) mv.y = 0.0;
      previous += mv * MotionScale;
      const float2 limit = float2(NrSize) - 0.5;
      const bool onscreen = all(previous >= -0.5) && all(previous <= limit);
      const float2 pos = clamp(previous, 0.0, float2(NrSize - 1u));
      const uint2 h0 = uint2(floor(pos));
      const uint2 h1 = min(h0 + 1u, NrSize - 1u);
      const float2 f = pos - float2(h0);
      const float4 q00 = HistoryIn.Load(int3(h0, 0));
      const float4 q10 = HistoryIn.Load(int3(h1.x, h0.y, 0));
      const float4 q01 = HistoryIn.Load(int3(h0.x, h1.y, 0));
      const float4 q11 = HistoryIn.Load(int3(h1, 0));
      const float4 history = q00 * (1.0 - f.x) * (1.0 - f.y) + q10 * f.x * (1.0 - f.y)
          + q01 * (1.0 - f.x) * f.y + q11 * f.x * f.y;
      float4 lo = current;
      float4 hi = current;
      for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
          if (dx == 0 && dy == 0) continue;
          const int2 at = int2(group_thread.xy) + 1 + int2(dx, dy);
          const float4 value = g_value[at.y][at.x];
          lo = min(lo, value);
          hi = max(hi, value);
        }
      }
      const float input_change = max(max(lo.a - history.a, history.a - hi.a), 0.0);
      const float confidence = onscreen ? 1.0 - smoothstep(0.1, 0.3, input_change) : 0.0;
      const float beta = max(Alpha, 1.0 - confidence);
      const float4 clipped = clamp(history, lo, hi);
      filtered = clipped + beta * (current - clipped);
  }
  HistoryOut[pixel] = float4(filtered.rgb, current.a);
  const float3 nOut = nLin * exp2(ProxyFloorTrust(pLin) * (filtered.rgb - current.rgb));
  Output[pixel] = float4(SrgbEncode(nOut), n.a);
}
)";

static ComPtr<ID3D12RootSignature> MakePostRoot(ID3D12Device* dev, UINT numSrv, UINT numUav, UINT numConstants) {
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = numSrv;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = numUav;
    D3D12_ROOT_PARAMETER parameters[3]{};
    for (UINT i = 0; i < 2; ++i) {
        parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[i].DescriptorTable = {1, &ranges[i]};
    }
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[2].Constants.Num32BitValues = numConstants;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 3;
    desc.pParameters = parameters;
    ComPtr<ID3DBlob> sig;
    ComPtr<ID3D12RootSignature> rs;
    if (SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, nullptr)))
        dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&rs));
    return rs;
}

static ComPtr<ID3D12PipelineState> MakePostPso(ID3D12Device* dev, ID3D12RootSignature* rs,
                                              const char* source, const char* entry) {
    ComPtr<ID3DBlob> shader, error;
    if (FAILED(D3DCompile(source, strlen(source), entry, nullptr, nullptr, entry, "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &error))) {
        Log("%s: shader compile failed: %s", entry, error ? static_cast<const char*>(error->GetBufferPointer()) : "");
        return {};
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs;
    desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)))) Log("%s: PSO creation failed", entry);
    return pso;
}

static bool EnsureDetailStability(Worker& W, const D3D12_RESOURCE_DESC& shape) {
    if (!W.detPso) {
        W.detRs = MakePostRoot(W.dev.Get(), 4, 2, 4);
        if (!W.detRs) return false;
        W.detPso = MakePostPso(W.dev.Get(), W.detRs.Get(), kDetailStabHlsl, "DetailStabCS");
        if (!W.detPso) return false;
    }
    if (!W.detHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(W.dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&W.detHeap)))) return false;
    }
    if (W.detOut) {
        const auto old = W.detOut->GetDesc();
        if (old.Width == shape.Width && old.Height == shape.Height && old.Format == shape.Format) return true;
        const auto composeFence = W.ngx[NgxCompose].lastFv;
        if (composeFence && !WaitWFence(composeFence, kWorkerWaitMs)) return false;
    }
    W.detHistValid = false;
    W.detHistIdx = 0;
    W.detHist[0] = MakeTex(W.dev.Get(), UINT(shape.Width), shape.Height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_STATE_COMMON, true);
    W.detHist[1] = MakeTex(W.dev.Get(), UINT(shape.Width), shape.Height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_STATE_COMMON, true);
    W.detOut = W.detHist[0] && W.detHist[1]
        ? MakeTex(W.dev.Get(), UINT(shape.Width), shape.Height, shape.Format, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true)
        : nullptr;
    return W.detOut != nullptr;
}

static ID3D12Resource* RecordDetailStability(Worker& W, ID3D12Resource* input, ID3D12Resource* answer,
                                            bool reset) {
    const bool enabled = g_detailStability.load(std::memory_order_relaxed) != 0;
    if (reset || !enabled) W.detHistValid = false;
    if (!enabled || !W.vel) return answer;
    const auto shape = answer->GetDesc();
    if (!EnsureDetailStability(W, shape)) {
        W.detHistValid = false;
        return answer;
    }
    auto* cl = W.cl.Get();
    auto* histIn = W.detHist[W.detHistIdx].Get();
    auto* histOut = W.detHist[W.detHistIdx ^ 1u].Get();
    Barrier(cl, answer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, histIn, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, histOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const UINT inc = W.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = W.detHeap->GetCPUDescriptorHandleForHeapStart();
    for (auto* resource : {input, answer, W.vel.Get(), histIn}) {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = resource->GetDesc().Format;
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Texture2D.MipLevels = 1;
        W.dev->CreateShaderResourceView(resource, &desc, cpu);
        cpu.ptr += inc;
    }
    for (auto* resource : {histOut, W.detOut.Get()}) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
        desc.Format = resource->GetDesc().Format;
        desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        W.dev->CreateUnorderedAccessView(resource, nullptr, &desc, cpu);
        cpu.ptr += inc;
    }
    ID3D12DescriptorHeap* heaps[] = {W.detHeap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(W.detRs.Get());
    cl->SetPipelineState(W.detPso.Get());
    const auto gpu = W.detHeap->GetGPUDescriptorHandleForHeapStart();
    cl->SetComputeRootDescriptorTable(0, gpu);
    cl->SetComputeRootDescriptorTable(1, {gpu.ptr + UINT64(inc) * 4u});
    struct { float alpha; UINT valid; float x, y; } constants{
        g_detailStabAlpha.load(std::memory_order_relaxed), W.detHistValid ? 1u : 0u, W.ngxMvX, W.ngxMvY
    };
    cl->SetComputeRoot32BitConstants(2, 4, &constants, 0);
    cl->Dispatch((UINT(shape.Width) + 15) / 16, (shape.Height + 15) / 16, 1);
    if (!W.detDispatchLogged) {
        W.detDispatchLogged = true;
        Log("NR-DETAIL: DetailStabCS recorded %ux%u", UINT(shape.Width), shape.Height);
    }
    Barrier(cl, histOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, histIn, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, answer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    W.detHistIdx ^= 1u;
    W.detHistValid = true;
    return W.detOut.Get();
}

static std::atomic<bool> g_guidelessActive{false};
static void QueueWorkerFrame(int frame, int slot) {
    std::lock_guard<std::mutex> lock(g_worker.m);
    if (g_worker.pauseReq || g_netRebuilding.load() || g_hardFail) return;
    g_worker.inIndex = slot;
    g_worker.inFrame = frame;
    g_worker.f9Dispatch = frame;
    g_worker.hasIn = true;
    g_worker.cv.notify_one();
}

static void WorkerMain() {
    nr::hudcap::WorkerScope excludeFromGameCapture;
    Worker& W = g_worker;
    int lastCompSlot = kBCompSlots - 1;
    NrInputCapture::Recorder inputCapture(std::filesystem::path(ModuleDir()) / "dlssnr-amd-capture", Log);
    NrMultiLayer::InspectGpu inspectGpu;
    NrMultiLayer::PerLayerGpuTimer layerTimer;
    cfx::WorkerD3D12Filter cameraFilter;
    cfx::logg::SetSink([](const char* line) { Log("CameraFilters: %s", line); });
    cfx::filter::EnsureInitialized();
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    g_vkOnWorkerThread = true;
    TraceLoggingRegister(VulkanXeFgTrace::provider);
    static VulkanXeFgTrace::GuideSamples guideSamples;
#endif
    UINT lastHdrRebuildGen = g_bHdrRebuildGen.load(std::memory_order_acquire);
    while (true) {
        int idx = -1, frameId = -1;
        for (;;) {
            bool needPause = false, haveJob = false;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            bool updateOverlay = false;
#endif
            {
                std::unique_lock<std::mutex> lk(W.m);
                if (!W.pauseReq) W.cv.wait(lk, [&] {
                    return W.quit || W.pauseReq || W.hasIn
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                        || W.overlayUpdate
#endif
                        ;
                });
                if (W.quit) break;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                updateOverlay = W.overlayUpdate;
                W.overlayUpdate = false;
#endif
                if (W.pauseReq) {
                    needPause = true;
                } else if (W.hasIn) {
                    idx = W.inIndex; frameId = W.inFrame; W.hasIn = false;
                    haveJob = true;
                }
            }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            if (updateOverlay) ApplyOverlay();
#endif
            if (needPause) {
                std::unique_lock<std::mutex> lk(W.m);
                W.pausedAck = true;
                W.hasIn = false;
                W.pausedCv.notify_all();
                W.cv.wait(lk, [&] { return W.quit || !W.pauseReq; });
                W.pausedAck = false;
                if (W.quit) break;
                continue;
            }
            if (haveJob) break;
        }
        if (W.quit) break;
        g_tlIter = InterlockedIncrement(&g_workerIter);
        g_tlFrame = frameId;
        if(NrR3::enabled()){NrR3::localFrame=frameId;NrR3::worker.store(frameId);}
        g_tlPhase = "begin";
        BtTrace("WORKER_BEGIN", frameId, "begin",
                "iter=%ld input_slot=%d b_on=%d stage=%d run_state=-1 starved=%d",
                g_tlIter, idx, (int)g_bformOn, g_bformStage, (int)g_bStarved);
        auto t0 = Clock::now();
        if (g_bpSyncBroken) break;

        if (g_backendNgx) {
            ID3D12Resource* po = nullptr;
            const UINT uiEpoch = BformUiEpoch();
            const LONG modeEpoch = InterlockedCompareExchange(&g_r28Epoch, 0, 0);
            const bool r28Live = g_r28Mode_live();
            bool bPrep = false, bMvOk = false, bDepOk = false, bAttempted = false;
            bool decOk = true;
            int decSlot = -1; UINT64 r28WaitFv = 0; bool r28LeaseOk = false;
            {
                const UINT curHdrGen = g_bHdrRebuildGen.load(std::memory_order_acquire);
                if (curHdrGen != lastHdrRebuildGen) {
                    if (!BformResetWorkerResources()) {
                        NrHardFail("B HDR rebuild: GPU did not retire the old resources");
                        break;
                    }
                    cameraFilter.Reset();
                    lastHdrRebuildGen = curHdrGen;
                }
            }
            const bool bUseFp16 = (g_bHdrMode != 0);
            R28BSnapshot r28s{ -1, -1, 0, 0 };
            g_tlDecodeWaitEnqueued = 0;
            if (g_bformReady && g_upBufW && (bUseFp16 ? W.colorFp16 : W.color) && g_bformStage >= 3 && UiGateAllowsNr() &&
                BformBEnsureDS(W.dev.Get())) {
                bAttempted = true;
                R28BPollAck();
                static bool xfTriedNgx = false;
                if (!W.xferFe && g_xqShare && !xfTriedNgx) {
                    xfTriedNgx = true;
                    if (FAILED(W.dev->OpenSharedHandle(g_xqShare, IID_PPV_ARGS(W.xferFe.GetAddressOf()))))
                        Log("XFER: B 端打开共享围栏失败（%s）", r28Live ? "r28 不认领" : "退回靠滞后");
                    else Log("XFER: B 端已接上跨卡就绪围栏");
                }
                if (r28Live) {
                    decSlot = R28BClaimSnapshot(W, &r28s);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                    if (decSlot < 0 && W.xferFe && g_vkXferWaitEv && g_vkWakeEv) {
                        const UINT64 waitFv = R28BNextPendingFv(W);
                        if (waitFv > 0) {
                            ResetEvent(g_vkXferWaitEv);
                            if (SUCCEEDED(W.xferFe->SetEventOnCompletion(waitFv, g_vkXferWaitEv))) {
                                HANDLE evs[2] = { g_vkXferWaitEv, g_vkWakeEv };
                                WaitForMultipleObjects(2, evs, FALSE, 25);
                            }
                            bool abortWait = false;
                            {
                                std::lock_guard<std::mutex> lk(W.m);
                                abortWait = W.quit || W.pauseReq || W.overlayUpdate;
                            }
                            if (!abortWait && !InterlockedCompareExchange(&g_hardFail, 0, 0)) {
                                R28BPollAck();
                                decSlot = R28BClaimSnapshot(W, &r28s);
                            }
                        }
                    }
#endif
                    if (decSlot >= 0) { r28WaitFv = r28s.fvColor; r28LeaseOk = true; }
                } else {
                    decSlot = (g_upLastSlot + K - 1) % K;
                    r28LeaseOk = true;
                }
                if (g_hotDiagOn) {
                    static volatile LONG d1n = 0;
                    LONG n = InterlockedIncrement(&d1n);
                    if (n == 1 || (n % 60) == 0)
                        Log("HOTDIAG D1 n=%ld iter=%ld frame=%d upLastSlot=%d decSlot=%d c4LastOkFrame=%d c4LastOkSlot=%d "
                            "tag=%d,%d,%d,%d,%d,%d rd=%llu,%llu,%llu,%llu,%llu,%llu",
                            n, g_tlIter, (int)g_tlFrame, (int)g_upLastSlot, decSlot,
                            (int)g_c4LastOkFrame, (int)g_c4LastOkSlot,
                            (int)g_slotTag[0].frame, (int)g_slotTag[1].frame, (int)g_slotTag[2].frame,
                            (int)g_slotTag[3].frame, (int)g_slotTag[4].frame, (int)g_slotTag[5].frame,
                            (unsigned long long)g_slotReadyFv[0], (unsigned long long)g_slotReadyFv[1],
                            (unsigned long long)g_slotReadyFv[2], (unsigned long long)g_slotReadyFv[3],
                            (unsigned long long)g_slotReadyFv[4], (unsigned long long)g_slotReadyFv[5]);
                }
                if (r28Live && r28LeaseOk) {
                    const HRESULT hrWait = W.q->Wait(W.xferFe.Get(), r28WaitFv);
                    if (FAILED(hrWait)) {
                        InterlockedIncrement(&g_r28CntWaitFail);
                        R28BReleaseUnused(r28s);
                        r28s.slot = -1;
                        r28LeaseOk = false; decSlot = -1;
                    } else {
                        g_tlDecodeWaitEnqueued = 1;
                    }
                }
            }
            const bool holdNoNew = r28Live && !r28LeaseOk;
            if (r28Live && InterlockedCompareExchange(&g_hardFail, 0, 0)) {
                R28BReleaseUnused(r28s);
                break;
            }
            if (!bAttempted || holdNoNew) {
                R28BReleaseUnused(r28s);
                continue;
            }
            auto& model=NrNvModel::worker;
            const bool nativeNv=NrBackend::nvidia();
            const auto ticket=NrNvModel::requested.load();
            if(nativeNv && model.needsChange(ticket)){
                if(!model.restoring && NrNvModel::value(ticket)!=0 && NrNvModel::supported.load()!=1){
                    model.reject(ticket,model.active);
                    Log("NV model unsupported preset=%d",NrNvModel::value(ticket));
                }else{
                    UINT64 lastUse=0;
                    for(const auto& batch:W.ngx) lastUse=(std::max)(lastUse,batch.lastFv);
                    const auto before=GetTickCount64();
                    if(!WaitWFence(lastUse,kWorkerWaitMs)){
                        R28BReleaseUnused(r28s);
                        NrHardFail("NV model: prior submissions not drained");
                        break;
                    }
                    if (!NgxRetireNvModel()) {
                        R28BReleaseUnused(r28s);
                        NrHardFail("NV model: retirement queue unavailable");
                        break;
                    }
                    model.begin(ticket);
                    W.forceHistoryReset=true;
                    W.detHistValid=false;
                    g_fastEngine.InvalidateHistory();
                    Log("NV model request=%llu preset=%d generation=%u restore=%d drain_ms=%llu",
                        ticket>>2,model.active,model.generation,int(model.restoring),GetTickCount64()-before);
                }
            }
            if (!ResetNgxBatch(W, NgxEval, "eval")) {
                R28BReleaseUnused(r28s);
                continue;
            }
            // ResetNgxBatch has already waited for the previous NgxEval fence.
            layerTimer.CollectCompleted();
            layerTimer.Ensure(W.dev.Get(), W.q.Get());
            auto& gpuTimer=NrGpuTiming::eval;
            const bool timeEval=g_hudOn.load(std::memory_order_relaxed);
            if(gpuTimer.collect(W.fe.Get()) && timeEval){
                const auto s=gpuTimer.snapshot();
                Log("NR-GPU %s %ux%u fmt=%u slots=%u n=%u eval_ms avg=%.3f p50=%.3f p95=%.3f p99=%.3f",
                    NrGpuTiming::label(s.key),s.key.width,s.key.height,s.key.format,s.key.slots,
                    s.count,s.avg,s.p50,s.p95,s.p99);
            }
            if(!timeEval) gpuTimer.off();
            const auto processing = CurrentProcessing();
            const bool bRawUpstreamHdr = (g_bHdrMode != 0 && processing.mode != NrProcessing::Current && NgxBackendHasHdrProcessing());
            const bool bUsePqNgx = (bRawUpstreamHdr && g_bHdrMode == 2 && W.colorPq != nullptr);
            const int bSlot = BformPickFreeCompSlot(lastCompSlot);
            const INT64 workerClaimQpc = TwoRadeonXeFg::NowQpc();
            const INT64 pubQpc = (r28Live && decSlot >= 0 && decSlot < K)
                ? g_r28[decSlot].pubQpc.load(std::memory_order_acquire) : 0;
            const INT64 bArrivalQpc = (pubQpc > 0) ? pubQpc : workerClaimQpc;
            const INT64 bRealFrameId = (r28Live && decSlot >= 0 && decSlot < K)
                ? (INT64)g_r28[decSlot].T
                : ((decSlot >= 0 && decSlot < K) ? (INT64)g_slotTag[decSlot].frame : (INT64)g_tlFrame);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            const VulkanXeFgTrace::Batch nrTrace{-1, bRealFrameId, 0};
            VulkanXeFgTrace::Input(nrTrace, pubQpc, workerClaimQpc, r28WaitFv);
#endif
            if (!BformWaitPresentReads(W, bSlot, false)) {
                W.cl->Close();
                R28BReleaseUnused(r28s);
                break;
            }
            if (!r28Live) {
                const UINT64 need = g_slotReadyFv[decSlot];
                g_tlDecodeWaitEnqueued = (need && W.xferFe) ? 1 : 0;
                if (need && W.xferFe) W.q->Wait(W.xferFe.Get(), need);
            }
            const bool nrBypass = g_nrBypass.load(std::memory_order_relaxed);
            static bool s_lastNrBypass = false;
            if (s_lastNrBypass && !nrBypass) W.forceHistoryReset = true;
            s_lastNrBypass = nrBypass;
            const bool hudProtectOn = g_hudProtectMode.load(std::memory_order_relaxed) != 0;
            bool bHudlessOk = false;
            decOk = BformBDecode(W.cl.Get(), decSlot, bSlot, &bHudlessOk);
            if (!hudProtectOn) bHudlessOk = false;
            const bool dx11Alpha = bHudlessOk && (g_r28[decSlot].uiOk != 0);
            if (decOk) g_hudInFps.Tick();
            ID3D12Resource* nrColorSrc = (bHudlessOk && g_bTexHudless) ? g_bTexHudless.Get() : g_bTexC.Get();
            if (!nrBypass && decOk && nrColorSrc) {
                ID3D12Resource* bDsDst = bUsePqNgx ? W.colorPq.Get() : (bUseFp16 ? W.colorFp16.Get() : W.color.Get());
                D3D12_RESOURCE_STATES& bDsState = bUsePqNgx ? W.ngxColPqState : (bUseFp16 ? W.ngxColFp16State : W.ngxColState);
                if (BformBDownsample(W.cl.Get(), bDsDst, bDsState, bRawUpstreamHdr, nrColorSrc)) {
                    bDsState = D3D12_RESOURCE_STATE_COMMON;
                    bPrep = true;
                }
            }
            bMvOk = false;
            if (nrBypass) {
                bMvOk = decOk && (!r28Live || (decSlot >= 0 && decSlot < K && g_r28[decSlot].mvOk));
                bDepOk = decOk && g_bTexD[bSlot] && (!r28Live || (decSlot >= 0 && decSlot < K && g_r28[decSlot].depOk));
            } else {
                bool mvOkSlot = !r28Live || (decSlot >= 0 && decSlot < K && g_r28[decSlot].mvOk);
                if (!mvOkSlot) InterlockedIncrement(&g_r28CntMvOkZero);
                if (bPrep && W.vel) {
                    if (mvOkSlot) {
                        if (BformSlotMvToShared(W.cl.Get(), W.vel.Get(), W.ngxMvState, bSlot)) {
                            W.ngxMvState = D3D12_RESOURCE_STATE_COMMON;
                            bMvOk = true;
                        }
                    } else {
                        const UINT mvZeroPitch = ((UINT)kNetW * 4u + 255u) & ~255u;
                        if (!W.bMvZeroUp && W.dev) {
                            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
                            D3D12_RESOURCE_DESC bd{};
                            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                            bd.Width = (UINT64)mvZeroPitch * kNetH;
                            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                            ComPtr<ID3D12Resource> up;
                            if (SUCCEEDED(W.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)))) {
                                void* p = nullptr;
                                if (SUCCEEDED(up->Map(0, nullptr, &p))) {
                                    memset(p, 0, (size_t)bd.Width);
                                    up->Unmap(0, nullptr);
                                }
                                W.bMvZeroUp = std::move(up);
                                Log("R28B4-HIT3: 零MV upload buffer 就绪（%dx%d pitch=%u）", kNetW, kNetH, mvZeroPitch);
                            }
                        }
                        if (W.bMvZeroUp) {
                            D3D12_TEXTURE_COPY_LOCATION vd{};
                            vd.pResource = W.vel.Get();
                            vd.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            vd.SubresourceIndex = 0;
                            D3D12_TEXTURE_COPY_LOCATION vs{};
                            vs.pResource = W.bMvZeroUp.Get();
                            vs.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                            vs.PlacedFootprint.Offset = 0;
                            vs.PlacedFootprint.Footprint.Format    = DXGI_FORMAT_R16G16_FLOAT;
                            vs.PlacedFootprint.Footprint.Width     = (UINT)kNetW;
                            vs.PlacedFootprint.Footprint.Height    = (UINT)kNetH;
                            vs.PlacedFootprint.Footprint.Depth     = 1;
                            vs.PlacedFootprint.Footprint.RowPitch  = mvZeroPitch;
                            Barrier(W.cl.Get(), W.vel.Get(), W.ngxMvState, D3D12_RESOURCE_STATE_COPY_DEST);
                            W.cl->CopyTextureRegion(&vd, 0, 0, 0, &vs, nullptr);
                            Barrier(W.cl.Get(), W.vel.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                            W.ngxMvState = D3D12_RESOURCE_STATE_COMMON;
                        }
                    }
                }
            }
            static int nprep = 0;
            if ((nprep++ % 300) == 0)
                Log("BFORM-B(NGX): 准备阶段已接入第 %d 次（槽 %d，色 %s / MV %s）",
                    nprep, decSlot, bPrep ? "OK" : "FAIL", bMvOk ? "装盘" : "缺");

            if (bPrep && W.depth && g_bTexD[bSlot] && (!r28Live || (decSlot >= 0 && decSlot < K && g_r28[decSlot].depOk))) {
                if (BformSlotDepthToShared(W.cl.Get(), W.depth.Get(), W.ngxDepState, bSlot)) {
                    W.ngxDepState = D3D12_RESOURCE_STATE_COMMON;
                    bDepOk = true;
                }
            }
            const bool useFp16Ngx = bPrep && bUseFp16;
            const bool hasDepForNgx = bPrep && bDepOk;
            ID3D12Resource* ngxDepIn = (hasDepForNgx && W.depth) ? W.depth.Get() : nullptr;
            const bool gameDepInv = g_depthInverted.load(std::memory_order_relaxed);
            const int curHdrMode = bPrep ? g_bHdrMode : 0;
            const bool hdrUpstreamAllowed = curHdrMode != 0 && NgxBackendHasHdrProcessing() && bPrep && bRawUpstreamHdr;
            const auto processingMode = ((curHdrMode == 0 && NgxBackendHasProcessing()) || hdrUpstreamAllowed)
                ? processing.mode : NrProcessing::Current;
            const bool upstreamProcessing = processingMode != NrProcessing::Current;
            const bool renoDx = processingMode == NrProcessing::RenoDx;
            const int presentGuides = renoDx && bPrep ? int(processing.values[NrProcessing::presentGuides]) : 0;
            const int depthMode = renoDx ? int(processing.values[NrProcessing::depthMode])
                : g_nrDepthMode.load(std::memory_order_relaxed);
            const bool depInv = depthMode == 0 ? gameDepInv : depthMode == 2;
            const int nrStackLayers = std::clamp(g_nrStackCount.load(std::memory_order_relaxed), 1, kMaxNrStackLayers);
            static int s_lastNrStackLayers = 1;
            if (s_lastNrStackLayers != nrStackLayers) {
                W.forceHistoryReset = true;
                s_lastNrStackLayers = nrStackLayers;
            }
            uint32_t layer0PassesMode = 1u;
            unsigned nvTotalLegacySlots = 0u;
            {
                std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
                layer0PassesMode = NrMultiLayer::g_chain.layers[0].passesMode;
                if (nativeNv) {
                    for (int i = 0; i < nrStackLayers; ++i) {
                        const auto& L = NrMultiLayer::g_chain.layers[i];
                        if (!NrMultiLayer::IsLayerEffectivelyEnabled(L, i)) continue;
                        const unsigned lp = (L.passesMode == 0u)
                            ? std::clamp(L.legacyPasses, 1u, L.unlockPasses ? 30u : 4u)
                            : 1u;
                        nvTotalLegacySlots += lp;
                    }
                }
            }
            const FastPasses::Settings fastCfg = CurrentFastSettings();
            const int fastEffWant = (!upstreamProcessing && nrStackLayers == 1 && layer0PassesMode == 1u && fastCfg.enabled)
                ? FastPasses::EffectiveMethod(fastCfg, W.vel != nullptr) : -1;
            const bool fastWantActive = fastEffWant >= 0;
            const unsigned wantSlots = nativeNv
                ? std::clamp(
                      (std::max)({nvTotalLegacySlots, unsigned(nrStackLayers),
                                  (fastEffWant == FastPasses::kInterleaved)
                                      ? unsigned(std::clamp(fastCfg.ilPasses, 2, 8)) : 1u}),
                      1u, 32u)
                : ((nrStackLayers > 1)
                       ? unsigned(nrStackLayers)
                       : ((fastEffWant == FastPasses::kInterleaved)
                              ? (unsigned)std::clamp(fastCfg.ilPasses, 2, 8)
                              : 1u));
            const bool usePqNgx = bPrep && bUsePqNgx && upstreamProcessing;
            const DXGI_FORMAT wantNgxFmt = usePqNgx ? DXGI_FORMAT_R10G10B10A2_UNORM
                : ((useFp16Ngx || fastWantActive) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);
            bool canEnsure = !holdNoNew && !nrBypass;
            if (canEnsure && NgxBackendActive() && NgxBackendFormat() != wantNgxFmt) {
                const UINT64 lastUse = (std::max)(W.ngx[NgxReadback].lastFv, W.ngx[NgxCompose].lastFv);
                canEnsure = WaitWFence(lastUse, kWorkerWaitMs);
            }
            if (nativeNv) NgxNvNativeSize(g_outW,g_outH);
            const bool ensureOk = canEnsure && NgxBackendEnsure(W.cl.Get(), kNetW, kNetH, wantNgxFmt, wantSlots);
            if (W.ngxMvDimW != kNetW || W.ngxMvDimH != kNetH) {
                W.ngxMvDimW = kNetW; W.ngxMvDimH = kNetH;
                W.hasNgxMvOverride = false;
                std::string fp = ModuleDir() + "xess_proxy.mvscale.txt";
                FILE* mf = nullptr; float ax = 0.0f, ay = 0.0f;
                if (fopen_s(&mf, fp.c_str(), "r") == 0 && mf) {
                    const int n = fscanf_s(mf, "%f %f", &ax, &ay);
                    if (n >= 1 && std::isfinite(ax) && (n < 2 || std::isfinite(ay))) {
                        W.ngxMvOverride = {ax, n >= 2 ? ay : ax};
                        W.hasNgxMvOverride = true;
                    }
                    fclose(mf);
                }
            }
            AdapterFloat2 guideMvScale;
            if ((bPrep || nrBypass) && bMvOk && decSlot >= 0 && decSlot < K) {
                guideMvScale = r28Live ? g_r28[decSlot].guideMvScale
                                       : g_bLegacyGuideMvScale[decSlot].load(std::memory_order_relaxed);
            }
            W.ngxMvX = guideMvScale.x != 0.0f ? guideMvScale.x * float(kNetW) : float(kNetW);
            W.ngxMvY = guideMvScale.y != 0.0f ? guideMvScale.y * float(kNetH) : float(kNetH);
            if (W.hasNgxMvOverride) {
                W.ngxMvX = W.ngxMvOverride.x;
                W.ngxMvY = W.ngxMvOverride.y;
            }
            const float mvMultiplierX = renoDx ? processing.values[NrProcessing::motionScaleX]
                : g_nrMvMultiplierX.load(std::memory_order_relaxed);
            const float mvMultiplierY = renoDx ? processing.values[NrProcessing::motionScaleY]
                : g_nrMvMultiplierY.load(std::memory_order_relaxed);
            if (!renoDx) {
                W.ngxMvX *= mvMultiplierX;
                W.ngxMvY *= mvMultiplierY;
            }
            static bool mvScaleLogged = false;
            if (bPrep && !mvScaleLogged) {
                mvScaleLogged = true;
                Log("NGX: form=B MV scale = %.4f, %.4f px/MV-unit (override=%d)",
                    W.ngxMvX, W.ngxMvY, (int)W.hasNgxMvOverride);
            }
            const bool missingRequiredBMotion = bPrep && !bMvOk &&
                (renoDx ? presentGuides == 1 : g_nrRequireBMotion.load(std::memory_order_relaxed));
            const bool skipEval = nrBypass || holdNoNew || !bPrep || missingRequiredBMotion;
            if(NrR3::enabled()){
                static thread_local int prevMask=-1;
                int mask=(holdNoNew?1:0)|(!bPrep?2:0)|(missingRequiredBMotion?4:0);
                if(mask!=prevMask){NrR3::log("worker.gate hold=%d prep=%d missingMotion=%d",int(holdNoNew),int(bPrep),int(missingRequiredBMotion));prevMask=mask;}
            }
            static bool s_ppInit = false, s_prevPpMod = false;
            static int s_prevPpCurve = 0, s_prevPpExp = 0;
            static int s_prevHdrMode = -1, s_prevHdrCurve = -1, s_prevHdrExpSrc = -1, s_prevHistogram = -1;
            static float s_prevPpBias = 0.0f, s_prevPpContrast = 1.0f, s_prevPpSat = 1.0f;
            const bool curPpMod = PpWillModify();
            const int curPpCurve = curPpMod ? g_ppCurve : 0;
            const int curPpExp = curPpMod ? g_ppExpMode : 0;
            const float curPpBias = (curPpMod && curPpExp != 0) ? g_ppBias : 0.0f;
            const float curPpContrast = curPpMod ? g_ppContrast : 1.0f;
            const float curPpSat = curPpMod ? g_ppSat : 1.0f;
            bool ppChangedReset = false;
            if (!s_ppInit) {
                s_ppInit = true;
            } else if (curPpMod != s_prevPpMod || curPpCurve != s_prevPpCurve ||
                       curPpExp != s_prevPpExp || fabsf(curPpBias - s_prevPpBias) > 1e-3f ||
                       fabsf(curPpContrast - s_prevPpContrast) > 1e-3f ||
                       fabsf(curPpSat - s_prevPpSat) > 1e-3f) {
                ppChangedReset = true;
            }
            s_prevPpMod = curPpMod; s_prevPpCurve = curPpCurve; s_prevPpExp = curPpExp;
            s_prevPpBias = curPpBias; s_prevPpContrast = curPpContrast; s_prevPpSat = curPpSat;
            const auto hdr = WorkerHdrSettings();
            if (curHdrMode != s_prevHdrMode || hdr.curve != s_prevHdrCurve ||
                hdr.exposureSource != s_prevHdrExpSrc || hdr.histogram != s_prevHistogram) {
                ppChangedReset = true;
            }
            const ULONGLONG nowMs = GetTickCount64();
            const bool staleIdleReset = (W.lastEvalDoneTick != 0 && (nowMs - W.lastEvalDoneTick) > 250ULL);
            const bool preHistory = g_nrPreHistory.load(std::memory_order_relaxed);
            const bool newNoise = g_nrNewNoise.load(std::memory_order_relaxed);
            const float postHistory = g_nrPostHistory.load(std::memory_order_relaxed);
            static bool lastPreHistory = true, lastNewNoise = true;
            static float lastPostHistory = 1.0f;
            static float lastMvMultiplierX = 1.0f, lastMvMultiplierY = 1.0f;
            static int lastDepthMode = 0, lastPresentGuides = 0;
            static auto lastProcessingMode = NrProcessing::Current;
            static int lastIlPreset = 1;
            const bool guideChanged = lastMvMultiplierX != mvMultiplierX || lastMvMultiplierY != mvMultiplierY ||
                                      (ngxDepIn && lastDepthMode != depthMode) ||
                                      lastPresentGuides != presentGuides || lastProcessingMode != processingMode;
            const bool temporalChanged = NgxBackendHas010() &&
                (preHistory != lastPreHistory || newNoise != lastNewNoise || postHistory != lastPostHistory);
            const bool ilPresetChanged = fastEffWant == FastPasses::kInterleaved && fastCfg.ilPreset != lastIlPreset;
            NgxBackendSetTemporalControls(preHistory, postHistory, newNoise);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            const UINT64 resetToken = g_vkModeResetSeq.load(std::memory_order_acquire);
            const bool modeReset = resetToken != g_vkModeResetAckSeq.load(std::memory_order_relaxed);
            const bool doNgxReset = (W.processed.load(std::memory_order_relaxed) < 3 || ppChangedReset ||
                                     staleIdleReset || W.forceHistoryReset || modeReset || temporalChanged || guideChanged || ilPresetChanged);
#else
            const bool doNgxReset = (W.processed.load(std::memory_order_relaxed) < 3 || ppChangedReset ||
                                     staleIdleReset || W.forceHistoryReset || temporalChanged || guideChanged || ilPresetChanged);
#endif
            if (staleIdleReset && !skipEval && ensureOk) {
                static ULONGLONG lastStaleLog = 0;
                if (!lastStaleLog || nowMs - lastStaleLog >= 1000) {
                    lastStaleLog = nowMs;
                    Log("NR-RESET: stale idle >250ms");
                }
            }
            const bool useTwoRadeonNrDetailStability = !upstreamProcessing &&
                g_detailStability.load(std::memory_order_relaxed);
            if (doNgxReset || !useTwoRadeonNrDetailStability) W.detHistValid = false;
            ID3D12Resource* ngxColorIn = usePqNgx ? W.colorPq.Get() : (useFp16Ngx ? W.colorFp16.Get() : W.color.Get());
            ID3D12Resource* ngxFeedIn = ngxColorIn;
            bool fastPreDone = false;
            int fastEff = -1;
            bool fastNeutral = false;
            if (!skipEval && ensureOk) {
                if (doNgxReset) g_fastEngine.InvalidateHistory();
                if (fastWantActive) {
                    std::string fastErr;
                    if (g_fastEngine.Ensure(W.dev.Get(), kNetW, kNetH, fastCfg, fastErr)) {
                        D3D12_RESOURCE_STATES colSt = useFp16Ngx ? W.ngxColFp16State : W.ngxColState;
                        ngxFeedIn = g_fastEngine.RecordPre(
                            W.cl.Get(), ngxColorIn, colSt,
                            W.vel.Get(), W.ngxMvState, W.ngxMvX, W.ngxMvY,
                            doNgxReset, fastCfg, fastEff, fastNeutral,
                            ngxDepIn, ngxDepIn ? W.ngxDepState : D3D12_RESOURCE_STATE_COMMON, depInv);
                        fastPreDone = (fastEff >= 0 && g_fastEngine.DidPreThisFrame());
                    } else if (!fastErr.empty()) {
                        static bool s_loggedFastErr = false;
                        if (!s_loggedFastErr) { s_loggedFastErr = true; Log("FAST-PASSES: Ensure failed: %s", fastErr.c_str()); }
                    }
                }
                g_fastEffMethod = fastEff;
                g_fastNeutralLive = fastNeutral;
                NgxBackendSetNeutralOverride(fastPreDone && fastNeutral);
            }
            const unsigned evalSlot = (fastPreDone && fastEff == FastPasses::kInterleaved)
                                          ? (unsigned)g_fastEngine.LastPreSlot()
                                          : 0u;
            ID3D12Resource* ngxMvIn = W.vel.Get();
            ID3D12Resource* evalDepth = ngxDepIn;
            if (upstreamProcessing) {
                if (!bMvOk || presentGuides == 2) ngxMvIn = nullptr;
                if (presentGuides == 2) evalDepth = nullptr;
            }
            NrProcessing::Fast processingFast;
            if (upstreamProcessing) {
                processingFast.method = FastPasses::EffectiveMethod(fastCfg, ngxMvIn != nullptr);
                processingFast.ilPasses = unsigned(fastCfg.ilPasses);
                processingFast.ilPreset = unsigned(fastCfg.ilPreset);
                processingFast.ilDepthDisocclusion = fastCfg.ilDepthDisocclusion;
                processingFast.haloLimit = fastCfg.haloLimit;
                processingFast.passes = fastCfg.passes;
                processingFast.fine = fastCfg.fine;
                processingFast.editStrength = fastCfg.editStrength;
                if (!skipEval && ensureOk) g_fastEffMethod = processingFast.method;
            }
            const NrProcessing::Frame processingFrame{sizeof(NrProcessing::Frame), processingMode,
                NrProcessing::kFormB, processingFast, processing.values};
            NrProcessing::HdrPayload hdrPayload{};
            bool useHdrPayload = false;
            if (upstreamProcessing && curHdrMode != 0 && bPrep) {
                useHdrPayload = true;
                hdrPayload.size = sizeof(hdrPayload);
                hdrPayload.version = NrProcessing::kHdrVersion;
                const int cs = g_scColorSpace.load(std::memory_order_relaxed);
                hdrPayload.dxgiFormat = static_cast<std::uint32_t>(usePqNgx ? DXGI_FORMAT_R10G10B10A2_UNORM
                    : (g_bTexC ? g_bTexC->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT));
                hdrPayload.colorSpace = cs;
                if (cs >= 0) hdrPayload.flags |= NrProcessing::kHdrColorSpaceKnown;
                hdrPayload.presentEncoding = (curHdrMode == 2) ? 2u : 3u;
                hdrPayload.windowsWhiteNits = g_scWindowsWhiteNits.load(std::memory_order_relaxed);
                hdrPayload.flags |= NrProcessing::kHdrIsHdr;
                if (curHdrMode == 2) hdrPayload.flags |= NrProcessing::kHdrPqConvert;
            }
            std::optional<NrInputCapture::Frame> captureFrame;
            if (!skipEval && ensureOk) {
                const auto captureNow = GetTickCount64();
                const auto captureStart = g_inputCaptureWindow.ActiveStart(captureNow);
                if (captureStart) {
                    const auto inputState = ngxFeedIn != ngxColorIn ? D3D12_RESOURCE_STATE_COMMON
                        : usePqNgx ? W.ngxColPqState
                        : useFp16Ngx ? W.ngxColFp16State : W.ngxColState;
                    captureFrame = inputCapture.Record(W.dev.Get(), W.cl.Get(), ngxFeedIn, inputState,
                                                       captureStart, captureNow);
                }
            }
            if ((NrBackend::nvidia() || NgxBackendWorkerDirect()) && !skipEval && ensureOk) {
                // Native NR consumes shader-readable inputs, including the output of FastPre.
                const auto srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                const auto colorState=ngxFeedIn!=ngxColorIn ? D3D12_RESOURCE_STATE_COMMON :
                    (usePqNgx ? W.ngxColPqState : useFp16Ngx ? W.ngxColFp16State : W.ngxColState);
                Barrier(W.cl.Get(),ngxFeedIn,colorState,srv);
                if (ngxMvIn) Barrier(W.cl.Get(),ngxMvIn,W.ngxMvState,srv);
                if (evalDepth) Barrier(W.cl.Get(),evalDepth,W.ngxDepState,srv);
                if (NrBackend::nvidia()) NgxNativeControls(g_nrCtrlOn ? float(g_nrIntensity) : 1.f,
                    g_nrCtrlOn ? unsigned(g_nrStyle) : 0u,g_nrCtrlOn ? float(g_nrTone) : 1.f,
                    g_nrCtrlOn ? float(g_nrStruct) : 1.f,g_nrCtrlOn ? float(g_nrSkin) : -1.f,g_nrCtrlOn && g_nrAutoMask);
            }
            if(timeEval && !skipEval && ensureOk){
                NrGpuTiming::Key key{};
                key.width=kNetW; key.height=kNetH; key.format=UINT(wantNgxFmt);
                key.slots=wantSlots; key.method=fastEffWant; key.hdr=curHdrMode;
                key.processing=unsigned(processingMode);
                if(nativeNv){
                    key.preset=model.active;
                    key.generation=model.generation;
                }else{
                    TwoRadeonNrStatus status{};
                    if(NgxBackendGetCoreStatus(status))
                        strncpy_s(key.amdModel.data(),key.amdModel.size(),status.running,_TRUNCATE);
                }
                if(staleIdleReset) gpuTimer.clear();
                if(!gpuTimer.arm(W.dev.Get(),W.q.Get(),key)){
                    static bool warned=false;
                    if(!warned){Log("NR-GPU timestamps unavailable, continuing without timing");warned=true;}
                }
            }
            bool evalOk = false;
            bool produced = false;
            if (!skipEval && !g_diagSkipNgxEval && ensureOk) {
                std::array<NrMultiLayer::LayerConfig, kMaxNrStackLayers> chainSnap{};
                NrMultiLayer::InspectConfig inspectSnap{};
                {
                    std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
                    chainSnap = NrMultiLayer::g_chain.layers;
                    inspectSnap = NrMultiLayer::g_chain.inspect;
                }
                // Keep Layer 0 synced with global controls in case legacy callers updated them
                chainSnap[0].ctrl = {
                    g_nrCtrlOn ? float(g_nrIntensity) : 1.0f,
                    g_nrCtrlOn ? unsigned(std::clamp(int(g_nrStyle), 0, 2)) : 0u,
                    g_nrCtrlOn ? float(g_nrTone) : 1.0f,
                    g_nrCtrlOn ? float(g_nrStruct) : 1.0f,
                    g_nrCtrlOn ? float(g_nrSkin) : -1.0f,
                    (g_nrCtrlOn && g_nrAutoMask) ? 1u : 0u
                };
                chainSnap[0].preHistory = g_nrPreHistory.load(std::memory_order_relaxed);
                chainSnap[0].postHistory = g_nrPostHistory.load(std::memory_order_relaxed);
                chainSnap[0].newNoise = g_nrNewNoise.load(std::memory_order_relaxed);
                chainSnap[0].processing = processing;

                int activeLayers[kMaxNrStackLayers]{};
                int activeCount = 0;
                std::array<NrMultiLayer::LayerLiveStatus, kMaxNrStackLayers> liveSnap{};
                for (int i = 0; i < kMaxNrStackLayers; ++i) {
                    liveSnap[i].configured = (i < nrStackLayers);
                    liveSnap[i].enabled = chainSnap[i].enabled;
                    liveSnap[i].flipped = NrMultiLayer::IsLayerFlipped(i);
                    liveSnap[i].processingMode = int(chainSnap[i].processing.mode);
                    liveSnap[i].gpuMs = layerTimer.emaMs[i];
                    if (i < nrStackLayers && NrMultiLayer::IsLayerEffectivelyEnabled(chainSnap[i], i)) {
                        activeLayers[activeCount++] = i;
                    }
                }

                const auto rawFeedColorState = ngxFeedIn != ngxColorIn ? D3D12_RESOURCE_STATE_COMMON :
                    (usePqNgx ? W.ngxColPqState : useFp16Ngx ? W.ngxColFp16State : W.ngxColState);
                const D3D12_RESOURCE_STATES feedInState = (NrBackend::nvidia() || NgxBackendWorkerDirect())
                    ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                    : rawFeedColorState;
                const D3D12_RESOURCE_STATES outRestState = (NrBackend::nvidia() || NgxBackendWorkerDirect())
                    ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                    : D3D12_RESOURCE_STATE_COMMON;

                if (activeCount == 0) {
                    // All layers toggled off: passthrough input directly to output texture A so overlay stays live.
                    ID3D12Resource* outA = NgxBackendPrimaryOutput();
                    if (outA && ngxFeedIn) {
                        NrMultiLayer::InspectGpu::Transition(W.cl.Get(), ngxFeedIn, feedInState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        NrMultiLayer::InspectGpu::Transition(W.cl.Get(), outA, outRestState, D3D12_RESOURCE_STATE_COPY_DEST);
                        W.cl->CopyResource(outA, ngxFeedIn);
                        NrMultiLayer::InspectGpu::Transition(W.cl.Get(), outA, D3D12_RESOURCE_STATE_COPY_DEST, outRestState);
                        NrMultiLayer::InspectGpu::Transition(W.cl.Get(), ngxFeedIn, D3D12_RESOURCE_STATE_COPY_SOURCE, feedInState);
                        NgxBackendSetLastOutput(outA);
                        evalOk = true;
                        produced = true;
                    }
                } else {
                    // Exact upstream inspect_span (nr_asi_main.cpp:1000-1011)
                    int inspectFirst = -1, inspectLast = -1;
                    if (inspectSnap.compare != 0u || !inspectSnap.applyModel) {
                        if (inspectSnap.layer == 0) {
                            inspectFirst = 0;
                            inspectLast = activeCount - 1;
                        } else {
                            for (int p = 0; p < activeCount; ++p) {
                                if (activeLayers[p] + 1 == inspectSnap.layer) {
                                    inspectFirst = inspectLast = p;
                                    break;
                                }
                            }
                        }
                    }

                    ID3D12Resource* outA = NgxBackendPrimaryOutput();
                    const bool needPingPong = (activeCount > 1) || (nativeNv && wantSlots > 1u);
                    ID3D12Resource* outB = needPingPong ? NgxBackendEnsureAltOutput() : nullptr;
                    ID3D12Resource* prevOut = nullptr;
                    unsigned nvSlotCursor = 0u;
                    bool chainOk = true;
                    bool chainProduced = true;

                    for (int pos = 0; pos < activeCount; ++pos) {
                        const int li = activeLayers[pos];
                        const auto& lc = chainSnap[li];
                        ID3D12Resource* curIn = (pos == 0) ? ngxFeedIn : prevOut;
                        const D3D12_RESOURCE_STATES curInState = (pos == 0) ? feedInState : outRestState;
                        ID3D12Resource* nextOut = (curIn == outA && outB) ? outB : outA;
                        if (!curIn || !nextOut) { chainOk = false; chainProduced = false; break; }

                        // Exact upstream hold_frame (nr_asi_main.cpp:1066-1103)
                        bool layerReset = doNgxReset;
                        const bool holdTargeted = (inspectSnap.layer == 0 && pos == 0) ||
                                                  (inspectSnap.layer > 0 && (li + 1) == inspectSnap.layer);
                        if (holdTargeted) {
                            if (inspectGpu.ApplyHold(W.dev.Get(), W.cl.Get(), inspectSnap, li + 1, curIn, curInState))
                                layerReset = true;
                        } else if (!inspectSnap.hold && inspectGpu.held) {
                            if (inspectGpu.ApplyHold(W.dev.Get(), W.cl.Get(), inspectSnap, 0, curIn, curInState))
                                layerReset = true;
                        }

                        // Before-snapshot for [Inspect] Compare / ApplyModel=0
                        if (pos == inspectFirst) {
                            inspectGpu.CopySnapshot(W.dev.Get(), W.cl.Get(),
                                                    inspectGpu.offTex, inspectGpu.offState, curIn, curInState);
                        }

                        const unsigned nvPassCount = (nativeNv && lc.passesMode == 0u)
                            ? std::clamp(lc.legacyPasses, 1u, lc.unlockPasses ? 30u : 4u)
                            : 1u;
                        const NrProcessing::LayerExtra layerExtra = NrMultiLayer::BuildLayerExtra(lc, li, inspectSnap);
                        bool layerOk = true;
                        bool layerProduced = true;
                        ID3D12Resource* layerFinalOut = nextOut;

                        if (nativeNv && nvPassCount > 1u) {
                            // Upstream wilsjo2/RenoDX Legacy Passes loop for NVIDIA backend:
                            // each pass owns an independent nvSlots[k] instance and alternates outA / outB.
                            ID3D12Resource* passIn = curIn;
                            bool passInIsOutTex = (pos > 0);
                            layerTimer.BeginLayer(W.cl.Get(), li);
                            for (unsigned p = 0; p < nvPassCount; ++p) {
                                ID3D12Resource* passOut = (passIn == outA && outB) ? outB : outA;
                                TwoRadeonNrLayerControls passCtrl = lc.ctrl;
                                if (p > 0u) {
                                    const unsigned idx = (p <= 3u) ? (p - 1u) : 2u;
                                    if (lc.passFollow[idx]) {
                                        passCtrl = lc.ctrl;
                                        passCtrl.localTone = 0.0f; // upstream PassTuning: avoid repeated local tone washout
                                    } else {
                                        passCtrl = lc.passCtrl[idx];
                                    }
                                }
                                if (passInIsOutTex) {
                                    Barrier(W.cl.Get(), passIn, outRestState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                                }
                                const unsigned passSlot = (nvSlotCursor < 32u) ? nvSlotCursor : 31u;
                                if (nvSlotCursor < 32u) ++nvSlotCursor;
                                NgxBackendSetLayerOverride(&passCtrl, passOut, &layerExtra, lc.network);
                                const bool pOk = NgxBackendEval(
                                    W.cl.Get(), passIn, ngxMvIn, evalDepth, kNetW, kNetH, layerReset, depInv,
                                    W.ngxMvX, W.ngxMvY, passSlot, nullptr, nullptr);
                                const bool pProd = pOk && NgxBackendProducedOutput();
                                if (passInIsOutTex) {
                                    Barrier(W.cl.Get(), passIn, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, outRestState);
                                }
                                if (!pOk || !pProd) {
                                    layerOk = pOk;
                                    layerProduced = false;
                                    break;
                                }
                                passIn = passOut;
                                passInIsOutTex = true;
                                layerFinalOut = passOut;
                            }
                            layerTimer.EndLayer(W.cl.Get(), li);
                        } else {
                            // Transition previous layer output to SRV for this layer's shader read
                            if (pos > 0) {
                                Barrier(W.cl.Get(), prevOut, outRestState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                            }

                            // Build per-layer processing frame (Item 4 + Item 5)
                            const auto layerProcMode = ((curHdrMode == 0 && NgxBackendHasProcessing()) || hdrUpstreamAllowed)
                                ? lc.processing.mode : NrProcessing::Current;
                            const bool useLayerUpstream = (layerProcMode != NrProcessing::Current);
                            NrProcessing::Frame layerProcFrame{};
                            if (useLayerUpstream) {
                                layerProcFrame.size = sizeof(layerProcFrame);
                                layerProcFrame.mode = static_cast<std::uint32_t>(layerProcMode);
                                layerProcFrame.flags = bPrep ? NrProcessing::kFormB : 0u;
                                layerProcFrame.values = lc.processing.values;
                                if (lc.passesMode == 1u) {
                                    FastPasses::Settings lfs{};
                                    if (li == 0) {
                                        lfs = fastCfg;
                                    } else {
                                        lfs.enabled = lc.fastEnabled;
                                        lfs.method = lc.fastMethod;
                                        lfs.ilPasses = lc.fastIlPasses;
                                        lfs.ilPreset = lc.fastIlPreset;
                                        lfs.ilDepthDisocclusion = lc.fastIlDepthDisocclusion;
                                        lfs.editStrength = lc.fastEditStrength;
                                        if (lc.fastMethod >= 1 && lc.fastMethod <= 3) {
                                            const int m = lc.fastMethod - 1;
                                            lfs.passes = lc.fastPasses[m];
                                            lfs.haloLimit = lc.fastHaloLimit[m];
                                            lfs.fine = lc.fastFine[m];
                                        }
                                    }
                                    const int lFastEff = lfs.enabled ? FastPasses::EffectiveMethod(lfs, W.vel != nullptr) : -1;
                                    if (lFastEff >= 0) {
                                        layerProcFrame.fast.method = lFastEff;
                                        layerProcFrame.fast.ilPasses = uint32_t(std::clamp(lfs.ilPasses, 2, 8));
                                        layerProcFrame.fast.ilPreset = uint32_t(std::clamp(lfs.ilPreset, 1, 2));
                                        layerProcFrame.fast.ilDepthDisocclusion = lfs.ilDepthDisocclusion ? 1u : 0u;
                                        layerProcFrame.fast.editStrength = std::clamp(lfs.editStrength, 0.0f, 4.0f);
                                        if (lFastEff >= 1 && lFastEff <= 3) {
                                            layerProcFrame.fast.passes = std::clamp(lfs.passes, 1.0f, 8.0f);
                                            layerProcFrame.fast.haloLimit = lfs.haloLimit ? 1u : 0u;
                                            layerProcFrame.fast.fine = std::clamp(lfs.fine, 0.0f, 2.0f);
                                        }
                                    }
                                }
                            }

                            NgxBackendSetTemporalControls(lc.preHistory, lc.postHistory, lc.newNoise);
                            NgxBackendSetLayerOverride(&lc.ctrl, nextOut, &layerExtra,
                                                       nativeNv ? lc.network : -1);

                            unsigned useSlot = (nrStackLayers == 1 && !useLayerUpstream && fastWantActive)
                                ? evalSlot : unsigned(li);
                            if (nativeNv && !(nrStackLayers == 1 && fastWantActive)) {
                                useSlot = (nvSlotCursor < 32u) ? nvSlotCursor : 31u;
                                if (nvSlotCursor < 32u) ++nvSlotCursor;
                            }
                            layerTimer.BeginLayer(W.cl.Get(), li);
                            layerOk = NgxBackendEval(
                                W.cl.Get(), curIn, ngxMvIn, evalDepth, kNetW, kNetH, layerReset, depInv,
                                W.ngxMvX, W.ngxMvY, useSlot, useLayerUpstream ? &layerProcFrame : nullptr,
                                useHdrPayload ? &hdrPayload : nullptr);
                            layerTimer.EndLayer(W.cl.Get(), li);
                            layerProduced = layerOk && NgxBackendProducedOutput();

                            if (pos > 0) {
                                Barrier(W.cl.Get(), prevOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, outRestState);
                            }
                        }

                        liveSnap[li].ran = true;
                        liveSnap[li].produced = layerProduced;
                        NgxBackendGetLastLayerNet(liveSnap[li].runningNet, sizeof(liveSnap[li].runningNet));

                        if (!layerOk || !layerProduced) {
                            chainOk = layerOk;
                            chainProduced = false;
                            break;
                        }

                        if (pos == inspectLast) {
                            inspectGpu.Show(W.dev.Get(), W.cl.Get(), inspectSnap, layerFinalOut, outRestState);
                        }
                        prevOut = layerFinalOut;
                    }
                    evalOk = chainOk;
                    produced = chainProduced;
                    layerTimer.Resolve(W.cl.Get());
                }

                {
                    std::lock_guard<std::mutex> slk(NrMultiLayer::g_chain.statusMu);
                    NrMultiLayer::g_chain.live = liveSnap;
                }
            }
            BformUpdateWarmupProgress(produced, false);
            if(NrR3::enabled()){
                static thread_local int prevStatus=-1,prevGen=-1;
                int status=(evalOk?1:0)|(produced?2:0);
                if(status!=prevStatus || frameId%300==0 || prevGen!=NrR3::gen.load()){
                    prevStatus=status;prevGen=NrR3::gen.load();
                    NrR3::log("worker.eval ok=%d produced=%d net=%ux%u cl=%p queue=%p fence=%llu/%llu",int(evalOk),int(produced),kNetW,kNetH,W.cl.Get(),W.q.Get(),W.fe?W.fe->GetCompletedValue():0,W.fv);
                }
            }
            const bool timedEval = gpuTimer.resolve(W.cl.Get(),produced);
            if (missingRequiredBMotion || (bPrep && evalOk && !produced)) {
                if (!g_bOutputBypassed.exchange(true, std::memory_order_acq_rel)) {
                    OverlayGateCancel("B 暂无可呈现的 NR 输出");
                    InterlockedExchange(&g_ovGateShownEpoch, -1);
                }
                BformPresentShow(false);
            }
            // Native input barriers were recorded even if Feature creation failed.
            if (evalOk || ((nativeNv || NgxBackendWorkerDirect()) && !skipEval && ensureOk)) {
                if (ngxFeedIn == ngxColorIn) {
                    if (usePqNgx)        W.ngxColPqState   = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    else if (useFp16Ngx) W.ngxColFp16State = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    else                 W.ngxColState     = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                } else {
                    g_fastEngine.NotifyEvalFedFastIn(true);
                }
                if (!NgxBackendWorkerDirect() || ngxMvIn) W.ngxMvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (ngxDepIn && (!NgxBackendWorkerDirect() || evalDepth)) W.ngxDepState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (useHdrPayload && hdrPayload.exposureResource) W.ngxExpState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            BtTrace("BPREP_END", frameId, "prep",
                    "iter=%ld b_on=%d attempted=%d color_recorded=%d mv_recorded=%d ensure=%d eval=%d",
                    g_tlIter, (int)g_bformOn, bAttempted ? 1 : 0, bPrep ? 1 : 0, bMvOk ? 1 : 0,
                    ensureOk ? 1 : 0, evalOk ? 1 : 0);
            g_tlCloseHr = W.cl->Close();
            if (FAILED(g_tlCloseHr)) { NrHardFail("B1: NGX eval command list close failed"); break; }
            if (r28Live && r28LeaseOk && decSlot >= 0) {
                UINT64 lr = W.fv + 1;
                g_r28[decSlot].leaseRv = lr;
                LONG gate = InterlockedCompareExchange(&g_r28[decSlot].gate, 0, 0);
                InterlockedExchange(&g_r28[decSlot].gate,
                    R28MakeGate(R28GateEpoch(gate), R28GateGen(gate), R_RETIRING));
            }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            VulkanXeFgTrace::Stage("nr_submit_begin", nrTrace);
#endif
            const bool submittedEval = SubmitNgxBatch(W, NgxEval, "eval");
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            VulkanXeFgTrace::Stage("nr_submit_end", nrTrace, W.ngx[NgxEval].lastFv,
                                    submittedEval ? S_OK : E_FAIL, 0, W.fe.Get());
#endif
            if (!submittedEval) { NrHardFail("B1: NGX eval signal failed"); break; }
            if(timedEval) gpuTimer.submitted(W.ngx[NgxEval].lastFv);
            if (captureFrame) inputCapture.Submitted(std::move(*captureFrame), W.fe.Get(), W.fv);
            if(nativeNv && !skipEval && model.needsProof(evalSlot)){
                if(!WaitWFence(W.ngx[NgxEval].lastFv,kWorkerWaitMs) || FAILED(W.dev->GetDeviceRemovedReason())){
                    NrHardFail("NV model: first evaluation fence failed");
                    break;
                }
                if(produced){
                    Log("NV model applied preset=%d generation=%u slot=%u",model.active,model.generation,evalSlot);
                    model.complete(evalSlot,wantSlots);
                }else if(ensureOk && !evalOk && model.rollback()){
                    Log("NV model failed preset=%d, restoring %d next batch",model.active,model.previous);
                    W.forceHistoryReset=true;
                    continue;
                }
            }
            if (nativeNv && !skipEval && (!ensureOk || !evalOk)) {
                BformPresentShow(false);
                InterlockedExchange(&nrStartupError,4); NrHardFail("NVIDIA NR create/eval failed");
                break;
            }
            if (!skipEval || missingRequiredBMotion) {
                const unsigned live = processingMode | (curHdrMode != 0 ? kProcessingHdr : 0u) |
                    (produced ? kProcessingRunning : 0u);
                if (g_processingLive.exchange(live, std::memory_order_relaxed) != live)
                    Log("NR-PROCESSING: request=%u mode=%u form=B hdr=%d produced=%d",
                        unsigned(processing.mode), unsigned(processingMode), curHdrMode, int(produced));
            }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            if (produced && modeReset) g_vkModeResetAckSeq.store(resetToken, std::memory_order_release);
#endif
            if (produced) {
                lastPreHistory = preHistory;
                lastPostHistory = postHistory;
                lastNewNoise = newNoise;
                lastMvMultiplierX = mvMultiplierX;
                lastMvMultiplierY = mvMultiplierY;
                lastDepthMode = depthMode;
                lastPresentGuides = presentGuides;
                lastProcessingMode = processingMode;
                if (fastPreDone && fastEff == FastPasses::kInterleaved) lastIlPreset = fastCfg.ilPreset;
                W.processed.fetch_add(1, std::memory_order_relaxed);
                W.lastEvalDoneTick = GetTickCount64();
                W.forceHistoryReset = false;
                s_prevHdrMode = curHdrMode;
                s_prevHdrCurve = hdr.curve;
                s_prevHdrExpSrc = hdr.exposureSource;
                s_prevHistogram = hdr.histogram;
                po = (ID3D12Resource*)NgxBackendOutput();
            }
            const bool wantFastPost = po && fastPreDone && g_fastEngine.DidPreThisFrame();
            bool fastPostOk = false;
            if (nrBypass) {
                W.lastEvalDoneTick = GetTickCount64();
            } else if (!po) {
                if (fastPreDone) g_fastEngine.InvalidateHistory();
                static int nb = 0;
                if ((nb++ % 120) == 0) Log("NGX: no answer this frame (ensure=%d eval=%d)", (int)ensureOk, (int)evalOk);
            } else if (bPrep) {
                if (wantFastPost || useTwoRadeonNrDetailStability) {
                    if (!ResetNgxBatch(W, NgxReadback, "b-post")) continue;
                    if (useTwoRadeonNrDetailStability) po = RecordDetailStability(W, ngxFeedIn, po, doNgxReset);
                    if (wantFastPost) {
                        fastPostOk = g_fastEngine.RecordPost(
                            W.cl.Get(), ngxColorIn, useFp16Ngx ? W.ngxColFp16State : W.ngxColState,
                            po, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, fastCfg, false,
                            W.vel.Get(), W.ngxMvState, W.ngxMvX, W.ngxMvY);
                    }
                    if (FAILED(W.cl->Close()) || !SubmitNgxBatch(W, NgxReadback, "b-post")) {
                        NrHardFail("B: NGX GPU post-processing close/signal failed");
                        break;
                    }
                }
            }
            const bool composeAllowed = (nrBypass || po != nullptr) && decOk && g_bformOn && g_bformReady && g_bformStage >= 4 &&
                !g_bCompFailNgx && UiGateAllowsNr() && modeEpoch == InterlockedCompareExchange(&g_r28Epoch, 0, 0) &&
                uiEpoch == BformUiEpoch();
            if (composeAllowed) {
                if (g_bformStage >= 6 && !g_bpReady && !g_bpFailed) BformPresentInit();
                if (g_bpFailed) {
                    NrHardFail("B: could not initialize the overlay swapchain");
                    break;
                }
                const bool direct4k = true;
                if (!BformBEnsureComp(W.dev.Get())) {
                    g_bCompFailNgx = true;
                    Log("BFORM-B(NGX): 合成/上采样资源就绪失败 → 本会话不再尝试 B 出画");
                    BformPresentShow(false);
                } else {
                    const int slot = bSlot;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                    VulkanXeFgTrace::Stage("compose_begin", nrTrace);
#endif
                    if (!ResetNgxBatch(W, NgxCompose, "compose")) continue;
                    BformDiagReadback(W);
                    if (!BformWaitPresentReads(W, slot, false)) {
                        W.cl->Close();
                        break;
                    }
                    bool recorded = false;
                    ID3D12Resource* composeBaseColor = (bHudlessOk && g_bTexHudless) ? g_bTexHudless.Get() : g_bTexC.Get();
                    if (nrBypass) {
                        recorded = BformBDirectCopyToComp(W.cl.Get(), slot, composeBaseColor);
                    } else {
                        ID3D12Resource* bAnsTex = fastPostOk ? g_fastEngine.FastOutTex() : po;
                        const D3D12_RESOURCE_STATES bAnsRestState = fastPostOk ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        Barrier(W.cl.Get(), bAnsTex, bAnsRestState, D3D12_RESOURCE_STATE_COMMON);
                        recorded = BformBCompose(W.cl.Get(), bAnsTex, slot, bRawUpstreamHdr && upstreamProcessing, composeBaseColor);
                        if (recorded) BformDiagEnqueue(W, bAnsTex, slot, false);
                        Barrier(W.cl.Get(), bAnsTex, D3D12_RESOURCE_STATE_COMMON, bAnsRestState);
                    }
                    bool hudComposed = false;
                    if (recorded) {
                        if (ID3D12Resource* cfTarget = BformPresentSrc(slot, direct4k)) {
                            const int bOutHdr = g_bOutHdrMode.load(std::memory_order_relaxed);
                            const float cfPeakNits = 1000.0f;
                            ID3D12Resource* cfDepth = (bDepOk && g_bTexD[slot]) ? g_bTexD[slot].Get() : nullptr;
                            cameraFilter.Apply(W.dev.Get(), W.q.Get(), W.cl.Get(), cfTarget,
                                               D3D12_RESOURCE_STATE_COMMON, slot,
                                               (int)g_bHdrMode, bOutHdr, cfPeakNits, true,
                                               cfDepth, D3D12_RESOURCE_STATE_COMMON, -1);
                            if (bHudlessOk && g_bTexC && g_bTexHudless && BformEnsureHudlessComp(W.dev.Get(), slot)) {
                                const D3D12_RESOURCE_DESC cfDesc = cfTarget->GetDesc();
                                TwoRadeonHudFix::Params hp{};
                                hp.hudMode  = dx11Alpha ? 1u : 2u;
                                hp.showMask = g_hudProtectShowMask.load(std::memory_order_relaxed) ? 1u : 0u;
                                hp.residual = 1u;
                                hp.epsilon  = g_hudProtectEpsilon.load(std::memory_order_relaxed);
                                hp.limitPct = g_hudProtectLimitPct.load(std::memory_order_relaxed);
                                hudComposed = g_hudFixEngine.Apply(
                                    W.dev.Get(), W.cl.Get(),
                                    g_bTexC.Get(), g_bTexHudless.Get(), cfTarget, dx11Alpha ? g_bTexHudless.Get() : nullptr,
                                    g_bCompWithHud[slot].Get(), cfDesc.Format,
                                    static_cast<uint32_t>(cfDesc.Width), cfDesc.Height,
                                    hp, static_cast<uint32_t>(slot),
                                    D3D12_RESOURCE_STATE_COMMON);
                                static bool s_loggedDx11Alpha = false;
                                if (dx11Alpha && !s_loggedDx11Alpha) {
                                    Log("DX11 HUD alpha compose ok=%d slot=%d showMask=%u", int(hudComposed), slot, hp.showMask);
                                    s_loggedDx11Alpha = hudComposed;
                                }
                                static bool s_loggedHudApply = false;
                                if (!s_loggedHudApply) {
                                    s_loggedHudApply = true;
                                    Log("BFORM-HUD: 副卡 hudfix.comp 首次执行 %s (slot=%d %ux%u fmt=%d showMask=%u)",
                                        hudComposed ? "成功" : "失败", slot,
                                        (unsigned)cfDesc.Width, (unsigned)cfDesc.Height, (int)cfDesc.Format, hp.showMask);
                                }
                            }
                        }
                    }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                    guideSamples.ReadCompleted();
                    const bool capturedGuides = recorded && bMvOk && bDepOk && guideSamples.Record(
                        W.dev.Get(), W.cl.Get(), bRealFrameId, BformPresentSrc(slot, direct4k),
                        g_bTexM[slot].Get(), g_bTexD[slot].Get());
#endif
                    g_tlCloseHr = W.cl->Close();
                    if (FAILED(g_tlCloseHr)) { NrHardFail("B1: NGX compose command list close failed"); break; }
                    if (recorded) {
                        if (!SubmitNgxBatch(W, NgxCompose, "compose")) {
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                            if (capturedGuides) guideSamples.FailedSubmission();
#endif
                            NrHardFail("B1: NGX compose signal failed");
                            break;
                        }
                        const UINT64 composeFv = W.ngx[NgxCompose].lastFv;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                        if (capturedGuides) guideSamples.Submitted(W.fe.Get(), composeFv);
                        g_vkBComposeFence.store(composeFv, std::memory_order_release);
                        VulkanXeFgTrace::Stage("compose_submitted", {-1, bRealFrameId, composeFv},
                                                composeFv, S_OK, 0, W.fe.Get());
#endif
                        auto& stamp = g_bCompStamp[slot];
                        stamp.composeFv = composeFv;
                        stamp.uiEpoch = uiEpoch;
                        stamp.modeEpoch = modeEpoch;
                        stamp.modelGeneration = NrNvModel::worker.generation;
                        stamp.direct4k = direct4k;
                        stamp.hadValidPresent = false;
                        stamp.realFrameId = bRealFrameId;
                        stamp.srcArrivalQpc = bArrivalQpc;
                        stamp.hudStartQpc = workerClaimQpc;
                        {
                            static TwoRadeonXeFg::SourcePeriodFilter s_workerDtFilter;
                            static INT64 s_lastWorkerFrameId = -1;
                            const bool wDisc = (s_lastWorkerFrameId < 0 || bRealFrameId != s_lastWorkerFrameId + 1);
                            stamp.realDtMs = s_workerDtFilter.Observe(bArrivalQpc, wDisc);
                            s_lastWorkerFrameId = bRealFrameId;
                        }
                        stamp.jx = 0.0f;
                        stamp.jy = 0.0f;
                        stamp.mvScaleX = (std::isfinite(guideMvScale.x) && fabsf(guideMvScale.x) > 1e-6f) ? guideMvScale.x : 1.0f;
                        stamp.mvScaleY = (std::isfinite(guideMvScale.y) && fabsf(guideMvScale.y) > 1e-6f) ? guideMvScale.y : 1.0f;
                        stamp.depInv = depInv;
                        stamp.hdrMode = g_bOutHdrMode.load(std::memory_order_relaxed);
                        stamp.mvOk = bMvOk;
                        stamp.depOk = bDepOk;
                        stamp.hasGameHudless = hudComposed;
                        lastCompSlot = slot;
                        if (g_bformOn && g_bformStage >= 6 && g_bpReady &&
                            UiGateAllowsNr() && uiEpoch == BformUiEpoch() &&
                            modeEpoch == InterlockedCompareExchange(&g_r28Epoch, 0, 0)) {
                            const int xefgMult = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
                            if (xefgMult >= 2 && BformEnsureOfficialXeFg(xefgMult)) {
                                stamp.hadValidPresent = BformBpThreadEnqueue(slot, composeFv, xefgMult);
                            } else {
                                stamp.hadValidPresent = BformBpThreadDrain() && BformPresentFrame(slot, composeFv);
                            }
                        }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                        if (g_vkBVisible.load(std::memory_order_acquire) && R28BHasUnconsumedReady()) {
                            std::lock_guard<std::mutex> lk(W.m);
                            if (!W.pauseReq && !W.quit) W.hasIn = true;
                        }
#endif
                    }
                }
            }
            const bool holdDecode = po != nullptr && !decOk;
            if (holdDecode && !holdNoNew && !g_bOutputBypassed.load(std::memory_order_acquire) && g_bformOn &&
                g_bformStage >= 6 && g_bpReady && UiGateAllowsNr()) {
                const UINT nowUiEpoch = BformUiEpoch();
                const LONG nowModeEpoch = InterlockedCompareExchange(&g_r28Epoch, 0, 0);
                const int slot = BformCompletedSlot(W, nowUiEpoch, nowModeEpoch);
                if (slot >= 0) {
                    static unsigned holds = 0;
                    if ((holds++ % 300) == 0)
                        Log("BFORM-B: 解码失败，保持本代已完成上一帧（slot=%d，累计 %u）", slot, holds);
                    if (BformBpThreadDrain()) BformPresentFrame(slot, g_bCompStamp[slot].composeFv, true);
                }
            }
        }
        (void)t0;
    }
    BformBpThreadStop();
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    guideSamples.ReleaseCompleted();
    TraceLoggingUnregister(VulkanXeFgTrace::provider);
#endif
    inputCapture.Finish();
    {
        std::lock_guard lock(W.m);
        W.exited = true;
        W.pausedAck = false;
    }
    W.pausedCv.notify_all();
    W.cvOut.notify_all();
    BformPresentShow(false);
}

// ---------------- 游戏侧 ----------------
static ComPtr<ID3D12Device> g_dev;
static ComPtr<ID3D12RootSignature> g_rs;
static ComPtr<ID3D12PipelineState> g_psoMvPack, g_psoDepthPack;
static ComPtr<ID3D12DescriptorHeap> g_heap;
static UINT g_inc = 0;
static UINT g_cw = 0, g_ch = 0;
static DXGI_FORMAT g_cfmt = DXGI_FORMAT_UNKNOWN;
static int g_frame = 0;
static int g_fedIdx = 0;         // 已喂出的作业序号
// r28 块2 延迟实现：g_frame 现在已定义；g_bbFe 在下方 ~5700 行定义，通过指针参数传入
static int    R28GetFrame()  { return g_frame; }
// R28GetBbDone 实现放在 g_bbFe 定义之后（搜索"R28GetBbDone 实现"）
static double g_sumWait = 0; static int g_nWait = 0;

static volatile float g_limit = 0.2f, g_edge = 0.6f, g_smooth = 0.0f, g_gain = 0.66f, g_sat = 0.9f;
static volatile float g_temporalStatic = 0.02f;  // 静止时的时域混合（1.0=关，0.20=最强；实测 0.20 完全消除闪烁）
static volatile float g_motionAlpha = 0.20f;  // 运动时的 alpha 上限（不再到 1.0；由 conf/gate 决定实际历史量）
static volatile float g_motionLo = 0.02f;   // 运动量下界（低于此=完全平滑）
static volatile float g_motionHi = 0.04f;   // 运动量上界（实测 0.04：静止不闪 + 运动无残影）
static volatile float g_alpha = 1.0f;             // 本帧实际用的 alpha（CPU 按运动量算）
static volatile float g_varGain = 0.0f;           // 方差门限强度（F6）
static int g_stateWarmup = 4;
// 仅 FFX 适配层写入：保留最近一次有效契约，首个有效值之前兜底 -1；B 侧 worker 也会读。
static std::atomic<float> g_mvScale{-1.0f};
static float MvScaleUv() { return g_mvScale.load(std::memory_order_relaxed); }  // 残差重投影的 MV -> UV 比例
static volatile float g_mvConf  = 1.0f;          // MV 置信度衰减（实测最佳）
static volatile int   g_mvConfIdx = 1;   // 当前档位（屏幕显示用）
static volatile float g_gateK = 8.0f;    // 实测 8 + motionHi 0.04：静止不闪且运动无拖影（40 会小幅闪、0 会拖影）
static volatile int   g_gateIdx = 4;

// ---------------- HDR 支持参数（B 形态 SDR/HDR10/scRGB） ----------------
// hdr_override: 0=Auto(由 IsHDR / Format / PQ 自动判定), 1=ForceSDR, 2=ForceLinearHDR, 3=ForcePQHDR10
// hdr_curve:    0=Neutwo(推荐), 1=SoftKnee(保留 HybridEnc)
// hdr_exp_src:  0=Auto(融合 game exposure 与 8x8 扫描), 1=ScanOnly(仅 8x8 扫描)
static int   g_hdrOverride    = 0;
static int   g_hdrCurve       = 0;
static int   g_hdrExpSource   = 0;
static int g_hdrHistAutoExp = 1;
static std::atomic<int> g_sdrBlackRestore{0}, g_hdrBlackRestore{0};
static HdrHistorySettings WorkerHdrSettings() { return {g_hdrCurve, g_hdrExpSource, g_hdrHistAutoExp}; }
static float g_hdrWhiteScale  = 1.0f;    // 0.25 ~ 4.0（白点缩放倍率）
static float g_hdrPqWhiteNits = 203.0f;  // 80 ~ 1000（PQ 参考白亮度，BT.2408 默认 203）
static float g_hdrChromaClamp = 1.0f;    // 0=关闭高光保护, 1=开启（高光收敛与峰谷保护）

// B 形态 API HDR/AutoExposure 实时观测遥测
static std::atomic<bool>  g_bApiAutoExpFlag{false};
static std::atomic<bool>  g_bApiHdrFlag{false};

// ---------------- 参数快照 / 用户存档（菜单：保存 / 撤销 / 恢复 / 出厂） ----------------
// 三层语义，互不污染：
//   出厂默认 = 代码里的常量（FactoryParams）—— 任何按钮都不会改它
//   用户存档 = xess_proxy.saved.ini —— “保存设置”写入，独立文件，不覆盖出厂
//   启动状态 = 本次游戏启动、首次跑 NR 时的快照 —— “撤销改动”回到这里
//   FFX 的实时 MV 比例不属于参数快照或存档。
struct Params {
    float gain, limit, edge, sat, temporal, motionAlpha, motionLo, motionHi;
    float mvConf, gateK, transfer, colorStr, jitter, dejitterSign, uiScale, varGain;
    int   debugView;
    bool  dejitter, bypass, useGpuRes;
    // S4 风格化（发给 mochizuki 控制块）
    float nrIntensity, nrTone, nrStruct, nrSkin, nrGrade;
    int nvModelPreset = 0;
    int   nrStyle;
    bool  nrAutoMask, nrCtrlOn;
    bool  nrPreHistory = true, nrNewNoise = true;
    float nrPostHistory = 1.0f;
    float nrMvMultiplierX = 1.0f, nrMvMultiplierY = 1.0f;
    int nrDepthMode = 0;
    bool nrRequireBMotion = false;
    NrProcessing::Profile processing;
    bool keepBOverlayUnfocused = false;
    int xefgMult = 0;        // 0=关(1x), 2..6=XeFG 多倍帧生成
    bool nrBypass = false;   // true=NR 环节直通（副卡跳过网络计算，可开 XeFG）
    int nrStackCount = 1;    // 1..4 真实叠加多层 NR 层数
    std::array<TwoRadeonNrLayerControls, kMaxNrStackLayers> nrStackLayers = {{
        { 1.0f, 0u, 1.0f, 1.0f, -1.0f, 0u },
        { 1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u },
        { 1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u },
        { 1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u },
    }};
    std::array<NrMultiLayer::LayerConfig, kMaxNrStackLayers> nrChainLayers{};
    std::array<int, kMaxNrStackLayers> nrLayerToggleVk{};
    NrMultiLayer::InspectConfig inspect{};
    bool hasChainLayers = false;
    int xefgLastMult = 2;    // 最近一次非 1x 倍率（2..6，供快捷键切换）
    int xefgWaveMatrices = (int)Plugin::WaveMatrices::Auto;
    bool xefgNetworkPort = true;
    bool xefgNativeAco = false;
    bool xefgShareFlows = true;
    bool xefgHalfInputs = false;
    bool xefgXmx = true;
    int  xefgQueueTarget = 1;
    bool xefgEvenPacing = true;
    int  xefgFpsCapMode = 0;
    int  xefgFpsCapManual = 30;
    bool  hudOn = false;
    bool  hudDetail = false;
    int   hudCorner = 0;     // 0=左上角
    float hudScale = 1.0f;
    int   hudProtectMode = 0;         // 0=Off, 1=NativeHudless, 2=Heuristic
    float hudProtectEpsilon = 0.008f;
    float hudProtectLimitPct = 25.0f;
    int hotkeyMenu = TwoRadeonNrDefaultMenuHotkey(false);
    int hotkeyNr   = TwoRadeonNrDefaultNrHotkey(false);
    int hotkeyHud  = TwoRadeonNrDefaultHudHotkey(false);
    int hotkeyHudDetail = TwoRadeonNrDefaultHudDetailHotkey(false);
    int hotkeyXefg = TwoRadeonNrDefaultXefgHotkey(false);
    bool  mirrorOn;          // S1 镜像叠层
    // [Preprocess]（同步 dlssnr-amd.ini [Preprocess]，由 dlssnr_core.dll 单次执行）
    bool  ppOn, ppInverse;
    int   ppExpMode, ppCurve;
    float ppBias, ppContrast, ppSat;
    int   nrScaleMode;
    bool  diagLogOn;         // 诊断日志开关（默认关闭；与 xess_proxy.log.txt / 菜单同步）
    // HDR
    int   hdrOverride, hdrCurve, hdrExpSource, hdrHistAutoExp;
    int   sdrBlackRestore, hdrBlackRestore;
    float hdrWhiteScale, hdrPqWhiteNits, hdrChromaClamp;
    // Passes (fast) 多遍叠层
    int detailStability;
    float detailStabAlpha;
    bool  fastOn, fastIlDepthDisocclusion = true;
    int   fastMethod, fastIlPasses;
    int   fastIlPreset = 1;
    float fastEditStrength;
    std::array<FastMethodTuning, 3> fastTuning{};
};
static Params g_sessionStart{};
static bool   g_sessionStartValid = false;

static Params CaptureParams() {
    EnsurePreprocessLoadedFromIni();
    Params p{};
    p.gain = g_gain; p.limit = g_limit; p.edge = g_edge; p.sat = g_sat;
    p.temporal = g_temporalStatic; p.motionAlpha = g_motionAlpha;
    p.motionLo = g_motionLo; p.motionHi = g_motionHi;
    p.mvConf = g_mvConf; p.gateK = g_gateK;
    p.transfer = g_transfer; p.colorStr = g_colorStr; p.jitter = g_jitterScale;
    p.dejitterSign = g_dejitterSign; p.uiScale = g_uiScale; p.varGain = g_varGain;
    p.debugView = g_debugView; p.dejitter = g_dejitter; p.bypass = g_bypass; p.useGpuRes = g_useGpuResid;
    p.nrIntensity = g_nrIntensity; p.nrTone = g_nrTone; p.nrStruct = g_nrStruct; p.nrSkin = g_nrSkin;
    p.nvModelPreset = NrNvModel::wanted();
    p.nrGrade = g_nrGrade; p.nrStyle = g_nrStyle; p.nrAutoMask = g_nrAutoMask; p.nrCtrlOn = g_nrCtrlOn;
    p.nrPreHistory = g_nrPreHistory.load(std::memory_order_relaxed);
    p.nrPostHistory = g_nrPostHistory.load(std::memory_order_relaxed);
    p.nrNewNoise = g_nrNewNoise.load(std::memory_order_relaxed);
    p.nrMvMultiplierX = g_nrMvMultiplierX.load(std::memory_order_relaxed);
    p.nrMvMultiplierY = g_nrMvMultiplierY.load(std::memory_order_relaxed);
    p.nrDepthMode = g_nrDepthMode.load(std::memory_order_relaxed);
    p.nrRequireBMotion = g_nrRequireBMotion.load(std::memory_order_relaxed);
    p.processing = CurrentProcessing();
    p.keepBOverlayUnfocused = g_keepBOverlayUnfocused.load(std::memory_order_relaxed);
    p.xefgMult = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
    p.nrBypass = g_nrBypass.load(std::memory_order_relaxed);
    p.nrStackCount = std::clamp(g_nrStackCount.load(std::memory_order_relaxed), 1, kMaxNrStackLayers);
    SyncGlobalsToLayer0();
    p.nrStackLayers = SnapshotNrStackLayers();
    {
        std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
        p.nrChainLayers = NrMultiLayer::g_chain.layers;
        p.inspect = NrMultiLayer::g_chain.inspect;
        p.hasChainLayers = true;
    }
    for (int i = 0; i < kMaxNrStackLayers; ++i)
        p.nrLayerToggleVk[i] = NrMultiLayer::g_chain.toggleVk[i].load(std::memory_order_relaxed);
    p.xefgLastMult = std::max(2, BformNormalizeXeFgMult(g_xefgLastMult.load(std::memory_order_relaxed)));
    p.xefgWaveMatrices = (int)Plugin::options.waveMatrices.load(std::memory_order_relaxed);
    p.xefgNetworkPort = Plugin::options.networkPort.load(std::memory_order_relaxed);
    p.xefgNativeAco = Plugin::options.nativeAco.load(std::memory_order_relaxed);
    p.xefgFpsCapMode = std::clamp(g_xefgFpsCapMode.load(std::memory_order_relaxed), 0, 2);
    p.xefgFpsCapManual = std::clamp(g_xefgFpsCapManual.load(std::memory_order_relaxed), 20, 120);
    p.hudOn = g_hudOn.load(std::memory_order_relaxed);
    p.hudDetail = g_hudDetail.load(std::memory_order_relaxed);
    p.hudCorner = std::clamp(g_hudCorner.load(std::memory_order_relaxed), 0, 3);
    p.hudScale = std::clamp(g_hudScale.load(std::memory_order_relaxed), 0.6f, 2.0f);
    p.hudProtectMode = std::clamp(g_hudProtectMode.load(std::memory_order_relaxed), 0, 2);
    p.hudProtectEpsilon = std::clamp(g_hudProtectEpsilon.load(std::memory_order_relaxed), 0.0f, 0.300f);
    p.hudProtectLimitPct = std::clamp(g_hudProtectLimitPct.load(std::memory_order_relaxed), 5.0f, 60.0f);
    p.hotkeyMenu = g_hotkeys.menuVk.load(std::memory_order_relaxed);
    p.hotkeyNr   = g_hotkeys.nrVk.load(std::memory_order_relaxed);
    p.hotkeyHud  = g_hotkeys.hudVk.load(std::memory_order_relaxed);
    p.hotkeyHudDetail = g_hotkeys.hudDetailVk.load(std::memory_order_relaxed);
    p.hotkeyXefg = g_hotkeys.xefgVk.load(std::memory_order_relaxed);
    p.mirrorOn = false;
    p.ppOn = g_ppOn; p.ppInverse = g_ppInverse; p.ppExpMode = g_ppExpMode; p.ppBias = g_ppBias;
    p.ppCurve = g_ppCurve; p.ppContrast = g_ppContrast; p.ppSat = g_ppSat;
    p.nrScaleMode = g_nrScaleMode;
    p.diagLogOn = (g_diagLogOn != 0);
    p.hdrOverride = g_hdrOverride; p.hdrCurve = g_hdrCurve; p.hdrExpSource = g_hdrExpSource;
    p.hdrHistAutoExp = g_hdrHistAutoExp;
    p.sdrBlackRestore = g_sdrBlackRestore.load(std::memory_order_relaxed);
    p.hdrBlackRestore = g_hdrBlackRestore.load(std::memory_order_relaxed);
    p.hdrWhiteScale = g_hdrWhiteScale; p.hdrPqWhiteNits = g_hdrPqWhiteNits; p.hdrChromaClamp = g_hdrChromaClamp;
    p.detailStability = g_detailStability.load(std::memory_order_relaxed);
    p.detailStabAlpha = g_detailStabAlpha.load(std::memory_order_relaxed);
    p.fastOn = g_fastOn; p.fastMethod = g_fastMethod;
    p.fastIlPasses = g_fastIlPasses;
    p.fastIlDepthDisocclusion = g_fastIlDepthDisocclusion.load(std::memory_order_relaxed);
    p.fastIlPreset = g_fastIlPreset.load(std::memory_order_relaxed);
    p.fastEditStrength = g_fastEditStrength;
    {
        const std::lock_guard lock(g_fastTuningMutex);
        p.fastTuning = g_fastTuning;
    }
    return p;
}
static void BformSyncXeFgUiMode(int hudMode);
static void SetHudProtectModeInternal(int newMode, bool syncOptiIni, bool persistMode);
static void ApplyParams(const Params& p, bool syncOptiIni = true) {
    g_gain = p.gain; g_limit = p.limit; g_edge = p.edge; g_sat = p.sat;
    g_temporalStatic = p.temporal; g_stateWarmup = 4;
    g_motionAlpha = p.motionAlpha; g_motionLo = p.motionLo; g_motionHi = p.motionHi;
    g_mvConf = p.mvConf; g_gateK = p.gateK;
    g_transfer = p.transfer; g_colorStr = p.colorStr; g_jitterScale = p.jitter;
    g_dejitterSign = p.dejitterSign; g_uiScale = p.uiScale; g_varGain = p.varGain;
    g_debugView = p.debugView; g_dejitter = p.dejitter; g_bypass = p.bypass; g_useGpuResid = p.useGpuRes;
    g_nrIntensity = p.nrIntensity; g_nrTone = p.nrTone; g_nrStruct = p.nrStruct; g_nrSkin = p.nrSkin;
    if(NrBackend::nvidia()) NrNvModel::request(p.nvModelPreset);
    g_nrGrade = p.nrGrade; g_nrStyle = p.nrStyle; g_nrAutoMask = p.nrAutoMask; g_nrCtrlOn = p.nrCtrlOn;
    g_nrPreHistory.store(p.nrPreHistory, std::memory_order_relaxed);
    g_nrPostHistory.store(std::isfinite(p.nrPostHistory) ? std::clamp(p.nrPostHistory, 0.0f, 1.0f) : 1.0f,
                          std::memory_order_relaxed);
    g_nrNewNoise.store(p.nrNewNoise, std::memory_order_relaxed);
    g_nrMvMultiplierX.store(std::isfinite(p.nrMvMultiplierX) ? std::clamp(p.nrMvMultiplierX, -2.0f, 2.0f) : 1.0f,
                            std::memory_order_relaxed);
    g_nrMvMultiplierY.store(std::isfinite(p.nrMvMultiplierY) ? std::clamp(p.nrMvMultiplierY, -2.0f, 2.0f) : 1.0f,
                            std::memory_order_relaxed);
    g_nrDepthMode.store(std::clamp(p.nrDepthMode, 0, 2), std::memory_order_relaxed);
    g_nrRequireBMotion.store(p.nrRequireBMotion, std::memory_order_relaxed);
    SetProcessing(p.processing);
    g_keepBOverlayUnfocused.store(p.keepBOverlayUnfocused, std::memory_order_relaxed);
    BformPresentRetarget();
    const int normMult = BformNormalizeXeFgMult(p.xefgMult);
    g_xefgMult.store(normMult, std::memory_order_relaxed);
    g_nrBypass.store(p.nrBypass, std::memory_order_relaxed);
    g_nrStackCount.store(std::clamp(p.nrStackCount, 1, kMaxNrStackLayers), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
        NrMultiLayer::g_chain.count = std::clamp(p.nrStackCount, 1, kMaxNrStackLayers);
        if (p.hasChainLayers) {
            NrMultiLayer::g_chain.layers = p.nrChainLayers;
            NrMultiLayer::g_chain.inspect = p.inspect;
        } else {
            for (int i = 1; i < kMaxNrStackLayers; ++i)
                NrMultiLayer::g_chain.layers[i].ctrl = p.nrStackLayers[i];
        }
    }
    for (int i = 0; i < kMaxNrStackLayers; ++i) {
        NrMultiLayer::g_chain.toggleVk[i].store(TwoRadeonNrNormalizeHotkey(p.nrLayerToggleVk[i]), std::memory_order_release);
        NrMultiLayer::g_chain.flipped[i].store(false, std::memory_order_relaxed);
    }
    SyncGlobalsToLayer0();
    NrR3::log("xefg.request mult=%d",int(g_xefgMult.load()));
    int lastMult = BformNormalizeXeFgMult(p.xefgLastMult);
    if (normMult >= 2) lastMult = normMult;
    else if (lastMult < 2) lastMult = 2;
    g_xefgLastMult.store(lastMult, std::memory_order_relaxed);
    Plugin::options.waveMatrices.store((Plugin::WaveMatrices)std::clamp(p.xefgWaveMatrices, 0, 3), std::memory_order_relaxed);
    Plugin::options.networkPort.store(p.xefgNetworkPort, std::memory_order_relaxed);
    Plugin::options.nativeAco.store(p.xefgNativeAco, std::memory_order_relaxed);
    g_xefgFpsCapMode.store(std::clamp(p.xefgFpsCapMode, 0, 2), std::memory_order_relaxed);
    g_xefgFpsCapManual.store(std::clamp(p.xefgFpsCapManual, 20, 120), std::memory_order_relaxed);
    g_hudOn.store(p.hudOn, std::memory_order_relaxed);
    g_hudDetail.store(p.hudDetail, std::memory_order_relaxed);
    g_hudCorner.store(std::clamp(p.hudCorner, 0, 3), std::memory_order_relaxed);
    g_hudScale.store(std::clamp(p.hudScale, 0.6f, 2.0f), std::memory_order_relaxed);
    g_hudProtectEpsilon.store(std::isfinite(p.hudProtectEpsilon) ? std::clamp(p.hudProtectEpsilon, 0.0f, 0.300f) : 0.008f,
                              std::memory_order_relaxed);
    g_hudProtectLimitPct.store(std::isfinite(p.hudProtectLimitPct) ? std::clamp(p.hudProtectLimitPct, 5.0f, 60.0f) : 25.0f,
                               std::memory_order_relaxed);
    SetHudProtectModeInternal(std::clamp(p.hudProtectMode, 0, 2), syncOptiIni, syncOptiIni);
    g_hotkeys.menuVk.store(TwoRadeonNrNormalizeHotkey(p.hotkeyMenu), std::memory_order_release);
    g_hotkeys.nrVk.store(TwoRadeonNrNormalizeHotkey(p.hotkeyNr), std::memory_order_release);
    g_hotkeys.hudVk.store(TwoRadeonNrNormalizeHotkey(p.hotkeyHud), std::memory_order_release);
    g_hotkeys.hudDetailVk.store(TwoRadeonNrNormalizeHotkey(p.hotkeyHudDetail), std::memory_order_release);
    g_hotkeys.xefgVk.store(TwoRadeonNrNormalizeHotkey(p.hotkeyXefg), std::memory_order_release);
    const bool ppChanged = !g_ppLoaded || (g_ppOn != p.ppOn) || (g_ppInverse != p.ppInverse) ||
                           (g_ppExpMode != p.ppExpMode) || (g_ppBias != p.ppBias) ||
                           (g_ppCurve != p.ppCurve) || (g_ppContrast != p.ppContrast) ||
                           (g_ppSat != p.ppSat);
    g_ppOn = p.ppOn; g_ppInverse = p.ppInverse; g_ppExpMode = p.ppExpMode; g_ppBias = p.ppBias;
    g_ppCurve = p.ppCurve; g_ppContrast = p.ppContrast; g_ppSat = p.ppSat;
    g_ppLoaded = true;
    if (ppChanged && (NrBackend::current()==NrBackend::Choice::LegacyAmd || NrBackend::current()==NrBackend::Choice::Amd)) SavePreprocessToIni();
    g_nrScaleMode = (p.nrScaleMode >= 0 && p.nrScaleMode <= 8) ? p.nrScaleMode : 0;
    if ((g_diagLogOn != 0) != p.diagLogOn) {
        SetDiagLogEnabled(p.diagLogOn, true, "参数应用");
    }
    g_hdrOverride    = (p.hdrOverride >= 0 && p.hdrOverride <= 3) ? p.hdrOverride : 0;
    g_hdrCurve       = (p.hdrCurve >= 0 && p.hdrCurve <= 1) ? p.hdrCurve : 0;
    g_hdrExpSource   = (p.hdrExpSource >= 0 && p.hdrExpSource <= 1) ? p.hdrExpSource : 0;
    g_hdrHistAutoExp = p.hdrHistAutoExp != 0;
    g_sdrBlackRestore.store(std::clamp(p.sdrBlackRestore, 0, 2), std::memory_order_relaxed);
    g_hdrBlackRestore.store(std::clamp(p.hdrBlackRestore, 0, 2), std::memory_order_relaxed);
    g_hdrWhiteScale  = std::clamp(p.hdrWhiteScale, 0.1f, 8.0f);
    g_hdrPqWhiteNits = std::clamp(p.hdrPqWhiteNits, 80.0f, 1000.0f);
    g_hdrChromaClamp = std::clamp(p.hdrChromaClamp, 0.0f, 1.0f);
    g_detailStability.store(p.detailStability != 0, std::memory_order_relaxed);
    g_detailStabAlpha.store(std::clamp(p.detailStabAlpha, 0.05f, 0.5f), std::memory_order_relaxed);
    g_fastOn           = p.fastOn;
    g_fastMethod       = std::clamp(p.fastMethod, 0, 4);
    g_fastIlPasses     = std::clamp(p.fastIlPasses, 2, 8);
    g_fastIlDepthDisocclusion.store(p.fastIlDepthDisocclusion, std::memory_order_relaxed);
    g_fastIlPreset.store(p.fastIlPreset, std::memory_order_relaxed);
    {
        const std::lock_guard lock(g_fastTuningMutex);
        g_fastTuning = p.fastTuning;
    }
    g_fastEditStrength = std::clamp(p.fastEditStrength, 0.0f, 4.0f);
    g_ctrlDirty = true;
}
static Params FactoryParams() {
    Params p{};
    p.gain = 0.66f; p.limit = 0.20f; p.edge = 0.6f; p.sat = 0.9f;
    p.temporal = 0.02f; p.motionAlpha = 0.20f; p.motionLo = 0.02f; p.motionHi = 0.04f;
    p.mvConf = 1.0f; p.gateK = 8.0f;
    p.transfer = 1.0f; p.colorStr = 1.0f; p.jitter = 0.5f;
    p.dejitterSign = 1.0f; p.uiScale = 1.0f; p.varGain = 0.0f;
    p.debugView = 0; p.dejitter = false; p.bypass = false; p.useGpuRes = true;
    p.nrIntensity = 1.0f; p.nrTone = 1.0f; p.nrStruct = 1.0f; p.nrSkin = -1.0f; p.nrGrade = 2.0f;
    p.nrStyle = 0; p.nrAutoMask = false; p.nrCtrlOn = true;
    p.mirrorOn = false;
    p.ppOn = false; p.ppInverse = false; p.ppExpMode = 1; p.ppBias = 0.0f;
    p.ppCurve = 6; p.ppContrast = 1.0f; p.ppSat = 1.0f;
    p.nrScaleMode = 0;
    p.diagLogOn = true;
    p.hdrOverride = 0; p.hdrCurve = 0; p.hdrExpSource = 0;
    p.hdrHistAutoExp = 1;
    p.hdrWhiteScale = 1.0f; p.hdrPqWhiteNits = 203.0f; p.hdrChromaClamp = 1.0f;
    p.detailStability = 1;
    p.detailStabAlpha = 0.15f;
    p.fastOn = false; p.fastMethod = 0;
    p.fastIlPasses = 3; p.fastEditStrength = 2.0f;
    p.xefgMult = 0;
    p.nrBypass = false;
    p.nrStackCount = 1;
    p.xefgLastMult = 2;
    p.xefgWaveMatrices = (int)Plugin::WaveMatrices::Auto;
    p.xefgNetworkPort = true;
    p.xefgShareFlows = true;
    p.xefgHalfInputs = false;
    p.xefgXmx = true;
    p.xefgQueueTarget = 1;
    p.xefgEvenPacing = true;
    p.xefgFpsCapMode = 0;
    p.xefgFpsCapManual = 30;
    p.hudOn = false;
    p.hudDetail = false;
    p.hudCorner = 0;
    p.hudScale = 1.0f;
    p.hudProtectMode = 0;
    p.hudProtectEpsilon = 0.008f;
    p.hudProtectLimitPct = 25.0f;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    p.hotkeyMenu = TwoRadeonNrDefaultMenuHotkey(true);
    p.hotkeyNr   = TwoRadeonNrDefaultNrHotkey(true);
    p.hotkeyHud  = TwoRadeonNrDefaultHudHotkey(true);
    p.hotkeyHudDetail = TwoRadeonNrDefaultHudDetailHotkey(true);
    p.hotkeyXefg = TwoRadeonNrDefaultXefgHotkey(true);
#else
    p.hotkeyMenu = TwoRadeonNrDefaultMenuHotkey(false);
    p.hotkeyNr   = TwoRadeonNrDefaultNrHotkey(false);
    p.hotkeyHud  = TwoRadeonNrDefaultHudHotkey(false);
    p.hotkeyHudDetail = TwoRadeonNrDefaultHudDetailHotkey(false);
    p.hotkeyXefg = TwoRadeonNrDefaultXefgHotkey(false);
#endif
    return p;
}
// Common settings stay unprefixed. Preserve the inactive profile even when
// saving before Auto has selected a device, and import old unprefixed values.
static bool NrNetworkKey(std::string_view k) {
    return k=="nr_intensity" || k=="nr_style" || k=="nr_tone" || k=="nr_struct" ||
           k=="nr_skin" || k=="nr_automask" || k=="nr_ctrl_on";
}
static bool NrAmdKey(std::string_view k) {
    return k.starts_with("processing.") || k=="processing_mode" || k.starts_with("pp_") ||
           k=="nr_grade" || k=="nr_pre_history" || k=="nr_post_history" || k=="nr_new_noise";
}
static const char* NetworkPrefix() {
    switch(NrBackend::current()) {
    case NrBackend::Choice::Nvidia: return "nvidia.";
    case NrBackend::Choice::Amd:
    case NrBackend::Choice::LegacyAmd: return "amd.";
    default: return "";
    }
}
static std::mutex g_settingsFileLock;
static std::mutex g_hudOptiSyncMtx;
static std::string g_hudOptiSyncNotice;
static bool g_hudOptiSyncIsError = false;

static std::string GetHudOptiSyncNotice(bool* outIsError = nullptr) {
    std::lock_guard<std::mutex> lk(g_hudOptiSyncMtx);
    if (outIsError) *outIsError = g_hudOptiSyncIsError;
    return g_hudOptiSyncNotice;
}

static void SetHudOptiSyncNotice(std::string text, bool isError = false) {
    std::lock_guard<std::mutex> lk(g_hudOptiSyncMtx);
    g_hudOptiSyncNotice = std::move(text);
    g_hudOptiSyncIsError = isError;
}

static std::string ResolveOptiScalerIniPath() {
    auto fileExists = [](const std::string& p) {
        if (p.empty()) return false;
        const DWORD attr = GetFileAttributesA(p.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    const std::string dir = ModuleDir();
    if (!dir.empty()) {
        std::string p = dir + "OptiScaler.ini";
        if (fileExists(p)) return p;
    }
    char exePath[MAX_PATH] = { 0 };
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        std::string s(exePath);
        const size_t q = s.find_last_of("\\/");
        if (q != std::string::npos) {
            std::string p = s.substr(0, q + 1) + "OptiScaler.ini";
            if (fileExists(p)) return p;
        }
    }
    return std::string();
}

static bool SyncOptiScalerFgInput(bool enableDlssg, bool onlyIfCurrentlyDlssg, bool* outChanged = nullptr) {
    if (outChanged) *outChanged = false;
    std::lock_guard<std::mutex> lk(g_hudOptiSyncMtx);
    const std::string path = ResolveOptiScalerIniPath();
    if (path.empty()) {
        Log("HUD保护: 未找到 OptiScaler.ini，无法同步 [FrameGen] FGInput");
        return false;
    }
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) {
        Log("HUD保护: 无法读取 %s", path.c_str());
        return false;
    }
    std::string raw;
    char buf[4096];
    size_t nread = 0;
    while ((nread = fread(buf, 1, sizeof(buf), f)) > 0) raw.append(buf, nread);
    const bool readErr = ferror(f) != 0;
    fclose(f);
    if (readErr) return false;

    const std::string nl = (raw.find("\r\n") != std::string::npos) ? "\r\n" : "\n";
    const bool trailingNl = !raw.empty() && raw.back() == '\n';
    std::vector<std::string> lines;
    {
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t eol = raw.find('\n', pos);
            std::string line = (eol == std::string::npos) ? raw.substr(pos) : raw.substr(pos, eol - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
    }

    auto trimView = [](std::string_view sv) -> std::string_view {
        size_t a = 0, b = sv.size();
        while (a < b && (sv[a] == ' ' || sv[a] == '\t')) ++a;
        while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t')) --b;
        return sv.substr(a, b - a);
    };

    bool inFrameGen = false;
    bool foundFrameGen = false;
    int fgLastContentIdx = -1;
    int idxEnabled = -1, idxFgInput = -1, idxFgOutput = -1;
    std::string curFgInput;

    for (int i = 0; i < (int)lines.size(); ++i) {
        std::string_view sv = lines[i];
        if (i == 0 && sv.size() >= 3 &&
            (unsigned char)sv[0] == 0xEF && (unsigned char)sv[1] == 0xBB && (unsigned char)sv[2] == 0xBF) {
            sv.remove_prefix(3);
        }
        std::string_view t = trimView(sv);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            std::string sec(trimView(t.substr(1, t.size() - 2)));
            inFrameGen = (_stricmp(sec.c_str(), "FrameGen") == 0);
            if (inFrameGen) {
                foundFrameGen = true;
                fgLastContentIdx = i;
            }
            continue;
        }
        if (!inFrameGen) continue;
        if (!t.empty()) fgLastContentIdx = i;
        if (t.empty() || t.front() == ';' || t.front() == '#') continue;
        const size_t eq = t.find('=');
        if (eq == std::string_view::npos) continue;
        std::string key(trimView(t.substr(0, eq)));
        std::string val(trimView(t.substr(eq + 1)));
        if (_stricmp(key.c_str(), "Enabled") == 0) idxEnabled = i;
        else if (_stricmp(key.c_str(), "FGInput") == 0) { idxFgInput = i; curFgInput = val; }
        else if (_stricmp(key.c_str(), "FGOutput") == 0) idxFgOutput = i;
    }

    if (!enableDlssg && onlyIfCurrentlyDlssg && _stricmp(curFgInput.c_str(), "dlssg") != 0) {
        return true;
    }

    const std::string targetEnabled = enableDlssg ? "Enabled = true" : "Enabled = false";
    const std::string targetFgInput = enableDlssg ? "FGInput = dlssg" : "FGInput = nofg";
    const std::string targetFgOutput = "FGOutput = nofg";

    if (foundFrameGen) {
        if (idxEnabled >= 0) lines[idxEnabled] = targetEnabled;
        if (idxFgInput >= 0) lines[idxFgInput] = targetFgInput;
        if (idxFgOutput >= 0) lines[idxFgOutput] = targetFgOutput;
        std::vector<std::string> missing;
        if (idxEnabled < 0) missing.push_back(targetEnabled);
        if (idxFgInput < 0) missing.push_back(targetFgInput);
        if (idxFgOutput < 0) missing.push_back(targetFgOutput);
        if (!missing.empty()) {
            const size_t pos = (fgLastContentIdx >= 0 && fgLastContentIdx < (int)lines.size())
                ? (size_t)(fgLastContentIdx + 1) : lines.size();
            lines.insert(lines.begin() + pos, missing.begin(), missing.end());
        }
    } else {
        if (!lines.empty() && !lines.back().empty()) lines.push_back("");
        lines.push_back("[FrameGen]");
        lines.push_back(targetEnabled);
        lines.push_back(targetFgInput);
        lines.push_back(targetFgOutput);
    }

    std::string out;
    out.reserve(raw.size() + 64);
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size() || trailingNl) out += nl;
    }
    if (out == raw) return true;

    const std::string tmp = path + ".tmp." + std::to_string(GetCurrentProcessId());
    FILE* wf = nullptr;
    if (fopen_s(&wf, tmp.c_str(), "wb") != 0 || !wf) {
        Log("HUD保护: 无法写入临时文件 %s", tmp.c_str());
        return false;
    }
    const bool writeOk = out.empty() || (fwrite(out.data(), 1, out.size(), wf) == out.size());
    const bool closeOk = (fclose(wf) == 0);
    if (!writeOk || !closeOk ||
        !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(tmp.c_str());
        Log("HUD保护: 替换 %s 失败", path.c_str());
        return false;
    }
    if (outChanged) *outChanged = true;
    Log("HUD保护: 已同步 %s -> [FrameGen] %s, %s, %s",
        path.c_str(), targetEnabled.c_str(), targetFgInput.c_str(), targetFgOutput.c_str());
    return true;
}

static bool UpsertSavedIniInt(const char* key, int val) {
    if (!key || !*key) return false;
    std::lock_guard<std::mutex> guard(g_settingsFileLock);
    const std::string path = ModuleDir() + "xess_proxy.saved.ini";
    std::vector<std::string> lines;
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "r") == 0 && f) {
        char buf[1024];
        while (fgets(buf, sizeof(buf), f)) {
            std::string s(buf);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            lines.push_back(std::move(s));
        }
        const bool failed = ferror(f) != 0;
        fclose(f);
        if (failed) return false;
    } else if (errno != ENOENT) {
        return false;
    }
    if (lines.empty()) {
        lines.push_back("; 跨卡 NR 用户存档（菜单“保存设置”写入；出厂默认在代码里，不会被这里覆盖）");
    }
    const std::string replacement = std::string(key) + "=" + std::to_string(val);
    bool updated = false;
    for (auto& line : lines) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        size_t a = 0, b = eq;
        while (a < b && (line[a] == ' ' || line[a] == '\t')) ++a;
        while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t')) --b;
        if (line.compare(a, b - a, key) == 0) {
            line = replacement;
            updated = true;
            break;
        }
    }
    if (!updated) lines.push_back(replacement);

    const std::string tmp = path + ".tmp." + std::to_string(GetCurrentProcessId());
    FILE* wf = nullptr;
    if (fopen_s(&wf, tmp.c_str(), "w") != 0 || !wf) return false;
    for (const auto& line : lines) {
        fprintf(wf, "%s\n", line.c_str());
    }
    const bool writeFailed = ferror(wf) != 0;
    if (fclose(wf) != 0 || writeFailed ||
        !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(tmp.c_str());
        return false;
    }
    return true;
}

static void SetHudProtectModeInternal(int newMode, bool syncOptiIni, bool persistMode) {
    newMode = std::clamp(newMode, 0, 2);
    const int prevMode = g_hudProtectMode.exchange(newMode, std::memory_order_relaxed);
    BformSyncXeFgUiMode(newMode);
    if (!syncOptiIni) return;
    if (newMode == 1) {
        bool changed = false;
        const bool ok = SyncOptiScalerFgInput(true, false, &changed);
        if (persistMode) UpsertSavedIniInt("hud_protect_mode", 1);
        if (ok) {
            SetHudOptiSyncNotice("已将 OptiScaler.ini 设为 FGInput=dlssg，\n请重启游戏并使游戏自带的 DLSS 帧生成处于工作状态", false);
        } else {
            SetHudOptiSyncNotice("未找到 OptiScaler.ini，请手动设置 FGInput=dlssg 并重启游戏", true);
        }
        Log("菜单(HUD保护): 模式 -> %d (原生HUDless通道, syncOk=%d, changed=%d)", newMode, (int)ok, (int)changed);
    } else {
        const bool leavingNative = (prevMode == 1);
        bool changed = false;
        const bool ok = SyncOptiScalerFgInput(false, !leavingNative, &changed);
        if (persistMode && (leavingNative || changed)) UpsertSavedIniInt("hud_protect_mode", newMode);
        if (leavingNative || changed) {
            if (ok) {
                SetHudOptiSyncNotice("已将 OptiScaler.ini 的 FGInput 还原为 nofg，\n重启游戏后彻底生效", false);
            } else {
                SetHudOptiSyncNotice("未找到 OptiScaler.ini，请手动将 FGInput 还原为 nofg", true);
            }
        } else if (prevMode != newMode) {
            SetHudOptiSyncNotice("", false);
        }
        if (prevMode != newMode) {
            Log("菜单(HUD保护): 模式 -> %d (%s, restoreOk=%d, changed=%d)",
                newMode, newMode == 2 ? "启发式捕获" : "关闭", (int)ok, (int)changed);
        }
    }
}

static void SetHudProtectModeFromMenu(int newMode) {
    SetHudProtectModeInternal(newMode, true, true);
}
static bool SaveParamsToFile(const Params& p) {
    std::lock_guard guard(g_settingsFileLock);
    std::string path = ModuleDir() + "xess_proxy.saved.ini";
    FILE* f = nullptr;
    const std::string prefix=NetworkPrefix();
    const bool amd=prefix=="amd.";
    std::string retained;
    FILE* old=nullptr;
    if(fopen_s(&old,path.c_str(),"r")==0 && old){
        char buf[512];
        while(fgets(buf,sizeof buf,old)){
            std::string_view row(buf);
            auto k=row.substr(0,row.find('='));
            if((k.starts_with("amd.") && !amd) ||
               (k.starts_with("nvidia.") && prefix!="nvidia.") ||
               (!amd && NrAmdKey(k))) retained+=buf;
            if(NrNetworkKey(k)){
                if(prefix!="amd.") retained+="amd."+std::string(buf);
                if(prefix!="nvidia.") retained+="nvidia."+std::string(buf);
            }
            if(!retained.empty() && retained.back()!='\n') retained+='\n';
        }
        const bool failed=ferror(old)!=0;
        fclose(old);
        if(failed) return false;
    } else if(errno!=ENOENT) return false;
    std::string tmp=path+".tmp."+std::to_string(GetCurrentProcessId());
    if (fopen_s(&f, tmp.c_str(), "w") != 0 || !f) { Log("菜单: 保存失败（打不开 %s）", path.c_str()); return false; }
    fprintf(f, "; 跨卡 NR 用户存档（菜单“保存设置”写入；出厂默认在代码里，不会被这里覆盖）\n");
    fputs(retained.c_str(),f);
    if(amd){
    fprintf(f, "processing_mode=%u\n", unsigned(p.processing.mode));
    for (std::size_t i = 0; i < p.processing.values.size(); ++i)
        fprintf(f, "processing.%s=%.6f\n", NrProcessing::keys[i].name, p.processing.values[i]);
    }
    fprintf(f, "gain=%.6f\nlimit=%.6f\nedge=%.6f\nsat=%.6f\ntemporal=%.6f\n", p.gain, p.limit, p.edge, p.sat, p.temporal);
    fprintf(f, "motion_alpha=%.6f\nmotion_lo=%.6f\nmotion_hi=%.6f\n", p.motionAlpha, p.motionLo, p.motionHi);
    fprintf(f, "mv_conf=%.6f\ngate_k=%.6f\n", p.mvConf, p.gateK);
    fprintf(f, "transfer=%.6f\ncolour=%.6f\njitter=%.6f\nde_jitter_sign=%.1f\n", p.transfer, p.colorStr, p.jitter, p.dejitterSign);
    fprintf(f, "ui_scale=%.6f\nvar_gain=%.6f\n", p.uiScale, p.varGain);
    if(!prefix.empty()){
        auto net=[&](const char* key,double val){ fprintf(f,"%s%s=%.6f\n",prefix.c_str(),key,val); };
        net("nr_intensity",p.nrIntensity); net("nr_style",p.nrStyle); net("nr_tone",p.nrTone);
        net("nr_struct",p.nrStruct); net("nr_skin",p.nrSkin);
        net("nr_automask",p.nrAutoMask); net("nr_ctrl_on",p.nrCtrlOn);
    }
    if(prefix=="nvidia.") fprintf(f,"nvidia.nr_model_preset=%d\n",p.nvModelPreset);
    if(amd) fprintf(f,"nr_grade=%.6f\n",p.nrGrade);
    fprintf(f, "debug_view=%d\nde_jitter=%d\nbypass=%d\nuse_gpu_resid=%d\n",
            p.debugView, (int)p.dejitter, (int)p.bypass, (int)p.useGpuRes);
    fprintf(f, "mirror=%d\n", (int)p.mirrorOn);
    if(amd) fprintf(f, "pp_enabled=%d\npp_inverse=%d\npp_exposure=%d\npp_bias=%.6f\npp_curve=%d\npp_contrast=%.6f\npp_saturation=%.6f\n",
            (int)p.ppOn, (int)p.ppInverse, p.ppExpMode, p.ppBias, p.ppCurve, p.ppContrast, p.ppSat);
    fprintf(f, "nr_scale_mode=%d\n", p.nrScaleMode);
    fprintf(f, "diag_log=%d\n", (int)p.diagLogOn);
    fprintf(f, "hdr_override=%d\nhdr_curve=%d\nhdr_exp_source=%d\nhdr_white_scale=%.6f\nhdr_pq_white_nits=%.2f\nhdr_chroma_clamp=%.3f\n",
            p.hdrOverride, p.hdrCurve, p.hdrExpSource, p.hdrWhiteScale, p.hdrPqWhiteNits, p.hdrChromaClamp);
    fprintf(f, "hdr_hist_auto_exp=%d\nsdr_black_restore=%d\nhdr_black_restore=%d\n",
            p.hdrHistAutoExp, p.sdrBlackRestore, p.hdrBlackRestore);
    fprintf(f, "detail_stability=%d\ndetail_stab_alpha=%.6f\n", p.detailStability, p.detailStabAlpha);
    const auto& legacy = p.fastTuning[FastMethodIndex(p.fastMethod)];
    fprintf(f, "fast_on=%d\nfast_method=%d\nfast_passes=%.6f\nfast_il_passes=%d\nfast_halo_limit=%d\nfast_fine=%.6f\nfast_edit_strength=%.6f\n",
            (int)p.fastOn, p.fastMethod, legacy.passes, p.fastIlPasses, (int)legacy.haloLimit, legacy.fine, p.fastEditStrength);
    for (size_t i = 0; i < p.fastTuning.size(); ++i) {
        const auto& tuning = p.fastTuning[i];
        fprintf(f, "fast_method_%zu_tuning=%.6f,%.6f,%d\n", i + 1, tuning.passes, tuning.fine, (int)tuning.haloLimit);
    }
    fprintf(f, "fast_il_depth_disocclusion=%d\nfast_il_preset=%d\n", (int)p.fastIlDepthDisocclusion, p.fastIlPreset);
    if(amd) fprintf(f, "nr_pre_history=%d\nnr_post_history=%.6f\nnr_new_noise=%d\n",
            (int)p.nrPreHistory, p.nrPostHistory, (int)p.nrNewNoise);
    fprintf(f, "nr_mv_multiplier_x=%.6f\nnr_mv_multiplier_y=%.6f\nnr_depth_mode=%d\nnr_require_b_motion=%d\n",
            p.nrMvMultiplierX, p.nrMvMultiplierY, p.nrDepthMode, (int)p.nrRequireBMotion);
    fprintf(f, "keep_b_overlay_unfocused=%d\n", (int)p.keepBOverlayUnfocused);
    fprintf(f, "xefg_mult=%d\nnr_bypass=%d\nnr_stack_count=%d\nxefg_last_mult=%d\nxefg_wave_matrices=%d\nxefg_network_port=%d\nxefg_native_aco=%d\nxefg_fps_cap_mode=%d\nxefg_fps_cap_manual=%d\n",
            BformNormalizeXeFgMult(p.xefgMult), (int)p.nrBypass, std::clamp(p.nrStackCount, 1, kMaxNrStackLayers),
            std::max(2, BformNormalizeXeFgMult(p.xefgLastMult)),
            std::clamp(p.xefgWaveMatrices, 0, 3), (int)p.xefgNetworkPort, (int)p.xefgNativeAco,
            std::clamp(p.xefgFpsCapMode, 0, 2), std::clamp(p.xefgFpsCapManual, 20, 120));
    for (int li = 1; li < kMaxNrStackLayers; ++li) {
        const auto& lc = p.nrStackLayers[li];
        fprintf(f, "nr_stack_layer_%d=%.4f,%u,%.4f,%.4f,%.4f,%u\n", li + 1,
                lc.intensity, lc.style, lc.localTone, lc.localStruct, lc.skinStruct, lc.useAutoMask);
    }
    for (int li = 0; li < kMaxNrStackLayers; ++li) {
        const auto& L = p.nrChainLayers[li];
        fprintf(f, "nr_chain_%d_cfg=%d,%d,%u,%d,%.3f,%d,%u,%u,%d,%d,%d,%d,%.3f\n", li + 1,
                int(L.enabled), L.network, unsigned(L.processing.mode),
                int(L.preHistory), L.postHistory, int(L.newNoise),
                L.passesMode, L.legacyPasses, int(L.unlockPasses),
                TwoRadeonNrNormalizeHotkey(p.nrLayerToggleVk[li]),
                int(L.fastEnabled), L.fastMethod, L.fastEditStrength);
        fprintf(f, "nr_chain_%d_ctrl=%.4f,%u,%.4f,%.4f,%.4f,%u\n", li + 1,
                L.ctrl.intensity, L.ctrl.style, L.ctrl.localTone, L.ctrl.localStruct, L.ctrl.skinStruct, L.ctrl.useAutoMask);
        for (int pk = 0; pk < 3; ++pk) {
            const auto& pc = L.passCtrl[pk];
            fprintf(f, "nr_chain_%d_pass_%d=%d,%.4f,%u,%.4f,%.4f,%.4f,%u\n", li + 1, pk + 2,
                    int(L.passFollow[pk]), pc.intensity, pc.style, pc.localTone, pc.localStruct, pc.skinStruct, pc.useAutoMask);
        }
        if (li > 0) {
            for (std::size_t ki = 0; ki < std::size(NrProcessing::keys); ++ki) {
                const auto& key = NrProcessing::keys[ki];
                if (std::fabs(L.processing.values[ki] - key.def) > 1e-4f) {
                    fprintf(f, "nr_chain_%d_proc.%s=%.4f\n", li + 1, key.name, L.processing.values[ki]);
                }
            }
        }
    }
    fprintf(f, "inspect_cfg=%u,%.4f,%.4f,%d,%d,%u,%d,%d\n",
            p.inspect.compare, p.inspect.split, p.inspect.zoom, int(p.inspect.swap),
            p.inspect.layer, p.inspect.debugView, int(p.inspect.applyModel), int(p.inspect.skinMask));
    fprintf(f, "hud_on=%d\nhud_detail=%d\nhud_corner=%d\nhud_scale=%.3f\n",
            (int)p.hudOn, (int)p.hudDetail, std::clamp(p.hudCorner, 0, 3), std::clamp(p.hudScale, 0.6f, 2.0f));
    fprintf(f, "hud_protect_mode=%d\nhud_protect_epsilon=%.4f\nhud_protect_limit_pct=%.2f\n",
            std::clamp(p.hudProtectMode, 0, 2),
            std::clamp(p.hudProtectEpsilon, 0.0f, 0.300f),
            std::clamp(p.hudProtectLimitPct, 5.0f, 60.0f));
    fprintf(f, "hotkey_menu=%d\nhotkey_nr=%d\nhotkey_hud=%d\nhotkey_hud_detail=%d\nhotkey_xefg=%d\n",
            p.hotkeyMenu, p.hotkeyNr, p.hotkeyHud, p.hotkeyHudDetail, p.hotkeyXefg);
    const bool writeFailed=ferror(f)!=0;
    if(fclose(f)!=0 || writeFailed || !MoveFileExA(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){
        DeleteFileA(tmp.c_str());
        Log("菜单: 保存失败，原存档未修改");
        return false;
    }
    WriteDiagFlagFile(p.diagLogOn);
    Log("菜单: 已保存设置 → %s", path.c_str());
    return true;
}
static bool LoadParamsFromFile(Params& p) {   // 只覆盖文件里出现的键
    std::string path = ModuleDir() + "xess_proxy.saved.ini";
    std::lock_guard guard(g_settingsFileLock);
    const std::string_view prefix=NetworkPrefix();
    WIN32_FILE_ATTRIBUTE_DATA iniFad{}, cfgFad{};
    const bool hasIniAttr = (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &iniFad) != 0);
    std::string cfgPath = ModuleDir() + "xess_proxy.log.txt";
    const bool hasCfgAttr = (GetFileAttributesExA(cfgPath.c_str(), GetFileExInfoStandard, &cfgFad) != 0);
    const bool allowIniDiagLog = !hasCfgAttr || (hasIniAttr && CompareFileTime(&iniFad.ftLastWriteTime, &cfgFad.ftLastWriteTime) > 0);
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "r") != 0 || !f) { Log("菜单: 没有存档（%s）", path.c_str()); return false; }
    char line[256]; int n = 0;
    p.nvModelPreset=0;
    p.processing = {};
    std::array<bool, 3> methodTuningSeen{};
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '='); if (!eq) continue;
        *eq = 0;
        char* k = line; while (*k == ' ' || *k == '\t') ++k;
        std::string_view key(k);
        if(key=="nvidia.nr_model_preset"){
            if(prefix=="nvidia."){
                const char* raw=eq+1;
                raw+=strspn(raw," \t");
                p.nvModelPreset=(*raw>='0' && *raw<='2' && !raw[1+strspn(raw+1," \t\r\n")]) ? *raw-'0' : 0;
                ++n;
            }
            continue;
        }
        if(key.starts_with("amd.") || key.starts_with("nvidia.")){
            if(prefix.empty() || !key.starts_with(prefix) || !NrNetworkKey(key.substr(prefix.size()))) continue;
            k+=prefix.size();
        } else if((NrAmdKey(key) && prefix!="amd.") || (NrNetworkKey(key) && prefix.empty())) continue;
        if (!strcmp(k, "mv_scale")) continue;   // 兼容旧存档：比例只由实时 FFX 契约决定
        const char* v = eq + 1;
        float fv = (float)atof(v); int iv = atoi(v);
        if (!strcmp(k, "processing_mode")) {
            p.processing.mode = iv >= 0 && iv <= NrProcessing::RenoDx
                ? static_cast<NrProcessing::Mode>(iv) : NrProcessing::Current;
        } else if (!strncmp(k, "processing.", 11)) {
            const auto i = NrProcessing::Index(k + 11);
            if (i < p.processing.values.size()) p.processing.values[i] = NrProcessing::Clamp(NrProcessing::keys[i], fv);
        } else if (!strcmp(k, "gain")) p.gain = fv;
        else if (!strcmp(k, "limit")) p.limit = fv;
        else if (!strcmp(k, "edge")) p.edge = fv;
        else if (!strcmp(k, "sat")) p.sat = fv;
        else if (!strcmp(k, "temporal")) p.temporal = fv;
        else if (!strcmp(k, "motion_alpha")) p.motionAlpha = fv;
        else if (!strcmp(k, "motion_lo")) p.motionLo = fv;
        else if (!strcmp(k, "motion_hi")) p.motionHi = fv;
        else if (!strcmp(k, "mv_conf")) p.mvConf = fv;
        else if (!strcmp(k, "gate_k")) p.gateK = fv;
        else if (!strcmp(k, "transfer")) p.transfer = fv;
        else if (!strcmp(k, "colour")) p.colorStr = fv;
        else if (!strcmp(k, "jitter")) p.jitter = fv;
        else if (!strcmp(k, "de_jitter_sign")) p.dejitterSign = fv;
        else if (!strcmp(k, "ui_scale")) p.uiScale = fv;
        else if (!strcmp(k, "var_gain")) p.varGain = fv;
        else if (!strcmp(k, "nr_intensity")) p.nrIntensity = fv;
        else if (!strcmp(k, "nr_style")) p.nrStyle = iv;
        else if (!strcmp(k, "nr_tone")) p.nrTone = fv;
        else if (!strcmp(k, "nr_struct")) p.nrStruct = fv;
        else if (!strcmp(k, "nr_skin")) p.nrSkin = fv;
        else if (!strcmp(k, "nr_grade")) p.nrGrade = fv;
        else if (!strcmp(k, "nr_automask")) p.nrAutoMask = (iv != 0);
        else if (!strcmp(k, "nr_ctrl_on")) p.nrCtrlOn = (iv != 0);
        else if (!strcmp(k, "nr_pre_history")) p.nrPreHistory = iv != 0;
        else if (!strcmp(k, "nr_post_history")) p.nrPostHistory = fv;
        else if (!strcmp(k, "nr_new_noise")) p.nrNewNoise = iv != 0;
        else if (!strcmp(k, "nr_mv_multiplier_x")) p.nrMvMultiplierX = fv;
        else if (!strcmp(k, "nr_mv_multiplier_y")) p.nrMvMultiplierY = fv;
        else if (!strcmp(k, "nr_depth_mode")) p.nrDepthMode = iv;
        else if (!strcmp(k, "nr_require_b_motion")) p.nrRequireBMotion = iv != 0;
        else if (!strcmp(k, "keep_b_overlay_unfocused")) p.keepBOverlayUnfocused = iv != 0;
        else if (!strcmp(k, "xefg_mult")) p.xefgMult = BformNormalizeXeFgMult(iv);
        else if (!strcmp(k, "nr_bypass")) p.nrBypass = (iv != 0);
        else if (!strcmp(k, "nr_stack_count")) p.nrStackCount = std::clamp(iv, 1, kMaxNrStackLayers);
        else if (!strncmp(k, "nr_stack_layer_", 15)) {
            const int lnum = atoi(k + 15);
            if (lnum >= 2 && lnum <= kMaxNrStackLayers) {
                float inten = 1.0f, tone = 0.0f, st = 1.0f, skin = -1.0f;
                unsigned sty = 0u, mask = 0u;
                if (sscanf_s(v, "%f,%u,%f,%f,%f,%u", &inten, &sty, &tone, &st, &skin, &mask) >= 5) {
                    auto& dst = p.nrStackLayers[lnum - 1];
                    dst.intensity = std::clamp(inten, 0.0f, 2.0f);
                    dst.style = (sty <= 2u) ? sty : 0u;
                    dst.localTone = std::clamp(tone, 0.0f, 2.0f);
                    dst.localStruct = std::clamp(st, 0.0f, 2.0f);
                    dst.skinStruct = std::clamp(skin, -1.0f, 1.0f);
                    dst.useAutoMask = mask ? 1u : 0u;
                    p.nrChainLayers[lnum - 1].ctrl = dst;
                }
            }
        }
        else if (!strncmp(k, "nr_chain_", 9)) {
            int lnum = 0;
            const char* rest = strchr(k + 9, '_');
            if (rest) lnum = atoi(k + 9);
            if (lnum >= 1 && lnum <= kMaxNrStackLayers && rest) {
                p.hasChainLayers = true;
                auto& L = p.nrChainLayers[lnum - 1];
                if (!strcmp(rest, "_cfg")) {
                    int en = 1, net = -1, preH = 1, newN = 1, unl = 0, tvk = 0, fOn = 0, fM = 4;
                    unsigned pMode = 2u, passesM = 1u, legP = 1u;
                    float postH = 1.0f, fEdit = 2.0f;
                    if (sscanf_s(v, "%d,%d,%u,%d,%f,%d,%u,%u,%d,%d,%d,%d,%f",
                                 &en, &net, &pMode, &preH, &postH, &newN, &passesM, &legP, &unl, &tvk, &fOn, &fM, &fEdit) >= 10) {
                        L.enabled = (en != 0);
                        L.network = std::clamp(net, -1, 8);
                        L.processing.mode = (pMode <= 2u) ? static_cast<NrProcessing::Mode>(pMode) : NrProcessing::RenoDx;
                        L.preHistory = (preH != 0);
                        L.postHistory = std::clamp(postH, 0.0f, 1.0f);
                        L.newNoise = (newN != 0);
                        L.passesMode = (passesM == 0u) ? 0u : 1u;
                        L.unlockPasses = (unl != 0);
                        L.legacyPasses = std::clamp(legP, 1u, L.unlockPasses ? 30u : 4u);
                        p.nrLayerToggleVk[lnum - 1] = TwoRadeonNrNormalizeHotkey(tvk);
                        L.fastEnabled = (fOn != 0);
                        L.fastMethod = std::clamp(fM, 0, 4);
                        L.fastEditStrength = std::clamp(fEdit, 0.0f, 4.0f);
                    }
                } else if (!strcmp(rest, "_ctrl")) {
                    float inten = 1.0f, tone = 0.0f, st = 1.0f, skin = -1.0f;
                    unsigned sty = 0u, mask = 0u;
                    if (sscanf_s(v, "%f,%u,%f,%f,%f,%u", &inten, &sty, &tone, &st, &skin, &mask) >= 5) {
                        L.ctrl = {std::clamp(inten, 0.0f, 2.0f), (sty <= 2u) ? sty : 0u,
                                  std::clamp(tone, 0.0f, 2.0f), std::clamp(st, 0.0f, 2.0f),
                                  std::clamp(skin, -1.0f, 1.0f), mask ? 1u : 0u};
                        p.nrStackLayers[lnum - 1] = L.ctrl;
                    }
                } else if (!strncmp(rest, "_pass_", 6)) {
                    const int pnum = atoi(rest + 6);
                    if (pnum >= 2 && pnum <= 4) {
                        int fol = 1; float inten = 1.0f, tone = 0.0f, st = 1.0f, skin = -1.0f;
                        unsigned sty = 0u, mask = 0u;
                        if (sscanf_s(v, "%d,%f,%u,%f,%f,%f,%u", &fol, &inten, &sty, &tone, &st, &skin, &mask) >= 6) {
                            L.passFollow[pnum - 2] = (fol != 0);
                            L.passCtrl[pnum - 2] = {std::clamp(inten, 0.0f, 2.0f), (sty <= 2u) ? sty : 0u,
                                                    std::clamp(tone, 0.0f, 2.0f), std::clamp(st, 0.0f, 2.0f),
                                                    std::clamp(skin, -1.0f, 1.0f), mask ? 1u : 0u};
                        }
                    }
                } else if (!strncmp(rest, "_proc.", 6)) {
                    const std::size_t ki = NrProcessing::Index(rest + 6);
                    if (ki < std::size(NrProcessing::keys))
                        L.processing.values[ki] = NrProcessing::Clamp(NrProcessing::keys[ki], fv);
                }
            }
        }
        else if (!strcmp(k, "inspect_cfg")) {
            unsigned cmp = 0u, dbg = 0u;
            float sp = 0.5f, zm = 1.0f;
            int sw = 0, ly = 0, ap = 1, sm = 0;
            if (sscanf_s(v, "%u,%f,%f,%d,%d,%u,%d,%d", &cmp, &sp, &zm, &sw, &ly, &dbg, &ap, &sm) >= 7) {
                p.hasChainLayers = true;
                p.inspect.compare = std::min(cmp, 2u);
                p.inspect.split = std::clamp(sp, 0.0f, 1.0f);
                p.inspect.zoom = std::clamp(zm, 1.0f, 2.0f);
                p.inspect.swap = (sw != 0);
                p.inspect.layer = std::clamp(ly, 0, kMaxNrStackLayers);
                p.inspect.debugView = std::min(dbg, 3u);
                p.inspect.applyModel = (ap != 0);
                p.inspect.skinMask = (sm != 0);
                p.inspect.hold = false; // never persist frozen frame across restarts
            }
        }
        else if (!strcmp(k, "xefg_last_mult")) { const int lm = BformNormalizeXeFgMult(iv); if (lm >= 2) p.xefgLastMult = lm; }
        else if (!strcmp(k, "xefg_wave_matrices")) p.xefgWaveMatrices = std::clamp(iv, 0, 3);
        else if (!strcmp(k, "xefg_network_port")) p.xefgNetworkPort = (iv != 0);
        else if (!strcmp(k, "xefg_native_aco")) p.xefgNativeAco = (iv != 0);
        else if (!strcmp(k, "xefg_share_flows") || !strcmp(k, "xefg_half_inputs") ||
                 !strcmp(k, "xefg_xmx") || !strcmp(k, "xefg_queue_target") ||
                 !strcmp(k, "xefg_even_pacing")) { /* legacy ignored */ }
        else if (!strcmp(k, "xefg_fps_cap_mode")) p.xefgFpsCapMode = std::clamp(iv, 0, 2);
        else if (!strcmp(k, "xefg_fps_cap_manual")) p.xefgFpsCapManual = std::clamp(iv, 20, 120);
        else if (!strcmp(k, "hud_on")) p.hudOn = (iv != 0);
        else if (!strcmp(k, "hud_detail")) p.hudDetail = (iv != 0);
        else if (!strcmp(k, "hud_corner")) p.hudCorner = std::clamp(iv, 0, 3);
        else if (!strcmp(k, "hud_scale")) p.hudScale = std::clamp(fv, 0.6f, 2.0f);
        else if (!strcmp(k, "hud_protect_mode")) p.hudProtectMode = std::clamp(iv, 0, 2);
        else if (!strcmp(k, "hud_protect_epsilon") && std::isfinite(fv)) p.hudProtectEpsilon = std::clamp(fv, 0.0f, 0.300f);
        else if (!strcmp(k, "hud_protect_limit_pct") && std::isfinite(fv)) p.hudProtectLimitPct = std::clamp(fv, 5.0f, 60.0f);
        else if (!strcmp(k, "hotkey_menu")) p.hotkeyMenu = TwoRadeonNrNormalizeHotkey(iv);
        else if (!strcmp(k, "hotkey_nr")) p.hotkeyNr = TwoRadeonNrNormalizeHotkey(iv);
        else if (!strcmp(k, "hotkey_hud")) p.hotkeyHud = TwoRadeonNrNormalizeHotkey(iv);
        else if (!strcmp(k, "hotkey_hud_detail")) p.hotkeyHudDetail = TwoRadeonNrNormalizeHotkey(iv);
        else if (!strcmp(k, "hotkey_xefg")) p.hotkeyXefg = TwoRadeonNrNormalizeHotkey(iv);
        else if (!strcmp(k, "debug_view")) p.debugView = iv;
        else if (!strcmp(k, "de_jitter")) p.dejitter = (iv != 0);
        else if (!strcmp(k, "bypass")) p.bypass = (iv != 0);
        else if (!strcmp(k, "use_gpu_resid")) p.useGpuRes = (iv != 0);
        else if (!strcmp(k, "mirror")) p.mirrorOn = (iv != 0);
        else if (!strcmp(k, "pp_enabled")) p.ppOn = (iv != 0);
        else if (!strcmp(k, "pp_inverse")) p.ppInverse = (iv != 0);
        else if (!strcmp(k, "pp_exposure")) p.ppExpMode = (iv >= 0 && iv < 3) ? iv : 1;
        else if (!strcmp(k, "pp_bias")) p.ppBias = fv;
        else if (!strcmp(k, "pp_curve")) p.ppCurve = (iv >= 0 && iv < 7) ? iv : 3;
        else if (!strcmp(k, "pp_contrast")) p.ppContrast = fv;
        else if (!strcmp(k, "pp_saturation")) p.ppSat = fv;
        else if (!strcmp(k, "nr_scale_mode")) p.nrScaleMode = (iv >= 0 && iv <= 8) ? iv : 0;
        else if (!strcmp(k, "diag_log")) { if (allowIniDiagLog) p.diagLogOn = (iv != 0); }
        else if (!strcmp(k, "hdr_override")) p.hdrOverride = (iv >= 0 && iv <= 3) ? iv : 0;
        else if (!strcmp(k, "hdr_curve")) p.hdrCurve = (iv >= 0 && iv <= 1) ? iv : 0;
        else if (!strcmp(k, "hdr_exp_source")) p.hdrExpSource = (iv >= 0 && iv <= 1) ? iv : 0;
        else if (!strcmp(k, "hdr_hist_auto_exp")) p.hdrHistAutoExp = (iv != 0);
        else if (!strcmp(k, "sdr_black_restore")) p.sdrBlackRestore = std::clamp(iv, 0, 2);
        else if (!strcmp(k, "hdr_black_restore")) p.hdrBlackRestore = std::clamp(iv, 0, 2);
        else if (!strcmp(k, "hdr_white_scale")) p.hdrWhiteScale = std::clamp(fv, 0.1f, 8.0f);
        else if (!strcmp(k, "hdr_pq_white_nits")) p.hdrPqWhiteNits = std::clamp(fv, 80.0f, 1000.0f);
        else if (!strcmp(k, "hdr_chroma_clamp")) p.hdrChromaClamp = std::clamp(fv, 0.0f, 1.0f);
        else if (!strcmp(k, "detail_stability")) p.detailStability = (iv != 0);
        else if (!strcmp(k, "detail_stab_alpha") && std::isfinite(fv)) p.detailStabAlpha = std::clamp(fv, 0.05f, 0.5f);
        else if (!strcmp(k, "fast_on")) p.fastOn = (iv != 0);
        else if (!strcmp(k, "fast_method")) p.fastMethod = std::clamp(iv, 0, 4);
        else if (!strcmp(k, "fast_passes") && std::isfinite(fv)) {
            for (size_t i = 0; i < p.fastTuning.size(); ++i)
                if (!methodTuningSeen[i]) p.fastTuning[i].passes = std::clamp(fv, 0.5f, 8.0f);
        }
        else if (!strcmp(k, "fast_il_passes")) p.fastIlPasses = std::clamp(iv, 2, 8);
        else if (!strcmp(k, "fast_il_depth_disocclusion")) p.fastIlDepthDisocclusion = iv != 0;
        else if (!strcmp(k, "fast_il_preset")) p.fastIlPreset = iv == 2 ? 2 : 1;
        else if (!strcmp(k, "fast_halo_limit")) {
            for (size_t i = 0; i < p.fastTuning.size(); ++i)
                if (!methodTuningSeen[i]) p.fastTuning[i].haloLimit = iv != 0;
        } else if (!strcmp(k, "fast_fine") && std::isfinite(fv)) {
            for (size_t i = 0; i < p.fastTuning.size(); ++i)
                if (!methodTuningSeen[i]) p.fastTuning[i].fine = std::clamp(fv, 0.0f, 3.0f);
        } else if (!strncmp(k, "fast_method_", 12) && k[12] >= '1' && k[12] <= '3' &&
                   !strcmp(k + 13, "_tuning")) {
            float passes = 0.0f, fine = 0.0f;
            int halo = 0;
            if (sscanf_s(v, "%f,%f,%d", &passes, &fine, &halo) == 3 && std::isfinite(passes) && std::isfinite(fine)) {
                const size_t i = static_cast<size_t>(k[12] - '1');
                p.fastTuning[i] = {std::clamp(passes, 0.5f, 8.0f), std::clamp(fine, 0.0f, 3.0f), halo != 0};
                methodTuningSeen[i] = true;
            }
        }
        else if (!strcmp(k, "fast_edit_strength")) p.fastEditStrength = std::clamp(fv, 0.0f, 4.0f);
        else continue;
        ++n;
    }
    fclose(f);
    Log("菜单: 已读取存档 %d 项（%s）", n, path.c_str());
    return n > 0;
}

static const char* kPreprocessHLSL = R"(
static const float3 kPpLuma = float3(0.2126, 0.7152, 0.0722);
float3 PpClean3(float3 texel) {
    return ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
}
float3 PpSrgbEnc(float3 v) {
    v = saturate(PpClean3(v));
    float3 a = 12.92 * v;
    float3 b = 1.055 * pow(max(v, 1e-8), 1.0 / 2.4) - 0.055;
    return lerp(a, b, step(0.0031308, v));
}
float3 PpSrgbDec(float3 v) {
    v = saturate(PpClean3(v));
    float3 a = v / 12.92;
    float3 b = pow(max((v + 0.055) / 1.055, 1e-6), 2.4);
    return lerp(a, b, step(0.04045, v));
}
float3 PpHdrCurveEnc(float3 v, float hdrCurve) {
    v = clamp(v, 0.0, 1000.0);
    float m = max(v.r, max(v.g, v.b));
    if (hdrCurve > 0.5) {
        if (m <= 0.75) return v;
        float e = (m - 0.75) * 4.0;
        float h = 0.75 + 0.25 * (e * rsqrt(e * e + 1.0));
        return v * (h / max(m, 1e-6));
    }
    if (m <= 1e-6) return float3(0.0, 0.0, 0.0);
    return v * rsqrt(m * m + 1.0);
}
float3 PpHdrCurveInv(float3 y, float hdrCurve) {
    y = max(y, 0.0);
    float m = max(y.r, max(y.g, y.b));
    if (hdrCurve > 0.5) {
        if (m <= 0.75) return y;
        float u = min((m - 0.75) * 4.0, 0.999999);
        float h = 0.75 + 0.25 * (u * rsqrt(max(1.0 - u * u, 1e-8)));
        return y * (h / max(m, 1e-6));
    }
    if (m <= 1e-6) return float3(0.0, 0.0, 0.0);
    float mc = min(m, 0.999999);
    return y * rsqrt(max(1.0 - mc * mc, 1e-8));
}
float3 PpNeutral(float3 c) {
    float peak = max(c.r, max(c.g, c.b));
    if (peak < 0.76) return c;
    float np = 1.0 - 0.0576 / (peak - 0.52);
    c *= np / max(peak, 1e-6);
    float g = 1.0 - 1.0 / (0.15 * (peak - np) + 1.0);
    return lerp(c, float3(np, np, np), g);
}
float3 PpNeutralInv(float3 y) {
    float np = max(y.r, max(y.g, y.b));
    if (np < 0.76) return y;
    float peak = 0.0576 / max(1.0 - np, 1.0 / 128.0) + 0.52;
    float g = 1.0 - 1.0 / (0.15 * (peak - np) + 1.0);
    return max((y - g * np) / max(1.0 - g, 1e-6) * (peak / max(np, 1e-6)), 0.0);
}
float PpHable1(float x) {
    return ((x * (0.15 * x + 0.05) + 0.004) / (x * (0.15 * x + 0.50) + 0.06)) - 0.02 / 0.30;
}
float PpHableInv1(float y) {
    float w = PpHable1(11.2);
    float t = min(y * w + 0.02 / 0.30, 0.999);
    float qa = 0.15 * (1.0 - t);
    float qb = 0.05 - 0.50 * t;
    float qc = 0.004 - 0.06 * t;
    return max((-qb + sqrt(max(qb * qb - 4.0 * qa * qc, 0.0))) / (2.0 * qa), 0.0);
}
float PpGt1(float x) {
    const float P = 1.0, a = 1.0, m = 0.22, l = 0.4, c = 1.33;
    const float l0 = ((P - m) * l) / a, S0 = m + l0, S1 = m + a * l0;
    const float C2 = (a * P) / (P - S1), CP = -C2 / P;
    float w0 = 1.0 - smoothstep(0.0, m, x);
    float w2 = step(S0, x);
    float w1 = 1.0 - w0 - w2;
    float T = m * pow(max(x, 0.0) / m, c);
    float S = P - (P - S1) * exp(CP * (x - S0));
    float L = m + a * (x - m);
    return T * w0 + L * w1 + S * w2;
}
float PpGtInv1(float y) {
    const float P = 1.0, a = 1.0, m = 0.22, l = 0.4, c = 1.33;
    const float l0 = ((P - m) * l) / a, S0 = m + l0, S1 = m + a * l0;
    const float C2 = (a * P) / (P - S1);
    if (y >= PpGt1(64.0)) return 64.0;
    if (y >= S0) return S0 - log(max((P - y) / (P - S1), 1e-30)) / C2;
    if (y >= m) return y;
    float t = pow(max(y, 0.0) / m, 1.0 / c);
    [unroll] for (int i = 0; i < 4; ++i) {
        float s = t * t * (3.0 - 2.0 * t), ds = 6.0 * t * (1.0 - t), tc = pow(t, c);
        float g = tc * (1.0 - s) + t * s - y / m;
        float dg = c * pow(max(t, 1e-20), c - 1.0) * (1.0 - s) - tc * ds + s + t * ds;
        t = clamp(t - g / max(dg, 1e-6), 0.0, 1.0);
    }
    return m * t;
}
float PpAgxSig(float x) {
    float x2 = x * x, x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}
float PpAgxDsig(float x) {
    float x2 = x * x, x4 = x2 * x2;
    return 93.0 * x4 * x - 200.7 * x4 + 127.84 * x2 * x - 20.604 * x2 + 0.8596 * x + 0.1191;
}
float PpAgxSigInv(float y) {
    y = clamp(y, PpAgxSig(0.0), PpAgxSig(1.0));
    float lo = 0.0, hi = 1.0;
    [unroll] for (int i = 0; i < 8; ++i) {
        float mid = 0.5 * (lo + hi);
        if (PpAgxSig(mid) < y) lo = mid; else hi = mid;
    }
    float x = 0.5 * (lo + hi);
    [unroll] for (int stepIndex = 0; stepIndex < 3; ++stepIndex) x = clamp(x - (PpAgxSig(x) - y) / max(PpAgxDsig(x), 1e-6), lo, hi);
    return x;
}
float3 PpAgx(float3 c) {
    float3 v = float3(
        dot(c, float3(0.84247906, 0.07843360, 0.07922375)),
        dot(c, float3(0.04232824, 0.87846864, 0.07916613)),
        dot(c, float3(0.04237565, 0.07843360, 0.87914297))
    );
    v = clamp(log2(max(v, 1e-10)), -12.47393, 4.026069);
    v = (v + 12.47393) / 16.5;
    v = float3(PpAgxSig(v.r), PpAgxSig(v.g), PpAgxSig(v.b));
    float3 o = float3(
        dot(v, float3( 1.19687901, -0.09802088, -0.09902974)),
        dot(v, float3(-0.05289685,  1.15190313, -0.09896118)),
        dot(v, float3(-0.05297164, -0.09804345,  1.15107367))
    );
    return pow(max(o, 0.0), 2.2);
}
float3 PpAgxInv(float3 y) {
    float3 v = pow(max(y, 0.0), 1.0 / 2.2);
    v = float3(
        dot(v, float3(0.84247906, 0.07843360, 0.07922375)),
        dot(v, float3(0.04232824, 0.87846864, 0.07916613)),
        dot(v, float3(0.04237565, 0.07843360, 0.87914297))
    );
    v = float3(PpAgxSigInv(v.r), PpAgxSigInv(v.g), PpAgxSigInv(v.b));
    v = exp2(v * 16.5 - 12.47393);
    return max(float3(
        dot(v, float3( 1.19687901, -0.09802088, -0.09902974)),
        dot(v, float3(-0.05289685,  1.15190313, -0.09896118)),
        dot(v, float3(-0.05297164, -0.09804345,  1.15107367))
    ), 0.0);
}
float3 PpCurveFwd(float3 x, float curveId, float hdrCurve) {
    int cid = (int)(curveId + 0.5);
    if (cid == 1) return saturate(PpNeutral(x));
    if (cid == 2) { float3 k = x * 1.2195122; return saturate(k / (1.0 + k)); }
    if (cid == 3) { float3 k = x * 2.9275228; float w = PpHable1(11.2); return saturate(float3(PpHable1(k.r), PpHable1(k.g), PpHable1(k.b)) / w); }
    if (cid == 4) { float3 k = x * 1.0052344; return saturate(float3(PpGt1(k.r), PpGt1(k.g), PpGt1(k.b))); }
    if (cid == 5) { float3 k = x * 0.7231708; return saturate((k * (2.51 * k + 0.03)) / (k * (2.43 * k + 0.59) + 0.14)); }
    if (cid == 6) return saturate(PpAgx(x * 0.8083602));
    return (hdrCurve >= 0.0) ? saturate(PpHdrCurveEnc(x, hdrCurve)) : saturate(x);
}
float3 PpCurveInv(float3 y, float curveId, float hdrCurve) {
    int cid = (int)(curveId + 0.5);
    if (cid == 1) return PpNeutralInv(y);
    if (cid == 2) { float3 yc = min(max(y, 0.0), 0.9999); return (yc / (1.0 - yc)) / 1.2195122; }
    if (cid == 3) return float3(PpHableInv1(y.r), PpHableInv1(y.g), PpHableInv1(y.b)) / 2.9275228;
    if (cid == 4) return float3(PpGtInv1(y.r), PpGtInv1(y.g), PpGtInv1(y.b)) / 1.0052344;
    if (cid == 5) {
        float3 yc = min(max(y, 0.0), 0.9999);
        float3 qa = 2.51 - 2.43 * yc, qb = 0.03 - 0.59 * yc, qc = -0.14 * yc;
        return max((-qb + sqrt(max(qb * qb - 4.0 * qa * qc, 0.0))) / max(2.0 * qa, 1e-6), 0.0) / 0.7231708;
    }
    if (cid == 6) return PpAgxInv(y) / 0.8083602;
    return (hdrCurve >= 0.0) ? PpHdrCurveInv(y, hdrCurve) : y;
}
float3 PpForwardLin(float3 lin, float gain, float curveId, float contrast, float sat, float hdrCurve) {
    float3 x = max(lin, 0.0) * gain;
    if (abs(contrast - 1.0) > 1e-4) x = 0.18 * pow(max(x / 0.18, 0.0), contrast);
    if (abs(sat - 1.0) > 1e-4) {
        float l = dot(x, kPpLuma);
        x = max(l + sat * (x - l), 0.0);
    }
    return PpCurveFwd(x, curveId, hdrCurve);
}
float3 PpBackwardNoGain(float3 y, float curveId, float contrast, float sat, float hdrCurve) {
    float3 x = PpCurveInv(y, curveId, hdrCurve);
    if (abs(sat - 1.0) > 1e-4) {
        float l = dot(x, kPpLuma);
        x = max(l + (x - l) / max(sat, 0.05), 0.0);
    }
    if (abs(contrast - 1.0) > 1e-4) {
        x = 0.18 * pow(max(x / 0.18, 0.0), 1.0 / max(contrast, 0.05));
    }
    return x;
}
float3 PpBackwardLin(float3 y, float gain, float curveId, float contrast, float sat, float hdrCurve) {
    return PpBackwardNoGain(y, curveId, contrast, sat, hdrCurve) / max(gain, 1e-4);
}
float3 PpResolveDelta(float3 dout, float din, float3 cLin, float gain, float curveId,
                      float contrast, float sat, float invOn, float hdrCurve) {
    if (invOn < 0.5) {
        return max(cLin, 0.0) * (clamp(max(dout, 1.0 / 1024.0) / max(din, 1.0 / 1024.0), 0.25, 4.0) - 1.0);
    }
    float3 w = PpForwardLin(float3(1.0, 1.0, 1.0), gain, curveId, contrast, sat, hdrCurve);
    float wMax = max(max(w.r, max(w.g, w.b)), 1.0 / 256.0);
    float3 d = PpBackwardLin(min(dout, wMax), gain, curveId, contrast, sat, hdrCurve)
             - PpBackwardLin(din, gain, curveId, contrast, sat, hdrCurve);
    float3 lim = 4.0 * abs(dout - din) / max(gain, 1e-4);
    return clamp(d, -lim, lim);
}
float3 PpResolveHdrDelta(float3 dout, float3 din, float3 cLin, float gain, float curveId,
                         float contrast, float sat, float invOn, float hdrCurve, float chromaClampOn) {
    if (max(abs(dout.r - din.r), max(abs(dout.g - din.g), abs(dout.b - din.b))) <= 1e-6) {
        return float3(0.0, 0.0, 0.0);
    }
    float3 safeRatio;
    if (invOn >= 0.5) {
        float3 p = PpBackwardNoGain(din, curveId, contrast, sat, hdrCurve);
        float3 n = PpBackwardNoGain(dout, curveId, contrast, sat, hdrCurve);
        float3 lim = 4.0 * abs(dout - din);
        float3 d = clamp(n - p, -lim, lim);
        float prepFloor = max(dot(PpBackwardNoGain(float3(1.0 / 1024.0, 1.0 / 1024.0, 1.0 / 1024.0),
                                                   curveId, contrast, sat, hdrCurve), kPpLuma), 1e-6);
        safeRatio = max(p + d, prepFloor) / max(p, prepFloor);
        if (curveId < 0.5) {
            safeRatio = float3(din.r == dout.r ? 1.0 : safeRatio.r,
                               din.g == dout.g ? 1.0 : safeRatio.g,
                               din.b == dout.b ? 1.0 : safeRatio.b);
        }
    } else {
        safeRatio = max(dout, 1.0 / 1024.0) / max(din, 1.0 / 1024.0);
    }
    float3 lg = clamp(log2(max(safeRatio, 1e-4)), -4.0, 4.0);
    float lumaD = dot(lg, kPpLuma);
    float cLim = (chromaClampOn > 0.5) ? 1.0 : 4.0;
    float3 chromaD = clamp(lg - lumaD, -cLim, cLim);
    float lumaC = clamp(lumaD, -1.5, 1.5);
    float3 mulDelta = max(cLin, 0.0) * (exp2(lumaC + chromaD) - 1.0);
    float cLum = dot(max(cLin, 0.0), kPpLuma);
    float fLum = dot(max(din, 0.0), kPpLuma);
    float sceneTrust = smoothstep(0.02, 0.12, cLum);
    float proxyTrust = smoothstep(1.0 / 1024.0, 1.0 / 64.0, fLum);
    float3 dLin = (sceneTrust * proxyTrust) * mulDelta;
    float3 cEnc = PpHdrCurveEnc(max(cLin, 0.0), hdrCurve);
    float cPeak = max(cEnc.r, max(cEnc.g, cEnc.b));
    float dPeak = max(din.r, max(din.g, din.b));
    float fadeScene = 1.0 - smoothstep(0.92, 0.995, cPeak);
    float fadeProxy = 1.0 - smoothstep(0.96, 0.999, dPeak);
    float maxLin = max(cLin.r, max(cLin.g, cLin.b));
    float peakGuard = 1.0 - smoothstep(400.0, 2000.0, maxLin);
    dLin *= fadeScene * fadeProxy * peakGuard;
    return dLin;
}
)";

static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
                    D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &br);
    // ★ UAV 屏障：UAV 写之后被 SRV/同一资源读取时必须有它，否则 GPU 内部会读到旧内容
}

static void UavBarrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    br.UAV.pResource = r;
    cl->ResourceBarrier(1, &br);
}

static const char* kBlackRestoreHlsl = R"(
Texture2D<float4> Original : register(t0);
Texture2D<float4> Final : register(t1);
Texture2D<float4> Scale : register(t2);
Texture2D<float4> BlockMeanIn : register(t3);
RWTexture2D<float4> BlockMean : register(u0);
RWTexture2D<float4> Output : register(u1);
cbuffer BlackRestore : register(b0) {
  uint2 Size;
  uint SourceEncoding;
  uint OutputEncoding;
  uint DarkGateMode;
  uint Options;
  float SourceFactor;
  float LinearUnit;
};

float3 CleanRgb(float3 texel) {
    return ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
}

static const float kPqM1 = 2610.0 / 16384.0;
static const float kPqM2 = 2523.0 / 32.0;
static const float kPqC1 = 3424.0 / 4096.0;
static const float kPqC2 = 2413.0 / 128.0;
static const float kPqC3 = 2392.0 / 128.0;

float3 PQToLinear(float3 pq) {
    float3 s = saturate(CleanRgb(pq));
    float3 p = pow(max(s, 1e-7), 1.0 / kPqM2);
    float3 num = max(p - kPqC1, 0.0);
    float3 den = max(kPqC2 - kPqC3 * p, 1e-6);
    float3 res = pow(max(num / den, 1e-7), 1.0 / kPqM1);
    return lerp(float3(0.0, 0.0, 0.0), res, step(1e-6, num) * step(1e-7, s));
}
float3 LinearToPQ(float3 linNorm) {
    float3 x = max(CleanRgb(linNorm), 0.0);
    float3 lm = pow(max(x, 1e-7), kPqM1);
    float3 pq = pow(max((kPqC1 + kPqC2 * lm) / max(1.0 + kPqC3 * lm, 1e-6), 1e-7), kPqM2);
    return lerp(float3(0.0, 0.0, 0.0), saturate(pq), step(1e-7, x));
}

float BlackRestoreWeight(float block_maximum, float dark_gate, bool smooth_gate) {
  return smooth_gate && dark_gate > 0.0
      ? 1.0 - smoothstep(0.5 * dark_gate, dark_gate, block_maximum)
      : (block_maximum <= dark_gate ? 1.0 : 0.0);
}

static const uint kScaleTexture = 1u;
static const uint kProtectPqEdges = 2u;
static const float3 kPqLuma = float3(0.2627, 0.6780, 0.0593);

float RestoreLuminance(float3 rgb, uint encoding) {
  if (encoding == 2u) return dot(PQToLinear(rgb), kPqLuma);
  return dot(max(CleanRgb(rgb), 0.0), float3(0.2126, 0.7152, 0.0722));
}

// DLSSNR-AMD: the 256 partial sums of the block's four quantities, one row each (the sum, the untouched sum, the
// untouched max, the valid count - an integer <= 4 kept as a float: every partial sum of them is exact).
groupshared float BlockPart[4][256];

[numthreads(16, 16, 1)]
void BlackRestoreReduceCS(uint3 group_id : SV_GroupID, uint3 group_thread : SV_GroupThreadID) {
  const uint thread_index = group_thread.y * 16u + group_thread.x;
  const uint2 base = group_id.xy * 32u + group_thread.xy * 2u;
  float sum_final = 0.0;
  float sum_untouched = 0.0;
  float max_untouched = 0.0;
  uint valid = 0u;
  for (uint y = 0u; y < 2u; ++y) {
    for (uint x = 0u; x < 2u; ++x) {
      const uint2 pixel = base + uint2(x, y);
      if (all(pixel < Size)) {
        sum_final += RestoreLuminance(Final.Load(int3(pixel, 0)).rgb, OutputEncoding);
        const float untouched = RestoreLuminance(Original.Load(int3(pixel, 0)).rgb, SourceEncoding) * SourceFactor;
        sum_untouched += untouched;
        max_untouched = max(max_untouched, untouched);
        ++valid;
      }
    }
  }
  BlockPart[0][thread_index] = sum_final;
  BlockPart[1][thread_index] = sum_untouched;
  BlockPart[2][thread_index] = max_untouched;
  BlockPart[3][thread_index] = float(valid);
  GroupMemoryBarrierWithGroupSync();
  // DLSSNR-AMD: the four running totals on four threads instead of all four on thread 0, each in its order
  // (partial 0, 1, ... 255): the same additions and maxima, side by side.
  if (thread_index < 4u) {
    const uint row = thread_index;
    float total = 0.0;
    [unroll(16)]
    for (uint i = 0u; i < 256u; ++i) {
      const float v = BlockPart[row][i];
      total = row == 2u ? max(total, v) : total + v;
    }
    BlockPart[row][0] = total;
  }
  GroupMemoryBarrierWithGroupSync();
  if (thread_index == 0u) {
    const float total_final = BlockPart[0][0];
    const float total_untouched = BlockPart[1][0];
    const float total_max_untouched = BlockPart[2][0];
    const float count = max(BlockPart[3][0], 1.0);
    // z carries the untouched block MAX: the commit's dark gate needs to know
    // whether the block is genuinely near-black, not merely dark ON AVERAGE -
    // a bright feature crossing a dark block lifts the mean lift estimate and
    // turns the per-block subtraction into visible blotches (KCD2 barn-scene
    // capture: 98% of pedestal mass in 32% mean-gated mixed blocks).
    BlockMean[group_id.xy] =
        float4(total_final / count, total_untouched / count, total_max_untouched, 0.0);
  }
}

[numthreads(16, 16, 1)]
void BlackRestoreApplyCS(uint3 dispatch_id : SV_DispatchThreadID) {
  const uint2 pixel = dispatch_id.xy;
  if (any(pixel >= Size)) return;
  const int2 block_max = int2((Size + 31u) / 32u) - int2(1, 1);
  const float2 block_pos = (float2(pixel) + 0.5) / 32.0 - 0.5;
  const int2 b0 = clamp(int2(floor(block_pos)), int2(0, 0), block_max);
  const int2 b1 = min(b0 + int2(1, 1), block_max);
  const float2 f = saturate(block_pos - float2(b0));
  const float4 m00 = BlockMeanIn.Load(int3(b0, 0));
  const float4 m10 = BlockMeanIn.Load(int3(int2(b1.x, b0.y), 0));
  const float4 m01 = BlockMeanIn.Load(int3(int2(b0.x, b1.y), 0));
  const float4 m11 = BlockMeanIn.Load(int3(b1, 0));
  const float unit = OutputEncoding != 1u ? 1.0
      : max((Options & kScaleTexture) != 0u ? Scale.Load(int3(0, 0, 0)).r : LinearUnit, 1e-8);
  const bool protect_edge = (Options & kProtectPqEdges) != 0u;
  // B PQ smooth-threshold comparison: convert the reference white from scRGB
  // (80 nits per unit) to normalized PQ linear light (10000 nits per unit).
  const float pq_white = LinearUnit * (80.0 / 10000.0);
  const float dark_gate = protect_edge ? 0.008 * pq_white
      : (OutputEncoding == 0u ? 0.06 : OutputEncoding == 1u ? 0.008 : 0.004) * unit;
  const float pedestal_cap = protect_edge ? 0.004 * pq_white
      : (OutputEncoding == 0u ? 0.025 : OutputEncoding == 1u ? 0.004 : 0.002) * unit;
  float pedestal;
  if (protect_edge) {
    const float4 footprint = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
                                    (1.0 - f.x) * f.y, f.x * f.y);
    const float4 dark_weight = 1.0 - smoothstep(0.5 * dark_gate, dark_gate,
                                               float4(m00.z, m10.z, m01.z, m11.z));
    const float4 lift = clamp(float4(m00.x - m00.y, m10.x - m10.y, m01.x - m01.y, m11.x - m11.y),
                              0.0, pedestal_cap);
    // The containing block contributes at least a quarter of the footprint.
    // A block rejected by the dark gate must protect its dark pixels too.
    const float rejected = dot(footprint, 1.0 - dark_weight);
    const float neighborhood = 1.0 - smoothstep(0.0, 0.25, rejected);
    pedestal = dot(footprint, lift * dark_weight) * neighborhood;
  } else {
    const float final_mean =
        m00.x * (1.0 - f.x) * (1.0 - f.y) + m10.x * f.x * (1.0 - f.y)
        + m01.x * (1.0 - f.x) * f.y + m11.x * f.x * f.y;
    const float untouched_mean =
        m00.y * (1.0 - f.x) * (1.0 - f.y) + m10.y * f.x * (1.0 - f.y)
        + m01.y * (1.0 - f.x) * f.y + m11.y * f.x * f.y;
    // Bilinearly interpolated untouched block max. The legacy hard gate on
    // this value still steps at the cutoff; DarkGateMode 2 tapers inside the
    // admitted dark range so crossing the gate cannot add a pedestal seam.
    const float untouched_max =
        m00.z * (1.0 - f.x) * (1.0 - f.y) + m10.z * f.x * (1.0 - f.y)
        + m01.z * (1.0 - f.x) * f.y + m11.z * f.x * f.y;

    const float weight = BlackRestoreWeight(untouched_max, dark_gate, DarkGateMode == 2u);
    pedestal = clamp(final_mean - untouched_mean, 0.0, pedestal_cap) * weight;
  }
  if (pedestal <= 0.0) return;
  const float4 value = Output.Load((int2)pixel);
  if (OutputEncoding == 2u) {
    const float3 current = PQToLinear(value.rgb);
    float3 correction = pedestal;
    if (protect_edge) {
      // Keep an interpolated dark block from editing the bright side of an edge.
      const float3 original = PQToLinear(Original.Load(int3(pixel, 0)).rgb);
      const float original_luma = dot(original, kPqLuma);
      const float local_weight = BlackRestoreWeight(original_luma, dark_gate, true);
      const float lift = max(dot(current, kPqLuma) - original_luma, 0.0);
      const float local_pedestal = min(pedestal, lift) * local_weight;
      if (local_pedestal <= 0.0) return;
      correction = min(local_pedestal, max(current - original, 0.0));
    }
    Output[pixel] = float4(LinearToPQ(max(current - correction, 0.0)), value.a);
  } else {
    Output[pixel] = float4(max(value.rgb - pedestal, 0.0), value.a);
  }
}
)";

struct BlackRestorePipeline {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> reduce, apply;
    ComPtr<ID3D12Resource> blockMean;
    DXGI_FORMAT checkedFormat = DXGI_FORMAT_UNKNOWN;
    bool supported = false;
    unsigned loggedModes = 0;
};
struct BlackRestoreEncoding {
    UINT sourceMode, outputMode;
    float sourceFactor = 1.0f, linearUnit = 1.0f;
    bool protectPqEdges = false;
};
static void RecordBlackRestore(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                               BlackRestorePipeline& pipe, BlackRestoreBindings& bindings,
                               ID3D12Resource* original, DXGI_FORMAT originalFormat,
                               ID3D12Resource* output, ID3D12Resource* scale, BlackRestoreEncoding encoding) {
    const int mode = (encoding.outputMode ? g_hdrBlackRestore : g_sdrBlackRestore).load(std::memory_order_relaxed);
    if (!mode) return;
    const auto shape = output->GetDesc();
    if (pipe.checkedFormat != shape.Format) {
        pipe.checkedFormat = shape.Format;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{shape.Format};
        constexpr UINT required = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
        pipe.supported = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
                      && (support.Support2 & required) == required;
        if (!pipe.supported) Log("Black restore: typed UAV access unsupported for format %d", int(shape.Format));
    }
    if (!pipe.supported) return;
    if (!pipe.root) pipe.root = MakePostRoot(dev, 4, 2, 8);
    if (!pipe.root) return;
    if (!pipe.reduce) pipe.reduce = MakePostPso(dev, pipe.root.Get(), kBlackRestoreHlsl, "BlackRestoreReduceCS");
    if (!pipe.apply) pipe.apply = MakePostPso(dev, pipe.root.Get(), kBlackRestoreHlsl, "BlackRestoreApplyCS");
    if (!pipe.reduce || !pipe.apply) return;

    const UINT bw = (UINT(shape.Width) + 31) / 32, bh = (shape.Height + 31) / 32;
    if (!pipe.blockMean || pipe.blockMean->GetDesc().Width != bw || pipe.blockMean->GetDesc().Height != bh) {
        pipe.blockMean = MakeTex(dev, bw, bh, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                 D3D12_RESOURCE_STATE_COMMON, true);
    }
    if (!pipe.blockMean) return;
    if (!bindings.heap) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&bindings.heap)))) return;
    }
    // Keep the exact statistics texture alive for the owning command-list slot.
    bindings.blockMean = pipe.blockMean;
    auto* blocks = bindings.blockMean.Get();
    auto* heap = bindings.heap.Get();
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto srv = [&](ID3D12Resource* r, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = fmt;
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(r, &desc, cpu);
        cpu.ptr += inc;
    };
    srv(original, originalFormat);
    srv(output, shape.Format);
    srv(scale, DXGI_FORMAT_R32G32B32A32_FLOAT);
    srv(blocks, DXGI_FORMAT_R16G16B16A16_FLOAT);
    for (auto* r : {blocks, output}) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
        desc.Format = r->GetDesc().Format;
        desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(r, nullptr, &desc, cpu);
        cpu.ptr += inc;
    }

    cl->SetDescriptorHeaps(1, &heap);
    cl->SetComputeRootSignature(pipe.root.Get());
    const auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
    cl->SetComputeRootDescriptorTable(0, gpu);
    cl->SetComputeRootDescriptorTable(1, {gpu.ptr + UINT64(inc) * 4u});
    const bool protectPqEdges = encoding.protectPqEdges && encoding.sourceMode == 2 &&
                                encoding.outputMode == 2 && mode == 2;
    const UINT options = (scale ? 1u : 0u) | (protectPqEdges ? 2u : 0u);
    struct {
        UINT w, h, source, output, mode, options;
        float sourceFactor, linearUnit;
    } constants{UINT(shape.Width), shape.Height, encoding.sourceMode, encoding.outputMode, UINT(mode),
                options, encoding.sourceFactor, encoding.linearUnit};
    cl->SetComputeRoot32BitConstants(2, 8, &constants, 0);
    Barrier(cl, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, blocks, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetPipelineState(pipe.reduce.Get());
    cl->Dispatch(bw, bh, 1);
    Barrier(cl, output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(cl, blocks, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cl->SetPipelineState(pipe.apply.Get());
    cl->Dispatch((UINT(shape.Width) + 15) / 16, (shape.Height + 15) / 16, 1);
    const unsigned modeBit = 1u << (encoding.outputMode * 2 + UINT(mode - 1));
    if (!(pipe.loggedModes & modeBit)) {
        pipe.loggedModes |= modeBit;
        Log("NR-BLACK: BlackRestoreReduceCS/ApplyCS recorded device=%s hdr=%u mode=%d blocks=%ux%u edge_guard=%d",
            dev == g_worker.dev.Get() ? "worker" : "game", encoding.outputMode, mode, bw, bh, int(protectPqEdges));
        if (protectPqEdges) {
            const float pqWhiteNits = encoding.linearUnit * 80.0f;
            Log("NR-BLACK: B PQ test white_nits=%.3f dark_gate_nits=%.3f pedestal_cap_nits=%.3f",
                pqWhiteNits, 0.008f * pqWhiteNits, 0.004f * pqWhiteNits);
        }
    }
    Barrier(cl, blocks, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
}

static void SetPass(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso,
                    UINT srv0, UINT srv1, UINT srv2, UINT srv3, UINT srv4,
                    UINT uav, UINT uav1, UINT w, UINT h,
                    ID3D12DescriptorHeap* a3Heap = nullptr, ID3D12RootSignature* a3Rs = nullptr,
                    bool a3Bypass = false, UINT a3HdrMode = 0) {
    cl->SetPipelineState(pso);
    cl->SetComputeRootSignature(a3Rs ? a3Rs : g_rs.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE b = (a3Heap ? a3Heap : g_heap.Get())->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE a1 = b; a1.ptr += (SIZE_T)srv0 * g_inc;
    D3D12_GPU_DESCRIPTOR_HANDLE a2 = b; a2.ptr += (SIZE_T)srv1 * g_inc;
    D3D12_GPU_DESCRIPTOR_HANDLE a3 = b; a3.ptr += (SIZE_T)srv2 * g_inc;
    D3D12_GPU_DESCRIPTOR_HANDLE a4 = b; a4.ptr += (SIZE_T)srv3 * g_inc;
    D3D12_GPU_DESCRIPTOR_HANDLE a5 = b; a5.ptr += (SIZE_T)srv4 * g_inc;
    D3D12_GPU_DESCRIPTOR_HANDLE u  = b; u.ptr  += (SIZE_T)uav  * g_inc;
    D3D12_GPU_DESCRIPTOR_HANDLE u2 = b; u2.ptr += (SIZE_T)uav1 * g_inc;
    cl->SetComputeRootDescriptorTable(0, a1);
    cl->SetComputeRootDescriptorTable(1, a2);
    cl->SetComputeRootDescriptorTable(2, a3);
    cl->SetComputeRootDescriptorTable(3, a4);
    cl->SetComputeRootDescriptorTable(4, a5);
    cl->SetComputeRootDescriptorTable(5, u);
    cl->SetComputeRootDescriptorTable(6, u2);
    EnsurePreprocessLoadedFromIni();
    const bool ppMod = PpWillModify();
    float dj = g_dejitter ? (float)g_dejitterSign : 0.0f;
    float ppGain = (g_ppExpMode == 0) ? 1.0f : exp2f((float)g_ppBias);
    float c[20] = { 1.0f, ppMod ? 1.0f : 0.0f, 0.0f,
                    a3Heap ? (float)a3HdrMode : (float)g_bHdrMode,
                    a3Heap ? (float)g_hdrCurve : 1.0f,
                    a3Heap ? g_hdrChromaClamp : 1.0f,
                    ppGain,
                    a3Heap ? g_hdrPqWhiteNits : 1.0f,
                    MvScaleUv(), (float)g_ppCurve, (float)g_ppContrast,
                    g_ppInverse ? 1.0f : 0.0f,
                    (float)g_ppSat, (float)g_gateIdx, (a3Heap ? a3Bypass : g_bypass) ? 1.0f : 0.0f,
                    (a3Heap || g_useGpuResid) ? 1.0f : 0.0f, g_curJitX, g_curJitY, dj, a3Heap ? 1.0f : 0.0f };
    cl->SetComputeRoot32BitConstants(7, 20, c, 0);
    cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
}

struct GuideRect {
    UINT x = 0, y = 0, width = 0, height = 0;
};
static GuideRect MvGuideRect(const AdapterFrameDesc* d) {
    return d ? GuideRect{d->mvSubrectX, d->mvSubrectY, d->mvSubrectW, d->mvSubrectH} : GuideRect{};
}
static GuideRect DepthGuideRect(const AdapterFrameDesc* d) {
    return d ? GuideRect{d->depthSubrectX, d->depthSubrectY, d->depthSubrectW, d->depthSubrectH} : GuideRect{};
}
static void SetGuidePackPass(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso,
                             UINT src, UINT dst, GuideRect rect,
                             ID3D12DescriptorHeap* heap = nullptr, ID3D12RootSignature* rs = nullptr) {
    cl->SetPipelineState(pso);
    cl->SetComputeRootSignature(rs ? rs : g_rs.Get());
    const auto base = (heap ? heap : g_heap.Get())->GetGPUDescriptorHandleForHeapStart();
    cl->SetComputeRootDescriptorTable(0, {base.ptr + SIZE_T(src) * g_inc});
    cl->SetComputeRootDescriptorTable(5, {base.ptr + SIZE_T(dst) * g_inc});
    const UINT constants[] = {rect.x, rect.y, rect.width, rect.height};
    cl->SetComputeRoot32BitConstants(7, 4, constants, 0);
    cl->Dispatch((kNetW + 7) / 8, (kNetH + 7) / 8, 1);
}

// =====================================================================================
// 带宽/拷贝引擎测试：每帧在【copy 队列】上搬 33MB（= 新形态要传的 4K RGBA8 原生色）
//   · 目的：验证"拷贝类工作能否被计算完全掩盖"（探针里 ALU ∥ 拷贝 = 0.88，这里用真负载）
//   · 开关：xess_proxy.bwtest.txt 写 1/0（每 300 帧读一次）
//   · 上一帧的拷贝还没完成就跳过本帧 —— 绝不阻塞
// =====================================================================================
static bool g_bwOn = false;
static ComPtr<ID3D12CommandQueue> g_bwQ;
static ComPtr<ID3D12CommandAllocator> g_bwAlloc;
static ComPtr<ID3D12GraphicsCommandList> g_bwList;
static ComPtr<ID3D12Fence> g_bwFence;
static UINT64 g_bwFv = 0;
static ComPtr<ID3D12Resource> g_bwA, g_bwB;
static std::string g_bwPath;

static void BwPollFile() {
    if (g_bwPath.empty()) g_bwPath = ModuleDir() + "xess_proxy.bwtest.txt";
    static int s_last = -1;
    FILE* f = nullptr;
    if (fopen_s(&f, g_bwPath.c_str(), "r") != 0 || !f) { return; }
    char b[8] = { 0 };
    size_t n = fread(b, 1, 7, f);
    fclose(f);
    if (!n) return;
    int v = (b[0] == '1') ? 1 : 0;
    if (v == s_last) return;
    s_last = v;
    g_bwOn = (v != 0);
    Log("带宽测试: %s（帧 %d）", g_bwOn ? "开（每帧 copy 队列搬 33MB）" : "关", g_frame);
}

static bool BwInit(ID3D12Device* dev) {
    g_bwPath = ModuleDir() + "xess_proxy.bwtest.txt";
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_bwQ)))) { Log("带宽测试: 建 copy 队列失败"); return false; }
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&g_bwAlloc)))) return false;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, g_bwAlloc.Get(), nullptr, IID_PPV_ARGS(&g_bwList)))) return false;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_bwFence)))) return false;
    g_bwList->Close();

    const UINT64 bytes = 3840ull * 2160ull * 4ull;   // 33.18 MB
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (int i = 0; i < 2; ++i) {
        ComPtr<ID3D12Resource>* t = i ? &g_bwB : &g_bwA;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                __uuidof(ID3D12Resource), (void**)t->GetAddressOf()))) {
            Log("带宽测试: 建 buffer 失败");
            return false;
        }
    }
    Log("带宽测试: 就绪（copy 队列 + 2×33.2MB）");
    return true;
}

static void BwTick() {
    if (!g_bwOn || !g_bwQ || !g_bwList || !g_bwFence) return;
    if (g_bwFence->GetCompletedValue() + 1 < g_bwFv) return;   // 上一帧还没搬完 → 本帧跳过
    if (FAILED(g_bwAlloc->Reset())) return;
    if (FAILED(g_bwList->Reset(g_bwAlloc.Get(), nullptr))) return;
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.pResource = g_bwA.Get();
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g_bwList->ResourceBarrier(1, &br);
    br.Transition.pResource = g_bwB.Get();
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g_bwList->ResourceBarrier(1, &br);
    g_bwList->CopyResource(g_bwB.Get(), g_bwA.Get());
    br.Transition.pResource = g_bwA.Get();
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    g_bwList->ResourceBarrier(1, &br);
    br.Transition.pResource = g_bwB.Get();
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    g_bwList->ResourceBarrier(1, &br);
    if (FAILED(g_bwList->Close())) return;
    ID3D12CommandList* ls[] = { g_bwList.Get() };
    g_bwQ->ExecuteCommandLists(1, ls);
    g_bwQ->Signal(g_bwFence.Get(), ++g_bwFv);
    static int cnt = 0;
    if ((cnt++ % 300) == 0) Log("带宽测试: 已提交 %d 次 33MB 拷贝（帧 %d）", cnt, g_frame);
}

// ---- MV 打包：1440p R16G16B16A16_SNORM(8B) → 1080p R16G16_FLOAT(4B) ----
// 传输量从 29.5MB 降到 8.3MB；只用 .rg，信息无损
static const char* kMvPackHLSL = R"(
cbuffer RectCB : register(b0) { uint4 gRect; };
Texture2D<float4>   gS : register(t0);
SamplerState        gM : register(s0);
RWTexture2D<float2> gD : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h; gD.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    // Motion vectors are per-pixel FACTS: point-sample them, never interpolate.
    // (Linear filtering averages vectors across motion edges -> smeared/under-estimated motion.)
    uint sw, sh; gS.GetDimensions(sw, sh);
    float2 uv = (float2(id.xy) + 0.5) / float2(w, h);
    uint bx = gRect.x, by = gRect.y;
    uint rw = (gRect.z > 0u) ? min(gRect.z, sw - min(bx, sw)) : sw;
    uint rh = (gRect.w > 0u) ? min(gRect.w, sh - min(by, sh)) : sh;
    int2 sp = int2(bx, by) + int2(min(uv * float2(rw, rh), float2(max(rw, 1u) - 1u, max(rh, 1u) - 1u)));
    gD[id.xy] = gS.Load(int3(sp, 0)).rg;
}
)";
static ComPtr<ID3D12Resource> g_mvPacked;
static DXGI_FORMAT UnwrapDepthSrvFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_UNORM;
    default: return fmt;
    }
}
static const char* kDepthPackHLSL = R"(
cbuffer RectCB : register(b0) { uint4 gRect; };
Texture2D<float4>  gS : register(t0);
SamplerState       gM : register(s0);
RWTexture2D<float> gD : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h; gD.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint sw, sh; gS.GetDimensions(sw, sh);
    float2 uv = (float2(id.xy) + 0.5) / float2(w, h);
    uint bx = gRect.x, by = gRect.y;
    uint rw = (gRect.z > 0u) ? min(gRect.z, sw - min(bx, sw)) : sw;
    uint rh = (gRect.w > 0u) ? min(gRect.w, sh - min(by, sh)) : sh;
    int2 sp = int2(bx, by) + int2(min(uv * float2(rw, rh), float2(max(rw, 1u) - 1u, max(rh, 1u) - 1u)));
    gD[id.xy] = gS.Load(int3(sp, 0)).r;
}
)";
static ComPtr<ID3D12Resource> g_depthPacked;
static ComPtr<ID3D12Resource> g_depthHist[8];
static bool g_depthPackReady = false;
// r28 块4：MV 本地暂存环（kNetW×kNetH RG16F DEFAULT，8 个环位，以 T%8 为下标）
static ComPtr<ID3D12Resource> g_mvHist[8];
static int    g_mvHistT[8] = {-1,-1,-1,-1,-1,-1,-1,-1};  // 各环位对应帧号，初始 -1
// -------------------------------------------------------------------------------------
// 2026-11-19 mvpair：MV 暂存入槽的"提交身份 + 帧号"配对（替换单格 g_mvPendingT 与只存围栏值的 g_fvMv[K]）
//   生产端 ProxyExecute：在游戏传入的 cl 上录完 MvPack + CopyResource(g_mvHist[T&7]) 后，
//     MvPairRegister(N, cl) 登记 {N, cl 原指针, cl 的 ReShade 解包指针}（每帧 1 次 QI，环 8 位按 N&7）。
//   HookECL 在原 ExecuteCommandLists 前按 lists[] 认领本次提交、之后才在命中队列打 MV 专用 Signal。
//   g_xqFe 是多队列共享的旧颜色记号，不能用作本帧 MV 的完成凭证。MV 每个历史环位一个 fence，
//   只有前一次 Signal 已完成才可复用；无新值能抢先越过未完成的旧值。
//   身份比对三层（前两层只是指针相等，零 QI）：
//     raw   ：lists[i] == cl 原指针（两边同层，常态：钩子收到的是游戏交给代理层的原数组）
//     canon ：lists[i] == cl 解包指针（lists 已是裸对象）
//     deep  ：Unwrap(lists[i]) == cl 解包指针（中间还有别的包装层），仅在有待配对记录、该登记没被前两层命中、
//             且 g_mvPairDeepMode != 1 时才做；浅命中后暂停（累计 8 次未命中淘汰即恢复），恢复后或观察到深命中则常开。
//   g_fvMv[K] = {frame, v}：C4 只认 frame 与本帧完全相等且 v != 0（MvFenceFor），frame-6 残留与跨帧错配都拒收。
//   登记和发布由 g_mvPairLock 保护；临界区内不调 COM、不打日志。
// -------------------------------------------------------------------------------------
struct MvFenceRec {
    LONG frame;
    UINT64 serial, v;
    ID3D12Fence* fence;
    AdapterFloat2 guideMvScale;
};  // v == 0 ⇒ 无效
static MvFenceRec g_fvMv[K] = {};
// Only the game allocator's Reset can retire an RR copy with no observed GPU fence.
struct RrCaptureRecord {
    MvFenceRec completion;
    ID3D12CommandAllocator* allocator = nullptr;  // owned by RrGuideFrame
    bool allocatorReset = false;
};
static constexpr LONG kRrGuideSlots = 8;
static RrCaptureRecord g_rrCaptures[kRrGuideSlots] = {};
struct MvPairPend { LONG frame; UINT64 serial; const void* raw; const void* canon; bool live; };
struct MvPairHit { LONG frame; UINT64 serial; int kind; };
static MvPairPend g_mvPairPend[8] = {};                   // 待提交记录（下标 = N&7，与 g_mvHist 同步）
static UINT64 g_mvPairSerial = 0;                        // 区分同帧重录时的迟到提交结果
static volatile LONG g_mvPairLive = 0;                    // live=0：消费端直接返回
static volatile LONG g_mvPairMissRun = 0;                 // 浅比对暂停期间累计淘汰数
static SRWLOCK g_mvPairLock = SRWLOCK_INIT;
// 每个环位独占其 fence（进程期持有；不持有游戏队列引用）。busy 只保护 CPU 发信号，不等待抢占。
struct MvPairSignalSlot { ComPtr<ID3D12Fence> fence; UINT64 issued = 0; volatile LONG busy = 0; };
static MvPairSignalSlot g_mvPairSignals[8];
// ReShade 6.7+ IID_UnwrappedObject（与 C4 heap 解包的 kC4IidReShadeUnwrappedObject 同值；OptiScaler Util.cpp 同源）
static constexpr GUID kIidReShadeUnwrappedMv =
    { 0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 } };
static inline int MvPairIdx8(LONG t) { return (int)(((t % 8) + 8) % 8); }
static inline int MvPairIdxK(LONG t) { return (int)(((t % K) + K) % K); }

// 解包身份：ReShade 代理 → _orig 指针值；E_NOINTERFACE → 对象本身；其它失败 → nullptr（未知）。
// 只取指针值做比较，不持有引用（QI 得到的引用立即 Release；被包装对象由包装层持有，存活期覆盖本帧提交）。
static const void* MvPairCanon(IUnknown* obj) {
    if (!obj) return nullptr;
    void* p = nullptr;
    const HRESULT hr = obj->QueryInterface(kIidReShadeUnwrappedMv, &p);
    if (SUCCEEDED(hr) && p) { static_cast<IUnknown*>(p)->Release(); return p; }
    if (p) static_cast<IUnknown*>(p)->Release();   // 防御：失败却给了指针
    return (hr == E_NOINTERFACE) ? (const void*)obj : nullptr;
}

static LONG MvPairRecountLocked() {
    LONG live = 0;
    for (int i = 0; i < 8; ++i) live += g_mvPairPend[i].live ? 1 : 0;
    InterlockedExchange(&g_mvPairLive, live);
    return live;
}

// 淘汰计数 + 浅比对模式下的失配回退（锁外调用）
static void MvPairNoteEvict(LONG evicted) {
    if (evicted <= 0) return;
    InterlockedExchangeAdd(&g_mvPairCntEvict, evicted);
    if (InterlockedCompareExchange(&g_mvPairDeepMode, 0, 0) == 1 &&
        InterlockedExchangeAdd(&g_mvPairMissRun, evicted) + evicted >= 8) {
        InterlockedExchange(&g_mvPairMissRun, 0);
        if (InterlockedCompareExchange(&g_mvPairDeepMode, 3, 1) != 1) return;
        static volatile LONG rn = 0;
        const LONG r = InterlockedIncrement(&rn);
        if (r <= 5 || (r % 100) == 0)
            Log("MVPAIR: 浅比对期间累计 8 次未命中淘汰 → 重新打开深比对（第 %ld 次）", r);
    }
}

// 生产端：ProxyExecute 在 cl 上录完 MV 暂存拷贝后调用（游戏渲染线程，每帧 1 次）
static void MvPairRegister(LONG frame, ID3D12GraphicsCommandList* cl, AdapterFloat2 guideMvScale,
                           ID3D12CommandAllocator* rrAllocator = nullptr) {
    if (!cl) return;
    const void* canon = MvPairCanon(cl);                 // 锁外 QI
    LONG evicted = 0;
    AcquireSRWLockExclusive(&g_mvPairLock);
    for (int i = 0; i < 8; ++i) {
        MvPairPend& e = g_mvPairPend[i];
        if (!e.live) continue;
        // 同环位（g_mvHist 已被本帧覆盖）/ 同一条 list 被重录（旧录制已提交却没被看见，或已丢弃）/
        // 帧号倒退或超出 K（其 g_fvMv 位已被新帧占用，即使再命中也交付不到 C4）⇒ 旧记录作废，
        // 绝不让它之后被别的提交"顺带"认领
        const bool sameSlot = MvPairIdx8(e.frame) == MvPairIdx8(frame);
        const bool sameList = (e.raw == (const void*)cl) || (canon && e.canon == canon);
        const bool stale    = (e.frame >= frame) || (frame - e.frame) >= K;
        if (sameSlot || sameList || stale) { e.live = false; ++evicted; }
    }
    const int idx = MvPairIdx8(frame);
    const UINT64 serial = ++g_mvPairSerial;
    g_mvPairPend[idx] = {frame, serial, cl, canon, true};
    g_mvHistT[idx] = frame;
    g_fvMv[MvPairIdxK(frame)] = {frame, serial, 0, nullptr, guideMvScale};   // 只有本次登记的真实命中才能发布完成凭证
    if (rrAllocator) g_rrCaptures[idx % kRrGuideSlots] = {g_fvMv[MvPairIdxK(frame)], rrAllocator, false};
    MvPairRecountLocked();
    ReleaseSRWLockExclusive(&g_mvPairLock);
    MvPairNoteEvict(evicted);
    const LONG n = InterlockedIncrement(&g_mvPairCntReg);
    if (n == 1)
        Log("MVPAIR: 首次登记 frame=%ld cl=%p canon=%p 解包路径=%s",
            (long)frame, (void*)cl, canon,
            !canon ? "未知(QI失败，仅原指针比对)" : (canon == (const void*)cl ? "原生(E_NOINTERFACE)" : "ReShade代理→_orig"));
}

// 只消费匹配本次列表的登记，不碰其它列表的票；每条登记至多认领一次。
static void MvPairClaimLocked(UINT n, ID3D12CommandList* const* lists, const void* const* canonL,
                              UINT64 before, MvPairHit* hits, int& nhit) {
    const int prev = nhit;
    for (MvPairPend& e : g_mvPairPend) {
        if (!e.live || e.serial > before) continue;
        int how = 0;
        for (UINT i = 0; i < n && !how; ++i) {
            const void* li = lists[i];
            if (canonL) { if (e.canon && canonL[i] == e.canon) how = 3; }
            else if (li == e.raw)              how = 1;
            else if (e.canon && li == e.canon) how = 2;
        }
        if (!how) continue;
        e.live = false;
        hits[nhit++] = {e.frame, e.serial, how};
    }
    if (prev != nhit) MvPairRecountLocked();
}

// 提交之前固定本批登记代次；不在原 ECL 执行期间持锁，也不让之后才登记的记录搭这次 Signal。
static int MvPairConsume(UINT n, ID3D12CommandList* const* lists, MvPairHit (&hits)[8]) {
    if (!lists || n == 0 || !InterlockedCompareExchange(&g_mvPairLive, 0, 0)) return 0;
    int nhit = 0;
    UINT64 before = 0;
    AcquireSRWLockExclusive(&g_mvPairLock);
    before = g_mvPairSerial;
    MvPairClaimLocked(n, lists, nullptr, before, hits, nhit);
    ReleaseSRWLockExclusive(&g_mvPairLock);
    if (InterlockedCompareExchange(&g_mvPairDeepMode, 0, 0) == 1) return nhit;
    const void* canonL[32];
    for (UINT base = 0; base < n && nhit < 8 && InterlockedCompareExchange(&g_mvPairLive, 0, 0);) {
        const UINT m = (n - base < 32u) ? (n - base) : 32u;
        for (UINT i = 0; i < m; ++i) canonL[i] = MvPairCanon(lists[base + i]);  // 锁外 QI
        AcquireSRWLockExclusive(&g_mvPairLock);
        // 排除锁外解包期间新增的登记，只认领本批开始时已有的代次。
        MvPairClaimLocked(m, lists + base, canonL, before, hits, nhit);
        ReleaseSRWLockExclusive(&g_mvPairLock);
        base += m;
    }
    return nhit;
}

// 原 ECL 成功返回之后才在同一队列入 Signal。上一值已经到达才可复用（不等 GPU，忙则零 MV）。
static void MvPairSignal(ID3D12CommandQueue* q, const MvPairHit& hit) {
    MvPairSignalSlot& s = g_mvPairSignals[MvPairIdx8(hit.frame)];
    const char* stage = "signal_busy";
    HRESULT hr = E_PENDING;
    ID3D12Fence* f = nullptr;
    UINT64 v = 0;
    if (InterlockedCompareExchange(&s.busy, 1, 0) == 0) {
        if (!s.fence) {
            stage = "get_device";
            ComPtr<ID3D12Device> dev;
            hr = q->GetDevice(IID_PPV_ARGS(&dev));
            if (SUCCEEDED(hr)) {
                stage = "create_fence";
                hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence));
            }
        }
        if (s.fence) {
            const UINT64 done = s.fence->GetCompletedValue();
            if (done != UINT64_MAX && done >= s.issued) {
                stage = "queue_signal";
                hr = q->Signal(s.fence.Get(), s.issued + 1);
                if (SUCCEEDED(hr)) { v = ++s.issued; f = s.fence.Get(); }
            } else {
                stage = "signal_pending";
                hr = (done == UINT64_MAX) ? DXGI_ERROR_DEVICE_REMOVED : E_PENDING;
            }
        }
        InterlockedExchange(&s.busy, 0);
    }
    if (v) {
        AcquireSRWLockExclusive(&g_mvPairLock);
        MvFenceRec& r = g_fvMv[MvPairIdxK(hit.frame)];
        if (r.frame == hit.frame && r.serial == hit.serial && g_mvHistT[MvPairIdx8(hit.frame)] == hit.frame) {
            r.v = v; r.fence = f;
        }
        auto& rr = g_rrCaptures[MvPairIdx8(hit.frame) % kRrGuideSlots].completion;
        if (rr.serial == hit.serial) {
            rr.v = v;
            rr.fence = f;
        }
        ReleaseSRWLockExclusive(&g_mvPairLock);
    } else {
        const LONG fails = InterlockedIncrement(&g_mvPairCntSigFail);
        if (fails <= 5 || fails % 300 == 0)
            Log("MVPAIR: 完成凭证失败 frame=%ld stage=%s hr=0x%08X queue=%p", hit.frame, stage, (unsigned)hr, (void*)q);
    }
    volatile LONG* cnt = (hit.kind == 1) ? &g_mvPairCntRaw : (hit.kind == 2) ? &g_mvPairCntCanon : &g_mvPairCntDeep;
    const LONG c = InterlockedIncrement(cnt);
    const LONG prev = (hit.kind == 3) ? InterlockedExchange(&g_mvPairDeepMode, 2)
                                    : InterlockedCompareExchange(&g_mvPairDeepMode, 1, 0);
    if (c == 1 || (hit.kind == 3 && prev != 2) || prev == 0)
        Log("MVPAIR: 命中路径=%s frame=%ld queue=%p fence=%p v=%llu sigOk=%d", hit.kind == 1 ? "raw" : hit.kind == 2 ? "canon" : "deep",
            hit.frame, (void*)q, (void*)f, (unsigned long long)v, v ? 1 : 0);
}

// 只认同一帧、同一历史环槽且 Signal 已成功排队的 {fence,v} 快照。
static MvFenceRec MvFenceFor(LONG frame) {
    MvFenceRec snap{};
    AcquireSRWLockShared(&g_mvPairLock);
    const MvFenceRec& r = g_fvMv[MvPairIdxK(frame)];
    if (r.frame == frame && r.v && g_mvHistT[MvPairIdx8(frame)] == frame) snap = r;
    ReleaseSRWLockShared(&g_mvPairLock);
    return snap;
}
static bool g_mvPackReady = false;

struct RrGuideFrame {
    ComPtr<ID3D12Resource> motion, depth;
    ComPtr<ID3D12Resource> sourceMotion, sourceDepth;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Fence> presentFence;
    UINT64 presentValue = 0;
    LONG frame = -1;
    GuideRect motionRect, depthRect;
};
static RrGuideFrame g_rrGuides[kRrGuideSlots];
static std::mutex g_rrGuideMutex;

static RrCaptureRecord RrCaptureFor(LONG frame) {
    AcquireSRWLockShared(&g_mvPairLock);
    const auto rec = g_rrCaptures[frame % kRrGuideSlots];
    ReleaseSRWLockShared(&g_mvPairLock);
    return rec.completion.frame == frame ? rec : RrCaptureRecord{};
}

// A list can be reset with another allocator while its previous recording still runs.
// Observe the actual recording allocator and wait for its successful Reset instead.
static constexpr GUID kRrAllocatorKey =
    {0xa96542ea, 0xd361, 0x447e, {0x80, 0x21, 0xd7, 0x48, 0x65, 0xf8, 0x03, 0x9c}};
static constexpr UINT kRrListResetSlot = 10;       // ID3D12CommandList::GetType, then Close and Reset
static constexpr UINT kRrAllocatorResetSlot = 8;  // first method after ID3D12DeviceChild
struct RrResetHook { void** slot = nullptr; void* original = nullptr; };
static RrResetHook g_rrResetHooks[8];
static SRWLOCK g_rrResetLock = SRWLOCK_INIT;

static void* RrOriginalReset(void* object, UINT index) {
    auto** slot = *static_cast<void***>(object) + index;
    AcquireSRWLockShared(&g_rrResetLock);
    void* original = nullptr;
    for (const auto& hook : g_rrResetHooks) if (hook.slot == slot) { original = hook.original; break; }
    ReleaseSRWLockShared(&g_rrResetLock);
    return original;
}

static bool RrInstallReset(void* object, UINT index, void* detour) {
    auto** slot = *static_cast<void***>(object) + index;
    AcquireSRWLockExclusive(&g_rrResetLock);
    bool installed = (*slot == detour);
    if (!installed) {
        for (auto& hook : g_rrResetHooks) {
            if (hook.slot == slot) {
                // A later hook may still call ours. Chaining it again could create a cycle.
                installed = true;
                break;
            }
            if (hook.slot) continue;
            DWORD old = 0;
            if (VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) {
                hook = {slot, *slot};
                InterlockedExchangePointer(slot, detour);
                VirtualProtect(slot, sizeof(*slot), old, &old);
                installed = true;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_rrResetLock);
    return installed;
}

static HRESULT STDMETHODCALLTYPE RrAllocatorReset(ID3D12CommandAllocator* allocator) {
    using Reset = HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandAllocator*);
    const auto original = reinterpret_cast<Reset>(RrOriginalReset(allocator, kRrAllocatorResetSlot));
    const HRESULT result = original(allocator);
    if (FAILED(result)) return result;
    AcquireSRWLockExclusive(&g_mvPairLock);
    bool pendingChanged = false;
    for (auto& capture : g_rrCaptures) {
        if (capture.allocator != allocator) continue;
        capture.allocator = nullptr;
        capture.allocatorReset = true;
        auto& pending = g_mvPairPend[MvPairIdx8(capture.completion.frame)];
        if (pending.live && pending.serial == capture.completion.serial) {
            pending.live = false;
            pendingChanged = true;
        }
    }
    if (pendingChanged) MvPairRecountLocked();
    ReleaseSRWLockExclusive(&g_mvPairLock);
    return result;
}

static HRESULT STDMETHODCALLTYPE RrListReset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
                                              ID3D12PipelineState* pipeline) {
    using Reset = HRESULT (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
    const auto original = reinterpret_cast<Reset>(RrOriginalReset(list, kRrListResetSlot));
    const HRESULT result = original(list, allocator, pipeline);
    if (FAILED(result)) return result;
    ComPtr<ID3D12CommandAllocator> previous;
    UINT size = sizeof(ID3D12CommandAllocator*);
    if (SUCCEEDED(list->GetPrivateData(kRrAllocatorKey, &size, previous.GetAddressOf()))) {
        // A new recording must not claim the old copy's completion. Its allocator still owns that copy.
        AcquireSRWLockExclusive(&g_mvPairLock);
        bool pendingChanged = false;
        for (auto& pending : g_mvPairPend) {
            if (!pending.live || (pending.raw != list && pending.canon != list)) continue;
            const auto& capture = g_rrCaptures[MvPairIdx8(pending.frame) % kRrGuideSlots];
            if (capture.completion.serial != pending.serial) continue;
            pending.live = false;
            pendingChanged = true;
        }
        if (pendingChanged) MvPairRecountLocked();
        ReleaseSRWLockExclusive(&g_mvPairLock);

        auto* native = static_cast<ID3D12CommandAllocator*>(const_cast<void*>(MvPairCanon(allocator)));
        if (!native || !RrInstallReset(native, kRrAllocatorResetSlot, reinterpret_cast<void*>(&RrAllocatorReset)) ||
            FAILED(list->SetPrivateDataInterface(kRrAllocatorKey, native))) {
            ID3D12CommandAllocator* unknown = nullptr;
            list->SetPrivateData(kRrAllocatorKey, sizeof(unknown), &unknown);
        }
    }
    return result;
}

// The 0.1.1 direct backend asks the owner of a wrapped list method for
// its predecessor. Never claim another slot, class, or wrapping layer.
// Returning an address does not install a hook or change Reset dispatch.
// The core still validates both Close and the returned method's module.
#if defined(TWO_RADEON_NR_ASI_BUILD) && !defined(TWO_RADEON_NR_VULKAN_WORKER)
extern "C" __declspec(dllexport) void* CUX_OrigD3D12ListMethod(void** vt, unsigned index) {
    if (!vt || index != kRrListResetSlot) return nullptr;
    auto** slot = vt + index;
    void* const ours = reinterpret_cast<void*>(&RrListReset);
    void* original = nullptr;
    void* current = nullptr;
    AcquireSRWLockShared(&g_rrResetLock);
    for (const auto& hook : g_rrResetHooks) {
        if (hook.slot != slot) continue;
        original = hook.original;
        current = *slot;
        break;
    }
    ReleaseSRWLockShared(&g_rrResetLock);
    if (!original || original == ours || !current) return nullptr;

    // After a bridge cut the core may own the outer Reset. Verify the
    // underlying method using its split-table query, never a peer recursion.
    if (current != ours) {
        HMODULE owner = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(current), &owner) ||
            owner != GetModuleHandleW(L"dlssnr_core.dll")) return nullptr;
        using Query = void* (*)(void**, unsigned);
        const auto underlying = reinterpret_cast<Query>(GetProcAddress(owner, "NR_OrigD3D12ListMethod"));
        if (!underlying || underlying(vt, index) != ours || *slot != current) return nullptr;
    }
    if (NrR3::enabled()) {
        NrR3::log("reset.peer vt=%p split=%d hook=%p original=%p", vt, int(current != ours), ours, original);
        NrR3::owner("reset.peer", "Reset", original);
    }
    return original;
}
#endif

static ComPtr<ID3D12CommandAllocator> RrRecordingAllocator(ID3D12GraphicsCommandList* list) {
    auto* native = static_cast<ID3D12GraphicsCommandList*>(const_cast<void*>(MvPairCanon(list)));
    if (!native || !RrInstallReset(native, kRrListResetSlot, reinterpret_cast<void*>(&RrListReset))) return {};
    ComPtr<ID3D12CommandAllocator> allocator;
    UINT size = sizeof(ID3D12CommandAllocator*);
    native->GetPrivateData(kRrAllocatorKey, &size, allocator.GetAddressOf());
    // Require a fresh Reset before the next capture, even if another layer replaced the hook.
    ID3D12CommandAllocator* unknown = nullptr;
    if (FAILED(native->SetPrivateData(kRrAllocatorKey, sizeof(unknown), &unknown))) return {};
    return allocator;
}

static bool RrFenceDone(ID3D12Fence* fence, UINT64 value) {
    if (!fence || !value) return false;
    const UINT64 done = fence->GetCompletedValue();
    return done != UINT64_MAX && done >= value;
}

static bool RrPrepareGuide(ID3D12Resource* input, bool depth, ComPtr<ID3D12Resource>& copy) {
    const auto d = input->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
        d.SampleDesc.Count != 1 || !d.Width || !d.Height) return false;
    DXGI_FORMAT format = d.Format;
    if (depth) {
        switch (format) {
        case DXGI_FORMAT_D32_FLOAT: format = DXGI_FORMAT_R32_TYPELESS; break;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: format = DXGI_FORMAT_R32G8X24_TYPELESS; break;
        case DXGI_FORMAT_D24_UNORM_S8_UINT: format = DXGI_FORMAT_R24G8_TYPELESS; break;
        case DXGI_FORMAT_D16_UNORM: format = DXGI_FORMAT_R16_TYPELESS; break;
        default: break;
        }
    }
    if (copy) {
        const auto old = copy->GetDesc();
        if (old.Width == d.Width && old.Height == d.Height && old.Format == format) return true;
    }
    copy = MakeTex(g_dev.Get(), UINT(d.Width), d.Height, format, D3D12_RESOURCE_STATE_COMMON, false);
    return copy != nullptr;
}

static void RrGuideBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* texture,
                           D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {texture, 0, before, after};
    list->ResourceBarrier(1, &barrier);
}

static void RrCopyGuide(ID3D12GraphicsCommandList* list, ID3D12Resource* input, ID3D12Resource* copy,
                        D3D12_RESOURCE_STATES state) {
    // The RR command list only receives copies and balanced transitions of plane zero.
    RrGuideBarrier(list, input, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    RrGuideBarrier(list, copy, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION src{input, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst{copy, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    RrGuideBarrier(list, copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    RrGuideBarrier(list, input, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
}

static bool RrCaptureGuides(LONG frame, ID3D12GraphicsCommandList* list, const AdapterFrameDesc& desc) {
    auto* motion = static_cast<ID3D12Resource*>(desc.motionVectors.resource);
    auto* depth = static_cast<ID3D12Resource*>(desc.depth.resource);
    if (!motion || !depth || motion == depth) return false;
    auto allocator = RrRecordingAllocator(list);
    if (!allocator) return false;
    std::lock_guard lock(g_rrGuideMutex);
    auto& copy = g_rrGuides[frame % kRrGuideSlots];
    if (copy.frame >= 0) {
        const auto recorded = RrCaptureFor(copy.frame);
        if ((!recorded.allocatorReset && !RrFenceDone(recorded.completion.fence, recorded.completion.v)) ||
            (copy.presentValue && !RrFenceDone(copy.presentFence.Get(), copy.presentValue))) return false;
        if (!recorded.completion.v) {
            static unsigned recovered = 0;
            if (++recovered <= 12 || recovered % 300 == 0)
                Log("OpenRR: reclaimed frame=%ld after allocator reset", copy.frame);
        }
    }
    if (!RrPrepareGuide(motion, false, copy.motion) || !RrPrepareGuide(depth, true, copy.depth)) return false;
    RrCopyGuide(list, motion, copy.motion.Get(), desc.motionVectors.state);
    RrCopyGuide(list, depth, copy.depth.Get(), desc.depth.state);
    copy.sourceMotion = motion;
    copy.sourceDepth = depth;
    copy.presentFence.Reset();
    copy.presentValue = 0;
    copy.frame = frame;
    copy.motionRect = MvGuideRect(&desc);
    copy.depthRect = DepthGuideRect(&desc);
    MvPairRegister(frame, list, {desc.mvScaleX, desc.mvScaleY}, allocator.Get());
    copy.allocator = std::move(allocator);
    return true;
}


// =====================================================================================
// B 形态：跨卡搬运资源与通道定义
// -------------------------------------------------------------------------------------
// 传什么：本帧低分辨率颜色 + MV + 深度 + 4K 底图
// 放哪：跨适配器共享资源与 K 槽环形池（固定纯 B 形态，已移除旧版 A 形态及 xess_proxy.bform.txt 回退）
// 注意：RowPitch 必须 256 对齐（D3D12_TEXTURE_DATA_PITCH_ALIGNMENT）
// =====================================================================================
// 前置声明（MakeXBuf 定义在后面）
static bool MakeXBuf(UINT64 bytes, const char* tag,
                     ComPtr<ID3D12Heap>& hA, ComPtr<ID3D12Resource>& bA,
                     ComPtr<ID3D12Heap>& hB, ComPtr<ID3D12Resource>& bB);
static ComPtr<ID3D12Heap>     g_upHeap, g_upHeapW;
static ComPtr<ID3D12Resource> g_upBuf;
static UINT64 g_upSlotBytes = 0;      // 单槽字节数
static UINT64 g_upOffC = 0, g_upOffM = 0, g_upOffD = 0;   // 槽内三段偏移
static UINT   g_upPitchC = 0, g_upPitchM = 0, g_upPitchD = 0;
static UINT   g_upW = 0, g_upH = 0;
static UINT   g_upMw = 0, g_upMh = 0;
static UINT   g_upDw = 0, g_upDh = 0;
static DXGI_FORMAT g_upFmtC = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT g_upFmtM = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT g_upFmtD = DXGI_FORMAT_UNKNOWN;
static UINT   g_upFrameCnt = 0;
static std::string g_bformPath;

static UINT UpPitch(UINT w, UINT bpp) {
    UINT p = w * bpp;
    return (p + 255u) & ~255u;
}
// 返回每像素字节数；返回 0 表示【该格式不能用 PlacedFootprint 拷进 buffer】
//   典型不可拷：typeless（如 MV 的 R32G8X24_TYPELESS、深度的 typeless 变体）、
//               压缩格式、以及所有 depth/stencil。宁可跳过，也不要发非法调用（已因此崩过一次）。
static UINT FmtBytesCopyable(DXGI_FORMAT f) {
    switch (f) {
    // 4 字节
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:  case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        return 4;
    // 8 字节
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
        return 8;
    // 2 字节
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
        return 2;
    // 1 字节
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT:
        return 1;
    // 其余（含所有 typeless / depth / stencil / BC 压缩）→ 不可拷
    default:
        return 0;
    }
}
static bool BformCanHoldLinearHdr(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R11G11B10_FLOAT ||
           format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
}

static int BformResolveInputHdrMode() {
    if (g_hdrOverride == 1) return 0;
    if (g_hdrOverride == 2) return 1;
    if (g_hdrOverride == 3) return 2;
    const int cs = g_scColorSpace.load(std::memory_order_relaxed);
    const UINT fmt = g_scBbFmt.load(std::memory_order_relaxed);
    const bool outHdr = g_scOutputHdr.load(std::memory_order_relaxed) != 0;
    const bool apiHdr = g_bApiHdrFlag.load(std::memory_order_relaxed);
    if (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) return 2;
    if (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)   return 1;
    if (cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)   return 0;
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) return 1;
    if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) return outHdr ? 2 : 0;
    if (fmt != 0) return 0;
    if ((apiHdr || g_bApiAutoExpFlag.load(std::memory_order_relaxed)) && g_outpRes) {
        const DXGI_FORMAT of = g_outpRes->GetDesc().Format;
        if (BformCanHoldLinearHdr(of)) return 1;
        if (apiHdr && outHdr && of == DXGI_FORMAT_R10G10B10A2_UNORM) return 2;
    }
    return 0;
}

extern "C" bool AmdNrHudInputIsPq() {
    return BformResolveInputHdrMode()==2;
}

static bool BformInit(ID3D12Device* dev, ID3D12Resource* color, ID3D12Resource* mv, ID3D12Resource* dep) {
    if (mv && g_mvPackReady && g_mvPacked) mv = g_mvPacked.Get();       // 传的是打包后的 1080p MV
    if (dep && g_depthPackReady && g_depthPacked) dep = g_depthPacked.Get(); // 传的是打包后的 1080p R32F 深度
    if (!color) { Log("BFORM: 缺颜色纹理，跳过初始化"); return false; }
    D3D12_RESOURCE_DESC cd = color->GetDesc();

    g_bHdrMode = BformResolveInputHdrMode();
    g_upW = (UINT)cd.Width; g_upH = cd.Height; g_upFmtC = cd.Format;
    // 槽位与下游全部按输出纹理 pOutput 的尺寸/格式（B4K + C4 唯一路径）
    if (g_outpRes) {
        D3D12_RESOURCE_DESC od = g_outpRes->GetDesc();
        g_upW = (UINT)od.Width; g_upH = od.Height;
        g_upFmtC = (g_bHdrMode != 0) ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        Log("BFORM: B4K+C4 模式 → 底图 %ux%u（%s，hdrMode=%d%s）",
            g_upW, g_upH, (g_bHdrMode != 0) ? "HDR 10bit PQ" : "8bit", (int)g_bHdrMode,
            (!mv && !dep) ? "，无超分 Guide-less" : "");
    }
    if (mv) {
        D3D12_RESOURCE_DESC md = mv->GetDesc();
        g_upMw = (UINT)md.Width; g_upMh = md.Height; g_upFmtM = md.Format;
    } else {
        g_upMw = 0; g_upMh = 0; g_upFmtM = DXGI_FORMAT_UNKNOWN;
    }
    if (dep) {
        D3D12_RESOURCE_DESC dd = dep->GetDesc();
        g_upDw = (UINT)dd.Width; g_upDh = dd.Height; g_upFmtD = dd.Format;
    } else {
        g_upDw = 0; g_upDh = 0; g_upFmtD = DXGI_FORMAT_UNKNOWN;
    }

    // 逐路检查"能不能用 PlacedFootprint 拷进 buffer"；不能就整路跳过（不发非法调用）
    UINT bppC = FmtBytesCopyable(g_upFmtC);
    UINT bppM = g_upMw ? FmtBytesCopyable(g_upFmtM) : 0;
    UINT bppD = g_upDw ? FmtBytesCopyable(g_upFmtD) : 0;
    if (!bppC) { Log("BFORM: 颜色格式 %d 不可拷，B 形态不可用", (int)g_upFmtC); return false; }
    if (g_upMw && !bppM) { Log("BFORM: MV 格式 %d 不可拷 → 跳过 MV 这一路", (int)g_upFmtM); g_upMw = g_upMh = 0; }
    if (g_upDw && !bppD) { Log("BFORM: 深度格式 %d 不可拷（typeless/深度）→ 跳过深度这一路", (int)g_upFmtD); g_upDw = g_upDh = 0; }

    g_upPitchC = UpPitch(g_upW, bppC);
    g_upPitchM = g_upMw ? UpPitch(g_upMw, bppM) : 0;
    g_upPitchD = g_upDw ? UpPitch(g_upDw, bppD) : 0;

    const UINT64 HDR = 512;
    g_upOffC = HDR;
    g_upOffM = g_upOffC + (UINT64)g_upPitchC * g_upH;
    g_upOffD = g_upOffM + (UINT64)g_upPitchM * g_upMh;
    g_upSlotBytes = g_upOffD + (UINT64)g_upPitchD * g_upDh;
    // 每槽起点按 64K 对齐（共享堆/放置要求）
    g_upSlotBytes = (g_upSlotBytes + 65535ull) & ~65535ull;

    UINT64 total = g_upSlotBytes * (UINT64)K;
    if (!MakeXBuf(total, "B形态上采样输入(K槽)", g_upHeap, g_upBuf, g_upHeapW, g_upBufW)) {
        Log("BFORM: 建跨卡 buffer 失败");
        return false;
    }
    g_upSlot = 0;
    g_upFrameCnt = 0;
    g_bformReady = true;
    Log("BFORM: 就绪 | 色 %ux%u fmt=%d pitch=%u | MV %ux%u fmt=%d pitch=%u | 深度 %ux%u fmt=%d pitch=%u | 每槽 %.1f MB × %d",
        g_upW, g_upH, (int)g_upFmtC, g_upPitchC,
        g_upMw, g_upMh, (int)g_upFmtM, g_upPitchM,
        g_upDw, g_upDh, (int)g_upFmtD, g_upPitchD,
        (double)g_upSlotBytes / (1024.0 * 1024.0), (int)K);
    return true;
}

// =====================================================================================
// B 形态 步骤2：B 侧把共享 buffer 解成纹理（供之后的降采样 / NR / 上采样用）
//   全部懒创建 + 全在 bform 开关下；bform=0 时一行都不执行
// =====================================================================================
static bool g_bTexReady = false;
static UINT g_bDecCnt = 0;

static bool BformBEnsure(ID3D12Device* dev) {
    if (g_bTexReady) return true;
    if (!dev || !g_bformReady || !g_upW || !g_upH) return false;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto mk = [&](UINT w, UINT h, DXGI_FORMAT f, ComPtr<ID3D12Resource>& r, const char* nm,
                  D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE) -> bool {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h;
        td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = f; td.SampleDesc.Count = 1;
        td.Flags = fl;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
        if (FAILED(hr)) { Log("BFORM-B: 建 %s 纹理失败 0x%08X", nm, (unsigned)hr); return false; }
        return true;
    };
    if (!mk(g_upW, g_upH, g_upFmtC, g_bTexC, "色", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
    for (int i = 0; i < kBCompSlots; ++i) {
        if (g_upMw && g_upMh) {
            if (!mk(g_upMw, g_upMh, g_upFmtM, g_bTexM[i], "MV")) return false;
        }
        if (g_upDw && g_upDh) {
            if (!mk(g_upDw, g_upDh, g_upFmtD, g_bTexD[i], "深度")) return false;
        }
    }
    g_bTexReady = true;
    Log("BFORM-B: B 侧 3 槽纹理就绪 | 色 %ux%u fmt=%d | MV %ux%u fmt=%d | 深度 %ux%u fmt=%d",
        g_upW, g_upH, (int)g_upFmtC, g_upMw, g_upMh, (int)g_upFmtM, g_upDw, g_upDh, (int)g_upFmtD);
    return true;
}

// ★ v4fix2：把"这一轮解出的槽位身份"发布出去（只有令牌校验通过后才调用）。
//   为什么需要：出画闸门必须能回答"这次 Present 画的是不是【本代的新帧】"。
//   槽位令牌（epoch/attempt/frame）是 A 写 B 读的唯一身份来源；解码成功 = 该身份确实被消费了。
//   "同一个槽被连续读两轮"不算新帧（B 侧可能因为等待/防饿死门重读同一格），所以用
//   (frame, epoch) 去重后再推进 g_bDecSeq —— 预热计数按 g_bDecSeq 推进，天然每帧只算一次。
static void BformPublishDecodeIdentity(int slot) {
    const LONG ep = (LONG)(UINT)g_slotTag[slot].epoch;
    const LONG at = (LONG)(UINT)g_slotTag[slot].attempt;
    const LONG fr = (LONG)g_slotTag[slot].frame;
    const LONG prevFr = InterlockedCompareExchange(&g_bDecFrame, 0, 0);
    const LONG prevEp = InterlockedCompareExchange(&g_bDecEpoch, 0, 0);
    InterlockedExchange64(&g_bDecTick, (LONGLONG)GetTickCount64());
    if (fr == prevFr && ep == prevEp) return;          // 同一格重读：不是新帧
    InterlockedExchange(&g_bDecEpoch, ep);
    InterlockedExchange(&g_bDecAttempt, at);
    InterlockedExchange(&g_bDecFrame, fr);
    InterlockedIncrement(&g_bDecSeq);
}

static bool BformEnsureHudlessXfer() {
    if (g_upHudBuf && g_upHudBufW && g_upHudSlotBytes > 0) return true;
    if (!g_bformReady || !g_upW || !g_upH || !g_upPitchC) return false;
    UINT64 slotBytes = (UINT64)g_upPitchC * g_upH;
    slotBytes = (slotBytes + 65535ull) & ~65535ull;
    if(g_bHdrMode==2) Log("HUD-HDR10: allocate cross-adapter input pitch=%u slots=%d",g_upPitchC,K);
    if (!MakeXBuf(slotBytes * (UINT64)K, "B形态Hudless输入(K槽)", g_upHudHeap, g_upHudBuf, g_upHudHeapW, g_upHudBufW)) {
        Log("BFORM-HUD: 建跨卡 Hudless buffer 失败");
        return false;
    }
    g_upHudSlotBytes = slotBytes;
    Log("BFORM-HUD: 跨卡 Hudless 缓冲就绪 %ux%u fmt=%d pitch=%u (%.1f MB × %d)",
        g_upW, g_upH, (int)g_upFmtC, g_upPitchC, (double)slotBytes / (1024.0 * 1024.0), (int)K);
    return true;
}

static bool BformEnsureHudlessTex(ID3D12Device* dev) {
    if (g_bTexHudless) return true;
    if (!dev || !g_bformReady || !g_upW || !g_upH) return false;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = g_upW; td.Height = g_upH;
    td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = g_upFmtC; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_bTexHudless));
    if (FAILED(hr)) { Log("BFORM-HUD: 建 B 侧 Hudless 纹理失败 0x%08X", (unsigned)hr); return false; }
    return true;
}

static bool BformEnsureHudlessComp(ID3D12Device* dev, int slot) {
    if (slot < 0 || slot >= kBCompSlots || !dev || !g_upW || !g_upH) return false;
    const DXGI_FORMAT fmt = BformCompFormat();
    if (g_bCompWithHud[slot]) {
        const auto d = g_bCompWithHud[slot]->GetDesc();
        if (d.Width == g_upW && d.Height == g_upH && d.Format == fmt) return true;
        g_bCompWithHud[slot].Reset();
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = g_upW; td.Height = g_upH;
    td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_bCompWithHud[slot]));
    if (FAILED(hr)) { Log("BFORM-HUD: 建 B 侧 WithHud 输出纹理失败 0x%08X", (unsigned)hr); return false; }
    return true;
}

// 记在 B 的命令列表上：共享 buffer 当前槽 → 三张本地纹理（+ 可选 Hudless）
// ★ v4fix2：返回 bool（false = 本轮没有解出有效新帧：未开启 / 未就绪 / 令牌不匹配 / 资源失败）。
static bool BformBDecode(ID3D12GraphicsCommandList* cl, int slot, int bSlot, bool* outHudlessOk) {
    if (outHudlessOk) *outHudlessOk = false;
    if (!g_bformOn || !g_bformReady || !cl || !g_upBufW || bSlot < 0 || bSlot >= kBCompSlots) return false;
    // 消费端令牌三字段校验（epoch + attempt + frame 下限），不匹配则本槽不消费。
    if (!UiTokenValid(slot)) {
        static thread_local unsigned rejects=0;
        if(rejects++%60==0) NrR3::log("present.skip token slot=%d ready=%llu",slot,g_slotReadyFv[slot]);
        static int tv = 0;
        if ((tv++ % 60) == 0) LogWarn("TOKEN: 槽 %d 令牌不匹配（epoch/attempt/frame）→ 本轮跳过解码，累计 %d", slot, tv);
        return false;
    }
    if (!BformBEnsure(g_worker.dev.Get())) return false;
    // 身份走 tag->frame：valid 已是 1（UiTokenValid 刚通过），frame 在 valid 清 0 之前不会被改写。
    if (BtIsEnabled()) {
        UINT64 ready = g_slotReadyFv[slot];
        UINT64 comp = (g_xqFe2) ? g_xqFe2->GetCompletedValue() : 0;
        int fValid = (g_xqFe2 != nullptr) ? 1 : 0;
        BtTrace("DECODE_BEGIN", g_tlFrame, "decode",
                "iter=%ld slot=%d tag=%d ready=%llu producer_fence=0x%llx side=g completed=%llu f_valid=%d worker_queue=0x%llx wait_enqueued=%d",
                g_tlIter, slot, (int)g_slotTag[slot].frame, (unsigned long long)ready,
                BtPtr(g_xqFe2 ? g_xqFe2.Get() : nullptr), (unsigned long long)comp, fValid,
                BtPtr(g_worker.q ? g_worker.q.Get() : nullptr), g_tlDecodeWaitEnqueued);
    }
    const UINT64 base = (UINT64)slot * g_upSlotBytes;

    auto one = [&](ID3D12Resource* tex, DXGI_FORMAT fmt, UINT w, UINT h, UINT pitch, UINT64 off) {
        Barrier(cl, tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = tex;
        d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        d.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION s{};
        s.pResource = g_upBufW.Get();
        s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        s.PlacedFootprint.Offset = base + off;
        s.PlacedFootprint.Footprint.Format = fmt;
        s.PlacedFootprint.Footprint.Width = w;
        s.PlacedFootprint.Footprint.Height = h;
        s.PlacedFootprint.Footprint.Depth = 1;
        s.PlacedFootprint.Footprint.RowPitch = pitch;
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        Barrier(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    };
    // ★ B 侧读共享 buffer 前必须把它转成 COPY_SOURCE —— 跨适配器资源的"状态"是各设备各记一份的，
    //    A 那边转成 COMMON 不代表 B 这边也在 COMMON。少了这句会读到非法状态（表现是极慢/异常）。
    Barrier(cl, g_upBufW.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    one(g_bTexC.Get(), g_upFmtC, g_upW, g_upH, g_upPitchC, g_upOffC);
    if (g_upMw && g_upMh && g_bTexM[bSlot])
        one(g_bTexM[bSlot].Get(), g_upFmtM, g_upMw, g_upMh, g_upPitchM, g_upOffM);
    if (g_upDw && g_upDh && g_bTexD[bSlot])
        one(g_bTexD[bSlot].Get(), g_upFmtD, g_upDw, g_upDh, g_upPitchD, g_upOffD);
    Barrier(cl, g_upBufW.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

    if (outHudlessOk && g_hudProtectMode.load(std::memory_order_relaxed) != 0 &&
        slot >= 0 && slot < K && g_r28[slot].hudlessOk && g_upHudBufW && g_upHudSlotBytes > 0 &&
        BformEnsureHudlessTex(g_worker.dev.Get())) {
        const UINT64 hudBase = (UINT64)slot * g_upHudSlotBytes;
        Barrier(cl, g_upHudBufW.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(cl, g_bTexHudless.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = g_bTexHudless.Get();
        d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        d.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION s{};
        s.pResource = g_upHudBufW.Get();
        s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        s.PlacedFootprint.Offset = hudBase;
        s.PlacedFootprint.Footprint.Format = g_upFmtC;
        s.PlacedFootprint.Footprint.Width = g_upW;
        s.PlacedFootprint.Footprint.Height = g_upH;
        s.PlacedFootprint.Footprint.Depth = 1;
        s.PlacedFootprint.Footprint.RowPitch = g_upPitchC;
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        Barrier(cl, g_bTexHudless.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cl, g_upHudBufW.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        *outHudlessOk = true;
    }

    // ★ v4fix2：拷贝命令都排进 list 之后登记本轮身份 → 供出画闸门判定"这一次 Present 是不是新帧"
    BformPublishDecodeIdentity(slot);

    if ((g_bDecCnt++ % 300) == 0)
        Log("BFORM-B: 已解出第 %u 次（槽 %d，%ux%u，帧 %d，epoch %u）", g_bDecCnt, slot, g_upW, g_upH,
            (int)g_slotTag[slot].frame, (UINT)g_slotTag[slot].epoch);
    return true;
}

// ★ 2026-10-31 N2：槽位解出的 MV → 共享纹理 W.vel
//   为什么必须拷：W.vel 建的时候带 shared（核心要把它 import 到自己那条 Vulkan 设备上做原地采样），
//   而 g_bTexM 是普通 DEFAULT 纹理、不能被 import ⇒ 只能抄一份。
//   将 B 槽位解出的 MV（g_bTexM）拷贝到共享纹理 W.vel（普通 DEFAULT 纹理，不可跨卡共享）。
static bool BformSlotMvToShared(ID3D12GraphicsCommandList* cl, ID3D12Resource* velDst,
                                D3D12_RESOURCE_STATES curDst, int bSlot) {
    if (!cl || !velDst || bSlot < 0 || bSlot >= kBCompSlots || !g_bTexM[bSlot] || !g_upMw || !g_upMh) return false;
    if (g_upMw != kNetW || g_upMh != kNetH) return false;         // 形状不一致就不拷（避免非法拷贝）
    if (g_upFmtM != DXGI_FORMAT_R16G16_FLOAT) return false;       // W.vel 固定 RG16F
    Barrier(cl, g_bTexM[bSlot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(cl, velDst, curDst, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(velDst, g_bTexM[bSlot].Get());
    Barrier(cl, velDst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, g_bTexM[bSlot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    static int c = 0;
    if ((c++ % 300) == 0) Log("BFORM-B(NGX): 槽位MV已装进共享纹理 W.vel（第 %d 次）", c);
    return true;
}

static bool BformSlotDepthToShared(ID3D12GraphicsCommandList* cl, ID3D12Resource* depDst,
                                   D3D12_RESOURCE_STATES curDst, int bSlot) {
    if (!cl || !depDst || bSlot < 0 || bSlot >= kBCompSlots || !g_bTexD[bSlot] || !g_upDw || !g_upDh) return false;
    if (g_upDw != kNetW || g_upDh != kNetH) return false;
    if (g_upFmtD != DXGI_FORMAT_R32_FLOAT) return false;
    Barrier(cl, g_bTexD[bSlot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(cl, depDst, curDst, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(depDst, g_bTexD[bSlot].Get());
    Barrier(cl, depDst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, g_bTexD[bSlot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    static int cd = 0;
    if ((cd++ % 300) == 0) Log("BFORM-B(NGX): 槽位深度已装进共享纹理 W.depth（第 %d 次）", cd);
    return true;
}

// ---- B 形态 步骤3：B 侧自己把收到的 pColor 降采样到 1080p，直接喂给 NR ----
//   这样 A 就不用再传 1080p（省 8.3MB/帧 + 一条通道）
static const char* kBformDS = R"(
cbuffer PpB : register(b0) { float gPpOn; float gPpGain; float gPpCurve; float gPpContrast; float gPpSat; float gHdrMode; float gPqWhiteNits; float gHdrCurve; };
Texture2D<float4>   gS : register(t0);
SamplerState        gM : register(s0);
RWTexture2D<float4> gD : register(u0);

static const float kDsPqM1 = 2610.0 / 16384.0;
static const float kDsPqM2 = 2523.0 / 32.0;
static const float kDsPqC1 = 3424.0 / 4096.0;
static const float kDsPqC2 = 2413.0 / 128.0;
static const float kDsPqC3 = 2392.0 / 128.0;

float3 DsCleanRgb(float3 texel) {
    return ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
}
float3 DsPQToLinear(float3 pq) {
    float3 s = saturate(DsCleanRgb(pq));
    float3 p = pow(max(s, 1e-7), 1.0 / kDsPqM2);
    float3 num = max(p - kDsPqC1, 0.0);
    float3 den = max(kDsPqC2 - kDsPqC3 * p, 1e-6);
    float3 res = pow(max(num / den, 1e-7), 1.0 / kDsPqM1);
    return lerp(float3(0.0, 0.0, 0.0), res, step(1e-6, num) * step(1e-7, s));
}
float3 DsBt2020To709(float3 c) {
    return float3(
        dot(c, float3( 1.6604910, -0.5876411, -0.0728499)),
        dot(c, float3(-0.1245505,  1.1328999, -0.0083494)),
        dot(c, float3(-0.0181508, -0.1005789,  1.1187297))
    );
}
float3 DsHybridEnc(float3 v) {
    v = clamp(v, 0.0, 1000.0);
    float m = max(v.r, max(v.g, v.b));
    if (m <= 0.75) return v;
    float e = (m - 0.75) * 4.0;
    float h = 0.75 + 0.25 * (e * rsqrt(e * e + 1.0));
    return v * (h / max(m, 1e-6));
}
float3 DsNeutwoEnc(float3 v) {
    v = clamp(v, 0.0, 1000.0);
    float m = max(v.r, max(v.g, v.b));
    if (m <= 1e-6) return float3(0.0, 0.0, 0.0);
    float h = m * rsqrt(m * m + 1.0);
    return v * (h / m);
}
float3 DsSrgbEnc(float3 v) {
    v = saturate(v);
    float3 a = 12.92 * v;
    float3 b = 1.055 * pow(max(v, 1e-8), 1.0 / 2.4) - 0.055;
    return lerp(a, b, step(0.0031308, v));
}

[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h; gD.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(w, h);
    float2 t = float2(0.25 / float(w), 0.25 / float(h)) * 1.16;
    float4 c  = gS.SampleLevel(gM, uv + float2(-t.x, -t.y), 0);
    c += gS.SampleLevel(gM, uv + float2( t.x, -t.y), 0);
    c += gS.SampleLevel(gM, uv + float2(-t.x,  t.y), 0);
    c += gS.SampleLevel(gM, uv + float2( t.x,  t.y), 0);
    float3 avg = DsCleanRgb(c.rgb * 0.25);
    if (gHdrMode > 2.5) {
        gD[id.xy] = float4(gHdrMode > 3.5 ? saturate(avg) : avg, 1.0);
        return;
    }
    if (gHdrMode > 0.5) {
        float pqWhite = max(gPqWhiteNits, 80.0);
        float3 lin = (gHdrMode > 1.5)
            ? max(DsBt2020To709(DsPQToLinear(avg) * (10000.0 / pqWhite)), 0.0)
            : clamp(max(avg, 0.0), 0.0, 65504.0);
        if (gPpOn > 0.5) {
            float3 fwd = PpForwardLin(lin, gPpGain, gPpCurve, gPpContrast, gPpSat, gHdrCurve);
            gD[id.xy] = float4(DsSrgbEnc(fwd), 1.0);
        } else {
            float3 enc = (gHdrCurve > 0.5) ? DsHybridEnc(lin) : DsNeutwoEnc(lin);
            gD[id.xy] = float4(DsSrgbEnc(enc), 1.0);
        }
    } else {
        if (gPpOn > 0.5) {
            float3 fwd = PpForwardLin(PpSrgbDec(avg), gPpGain, gPpCurve, gPpContrast, gPpSat, -1.0);
            gD[id.xy] = float4(DsSrgbEnc(fwd), 1.0);
        } else {
            gD[id.xy] = float4(saturate(avg), 1.0);
        }
    }
}
)";
static ComPtr<ID3D12RootSignature> g_bDsRs;
static ComPtr<ID3D12PipelineState> g_bDsPso;
static ComPtr<ID3D12Resource> g_bDs1080, g_bDs1080Pq;
static bool g_bDsReady = false;

// ★ 共用的小工具堆/根签名：DS 与 UP 都用"描述符表"绑纹理
//   （根描述符 SRV/UAV 只能描述 buffer，绑 Texture2D 会让 PSO 创建失败 —— 已踩）
static ComPtr<ID3D12DescriptorHeap> g_bAuxHeap;   // 0=DS源 1=DS目标 2=UP源 3=UP目标
static ComPtr<ID3D12RootSignature>  g_bAuxRs;
static UINT g_bAuxInc = 0;
static bool g_bAuxReady = false;

static bool BformBAuxEnsure(ID3D12Device* dev) {
    if (g_bAuxReady) return true;
    if (!dev) return false;
    D3D12_DESCRIPTOR_RANGE rgS{};
    rgS.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rgS.NumDescriptors = 1;
    rgS.BaseShaderRegister = 0;
    D3D12_DESCRIPTOR_RANGE rgU{};
    rgU.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    rgU.NumDescriptors = 1;
    rgU.BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1;
    rp[0].DescriptorTable.pDescriptorRanges = &rgS;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &rgU;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[2].Constants.ShaderRegister = 0;
    rp[2].Constants.RegisterSpace = 0;
    rp[2].Constants.Num32BitValues = 8;
    rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderRegister = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{};
    rd.NumParameters = 3; rd.pParameters = rp;
    rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        Log("BFORM-B: AUX 根签名失败: %s", err ? (char*)err->GetBufferPointer() : "?"); return false;
    }
    if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_bAuxRs)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 4;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_bAuxHeap)))) return false;
    g_bAuxInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_bAuxReady = true;
    return true;
}

static bool BformBEnsureDS(ID3D12Device* dev) {
    if (g_bDsReady) return true;
    if (!dev) return false;
    if (!BformBAuxEnsure(dev)) return false;
    g_bDsRs = g_bAuxRs;
    if (!g_bDsPso) {
        ComPtr<ID3DBlob> cs, e2;
        std::string bdsSrc = std::string(kPreprocessHLSL) + kBformDS;
        if (FAILED(D3DCompile(bdsSrc.data(), bdsSrc.size(), "bds.hlsl", nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &e2))) {
            Log("BFORM-B: DS 编译失败: %s", e2 ? (char*)e2->GetBufferPointer() : "?"); return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_bDsRs.Get();
        pd.CS.pShaderBytecode = cs->GetBufferPointer();
        pd.CS.BytecodeLength = cs->GetBufferSize();
        HRESULT hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_bDsPso));
        if (FAILED(hr)) { Log("BFORM-B: DS PSO 失败 0x%08X", (unsigned)hr); return false; }
    }

    const DXGI_FORMAT dsFmt = (g_bHdrMode != 0) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kNetW; td.Height = kNetH;
    td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = dsFmt; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_bDs1080)))) {
        Log("BFORM-B: DS 纹理失败"); return false;
    }
    g_bDs1080Pq.Reset();
    if (g_bHdrMode == 2) {
        td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_bDs1080Pq)))) {
            Log("BFORM-B: DS PQ 纹理失败");
        }
    }
    g_bDsReady = true;
    Log("BFORM-B: 本地降采样就绪（%dx%d fmt=%d）", kNetW, kNetH, (int)dsFmt);
    return true;
}

// B 侧：收到的 pColor（或 Hudless）→ 1080p → 写进 NR 的输入纹理
static bool BformBDownsample(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst1080,
                            D3D12_RESOURCE_STATES dstState, bool rawUpstreamHdr,
                            ID3D12Resource* srcColorOverride) {
    const bool usePqTarget = rawUpstreamHdr && g_bHdrMode == 2 && g_bDs1080Pq != nullptr;
    ID3D12Resource* dsTex = usePqTarget ? g_bDs1080Pq.Get() : g_bDs1080.Get();
    ID3D12Resource* srcTex = srcColorOverride ? srcColorOverride : g_bTexC.Get();
    if (!g_bDsReady || !srcTex || !dst1080 || !dsTex) return false;
    Barrier(cl, srcTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, dsTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetComputeRootSignature(g_bDsRs.Get());
    cl->SetPipelineState(g_bDsPso.Get());
    {   // 走描述符表（0=源 SRV，1=目标 UAV）
        auto mkS = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = f; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE h = g_bAuxHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * g_bAuxInc;
            g_worker.dev->CreateShaderResourceView(r, &sd, h);
        };
        auto mkU = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT i) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = f; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            D3D12_CPU_DESCRIPTOR_HANDLE h = g_bAuxHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * g_bAuxInc;
            g_worker.dev->CreateUnorderedAccessView(r, nullptr, &ud, h);
        };
        const DXGI_FORMAT dsFmt = usePqTarget ? DXGI_FORMAT_R10G10B10A2_UNORM
            : ((g_bHdrMode != 0) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);
        mkS(srcTex, g_upFmtC, 0);
        mkU(dsTex, dsFmt, 1);
        ID3D12DescriptorHeap* hs[] = { g_bAuxHeap.Get() };
        cl->SetDescriptorHeaps(1, hs);
        D3D12_GPU_DESCRIPTOR_HANDLE g = g_bAuxHeap->GetGPUDescriptorHandleForHeapStart();
        cl->SetComputeRootDescriptorTable(0, g);
        D3D12_GPU_DESCRIPTOR_HANDLE g1 = g; g1.ptr += g_bAuxInc;
        cl->SetComputeRootDescriptorTable(1, g1);
    }
    EnsurePreprocessLoadedFromIni();
    const float dsHdrMode = rawUpstreamHdr ? (g_bHdrMode == 2 ? 4.0f : 3.0f)
        : ((g_bHdrMode != 0) ? 2.0f : 0.0f);
    float pp[8] = {
        PpWillModify() ? 1.0f : 0.0f,
        (g_ppExpMode == 0) ? 1.0f : exp2f((float)g_ppBias),
        (float)g_ppCurve,
        (float)g_ppContrast,
        (float)g_ppSat,
        dsHdrMode,
        g_hdrPqWhiteNits,
        (float)g_hdrCurve
    };
    cl->SetComputeRoot32BitConstants(2, 8, pp, 0);
    cl->Dispatch((kNetW + 7) / 8, (kNetH + 7) / 8, 1);
    Barrier(cl, dsTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    // The next pass uses the shared input on this same command list.
    Barrier(cl, dst1080, dstState, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(dst1080, dsTex);
    Barrier(cl, dst1080, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, dsTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, srcTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    static int c = 0;
    if ((c++ % 300) == 0) Log("BFORM-B: 已本地降采样 %d 次", c);
    return true;
}

// ---- B 形态 步骤4：B 侧残差合成（把 A 的 ResidCS 搬到 B，答案改从纹理取）----
//   输入：pColor(收到) + MV(收到) + 喂进 NR 的 1080p + NR 答案(纹理)
//   输出：合成后的 pColor（供 S5 上采样 / DComp 出画）；支持 SDR / scRGB FP16 / PQ HDR10
static const char* kBformResid = R"(
Texture2D<float4>   gSrc : register(t0);
Texture2D<float4>   gRes : register(t1);
Texture2D<float4>   gMV  : register(t2);
Texture2D<float4>   gFed : register(t3);
Texture2D<float4>   gAns : register(t4);
SamplerState        gSmp : register(s0);
RWTexture2D<float4> gDst : register(u0);
RWTexture2D<float4> gSt  : register(u1);
cbuffer P : register(b0)
{
    float gLimit; float gEdge; float gSmooth; float gGain;
    float gSat; float gAlpha; float gVarGain; float gTemporal;
    float gMvScale; float gMvConf; float gMvIdx; float gConfIdx;
    float gGateK; float gGateIdx; float gMode; float gForce;
    float gLowCut; float gLowR; float gPad2; float gPad3;
};
static const float kBrPqM1 = 2610.0 / 16384.0;
static const float kBrPqM2 = 2523.0 / 32.0;
static const float kBrPqC1 = 3424.0 / 4096.0;
static const float kBrPqC2 = 2413.0 / 128.0;
static const float kBrPqC3 = 2392.0 / 128.0;
float3 BrCleanRgb(float3 texel) {
    return ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
}
float3 BrPQToLinear(float3 pq) {
    float3 s = saturate(BrCleanRgb(pq));
    float3 p = pow(max(s, 1e-7), 1.0 / kBrPqM2);
    float3 num = max(p - kBrPqC1, 0.0);
    float3 den = max(kBrPqC2 - kBrPqC3 * p, 1e-6);
    float3 res = pow(max(num / den, 1e-7), 1.0 / kBrPqM1);
    return lerp(float3(0.0, 0.0, 0.0), res, step(1e-6, num) * step(1e-7, s));
}
float3 BrLinearToPQ(float3 linNorm) {
    float3 x = max(BrCleanRgb(linNorm), 0.0);
    float3 lm = pow(max(x, 1e-7), kBrPqM1);
    float3 pq = pow(max((kBrPqC1 + kBrPqC2 * lm) / max(1.0 + kBrPqC3 * lm, 1e-6), 1e-7), kBrPqM2);
    return lerp(float3(0.0, 0.0, 0.0), saturate(pq), step(1e-7, x));
}
float3 BrBt2020To709(float3 c) {
    return float3(
        dot(c, float3( 1.6604910, -0.5876411, -0.0728499)),
        dot(c, float3(-0.1245505,  1.1328999, -0.0083494)),
        dot(c, float3(-0.0181508, -0.1005789,  1.1187297))
    );
}
float3 BrBt709To2020(float3 c) {
    return float3(
        dot(c, float3(0.6274040, 0.3292830, 0.0433130)),
        dot(c, float3(0.0690970, 0.9195400, 0.0113620)),
        dot(c, float3(0.0163914, 0.0880133, 0.8955950))
    );
}
float3 BrSrgbDec(float3 v) {
    v = saturate(BrCleanRgb(v));
    float3 a = v / 12.92;
    float3 b = pow(max((v + 0.055) / 1.055, 1e-6), 2.4);
    return lerp(a, b, step(0.04045, v));
}
float3 BrHybridEnc(float3 v) {
    v = clamp(v, 0.0, 1000.0);
    float m = max(v.r, max(v.g, v.b));
    if (m <= 0.75) return v;
    float e = (m - 0.75) * 4.0;
    float h = 0.75 + 0.25 * (e * rsqrt(e * e + 1.0));
    return v * (h / max(m, 1e-6));
}
float3 BrNeutwoEnc(float3 v) {
    v = clamp(v, 0.0, 1000.0);
    float m = max(v.r, max(v.g, v.b));
    if (m <= 1e-6) return float3(0.0, 0.0, 0.0);
    float h = m * rsqrt(m * m + 1.0);
    return v * (h / m);
}
float3 BrHdrCurveEnc(float3 v, float curveId) {
    return (curveId > 0.5) ? BrHybridEnc(v) : BrNeutwoEnc(v);
}

[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h; gDst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float4 c = gSrc.Load(int3((int)id.x, (int)id.y, 0));
    float2 uv = (float2(id.xy) + 0.5) / float2(w, h);

    float3 a = gAns.SampleLevel(gSmp, uv, 0).rgb;
    float3 f = gFed.SampleLevel(gSmp, uv, 0).rgb;

    // HDR 路径：gGain=outHdr(1=scRGB FP16, 2=PQ HDR10), gEdge=inHdr(1=FP16, 2=PQ, 3=raw scRGB, 4=raw PQ)
    if (gGain > 0.5) {
        if (gEdge > 2.5) {
            float3 rawDelta = BrCleanRgb(a) - BrCleanRgb(f);
            float3 outHdr;
            if (gEdge > 3.5) {
                float3 rawPq = saturate(BrCleanRgb(c.rgb) + rawDelta);
                if (gGain > 1.5) outHdr = rawPq;
                else outHdr = clamp(BrBt2020To709(BrPQToLinear(rawPq) * (10000.0 / 80.0)), 0.0, 65504.0);
            } else {
                float3 rawSc = BrCleanRgb(c.rgb) + rawDelta;
                if (gGain > 1.5) outHdr = saturate(BrLinearToPQ(max(BrBt709To2020(max(rawSc, 0.0) * (80.0 / 10000.0)), 0.0)));
                else outHdr = clamp(rawSc, -65504.0, 65504.0);
            }
            gDst[id.xy] = float4(outHdr, c.a);
            return;
        }
        float pqWhite = max(gTemporal, 80.0);
        float3 cClean = BrCleanRgb(c.rgb);
        float3 base2020 = (gEdge > 1.5) ? BrPQToLinear(cClean) : float3(0.0, 0.0, 0.0);
        float3 cLin = (gEdge > 1.5)
            ? max(BrBt2020To709(base2020 * (10000.0 / pqWhite)), 0.0)
            : clamp(max(cClean, 0.0), 0.0, 65504.0);
        float3 aHyb = BrSrgbDec(a);
        float3 fHyb = BrSrgbDec(f);
        float3 dLin;
        if (gGateIdx > 0.5) {
            dLin = PpResolveHdrDelta(aHyb, fHyb, cLin, gPad2, gMvConf, gMvIdx, gGateK, gConfIdx, gSat, gAlpha);
        } else {
            float3 dHyb = aHyb - fHyb;
            float3 cEnc = BrHdrCurveEnc(cLin, gSat);
            float3 ratio = clamp(log2(max(aHyb, 1e-4) / max(fHyb, 1e-4)), -1.5, 1.5);
            float3 mulDelta = max(cLin, 0.0) * (exp2(ratio) - 1.0);
            float cLum = dot(max(cLin, 0.0), float3(0.2126, 0.7152, 0.0722));
            float fLum = dot(max(fHyb, 0.0), float3(0.2126, 0.7152, 0.0722));
            float floorTrust = smoothstep(0.02, 0.12, min(cLum, fLum));
            dLin = lerp(dHyb, mulDelta, floorTrust);
            if (gAlpha > 0.5) {
                float mRef = max(max(fHyb.r, max(fHyb.g, fHyb.b)), max(cEnc.r, max(cEnc.g, cEnc.b)));
                float fadeHi = 1.0 - smoothstep(0.92, 0.995, mRef);
                float maxLin = max(cLin.r, max(cLin.g, cLin.b));
                float peakGuard = 1.0 - smoothstep(400.0, 2000.0, maxLin);
                dLin *= fadeHi * peakGuard;
            }
        }
        float3 resLin = max(cLin + dLin, 0.0);
        if (gMode > 0.5 && gMode < 1.5) resLin = float3(1.0, 0.0, 1.0);
        else if (gMode > 2.5 && gMode < 3.5) resLin = aHyb;
        else if (gMode > 1.5) resLin = max(cLin + dLin + gForce, 0.0);
        float3 outHdr;
        if (gGain > 1.5) {
            if (gEdge > 1.5 && gMode <= 0.5) {
                float3 d2020 = BrBt709To2020(dLin * (pqWhite / 10000.0));
                outHdr = saturate(BrLinearToPQ(max(base2020 + d2020, 0.0)));
            } else {
                outHdr = saturate(BrLinearToPQ(max(BrBt709To2020(resLin * (pqWhite / 10000.0)), 0.0)));
            }
        } else {
            outHdr = clamp(resLin * (pqWhite / 80.0), 0.0, 65504.0);
        }
        gDst[id.xy] = float4(outHdr, c.a);
        return;
    }

    if (gGateIdx > 0.5 && gLowCut <= 0.5 && gMode <= 0.5) {
        float3 cLin = PpSrgbDec(c.rgb);
        float3 dLin = PpResolveHdrDelta(BrSrgbDec(a), BrSrgbDec(f), cLin,
                                        gPad2, gMvConf, gMvIdx, gGateK, gConfIdx, -1.0, gAlpha);
        gDst[id.xy] = float4(PpSrgbEnc(max(cLin + dLin, 0.0)), c.a);
        return;
    }

    float3 e = a - f;

    if (gLowCut > 0.5) {
        uint nw, nh; gFed.GetDimensions(nw, nh);
        float2 tx = float2(1.0 / float(nw), 1.0 / float(nh)) * gLowR;
        float3 se = e;
        [unroll] for (int kk = 0; kk < 8; ++kk) {
            float ang = (float)kk * 0.7853982;
            float2 off = float2(cos(ang), sin(ang)) * tx;
            float3 a2 = gAns.SampleLevel(gSmp, saturate(uv + off), 0).rgb;
            float3 f2 = gFed.SampleLevel(gSmp, saturate(uv + off), 0).rgb;
            se += (a2 - f2);
        }
        e -= se * (1.0 / 9.0);
    }

    if (gMode > 0.5 && gMode < 1.5) { gDst[id.xy] = float4(1.0, 0.0, 1.0, 1.0); return; }
    if (gMode > 2.5 && gMode < 3.5) { gDst[id.xy] = float4(a, 1.0); return; }
    if (gMode > 1.5) { gDst[id.xy] = float4(saturate(c.rgb + e + gForce), c.a); return; }
    gDst[id.xy] = float4(saturate(c.rgb + e), c.a);
}
)";
static ComPtr<ID3D12RootSignature> g_bRs;
static ComPtr<ID3D12PipelineState> g_bPso;
static ComPtr<ID3D12DescriptorHeap> g_bHeap;
static UINT g_bInc = 0;
static ComPtr<ID3D12Resource> g_bComp[kBCompSlots], g_bState;
static BlackRestorePipeline g_bBlackRestore;
static BlackRestoreBindings g_bBlackRestoreBindings;
static bool g_bStateCleared = false;
static UINT g_bCompCnt = 0;

static DXGI_FORMAT BformCompFormat() {
    if (g_bHdrMode == 0) return DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_bpFmt != DXGI_FORMAT_UNKNOWN && g_bpFmt != DXGI_FORMAT_B8G8R8A8_UNORM) return g_bpFmt;
    return DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// B heap: 0..5 input SRVs, 6=legacy PP UAV, 7=state, 8=F7 base, 9..11=3-slot compose UAVs.
static bool BformBEnsureComp(ID3D12Device* dev) {
    if (g_bCompReady) return true;
    if (!dev || !g_bformReady || !g_upW) return false;
    bool hasAnyComp = false;
    for (int i = 0; i < kBCompSlots; ++i) if (g_bComp[i]) hasAnyComp = true;
    if (hasAnyComp &&
        (!WaitFenceBounded(g_worker.fe.Get(), g_worker.fv, kWorkerWaitMs) ||
         !WaitFenceBounded(g_bpFe.Get(), g_bpFv, kWorkerWaitMs))) {
        LogError("B composition rebuild blocked: old textures are still in use");
        return false;
    }

    if (!g_bRs) {
        D3D12_DESCRIPTOR_RANGE rgS[5]{};
        D3D12_DESCRIPTOR_RANGE rgU[2]{};
        for (int i = 0; i < 5; ++i) {
            rgS[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rgS[i].NumDescriptors = 1;
            rgS[i].BaseShaderRegister = (UINT)i;
        }
        for (int i = 0; i < 2; ++i) {
            rgU[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            rgU[i].NumDescriptors = 1;
            rgU[i].BaseShaderRegister = (UINT)i;
        }
        D3D12_ROOT_PARAMETER rp[8]{};
        for (int i = 0; i < 5; ++i) {
            rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[i].DescriptorTable.NumDescriptorRanges = 1;
            rp[i].DescriptorTable.pDescriptorRanges = &rgS[i];
            rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        rp[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[5].DescriptorTable.NumDescriptorRanges = 1;
        rp[5].DescriptorTable.pDescriptorRanges = &rgU[0];
        rp[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rp[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[6].DescriptorTable.NumDescriptorRanges = 1;
        rp[6].DescriptorTable.pDescriptorRanges = &rgU[1];
        rp[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rp[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[7].Constants.ShaderRegister = 0;
        rp[7].Constants.Num32BitValues = 20;
        rp[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        ss.ShaderRegister = 0;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 8; rd.pParameters = rp;
        rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            Log("BFORM-B: 合成根签名失败"); return false;
        }
        if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_bRs)))) return false;
    }
    if (!g_bPso) {
        ComPtr<ID3DBlob> cs, e2;
        std::string bresSrc = std::string(kPreprocessHLSL) + kBformResid;
        if (FAILED(D3DCompile(bresSrc.data(), bresSrc.size(), "bres.hlsl", nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &e2))) {
            Log("BFORM-B: 合成 shader 编译失败: %s", e2 ? (char*)e2->GetBufferPointer() : "?"); return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_bRs.Get();
        pd.CS.pShaderBytecode = cs->GetBufferPointer();
        pd.CS.BytecodeLength = cs->GetBufferSize();
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_bPso)))) { Log("BFORM-B: 合成 PSO 失败"); return false; }

    }
    if (!g_bHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 9 + kBCompSlots;  // separate descriptor locations for the 3-slot compose targets
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_bHeap)))) { Log("BFORM-B: 合成堆失败"); return false; }
        g_bInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto mkuav = [&](UINT w, UINT h, DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& r, const char* nm) -> bool {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = fmt; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) {
            Log("BFORM-B: 合成 %s 纹理失败", nm); return false;
        }
        return true;
    };
    const DXGI_FORMAT compFmt = BformCompFormat();
    const DXGI_FORMAT netFmt = (g_bHdrMode != 0) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12Resource> outputs[kBCompSlots], state;
    for (auto& output : outputs)
        if (!mkuav(g_upW, g_upH, compFmt, output, "输出")) return false;
    if (!mkuav(kNetW, kNetH, netFmt, state, "状态")) return false;
    for (int i = 0; i < kBCompSlots; ++i) {
        g_bComp[i].Swap(outputs[i]);
        g_bCompStamp[i] = {};
    }
    g_bState.Swap(state);

    D3D12_CPU_DESCRIPTOR_HANDLE c = g_bHeap->GetCPUDescriptorHandleForHeapStart();
    auto at = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = c; h.ptr += (SIZE_T)i * g_bInc; return h; };
    { D3D12_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = compFmt; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      for (int i = 0; i < kBCompSlots; ++i) dev->CreateUnorderedAccessView(g_bComp[i].Get(), nullptr, &ud, at(9 + i)); }
    { D3D12_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = netFmt; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      dev->CreateUnorderedAccessView(g_bState.Get(), nullptr, &ud, at(7)); }

    g_bCompReady = true;
    Log("BFORM-B: 残差合成就绪 | 输出 %ux%u fmt=%d | 状态 %ux%u fmt=%d",
        g_upW, g_upH, (int)compFmt, kNetW, kNetH, (int)netFmt);
    return true;
}

// 在 B 的列表上：合成 pColor（或 Hudless）+ 残差 → g_bComp
static bool BformBCompose(ID3D12GraphicsCommandList* cl, ID3D12Resource* ansTex, int slot,
                          bool rawUpstreamHdr, ID3D12Resource* srcColorOverride) {
    const bool usePqFed = rawUpstreamHdr && g_bHdrMode == 2 && g_bDs1080Pq != nullptr;
    ID3D12Resource* fedTex = usePqFed ? g_bDs1080Pq.Get() : g_bDs1080.Get();
    ID3D12Resource* srcTex = srcColorOverride ? srcColorOverride : g_bTexC.Get();
    if (!g_bCompReady || !ansTex || !srcTex || slot < 0 || slot >= kBCompSlots || !fedTex) return false;
    auto* motion = g_bTexM[slot].Get();
    if (!motion && !g_guidelessActive.load(std::memory_order_acquire)) return false;
    BtTrace("COMPOSE_RECORD", g_tlFrame, "compose",
            "iter=%ld dst=0x%llx input=0x%llx list=0x%llx slot=%d",
            g_tlIter, BtPtr(g_bComp[slot].Get()), BtPtr(ansTex), BtPtr(cl), slot);
    if (BtIsEnabled()) {
        UINT64 comp = (g_bpFe) ? g_bpFe->GetCompletedValue() : 0;
        int valid = (g_bpFe != nullptr) ? 1 : 0;
        BtTrace("COMPOSE_BEGIN_SAMPLE", g_tlFrame, "compose",
                "iter=%ld present_fence=0x%08llX side=w present_value=%llu completed=%llu valid=%d",
                g_tlIter, BtPtr(g_bpFe ? g_bpFe.Get() : nullptr),
                (unsigned long long)g_bCompStamp[slot].lastPresentFv, (unsigned long long)comp, valid);
    }
    const DXGI_FORMAT netFmt = usePqFed ? DXGI_FORMAT_R10G10B10A2_UNORM
        : ((g_bHdrMode != 0) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);
    const DXGI_FORMAT ansFmt = ansTex->GetDesc().Format;
    {   // 【诊断·一次性】答案纹理描述 vs 合成底色格式
        static bool l1 = false;
        if (!l1) {
            l1 = true;
            D3D12_RESOURCE_DESC ad = ansTex->GetDesc();
            Log("DIAG-PO2: 答案 fmt=%d %ux%u array=%u mip=%u | netFmt=%d | 合成底色 fmt=%d %ux%u",
                (int)ad.Format, (UINT)ad.Width, (UINT)ad.Height, ad.DepthOrArraySize, ad.MipLevels,
                (int)netFmt, (int)g_upFmtC, g_upW, g_upH);
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_bHeap->GetCPUDescriptorHandleForHeapStart();
    auto cpu = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = c; h.ptr += (SIZE_T)i * g_bInc; return h; };
    auto mksrv = [&](ID3D12Resource* r, DXGI_FORMAT f, int i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = f;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_worker.dev->CreateShaderResourceView(r, &sd, cpu(i));
    };
    mksrv(srcTex, g_upFmtC, 0);
    mksrv(srcTex, g_upFmtC, 1);          // 占位
    // A typed null SRV returns zero motion for guide-less composition.
    mksrv(motion, motion ? g_upFmtM : DXGI_FORMAT_R16G16_FLOAT, 2);
    mksrv(fedTex, netFmt, 3);
    mksrv(ansTex, ansFmt, 4);
    mksrv(srcTex, g_upFmtC, 5);          // 占位

    Barrier(cl, srcTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (motion) Barrier(cl, motion, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, fedTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, ansTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(cl, g_bState.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12DescriptorHeap* hs[] = { g_bHeap.Get() };
    cl->SetDescriptorHeaps(1, hs);
    cl->SetComputeRootSignature(g_bRs.Get());
    cl->SetPipelineState(g_bPso.Get());
    auto gpu = [&](int i) { D3D12_GPU_DESCRIPTOR_HANDLE h = g_bHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * g_bInc; return h; };
    cl->SetComputeRootDescriptorTable(0, gpu(0));
    cl->SetComputeRootDescriptorTable(1, gpu(1));
    cl->SetComputeRootDescriptorTable(2, gpu(2));
    cl->SetComputeRootDescriptorTable(3, gpu(3));
    cl->SetComputeRootDescriptorTable(4, gpu(4));
    cl->SetComputeRootDescriptorTable(5, gpu(9 + slot));
    cl->SetComputeRootDescriptorTable(6, gpu(7));
    const float inHdr = rawUpstreamHdr ? (g_bHdrMode == 2 ? 4.0f : 3.0f)
        : ((g_bHdrMode != 0) ? 2.0f : 0.0f);
    int outHdrI = 0;
    if (g_bHdrMode != 0) {
        outHdrI = g_bOutHdrMode.load(std::memory_order_relaxed);
        if (outHdrI == 0) outHdrI = (BformCompFormat() == DXGI_FORMAT_R10G10B10A2_UNORM) ? 2 : 1;
    }
    const bool ppMod = PpWillModify();
    const float ppGain = (g_ppExpMode == 0) ? 1.0f : exp2f((float)g_ppBias);
    float k[20] = { 1.0f, inHdr, 0.0f, (float)outHdrI, (float)g_hdrCurve, g_hdrChromaClamp, 0.0f, g_hdrPqWhiteNits,
                    MvScaleUv(), (float)g_ppCurve, (float)g_ppContrast, g_ppInverse ? 1.0f : 0.0f,
                    (float)g_ppSat, ppMod ? 1.0f : 0.0f,
                    0.0f, 0.0f,
                    0.0f, 0.0f, ppGain, 0 };
    cl->SetComputeRoot32BitConstants(7, 20, k, 0);
    cl->Dispatch((g_upW + 7) / 8, (g_upH + 7) / 8, 1);

    const float pqWhite = std::max(g_hdrPqWhiteNits, 80.0f);
    const UINT sourceHdr = UINT(inHdr);
    const UINT outputHdr = UINT(outHdrI);
    const float linearUnit = pqWhite / 80.0f;
    const float sourceFactor = outputHdr == 1 ? (sourceHdr == 2 ? 10000.0f / 80.0f : linearUnit)
                             : outputHdr == 2 && sourceHdr == 1 ? pqWhite / 10000.0f : 1.0f;
    if (!rawUpstreamHdr) {
        RecordBlackRestore(cl, g_worker.dev.Get(), g_bBlackRestore, g_bBlackRestoreBindings,
                           g_bTexC.Get(), g_upFmtC, g_bComp[slot].Get(), nullptr,
                           {sourceHdr, outputHdr, sourceFactor, linearUnit, true});
    }
    Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, g_bState.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, fedTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, ansTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (motion) Barrier(cl, motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, srcTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);

    if ((g_bCompCnt++ % 300) == 0) Log("BFORM-B: 已合成第 %u 次（%ux%u）", g_bCompCnt, g_upW, g_upH);
    return true;
}

// NR 环节直通：跳过副卡网络推理，直接把解码后的原画拷贝/转换到 g_bComp[slot] 供后续 XeFG/Present 使用。
static bool BformBDirectCopyToComp(ID3D12GraphicsCommandList* cl, int slot, ID3D12Resource* srcColorOverride) {
    ID3D12Resource* srcTex = srcColorOverride ? srcColorOverride : g_bTexC.Get();
    if (!g_bCompReady || !srcTex || slot < 0 || slot >= kBCompSlots || !g_bComp[slot]) return false;
    const DXGI_FORMAT compFmt = BformCompFormat();
    if (g_upFmtC == compFmt) {
        Barrier(cl, srcTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(g_bComp[slot].Get(), srcTex);
        Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cl, srcTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        return true;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_bHeap->GetCPUDescriptorHandleForHeapStart();
    auto cpu = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = c; h.ptr += (SIZE_T)i * g_bInc; return h; };
    auto mksrv = [&](ID3D12Resource* r, DXGI_FORMAT f, int i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = f;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_worker.dev->CreateShaderResourceView(r, &sd, cpu(i));
    };
    mksrv(srcTex, g_upFmtC, 0);
    mksrv(srcTex, g_upFmtC, 1);
    mksrv(g_bTexM[slot] ? g_bTexM[slot].Get() : srcTex, g_bTexM[slot] ? g_upFmtM : g_upFmtC, 2);
    mksrv(srcTex, g_upFmtC, 3);
    mksrv(srcTex, g_upFmtC, 4);
    mksrv(srcTex, g_upFmtC, 5);
    Barrier(cl, srcTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(cl, g_bState.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* hs[] = { g_bHeap.Get() };
    cl->SetDescriptorHeaps(1, hs);
    cl->SetComputeRootSignature(g_bRs.Get());
    cl->SetPipelineState(g_bPso.Get());
    auto gpu = [&](int i) { D3D12_GPU_DESCRIPTOR_HANDLE h = g_bHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * g_bInc; return h; };
    for (UINT i = 0; i < 5; ++i) cl->SetComputeRootDescriptorTable(i, gpu(int(i)));
    cl->SetComputeRootDescriptorTable(5, gpu(9 + slot));
    cl->SetComputeRootDescriptorTable(6, gpu(7));
    const float inHdr = (g_bHdrMode != 0) ? 2.0f : 0.0f;
    int outHdrI = 0;
    if (g_bHdrMode != 0) {
        outHdrI = g_bOutHdrMode.load(std::memory_order_relaxed);
        if (outHdrI == 0) outHdrI = (compFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? 2 : 1;
    }
    float k[20] = { 0.0f, inHdr, 0.0f, (float)outHdrI, (float)g_hdrCurve, g_hdrChromaClamp, 0.0f, g_hdrPqWhiteNits,
                    0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
    cl->SetComputeRoot32BitConstants(7, 20, k, 0);
    cl->Dispatch((g_upW + 7) / 8, (g_upH + 7) / 8, 1);
    Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, g_bState.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, srcTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

// ---- B 形态 步骤5a：B 侧上采样（Catmull-Rom 空间放大）----
static const char* kBformUp = R"(
Texture2D<float4>   gS : register(t0);
SamplerState        gM : register(s0);
RWTexture2D<float4> gD : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h; gD.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(w, h);
    uint sw, sh; gS.GetDimensions(sw, sh);
    float2 tc = uv * float2(sw, sh) - 0.5;
    float2 f  = frac(tc);
    int2   i  = int2(floor(tc));
    // Catmull-Rom 的 12 抽头（4x4 邻域里的 3x3 有效块）
    float4 acc = float4(0,0,0,0);
    float  wsum = 0.0;
    [unroll] for (int yy = -1; yy <= 2; ++yy) {
        [unroll] for (int xx = -1; xx <= 2; ++xx) {
            int2 q = clamp(i + int2(xx, yy), int2(0,0), int2((int)sw - 1, (int)sh - 1));
            // 抽头与权重必须一一对应：w(-1)↔xx=-1, w(0)↔xx=0, w(1)↔xx=1, w(2)↔xx=2
            float wx = (xx == -1) ? (-0.5f*f.x*f.x*f.x + f.x*f.x - 0.5f*f.x)
                     : (xx == 0) ? ( 1.5f*f.x*f.x*f.x - 2.5f*f.x*f.x + 1.0f)
                     : (xx == 1) ? (-1.5f*f.x*f.x*f.x + 2.0f*f.x*f.x + 0.5f*f.x)
                                 : ( 0.5f*f.x*f.x*f.x - 0.5f*f.x*f.x);
            float wy = (yy == -1) ? (-0.5f*f.y*f.y*f.y + f.y*f.y - 0.5f*f.y)
                     : (yy == 0) ? ( 1.5f*f.y*f.y*f.y - 2.5f*f.y*f.y + 1.0f)
                     : (yy == 1) ? (-1.5f*f.y*f.y*f.y + 2.0f*f.y*f.y + 0.5f*f.y)
                                 : ( 0.5f*f.y*f.y*f.y - 0.5f*f.y*f.y);
            float wgt = wx * wy;
            acc += gS.Load(int3(q, 0)) * wgt;
            wsum += wgt;
        }
    }
    gD[id.xy] = acc / max(wsum, 1e-5);
}
)";
static ComPtr<ID3D12RootSignature> g_bUpRs;
static ComPtr<ID3D12PipelineState> g_bUpPso;
static UINT g_bUpCnt = 0;

static bool BformBEnsureUp(ID3D12Device* dev) {
    if (g_bUpReady) return true;
    if (!dev || !g_outW || !g_outH) return false;
    if (!BformBAuxEnsure(dev)) return false;
    g_bUpRs = g_bAuxRs;                 // 与 DS 共用"描述符表 + 静态采样器"的根签名
    if (!g_bUpPso) {
        ComPtr<ID3DBlob> cs, e2;
        if (FAILED(D3DCompile(kBformUp, strlen(kBformUp), "bup.hlsl", nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &e2))) {
            Log("BFORM-B: UP 编译失败: %s", e2 ? (char*)e2->GetBufferPointer() : "?"); return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_bUpRs.Get();
        pd.CS.pShaderBytecode = cs->GetBufferPointer();
        pd.CS.BytecodeLength = cs->GetBufferSize();
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_bUpPso)))) { Log("BFORM-B: UP PSO 失败"); return false; }
    }

    const DXGI_FORMAT upFmt = BformCompFormat();
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = g_outW; td.Height = g_outH;
    td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = upFmt; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (int i = 0; i < kBCompSlots; ++i) {
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_bUp4k[i])))) {
            Log("BFORM-B: UP 纹理失败 (slot %d)", i); return false;
        }
    }
    g_bUpReady = true;
    Log("BFORM-B: 上采样就绪 | %ux%u -> %ux%u fmt=%d", g_upW, g_upH, g_outW, g_outH, (int)upFmt);
    return true;
}

// ===== 诊断：五源同块对照（原生 pColor / B 合成 / 喂入 1080p / 答案 1080p / B 成品 4K）=====
//   目的：一次重启就能回答四个问题 ——
//     ① 答案和喂入差多少（网络到底改了多少）
//     ② B 的合成结果和原生差多少（残差有没有叠上）
//     ③ B 的成品和原生差多少（最终画面上还差多少）
//     ④ 三者的均值是否量级一致（排除格式/通道错位）
static const UINT kDiagBlk = 16;                 // 每块 16×16 像素
static const UINT kDiagPitch = 256;              // 行距必须 256 对齐
static const UINT kDiagBlkBytes = 16 * 256;      // 一块占的字节
static ComPtr<ID3D12Resource> g_diagRb;
static ComPtr<ID3D12CommandQueue> g_diagQ;
static ComPtr<ID3D12CommandAllocator> g_diagAl;
static ComPtr<ID3D12GraphicsCommandList> g_diagCl;
static ComPtr<ID3D12Fence> g_diagFe;
static UINT64 g_diagFv = 0;
static bool g_diagReady = false;

static bool BformDiagEnsure(ID3D12Device* dev) {
    if (g_diagReady) return true;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 6 * kDiagBlkBytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_diagRb)))) return false;
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_diagQ)))) return false;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&g_diagAl)))) return false;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, g_diagAl.Get(), nullptr, IID_PPV_ARGS(&g_diagCl)))) return false;
    g_diagCl->Close();
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_diagFe)))) return false;
    g_diagReady = true;
    Log("DIAG-B: 就绪");
    return true;
}

static double BlkMean(const unsigned char* p, UINT pitch);   // 前沿声明（BlkStd 要用）
static double BlkStd(const unsigned char* p, UINT pitch) {
    double m = BlkMean(p, pitch), s = 0.0;
    for (UINT y = 0; y < kDiagBlk; ++y)
        for (UINT x = 0; x < kDiagBlk; ++x) {
            const unsigned char* q = p + (size_t)y * pitch + (size_t)x * 4;
            double v = (q[0] + q[1] + q[2]) / 3.0;
            s += (v - m) * (v - m);
        }
    return sqrt(s / (double)(kDiagBlk * kDiagBlk));
}
static double BlkMean(const unsigned char* p, UINT pitch) {
    double s = 0.0;
    for (UINT y = 0; y < kDiagBlk; ++y)
        for (UINT x = 0; x < kDiagBlk; ++x) {
            const unsigned char* q = p + (size_t)y * pitch + (size_t)x * 4;
            s += (q[0] + q[1] + q[2]) / 3.0;
        }
    return s / (double)(kDiagBlk * kDiagBlk);
}

// 两块同尺寸区域的"平均绝对差"（逐通道平均后取均值，单位 = 8bit 灰度级）
static double BlkDiff(const unsigned char* a, UINT pa, const unsigned char* b, UINT pb) {
    double s = 0.0;
    for (UINT y = 0; y < kDiagBlk; ++y)
        for (UINT x = 0; x < kDiagBlk; ++x) {
            const unsigned char* qa = a + (size_t)y * pa + (size_t)x * 4;
            const unsigned char* qb = b + (size_t)y * pb + (size_t)x * 4;
            s += (fabs((double)qa[0] - qb[0]) + fabs((double)qa[1] - qb[1]) + fabs((double)qa[2] - qb[2])) / 3.0;
        }
    return s / (double)(kDiagBlk * kDiagBlk);
}

// 把 4 块 16×16 拷进回读缓冲（挂在 worker 自己的 list 上，WaitW 之后才读）
static bool g_diagPending = false;
static DXGI_FORMAT g_diagFmt[6] = {};
static void BformDiagEnqueue(Worker& W, ID3D12Resource* ans, int slot, bool upWritten) {
    static int tick = 0;
    if (!g_bformOn || g_bHdrMode != 0) return;
    const int m = tick++ % 150;
    if (m != 0 && m != 1) return;   // 每 150 帧【连续采两帧】：用于"答案延迟"测量（第 2 帧比第 1 帧的喂入）
    if (!g_bCompReady || !g_bTexC || !g_bComp[slot] || !g_bDs1080 ||
        (upWritten && (!g_bUpReady || !g_bUp4k[slot]))) {
        Log("DIAG4: 资源未就绪，跳过（comp=%d up=%d）", (int)g_bCompReady, (int)g_bUpReady);
        return;
    }
    if (!BformDiagEnsure(W.dev.Get()) || !g_diagRb) { Log("DIAG4: 回读缓冲创建失败"); return; }
    ID3D12GraphicsCommandList* cl = W.cl.Get();
    for (int i = 0; i < 6; ++i) g_diagFmt[i] = DXGI_FORMAT_UNKNOWN;
    auto blk = [&](int bi, ID3D12Resource* tex, UINT sx, UINT sy, UINT64 off, D3D12_RESOURCE_STATES st) {
        if (!tex) return;
        D3D12_RESOURCE_DESC td = tex->GetDesc();
        const UINT bpp = FmtBytesCopyable(td.Format);
        if (bpp != 4 && bpp != 8) return;
        if (sx + kDiagBlk > (UINT)td.Width || sy + kDiagBlk > td.Height) return;
        g_diagFmt[bi] = td.Format;
        Barrier(cl, tex, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = g_diagRb.Get();
        d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        d.PlacedFootprint.Offset = off;
        d.PlacedFootprint.Footprint.Format = td.Format;
        d.PlacedFootprint.Footprint.Width = kDiagBlk;
        d.PlacedFootprint.Footprint.Height = kDiagBlk;
        d.PlacedFootprint.Footprint.Depth = 1;
        d.PlacedFootprint.Footprint.RowPitch = kDiagPitch;
        D3D12_TEXTURE_COPY_LOCATION s{};
        s.pResource = tex; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
        D3D12_BOX box{ sx, sy, 0, sx + kDiagBlk, sy + kDiagBlk, 1 };
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
        Barrier(cl, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
    };
    const UINT nxs = (g_upW  > kDiagBlk + 2) ? (g_upW  / 2 - kDiagBlk / 2) : 0;
    const UINT nys = (g_upH  > kDiagBlk + 2) ? (g_upH  / 2 - kDiagBlk / 2) : 0;
    const UINT sxs = (kNetW  > kDiagBlk + 2) ? (kNetW  / 2 - kDiagBlk / 2) : 0;
    const UINT sys = (kNetH  > kDiagBlk + 2) ? (kNetH  / 2 - kDiagBlk / 2) : 0;
    const UINT oxs = (g_outW > kDiagBlk + 2) ? (g_outW / 2 - kDiagBlk / 2) : 0;
    const UINT oys = (g_outH > kDiagBlk + 2) ? (g_outH / 2 - kDiagBlk / 2) : 0;
    blk(0, g_bTexC.Get(),       nxs, nys, 0 * kDiagBlkBytes, D3D12_RESOURCE_STATE_COMMON);
    blk(1, g_bComp[slot].Get(), nxs, nys, 1 * kDiagBlkBytes, D3D12_RESOURCE_STATE_COMMON);
    blk(2, g_bDs1080.Get(),     sxs, sys, 2 * kDiagBlkBytes, D3D12_RESOURCE_STATE_COMMON);
    (void)upWritten;
    // ★ 第 5 块直接取【本帧的答案纹理 po / FastOut】：按实际纹理格式拷入（Fast 开启时为 R16G16B16A16_FLOAT）
    if (ans) blk(4, ans, sxs, sys, 4 * kDiagBlkBytes, D3D12_RESOURCE_STATE_COMMON);
    g_diagPending = true;
}

static void BformDiagReadback(Worker& W) {
    if (!g_diagPending || !g_diagRb) return;
    g_diagPending = false;
    D3D12_RANGE rr{ 0, 6 * kDiagBlkBytes };
    void* m = nullptr;
    if (FAILED(g_diagRb->Map(0, &rr, &m)) || !m) { Log("DIAG4: 回读 Map 失败"); return; }
    auto toRgba8 = [](const unsigned char* src, DXGI_FORMAT fmt, unsigned char* tmp) -> const unsigned char* {
        if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            for (UINT y = 0; y < kDiagBlk; ++y) {
                const uint16_t* row = (const uint16_t*)(src + (size_t)y * kDiagPitch);
                unsigned char* dst = tmp + (size_t)y * kDiagPitch;
                for (UINT x = 0; x < kDiagBlk; ++x) {
                    for (int c = 0; c < 4; ++c) {
                        float v = HalfToFloat(row[(size_t)x * 4 + c]);
                        if (!(v >= 0.0f)) v = 0.0f; else if (v > 1.0f) v = 1.0f;
                        dst[(size_t)x * 4 + c] = (unsigned char)(v * 255.0f + 0.5f);
                    }
                }
            }
            return tmp;
        }
        if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
            for (UINT y = 0; y < kDiagBlk; ++y) {
                const unsigned char* row = src + (size_t)y * kDiagPitch;
                unsigned char* dst = tmp + (size_t)y * kDiagPitch;
                for (UINT x = 0; x < kDiagBlk; ++x) {
                    dst[(size_t)x * 4 + 0] = row[(size_t)x * 4 + 2];
                    dst[(size_t)x * 4 + 1] = row[(size_t)x * 4 + 1];
                    dst[(size_t)x * 4 + 2] = row[(size_t)x * 4 + 0];
                    dst[(size_t)x * 4 + 3] = row[(size_t)x * 4 + 3];
                }
            }
            return tmp;
        }
        return src;
    };
    unsigned char tmp[6][kDiagBlk * kDiagPitch]{};
    const unsigned char* pN = toRgba8((const unsigned char*)m + 0 * kDiagBlkBytes, g_diagFmt[0], tmp[0]);
    const unsigned char* pC = toRgba8((const unsigned char*)m + 1 * kDiagBlkBytes, g_diagFmt[1], tmp[1]);
    const unsigned char* pF = toRgba8((const unsigned char*)m + 2 * kDiagBlkBytes, g_diagFmt[2], tmp[2]);
    const unsigned char* pU = toRgba8((const unsigned char*)m + 3 * kDiagBlkBytes, g_diagFmt[3], tmp[3]);
    const unsigned char* pA = toRgba8((const unsigned char*)m + 4 * kDiagBlkBytes, g_diagFmt[4], tmp[4]);   // 本帧答案（GPU 侧直接取）

    double mN = BlkMean(pN, kDiagPitch);
    double mC = BlkMean(pC, kDiagPitch);
    double mF = BlkMean(pF, kDiagPitch);
    double mU = BlkMean(pU, kDiagPitch);
    double mA = BlkMean(pA, kDiagPitch);
    double dAF = BlkDiff(pA, kDiagPitch, pF, kDiagPitch);     // 网络改了多少（同帧，无错配）
    double dCN = BlkDiff(pC, kDiagPitch, pN, kDiagPitch);     // B 合成 vs 原生
    double dUN = BlkDiff(pU, kDiagPitch, pN, kDiagPitch);     // B 成品 vs 原生
    // TAA 到底动了多少：输出 vs 它的输入（Catmull-Rom 结果）
    //   ≈0  → TAA 在空转（历史被门限/钳制全丢了，或初始化标志一直是"无历史"）
    //   有量 → TAA 真在混合历史，那么观感没改善就是"混合没帮上忙"（该考虑换 FSR4）
    double dTU = -1.0;
    // 【降噪指标】块内标准差 σ：TAA 若真在累积，输出 σ 应明显低于输入 σ（噪点被平均掉）
    double sU = -1.0;
    double sT = -1.0;
    double sC = BlkStd(pC, kDiagPitch);                                    // B 合成结果（参考）
    double mT = -1.0;

    // 【答案延迟测量】DIAG4 每 150 帧连续采两次，第二次用第一次的"喂入块"跟本帧答案比：
    //   若 |答案 − 上轮喂入| 明显小于 |答案 − 本轮喂入| ⇒ 答案属于上一帧（滞后一帧）
    //   若两者接近            ⇒ 答案就是本帧的（没有滞后）
    //   这块采样点在画面中心，两次采样是相邻两帧，所以"上轮喂入"就是前一帧同一位置。
    static unsigned char prevFed[kDiagBlk * kDiagPitch];
    static bool  havePrevFed = false;
    static bool  diagSecond = false;
    double dAFprev = -1.0;
    if (diagSecond && havePrevFed) dAFprev = BlkDiff(pA, kDiagPitch, prevFed, kDiagPitch);
    memcpy(prevFed, pF, sizeof(prevFed));
    havePrevFed = true;
    diagSecond = !diagSecond;

    D3D12_RANGE nw{ 0, 0 };
    g_diagRb->Unmap(0, &nw);
    g_diagCnt++;
    Log("DIAG4[%d] gframe=%d stage=%d: 均值 原生=%.1f 喂入=%.1f 答案=%.1f 合成=%.1f 成品=%.1f TAA=%.1f | |答案-喂入|=%.2f |答案-上轮喂入|=%.2f |合成-原生|=%.2f |成品-原生|=%.2f |TAA变化|=%.2f |σ: 合成=%.2f 上采样=%.2f TAA=%.2f",
        W.processed.load(std::memory_order_relaxed), g_frame, g_bformStage, mN, mF, mA, mC, mU, mT, dAF, dAFprev, dCN, dUN, dTU, sC, sU, sT);
}
static bool BformBUpscale(ID3D12GraphicsCommandList* cl, int slot) {
    if (!g_bUpReady || slot < 0 || slot >= kBCompSlots || !g_bComp[slot] || !g_bUp4k[slot]) return false;
    Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, g_bUp4k[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetComputeRootSignature(g_bUpRs.Get());
    cl->SetPipelineState(g_bUpPso.Get());
    {   // 描述符表：2=源 SRV，3=目标 UAV（与 DS 共用同一个堆）
        auto mkS = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = f; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE h = g_bAuxHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * g_bAuxInc;
            g_worker.dev->CreateShaderResourceView(r, &sd, h);
        };
        auto mkU = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT i) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = f; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            D3D12_CPU_DESCRIPTOR_HANDLE h = g_bAuxHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * g_bAuxInc;
            g_worker.dev->CreateUnorderedAccessView(r, nullptr, &ud, h);
        };
        const DXGI_FORMAT upFmt = BformCompFormat();
        mkS(g_bComp[slot].Get(), upFmt, 2);
        mkU(g_bUp4k[slot].Get(), upFmt, 3);
        ID3D12DescriptorHeap* hs[] = { g_bAuxHeap.Get() };
        cl->SetDescriptorHeaps(1, hs);
        D3D12_GPU_DESCRIPTOR_HANDLE g = g_bAuxHeap->GetGPUDescriptorHandleForHeapStart();
        g.ptr += (SIZE_T)2 * g_bAuxInc;
        cl->SetComputeRootDescriptorTable(0, g);
        D3D12_GPU_DESCRIPTOR_HANDLE g1 = g; g1.ptr += g_bAuxInc;
        cl->SetComputeRootDescriptorTable(1, g1);
    }
    cl->Dispatch((g_outW + 7) / 8, (g_outH + 7) / 8, 1);
    Barrier(cl, g_bUp4k[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, g_bComp[slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (g_backendNgx)
        Barrier(cl, g_bUp4k[slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if ((g_bUpCnt++ % 300) == 0) Log("BFORM-B: 已上采样第 %u 次（%ux%u）", g_bUpCnt, g_outW, g_outH);
    return true;
}

static ID3D12Resource* BformPresentSrc(int slot, bool direct4k) {
    if (slot < 0 || slot >= kBCompSlots) return nullptr;
    if (direct4k) return g_bCompReady ? g_bComp[slot].Get() : nullptr;
    return g_bUp4k[slot].Get();
}

// ---- B 形态 步骤6：B 侧出画（合成交换链 + DComp 视觉贴到游戏窗口上）----
//   数据源 = g_bUp4k（B 自己上采样出来的 4K）
//   关键：只在 worker 的 GPU 工作完全落地之后才拷贝+Present，避免跨队列读写同一资源。
static bool g_bpOn = false;
static bool g_bpUseHwndOverlay = true;
static HWND g_bpOverlayHwnd = nullptr;
static HANDLE g_bpOverlayThread = nullptr;
static HANDLE g_bpOverlayReadyEv = nullptr;
static int g_bpOverlayX = 0, g_bpOverlayY = 0;
static UINT g_bpCw = 0, g_bpCh = 0;                     // 建立缩放/覆盖窗口时用的客户区尺寸
static bool g_bpOverlayVisActual = false;               // 独立覆盖窗口当前实际可见性（含失焦/最小化退让）
static bool g_bpOverlayTopmostActual = true;            // 独立覆盖窗口当前是否置顶（失焦保留时退让到游戏窗口正上方）
static SRWLOCK g_bpOverlayStateLock = SRWLOCK_INIT;     // 保护独立覆盖窗口可见性/位置/置顶状态（锁序：若持 g_ovLock 则在其内层）
static constexpr UINT kBpMsgUpdateOverlay = WM_APP + 1;
static constexpr UINT kBpMsgQuitOverlay = WM_APP + 2;

static bool BformGameWindowIsFocused() {
    if (!g_gameHwnd || !IsWindow(g_gameHwnd)) return false;
    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_gameHwnd || fg == g_bpOverlayHwnd) return true;
    DWORD fgPid = 0, gamePid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    GetWindowThreadProcessId(g_gameHwnd, &gamePid);
    // 同进程窗口（例如游戏子窗/菜单）视为聚焦；离线测试窗口带 WS_EX_NOACTIVATE 同样视为聚焦
    if (fgPid && gamePid && fgPid == gamePid) return true;
    if (GetWindowLongW(g_gameHwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) return true;
    return false;
}

static bool BformGameWindowAllowsOverlay() {
    if (!g_gameHwnd || !IsWindow(g_gameHwnd) || !IsWindowVisible(g_gameHwnd) || IsIconic(g_gameHwnd))
        return false;
    // 菜单「失焦时保留覆盖层」开启后，切到其他窗口时保持显示（最小化或窗口隐藏时仍隐藏）
    if (g_keepBOverlayUnfocused.load(std::memory_order_relaxed))
        return true;
    return BformGameWindowIsFocused();
}
static ComPtr<IDCompositionDevice> g_bpDcomp;
static ComPtr<IDCompositionTarget> g_bpTarget;
static ComPtr<IDCompositionVisual> g_bpVisual;
static ComPtr<IDXGISwapChain3>     g_bpSc;

static bool BformGetGameClientScreenRect(RECT& out) {
    if (!g_gameHwnd || !IsWindow(g_gameHwnd)) return false;
    RECT cr{};
    if (!GetClientRect(g_gameHwnd, &cr)) return false;
    POINT tl{ cr.left, cr.top };
    if (!ClientToScreen(g_gameHwnd, &tl)) return false;
    out.left = tl.x;
    out.top = tl.y;
    out.right = tl.x + (cr.right - cr.left);
    out.bottom = tl.y + (cr.bottom - cr.top);
    return (out.right > out.left) && (out.bottom > out.top);
}

static LRESULT CALLBACK BformOverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        return 0;
    case kBpMsgUpdateOverlay: {
        const bool show = (wp != 0);
        const bool wantTopmost = (lp != 0);
        if (!show) {
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        RECT r{};
        if (BformGetGameClientScreenRect(r)) {
            const int x = r.left, y = r.top;
            const int w = r.right - r.left, h = r.bottom - r.top;
            const bool gameTopmost = g_gameHwnd && IsWindow(g_gameHwnd) &&
                ((GetWindowLongW(g_gameHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
            if (wantTopmost || gameTopmost) {
                SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
            } else {
                // 失焦保留模式：退掉 WS_EX_TOPMOST 并紧贴在游戏窗口正上方，既保留画面又不遮挡前台应用
                if ((GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                    SetWindowPos(hwnd, HWND_NOTOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
                }
                HWND prev = (g_gameHwnd && IsWindow(g_gameHwnd)) ? GetWindow(g_gameHwnd, GW_HWNDPREV) : nullptr;
                if (prev == hwnd) {
                    SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOZORDER | SWP_NOOWNERZORDER);
                } else {
                    HWND insertAfter = HWND_TOP;
                    if (prev && ((GetWindowLongW(prev, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0)) {
                        insertAfter = prev;
                    }
                    SetWindowPos(hwnd, insertAfter, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
                }
            }
        } else {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        }
        return 0;
    }
    case kBpMsgQuitOverlay:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static DWORD WINAPI BformOverlayThreadProc(LPVOID) {
    nr::hudcap::WorkerScope excludeFromGameCapture;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    static const wchar_t* kOwnerCls = L"TwoRadeonNrHwndOverlayOwner";
    WNDCLASSEXW ownerWc{};
    ownerWc.cbSize = sizeof(ownerWc);
    ownerWc.lpfnWndProc = DefWindowProcW;
    ownerWc.hInstance = hInst;
    ownerWc.lpszClassName = kOwnerCls;
    RegisterClassExW(&ownerWc);

    static const wchar_t* kCls = L"TwoRadeonNrHwndOverlay";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = BformOverlayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    // 同线程不可见属主窗口：让 g_bpOverlayHwnd 的 GW_OWNER 非空且属主本身不可见，
    // 防止 OptiScaler 的 Util::GetProcessWindow()（EnumWindows）把本覆盖窗口误认成游戏主窗口，
    // 进而避免 OverlayMenu=false 时 IFeature_Dx12 每 2 帧重建/泄漏 Menu_Dx12 描述符堆导致 E_OUTOFMEMORY。
    HWND hiddenOwner = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOwnerCls, L"",
        WS_POPUP,
        0, 0, 0, 0,
        nullptr, nullptr, hInst, nullptr);
    if (hiddenOwner) {
        SetWindowPos(hiddenOwner, HWND_BOTTOM, 0, 0, 0, 0,
                     SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER);
    }

    RECT r{ 0, 0, (LONG)(g_outW ? g_outW : 1920), (LONG)(g_outH ? g_outH : 1080) };
    BformGetGameClientScreenRect(r);
    const int x = r.left, y = r.top;
    const int w = (r.right > r.left) ? (r.right - r.left) : (int)(g_outW ? g_outW : 1920);
    const int h = (r.bottom > r.top) ? (r.bottom - r.top) : (int)(g_outH ? g_outH : 1080);
    g_bpOverlayX = x; g_bpOverlayY = y;
    g_bpCw = (UINT)w; g_bpCh = (UINT)h;

    g_bpOverlayHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kCls, L"2RadeonNR Overlay",
        WS_POPUP,
        x, y, w, h,
        hiddenOwner, nullptr, hInst, nullptr);
    if (g_bpOverlayHwnd) {
        // 跨线程窗口必须配合 WS_EX_LAYERED + LWA_ALPHA=255 才能触发 Windows 内核级鼠标穿透（同时保持全不透明兼容 Flip Model）
        SetLayeredWindowAttributes(g_bpOverlayHwnd, 0, 255, LWA_ALPHA);
    }
    if (g_bpOverlayReadyEv) SetEvent(g_bpOverlayReadyEv);
    if (!g_bpOverlayHwnd) {
        if (hiddenOwner && IsWindow(hiddenOwner)) DestroyWindow(hiddenOwner);
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_bpOverlayHwnd = nullptr;
    if (hiddenOwner && IsWindow(hiddenOwner)) DestroyWindow(hiddenOwner);
    return 0;
}

static bool BformOverlayEnsureWindow() {
    if (g_bpOverlayHwnd && IsWindow(g_bpOverlayHwnd)) return true;
    if (!g_bpOverlayReadyEv) g_bpOverlayReadyEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    else ResetEvent(g_bpOverlayReadyEv);
    g_bpOverlayThread = CreateThread(nullptr, 0, BformOverlayThreadProc, nullptr, 0, nullptr);
    if (!g_bpOverlayThread) return false;
    WaitForSingleObject(g_bpOverlayReadyEv, 3000);
    return g_bpOverlayHwnd && IsWindow(g_bpOverlayHwnd);
}

static void BformOverlayDestroyWindow() {
    if (g_bpOverlayHwnd && IsWindow(g_bpOverlayHwnd)) {
        PostMessageW(g_bpOverlayHwnd, kBpMsgQuitOverlay, 0, 0);
    }
    if (g_bpOverlayThread) {
        WaitForSingleObject(g_bpOverlayThread, 2000);
        CloseHandle(g_bpOverlayThread);
        g_bpOverlayThread = nullptr;
    }
    if (g_bpOverlayReadyEv) {
        CloseHandle(g_bpOverlayReadyEv);
        g_bpOverlayReadyEv = nullptr;
    }
    AcquireSRWLockExclusive(&g_bpOverlayStateLock);
    g_bpOverlayHwnd = nullptr;
    g_bpOverlayX = 0; g_bpOverlayY = 0;
    g_bpOverlayVisActual = false;
    g_bpOverlayTopmostActual = true;
    ReleaseSRWLockExclusive(&g_bpOverlayStateLock);
}

static bool BformPresentObjectsReady() {
    return g_bpReady && (g_bpUseHwndOverlay ? (g_bpOverlayHwnd != nullptr) : (g_bpVisual && g_bpDcomp));
}
// The creation bit is immutable across ResizeBuffers, even after a runtime
// falls back to an unflagged Present. Only the worker swap chain uses it.
static UINT g_bpResizeFlags = 0;
static bool g_bpAllowTearing = false;

template<class Submit>
static HRESULT BformSubmitFlip(UINT flags, Submit submit) {
    if (!g_bpAllowTearing) return submit(flags);
    const HRESULT hr = submit(flags | DXGI_PRESENT_ALLOW_TEARING);
    if (hr != DXGI_ERROR_INVALID_CALL && hr != DXGI_ERROR_UNSUPPORTED && hr != E_INVALIDARG)
        return hr;
    // Never retry a busy, occluded or lost device. The invalid flag was rejected.
    g_bpAllowTearing = false;
    Log("BFORM-P: tearing rejected hr=0x%08X, retrying without flag", unsigned(hr));
    return submit(flags);
}
static ComPtr<ID3D12CommandQueue>  g_bpQ;
static TwoRadeonXeFg::OfficialSwapChain g_xefgSc;
static bool BformCurrentDepInv() {
    const int depthMode = g_nrDepthMode.load(std::memory_order_relaxed);
    return (depthMode == 0) ? g_depthInverted.load(std::memory_order_relaxed) : (depthMode == 2);
}
static void BformXeFgShutdown() { g_xefgSc.Shutdown(g_worker.dev.Get()); }
static void BformSyncXeFgUiMode(int hudMode) {
    g_xefgSc.SetPreferredUiMode(hudMode != 0
        ? XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS
        : XEFG_SWAPCHAIN_UI_MODE_AUTO);
}
static constexpr int kBpRingSlots = 8;
static ComPtr<ID3D12CommandAllocator> g_bpAl[kBpRingSlots];
static int g_bpAi = 0;
static UINT64 g_bpAlFv[kBpRingSlots] = {};
static ComPtr<ID3D12GraphicsCommandList> g_bpCl[kBpRingSlots];
static UINT   g_bpBufCount = 2;
static DXGI_COLOR_SPACE_TYPE g_bpColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
static UINT   g_bpCnt = 0;
static ComPtr<IDCompositionScaleTransform> g_bpScale;   // 覆盖层缩放（跟随窗口客户区）
// 出画节奏统计（判断"卡卡的"是不是因为出画间隔不匀）
static double g_bpT0 = 0;
static double g_bpSumMs = 0, g_bpMinMs = 1e9, g_bpMaxMs = 0;
static int    g_bpShort = 0, g_bpLong = 0;   // <8ms（一刷新内出两帧）/ >25ms（漏帧）

// 覆盖层可见性跟随 B 状态：就绪后显示 B 输出；关闭或切直通时把 DComp 视觉清空，避免冻结画面遮挡游戏原生帧。
// ★ v4 P17：函数签名不变，内部改成 desired/applied 状态机（原 static cur 缓存并入
//   g_overlayDesired / g_overlayApplied）。好处：Commit 失败时 applied 不更新，
//   下一次调用自动重试（设计 §11 B8：旧的"初始化/Commit 失败不重试"被解掉）。
static void BformPresentShow(bool show) {
    if (!show) {
        // 任何路径主动卸载覆盖层时，同步清掉本代"已显示过"标记，防止 UiPrimeStep 因 shown==epoch 永久锁死无法自动恢复
        InterlockedExchange(&g_ovGateShownEpoch, -1);
    }
    InterlockedExchange(&g_overlayDesired, show ? 1 : 0);
    ApplyOverlay();
}

static bool BformDrainPresentForResize() {
    // Copy completion precedes Present. Fence the actual flip as well
    // before DXGI releases back buffers. No added wait on normal frames.
    if (!g_bpSc) return WaitFenceBounded(g_bpFe.Get(), g_bpFv, kWorkerWaitMs);
    if (!g_bpQ || !g_bpFe || g_bpSyncBroken) return false;
    const UINT64 value = g_bpFv + 1;
    const HRESULT hr = g_bpQ->Signal(g_bpFe.Get(), value);
    if (FAILED(hr)) {
        LogError("BFORM-P: post-Present signal failed 0x%08X", unsigned(hr));
        return false;
    }
    g_bpFv = value;
    if (WaitFenceBounded(g_bpFe.Get(), value, kWorkerWaitMs)) return true;
    LogError("BFORM-P: post-Present drain failed, keeping existing buffers");
    return false;
}

static bool BformResetWorkerResources() {
    BformBpThreadStop();
    if (g_bpSyncBroken || !WaitFenceBounded(g_worker.fe.Get(), g_worker.fv, kWorkerWaitMs) ||
        !BformDrainPresentForResize()) {
        LogError("B resource reset blocked: worker fence=%llu, present fence=%llu",
                 (unsigned long long)g_worker.fv, (unsigned long long)g_bpFv);
        BformPresentShow(false);
        return false;
    }
    InterlockedExchange(&g_overlayDesired, 0);
    AcquireSRWLockExclusive(&g_ovLock);
    if (g_bpOverlayHwnd && IsWindow(g_bpOverlayHwnd)) PostMessageW(g_bpOverlayHwnd, kBpMsgUpdateOverlay, 0, 0);
    if (g_bpVisual) g_bpVisual->SetContent(nullptr);
    if (g_bpDcomp) g_bpDcomp->Commit();
    InterlockedExchange(&g_overlayApplied, 0);
    g_bpReady = false; g_bpFailed = false; g_bpSyncBroken = false;
    g_bpScale.Reset(); g_bpVisual.Reset(); g_bpTarget.Reset(); g_bpDcomp.Reset();
    g_bpSc.Reset();
    BformXeFgShutdown();
    g_bpQ.Reset();
    BformOverlayDestroyWindow();
    g_xefgInitAttempted = false;
    g_bpResizeFlags = 0; g_bpAllowTearing = false;
    for (int i = 0; i < kBpRingSlots; ++i) { g_bpAl[i].Reset(); g_bpCl[i].Reset(); g_bpAlFv[i] = 0; }
    g_bpFe.Reset();
    ReleaseSRWLockExclusive(&g_ovLock);
    g_bHudOverlay.Reset();
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    VkStandaloneMenuResetB();
    g_vkBMenuFence = 0;
    g_vkBLastPresentedGate = 0;
    g_vkBLastPresentedModeEpoch = -1;
    g_vkBLastFreshPresent.store(0, std::memory_order_release);
    g_vkBPresentRetryAfter = 0;
    g_vkBNextPresentSample = 0;
    g_vkBLastOccludedPresentCount.reset();
    g_vkBComposeFence.store(0, std::memory_order_release);
#endif
    g_bpFv = 0; g_bpAi = 0; g_bpBufCount = 3;
    g_bpFmt = DXGI_FORMAT_UNKNOWN;
    g_bOutHdrMode.store(0, std::memory_order_relaxed);
    g_bTexReady = false; g_bTexC.Reset(); g_bTexHudless.Reset();
    for (int i = 0; i < kBCompSlots; ++i) { g_bTexM[i].Reset(); g_bTexD[i].Reset(); }
    g_bDsReady = false; g_bDs1080.Reset(); g_bDs1080Pq.Reset();
    g_bCompReady = false;
    for (int i = 0; i < kBCompSlots; ++i) {
        g_bComp[i].Reset(); g_bCompWithHud[i].Reset(); g_bCompStamp[i] = {}; g_bUp4k[i].Reset();
        g_bSlotPin[i].store(0, std::memory_order_relaxed);
    }
    g_hudFixEngine.Shutdown();
    g_bState.Reset(); g_bCompFailNgx = false;
    g_bBlackRestore.blockMean.Reset(); g_bBlackRestoreBindings = {};
    g_bUpReady = false;
    Log("BFORM-HDR: B 侧资源已安全释放，等待按新 HDR 模式重建");
    return true;
}

static bool BformPresentInit() {
    if (g_bpReady) return true;
    if (g_bpFailed) return false;
    if (!g_worker.dev || !g_outW || !g_outH) { return false; }
    if (!ResolveGameHwnd()) { static int n = 0; if ((n++ % 300) == 0) Log("BFORM-P: 还没定位到游戏主窗口，稍后重试（无需开菜单）"); return false; }

    // 用 B 的适配器（优先从 System32\dxgi.dll 创建工厂，避免被宿主包装成 WrappedIDXGISwapChain4）
    LUID luid = g_worker.dev->GetAdapterLuid();
    ComPtr<IDXGIFactory4> fac4;
    {
        using PFN_CreateFac1 = HRESULT(WINAPI*)(REFIID, void**);
        PFN_CreateFac1 pCreateFac1 = nullptr;
        wchar_t sysDxgi[MAX_PATH] = {};
        if (GetSystemDirectoryW(sysDxgi, MAX_PATH)) {
            wcscat_s(sysDxgi, L"\\dxgi.dll");
            if (HMODULE sysMod = GetModuleHandleW(sysDxgi))
                pCreateFac1 = reinterpret_cast<PFN_CreateFac1>(GetProcAddress(sysMod, "CreateDXGIFactory1"));
        }
        const HRESULT hrFac = pCreateFac1 ? pCreateFac1(IID_PPV_ARGS(&fac4)) : CreateDXGIFactory1(IID_PPV_ARGS(&fac4));
        if (FAILED(hrFac)) { Log("BFORM-P: 工厂失败 0x%08X", (unsigned)hrFac); g_bpFailed = true; return false; }
    }
    ComPtr<IDXGIAdapter1> ad;
    if (FAILED(fac4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&ad))) || !ad) {
        Log("BFORM-P: 按 LUID 找不到 B 适配器"); g_bpFailed = true; return false;
    }

    // 自己的 DIRECT 队列（Present 必须在建链的那条队列上）；按 Intel XeSS-FG 官方指南优先使用 HIGH 优先级
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(g_worker.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_bpQ)))) {
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(g_worker.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_bpQ)))) { Log("BFORM-P: 建队列失败"); g_bpFailed = true; return false; }
    }
    Log("BFORM-P: 呈交队列优先级=%s", (qd.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH) ? "HIGH" : "NORMAL");
    for (int i = 0; i < kBpRingSlots; ++i) {
        if (FAILED(g_worker.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_bpAl[i])))) { g_bpFailed = true; return false; }
        if (FAILED(g_worker.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_bpAl[i].Get(), nullptr, IID_PPV_ARGS(&g_bpCl[i])))) { g_bpFailed = true; return false; }
        if (FAILED(g_bpCl[i]->Close())) { g_bpFailed = true; return false; }
        g_bpAlFv[i] = 0;
    }
    if (FAILED(g_worker.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_bpFe)))) { g_bpFailed = true; return false; }

    // 可选外部覆盖文件 xess_proxy.xefg.txt（便于探针或高级用户指定初始倍率 2..6）
    {
        static bool xefgFileChecked = false;
        if (!xefgFileChecked) {
            xefgFileChecked = true;
            std::string fp = ModuleDir() + "xess_proxy.xefg.txt";
            FILE* f = nullptr;
            if (fopen_s(&f, fp.c_str(), "r") == 0 && f) {
                int mv = 0;
                if (fscanf_s(f, "%d", &mv) == 1) {
                    const int norm = BformNormalizeXeFgMult(mv);
                    g_xefgMult.store(norm, std::memory_order_relaxed);
                    NrR3::log("xefg.request mult=%d",int(g_xefgMult.load()));
                    Log("XeFG: 从 xess_proxy.xefg.txt 载入初始倍率 %d", norm);
                }
                fclose(f);
            }
        }
    }

    // 1x 与多倍统一默认使用 HwndOverlay（独立覆盖窗口交换链）；支持通过环境变量 NR_PRESENT_MODE=dcomp 或同目录 xess_proxy.present_mode.txt 切回 DComp
    g_bpUseHwndOverlay = true;
    {
        wchar_t modeEnv[32] = {};
        if (GetEnvironmentVariableW(L"NR_PRESENT_MODE", modeEnv, 32) > 0) {
            if (_wcsicmp(modeEnv, L"hwnd") == 0 || _wcsicmp(modeEnv, L"overlay") == 0 || _wcsicmp(modeEnv, L"1") == 0)
                g_bpUseHwndOverlay = true;
            else if (_wcsicmp(modeEnv, L"dcomp") == 0 || _wcsicmp(modeEnv, L"0") == 0)
                g_bpUseHwndOverlay = false;
        } else {
            const std::string paths[2] = {
                ModuleDir() + "xess_proxy.present_mode.txt",
                ModuleDir() + "..\\xess_proxy.present_mode.txt"
            };
            for (const auto& fp : paths) {
                FILE* f = nullptr;
                if (fopen_s(&f, fp.c_str(), "r") == 0 && f) {
                    char buf[64] = {};
                    if (fgets(buf, sizeof(buf), f)) {
                        for (char& c : buf) if (c == '\r' || c == '\n' || c == ' ' || c == '\t') c = '\0';
                        if (_stricmp(buf, "hwnd") == 0 || _stricmp(buf, "overlay") == 0 || _stricmp(buf, "1") == 0) {
                            g_bpUseHwndOverlay = true;
                            Log("BFORM-P: 从 %s 载入呈现模式=HwndOverlay", fp.c_str());
                        } else if (_stricmp(buf, "dcomp") == 0 || _stricmp(buf, "0") == 0) {
                            g_bpUseHwndOverlay = false;
                            Log("BFORM-P: 从 %s 载入呈现模式=DComp", fp.c_str());
                        }
                    }
                    fclose(f);
                    break;
                }
            }
        }
    }
    const int initMult = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
    // 官方 xefgSwapChain 需要真实 HWND 窗口交换链（不支持 DComp 合成交换链）
    if (initMult >= 2) {
        g_bpUseHwndOverlay = true;
    }
    if (g_bpUseHwndOverlay) {
        if (!BformOverlayEnsureWindow()) {
            Log("BFORM-P: 独立覆盖窗口创建失败，回退 DComp");
            g_bpUseHwndOverlay = false;
        }
    }

    // 合成/覆盖交换链：按当前 HDR 形态匹配（HDR10 PQ 优先 R10G10B10A2+G2084_P2020；scRGB 优先 FP16+G10_P709），1x 与多倍统一三缓冲
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = g_outW; sd.Height = g_outH;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3u;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = g_bpUseHwndOverlay ? DXGI_ALPHA_MODE_UNSPECIFIED : DXGI_ALPHA_MODE_IGNORE;

    ComPtr<IDXGIFactory5> fac5;
    BOOL tearing = FALSE;
    const bool supportsTearing = SUCCEEDED(fac4.As(&fac5)) && fac5 &&
        SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing;

    auto createSwap = [&](DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE cs, UINT flags) -> bool {
        sd.Flags = flags;
        sd.Format = fmt;
        ComPtr<IDXGISwapChain3> sc3;
        bool unwrappedOk = false;
        const DXGI_SWAP_EFFECT effects[2] = {
            DXGI_SWAP_EFFECT_FLIP_DISCARD,
            DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
        };
        if (g_bpUseHwndOverlay && initMult >= 2 && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT) {
            g_xefgSc.SetLogger([](const char* msg) { Log("%s", msg); });
            g_xefgInitAttempted = true;
            UINT fgResizeFlags = 0, fgBufCount = 3;
            if (g_xefgSc.Init(g_worker.dev.Get(), g_bpQ.Get(), fac4.Get(), g_bpOverlayHwnd,
                              g_outW, g_outH, fmt, cs, flags != 0, BformCurrentDepInv(),
                              NrBackend::nvidia(), sc3, fgResizeFlags, fgBufCount) && sc3) {
                fac4->MakeWindowAssociation(g_bpOverlayHwnd, DXGI_MWA_NO_ALT_ENTER);
                g_bpResizeFlags = fgResizeFlags;
                g_bpAllowTearing = (fgResizeFlags != 0);
                g_bpSc = sc3;
                g_bpBufCount = fgBufCount;
                g_bpColorSpace = cs;
                Log("BFORM-P: 官方 XeFG 独立覆盖窗口交换链就绪 (%ux%u fmt=%d buf=%u tearing=%d)",
                    g_outW, g_outH, (int)fmt, fgBufCount, (int)g_bpAllowTearing);
                return true;
            }
            Log("BFORM-P: 官方 XeFG 交换链初始化未成功，回退普通 HwndOverlay 1x 直出");
        }
        if (g_bpUseHwndOverlay) {
            for (int ei = 0; ei < 2 && !sc3; ++ei) {
                sd.SwapEffect = effects[ei];
                {
                    // 先用 64x64 创建再 ResizeBuffers，绕过 OptiScaler 对大尺寸交换链的 WrappedIDXGISwapChain4 包装
                    DXGI_SWAP_CHAIN_DESC1 sdSmall = sd;
                    sdSmall.Width = 64;
                    sdSmall.Height = 64;
                    ComPtr<IDXGISwapChain1> sc1;
                    HRESULT hrSmall = fac4->CreateSwapChainForHwnd(g_bpQ.Get(), g_bpOverlayHwnd, &sdSmall, nullptr, nullptr, &sc1);
                    if (SUCCEEDED(hrSmall) && sc1 && SUCCEEDED(sc1.As(&sc3)) && sc3) {
                        HRESULT hrRes = sc3->ResizeBuffers(sd.BufferCount, g_outW, g_outH, fmt, sd.Flags);
                        if (SUCCEEDED(hrRes)) {
                            unwrappedOk = true;
                            fac4->MakeWindowAssociation(g_bpOverlayHwnd, DXGI_MWA_NO_ALT_ENTER);
                            Log("BFORM-P: 独立覆盖窗口交换链绕过包装创建 (64x64->%ux%u fmt=%d buf=%u flags=0x%X %s)",
                                g_outW, g_outH, (int)fmt, sd.BufferCount, flags,
                                (sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL");
                        } else {
                            sc3.Reset();
                        }
                    }
                }
                if (!sc3) {
                    ComPtr<IDXGISwapChain1> sc1;
                    HRESULT hr = fac4->CreateSwapChainForHwnd(g_bpQ.Get(), g_bpOverlayHwnd, &sd, nullptr, nullptr, &sc1);
                    if (SUCCEEDED(hr) && sc1 && SUCCEEDED(sc1.As(&sc3)) && sc3) {
                        fac4->MakeWindowAssociation(g_bpOverlayHwnd, DXGI_MWA_NO_ALT_ENTER);
                        Log("BFORM-P: 独立覆盖窗口交换链直接创建 (%ux%u fmt=%d buf=%u flags=0x%X %s)",
                            g_outW, g_outH, (int)fmt, sd.BufferCount, flags,
                            (sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL");
                    } else if (ei == 1) {
                        Log("BFORM-P: CreateSwapChainForHwnd 失败 fmt=%d flags=0x%X hr=0x%08X", (int)fmt, flags, (unsigned)hr);
                        return false;
                    }
                }
            }
        } else {
            for (int ei = 0; ei < (flags ? 1 : 2) && !sc3; ++ei) {
                sd.SwapEffect = flags ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL : effects[ei];
                {
                    DXGI_SWAP_CHAIN_DESC1 sdSmall = sd;
                    sdSmall.Width = 64;
                    sdSmall.Height = 64;
                    ComPtr<IDXGISwapChain1> sc1;
                    HRESULT hrSmall = fac4->CreateSwapChainForComposition(g_bpQ.Get(), &sdSmall, nullptr, &sc1);
                    if (SUCCEEDED(hrSmall) && sc1 && SUCCEEDED(sc1.As(&sc3)) && sc3) {
                        HRESULT hrRes = sc3->ResizeBuffers(sd.BufferCount, g_outW, g_outH, fmt, sd.Flags);
                        if (SUCCEEDED(hrRes)) {
                            unwrappedOk = true;
                            Log("BFORM-P: 合成交换链绕过包装创建 (64x64->%ux%u fmt=%d buf=%u %s)",
                                g_outW, g_outH, (int)fmt, sd.BufferCount,
                                (sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL");
                        } else {
                            sc3.Reset();
                        }
                    }
                }
                if (!sc3) {
                    ComPtr<IDXGISwapChain1> sc1;
                    HRESULT hr = fac4->CreateSwapChainForComposition(g_bpQ.Get(), &sd, nullptr, &sc1);
                    if (SUCCEEDED(hr) && sc1 && SUCCEEDED(sc1.As(&sc3)) && sc3) {
                        Log("BFORM-P: 合成交换链直接创建 (%ux%u fmt=%d buf=%u %s)",
                            g_outW, g_outH, (int)fmt, sd.BufferCount,
                            (sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL");
                    } else if (ei == 1) {
                        Log("BFORM-P: CreateSwapChainForComposition 失败 fmt=%d hr=0x%08X", (int)fmt, (unsigned)hr);
                        return false;
                    }
                }
            }
        }
        if (!sc3) return false;
        (void)unwrappedOk;
        if (fmt != DXGI_FORMAT_B8G8R8A8_UNORM) {
            UINT sup = 0;
            HRESULT hrSup = sc3->CheckColorSpaceSupport(cs, &sup);
            if (FAILED(hrSup) || !(sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) {
                Log("BFORM-P: CheckColorSpaceSupport 提示未完整声明 fmt=%d cs=%d (hr=0x%08X sup=0x%X)，仍尝试 SetColorSpace1",
                    (int)fmt, (int)cs, (unsigned)hrSup, sup);
            }
            HRESULT hrCs = sc3->SetColorSpace1(cs);
            if (FAILED(hrCs)) {
                Log("BFORM-P: SetColorSpace1 失败 fmt=%d cs=%d hr=0x%08X", (int)fmt, (int)cs, (unsigned)hrCs);
                return false;
            }
        } else {
            sc3->SetColorSpace1(cs);
        }
        DXGI_SWAP_CHAIN_DESC1 actual{};
        if (FAILED(sc3->GetDesc1(&actual)) ||
            (actual.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != flags) return false;
        g_bpResizeFlags = flags;
        g_bpAllowTearing = flags != 0;
        g_bpSc = sc3;
        Log("BFORM-P: Fix3 mode=%s sc=%p hwnd=%p tearingSupport=%d chainFlags=0x%X presentTearing=%d effect=%u",
            g_bpUseHwndOverlay ? "HwndOverlay" : "DComp",
            g_bpSc.Get(), g_bpOverlayHwnd, int(supportsTearing), flags, int(g_bpAllowTearing), unsigned(actual.SwapEffect));
        g_bpBufCount = sd.BufferCount;
        g_bpColorSpace = cs;
        return true;
    };

    auto trySwap = [&](DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE cs) {
        if (supportsTearing) {
            if (createSwap(fmt, cs, DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) return true;
            Log("BFORM-P: retry composition without tearing, fmt=%u", unsigned(fmt));
        }
        return createSwap(fmt, cs, 0u);
    };

    int outHdrMode = 0;
    const char* chainKindName = g_bpUseHwndOverlay ? "HwndOverlay 独立窗口交换链" : "DComp 合成交换链";
    if (g_bHdrMode == 2) {
        if (trySwap(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)) {
            outHdrMode = 2;
            Log("BFORM-P: %s启用 PQ HDR10 (R10G10B10A2 + G2084_P2020)", chainKindName);
        } else if (trySwap(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)) {
            outHdrMode = 1;
            Log("BFORM-P: %s回退 scRGB FP16 (G10_P709)", chainKindName);
        }
    } else if (g_bHdrMode == 1) {
        if (trySwap(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)) {
            outHdrMode = 1;
            Log("BFORM-P: %s启用 scRGB FP16 (G10_P709)", chainKindName);
        } else if (trySwap(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)) {
            outHdrMode = 2;
            Log("BFORM-P: %s回退 PQ HDR10 (R10G10B10A2 + G2084_P2020)", chainKindName);
        }
    }
    if (outHdrMode == 0) {
        if (!trySwap(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)) {
            Log("BFORM-P: 合成交换链失败（B 可能没有输出）"); g_bpFailed = true; return false;
        }
    }
    g_bpFmt = sd.Format;
    g_bOutHdrMode.store(outHdrMode, std::memory_order_relaxed);
    if (g_bCompReady && g_bComp[0] && g_bComp[0]->GetDesc().Format != BformCompFormat()) {
        g_bCompReady = false;
    }
    HRESULT hr = S_OK;

    if (g_bpUseHwndOverlay) {
        g_bpReady = true;
        Log("BFORM-P: 出画就绪 | %ux%u fmt=%d（HwndOverlay 独立覆盖窗口模式 hwnd=%p）",
            g_outW, g_outH, (int)g_bpFmt, g_bpOverlayHwnd);
        return true;
    }

    // DComp 设备（D3D12 设备不能当 IDXGIDevice，失败则用同卡 D3D11 设备）
    hr = DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&g_bpDcomp));
    if (FAILED(hr) || !g_bpDcomp) {
        ComPtr<ID3D11Device> d11; D3D_FEATURE_LEVEL fl{};
        HRESULT h2 = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                       nullptr, 0, D3D11_SDK_VERSION, &d11, &fl, nullptr);
        ComPtr<IDXGIDevice> dx;
        if (FAILED(h2) || !d11 || FAILED(d11.As(&dx)) || !dx) { Log("BFORM-P: D3D11 设备失败"); g_bpFailed = true; return false; }
        hr = DCompositionCreateDevice(dx.Get(), IID_PPV_ARGS(&g_bpDcomp));
        if (FAILED(hr) || !g_bpDcomp) { Log("BFORM-P: DComp 失败 0x%08X", (unsigned)hr); g_bpFailed = true; return false; }
    }
    hr = g_bpDcomp->CreateTargetForHwnd(g_gameHwnd, TRUE, &g_bpTarget);
    if (FAILED(hr) || !g_bpTarget) { Log("BFORM-P: CreateTargetForHwnd 失败 0x%08X", (unsigned)hr); g_bpFailed = true; return false; }
    hr = g_bpDcomp->CreateVisual(&g_bpVisual);
    if (FAILED(hr) || !g_bpVisual) { Log("BFORM-P: CreateVisual 失败 0x%08X", (unsigned)hr); g_bpFailed = true; return false; }
    // ★ step1：Init 只建对象，不把交换链挂上视觉。覆盖层显示只许 ApplyOverlay/Show 路径完成。
    //   账本保持 applied=0、desired=0，与"内容未挂上"一致（不要在这里把 applied 写成 1）。
    g_bpVisual->SetContent(nullptr);
    {
        // 覆盖层缩放 = 客户区 / B 出画尺寸。
        // ★ 现在可能在"进游戏之前"就初始化（不再等菜单），窗口之后还可能改分辨率/窗口模式
        //   → 缩放要能跟着改，见 BformPresentRetarget()
        RECT cr{}; GetClientRect(g_gameHwnd, &cr);
        UINT cw = (UINT)(cr.right - cr.left), chh = (UINT)(cr.bottom - cr.top);
        g_bpCw = cw; g_bpCh = chh;
        if (SUCCEEDED(g_bpDcomp->CreateScaleTransform(&g_bpScale)) && g_bpScale) {
            g_bpScale->SetScaleX(cw ? (float)cw / (float)g_outW : 1.0f);
            g_bpScale->SetScaleY(chh ? (float)chh / (float)g_outH : 1.0f);
            g_bpVisual->SetTransform(g_bpScale.Get());
        }
    }
    hr = g_bpTarget->SetRoot(g_bpVisual.Get());
    if (FAILED(hr)) { Log("BFORM-P: SetRoot 失败 0x%08X", (unsigned)hr); g_bpFailed = true; return false; }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    // Register the empty target with DWM before the first occlusion-sensitive
    // Present1. The swapchain content is attached only after a fresh present.
    hr = g_bpDcomp->Commit();
    if (FAILED(hr)) { Log("VK-B: empty DComp target commit failed hr=0x%08lx", (unsigned long)hr); g_bpFailed = true; return false; }
#else
    // 内容尚未挂上，显示交由 ApplyOverlay 统一触发。
#endif

    g_bpReady = true;
    Log("BFORM-P: 出画就绪 | %ux%u fmt=%d（B 用自己的交换链贴到游戏窗口）", g_outW, g_outH, (int)g_bpFmt);
    return true;
}

// 窗口客户区变了（改分辨率 / 切窗口模式 / 早点初始化时窗口还没定尺寸）→ 跟上缩放/窗口位置
static void BformPresentRetarget() {
    if (!g_bpReady || !g_gameHwnd) return;
    if (g_bpUseHwndOverlay) {
        if (!g_bpOverlayHwnd || !IsWindow(g_bpOverlayHwnd)) return;
        AcquireSRWLockExclusive(&g_bpOverlayStateLock);
        const bool wantVisible = (InterlockedCompareExchange(&g_overlayApplied, 0, 0) == 1) && BformGameWindowAllowsOverlay();
        const bool wantTopmost = BformGameWindowIsFocused();
        RECT r{};
        const bool rectOk = BformGetGameClientScreenRect(r);
        bool moved = false;
        if (rectOk) {
            const int x = r.left, y = r.top;
            const UINT cw = (UINT)(r.right - r.left), chh = (UINT)(r.bottom - r.top);
            if (x != g_bpOverlayX || y != g_bpOverlayY || cw != g_bpCw || chh != g_bpCh) {
                g_bpOverlayX = x; g_bpOverlayY = y; g_bpCw = cw; g_bpCh = chh;
                moved = true;
                Log("BFORM-P: 窗口客户区变为 (%d,%d) %ux%u → 更新独立覆盖窗口位置", x, y, cw, chh);
            }
        }
        if (wantVisible != g_bpOverlayVisActual || (wantVisible && (moved || wantTopmost != g_bpOverlayTopmostActual))) {
            g_bpOverlayVisActual = wantVisible;
            g_bpOverlayTopmostActual = wantTopmost;
            PostMessageW(g_bpOverlayHwnd, kBpMsgUpdateOverlay, wantVisible ? 1 : 0, wantTopmost ? 1 : 0);
        }
        ReleaseSRWLockExclusive(&g_bpOverlayStateLock);
        return;
    }
    if (!g_bpScale || !g_bpDcomp) return;
    RECT cr{}; if (!GetClientRect(g_gameHwnd, &cr)) return;
    UINT cw = (UINT)(cr.right - cr.left), chh = (UINT)(cr.bottom - cr.top);
    if (!cw || !chh || (cw == g_bpCw && chh == g_bpCh)) return;
    g_bpCw = cw; g_bpCh = chh;
    const float sx = (float)cw / (float)g_outW, sy = (float)chh / (float)g_outH;
    g_bpScale->SetScaleX(sx);
    g_bpScale->SetScaleY(sy);
    // Commit 放进 g_ovLock（调用方 BformPresentFrame 不持有该锁，不会自锁）。
    AcquireSRWLockExclusive(&g_ovLock);
    g_bpDcomp->Commit();
    ReleaseSRWLockExclusive(&g_ovLock);
    Log("BFORM-P: 窗口客户区变为 %ux%u → 覆盖层缩放 %.3fx%.3f", cw, chh, sx, sy);
}

static void BformReportPresentFailure(const char* stage, HRESULT hr) {
    const HRESULT removed = g_worker.dev ? g_worker.dev->GetDeviceRemovedReason() : S_OK;
    const bool lost = HrIsDeviceLost(hr) || FAILED(removed);
    const ULONGLONG now = GetTickCount64();
    static ULONGLONG lastLog = 0;
    if (lost || !lastLog || now - lastLog >= 1000) {
        lastLog = now;
        const LUID adapter = g_worker.dev ? g_worker.dev->GetAdapterLuid() : LUID{};
        LogError("B output %s: hr=0x%08lX removed=0x%08lX adapter=%08lx:%08lx worker=%llu present=%llu",
                 stage, (unsigned long)hr, (unsigned long)removed,
                 (unsigned long)adapter.HighPart, (unsigned long)adapter.LowPart,
                 (unsigned long long)g_worker.fv, (unsigned long long)g_bpFv);
    }
    if (!g_bOutputBypassed.exchange(true, std::memory_order_acq_rel)) {
        OverlayGateCancel("B present failure");
        InterlockedExchange(&g_ovGateShownEpoch, -1);
    }
    BformPresentShow(false);
    if (lost) NrHardFail(stage);
}

static std::atomic<uint32_t> g_bpStatPresSkip{0};

struct BformXeFgTagInfo {
    bool enabled = false;
    bool resetHistory = false;
    uint64_t realFrameId = 0;
    int64_t srcArrivalQpc = 0;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* mv = nullptr;
    ID3D12Resource* gameHudless = nullptr;
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    int64_t presentStartQpc = 0;
    float outMedianMs = 16.667f;
    uint32_t outFramesPresented = 1;
    int32_t outFgResult = 0;
};

// The present queue waits for the composition fence before reading the texture.
static bool BformPresentTexture(ID3D12Resource* src, D3D12_RESOURCE_STATES srcState,
                                UINT64 waitWorkerFv, int slot, bool keepalive,
                                UINT64* outPresentFv = nullptr,
                                BformXeFgTagInfo* fgTag = nullptr
#ifdef TWO_RADEON_NR_VULKAN_WORKER
                                , const VulkanXeFgTrace::Output* trace = nullptr
#endif
                                ) {
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    const UINT64 presentGate = g_vkBPresentGate.load(std::memory_order_acquire);
    const LONG modeEpoch = (slot >= 0 && slot < kBCompSlots) ? g_bCompStamp[slot].modeEpoch : InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    const auto presentCurrent = [&] {
        return (presentGate & 1u) && presentGate == g_vkBPresentGate.load(std::memory_order_acquire) &&
               g_vkBVisible.load(std::memory_order_acquire) &&
               modeEpoch == InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    };
    if (!presentCurrent()) {
        if (trace) trace->Mark("present_gate_closed");
        return false;
    }
    if (g_vkBLastPresentedGate != presentGate) ApplyOverlay();
    const ULONGLONG attemptAt = GetTickCount64();
    if (attemptAt < g_vkBPresentRetryAfter) {
        if (trace) trace->Mark("present_backoff_skip");
        return false;
    }
#endif
    if (!g_bpReady || g_bpSyncBroken || !src) return false;
    const bool officialFgOn = (fgTag && fgTag->enabled && g_xefgSc.IsReady() && g_xefgSc.IsEnabled());
    BformPresentRetarget();
    UINT bi = g_bpSc->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> bb;
    const HRESULT bufferHr = g_bpSc->GetBuffer(bi, IID_PPV_ARGS(&bb));
    if (FAILED(bufferHr) || !bb) {
        BformReportPresentFailure("GetBuffer", FAILED(bufferHr) ? bufferHr : E_FAIL);
        return false;
    }
    if (bb->GetDesc().Format != src->GetDesc().Format) {
        return false;
    }
    const UINT64 done = g_bpFe->GetCompletedValue();
    if (done == UINT64_MAX) {
        BformReportPresentFailure("present fence", DXGI_ERROR_DEVICE_REMOVED);
        return false;
    }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (attemptAt >= g_vkBNextPresentSample) {
        g_vkBNextPresentSample = attemptAt + 5000;
        DXGI_FRAME_STATISTICS stats{};
        const HRESULT statsHr = g_bpSc->GetFrameStatistics(&stats);
        Log("VK-B: output tick=%llu game_frame=%d compose=%llu worker_done=%llu copy=%llu/%llu "
            "accepted=%llu display_count=%u display_refresh=%u stats_hr=0x%08lx",
            attemptAt, g_tlFrame, (unsigned long long)waitWorkerFv, g_worker.fe->GetCompletedValue(), done, g_bpFv,
            g_vkBPresented.load(std::memory_order_relaxed), stats.PresentCount,
            stats.PresentRefreshCount, (unsigned long)statsHr);
    }
    if (g_menuOpen.load(std::memory_order_acquire) && g_vkBMenuFence > done) return false;
#endif
    int batch = -1;
    for (int k = 0; k < kBpRingSlots; ++k) {
        const int cand = (g_bpAi + 1 + k) % kBpRingSlots;
        if (g_bpAlFv[cand] <= done) { batch = cand; break; }
    }
    if (batch < 0) return false;  // all command allocators in flight
    ID3D12CommandAllocator* al = g_bpAl[batch].Get();
    ID3D12GraphicsCommandList* cl = g_bpCl[batch].Get();
    HRESULT commandHr = al->Reset();
    if (SUCCEEDED(commandHr)) commandHr = cl->Reset(al, nullptr);
    if (FAILED(commandHr)) {
        BformReportPresentFailure("reset present commands", commandHr);
        return false;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.pResource = src;
    b.Transition.StateBefore = srcState;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    b.Transition.pResource = bb.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    cl->ResourceBarrier(1, &b);
    cl->CopyResource(bb.Get(), src);
    b.Transition.pResource = src;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = srcState;
    cl->ResourceBarrier(1, &b);
    b.Transition.pResource = bb.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cl->ResourceBarrier(1, &b);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    // The shared menu texture and CPU descriptors belong to the previous menu draw until its fence completes.
    const bool menuDrawn = g_vkBMenuFence <= done && VkStandaloneMenuDrawB(cl, bb.Get());
    const bool hasUiOverlay = menuDrawn;
#else
    const int menuSlot = DrawDx12BformMenu(cl, bb.Get(), done);
    if (menuSlot == kDiscardMenuCommands) {
        cl->Close();
        return false;
    }
    const bool hasUiOverlay = (menuSlot >= 0);
#endif
    bool hudDrawn = false;
    if (BformShouldDrawHud()) {
        const TwoRadeonHud::HudPayload hudPayload = BformBuildHudPayload(true, g_bOutHdrMode.load(std::memory_order_relaxed));
        hudDrawn = g_bHudOverlay.Draw(g_worker.dev.Get(), cl, bb.Get(), D3D12_RESOURCE_STATE_COMMON, batch, hudPayload);
    }
    commandHr = cl->Close();
    if (FAILED(commandHr)) {
        BformReportPresentFailure("close present commands", commandHr);
        return false;
    }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (!presentCurrent()) return false;
#endif
    if (waitWorkerFv > 0) {
        const UINT64 wcomp = g_worker.fe->GetCompletedValue();
        const HRESULT waitHr = wcomp == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : g_bpQ->Wait(g_worker.fe.Get(), waitWorkerFv);
        BtTrace("PRESENT_WAIT", g_tlFrame, "present",
                "iter=%ld src=0x%llx wait_fence=0x%llx side=w wait_value=%llu wait_hr=0x%08lX sample=%llu sample_valid=%d slot=%d keepalive=%d",
                g_tlIter, BtPtr(src), BtPtr(g_worker.fe.Get()), (unsigned long long)waitWorkerFv,
                (unsigned long)waitHr, (unsigned long long)wcomp, wcomp != UINT64_MAX ? 1 : 0, slot, keepalive ? 1 : 0);
        if (FAILED(waitHr)) {
            BformReportPresentFailure("wait for composition", waitHr);
            return false;
        }
    }
    ID3D12CommandList* l[] = { cl };
    BtTrace("PRESENT_EXECUTE", g_tlFrame, "present",
            "iter=%ld src=0x%llx queue=0x%llx list=0x%llx present_fence=0x%llx side=w",
            g_tlIter, BtPtr(src), BtPtr(g_bpQ.Get()), BtPtr(cl), BtPtr(g_bpFe.Get()));
    g_bpQ->ExecuteCommandLists(1, l);
    const UINT64 presentFv = g_bpFv + 1;
    const HRESULT sigHr = g_bpQ->Signal(g_bpFe.Get(), presentFv);
    BtTrace("PRESENT_SIGNAL", g_tlFrame, "present",
            "iter=%ld value=%llu hr=0x%08lX present_fence=0x%llx side=w",
            g_tlIter, (unsigned long long)presentFv, (unsigned long)sigHr, BtPtr(g_bpFe.Get()));
    if (FAILED(sigHr)) {
#ifndef TWO_RADEON_NR_VULKAN_WORKER
        if (menuSlot >= 0) SignalDx12BformMenu(menuSlot, UINT64_MAX);
#endif
        g_bpSyncBroken = true;
        BformReportPresentFailure("signal present copy", sigHr);
        NrHardFail("B1: present copy submitted without a fence");
        return false;
    }
    g_bpFv = presentFv;
    g_bpAi = batch;
    g_bpAlFv[batch] = presentFv;
    if (outPresentFv) *outPresentFv = presentFv;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (menuDrawn) g_vkBMenuFence = presentFv;
    if (trace) trace->Mark("copy_submitted", S_OK, presentFv);
#else
    if (menuSlot >= 0) SignalDx12BformMenu(menuSlot, presentFv);
#endif
    if (slot >= 0 && slot < kBCompSlots && presentFv > g_bCompStamp[slot].lastPresentFv) {
        g_bCompStamp[slot].lastPresentFv = presentFv;
    }
    PBZ_FRAME("prepare.begin");
    // Tag resources & XeLL markers for official xefgSwapChain right before Present
    if (g_xefgSc.IsReady()) {
        if (officialFgOn && fgTag && fgTag->depth && fgTag->mv) {
            const D3D12_RESOURCE_DESC dd = fgTag->depth->GetDesc();
            const D3D12_RESOURCE_DESC md = fgTag->mv->GetDesc();
            ID3D12Resource* hudless = fgTag->gameHudless
                ? fgTag->gameHudless
                : ((hasUiOverlay || hudDrawn) ? src : nullptr);
            g_xefgSc.PrepareFrame(fgTag->srcArrivalQpc, fgTag->resetHistory,
                                  fgTag->depth, (uint32_t)dd.Width, dd.Height, D3D12_RESOURCE_STATE_COMMON,
                                  fgTag->mv, (uint32_t)md.Width, md.Height, D3D12_RESOURCE_STATE_COMMON,
                                  hudless, srcState, nullptr, D3D12_RESOURCE_STATE_COMMON,
                                  fgTag->mvScaleX, fgTag->mvScaleY, fgTag->outMedianMs, fgTag->realFrameId);
        } else {
            float dummyMs = 16.667f;
            const int64_t qpc = (fgTag && fgTag->srcArrivalQpc > 0) ? fgTag->srcArrivalQpc : TwoRadeonXeFg::NowQpc();
            g_xefgSc.PrepareFrame(qpc, true, nullptr, 0, 0, D3D12_RESOURCE_STATE_COMMON,
                                  nullptr, 0, 0, D3D12_RESOURCE_STATE_COMMON,
                                  nullptr, srcState, nullptr, D3D12_RESOURCE_STATE_COMMON,
                                  1.0f, 1.0f, dummyMs);
        }
    }
    PBZ_FRAME("prepare.end active=%d",int(officialFgOn));
    if (officialFgOn) fgTag->presentStartQpc = TwoRadeonXeFg::NowQpc();
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    // The copy can already be in flight. Its fence still protects the source
    // even if focus changes or DXGI declines this presentation.
    if (!presentCurrent()) return false;
    DXGI_PRESENT_PARAMETERS parameters{};
    UINT beforePresent = g_vkBLastOccludedPresentCount.value_or(0);
    const bool attaching = !keepalive && g_vkBLastPresentedGate != presentGate;
    const bool counted = g_vkBLastOccludedPresentCount.has_value() ||
        (attaching && SUCCEEDED(g_bpSc->GetLastPresentCount(&beforePresent)));
    if (trace) trace->Mark("dxgi_begin", S_OK, presentFv);
    const ULONGLONG presentStart = GetTickCount64();
    const UINT vkPresFlags = officialFgOn ? 0u : DXGI_PRESENT_DO_NOT_WAIT;
    HRESULT hrPres = BformSubmitFlip(vkPresFlags,
        [&](UINT flags) { return officialFgOn ? g_bpSc->Present(0, flags) : g_bpSc->Present1(0, flags, &parameters); });
    const ULONGLONG presentMs = GetTickCount64() - presentStart;
    if (trace) trace->Mark("dxgi_end", hrPres, presentFv);
    if (presentMs >= 25 && !officialFgOn) Log("VK-B: Present1 took %llu ms (hr=0x%08lX)",
                                              (unsigned long long)presentMs, (unsigned long)hrPres);
    if (hrPres == DXGI_STATUS_OCCLUDED) {
        UINT afterPresent = 0;
        if (SUCCEEDED(g_bpSc->GetLastPresentCount(&afterPresent))) {
            g_vkBLastOccludedPresentCount = afterPresent;
            if (counted && afterPresent != beforePresent) {
                if (attaching) Log("VK-B: first frame queued while detached, present count=%u", afterPresent);
                hrPres = S_OK;
            }
        } else {
            g_vkBLastOccludedPresentCount.reset();
        }
    } else {
        g_vkBLastOccludedPresentCount.reset();
    }
    if (hrPres == DXGI_ERROR_WAS_STILL_DRAWING) {
        g_bpStatPresSkip.fetch_add(1, std::memory_order_relaxed);
        if (trace) trace->Mark("present_was_still_drawing", hrPres, presentFv);
        static unsigned busySkip = 0;
        if ((busySkip++ % 300) == 0) Log("VK-B: Present1 skipped (WAS_STILL_DRAWING)");
        return false;
    }
    if (hrPres == DXGI_STATUS_OCCLUDED) {
        g_vkBPresentRetryAfter = presentStart + presentMs + 16;
        if (trace) trace->Mark("present_backoff_begin", hrPres, presentFv);
        static unsigned deferred = 0;
        if ((deferred++ % 300) == 0) Log("VK-B: Present1 deferred (hr=0x%08lX)", (unsigned long)hrPres);
        return false;
    }
    if (hrPres == S_OK && !presentCurrent()) return false;
#else
    PBZ_FRAME("Present.begin");
    const HRESULT hrPres = BformSubmitFlip(0u, [](UINT flags) { return g_bpSc->Present(0, flags); });
    PBZ_FRAME("Present.end hr=%08X removed=%08X",unsigned(hrPres),unsigned(g_worker.dev->GetDeviceRemovedReason()));
    if (menuSlot >= 0 && hrPres == S_OK) g_dx12MenuFrameTick.store(GetTickCount64(), std::memory_order_relaxed);
    if (hrPres == DXGI_ERROR_WAS_STILL_DRAWING) {
        g_bpStatPresSkip.fetch_add(1, std::memory_order_relaxed);
        BtTrace("PRESENT_RETURN", g_tlFrame, "present", "iter=%ld hr=0x%08lX", g_tlIter, (unsigned long)hrPres);
        return false;
    }
#endif
    // Signal post-Present fence when official XeFG is active so slot reads inside xefgSwapChain stay fenced
    if (officialFgOn && hrPres == S_OK) {
        const UINT64 postFv = g_bpFv + 1;
        const HRESULT postHr = g_bpQ->Signal(g_bpFe.Get(), postFv);
        if (FAILED(postHr)) {
            // The pre-Present stamp cannot retire XeFG reads submitted by Present.
            g_bpSyncBroken = true;
            BformReportPresentFailure("signal after XeFG Present", postHr);
            NrHardFail("B1: XeFG Present submitted without a retirement fence");
            return false;
        }
        g_bpFv = postFv;
        g_bpAlFv[batch] = postFv;
        if (slot >= 0 && slot < kBCompSlots && postFv > g_bCompStamp[slot].lastPresentFv) {
            g_bCompStamp[slot].lastPresentFv = postFv;
        }
        if (outPresentFv) *outPresentFv = postFv;
    }
    uint32_t framesPresented = 1;
    int32_t fgResult = 0;
    if (g_xefgSc.IsReady() && hrPres == S_OK) {
        g_xefgSc.OnPostPresent(framesPresented, fgResult);
        if (fgTag) {
            fgTag->outFramesPresented = framesPresented;
            fgTag->outFgResult = fgResult;
        }
    }
    if (hrPres == S_OK && !keepalive) {
        g_bOutputBypassed.store(false, std::memory_order_release);
    }
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (hrPres == S_OK) {
        g_vkBPresented.fetch_add(1, std::memory_order_release);
        if (!keepalive) {
            g_vkBLastFreshPresent.store(presentStart + presentMs, std::memory_order_release);
            g_vkBLastPresentedGate = presentGate;
            g_vkBLastPresentedModeEpoch = modeEpoch;
            BformPresentShow(true);
        }
    }
#endif
    BtTrace("PRESENT_RETURN", g_tlFrame, "present", "iter=%ld hr=0x%08lX", g_tlIter, (unsigned long)hrPres);
    // ★ v4 P20（设计 §8.2）：Present 的设备级失败 → 统一走 NrHardFail（切 OFF + 清 C4 + 卸覆盖层）。
    //   本函数是【我们自己那条 B 出画交换链】的 Present：失败即说明出画链已断。
    //   但单次失败可能只是瞬时（窗口被遮/最小化），所以：设备失联立即硬错；普通失败连续 30 次才硬错。
    static LONG presFailRun = 0;
    if (FAILED(hrPres)) {
        const LONG run = InterlockedIncrement(&presFailRun);
        BformReportPresentFailure("Present", hrPres);
        if (HrIsDeviceLost(hrPres) || run >= 30) {
            InterlockedExchange(&presFailRun, 0);
            NrHardFail("Present failed (B)");
            return false;
        }
        if (run == 1 || (run % 10) == 0)
            LogError("B present 失败 hr=0x%08X（连续 %ld 次；连续 30 次才判硬错）", (unsigned)hrPres, (long)run);
    } else {
        InterlockedExchange(&presFailRun, 0);            // 成功：清零连续失败计数
        // 在 B 自己的出画链 Present 成功时通知单一显示闸门。
        if (hrPres == S_OK && !keepalive) OnBPresentSuccess();
    }

    if (hrPres != S_OK) return false;
    g_hudOutFps.TickN((int)(framesPresented >= 1 ? framesPresented : 1u));
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (trace) trace->Mark("output_counted", S_OK, presentFv);
#endif
    // 出画节奏统计
    {
        static LARGE_INTEGER fq{};
        if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        double t = (double)now.QuadPart * 1000.0 / (double)fq.QuadPart;
        if (g_bpT0 > 0) {
            double dt = t - g_bpT0;
            g_bpSumMs += dt;
            if (dt < g_bpMinMs) g_bpMinMs = dt;
            if (dt > g_bpMaxMs) g_bpMaxMs = dt;
            if (dt < 8.0)  ++g_bpShort;
            if (dt > 25.0) ++g_bpLong;
        }
        g_bpT0 = t;
    }
    if ((g_bpCnt++ % 300) == 0) {
        int n = 300;
        if (g_bpSumMs > 0)
            Log("BFORM-P: 产出 %u 实帧 | 间隔 均值%.2fms 最小%.2f 最大%.2f | 过短(<8ms) %d 次 过长(>25ms) %d 次（每300帧）",
                g_bpCnt, g_bpSumMs / n, g_bpMinMs, g_bpMaxMs, g_bpShort, g_bpLong);
        g_bpSumMs = 0; g_bpMinMs = 1e9; g_bpMaxMs = 0; g_bpShort = 0; g_bpLong = 0;
    }
    return hrPres == S_OK;
}

static bool BformPresentFrame(int slot, UINT64 composeFv, bool keepalive) {
    if (!g_bpReady || g_bpSyncBroken || slot < 0 || slot >= kBCompSlots) return false;
    const BCompStamp& stamp = g_bCompStamp[slot];
    if (!keepalive && (stamp.composeFv == 0 || stamp.composeFv != composeFv ||
        stamp.uiEpoch != BformUiEpoch() ||
        stamp.modeEpoch != InterlockedCompareExchange(&g_r28Epoch, 0, 0))) {
        return false;
    }
    ID3D12Resource* src = (stamp.hasGameHudless && g_bCompWithHud[slot])
        ? g_bCompWithHud[slot].Get()
        : BformPresentSrc(slot, stamp.direct4k);
    if (!src) return false;
    if (g_xefgSc.IsReady()) {
        g_xefgSc.ApplyRuntimeOptions(0, false);
    }
    const bool ok = BformPresentTexture(src, D3D12_RESOURCE_STATE_COMMON, composeFv, slot, keepalive);
    if (ok && !keepalive) {
        const INT64 endQpc = TwoRadeonXeFg::NowQpc();
        double cpuDeltaMs = 0.0;
        if (stamp.hudStartQpc > 0 && endQpc > stamp.hudStartQpc) {
            static LARGE_INTEGER fq{};
            if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
            if (fq.QuadPart > 0)
                cpuDeltaMs = (double)(endQpc - stamp.hudStartQpc) * 1000.0 / (double)fq.QuadPart;
        }
        // 1x 模式下 BformPresentTexture 是非阻塞 GPU 提交，需计入副卡 NR+合成真实耗时，避免低估，也不重复计入主卡渲染
        const double estAddedMs = (std::max)(cpuDeltaMs, (double)g_worker.lastMs + 2.0);
        g_hudAddLat.RecordMs(estAddedMs);
    }
    return ok;
}

static std::string BformExeDir() {
    char p[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(nullptr, p, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "";
    std::string s(p, n);
    size_t pos = s.find_last_of("\\/");
    return (pos == std::string::npos) ? "" : s.substr(0, pos + 1);
}

static TwoRadeonHud::HudPayload BformBuildHudPayload(bool bFormActive, int hdrMode,
                                                      UINT outWOverride, UINT outHOverride) {
    TwoRadeonHud::HudPayload p{};
    p.corner = std::clamp(g_hudCorner.load(std::memory_order_relaxed), 0, 3);
    p.scale  = std::clamp(g_hudScale.load(std::memory_order_relaxed), 0.6f, 2.0f);
    p.hdrMode = hdrMode;

    const bool detail = g_hudDetail.load(std::memory_order_relaxed);
    const int mult = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
    const double inFps  = g_hudInFps.Fps();
    const double outFps = bFormActive ? g_hudOutFps.Fps() : inFps;
    const double outMs  = bFormActive ? g_hudOutFps.FrameMs() : g_hudInFps.FrameMs();
    const double inMs   = (inFps > 0.5) ? (1000.0 / inFps) : g_hudInFps.FrameMs();
    const double addLat = bFormActive ? g_hudAddLat.Ms() : 0.0;


    const TwoRadeonXeFg::StatusCode fgSt = g_xefgSc.GetStatus();
    const bool fgActive = (bFormActive && mult >= 2 && fgSt == TwoRadeonXeFg::StatusCode::Active);
    bool estimatedWait = false;
    const double fgWait = fgActive ? g_hudFgWait.Ms(mult, estimatedWait) : 0.0;
    const double estPcl = (inMs > 0.1 ? inMs * 1.25 : 0.0) + addLat + fgWait;
    p.accentRgba = bFormActive ? (fgActive ? 0xFF5CE67Au : 0xFFE6C832u) : 0xFF8899AAu;

    auto addLine = [&](uint32_t col, const char* fmt, ...) {
        if (p.lineCount >= TwoRadeonHud::HudPayload::kMaxLines) return;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(p.lines[p.lineCount].text, sizeof(p.lines[p.lineCount].text), fmt, ap);
        va_end(ap);
        p.lines[p.lineCount].rgba = col;
        ++p.lineCount;
    };

    const bool warmupOnly = BformWarmupHudVisible();
    if (warmupOnly) {
        TwoRadeonNrBuildProgress snap{};
        {
            std::lock_guard<std::mutex> lk(g_warmupHudMutex);
            snap = g_warmupSnap;
        }
        const float frac = std::clamp(snap.progress, 0.0f, 1.0f);
        const int pct = std::clamp(int(frac * 100.0f + 0.5f), 0, 100);
        char bar[17]{};
        const int filled = std::clamp(int(frac * 16.0f + 0.5f), 0, 16);
        for (int i = 0; i < 16; ++i) bar[i] = (i < filled) ? '#' : '.';
        bar[16] = '\0';
        const char* netName = snap.network[0] ? snap.network : "the network";
        const char* phaseText = snap.phase[0] ? snap.phase : "starting";
        if (!g_hudOn.load(std::memory_order_relaxed)) {
            p.accentRgba = 0xFF40D8FFu; // warm amber/gold accent
            addLine(0xFF70E8FFu, "NR WARMUP %3d%% [%s]", pct, bar);
            addLine(0xFFE8F0F8u, "Model: %.48s", netName);
            addLine(0xFFD0DCE8u, "%.58s", phaseText);
            return p;
        }
        addLine(0xFF70E8FFu, "NR WARMUP %3d%% | %.36s", pct, phaseText);
    }

    const char* fgShort = "OFF";
    char fgTag[32] = "OFF";
    if (mult >= 2) {
        if (fgSt == TwoRadeonXeFg::StatusCode::Active) { snprintf(fgTag, sizeof(fgTag), "%dx", mult); fgShort = fgTag; }
        else if (fgSt == TwoRadeonXeFg::StatusCode::ScrgbGated) fgShort = "scRGB->1x";
        else if (fgSt == TwoRadeonXeFg::StatusCode::MissingDll) fgShort = "NoDLL";
        else { snprintf(fgTag, sizeof(fgTag), "%dx(Wait)", mult); fgShort = fgTag; }
    }

    const bool nrBypassNow = g_nrBypass.load(std::memory_order_relaxed);
    const int stackLayersNow = std::clamp(g_nrStackCount.load(std::memory_order_relaxed), 1, kMaxNrStackLayers);
    char nrTag[16] = "B";
    if (!bFormActive) snprintf(nrTag, sizeof(nrTag), "OFF");
    else if (nrBypassNow) snprintf(nrTag, sizeof(nrTag), "BYPASS");
    else if (stackLayersNow > 1) snprintf(nrTag, sizeof(nrTag), "Bx%d", stackLayersNow);
    const char* nrShort = nrTag;
    const auto measured=(bFormActive && !nrBypassNow) ? NrGpuTiming::eval.snapshot() : NrGpuTiming::Stats{};
    char timing[48]="NR GPU --";
    if(nrBypassNow && bFormActive)
        snprintf(timing,sizeof(timing),"NR: BYPASS (0ms)");
    else if(measured.count)
        snprintf(timing,sizeof(timing),"NR GPU %s %.2fms",NrGpuTiming::label(measured.key),measured.avg);
    if (!detail) {
        if (bFormActive && mult >= 2) {
            addLine(0xFF78FF96u, "FPS %.0f -> %.0f (XeFG %s)", inFps, outFps, fgShort);
        } else {
            addLine(0xFFFFFFFFu, "FPS %.0f | NR %s", outFps, nrShort);
        }
        addLine(0xFFD0DCE8u, "PCL ~%.1fms | NR:%s FG:%s", estPcl, nrShort, fgShort);
        if(bFormActive) addLine(0xFFE8F0F8u,"%s",timing);
    } else {
        addLine(0xFF78FF96u, "OUT %.1f FPS (%.1fms) | IN %.1f FPS", outFps, outMs, inFps);
        if (fgActive && (fgWait > 0.0 || estimatedWait))
            addLine(0xFFFFD878u, "PCL ~%.1fms | B+FG +%.1fms | FG Wait %s%.1fms",
                    estPcl, addLat, estimatedWait ? "~" : "+", fgWait);
        else
            addLine(0xFFFFD878u, "PCL ~%.1fms (B+FG +%.1fms)", estPcl, addLat);
        addLine(0xFFE8F0F8u, "%s | XeFG: %s", bFormActive ? timing : "NR: OFF", fgShort);
        if(bFormActive && measured.count)
            addLine(0xFFB8C8D8u,"P50 %.2f P95 %.2f P99 %.2f ms n=%u",
                    measured.p50,measured.p95,measured.p99,measured.count);
        const char* hdrName = (hdrMode == 2) ? "HDR10" : (hdrMode == 1 ? "scRGB" : "SDR");
        const UINT dispW = g_outW ? g_outW : outWOverride;
        const UINT dispH = g_outH ? g_outH : outHOverride;
        addLine(0xFFB8C8D8u, "OUT %ux%u %s | NET %ux%u", dispW, dispH, hdrName, (UINT)kNetW, (UINT)kNetH);
        const std::string kHud = TwoRadeonNrKeyName(g_hotkeys.hudVk.load(std::memory_order_relaxed));
        const std::string kDet = TwoRadeonNrKeyName(g_hotkeys.hudDetailVk.load(std::memory_order_relaxed));
        addLine(0xFF8898A8u, "[%s] HUD  [%s] Detail", kHud.c_str(), kDet.c_str());
    }
    return p;
}

// ---- Single-Stage Official xefgSwapChain Present Thread ----
//   WorkerMain (NR compute) -> depth-2 job ring -> BformPresentThread -> Official xefgSwapChain
//   Intel's own xefgSwapChain + woken-up XeFGPacing handles all 2x..6x generation & pacing.
//   Continuity-only check monitors ONLY whether real frames fed to XeFG are continuous,
//   strictly separating fake discontinuities (first frame, epoch/model change, >= 0.25s pause)
//   from real drop discontinuities (frameDelta > 1), driving GameFpsLimiter Auto Cap.

struct BformPresJob {
    int slot = -1;
    UINT64 composeFv = 0;
    int mult = 0;
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    int64_t traceFrame = -1;
#endif
};

static std::mutex g_presMtx;
static std::condition_variable g_presCv;
static std::condition_variable g_presDoneCv;
static std::thread g_bpPresThread;
static bool g_presRunning = false;
static bool g_presStopFlag = false;
static bool g_presBusy = false;
static BformPresJob g_presRing[2]{};
static int g_presHead = 0, g_presTail = 0, g_presCount = 0;
static std::atomic<bool> g_bpAbort{false};

// Previous real-frame state for single-point continuity check & RV_UNTIL_NEXT_PRESENT slot pin
static BCompStamp g_fgPrevStamp{};
static bool g_fgPrevValid = false;
static uint64_t g_fgPrevQDropSeq = 0;
static int g_presHeldSlot = -1;
static int g_presHeldSlotPrev = -1;

static std::atomic<uint32_t> g_bpStatQueueDrop{0};
static std::atomic<uint64_t> g_bpQueueDropSeq{0};
static std::atomic<uint32_t> g_bpStatRealDrop{0};
static std::atomic<uint32_t> g_bpStatFakeDisc{0};
static std::atomic<uint32_t> g_bpStatFgErr{0};
static std::atomic<uint32_t> g_bpStatFedOk{0};

static void BformXeFgStatusText(char* out, size_t cap) {
    if (!out || cap == 0) return;
    const int mult = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
    g_xefgSc.FormatStatus(out, cap, mult);
}

// Lazily upgrades plain swapchain to official xefgSwapChain on HwndOverlay when user enables 2x..6x,
// or rebuilds when AMD WaveMatrix / inverted-depth convention changes.
#ifdef NR_PBZ_FG_DIAG
static bool PbzEnsureImpl(int mult);
static bool BformEnsureOfficialXeFg(int mult) {
    __try { return PbzEnsureImpl(mult); }
    __except(PbzFg::fault(GetExceptionInformation())) { return false; }
}
static bool PbzEnsureImpl(int mult) {
#else
static bool BformEnsureOfficialXeFg(int mult) {
#endif
    if (mult < 2 || !g_bpReady || g_bpSyncBroken || !g_worker.dev || !g_bpQ) return false;
    if (g_bpFmt == DXGI_FORMAT_R16G16B16A16_FLOAT) return false;

    const bool depInv = BformCurrentDepInv();
    if (g_xefgSc.IsReady() && !g_xefgSc.NeedsOptionRebuild() && g_xefgSc.InvertedDepth() == depInv) {
        return true;
    }
    if (!g_xefgSc.IsReady() && g_xefgInitAttempted) {
        return false;
    }

    PBZ_MARK("upgrade.begin %ux%u fmt=%u nv=%d",g_outW,g_outH,unsigned(g_bpFmt),int(NrBackend::nvidia()));
    PBZ_MARK("drain.thread.begin removed=%08X",unsigned(g_worker.dev->GetDeviceRemovedReason()));
    const bool drained = BformBpThreadDrain();
    PBZ_MARK("drain.thread.end ok=%d drain.gpu.next",int(drained));
    if (!drained || !BformDrainPresentForResize()) {
        PBZ_MARK("drain.failed removed=%08X",unsigned(g_worker.dev->GetDeviceRemovedReason()));
        LogWarn("XeFG: 升级官方交换链前排空呈现队列失败");
        return false;
    }

    PBZ_MARK("drain.gpu.end overlay.lock.begin");
    AcquireSRWLockExclusive(&g_ovLock);
    PBZ_MARK("overlay.lock.end");
    // Detach any existing DComp overlay
    if (g_bpVisual) g_bpVisual->SetContent(nullptr);
    if (g_bpDcomp) g_bpDcomp->Commit();
    g_bpScale.Reset(); g_bpVisual.Reset(); g_bpTarget.Reset(); g_bpDcomp.Reset();
    if (g_bpOverlayHwnd && IsWindow(g_bpOverlayHwnd)) {
        AcquireSRWLockExclusive(&g_bpOverlayStateLock);
        PostMessageW(g_bpOverlayHwnd, kBpMsgUpdateOverlay, 0, 0);
        g_bpOverlayVisActual = false;
        g_bpOverlayTopmostActual = true;
        ReleaseSRWLockExclusive(&g_bpOverlayStateLock);
    }
    // Release external proxy swapchain BEFORE destroying xefgSwapChain context
    PBZ_MARK("old.swapchain.release.begin");
    g_bpSc.Reset();
    PBZ_MARK("old.swapchain.release.end shutdown.begin");
    g_xefgSc.Shutdown(g_worker.dev.Get());

    g_bpUseHwndOverlay = true;
    PBZ_MARK("shutdown.end window.begin");
    if (!BformOverlayEnsureWindow()) {
        ReleaseSRWLockExclusive(&g_ovLock);
        LogError("XeFG: 创建独立覆盖窗口失败，无法启用官方 XeFG 交换链");
        g_xefgInitAttempted = true;
        return false;
    }

    PBZ_MARK("window.end factory.begin");
    // Create System32 DXGI factory to bypass host wrapper
    ComPtr<IDXGIFactory4> fac4;
    {
        using PFN_CreateFac1 = HRESULT(WINAPI*)(REFIID, void**);
        PFN_CreateFac1 pCreateFac1 = nullptr;
        wchar_t sysDxgi[MAX_PATH] = {};
        if (GetSystemDirectoryW(sysDxgi, MAX_PATH)) {
            wcscat_s(sysDxgi, L"\\dxgi.dll");
            if (HMODULE sysMod = GetModuleHandleW(sysDxgi))
                pCreateFac1 = reinterpret_cast<PFN_CreateFac1>(GetProcAddress(sysMod, "CreateDXGIFactory1"));
        }
        const HRESULT hrFac = pCreateFac1 ? pCreateFac1(IID_PPV_ARGS(&fac4)) : CreateDXGIFactory1(IID_PPV_ARGS(&fac4));
        if (FAILED(hrFac) || !fac4) {
            ReleaseSRWLockExclusive(&g_ovLock);
            LogError("XeFG: 创建 System32 DXGI 工厂失败 hr=0x%08X", (unsigned)hrFac);
            g_xefgInitAttempted = true;
            return false;
        }
    }

    PBZ_MARK("factory.end tearing.query");
    ComPtr<IDXGIFactory5> fac5;
    BOOL tearing = FALSE;
    const bool supportsTearing = SUCCEEDED(fac4.As(&fac5)) && fac5 &&
        SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing;

    PBZ_MARK("tearing.end init.begin");
    g_xefgSc.SetLogger([](const char* msg) { Log("%s", msg); });
    g_xefgInitAttempted = true;
    ComPtr<IDXGISwapChain3> sc3;
    UINT fgResizeFlags = 0, fgBufCount = 3;
    const bool ok = g_xefgSc.Init(g_worker.dev.Get(), g_bpQ.Get(), fac4.Get(), g_bpOverlayHwnd,
                                  g_outW, g_outH, g_bpFmt, g_bpColorSpace, supportsTearing,
                                  depInv, NrBackend::nvidia(), sc3, fgResizeFlags, fgBufCount) && sc3;
    PBZ_MARK("init.end ok=%d removed=%08X",int(ok),unsigned(g_worker.dev->GetDeviceRemovedReason()));
    if (ok) {
        fac4->MakeWindowAssociation(g_bpOverlayHwnd, DXGI_MWA_NO_ALT_ENTER);
        g_bpSc = sc3;
        g_bpResizeFlags = fgResizeFlags;
        g_bpAllowTearing = (fgResizeFlags != 0);
        g_bpBufCount = fgBufCount;
        ReleaseSRWLockExclusive(&g_ovLock);
        PBZ_MARK("overlay.apply.begin");
        ApplyOverlay();
        PBZ_MARK("upgrade.end");
        Log("XeFG: 运行时热升级官方交换链成功 (%ux%u fmt=%d tearing=%d)",
            g_outW, g_outH, (int)g_bpFmt, (int)g_bpAllowTearing);
        return true;
    }

    PBZ_MARK("fallback.begin");
    // Fallback: restore plain HwndOverlay swapchain so 1x NR stays alive
    // Use 64x64 -> ResizeBuffers first to bypass OptiScaler's WrappedIDXGISwapChain4 hook
    // (otherwise OptiScaler wraps our overlay HWND and fights game WndProc every frame).
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = g_outW; sd.Height = g_outH;
    sd.Format = g_bpFmt;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    const UINT tryFbFlags[2] = { supportsTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u, 0u };
    const int fbAttempts = supportsTearing ? 2 : 1;
    ComPtr<IDXGISwapChain3> fbSc3;
    for (int fi = 0; fi < fbAttempts && !fbSc3; ++fi) {
        sd.Flags = tryFbFlags[fi];
        // Path A: 64x64 -> ResizeBuffers (unwrapped)
        {
            DXGI_SWAP_CHAIN_DESC1 sdSmall = sd;
            sdSmall.Width = 64;
            sdSmall.Height = 64;
            ComPtr<IDXGISwapChain1> sc1;
            ComPtr<IDXGISwapChain3> scTmp;
            if (SUCCEEDED(fac4->CreateSwapChainForHwnd(g_bpQ.Get(), g_bpOverlayHwnd, &sdSmall, nullptr, nullptr, &sc1)) &&
                sc1 && SUCCEEDED(sc1.As(&scTmp)) && scTmp) {
                if (SUCCEEDED(scTmp->ResizeBuffers(sd.BufferCount, g_outW, g_outH, g_bpFmt, sd.Flags))) {
                    fbSc3 = scTmp;
                    break;
                }
                scTmp.Reset();
            }
        }
        // Path B: direct full-size fallback
        {
            ComPtr<IDXGISwapChain1> sc1;
            ComPtr<IDXGISwapChain3> scTmp;
            if (SUCCEEDED(fac4->CreateSwapChainForHwnd(g_bpQ.Get(), g_bpOverlayHwnd, &sd, nullptr, nullptr, &sc1)) &&
                sc1 && SUCCEEDED(sc1.As(&scTmp)) && scTmp) {
                fbSc3 = scTmp;
                break;
            }
        }
    }
    if (fbSc3) {
        fbSc3->SetColorSpace1(g_bpColorSpace);
        fac4->MakeWindowAssociation(g_bpOverlayHwnd, DXGI_MWA_NO_ALT_ENTER);
        g_bpSc = fbSc3;
        g_bpResizeFlags = sd.Flags;
        g_bpAllowTearing = (sd.Flags != 0);
        g_bpBufCount = sd.BufferCount;
    } else {
        g_bpReady = false;
    }
    ReleaseSRWLockExclusive(&g_ovLock);
    ApplyOverlay();
    LogWarn("XeFG: 官方交换链初始化未成功，已安全恢复 1x 独立覆盖窗口直出");
    return false;
}

static void BformPresProcessJob(const BformPresJob& job) {
    const int curSlot = job.slot;
    auto releaseCurrentSlot = [&]() {
        if (curSlot >= 0 && curSlot < kBCompSlots) {
            g_bSlotPin[curSlot].fetch_sub(1, std::memory_order_release);
        }
    };
    if (!g_bpReady || g_bpSyncBroken || curSlot < 0 || curSlot >= kBCompSlots) {
        releaseCurrentSlot();
        return;
    }
    const BCompStamp cur = g_bCompStamp[curSlot];
    const auto stillValid = [&]() -> bool {
        return !g_presStopFlag && !g_bpAbort.load(std::memory_order_acquire) &&
               UiGateAllowsNr() && g_bformOn && g_bpReady && !g_bpSyncBroken &&
               cur.composeFv != 0 && cur.composeFv == job.composeFv &&
               cur.uiEpoch == BformUiEpoch() &&
               cur.modeEpoch == InterlockedCompareExchange(&g_r28Epoch, 0, 0);
    };
    if (!stillValid()) {
        releaseCurrentSlot();
        return;
    }

    ID3D12Resource* baseColor = BformPresentSrc(curSlot, cur.direct4k);
    ID3D12Resource* curColor = (cur.hasGameHudless && g_bCompWithHud[curSlot])
        ? g_bCompWithHud[curSlot].Get()
        : baseColor;
    if (!curColor) {
        releaseCurrentSlot();
        return;
    }

    const int mult = BformNormalizeXeFgMult(job.mult);
    static thread_local int prevMult=-1;
    if(prevMult!=mult){prevMult=mult;NrR3::log("xefg.present mult=%d",mult);}
    const bool debugLines = Plugin::options.debugLines.load(std::memory_order_relaxed);
    PBZ_FRAME("options.begin mult=%d",mult);
    g_xefgSc.ApplyRuntimeOptions(mult, debugLines);
    PBZ_FRAME("options.end");

    // Single-point continuity detector: strictly separate fake discontinuity from real drop discontinuity
    const bool firstFrame = !g_fgPrevValid;
    const bool epochChanged = !firstFrame && (cur.uiEpoch != g_fgPrevStamp.uiEpoch ||
                                              cur.modeEpoch != g_fgPrevStamp.modeEpoch);
    const bool modelChanged = !firstFrame && (cur.modelGeneration != g_fgPrevStamp.modelGeneration);
    const double gapSec = (!firstFrame && cur.srcArrivalQpc > g_fgPrevStamp.srcArrivalQpc)
        ? TwoRadeonXeFg::QpcToSec(cur.srcArrivalQpc - g_fgPrevStamp.srcArrivalQpc) : 0.0;
    const bool longGap = !firstFrame && (gapSec >= 0.25);
    const bool frameGap = !firstFrame && (cur.realFrameId != g_fgPrevStamp.realFrameId + 1);

    const bool isFakeDisc = firstFrame || epochChanged || modelChanged || longGap;
    const bool isRealDrop = !isFakeDisc && frameGap;
    const bool resetHistory = isFakeDisc || isRealDrop;

    if (isFakeDisc) g_bpStatFakeDisc.fetch_add(1, std::memory_order_relaxed);
    if (isRealDrop) g_bpStatRealDrop.fetch_add(1, std::memory_order_relaxed);

    ID3D12Resource* curDepth = g_bTexD[curSlot].Get();
    ID3D12Resource* curMv = g_bTexM[curSlot].Get();
    const bool guidesOk = cur.mvOk && cur.depOk && curDepth && curMv;

    BformXeFgTagInfo fgTag{};
    fgTag.enabled = (mult >= 2 && g_xefgSc.IsEnabled() && guidesOk);
    fgTag.resetHistory = resetHistory;
    fgTag.realFrameId = cur.realFrameId;
    fgTag.srcArrivalQpc = cur.srcArrivalQpc;
    fgTag.depth = curDepth;
    fgTag.mv = curMv;
    fgTag.gameHudless = (cur.hasGameHudless && baseColor) ? baseColor : nullptr;
    if (curMv) {
        const D3D12_RESOURCE_DESC md = curMv->GetDesc();
        auto toPxScale = [](float uvScale, UINT dim) -> float {
            const float base = (std::isfinite(uvScale) && fabsf(uvScale) > 1e-6f) ? uvScale : 1.0f;
            return base * (float)(dim ? dim : 1u);
        };
        fgTag.mvScaleX = toPxScale(cur.mvScaleX, (UINT)md.Width);
        fgTag.mvScaleY = toPxScale(cur.mvScaleY, md.Height);
    }

    PBZ_FRAME("texture.begin guides=%d enabled=%d",int(guidesOk),int(fgTag.enabled));
    const bool ok = BformPresentTexture(curColor, D3D12_RESOURCE_STATE_COMMON, job.composeFv, curSlot, false,
                                        nullptr, &fgTag);
    if (ok) {
        const auto end = TwoRadeonXeFg::NowQpc();
        if (cur.hudStartQpc > 0) g_hudAddLat.RecordQpcDelta(cur.hudStartQpc, end);
        if (fgTag.enabled && fgTag.outFgResult == 0 && fgTag.outFramesPresented == (uint32_t)mult) {
            static const double ticksPerMs = [] {
                LARGE_INTEGER hz{};
                QueryPerformanceFrequency(&hz);
                return hz.QuadPart / 1000.0;
            }();
            const auto submit = XeFGPacing::g_originalSubmitQpc.load(std::memory_order_acquire);
            g_hudFgWait.Record(mult, fgTag.outMedianMs, fgTag.presentStartQpc, end,
                submit, ticksPerMs, resetHistory, submit != XeFGPacing::t_originalSubmitQpc);
        } else {
            g_hudFgWait.Reset();
        }
        if (fgTag.outFgResult < 0) {
            g_bpStatFgErr.fetch_add(1, std::memory_order_relaxed);
        }

        const uint64_t curQDropSeq = g_bpQueueDropSeq.load(std::memory_order_relaxed);
        const bool queueEvicted = !firstFrame && !isFakeDisc && (curQDropSeq != g_fgPrevQDropSeq);

        // Feed continuity-only Auto Cap (ONLY when Auto Cap mode is selected and mult >= 2)
        if (g_xefgFpsCapMode.load(std::memory_order_relaxed) == 1 && mult >= 2) {
            const double srcPeriodMs = (fgTag.outMedianMs > 0.5f) ? (double)fgTag.outMedianMs : 0.0;
            const double periodFps = (srcPeriodMs > 0.5) ? (1000.0 / srcPeriodMs) : 0.0;
            const double hudInFps = g_hudInFps.Fps();
            double srcFps = periodFps;
            if (hudInFps >= 20.0 && hudInFps <= 240.0) {
                srcFps = (srcFps > 0.5) ? (std::min)(srcFps, hudInFps) : hudInFps;
            }
            double priUtil = -1.0, secUtil = -1.0;
            const bool gpuBusyBlockProbe = NrGpuTelemetry::Global().EitherGpuUtilAtLeast(99.0, &priUtil, &secUtil);
            bool isOverloadDrop = queueEvicted;
            if (isRealDrop && !isOverloadDrop) {
                if (secUtil >= 92.0) {
                    isOverloadDrop = true;
                } else if (srcPeriodMs > 0.5) {
                    const auto nrSnap = NrGpuTiming::eval.snapshot();
                    const double nrMs = (nrSnap.count > 0) ? nrSnap.avg : 0.0;
                    const double fgMs = Timing::Get().perReal;
                    isOverloadDrop = (nrMs >= srcPeriodMs * 0.70) || ((nrMs + fgMs) >= srcPeriodMs * 0.78);
                }
            }
            g_gameFpsLimiter.ObserveFeed(isRealDrop, isFakeDisc, srcFps, 0.0, isOverloadDrop, gpuBusyBlockProbe);
        }

        // Keep previous 2 slots pinned (N-1 and N-2) so async libxess_fg reads across calls stay safe in the 6-slot pool
        if (g_presHeldSlotPrev >= 0 && g_presHeldSlotPrev < kBCompSlots) {
            g_bSlotPin[g_presHeldSlotPrev].fetch_sub(1, std::memory_order_release);
        }
        g_presHeldSlotPrev = g_presHeldSlot;
        g_presHeldSlot = curSlot;
        g_fgPrevStamp = cur;
        g_fgPrevQDropSeq = curQDropSeq;
        g_fgPrevValid = true;

        const uint32_t fedCnt = g_bpStatFedOk.fetch_add(1, std::memory_order_relaxed) + 1;
        if (fedCnt >= 150) {
            const uint32_t realDrop = g_bpStatRealDrop.exchange(0, std::memory_order_relaxed);
            const uint32_t fakeDisc = g_bpStatFakeDisc.exchange(0, std::memory_order_relaxed);
            const uint32_t qDrop = g_bpStatQueueDrop.exchange(0, std::memory_order_relaxed);
            const uint32_t fgErr = g_bpStatFgErr.exchange(0, std::memory_order_relaxed);
            const uint32_t presSkip = g_bpStatPresSkip.exchange(0, std::memory_order_relaxed);
            g_bpStatFedOk.store(0, std::memory_order_relaxed);
            const auto tm = Timing::Get();
            const auto wait = g_hudFgWait.TakeStats();
            Log("XeFG FG Wait: 实测=%u (含跨调用=%u) 估算[重启=%u 无新时间戳=%u 配对不明=%u] 参数无效=%u",
                wait.measured, wait.overlap, wait.restart, wait.missing, wait.ambiguous, wait.invalid);
            Log("XeFG 官方链(近%u实帧): mult=%dx out=%u | 掉帧=%u 假不连续=%u 队列挤出=%u 错误=%u 跳过=%u | 源周期中位=%.2fms 自动锁帧=%.0fFPS | 官方发牌器=%lld(拒=%lld) | 副卡FG=%.2fms/实帧",
                fedCnt, g_xefgSc.ActiveMult(), fgTag.outFramesPresented,
                realDrop, fakeDisc, qDrop, fgErr, presSkip,
                fgTag.outMedianMs, g_gameFpsLimiter.AutoTargetFps(),
                (long long)XeFGPacing::g_schedCalls.load(std::memory_order_relaxed),
                (long long)XeFGPacing::g_schedRefused.load(std::memory_order_relaxed),
                tm.perReal);
        }
        return;
    }

    g_hudFgWait.Reset();
    releaseCurrentSlot();
}

#ifdef NR_PBZ_FG_DIAG
static void PbzRunJob(const BformPresJob& job) {
    const unsigned n = PbzFg::jobs.fetch_add(1)+1;
    PbzFg::sample = n<=5 || (n<=600 && n%60==0);
    PBZ_FRAME("job.begin n=%u",n);
    __try { BformPresProcessJob(job); }
    __except(PbzFg::fault(GetExceptionInformation())) {}
    PBZ_FRAME("job.end n=%u",n);
    PbzFg::sample=false;
}
#endif

static void BformBpPresThreadMain() {
    nr::hudcap::WorkerScope excludeFromGameCapture;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        BformPresJob job{};
        {
            std::unique_lock<std::mutex> lk(g_presMtx);
            g_presCv.wait(lk, [] { return g_presStopFlag || g_presCount > 0; });
            if (g_presStopFlag) break;
            job = g_presRing[g_presHead];
            g_presHead = (g_presHead + 1) & 1;
            --g_presCount;
            g_presBusy = true;
        }
#ifdef NR_PBZ_FG_DIAG
        PbzRunJob(job);
#else
        BformPresProcessJob(job);
#endif
        {
            std::lock_guard<std::mutex> lk(g_presMtx);
            g_presBusy = false;
        }
        g_presDoneCv.notify_all();
    }
    if (g_presHeldSlot >= 0 && g_presHeldSlot < kBCompSlots) {
        g_bSlotPin[g_presHeldSlot].fetch_sub(1, std::memory_order_release);
        g_presHeldSlot = -1;
    }
    if (g_presHeldSlotPrev >= 0 && g_presHeldSlotPrev < kBCompSlots) {
        g_bSlotPin[g_presHeldSlotPrev].fetch_sub(1, std::memory_order_release);
        g_presHeldSlotPrev = -1;
    }
}

static bool BformBpThreadEnqueue(int slot, UINT64 composeFv, int mult) {
    if (slot < 0 || slot >= kBCompSlots) return false;
    std::lock_guard<std::mutex> lk(g_presMtx);
    if (g_netRebuilding.load() || g_hardFail) return false;
    if (!g_presRunning) {
        g_presStopFlag = false;
        g_presHead = g_presTail = g_presCount = 0;
        g_presBusy = false;
        g_bpAbort.store(false, std::memory_order_release);
        g_bpPresThread = std::thread(BformBpPresThreadMain);
        g_presRunning = true;
    }
    g_bpAbort.store(false, std::memory_order_release);
    if (g_presCount >= 2) {
        // Depth-2 shallow cap: evict oldest waiting job so latency never grows and continuity drop is detected
        const BformPresJob& old = g_presRing[g_presHead];
        if (old.slot >= 0 && old.slot < kBCompSlots) {
            g_bSlotPin[old.slot].fetch_sub(1, std::memory_order_release);
        }
        g_presHead = (g_presHead + 1) & 1;
        --g_presCount;
        g_bpStatQueueDrop.fetch_add(1, std::memory_order_relaxed);
        g_bpQueueDropSeq.fetch_add(1, std::memory_order_relaxed);
    }
    g_bSlotPin[slot].fetch_add(1, std::memory_order_acq_rel);
    BformPresJob job{ slot, composeFv, mult };
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    job.traceFrame = g_bCompStamp[slot].realFrameId;
#endif
    g_presRing[g_presTail] = job;
    g_presTail = (g_presTail + 1) & 1;
    ++g_presCount;
    g_presCv.notify_one();
    return true;
}

static bool BformBpThreadDrain() {
    g_bpAbort.store(true, std::memory_order_release);
    std::unique_lock<std::mutex> lk(g_presMtx);
    if (g_presRunning) {
        while (g_presCount > 0) {
            const BformPresJob& old = g_presRing[g_presHead];
            if (old.slot >= 0 && old.slot < kBCompSlots) {
                g_bSlotPin[old.slot].fetch_sub(1, std::memory_order_release);
            }
            g_presHead = (g_presHead + 1) & 1;
            --g_presCount;
        }
        g_presCv.notify_all();
        const bool drained=g_presDoneCv.wait_for(lk, std::chrono::milliseconds(500), [] { return !g_presBusy && g_presCount == 0; });
        NrR3::log("present.drain done=%d busy=%d count=%d",int(drained),int(g_presBusy),int(g_presCount));
        if (!drained) return false;
    }
    if (g_presHeldSlot >= 0 && g_presHeldSlot < kBCompSlots) {
        g_bSlotPin[g_presHeldSlot].fetch_sub(1, std::memory_order_release);
        g_presHeldSlot = -1;
    }
    if (g_presHeldSlotPrev >= 0 && g_presHeldSlotPrev < kBCompSlots) {
        g_bSlotPin[g_presHeldSlotPrev].fetch_sub(1, std::memory_order_release);
        g_presHeldSlotPrev = -1;
    }
    g_fgPrevValid = false;
    if (!g_presBusy) g_hudFgWait.Reset();
    return true;
}

static void BformBpThreadStop() {
    g_bpAbort.store(true, std::memory_order_release);
    std::thread presJoin;
    {
        std::lock_guard<std::mutex> lk(g_presMtx);
        if (g_presRunning) {
            g_presStopFlag = true;
            while (g_presCount > 0) {
                const BformPresJob& old = g_presRing[g_presHead];
                if (old.slot >= 0 && old.slot < kBCompSlots) {
                    g_bSlotPin[old.slot].fetch_sub(1, std::memory_order_release);
                }
                g_presHead = (g_presHead + 1) & 1;
                --g_presCount;
            }
            g_presCv.notify_all();
            presJoin = std::move(g_bpPresThread);
            g_presRunning = false;
        }
    }
    if (presJoin.joinable()) presJoin.join();
    for (int i = 0; i < kBCompSlots; ++i) g_bSlotPin[i].store(0, std::memory_order_relaxed);
    g_presHeldSlot = -1;
    g_presHeldSlotPrev = -1;
    g_fgPrevValid = false;
    g_hudFgWait.Reset();
}

// ---------- D0-OBS (observability only): MV identity probes ----------
//   raw pointer values only: no AddRef, no ComPtr, no keep-alive of the game's MV resource.
static ID3D12Resource* g_initMv  = nullptr;   // first MV ever bound into kSrvMvCur
static ID3D12Resource* g_boundMv = nullptr;   // MV currently bound into kSrvMvCur (last mkSrv)
static int            g_buildGen = 0;         // BuildResources rebuild generation counter

static bool BuildResources(ID3D12Device* dev, ID3D12Resource* color,
                           ID3D12Resource* mv, ID3D12Resource* dep, ID3D12Resource* outp) {
    // 2026-11-14 c4outp3：堆重建时清零 UAV 就绪标志，强制重新写描述符
    for (int i = 0; i < 3; ++i) g_outp8Ready[i] = false;
    g_mvPackReady = false;
    g_depthPackReady = false;
    
    D3D12_RESOURCE_DESC cd = color->GetDesc();
    D3D12_RESOURCE_DESC od = outp->GetDesc();
    g_cw = (UINT)cd.Width; g_ch = cd.Height; g_cfmt = cd.Format;
    g_outW = (UINT)od.Width; g_outH = od.Height;
    Log("pColor %ux%u fmt=%d | pOutput %ux%u fmt=%d | 槽位=%d",
        g_cw, g_ch, (int)g_cfmt, g_outW, g_outH, (int)od.Format, K);

    D3D12_DESCRIPTOR_RANGE r0{}, r1{}, r2{}, r3{}, r4{}, ru{};
    r0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = 1; r0.BaseShaderRegister = 0;
    r1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r1.NumDescriptors = 1; r1.BaseShaderRegister = 1;
    r2.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r2.NumDescriptors = 1; r2.BaseShaderRegister = 2;
    r3.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r3.NumDescriptors = 1; r3.BaseShaderRegister = 3;
    r4.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r4.NumDescriptors = 1; r4.BaseShaderRegister = 4;
    ru.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ru.NumDescriptors = 1; ru.BaseShaderRegister = 0;
    D3D12_DESCRIPTOR_RANGE ru1{};
    ru1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ru1.NumDescriptors = 1; ru1.BaseShaderRegister = 1;
    D3D12_ROOT_PARAMETER rp[8] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &r0;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1; rp[1].DescriptorTable.pDescriptorRanges = &r1;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable.NumDescriptorRanges = 1; rp[2].DescriptorTable.pDescriptorRanges = &r2;
    rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[3].DescriptorTable.NumDescriptorRanges = 1; rp[3].DescriptorTable.pDescriptorRanges = &r3;
    rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[4].DescriptorTable.NumDescriptorRanges = 1; rp[4].DescriptorTable.pDescriptorRanges = &r4;
    rp[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[5].DescriptorTable.NumDescriptorRanges = 1; rp[5].DescriptorTable.pDescriptorRanges = &ru;
    rp[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[6].DescriptorTable.NumDescriptorRanges = 1; rp[6].DescriptorTable.pDescriptorRanges = &ru1;
    rp[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[7].Constants.ShaderRegister = 0; rp[7].Constants.RegisterSpace = 0;
    rp[7].Constants.Num32BitValues = 20;
    rp[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC sm{};
    sm.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sm.AddressU = sm.AddressV = sm.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sm.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sm.MaxLOD = D3D12_FLOAT32_MAX;
    sm.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 8; rsd.pParameters = rp;
    rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &sm;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { Log("根签名失败"); return false; }
    if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(g_rs.ReleaseAndGetAddressOf())))) return false;

    {   // MV 打包 PSO（用 g_rs 的表 0=SRV / 表 5=UAV）
        ComPtr<ID3DBlob> cs, er;
        if (FAILED(D3DCompile(kMvPackHLSL, strlen(kMvPackHLSL), "mvpack.hlsl", nullptr, nullptr,
                              "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &er))) {
            Log("MV 打包 shader 编译失败: %s", er ? (char*)er->GetBufferPointer() : "?");
        } else {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = g_rs.Get();
            pd.CS.pShaderBytecode = cs->GetBufferPointer();
            pd.CS.BytecodeLength = cs->GetBufferSize();
            if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_psoMvPack)))) Log("MV 打包 PSO 失败");
        }
    }
    {   // 深度打包 PSO（源格式 -> kNetW x kNetH R32_FLOAT）
        ComPtr<ID3DBlob> cs, er;
        if (FAILED(D3DCompile(kDepthPackHLSL, strlen(kDepthPackHLSL), "deppack.hlsl", nullptr, nullptr,
                              "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &er))) {
            Log("深度打包 shader 编译失败: %s", er ? (char*)er->GetBufferPointer() : "?");
        } else {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = g_rs.Get();
            pd.CS.pShaderBytecode = cs->GetBufferPointer();
            pd.CS.BytecodeLength = cs->GetBufferSize();
            if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_psoDepthPack)))) Log("深度打包 PSO 失败");
        }
    }
    {   // 4K 后置：10bit→8bit 转换 PSO（同样用 g_rs：表 0=SRV，表 5=UAV）
        ComPtr<ID3DBlob> cs, er;
        if (FAILED(D3DCompile(kBformFmt8, strlen(kBformFmt8), "fmt8.hlsl", nullptr, nullptr,
                              "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &er))) {
            Log("4K 后置 shader 编译失败: %s", er ? (char*)er->GetBufferPointer() : "?");
        } else {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = g_rs.Get();
            pd.CS.pShaderBytecode = cs->GetBufferPointer();
            pd.CS.BytecodeLength = cs->GetBufferSize();
            if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_psoFmt8)))) Log("4K 后置 PSO 失败");
        }
    }
    if (!BwInit(dev)) Log("!! 带宽测试不可用（不影响主流程）");

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSrvDepCurRing + kGuideSrvRingCount;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(g_heap.ReleaseAndGetAddressOf())))) return false;
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_heap->GetCPUDescriptorHandleForHeapStart();
    auto mkSrv = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT slot) {
        if (!r) return;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = f; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = c; h.ptr += (SIZE_T)slot * g_inc;
        dev->CreateShaderResourceView(r, &sd, h);
    };
    auto mkUav = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT slot) {
        if (!r) return;
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = f; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE h = c; h.ptr += (SIZE_T)slot * g_inc;
        dev->CreateUnorderedAccessView(r, nullptr, &ud, h);
    };
    mkSrv(outp, od.Format, kSrvOutp);
    {   // MV 打包：1440p(8B) → 1080p RG16F(4B)，传输量 29.5MB → 8.3MB
        g_mvPacked = MakeTex(dev, kNetW, kNetH, DXGI_FORMAT_R16G16_FLOAT,
                             D3D12_RESOURCE_STATE_COMMON, true);
        if (g_mvPacked && mv) {
            mkSrv(mv, mv->GetDesc().Format, kSrvMvCur);
            if (!g_initMv)  g_initMv  = mv;   // D0-OBS: first MV bound into kSrvMvCur (raw value only)
            g_boundMv = mv;                   // D0-OBS: MV currently bound into kSrvMvCur
            {
                D3D12_RESOURCE_DESC mdI = mv->GetDesc();
                Log("D0-OBS MVINIT: mv=%p %ux%u fmt=%d srvSlot=%u buildGen=%d first=%d",
                    (const void*)mv, (unsigned)mdI.Width, mdI.Height, (int)mdI.Format,
                    (unsigned)kSrvMvCur, g_buildGen, (g_initMv == mv) ? 1 : 0);
            }
            mkUav(g_mvPacked.Get(), DXGI_FORMAT_R16G16_FLOAT, kSrvMvPacked);
            g_mvPackReady = true;
            Log("MV打包: 就绪（%dx%d RG16F），原始MV格式 %d", kNetW, kNetH, (int)mv->GetDesc().Format);
        } else {
            Log("MV打包: 不可用（继续用原始 MV 传输）");
        }
    }
    {   // 深度打包：R32_TYPELESS/深度格式 → kNetW×kNetH R32_FLOAT(4B)
        g_depthPacked = MakeTex(dev, kNetW, kNetH, DXGI_FORMAT_R32_FLOAT,
                                D3D12_RESOURCE_STATE_COMMON, true);
        if (dep && g_depthPacked && g_psoDepthPack) {
            mkUav(g_depthPacked.Get(), DXGI_FORMAT_R32_FLOAT, kSrvDepPacked);
            if (!(dep->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
                mkSrv(dep, UnwrapDepthSrvFormat(dep->GetDesc().Format), kSrvDepCur);
            }
            g_depthPackReady = true;
            Log("深度打包: 就绪（%ux%u R32F），原始深度格式 %d",
                kNetW, kNetH, (int)dep->GetDesc().Format);
        } else {
            Log("深度打包: 不可用（跳过跨卡深度传输）");
        }
    }
    Log("游戏侧资源就绪");
    // 注意：B 形态的跨卡 buffer 不能在这里建 —— 此时 g_worker.dev 还没创建（WorkerInit 在后面），
    //       会空指针崩在 OpenSharedHandle 上（已踩）。改为首次需要时懒加载（见 ProxyExecute）。
    return true;
}

static void DrawDx12DispatchHud(ID3D12GraphicsCommandList* cl, ID3D12Resource* rt,
                                D3D12_RESOURCE_STATES outputState, bool tickFps = true);
static void TickDx12DispatchHudState(ID3D12GraphicsCommandList* cl, int frameIdx);
// ---------- IAT hook：菜单打开时让游戏"看不到"键盘 ----------
typedef SHORT (WINAPI* PfnGaks)(int);
typedef BOOL  (WINAPI* PfnGks)(PBYTE);
static PfnGaks g_origGaks = nullptr;
static PfnGks  g_origGks = nullptr;
typedef UINT (WINAPI* PfnGrid)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
static PfnGrid g_origGrid = nullptr;
static SHORT WINAPI HookGaks(int vk) { if (g_menuOpen) return 0; return g_origGaks ? g_origGaks(vk) : 0; }
static UINT WINAPI HookGrid(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT hdr) {
    if (g_menuOpen) { if (size) *size = 0; return (UINT)-1; }
    return g_origGrid ? g_origGrid(h, cmd, data, size, hdr) : (UINT)-1;
}
static BOOL WINAPI HookGks(PBYTE st) {
    BOOL r = g_origGks ? g_origGks(st) : FALSE;
    if (g_menuOpen && st) memset(st, 0, 256);
    return r;
}
static inline bool IatRvaInBounds(ULONGLONG rva, SIZE_T sz, DWORD imgSz) {
    return rva > 0 && rva < (ULONGLONG)imgSz && sz <= (SIZE_T)(imgSz - (DWORD)rva);
}

// Bounds-checked, SEH-guarded IAT entry patcher; skips descriptors without an ILT (OriginalFirstThunk)
// so runtime-resolved 64-bit FirstThunk pointers are never dereferenced as RVAs.
static bool PatchIatEntryUnpinned(HMODULE base, const char* dllName, const char* fnName, void* hook, void** orig) {
    __try {
        auto* dos = (const IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        if (dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER) || (DWORD)dos->e_lfanew > 0x100000u) return false;
        auto* nt = (const IMAGE_NT_HEADERS*)((const BYTE*)base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return false;
        const DWORD imgSize = nt->OptionalHeader.SizeOfImage;
        if ((DWORD)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS) > imgSize) return false;
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!IatRvaInBounds(dir.VirtualAddress, sizeof(IMAGE_IMPORT_DESCRIPTOR), imgSize)) return false;

        const size_t fnLen = strlen(fnName);
        auto* imp = (const IMAGE_IMPORT_DESCRIPTOR*)((const BYTE*)base + dir.VirtualAddress);
        for (DWORD idx = 0;
             (ULONGLONG)(idx + 1) * sizeof(IMAGE_IMPORT_DESCRIPTOR) <= (ULONGLONG)(imgSize - dir.VirtualAddress);
             ++idx, ++imp) {
            if (!imp->Name) break;
            if (!IatRvaInBounds(imp->Name, 2, imgSize)) continue;
            const char* dll = (const char*)((const BYTE*)base + imp->Name);
            if (_stricmp(dll, dllName) != 0) continue;
            if (!IatRvaInBounds(imp->OriginalFirstThunk, sizeof(IMAGE_THUNK_DATA), imgSize)) continue;
            if (!IatRvaInBounds(imp->FirstThunk, sizeof(IMAGE_THUNK_DATA), imgSize)) continue;

            auto* nameT = (const IMAGE_THUNK_DATA*)((const BYTE*)base + imp->OriginalFirstThunk);
            auto* ft    = (IMAGE_THUNK_DATA*)((BYTE*)base + imp->FirstThunk);
            for (DWORD ti = 0;
                 IatRvaInBounds(imp->OriginalFirstThunk + (ULONGLONG)ti * sizeof(IMAGE_THUNK_DATA), sizeof(IMAGE_THUNK_DATA), imgSize) &&
                 IatRvaInBounds(imp->FirstThunk + (ULONGLONG)ti * sizeof(IMAGE_THUNK_DATA), sizeof(IMAGE_THUNK_DATA), imgSize);
                 ++ti, ++nameT, ++ft) {
                const ULONGLONG ilt = nameT->u1.AddressOfData;
                if (!ilt || !ft->u1.Function) break;
                if (IMAGE_SNAP_BY_ORDINAL(ilt)) continue;
                if (!IatRvaInBounds(ilt, sizeof(WORD) + fnLen + 1, imgSize)) continue;
                auto* hint = (const IMAGE_IMPORT_BY_NAME*)((const BYTE*)base + (DWORD)ilt);
                if (strncmp((const char*)hint->Name, fnName, fnLen + 1) != 0) continue;
                if ((void*)ft->u1.Function == hook) return true;
                DWORD oldProt = 0;
                if (!VirtualProtect(&ft->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
                if (orig && !*orig) *orig = (void*)ft->u1.Function;
                InterlockedExchangePointer((PVOID*)&ft->u1.Function, hook);
                VirtualProtect(&ft->u1.Function, sizeof(void*), oldProt, &oldProt);
                return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

static bool PatchIatEntry(HMODULE base, const char* dllName, const char* fnName, void* hook, void** orig) {
    if (!base || !dllName || !fnName || !hook) return false;
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)base, &pinned) || !pinned)
        return false;
    const bool ok = PatchIatEntryUnpinned(pinned, dllName, fnName, hook, orig);
    FreeLibrary(pinned);
    return ok;
}

static void PatchInputIAT() {
    static bool done = false;
    if (done) return;
    done = true;
    int nGaks = 0, nGks = 0, nGrid = 0, nMod = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                nMod++;
                HMODULE mb = (HMODULE)me.modBaseAddr;
                if (mb == g_self) continue;   // 不能 hook 自己：我们要用原始状态读鼠标/Del
                if (PatchIatEntry(mb, "USER32.dll", "GetAsyncKeyState", (void*)HookGaks, (void**)&g_origGaks)) nGaks++;
                if (PatchIatEntry(mb, "USER32.dll", "GetKeyboardState", (void*)HookGks, (void**)&g_origGks)) nGks++;
                if (PatchIatEntry(mb, "USER32.dll", "GetRawInputData", (void*)HookGrid, (void**)&g_origGrid)) nGrid++;
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
    Log("IAT hook: 模块 %d 个 | GetAsyncKeyState=%d GetKeyboardState=%d GetRawInputData=%d", nMod, nGaks, nGks, nGrid);
}

// =====================================================================================
// 【第 1 步·只观察】队列虚表 hook：截获"游戏那条 DIRECT 队列"的指针
// -------------------------------------------------------------------------------------
// 目的：将来要把 41.5MB 的跨卡拷贝挪到我们自己的 copy 队列上（游戏回到 60fps、画质不变），
//       而"排序"需要在游戏队列上 Signal 围栏 —— 必须先拿到队列对象。
//       本步【只记录 + 打日志】，不 Signal、不改任何时序 ⇒ 出问题删掉即恢复。
// 开关：xess_proxy.queuehook.txt 写 1 才安装（默认不装，可做 kill switch）
// 说明：ExecuteCommandLists 在 ID3D12CommandQueue 的虚表里位置固定（COM 接口顺序），
//       用我们自己创建的 DIRECT 队列即可拿到同一张虚表，不需要扫内存找地址。
// =====================================================================================
// DX12 resize. A game list may still be open when the next evaluate arrives.
// Record before writing it, acknowledge only after ExecuteCommandLists returns.
// Keep queue references, not a shared cross-queue fence whose value can overtake
// earlier submissions. Fresh markers are issued only at a rebuild boundary.
namespace ResizeR1 {
struct Recording { const void* raw; const void* canonical; UINT64 serial; };
static Recording pending[64]{};
static ComPtr<ID3D12CommandQueue> submitted[16];
static ComPtr<ID3D12Fence> gameMarker; // retain the last marker on timeout
static SRWLOCK lock = SRWLOCK_INIT;
static std::atomic<UINT64> serial{0};
static std::atomic<unsigned> outstanding{0};
static std::atomic<bool> lost{false};
static std::atomic<unsigned> captures{0};
static std::atomic<UINT64> epoch{0};
static std::atomic_flag evaluating = ATOMIC_FLAG_INIT;
struct Evaluation {
    bool acquired = !evaluating.test_and_set();
    ~Evaluation() { if (acquired) evaluating.clear(); }
};
struct Capture {
    bool active = false;
    explicit Capture(UINT64 ticket) {
        captures.fetch_add(1);
        active = !g_netRebuilding.load() && ticket == epoch.load() && !g_hardFail;
        if (!active) captures.fetch_sub(1);
    }
    ~Capture() { if (active) captures.fetch_sub(1); }
};
static void record(ID3D12GraphicsCommandList* list) {
    if (!list || lost.load()) return;
    const void* canonical = MvPairCanon(list);
    AcquireSRWLockExclusive(&lock);
    Recording* dest = nullptr;
    for (auto& e : pending) {
        if (!e.raw) { if (!dest) dest = &e; continue; }
        if (e.raw == list || (canonical && e.canonical == canonical)) { dest = &e; break; }
    }
    if (!dest) lost.store(true);
    else {
        if (!dest->raw) outstanding.fetch_add(1);
        *dest = {list, canonical, ++serial};
    }
    ReleaseSRWLockExclusive(&lock);
}
static void after(UINT64 before, ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (!before || !outstanding.load() || !q || !lists) return;
    // A wrapper can submit the unwrapped pointer. Do not call into the runtime
    // while holding the tracking lock. Both queue hooks can see the same batch.
    ComPtr<ID3D12CommandQueue> hold(q);
    AcquireSRWLockExclusive(&lock);
    for (UINT i=0; i<n && outstanding.load(); ++i) {
        const void* list = lists[i];
        if (!list) continue;
        for (auto& e : pending) {
            if (!e.raw || e.serial > before || (list != e.raw && list != e.canonical)) continue;
            bool found = false;
            for (auto& queue : submitted) {
                if (queue.Get() == q) { found = true; break; }
                if (!queue) { queue.Attach(hold.Detach()); found = true; break; }
            }
            if (!found) lost.store(true);
            e = {};
            outstanding.fetch_sub(1);
        }
    }
    ReleaseSRWLockExclusive(&lock);
}
}

typedef void (*PFN_ECL)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
static PFN_ECL        g_origECL      = nullptr;
static volatile LONG  g_eclCalls     = 0;
static volatile PVOID g_gameQueuePtr = nullptr;
static bool           g_eclInstalled = false;

static void XferMaybeKick(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists);   // 前向声明（定义在下方）


static void HookPresentECL(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
static void HookECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    const auto recordedBefore = ResizeR1::serial.load();
    MvPairHit hits[8];
    const int nhit = (q != g_worker.q.Get() && q != g_bpQ.Get() && q != g_xqQ.Get())
        ? MvPairConsume(n, lists, hits) : 0;
    const F9Id::AHits f9Hits = F9Id::ExecuteOriginal(q, n, lists, g_origECL, g_origECL == &HookPresentECL);
    F9Id::ForwardScope f9IndependentPost;       // 旧 MV/Xfer 及派生提交不继承本次转发上下文
    for (int i = 0; i < nhit; ++i) MvPairSignal(q, hits[i]);
    ResizeR1::after(recordedBefore,q,n,lists);
    XferMaybeKick(q, n, lists);                  // 旧颜色路径的提交记号，与 MV 独立
    F9Id::AfterExecute(f9Hits);
    LONG c = InterlockedIncrement(&g_eclCalls);
    if (!g_gameQueuePtr) {
        g_gameQueuePtr = q;
        Log("QUEUEHOOK: 首次截获队列 %p（本次提交 %u 条 list）", (void*)q, n);
    }
    if ((c % 3000) == 0)
        Log("QUEUEHOOK[帧%d] 已观察 %ld 次提交 | 游戏队列=%p", (int)g_frame, c, g_gameQueuePtr);
}

static void InstallQueueHook(bool autoIfMissing = false) {
    if (g_eclInstalled || g_origECL) return;
    std::string p = ModuleDir() + "xess_proxy.queuehook.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, p.c_str(), "r") != 0 || !f) {
        if (!autoIfMissing || g_queueHookCfgExplicitOff) {
            Log("QUEUEHOOK: 未启用（没有 %s）", p.c_str());
            return;
        }
        Log("QUEUEHOOK: 未配置 xess_proxy.queuehook.txt，自动启用");
    } else {
        char b[8] = { 0 }; size_t rd = fread(b, 1, 7, f); fclose(f);
        if (rd == 0 || b[0] != '1') {
            if (rd > 0 && b[0] == '0') g_queueHookCfgExplicitOff = true;
            Log("QUEUEHOOK: 未启用（文件内容不是 1）");
            return;
        }
    }
    if (!g_worker.q) { Log("QUEUEHOOK: worker 队列还没建好，放弃"); return; }

    void** vt = *(void***)g_worker.q.Get();
    if (!vt) { Log("QUEUEHOOK: 拿不到虚表，放弃"); return; }
    const int kIdx = 10;   // IUnknown(3) + ID3D12Object(4) + ID3D12DeviceChild(1) + Update/CopyTileMappings(2) = 10
    if (!vt[kIdx]) { Log("QUEUEHOOK: 槽位[%d] 为空，放弃", kIdx); return; }

    HMODULE hm = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)vt[kIdx], &hm) || !hm) { Log("QUEUEHOOK: 定位模块失败，放弃"); return; }
    char mod[MAX_PATH] = { 0 }; GetModuleFileNameA(hm, mod, MAX_PATH);
    Log("QUEUEHOOK: 虚表=%p 槽位[%d]=%p 所属模块=%s", (void*)vt, kIdx, vt[kIdx], mod);

    DWORD old = 0;
    if (!VirtualProtect(vt, sizeof(void*) * (kIdx + 1), PAGE_READWRITE, &old)) {
        Log("QUEUEHOOK: 改内存保护失败，放弃"); return;
    }
    g_origECL = (PFN_ECL)vt[kIdx];
    vt[kIdx] = (void*)&HookECL;
    VirtualProtect(vt, sizeof(void*) * (kIdx + 1), old, &old);
    g_eclInstalled = true;
    F9Id::observerReady.store(true);
    Log("QUEUEHOOK: 已安装（第 1 步：只观察，不改时序）");
}

// =====================================================================================
// 【C4 方案A · S1】present 队列 ECL 观察钩子（只 log，不改时序）
// -------------------------------------------------------------------------------------
// round-04 已定：present 队列(0x1be16e24d40) ≠ FSR dispatch 队列，且现 InstallQueueHook
// 用 g_worker.q 虚表只截到 dispatch 队列、没截到 present 队列 ⇒ present 队列是另一张虚表。
// S1 = 换挂 present 队列【自己的】ExecuteCommandLists 虚表槽10，只观察（无 Signal/无 compute）。
// 开关：无。addon 每帧 AmdNrSetPresentQueue 交指针，首次交到即装；失败无害。
// =====================================================================================
static volatile PVOID g_presentQueue         = nullptr;   // addon 交来的 present 队列原生指针（S0 填、S1 用）
static PFN_ECL        g_origPresentECL       = nullptr;
static volatile LONG  g_presentEclCalls      = 0;
static bool           g_presentHookInstalled  = false;

// ===== C4-S3：compute 转换(28/10→87) + 落槽（present 队列）=====
static volatile LONG  g_bbPending = 0;              // 1 = BbHandoff 已交 T_src，等 present flush 后 compute
static volatile PVOID g_bbTex = nullptr;            // addon 交来的 T_src 原生句柄
static volatile LONG  g_bbFrame = -1;               // 对应帧号
static bool g_bbRayReconstruction = false;
static bool g_rrActive = false;
static bool g_rrDirectPacked = false; // protected by g_c4Lock; OpenRR unified into g_mvHist[8]/g_depthHist[8]
static bool g_rrEvalSeen = false;     // protected by g_c4Lock; fallback path saw RR eval on this frame
static LONG g_rrPresentFrame = -1;  // protected by g_c4Lock; each RR frame allows one Present
static int  g_rrMissRun = 0;        // protected by g_c4Lock; consecutive Presents without RR before hiding overlay
static ComPtr<ID3D12CommandAllocator>    g_bbAl[3];    // compute list 分配器（2026-11-13 方案2 C4三套轮转：单套会在上一帧没跑完时 Reset 失败 → 整帧丢弃）
static ComPtr<ID3D12GraphicsCommandList> g_bbCl[3];    // 我们的 compute 转换 list（提交到 present 队列；2026-11-13 方案2 C4三套轮转）
static int      g_bbAi = 0;                            // 3 套轮转指针（2026-11-13 方案2 C4三套轮转，沿用 g_xqAi 先例）
static UINT64   g_bbFvUsed[3] = { 0, 0, 0 };           // 每套上次登记的完成围栏值（2026-11-13 方案2 C4三套轮转，沿用 g_xqFvUsed 先例）
static ComPtr<ID3D12Fence>               g_bbFe;    // compute list 完成围栏（2026-11-13 方案2：仍只一个，不改成 3 个）
static UINT64        g_bbFv = 0;                      // 单调递增的信号计数（2026-11-13 方案2：仍只一个，不改成 3 个）
// r28 块2 延迟实现：g_bbFe 现在已定义（搜索"R28GetBbDone 实现"）
static UINT64 R28GetBbDone() { return g_bbFe ? g_bbFe->GetCompletedValue() : 0; }
// 2026-11-13 c4fix：C4 私有状态（只在 C4Kick 的重入守卫内读写）
static volatile LONG g_c4InKick = 0;                  // 阻断1：C4Kick 非阻塞重入守卫（0=空闲，1=有线程在 C4Kick 内）
static volatile LONG g_c4ReentrySkip = 0;             // 阻断1：守卫抢占失败次数（日志用）
static bool          g_bbBuilt = false;               // 阻断2：3 套 + fence 已整轮建成（替代"g_bbCl[2] 非空"作懒建判据，单套重建期间可安全置空）
static bool          g_bbBad[3] = { false, false, false };   // 阻断2：该套 list 失效（Close/Reset 失败），等其围栏完成后单独重建
static UINT64        g_bbSigOwed = 0;                 // 阻断3：Signal(g_bbFe) 失败时欠下的围栏值（0 = 不欠）
static ID3D12CommandQueue* g_bbSigOwedQ = nullptr;    // 阻断3：欠账发生在哪条队列（只在同一队列补打）
static volatile LONG g_c4DevLost = 0;                 // 阻断3：GetCompletedValue()==UINT64_MAX（设备已移除）→ C4 私有停用
// 2026-11-13 c4srv：T_src SRV 描述符缓存改为按 C4 套号 ai（0..2）索引，原来按 parity 只有 2 个。
//   g_bbLastHeap 记录该描述符写进的是哪个 g_heap：尺寸变化时 BuildResources 会新建 g_heap，新堆里该槽是空的，必须重写。
static ID3D12Resource*       g_bbLastTex[3]  = { nullptr, nullptr, nullptr };
static ID3D12DescriptorHeap* g_bbLastHeap[3] = { nullptr, nullptr, nullptr };

// =====================================================================================
// 【UI 自动开关 v4 · B1~B6 实现】
//   放在 C4 全局量之后：ClearC4State / C4GateAllows / C4TakePending 要直接读写 g_bbPending 一族。
//   本段之后的所有函数（HookPresentECL / C4Kick / BbHandoff / ProxyExecute / HotkeyThread）
//   都可以直接用这些设施；前面已声明过的（BformPresentShow / BformBDecode / WorkerMain 的 B 分支）
//   依赖 B0 段的前置声明。
// =====================================================================================

// ---------------- 日志分级（代码里原来只有 Log；这里按设计 §8 的调用点补三级薄封装） ----------------
static void LogFmtV(const char* tag, const char* fmt, va_list ap) {
    char buf[1024] = { 0 };
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    Log("%s%s", tag, buf);
}
// 设备级失联（不可恢复）。只有这类错误才允许把整条链判死（NrHardFail）；
// 普通 Present/Signal 失败（被遮挡、窗口最小化、WAS_STILL_DRAWING 等）不该关掉 NR。
static bool HrIsDeviceLost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG;
}
static void LogInfo(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); LogFmtV("[UIGATE] ", fmt, ap); va_end(ap);
}
static void LogWarn(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); LogFmtV("[UIGATE][WARN] ", fmt, ap); va_end(ap);
}
static void LogError(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); LogFmtV("[UIGATE][ERR] ", fmt, ap); va_end(ap);
}

// ---------------- 状态包读写（独占写 / 共享读） ----------------
static void UiGateFillSnap(UiGateStatePacket* snap) {
    AcquireSRWLockShared(&g_uiStateLock);
    *snap = g_uiState;
    ReleaseSRWLockShared(&g_uiStateLock);
}
static LONG UiGateReadState() {
    AcquireSRWLockShared(&g_uiStateLock);
    const LONG s = g_uiState.state;
    ReleaseSRWLockShared(&g_uiStateLock);
    return s;
}

// ---------------- B0/P3：硬错 ----------------
// v4 §8.1：第一次硬错记录原因 → 切 OFF → 关 C4 → 清理 → 卸覆盖层。之后所有入口都因 state==OFF 直通 real()。
static void NrHardFail(const char* reason) {
    if (InterlockedExchange(&g_hardFail, 1) != 0) return;   // 只处理第一次
    LogError("Hard fail: %s", reason ? reason : "-");
    AcquireSRWLockExclusive(&g_uiStateLock);
    g_uiState.state = UIG_OFF;
    g_uiState.epoch++;
    g_uiState.timestamp = GetTickCount64();
    ReleaseSRWLockExclusive(&g_uiStateLock);
    g_nrOn = false;                                   // 让既有早退路径也直接走 real()
    InterlockedExchange(&g_c4Enabled, 0);
    R28BumpEpoch(reason);                             // r28 块2：硬错 → 全环 SEALED
    ClearC4State();
    OverlayGateCancel("硬错");                         // ★ v4fix2：不允许再挂覆盖层
    HideOverlay();
}

// ---------------- 覆盖层（P16/P17/P18） ----------------
// 覆盖层内容就是 B 的 4K 画面（DComp 视觉贴游戏窗口）。所以"能不能贴"判断一次
// g_bpReady/g_bformOn/g_formStage：B 没在出画时贴上去只会是一张冻结旧画面（会盖住游戏菜单）。
static bool OverlayContentLive() {
    return BformPresentObjectsReady() && g_bformOn && g_bformStage >= 6 &&
           !g_bOutputBypassed.load(std::memory_order_acquire);
}
static void ApplyOverlay() {
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    // The Vulkan present callback publishes intent. Only the worker touches
    // the live DComp visual, except for control teardown after a verified pause.
    if (!g_vkOnWorkerThread) {
        {
            std::lock_guard lock(g_worker.m);
            g_worker.overlayUpdate = true;
        }
        if (g_vkWakeEv) SetEvent(g_vkWakeEv);
        g_worker.cv.notify_one();
        return;
    }
#endif
    // ★ v4fix2：串行化「判定 → SetContent → Commit」。原来没有锁：热路径（ProxyExecute / worker）
    //   和心跳线程都会进来，一次晚到的 Show 能把刚生效的 Hide 覆盖掉（UI 已经打开、旧画面又冒出来）。
    //   现在整个决策与 Commit 在同一把独占锁里，且显示路径在锁内【重新校验身份】，晚到的旧回调作废。
    AcquireSRWLockExclusive(&g_ovLock);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    const UINT64 gate = g_vkBPresentGate.load(std::memory_order_acquire);
    const bool presentAllowed = (gate & 1u) && gate == g_vkBLastPresentedGate &&
        g_vkBVisible.load(std::memory_order_acquire) &&
        g_vkBLastPresentedModeEpoch == InterlockedCompareExchange(&g_r28Epoch, 0, 0);
#else
    constexpr bool presentAllowed = true;
#endif
    const LONG desired = presentAllowed && !g_bOutputBypassed.load(std::memory_order_acquire)
        ? InterlockedCompareExchange(&g_overlayDesired, 0, 0) : 0;
    const LONG applied = InterlockedCompareExchange(&g_overlayApplied, 0, 0);
    if (desired == applied) { ReleaseSRWLockExclusive(&g_ovLock); return; }   // 已同步
    if (!BformPresentObjectsReady()) {
        // 对象没建好：不更新 applied → 下次调用自动重试（设计 §11 B8）
        static LONG w1 = 0;
        if (InterlockedIncrement(&w1) == 1) LogWarn("Overlay: 对象未就绪，desired=%ld 暂缓（之后自动重试）", desired);
        ReleaseSRWLockExclusive(&g_ovLock);
        return;
    }
    if (desired == 1 && !OverlayContentLive()) {
        // 期望显示但"没有可显示的实时内容"或"UI 闸门正在停止/关闭"：
        // 此时贴上去只会是一张冻结的旧 B 画面（正好盖住游戏菜单）。不更新 applied → 延后重试。
        static LONG w2 = 0;
        if (InterlockedIncrement(&w2) == 1) LogWarn("Overlay: 无实时内容或闸门未放行，延后到 B 恢复后自动挂载");
        ReleaseSRWLockExclusive(&g_ovLock);
        return;
    }
    if (desired == 1 && g_uiFeatureOn) {
        // ★ v4fix2 单一闸门的最后一关（锁内重读）：闸门武装时记的 epoch 必须仍是当前 epoch，
        //   且状态必须仍是 RUNNING/OBSERVE。STARTING / STOPPING / STOPPED / 换代 → 一律不挂。
        UiGateStatePacket s;
        UiGateFillSnap(&s);
        const LONG gateEp = InterlockedCompareExchange(&g_ovGateEpoch, 0, 0);
        if (s.state != UIG_RUNNING && s.state != UIG_OBSERVE) {
            static LONG w3 = 0;
            if (InterlockedIncrement(&w3) == 1)
                LogWarn("Overlay: 状态=%ld 非运行，放弃本次挂载（STARTING 贴上去就是旧画面）", (long)s.state);
            ReleaseSRWLockExclusive(&g_ovLock);
            return;
        }
        if ((LONG)s.epoch != gateEp) {
            static LONG w4 = 0;
            if (InterlockedIncrement(&w4) == 1)
                LogWarn("Overlay: epoch 已换代（武装=%ld 现在=%u），放弃本次挂载（旧回调晚到）", gateEp, s.epoch);
            ReleaseSRWLockExclusive(&g_ovLock);
            return;
        }
    }
    HRESULT hr = E_FAIL;
    if (g_bpUseHwndOverlay) {
        AcquireSRWLockExclusive(&g_bpOverlayStateLock);
        const bool showNow = (desired != 0) && BformGameWindowAllowsOverlay();
        const bool wantTopmost = BformGameWindowIsFocused();
        g_bpOverlayVisActual = showNow;
        g_bpOverlayTopmostActual = wantTopmost;
        hr = (g_bpOverlayHwnd && IsWindow(g_bpOverlayHwnd) &&
              PostMessageW(g_bpOverlayHwnd, kBpMsgUpdateOverlay, showNow ? 1 : 0, wantTopmost ? 1 : 0))
            ? S_OK : E_FAIL;
        ReleaseSRWLockExclusive(&g_bpOverlayStateLock);
    } else {
        if (desired == 1) hr = g_bpVisual->SetContent((IUnknown*)g_bpSc.Get());
        else              hr = g_bpVisual->SetContent(nullptr);
        if (SUCCEEDED(hr)) hr = g_bpDcomp->Commit();
    }
    if (SUCCEEDED(hr)) {
        InterlockedExchange(&g_overlayApplied, desired);
        Log("BFORM-P: 覆盖层 %s（stage=%d）", desired ? "显示" : "卸载", g_bformStage);   // 保留原日志口径
        LogInfo("Overlay %s (desired=%ld applied=%ld)", desired ? "shown" : "hidden", desired, (long)desired);
    } else {
        LogError("Overlay Commit failed: 0x%08X（applied 不更新，下次重试）", (unsigned)hr);
    }
    ReleaseSRWLockExclusive(&g_ovLock);
}
static void ShowOverlay() { InterlockedExchange(&g_overlayDesired, 1); ApplyOverlay(); }
static void HideOverlay() { InterlockedExchange(&g_overlayDesired, 0); ApplyOverlay(); }

// ---------------- C4 闸门（P13/P14/P15） ----------------
// 双重闸门：BbHandoff 入口 + C4Kick 消费都看这里；pending 的读写一律在 g_c4Lock 独占下做。
static bool C4GateAllows() {
    if (!g_c4Enabled) return false;
    if (!g_uiFeatureOn) return true;
    const LONG st = UiGateReadState();
    return !(st == UIG_OFF || st == UIG_STOPPING || st == UIG_STOPPED);
}
static bool C4TakePending() {
    bool got = false;
    AcquireSRWLockExclusive(&g_c4Lock);
    if (InterlockedCompareExchange(&g_bbPending, 0, 1) == 1) got = true;
    ReleaseSRWLockExclusive(&g_c4Lock);
    return got;
}
static void C4RestorePending() {
    AcquireSRWLockExclusive(&g_c4Lock);
    InterlockedCompareExchange(&g_bbPending, 1, 0);
    ReleaseSRWLockExclusive(&g_c4Lock);
}
static void C4DropPending() {
    AcquireSRWLockExclusive(&g_c4Lock);
    InterlockedExchange(&g_bbPending, 0);
    ReleaseSRWLockExclusive(&g_c4Lock);
}
static void ClearC4State() {
    AcquireSRWLockExclusive(&g_c4Lock);
    InterlockedExchange(&g_bbPending, 0);
    g_bbFrame = -1;
    g_rrPresentFrame = -1;
    g_rrMissRun = 0;
    // g_bbTex 是 addon 交来的原生句柄，本文件从未 AddRef 它
    // ⇒ 只能断引用，不能像设计伪代码那样 Release()（那会过度释放别人的资源）。
    g_bbTex = nullptr;
    g_bbPairedHudlessTex = nullptr;
    ReleaseSRWLockExclusive(&g_c4Lock);
    LogInfo("C4 state cleared");
}

// ---------------- B2/P10：停止边界 ----------------
// 设计原意：打固定围栏等所有 GPU 任务落地。本链路不改 g_worker.fv（那是 worker 自己记账的），
// 只等"当前已登记的信号值"被 GPU 追平，有界 3 秒；超时只告警不硬错（不把慢机器判死）。
static bool CaptureStopBoundary() {
    NrR3::log("capture.stop.begin");
    ClearC4State();
    if (!g_worker.q || !g_worker.fe) { LogInfo("Stop boundary: worker 围栏未就绪，跳过等待"); return true; }
    const UINT64 need = g_worker.fv;
    if (!need) return true;
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        const UINT64 done = g_worker.fe->GetCompletedValue();
        if (done == UINT64_MAX) {
            Log("Stop boundary: device status game=0x%08X worker=0x%08X",
                unsigned(g_dev ? g_dev->GetDeviceRemovedReason() : E_POINTER),
                unsigned(g_worker.dev ? g_worker.dev->GetDeviceRemovedReason() : E_POINTER));
            NrHardFail("Fence device lost (stop boundary)"); return false;
        }
        if (done >= need) break;
        if ((GetTickCount64() - t0) > (ULONGLONG)g_uiDrainWarnMs) {
            LogWarn("Stop boundary: worker 围栏等待超时 %llu ms（completed=%llu need=%llu）→ 继续切 STOPPED",
                    (unsigned long long)(GetTickCount64() - t0), (unsigned long long)done, (unsigned long long)need);
            return false;
        }
        SwitchToThread();
    }
    LogInfo("Stop boundary: worker GPU 已排空（completed>=%llu）", (unsigned long long)need);
    return true;
}

// ---------------- B1/P5：租约 + 闸门 ----------------
// 无条件先 +1（与 UiGateAutoLeave 的 -1 严格配对，特性关掉时也不会漏账）；
// 特性未启用时不读状态包、不拿共享锁，行为与旧版完全一致。
static bool UiGateEnter(UiGateStatePacket* snap) {
    InterlockedIncrement(&g_uiState.inFlight);
    if (!g_uiFeatureOn) {
        if (snap) { snap->state = UIG_RUNNING; snap->epoch = 0; snap->attempt = 0; snap->minFrame = 0; }
        return true;
    }
    MemoryBarrier();                                    // 确保 +1 对状态读取可见（设计 §3.2 步骤 2）
    UiGateStatePacket s;
    UiGateFillSnap(&s);
    if (snap) *snap = s;
    const LONG st = s.state;
    if (st == UIG_OFF || st == UIG_STOPPING || st == UIG_STOPPED) {
        // 设计 §3.2 是在这里就地 -1 再 return false。本实现把 -1 交给调用方的
        // UiGateAutoLeave 析构统一做 —— 只有一处 -1，才不会出现"进入时减一次、退出又减一次"的负计数。
        return false;                                    // 调用方走 real()
    }
    if (st == UIG_OBSERVE) {
        // 设计 §2.1 说 OBSERVE「只记日志，不改行为」，§3.2 伪代码却写 OBSERVE 也直通 real() ——
        // 两处冲突。这里按 §2.1 实施（放行 = 不改变现役行为），否则观察模式会直接把 NR 关掉。
        static LONG obs = 0;
        const LONG o = InterlockedIncrement(&obs);
        if (o == 1 || (o % 600) == 0) LogInfo("OBSERVE：放行第 %ld 帧（本模式不改行为）", o);
    }
    return true;                                         // RUNNING / STARTING
}
static void UiGateLeave() {
    InterlockedDecrement(&g_uiState.inFlight);
}
// 热路径只读闸门：WorkerMain 的 B 分支、ProxyExecute 的 bPresenting 都用它
static bool UiGateAllowsNr() {
    if (!g_uiFeatureOn) return true;
    const LONG st = UiGateReadState();
    return !(st == UIG_OFF || st == UIG_STOPPING || st == UIG_STOPPED);
}

// ---------------- B2/P8：RUNNING / STARTING → STOPPING ----------------
static void UiOpenDetected() {
    AcquireSRWLockExclusive(&g_uiStateLock);
    const LONG prevSt = g_uiState.state;
    if (prevSt != UIG_RUNNING && prevSt != UIG_STARTING) {   // 不在运行/预热态，忽略
        ReleaseSRWLockExclusive(&g_uiStateLock);
        return;
    }
    g_uiState.state = UIG_STOPPING;
    g_uiState.epoch++;
    g_uiState.primeLeft = 0;
    g_uiState.timestamp = GetTickCount64();
    // inFlight 不改：等自然归零（设计 §5.1 步骤 2）
    const UINT ep = g_uiState.epoch;
    ReleaseSRWLockExclusive(&g_uiStateLock);
    InterlockedExchange(&g_c4Enabled, 0);               // P13：停止期间关 C4（BbHandoff / C4Kick 双重闸门）
    NrR3::log("ui.stopping");
    LogInfo("UI opened, state %s -> STOPPING, epoch=%u",
            prevSt == UIG_STARTING ? "STARTING" : "RUNNING", ep);
    // ★ P0② 修复（v4fix1）：原版只置 STOPPING 不 HideOverlay，导致 UI 已打开但旧 B 画面仍盖住菜单。
    //   进 STOPPING 即立即 desired=0：DComp SetContent(nullptr)+Commit 同步卸载，确认成功才 applied=0。
    //   ApplyOverlay 内 Commit 失败不更新 applied → 下次心跳自动重试（设计 §11 B8）。
    // ★ v4fix2：同时【撤销显示 pending】并让本代不再武装 —— 否则一个已在途的 show 会在
    //   UI 打开后把旧画面重新贴上来（"UI 已开、菜单被旧画面盖住"的另一条路径）。
    OverlayGateCancel("UI 打开：立即取消 pending 显示并切回直通");
    InterlockedExchange(&g_uiPrimeLastSeq, -1);
    InterlockedExchange(&g_ovGateShownEpoch, -1);
    HideOverlay();
}

// ---------------- B2/P9：STOPPING → STOPPED ----------------
static void CheckDrained() {
    UiGateStatePacket snap;
    UiGateFillSnap(&snap);
    if (snap.state != UIG_STOPPING) return;
    const LONG lease = InterlockedCompareExchange(&g_uiState.inFlight, 0, 0);
    if (lease > 0) {                                    // 还有任务在飞：等待
        const ULONGLONG elapsed = GetTickCount64() - snap.timestamp;
        // ★ 逃生阀（实现补充，设计里没有）：若游戏其实已经恢复出帧（调用间隔很小）而租约一直归不了零，
        //   说明"UI 开了一下又关、但我们已进 STOPPING"；这时继续等只会永久停在 STOPPING（每帧 deny）。
        //   超过 5 秒且调用已恢复 → 直接补回 RUNNING（换代，让旧令牌一起过期）。
        const LONGLONG lastTick2 = InterlockedCompareExchange64(&g_g0LastTick, 0, 0);
        const LONGLONG gap2 = lastTick2 ? ((LONGLONG)GetTickCount64() - lastTick2) : 0;
        if (elapsed > 5000 && gap2 >= 0 && gap2 < (LONGLONG)g_uiOpenThrMs) {
            AcquireSRWLockExclusive(&g_uiStateLock);
            if (g_uiState.state == UIG_STOPPING) {
                g_uiState.state = UIG_RUNNING;
                g_uiState.epoch++;
                g_uiState.attempt++;
                g_uiState.minFrame = (UINT)(g_frame > 0 ? g_frame : 0);
                g_uiState.timestamp = GetTickCount64();
                const UINT epEsc = g_uiState.epoch;
                ReleaseSRWLockExclusive(&g_uiStateLock);
                InterlockedExchange(&g_c4Enabled, 1);
                LogWarn("STOPPING 排空超 %llu ms 但调用已恢复（gap=%lld ms）→ 逃生阀：直接回 RUNNING，epoch=%u",
                        (unsigned long long)elapsed, gap2, (unsigned)epEsc);
                return;
            }
            ReleaseSRWLockExclusive(&g_uiStateLock);
        }
        if (elapsed > (ULONGLONG)g_uiDrainWarnMs) {
            static ULONGLONG lastW = 0;
            const ULONGLONG now = GetTickCount64();
            if ((now - lastW) >= 1000) {
                lastW = now;
                LogWarn("STOPPING timeout %llu ms, inFlight=%d", (unsigned long long)elapsed, (int)lease);
            }
        }
        return;
    }
    // 租约已归零：先落状态（防并发重复进边界），再在锁外做 GPU 边界。
    // ★ 设计 §5.2 伪代码把 CaptureStopBoundary() 写在独占锁内：本链路边界最长等 3 秒，
    //   持锁会让游戏线程的 UiGateEnter 卡 3 秒（表现就是一次大卡顿），所以挪到锁外。
    AcquireSRWLockExclusive(&g_uiStateLock);
    if (!(g_uiState.state == UIG_STOPPING && g_uiState.inFlight == 0)) {
        ReleaseSRWLockExclusive(&g_uiStateLock);
        return;
    }
    g_uiState.state = UIG_STOPPED;
    g_uiState.timestamp = GetTickCount64();
    ReleaseSRWLockExclusive(&g_uiStateLock);
    const bool boundaryOk = CaptureStopBoundary();      // 清 C4 + 等 GPU 排空（P10）
    NrR3::log("capture.stop.end ok=%d",int(boundaryOk));
    InterlockedExchange(&g_c4Enabled, 1);               // 开关回 1；STOPPED 状态本身仍拦住 C4
    // ★ P0② 修复（v4fix1）：原版在 STOPPED 后调 ShowOverlay()，这是照抄设计 §5.2 L313-323 的错误。
    //   覆盖层内容是 B 的实时画面；NR 已停时贴上去只会是冻结旧画面盖住游戏菜单（P0② 主因）。
    //   正确行为：STOPPED 保持 hidden（HideOverlay 已在进 STOPPING 时调过，desired=0）。
    //   覆盖层在 STARTING→RUNNING 预热完成后由 OnPresentSuccess 的单一闸门重新挂载。
    // ★ v4fix2：到 STOPPED 时把显示 pending 一并撤销（不允许带着旧武装进下一轮预热）。
    OverlayGateCancel("已排空到 STOPPED");
    LogInfo("Drained, state STOPPING -> STOPPED（boundary=%d）", boundaryOk ? 1 : 0);
}

// ---------------- B2/P11：STOPPED → STARTING ----------------
static void UiCloseDetected() {
    AcquireSRWLockExclusive(&g_uiStateLock);
    if (g_uiState.state != UIG_STOPPED) { ReleaseSRWLockExclusive(&g_uiStateLock); return; }
    const ULONGLONG elapsed = GetTickCount64() - g_uiState.timestamp;
    if (elapsed < (ULONGLONG)g_uiResumeCoolMs) {        // cooldown（设计 §5.3 步骤 2）
        ReleaseSRWLockExclusive(&g_uiStateLock);
        static ULONGLONG lastCoolLog = 0;               // 心跳 40ms 一次，这条日志节流到 1 秒一条
        const ULONGLONG nowT = GetTickCount64();
        if ((nowT - lastCoolLog) >= 1000) {
            lastCoolLog = nowT;
            LogInfo("Cooldown %llu ms（<%ld ms）, skip resume", (unsigned long long)elapsed, (long)g_uiResumeCoolMs);
        }
        return;
    }
    if (!g_nrOn || g_hardFail) {                        // NR 总开关 / 硬错（设计 §5.3 步骤 3）
        ReleaseSRWLockExclusive(&g_uiStateLock);
        static ULONGLONG lastSkipLog = 0;
        const ULONGLONG nowT2 = GetTickCount64();
        if ((nowT2 - lastSkipLog) >= 1000) {
            lastSkipLog = nowT2;
            LogInfo("g_nrOn=false 或 hardFail=1, skip resume");
        }
        return;
    }
    g_uiState.state = UIG_STARTING;
    g_uiState.epoch++;
    g_uiState.attempt++;
    g_uiState.primeLeft = g_uiPrimeFrames;              // 4 帧预热
    g_uiState.minFrame = (UINT)(g_frame > 0 ? g_frame : 0);
    g_uiState.timestamp = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_worker.m);
        g_worker.forceHistoryReset = true;
    }
    // 设计 §5.3 步骤 4 还有一句 inFlight = 0。这里【不写】：此时若已有新一帧拿了租约，
    // 强行清零会让那个 -1 把计数打成负数（配对铁律）。CheckDrained 已保证进 STOPPED 时它是 0。
    const UINT ep = g_uiState.epoch, at = g_uiState.attempt;
    ReleaseSRWLockExclusive(&g_uiStateLock);
    InterlockedExchange(&g_c4Enabled, 1);
    // ★ v4fix2：进 STARTING = 重新预热。撤销上一代遗留的显示 pending、清掉"已计入预热的序号"，
    //   并保证覆盖层此刻是隐藏的（本轮必须先看到有效新帧 + fence 才允许再挂）。
    OverlayGateCancel("UI 关闭：重新预热");
    InterlockedExchange(&g_uiPrimeLastSeq, -1);
    InterlockedExchange(&g_ovGateShownEpoch, -1);
    HideOverlay();
    NrR3::log("ui.starting epoch=%u attempt=%u",ep,at);
    LogInfo("UI closed, state STOPPED -> STARTING, epoch=%u, attempt=%u", ep, at);
}

// ---------------- v4fix2：单一显示闸门（替代原 B2/P12 的"每次 Present 递减 primeLeft"） ----------------
// 原实现的两个毛病（已由现场日志证实）：
//   ① 对每一次 Present 成功都递减 primeLeft —— 包括 STARTING 期间那些"还没有新内容"的帧；
//   ② 递减到 0 就立刻 ShowOverlay —— 而那一刻贴上去的仍是进 UI 前最后一帧（旧交换链内容）。
// 现在的语义：
//   · 只有"有效新 epoch 新帧"的 B present 才推进预热计数（BformBDecode 已发布身份 + 解码序号）；
//   · 预热到 0 只把状态推进 RUNNING 并【武装】闸门，不显示；
//   · 闸门要再等【下一次】同 epoch 有效 B present，且它对应的出画 fence 已落地（非阻塞），
//     再重读 state/epoch/NR/stage/窗口 才 ApplyOverlay —— 即"多等一帧 compositor 裕量"。
static void OverlayGateArm(UINT epoch) {
    InterlockedExchange(&g_ovGateEpoch, (LONG)epoch);
    InterlockedExchange64(&g_ovGateFence, 0);
    InterlockedExchange64(&g_ovGateArmTick, (LONGLONG)GetTickCount64());
    InterlockedExchange(&g_ovGateArm, 1);
    LogInfo("Overlay gate: armed (epoch=%u) —— 等下一次同代有效 B present + fence 落地", epoch);
}
static void OverlayGateCancel(const char* why) {
    const LONG was = InterlockedExchange(&g_ovGateArm, 0);
    InterlockedExchange64(&g_ovGateFence, 0);
    if (was == 1) LogInfo("Overlay gate: cancelled（%s）", why ? why : "-");
}
// 非阻塞判定：任一条件不满足就保持隐藏并下帧再试（绝不阻塞游戏线程 / 不无界等待）。
static void OverlayGateTick() {
    if (!g_uiFeatureOn) return;
    if (InterlockedCompareExchange(&g_ovGateArm, 0, 0) != 1) return;
    UiGateStatePacket snap;
    UiGateFillSnap(&snap);
    // ★ 核心修复：STARTING 一律不挂（这正是"UI 退出后闪冻结旧画面"的入口）
    if (snap.state != UIG_RUNNING && snap.state != UIG_OBSERVE) {
        OverlayGateCancel("状态不是运行态");
        HideOverlay();
        return;
    }
    const LONG ep = InterlockedCompareExchange(&g_ovGateEpoch, 0, 0);
    if ((LONG)snap.epoch != ep) { OverlayGateCancel("epoch 已换代（旧回调晚到）"); return; }
    const LONGLONG armedRaw = InterlockedCompareExchange64(&g_ovGateArmTick, 0, 0);
    const ULONGLONG armed = (ULONGLONG)armedRaw;
    const ULONGLONG waited = armed ? (GetTickCount64() - armed) : 0;
    const LONGLONG needRaw = InterlockedCompareExchange64(&g_ovGateFence, 0, 0);
    if (needRaw == 0) {
        // 武装之后还没见到"有效新帧出画"：保持隐藏；有时限（无新内容不无界等待，下次有效帧会自动再武装）
        return;
    }
    if (g_bpFe) {
        const UINT64 done = g_bpFe->GetCompletedValue();
        if (done == UINT64_MAX) { NrHardFail("Fence device lost (overlay gate)"); return; }
        if (done < (UINT64)needRaw) {
            if (waited > (ULONGLONG)g_uiGateWaitMs) { OverlayGateCancel("出画 fence 超时未落地（保持隐藏）"); }
            else {
                static LONG hold = 0;
                if ((InterlockedIncrement(&hold) % 60) == 1)
                    LogInfo("Overlay gate: 等出画 fence 落地（done=%llu need=%llu 已等 %llu ms，保持隐藏）",
                            (unsigned long long)done, (unsigned long long)needRaw, (unsigned long long)waited);
            }
            return;
        }
    }
    // ---- 重读全部前置条件（不信任任何更早的快照）----
    if (!g_nrOn || g_hardFail)                    { OverlayGateCancel("NR 已关 / 硬错"); HideOverlay(); return; }
    if (IsOptiScalerMenuOpen())                   { OverlayGateCancel("OptiScaler 菜单打开中"); HideOverlay(); return; }
    if (!OverlayContentLive())                    { return; }
    if (!UiGateAllowsNr())                        { return; }
    if (!g_gameHwnd || !IsWindow(g_gameHwnd) || IsIconic(g_gameHwnd)) {
        OverlayGateCancel("窗口不可见（最小化/已销毁）");
        return;
    }
    InterlockedExchange(&g_ovGateArm, 0);                 // 一次性：挂上即撤销武装
    InterlockedExchange64(&g_ovGateFence, 0);
    InterlockedExchange(&g_ovGateShownEpoch, ep);
    LogInfo("Overlay gate: 条件满足 → 挂载（epoch=%ld fence=%lld 等 fence %llu ms）",
            ep, (long long)needRaw, (unsigned long long)waited);
    ShowOverlay();
}

// 预热推进 + 闸门武装/驱动（唯一入口）。fromB=false 表示"非 B 出画的 Present 成功"
// （游戏交换链的 Present 钩子；2077 用 pColor 底图时它根本不会被调用）。
static void UiPrimeStep(bool fromB) {
    if (!g_uiFeatureOn) return;
    UiGateStatePacket snap;
    UiGateFillSnap(&snap);
    if (snap.state == UIG_STARTING) {
        if (!fromB) return;                                   // 非 B 出画：不计入 B 的预热
        const LONG seq  = InterlockedCompareExchange(&g_bDecSeq, 0, 0);
        const LONG last = InterlockedCompareExchange(&g_uiPrimeLastSeq, 0, 0);
        const LONG epB  = InterlockedCompareExchange(&g_bDecEpoch, 0, 0);
        const LONG frB  = InterlockedCompareExchange(&g_bDecFrame, 0, 0);
        if (seq <= 0 || seq == last || frB < 0) return;        // 没有新的有效解码：本帧不计入预热
        if ((UINT)epB != snap.epoch) {                         // 换代之前的槽位：不计入
            static int pe = 0;
            if ((pe++ % 30) == 0)
                LogInfo("Prime: 解码身份 epoch=%ld ≠ 当前 %u → 本帧不计入预热", epB, snap.epoch);
            return;
        }
        if ((UINT)frB < snap.minFrame) return;                 // 帧号下限（令牌已校验，这里双保险）
        InterlockedExchange(&g_uiPrimeLastSeq, seq);
        const LONG left = InterlockedDecrement(&g_uiState.primeLeft);
        if (left > 0) { LogInfo("Priming %d/%d（有效新帧 seq=%ld frame=%ld）",
                                (int)(g_uiPrimeFrames - left), (int)g_uiPrimeFrames, seq, frB); return; }
        if (left < 0) { InterlockedExchange(&g_uiState.primeLeft, 0); return; }   // 别把计数打成负数
        // 预热完成 → 只推进状态机 + 武装闸门（★ 不再直接 ShowOverlay）
        AcquireSRWLockExclusive(&g_uiStateLock);
        if (g_uiState.state == UIG_STARTING && g_uiState.primeLeft == 0) {
            g_uiState.state = UIG_RUNNING;
            g_uiState.timestamp = GetTickCount64();
            const UINT ep2 = g_uiState.epoch;
            ReleaseSRWLockExclusive(&g_uiStateLock);
            NrR3::log("ui.running epoch=%u",ep2);
            LogInfo("Priming done（%d 帧有效新帧）, state STARTING -> RUNNING, epoch=%u", (int)g_uiPrimeFrames, ep2);
            OverlayGateArm(ep2);
        } else {
            ReleaseSRWLockExclusive(&g_uiStateLock);
        }
        return;
    }
    if (snap.state != UIG_RUNNING && snap.state != UIG_OBSERVE) {
        OverlayGateCancel("状态离开运行态");
        return;
    }
    if (!fromB) return;                                       // 非 B 出画：不驱动 B 覆盖层
    // RUNNING / OBSERVE：覆盖层当前没挂着、且本代还没显示过 → 重新武装（自愈，UI 反复开关也适用）
    // ★ 只在【未武装】时武装：已武装时绝不能重置 fence —— 否则每帧都把"要等的出画围栏"推到最新一帧，
    //   永远追不上（fence 目标随时间前进），覆盖层会一直挂不上。武装一次、fence 填一次，然后等它落地。
    const LONG shown   = InterlockedCompareExchange(&g_ovGateShownEpoch, 0, 0);
    const LONG applied = InterlockedCompareExchange(&g_overlayApplied, 0, 0);
    if (InterlockedCompareExchange(&g_ovGateArm, 0, 0) != 1 &&
        applied != 1 && shown != (LONG)snap.epoch) {
        OverlayGateArm(snap.epoch);
    }
    if (InterlockedCompareExchange(&g_ovGateArm, 0, 0) == 1 &&
        InterlockedCompareExchange64(&g_ovGateFence, 0, 0) == 0) {
        // 用【本次有效出画】的出画围栏值当 target：等它完成 = 这一帧确实已经落到交换链后缓冲里
        InterlockedExchange64(&g_ovGateFence, (LONGLONG)g_bpFv);
        InterlockedExchange64(&g_ovGateArmTick, (LONGLONG)GetTickCount64());
    }
    OverlayGateTick();
}

// ---------------- B2/P12：STARTING → RUNNING ----------------
// ★ v4fix2：签名保持不变（Detour_Present / 游戏交换链的调用点不动），语义改为"非 B 出画"：
//   它不再递减 B 的预热计数，也不再直接挂覆盖层 —— 显示只有 OverlayGateTick 一条出路。
static void OnPresentSuccess() {
    UiGateNoteGamePresent();
    UiPrimeStep(false);
}
// ★ v4fix2：B 自己那条出画链 Present 成功时调用（BformPresentFrame / BformPPStage2）
static void OnBPresentSuccess() {
    InterlockedExchange64(&g_bPresFv, (LONGLONG)g_bpFv);
    InterlockedExchange64(&g_bPresTick, (LONGLONG)GetTickCount64());
    UiPrimeStep(true);
}

// ---------------- B1/P6：令牌发布 ----------------
// 发布协议（设计 §4.2）：清 valid → 写全部字段 → MemoryBarrier → 置 valid。
static void UiPublishSlot(int slot, int frame, ID3D12Resource* outputTex, UINT64 readyFence, float jx, float jy) {
    if (slot < 0 || slot >= K) return;
    BformSlotTag* tag = &g_slotTag[slot];
    InterlockedExchange(&tag->valid, 0);                // 1. 先清发布门（防复用时被提前读）
    UINT ep = 0, at = 0;
    if (g_uiFeatureOn) {
        AcquireSRWLockShared(&g_uiStateLock);
        ep = g_uiState.epoch; at = g_uiState.attempt;
        ReleaseSRWLockShared(&g_uiStateLock);
    }
    tag->epoch = ep;
    tag->attempt = at;
    tag->frame = frame;
    tag->jx = jx; tag->jy = jy;                         // 面单原有意义（该帧 jitter），随包一起发布
    tag->readyFence = readyFence;
    tag->outputTex = outputTex;
    MemoryBarrier();                                    // 3. 字段全部可见后才开门
    InterlockedExchange(&tag->valid, 1);
    // step2wm r2：消费资格不再在这里清。它记的是"已消费的 frame 值"，
    // 新 frame 与旧记录不同就自然放行；同一 frame 被重复发布仍然只消费一次。
}

// ---------------- B1/P7：令牌校验（消费端） ----------------
static bool UiTokenValid(int slot) {
    if (!g_uiFeatureOn) return true;                    // 未启用：不做令牌校验（旧行为）
    if (slot < 0 || slot >= K) return false;
    BformSlotTag* tag = &g_slotTag[slot];
    if (InterlockedCompareExchange(&tag->valid, 1, 1) != 1) return false;   // 未发布
    MemoryBarrier();
    UiGateStatePacket snap;
    UiGateFillSnap(&snap);
    if (tag->epoch != snap.epoch || tag->attempt != snap.attempt) return false;    // 身份字段 1/2
    if ((INT)tag->frame < (INT)snap.minFrame) return false;                        // 身份字段 3
    return true;
}

// ---------------- B6：模式矩阵 / 心跳 ----------------
static void UiGateReloadConfig() {
    std::string cp = ModuleDir() + "xess_proxy.uigate.txt";
    FILE* cf = nullptr; char cb[64] = { 0 };
    int mv = -1; long tv = 0, cool = 0;
    if (fopen_s(&cf, cp.c_str(), "r") == 0 && cf) {
        if (fgets(cb, sizeof(cb), cf)) {
            if (sscanf_s(cb, "%d %ld %ld", &mv, &tv, &cool) < 1) mv = -1;
        }
        fclose(cf);
    }
    if (mv < 0) return;                                 // 文件不在/读失败：保持当前配置
    const LONG newMode = (mv == 1 || mv == 2) ? (LONG)mv : 0;
    if (tv >= 50 && tv <= 5000) InterlockedExchange(&g_uiOpenThrMs, (LONG)tv);
    if (cool >= 0 && cool <= 10000) InterlockedExchange(&g_uiResumeCoolMs, (LONG)cool);
    if (newMode == g_uiModeCfg && (newMode >= 1) == (g_uiFeatureOn != 0)) return;   // 没变化
    LogInfo("配置热更新: mode=%ld（0=关 1=观察 2=自动）阈值=%ldms 冷却=%ldms",
            (long)newMode, (long)g_uiOpenThrMs, (long)g_uiResumeCoolMs);
    InterlockedExchange(&g_uiModeCfg, newMode);
    InterlockedExchange(&g_uiFeatureOn, newMode >= 1 ? 1 : 0);
    InterlockedExchange(&g_uiAutoOn, newMode == 2 ? 1 : 0);
    // 同步 G0 观察探针的开关（它只在 mode==1 时做空档计算/打日志）
    InterlockedExchange(&g_g0Mode, newMode == 1 ? 1 : 0);
    InterlockedExchange(&g_g0ModeShared, newMode == 1 ? 1 : 0);
    InterlockedExchange64(&g_g0ThrMsShared, newMode == 1 ? (LONGLONG)g_uiOpenThrMs : 0);
    InterlockedExchange64(&g_g0ThrMs, newMode == 1 ? (LONGLONG)g_uiOpenThrMs : 0);
    AcquireSRWLockExclusive(&g_uiStateLock);
    if (newMode == 0) {
        g_uiState.state = UIG_OFF;
        g_uiState.timestamp = GetTickCount64();
    } else if (newMode == 1) {
        if (g_uiState.state != UIG_OBSERVE) {          // 2→1：退回观察（不改行为）
            g_uiState.state = UIG_OBSERVE;
            g_uiState.epoch++;
            g_uiState.timestamp = GetTickCount64();
        }
    } else {                                           // newMode == 2
        if (g_uiState.state == UIG_OFF || g_uiState.state == UIG_OBSERVE) {   // 0/1→2：进入自动
            g_uiState.state = g_nrOn ? UIG_RUNNING : UIG_OFF;
            g_uiState.epoch++;
            g_uiState.timestamp = GetTickCount64();
        }
    }
    ReleaseSRWLockExclusive(&g_uiStateLock);
}
static void UiGateInit(LONG mode, LONG thrMs) {
    if (thrMs >= 50 && thrMs <= 5000) InterlockedExchange(&g_uiOpenThrMs, thrMs);
    InterlockedExchange(&g_uiModeCfg, mode);
    InterlockedExchange(&g_uiFeatureOn, mode >= 1 ? 1 : 0);
    InterlockedExchange(&g_uiAutoOn, mode == 2 ? 1 : 0);
    if (mode >= 1) {
        AcquireSRWLockExclusive(&g_uiStateLock);
        // mode 1 = 观察；mode 2 = 自动。自动模式下若启动时 NR 本来就是关的
        // （xess_proxy.nrstart.txt=0）就落到 OFF，等 F10 再进 RUNNING，与旧语义一致。
        g_uiState.state = (mode == 1) ? UIG_OBSERVE : (g_nrOn ? UIG_RUNNING : UIG_OFF);
        g_uiState.epoch = 1;
        g_uiState.attempt = 0;
        g_uiState.primeLeft = 0;
        g_uiState.minFrame = 0;
        g_uiState.timestamp = GetTickCount64();
        ReleaseSRWLockExclusive(&g_uiStateLock);
        LogInfo("UI Gate v4 启用：mode=%ld（1=观察 2=自动）阈值=%ldms 冷却=%ldms 预热=%ld帧",
                (long)mode, (long)g_uiOpenThrMs, (long)g_uiResumeCoolMs, (long)g_uiPrimeFrames);
    } else {
        LogInfo("UI Gate v4 未启用（xess_proxy.uigate.txt 指定 mode=0）→ 直通，不自动卸载冻结覆盖层");
    }
}
// Pauses UI-gate gap/stall detection across one-time init & first-frame menu shader compile.
struct UiGateBusyGuard {
    bool active;
    explicit UiGateBusyGuard(bool enable = true) : active(enable) {
        if (active) g_uiGateBusyDepth.fetch_add(1, std::memory_order_acq_rel);
    }
    ~UiGateBusyGuard() {
        if (!active) return;
        const LONGLONG now = (LONGLONG)GetTickCount64();
        InterlockedExchange64(&g_g0LastTick, now);
        InterlockedExchange(&g_uiPresentsSinceProxy, 0);
        if (InterlockedCompareExchange64(&g_bPresTick, 0, 0) > 0)
            InterlockedExchange64(&g_bPresTick, now);
        g_uiGateBusyDepth.fetch_sub(1, std::memory_order_acq_rel);
    }
    UiGateBusyGuard(const UiGateBusyGuard&) = delete;
    UiGateBusyGuard& operator=(const UiGateBusyGuard&) = delete;
};

static void UiGateTick() {
    const ULONGLONG now = GetTickCount64();
    {   // P22：配置热更新（1 秒一次；特性关着也要读 —— 否则运行中把文件建出来永远不会生效）
        static ULONGLONG lastCfg = 0;
        if ((now - lastCfg) >= 1000) { lastCfg = now; UiGateReloadConfig(); }
    }
    static bool s_optiMenuSuppressed = false;
    const bool optiMenuOpen = IsOptiScalerMenuOpen();
    if (optiMenuOpen) {
        if (!s_optiMenuSuppressed) {
            s_optiMenuSuppressed = true;
            if (g_uiFeatureOn) {
                OverlayGateCancel("OptiScaler 菜单打开");
                InterlockedExchange(&g_ovGateShownEpoch, -1);
            }
            HideOverlay();
            LogInfo("OptiScaler 菜单打开 → 临时隐藏 B 覆盖层切回直通");
        } else if (InterlockedCompareExchange(&g_overlayApplied, 0, 0) == 1) {
            HideOverlay();
        }
        return;
    } else if (s_optiMenuSuppressed) {
        s_optiMenuSuppressed = false;
        LogInfo("OptiScaler 菜单关闭 → 恢复 B 覆盖层挂载");
        if (g_uiFeatureOn) {
            UiGateStatePacket sp;
            UiGateFillSnap(&sp);
            if ((sp.state == UIG_RUNNING || sp.state == UIG_OBSERVE) && g_nrOn && !g_hardFail) {
                OverlayGateArm(sp.epoch);
            }
        } else if (g_nrOn && !g_hardFail && OverlayContentLive()) {
            ShowOverlay();
        }
    }
    if (!g_uiFeatureOn) return;
    const LONG st = UiGateReadState();
    const LONGLONG lastTick = InterlockedCompareExchange64(&g_g0LastTick, 0, 0);
    LONGLONG gap = lastTick ? ((LONGLONG)now - lastTick) : 0;
    if (gap < 0) gap = 0;                                // 时间戳倒退按 0 处理
    if (!lastTick) return;                               // 还没开始调用：什么也不判
    if (g_uiAutoOn) {
        const bool busy = IsUiGateBusy();
        const LONGLONG fastGapThr = (g_uiOpenThrMs < kUiFastOpenMinGapMs)
            ? (LONGLONG)g_uiOpenThrMs : (LONGLONG)kUiFastOpenMinGapMs;
        const LONG presSinceProxy = InterlockedCompareExchange(&g_uiPresentsSinceProxy, 0, 0);
        const LONGLONG lastGamePres = InterlockedCompareExchange64(&g_uiGamePresentTick, 0, 0);
        const bool gamePresentAlive = (lastGamePres > 0 && (LONGLONG)now >= lastGamePres &&
                                       ((LONGLONG)now - lastGamePres) <= kUiFastPresentFreshMs);
        const bool uiFastOpen = (gap >= fastGapThr &&
                                 presSinceProxy >= kUiFastOpenMinPresents &&
                                 gamePresentAlive);
        const bool uiSlowOpen = (gap >= (LONGLONG)g_uiOpenThrMs);
        if ((st == UIG_RUNNING || st == UIG_STARTING) && (uiFastOpen || uiSlowOpen) && !busy) {
            if (uiFastOpen && !uiSlowOpen) {
                LogInfo("UIGate fast-present trigger: gap=%lld ms, presentsSinceProxy=%ld",
                        (long long)gap, (long)presSinceProxy);
            }
            UiOpenDetected();
        }
        else if (st == UIG_STOPPING) CheckDrained();
        else if (st == UIG_STOPPED && gap < (LONGLONG)g_uiOpenThrMs) UiCloseDetected();

        if (!busy &&
            InterlockedCompareExchange(&g_overlayApplied, 0, 0) == 1) {
            const LONGLONG presTick = InterlockedCompareExchange64(&g_bPresTick, 0, 0);
            if (presTick > 0 && (LONGLONG)now > presTick && ((LONGLONG)now - presTick) >= 750) {
                OverlayGateCancel("B 叠加层停滞 >= 750ms，切回直通");
                InterlockedExchange(&g_ovGateShownEpoch, -1);
                HideOverlay();
                LogInfo("B 叠加层超过 %lld ms 未刷新 → 已卸载切回直通（恢复出画后自动重新挂载）",
                        (long long)((LONGLONG)now - presTick));
            }
        }
    } else {
        // OBSERVE：只记日志，不改行为（设计 §2.1）
        static bool obsGap = false;
        if (st == UIG_OBSERVE && gap >= (LONGLONG)g_uiOpenThrMs) {
            if (!obsGap) { obsGap = true; LogInfo("OBSERVE: 检测到 UI 打开空档 %lld ms（本模式不改行为）", gap); }
        } else if (obsGap && gap < (LONGLONG)g_uiOpenThrMs) {
            obsGap = false;
            LogInfo("OBSERVE: 调用已恢复（gap=%lld ms），若为自动模式此处会走 STOPPED -> STARTING", gap);
        }
    }
    // ★ v4fix2 兜底①：STARTING 长时间没有"有效新帧"（例如 B 侧不再出画、或后端不同步）时，
    //   预热计数永远到不了 0 → 一直停在 STARTING → 覆盖层永不挂载（NR 看不见）。
    //   这里给一个【有界】降级：超时就直接推进 RUNNING 并武装闸门（闸门自己还会再等新帧 + fence）。
    if (st == UIG_STARTING) {
        UiGateStatePacket sp;
        UiGateFillSnap(&sp);
        if (sp.state == UIG_STARTING && sp.timestamp &&
            (now - sp.timestamp) > (ULONGLONG)g_uiPrimeDeadlineMs) {
            AcquireSRWLockExclusive(&g_uiStateLock);
            if (g_uiState.state == UIG_STARTING) {
                g_uiState.state = UIG_RUNNING;
                g_uiState.primeLeft = 0;
                g_uiState.timestamp = GetTickCount64();
                const UINT epD = g_uiState.epoch;
                ReleaseSRWLockExclusive(&g_uiStateLock);
                LogWarn("Priming 超时 %ld ms 仍无有效新帧 → 兜底推进 RUNNING（epoch=%u）", (long)g_uiPrimeDeadlineMs, epD);
                OverlayGateArm(epD);
            } else {
                ReleaseSRWLockExclusive(&g_uiStateLock);
            }
        }
    }
    // ★ v4fix2 兜底②：心跳里也做一次非阻塞闸门判定（出画 fence 可能在这期间落完，而游戏已经不出新帧）。
    OverlayGateTick();
}
static void UiGateHotkeyToggle() {
    if(nrStartupError || g_hardFail) return;
    const std::string nrKeyName = TwoRadeonNrKeyName(g_hotkeys.nrVk.load(std::memory_order_relaxed));
    if (!g_uiFeatureOn) {                                // 特性未启用：保持旧行为（快捷键只切 NR）
        R28BumpEpoch("nr_toggle");                       // r28 块2（NEW-HIT4）：先 bump 再切状态，B 不能消费旧票
        g_nrOn = !g_nrOn;
        Log("*** %s: NR %s ***", nrKeyName.c_str(), g_nrOn ? "开" : "关");
        return;
    }

    AcquireSRWLockExclusive(&g_uiStateLock);
    if (g_uiState.state == UIG_OFF || !g_nrOn) {
        g_nrOn = true;
        g_uiState.state = UIG_RUNNING;
        g_uiState.epoch++;
        g_uiState.attempt = 0;
        g_uiState.primeLeft = 0;
        g_uiState.minFrame = (UINT)(g_frame > 0 ? g_frame : 0);
        g_uiState.timestamp = GetTickCount64();
        const UINT ep = g_uiState.epoch;
        ReleaseSRWLockExclusive(&g_uiStateLock);
        InterlockedExchange(&g_c4Enabled, 1);
        LogInfo("*** %s: UI Gate OFF -> RUNNING（epoch=%u）***", nrKeyName.c_str(), ep);
    } else {
        g_nrOn = false;
        g_uiState.state = UIG_OFF;
        g_uiState.epoch++;
        g_uiState.timestamp = GetTickCount64();
        ReleaseSRWLockExclusive(&g_uiStateLock);
        InterlockedExchange(&g_c4Enabled, 0);
        ClearC4State();
        OverlayGateCancel("快捷键关 NR");        // ★ v4fix2：撤销显示 pending
        HideOverlay();
        LogInfo("*** %s: UI Gate -> OFF（NR 关，C4 已清，覆盖层已卸）***", nrKeyName.c_str());
    }
}

static void C4Kick(ID3D12CommandQueue* q);          // 前向声明

static void HookPresentECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    const auto captureTicket = ResizeR1::epoch.load();
    const auto recordedBefore = ResizeR1::serial.load();
    const F9Id::AHits f9Hits = F9Id::ExecuteOriginal(q, n, lists, g_origPresentECL, g_origPresentECL == &HookECL);
    F9Id::ForwardScope f9IndependentPost;              // C4 派生提交拥有自己的调用链
    ResizeR1::after(recordedBefore,q,n,lists);
    if (g_hotDiagOn) {
        const LONG c = InterlockedIncrement(&g_presentEclCalls);
        if (c == 1 || (c % 3000) == 0)
            Log("PRESENT-ECL[帧%d] 第 %ld 次提交 queue=%p n=%u", (int)g_frame, c, (void*)q, n);
    }
    // C4-S3：present 队列 flush 后，若有 pending 的 T_src，提交 compute 转换 + 落槽（每帧只处理一次）
    // ★ v4 P13：取 pending 改到 g_c4Lock 独占下做（原来裸 CAS，与 BbHandoff/ClearC4State 有竞态）
    if (q == (ID3D12CommandQueue*)g_presentQueue) {
        ResizeR1::Capture lease(captureTicket);
        if (lease.active && C4TakePending()) C4Kick(q);
    }
    F9Id::AfterExecute(f9Hits);
}

static void InstallPresentQueueHook() {
    if (g_presentHookInstalled || g_origPresentECL || !g_presentQueue) return;
    void** vt = *(void***)g_presentQueue;
    if (!vt) { Log("PRESENT-HOOK: 拿不到 present 队列虚表，放弃"); return; }
    const int kIdx = 10;   // 同 InstallQueueHook：IUnknown(3)+ID3D12Object(4)+DeviceChild(1)+TileMappings(2)=10
    if (!vt[kIdx]) { Log("PRESENT-HOOK: 槽位[%d] 为空，放弃", kIdx); return; }

    HMODULE hm = nullptr;
    char mod[MAX_PATH] = { 0 };
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)vt[kIdx], &hm) && hm) GetModuleFileNameA(hm, mod, MAX_PATH);
    Log("PRESENT-HOOK: present 队列=%p 虚表=%p 槽位[%d]=%p 模块=%s",
        (void*)g_presentQueue, (void*)vt, kIdx, vt[kIdx], mod);

    DWORD old = 0;
    if (!VirtualProtect(vt, sizeof(void*) * (kIdx + 1), PAGE_READWRITE, &old)) {
        Log("PRESENT-HOOK: 改内存保护失败，放弃"); return;
    }
    g_origPresentECL = (PFN_ECL)vt[kIdx];
    vt[kIdx] = (void*)&HookPresentECL;
    VirtualProtect(vt, sizeof(void*) * (kIdx + 1), old, &old);
    g_presentHookInstalled = true;
    F9Id::observerReady.store(true);
    Log("PRESENT-HOOK: 已换挂 present 队列 ECL（观察钩子，不改时序）");
}

// =====================================================================================
// 【第 2 步】把 33.2MB 的 4K 颜色拷贝挪到我们自己的 COPY 队列
// -------------------------------------------------------------------------------------
// 要解决的两个问题：
//  ① 竞态：CPU 录帧 N 时 GPU 可能还在写帧 N-1 的缓冲 → 用 HookECL 在游戏提交后 Signal 内部围栏，
//     我们的拷贝队列 Wait 过它才拷（g_xqFe）
//  ② B 读太早：颜色比 MV 晚到 → 用【跨卡共享围栏】g_xqFe2 通知 B，B 解码前 Wait（GPU 侧等待）
// 开关：xess_proxy.queuehook.txt = 1（与第 1 步共用；写 0 即完全回到直拷路径）
// =====================================================================================

static bool XferEnsure() {
    if (g_xqQ) return true;
    if (!g_dev) { static int de=0; if(de++<3) Log("XFERDBG3: XferEnsure 第 %d 步失败", 2); return false; }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_xqQ)))) { static int de=0; if(de++<3) Log("XFERDBG3: XferEnsure 第 %d 步失败", 4); return false; }
    for (int xi = 0; xi < 3; ++xi) {
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&g_xqAl[xi])))) { static int de=0; if(de++<3) Log("XFERDBG3: XferEnsure 第 %d 步失败", 6); return false; }
        if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, g_xqAl[xi].Get(), nullptr, IID_PPV_ARGS(&g_xqCl[xi])))) { static int de=0; if(de++<3) Log("XFERDBG3: XferEnsure 第 %d 步失败", 7); return false; }
        g_xqCl[xi]->Close();
    }
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_xqFe)))) return false;   // 内部记号围栏（同卡即可）
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER, IID_PPV_ARGS(&g_xqFe2)))) { static int de=0; if(de++<3) Log("XFERDBG3: XferEnsure 第 %d 步失败", 10); return false; }
    g_xferOwn = true;
    if (FAILED(g_dev->CreateSharedHandle(g_xqFe2.Get(), nullptr, GENERIC_ALL, nullptr, &g_xqShare))) return false;   // ★ 跨卡共享句柄（B 端用它 OpenSharedHandle）
    Log("XFER: 独立 copy 队列 + 跨卡共享围栏就绪（33.2MB 颜色改由我们的队列拷）");
    return true;
}

// =====================================================================================
// 【C4 方案A · S3】在 present 队列上跑 compute 转换(28/10→87) + 落槽
// -------------------------------------------------------------------------------------
// 时机：present 抓帧路径把后缓冲拷进 T_src 并调 AmdNrBbHandoff（置 pending），
//       随后 flush 把捕获 list 提交到 present 队列 → HookPresentECL 触发 C4Kick。
//       C4Kick 在 present 队列（FIFO，晚于捕获）录 compute：T_src --g_psoFmt8--> g_outp8 --Copy--> 槽。
// =====================================================================================
// 2026-11-13 c4srv：描述符与 C4 套号 ai 绑定（原来按 parity 只有 2 个，3 套在途时同奇偶的旧提交
//   可能仍在 GPU 上读，新一帧就改写它）。第 ai 个描述符只被第 ai 套 list 读，调用方选套时已保证
//   该套 g_bbFvUsed[ai] 已被 g_bbFe 完成或尚未登记 ⇒ 此时改写安全（复用时机与 allocator 相同）。
static UINT C4BbSrcSlot(int ai) {
    return ai == 0 ? kSrvBbSrc0 : (ai == 1 ? kSrvBbSrc1 : kSrvBbSrc2);
}
static void C4EnsureBbSrv(ID3D12Resource* tex, int ai) {
    if (!tex || !g_dev || !g_heap) return;
    if (ai < 0 || ai >= 3) return;
    static DXGI_FORMAT s_bbLastFmt[3] = { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
    D3D12_RESOURCE_DESC d = tex->GetDesc();
    DXGI_FORMAT srvFmt = d.Format;
    if (srvFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) srvFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    else if (srvFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) srvFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    else if (srvFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) srvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (srvFmt == DXGI_FORMAT_B8G8R8A8_TYPELESS) srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_bbLastTex[ai] == tex && g_bbLastHeap[ai] == g_heap.Get() && s_bbLastFmt[ai] == srvFmt) return;
    g_bbLastTex[ai] = tex;
    g_bbLastHeap[ai] = g_heap.Get();
    s_bbLastFmt[ai] = srvFmt;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srvFmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)C4BbSrcSlot(ai) * g_inc;
    g_dev->CreateShaderResourceView(tex, &sd, h);
    // T_src 可跟两张底图一起轮换。重绑照常；只在显式诊断时抽样记录，避免每次重绑刷盘。
    if (g_hotDiagOn) {
        static unsigned remap = 0;
        if ((remap++ % 300) == 0)
            Log("C4-S3: T_src SRV 就绪 ai=%d 槽=%u heap=%p %ux%u fmt=%d (%p)", ai, C4BbSrcSlot(ai), (void*)g_heap.Get(), (UINT)d.Width, (UINT)d.Height, (int)d.Format, (void*)tex);
    }
}

// ★ 2026-11-08 HOTDIAG：C4Kick 早退分类计数（默认关；游戏内 F6 开）。只在 g_hotDiagOn 时累计/打印，
//   同一类最多每 300 次一条；只计数+日志，不改变任何 return 条件/顺序或 GPU 调用。
static volatile LONG g_c4EarlyCnt[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static const char* const kC4EarlyName[16] = {
    "gate", "xfer_ensure", "invalid_tex_frame_upbuf", "busy_fence",
    "outp8_not_ready", "bare_dev", "bb_alloc", "bb_list",
    "bb_fence", "reset_fail", "close_fail", "unknown",
    "reentry", "sig_owed", "dev_lost", "bad_set"          // 2026-11-13 c4fix 新增 12..15
};
static void C4DiagEarly(int why, const char* detail) {
    if (!g_hotDiagOn) return;   // 关：零日志、零计数（仅一次 volatile 读）
    if (why < 0 || why >= 16) why = 11;
    LONG n = InterlockedIncrement(&g_c4EarlyCnt[why]);
    if (n == 1 || (n % 300) == 0)
        Log("HOTDIAG C4EARLY reason=%s count=%ld detail=%s", kC4EarlyName[why], n, detail ? detail : "-");
}

// 2026-11-13 c4fix 阻断3：GetCompletedValue()==UINT64_MAX 表示设备已移除，不能当"已完成"。
//   置 C4 私有停用标志，只打一次日志。
static bool C4FenceDevLost(UINT64 done) {
    if (done != UINT64_MAX) return false;
    if (InterlockedExchange(&g_c4DevLost, 1) == 0)
        Log("C4-S3: g_bbFe->GetCompletedValue()=UINT64_MAX（设备已移除）→ C4 停用，不再提交（GetDeviceRemovedReason 见游戏侧）");
    C4DiagEarly(14, "dev_lost");
    NrHardFail("Fence device lost (C4)");   // ★ v4 P20：设备移除是硬错（不可恢复）→ 统一 OFF + 清状态
    return true;
}

// 只在 C4KickLocked 持有 g_c4InKick 时访问。持有公共对象引用避免地址复用命中旧结果；
// list 由 g_bbCl 持有，并在每个重建点主动失效对应记录。
struct C4HeapBinding {
    ID3D12GraphicsCommandList* list = nullptr;
    ComPtr<ID3D12DescriptorHeap> native;
    bool decided = false;
    unsigned probes = 0;
};
static struct C4HeapBindingCache {
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Device> dev;
    int buildGen = -1;
    C4HeapBinding sets[3];
} g_c4HeapBindings;

// 2026-11-13 c4fix 阻断2：单独重建失效的第 ai 套（调用方须已确认该套 g_bbFvUsed[ai] 已被 fence 完成）。
//   微软文档：Close 失败的 command list 永远不能再 Reset（Reset 返回原 Close 错误），只能释放重建。
//   做法：先释放坏 list → Reset allocator（失败则连 allocator 一起重建）→ 新建 list → 立即 Close。
//   全部成功才替换 g_bbCl[ai] 并清 g_bbBad[ai]；任何一步失败保持失效、返回 false（本帧跳过，下次轮到再试）。
//   只动这一套，绝不触碰另两套（它们可能仍在 GPU 上执行）。
static bool C4RebuildSet(ID3D12CommandQueue* q, int ai) {
    ComPtr<ID3D12Device> bareDev;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&bareDev))) || !bareDev) { Log("C4-S3: 重建 ai=%d 取裸设备失败", ai); return false; }
    g_c4HeapBindings.sets[ai] = {};                         // list 地址即使复用，也不能复用旧身份结论
    g_bbCl[ai].Reset();                                     // 坏 list 不可恢复，先放开（也解除它与 allocator 的关联）
    HRESULT hrA = g_bbAl[ai] ? g_bbAl[ai]->Reset() : E_POINTER;
    bool newAl = false;
    if (FAILED(hrA)) {
        ComPtr<ID3D12CommandAllocator> al;
        HRESULT hrNa = bareDev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
        if (FAILED(hrNa) || !al) { Log("C4-S3: 重建 ai=%d allocator Reset=0x%08X 且新建失败 0x%08X", ai, (unsigned)hrA, (unsigned)hrNa); return false; }
        g_bbAl[ai] = al; newAl = true;
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    HRESULT hrL = bareDev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_bbAl[ai].Get(), nullptr, IID_PPV_ARGS(&cl));
    if (FAILED(hrL) || !cl) { Log("C4-S3: 重建 ai=%d 建 list 失败 0x%08X", ai, (unsigned)hrL); return false; }
    HRESULT hrC = cl->Close();
    if (FAILED(hrC)) { Log("C4-S3: 重建 ai=%d 新 list Close 失败 0x%08X（丢弃，保持失效）", ai, (unsigned)hrC); return false; }
    g_bbCl[ai] = cl;
    g_bbBad[ai] = false;
    Log("C4-S3: 重建 ai=%d 成功 list=%p allocReset=0x%08X newAlloc=%d", ai, (void*)cl.Get(), (unsigned)hrA, (int)newAl);
    return true;
}

// 2026-11-13 c4fix 阻断1：C4Kick = 非阻塞重入守卫 + C4KickLocked（原函数体，含懒建/录制/Execute/Signal/登记）。
//   HookPresentECL 的 CAS 成功即清 pending，AmdNrBbHandoff 随后可再置 1，另一条 ECL 线程就能在前一条
//   尚未退出时再进 C4Kick → g_bbAi 选同一套、并发 Reset/录制、g_bbFv/g_bbFvUsed 竞争、懒建重复执行。
//   守卫抢占失败：不等待（不能阻塞游戏提交线程），把 pending 用 CAS 0→1 恢复后返回：
//     · 理由：失败线程的 CAS 已把 Handoff 交来的新帧标记清掉，不恢复这一帧就永久丢了（B 端该槽不更新）；
//       恢复后由下一次 present 队列 ECL（仍在捕获之后，FIFO）处理最新 g_bbTex/g_bbFrame。
//     · 用 CAS 0→1 而非 Exchange：二者效果相同（都只会写 1），CAS 表明"只在已被清掉时补回"，不覆盖并发 Handoff。
//     · 代价：若在途线程已经读到了同一份 tex/frame，补回会让同一帧再提交一次（同内容覆写同一槽，多一次围栏），可接受。
static void C4KickLocked(ID3D12CommandQueue* q);
static void C4Kick(ID3D12CommandQueue* q) {
    // ★ v4 P15：C4Kick 闸门（第二道）。BbHandoff 已经拦过一次，这里再拦是为了覆盖
    //   "handoff 时还在 RUNNING、提交时已经切 STOPPING" 这一帧。禁用时把 pending 直接丢掉，
    //   不留给下一次 present 队列（否则恢复后会把一帧 UI 画面当 NR 底图 submit 上去）。
    if (!C4GateAllows()) {
        C4DropPending();
        C4DiagEarly(0, "ui_gate");
        return;
    }
    if (InterlockedCompareExchange(&g_c4InKick, 1, 0) != 0) {
        C4RestorePending();                                 // 补回被本线程 CAS 清掉的 pending（见上；v4：走锁）
        LONG n = InterlockedIncrement(&g_c4ReentrySkip);
        if (n == 1 || (n % 300) == 0) Log("C4-S3: KICK 重入被拒（已有线程在 C4Kick 内）次数=%ld，pending 已补回", n);
        C4DiagEarly(12, "reentry");
        return;
    }
    struct C4KickRelease { ~C4KickRelease() { InterlockedExchange(&g_c4InKick, 0); } } c4Release;   // RAII：所有出口释放
    C4KickLocked(q);
}

struct RrPackedGuides {
    ComPtr<ID3D12Resource> motion, depth;
};
static RrPackedGuides g_rrPackedGuides[3];

static bool RrPreparePackedGuides(RrPackedGuides& pack) {
    if (pack.motion && pack.depth) {
        const auto d = pack.motion->GetDesc();
        if (d.Width == kNetW && d.Height == kNetH) return true;
    }
    pack.motion = MakeTex(g_dev.Get(), kNetW, kNetH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COMMON, true);
    pack.depth = MakeTex(g_dev.Get(), kNetW, kNetH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON, true);
    return pack.motion && pack.depth;
}

static void RrPackGuide(ID3D12GraphicsCommandList* list, ID3D12DescriptorHeap* heap,
                        UINT srcSlot, ID3D12Resource* src, DXGI_FORMAT srvFormat,
                        ID3D12Resource* dst, ID3D12PipelineState* pso, GuideRect rect) {
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(srcSlot) * g_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = srvFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(src, &srv, cpu);
    cpu.ptr += g_inc;
    g_dev->CreateUnorderedAccessView(dst, nullptr, nullptr, cpu);
    RrGuideBarrier(list, src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(list, dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    SetGuidePackPass(list, pso, srcSlot, srcSlot + 1, rect, heap);
    Barrier(list, dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    RrGuideBarrier(list, src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
}

static void C4KickLocked(ID3D12CommandQueue* q) {
    // KICK 常态只留成功汇总；入口/早退详情继续通过 F6 HOTDIAG 查。
    if (!q || !g_dev || !g_psoFmt8 || !g_heap) {
        C4DiagEarly(0, !q ? "q_null" : !g_dev ? "dev_null" : !g_psoFmt8 ? "pso_null" : "heap_null");
        return;
    }
    if (g_c4DevLost) { C4DiagEarly(14, "dev_lost"); return; }       // 设备已移除 → C4 停用
    // 2026-11-13 c4fix 阻断3：上次 Signal(g_bbFe) 失败欠下的围栏值，先在同一队列补打；补打成功才清零。
    //   补打失败 → 本帧直接返回，不 Reset 任何 allocator（否则三套都 Signal 失败后 used=1/2/3 而完成值永远 0，
    //   C4 永久停摆；此处补打的 Signal 排在该套 list 之后（同一 FIFO 队列），到达即说明该套已跑完）。
    if (g_bbSigOwed) {
        if (!g_bbFe || q != g_bbSigOwedQ) {
            static int ow = 0;
            if (ow++ < 5 || (ow % 300) == 0)
                Log("C4-S3: 欠围栏 %llu 无法补打（fe=%p 欠账队列=%p 当前队列=%p）→ 跳过本帧",
                    (unsigned long long)g_bbSigOwed, (void*)g_bbFe.Get(), (void*)g_bbSigOwedQ, (void*)q);
            C4DiagEarly(13, "sig_owed_queue");
            return;
        }
        HRESULT hrOwed = q->Signal(g_bbFe.Get(), g_bbSigOwed);
        static int os = 0;
        if (os++ < 20 || (os % 300) == 0)
            Log("C4-S3: 补打欠围栏 Signal(bbFe,%llu) hr=0x%08X", (unsigned long long)g_bbSigOwed, (unsigned)hrOwed);
        if (FAILED(hrOwed)) { C4DiagEarly(13, "sig_owed_retry_fail"); return; }
        g_bbSigOwed = 0; g_bbSigOwedQ = nullptr;
    }
    if (!XferEnsure()) { C4DiagEarly(1, "xfer_ensure"); return; }   // 建 g_xqFe2（共享围栏）
    AcquireSRWLockShared(&g_c4Lock);
    ID3D12Resource* tex = (ID3D12Resource*)g_bbTex;
    ID3D12Resource* pairedHudTex = g_bbPairedHudlessTex;
    const LONG capturedFrame = g_bbFrame;
    const bool rayReconstruction = g_bbRayReconstruction;
    ReleaseSRWLockShared(&g_c4Lock);
    if (!tex || !g_upBuf) { C4DiagEarly(2, !tex ? "tex_null" : "upbuf_null"); return; }
    // 2026-11-13 方案2 C4三套轮转：删除原来的"整体 busy 判定"（g_bbFv 是全局单值，上一帧没跑完就整帧跳过，
    //   就是 B 端画面冻住的原因之一）。改为先选套、只检查这一套的围栏。
    //   取套写法沿用 g_xqAi 先例（int ai = g_bbAi; …），唯一差别：闸门放行后才推进 g_bbAi ——
    //   早退时不推进索引，否则"跳过一帧"会连带跳过一套（3 套退化成 2 套）。
    // 2026-11-13 c4fix（可选改进）：从 g_bbAi 起有限扫描 3 套，取第一套"未登记或已被 fence 完成"的。
    //   正常轮转下 g_bbAi 就是最老的套，扫描第 1 个即命中；只有 Reset 失败/失效重建打乱顺序后才会落到后面的套。
    //   失效套（g_bbBad）同样参与：只有它已完成时才会被选中，选中后下面单独重建。
    //   GetCompletedValue 只取一次；UINT64_MAX = 设备已移除，单独识别（阻断3）。
    const UINT64 bbDone = g_bbFe ? g_bbFe->GetCompletedValue() : 0;
    if (C4FenceDevLost(bbDone)) return;
    int ai = -1;                                                  // 2026-11-13 方案2 C4三套轮转：本帧使用的套
    for (int k = 0; k < 3; ++k) {
        const int c = (g_bbAi + k) % 3;
        if (!g_bbFvUsed[c] || bbDone >= g_bbFvUsed[c]) { ai = c; break; }
    }
    if (ai < 0) { C4DiagEarly(3, "busy_fence"); return; }         // 三套都还没跑完才跳过（不推进索引）
    g_bbAi = (ai + 1) % 3;                                        // 闸门放行才推进（本帧占用该套；后续若早退，本帧无提交，推进无害）
    // 2026-11-14 c4outp3：确保 g_outp8[ai] 就绪（按当前 HDR 模式匹配格式 + UAV，懒建；三缓冲与 allocator 对齐）
    {
        const DXGI_FORMAT outp8Fmt = (g_bHdrMode != 0) ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        if (g_outp8Ready[ai] && (!g_outp8[ai] || g_outp8[ai]->GetDesc().Format != outp8Fmt)) {
            g_outp8Ready[ai] = false;
            g_outp8[ai].Reset();
        }
        if (!g_outp8Ready[ai]) {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = g_outW; td.Height = g_outH;
            td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = outp8Fmt; td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_outp8[ai]))) && g_outp8[ai]) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = outp8Fmt; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                D3D12_CPU_DESCRIPTOR_HANDLE h = g_heap->GetCPUDescriptorHandleForHeapStart();
                const UINT uavSlot = (ai == 0) ? kSrvOutp8 : (ai == 1) ? kSrvOutp8b : kSrvOutp8c;
                h.ptr += (SIZE_T)uavSlot * g_inc;
                g_dev->CreateUnorderedAccessView(g_outp8[ai].Get(), nullptr, &ud, h);
                g_outp8Ready[ai] = true;
                Log("C4-S3: g_outp8[%d] 就绪 %ux%u fmt=%d（c4outp3 三缓冲）", ai, g_outW, g_outH, (int)outp8Fmt);
            }
        }
    }
    if (!g_outp8Ready[ai] || !g_outp8[ai]) { C4DiagEarly(4, "outp8_not_ready"); return; }
    // ★ step2wm r2：发布时的 T 与颜色必须来自同一次采集。
    int frame = rayReconstruction ? capturedFrame : (int)g_frame - 1;
    std::unique_lock rrLock(g_rrGuideMutex, std::defer_lock);
    const bool guidelessFrame = g_guidelessActive.load(std::memory_order_acquire);
    RrGuideFrame* rr = nullptr;
    MvFenceRec rrCapture{};
    if (rayReconstruction) {
        if (frame < 0) return;
        rrLock.lock();
        auto& snap = g_rrGuides[frame % kRrGuideSlots];
        rrCapture = RrCaptureFor(frame).completion;
        if (snap.frame != frame || !rrCapture.fence || !rrCapture.v || !g_r28Mode_live() ||
            !InterlockedCompareExchange(&g_r28MvEn, 0, 0) || !g_upMw || !g_upMh || !g_upPitchM || !g_upDw || !g_upDh || !g_upPitchD ||
            !g_psoMvPack || !g_psoDepthPack) return;
        const auto done = rrCapture.fence->GetCompletedValue();
        if (done == UINT64_MAX || (done < rrCapture.v && FAILED(q->Wait(rrCapture.fence, rrCapture.v))) ||
            !RrPreparePackedGuides(g_rrPackedGuides[ai])) return;
        rr = &snap;
    }
    // r28 块2：r28=2 时 slot 由 R28Claim 决定（-1 = DUP/DROP_FULL/旧epoch）；r28<2 时原式不变
    int slot;
    bool noPublish = false;
    const bool r28Live = g_r28Mode_live();
    R28UnsubmittedClaim unsubmitted;
    if (r28Live) {
        slot = R28Claim(frame, &unsubmitted.gate);
        if (slot < 0) return;   // R28 申请失败：DUP/DROP_FULL/旧epoch，放弃本帧
        unsubmitted.slot = slot;
    } else {
        slot = (((frame % K) + K) % K);
    }
    // 确保 compute list + fence 就绪
    // ★ C4 修复（主因）：用 present 队列的【裸设备】建 list/fence，不要用 g_dev（ReShade 包装设备）——
    //   否则得到 ReShade 包装 list，提交给裸 present 队列 → 运行时把 wrapper 当内部 list 解析 → AV。
    //   资源（g_heap/g_psoFmt8/g_outp8/g_upBuf）本就是 native（ReShade 不包装 heap/resource/PSO/fence），裸 list 可直接用。
    // 2026-11-13 方案2 C4三套轮转：一次建满 3 套 allocator+list（每套建完立即 Close），fence 仍只建一个。
    //   判断条件用"第 3 套是否已建"（外加 fence 缺失）⇒ 任何一套创建失败时不会留下"建了一半就永远不再建"的
    //   状态：下次进来判断仍为 false，会整轮重建。
    // 2026-11-13 c4fix 阻断2：懒建判据改为 g_bbBuilt（不再用"g_bbCl[2] 非空"——单套重建期间会把某一套置空，
    //   不能因此触发整轮释放：另两套可能还在 GPU 上执行）。创建失败仍保持 g_bbBuilt=false，下次整轮重来。
    if (!g_bbBuilt) {
        for (int bi = 0; bi < 3; ++bi) {
            g_c4HeapBindings.sets[bi] = {};
            g_bbAl[bi].Reset(); g_bbCl[bi].Reset();   // 2026-11-13 方案2：重试前先放开上次建了一半的套（防重复建导致泄漏）
        }
        ComPtr<ID3D12Device> bareDev;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&bareDev))) || !bareDev) { C4DiagEarly(5, "bare_dev"); Log("C4-S3: 取 present 队列裸设备失败"); return; }
        UINT hr0[3] = { 0, 0, 0 };                                  // 2026-11-13 方案2：3 套的初始 Close 结果
        for (int bi = 0; bi < 3; ++bi) {                            // 2026-11-13 方案2：沿用 g_xqAl/g_xqCl 先例的"循环 3 次 Create+Close"
            if (FAILED(bareDev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_bbAl[bi])))) { C4DiagEarly(6, "bb_alloc"); Log("C4-S3: 建 allocator 失败 bi=%d", bi); return; }
            if (FAILED(bareDev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_bbAl[bi].Get(), nullptr, IID_PPV_ARGS(&g_bbCl[bi])))) { C4DiagEarly(7, "bb_list"); Log("C4-S3: 建 list 失败 bi=%d", bi); return; }
            hr0[bi] = (UINT)g_bbCl[bi]->Close();                    // 2026-11-13 方案2：每套 list 建完立即 Close（Reset 前的合法状态）
            g_bbBad[bi] = false;                                    // 2026-11-13 c4fix：新建的套先视为有效
            if (FAILED((HRESULT)hr0[bi])) {                         // 2026-11-13 c4fix 阻断2：初建 Close 失败 → 该套失效（Close 失败的 list 永远不能再 Reset，只能重建）
                g_bbBad[bi] = true;
                Log("C4-S3: 初建 Close 失败 bi=%d hr=0x%08X → 标记失效，等轮到时单独重建", bi, hr0[bi]);
            }
            g_bbFvUsed[bi] = 0;                                     // 2026-11-13 方案2：新套尚未登记任何提交
        }
        if (FAILED(bareDev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_bbFe)))) { C4DiagEarly(8, "bb_fence"); return; }
        g_bbBuilt = true;                                           // 2026-11-13 c4fix：整轮建成（个别套可能已标失效，由下面的单套重建处理）
        Log("C4-S3: 已用裸设备建 3 套 compute list + fence（bareDev=%p，list=%p/%p/%p，初始 Close hr=0x%08X/0x%08X/0x%08X）",
            (void*)bareDev.Get(), (void*)g_bbCl[0].Get(), (void*)g_bbCl[1].Get(), (void*)g_bbCl[2].Get(), hr0[0], hr0[1], hr0[2]);   // 2026-11-13 方案2：改为报告 3 套
    }
    // 2026-11-13 c4fix 阻断2：轮到失效套 → 其围栏已完成（上面的选套保证）才单独重建；重建失败跳过本帧。
    if (g_bbBad[ai]) {
        if (!C4RebuildSet(q, ai)) { C4DiagEarly(15, "bad_set_rebuild_fail"); return; }
    }
    C4EnsureBbSrv(tex, ai);                                        // 2026-11-13 c4srv：按套号 ai 写本套的 T_src SRV（原按 parity）
    {   // ★ F6 诊断：只抽样 Reset 生命周期，复用选套时的围栏快照。
        static unsigned rl = 0;
        const bool rlog = g_hotDiagOn && ((rl++ % 300) == 0);
        if (rlog) Log("C4-S3: KICK Reset 前 ai=%d al=%p cl=%p fe=%p fv=%llu fvUsed=%llu done=%llu frame=%d",
                      ai, (void*)g_bbAl[ai].Get(), (void*)g_bbCl[ai].Get(), (void*)g_bbFe.Get(),
                      (unsigned long long)g_bbFv, (unsigned long long)g_bbFvUsed[ai], (unsigned long long)bbDone, frame);
        HRESULT hrAl = g_bbAl[ai]->Reset();
        HRESULT hrCl = (SUCCEEDED(hrAl)) ? g_bbCl[ai]->Reset(g_bbAl[ai].Get(), nullptr) : hrAl;
        if (rlog) Log("C4-S3: KICK Reset 后 ai=%d hrAl=0x%08X hrCl=0x%08X（frame=%d）", ai, (unsigned)hrAl, (unsigned)hrCl, frame);
        if (FAILED(hrAl) || FAILED(hrCl)) {
            // 2026-11-13 c4fix 阻断2：删除原"无条件补救 Close"——对已关闭的 list 再 Close 返回 E_FAIL，
            //   对 Close 失败过的 list 也救不回（它永远不能再 Reset）。改为把该套标记失效，跳过本帧；
            //   下次轮到它且围栏已完成时由 C4RebuildSet 单独重建（allocator Reset 失败则连 allocator 一起重建）。
            g_bbBad[ai] = true;
            C4DiagEarly(9, "reset_fail");
            Log("C4-S3: KICK Reset 失败 ai=%d hrAl=0x%08X hrCl=0x%08X → 标记失效，等轮到时单独重建", ai, (unsigned)hrAl, (unsigned)hrCl);
            return;
        }
    }
    ID3D12GraphicsCommandList* cl = g_bbCl[ai].Get();              // 2026-11-13 方案2：录制用本套的 list
    const UINT srcSlot = C4BbSrcSlot(ai);                          // 2026-11-13 c4srv：读本套的 T_src SRV（原按 parity）
    const UINT uavSlot = (ai == 0) ? kSrvOutp8 : (ai == 1) ? kSrvOutp8b : kSrvOutp8c;  // 2026-11-14 c4outp3：UAV 按套号 ai 索引
    Barrier(cl, tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cl, g_outp8[ai].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // ReShade 原生堆仍需通过四方 canonical COM identity 校验；只对相同对象复用结论。
    // Unknown（如临时 QI/GetDevice 失败）不缓存，沿用原 fallback；已确认的 mismatch 也走原 fallback。
    auto& cache = g_c4HeapBindings;
    ID3D12DescriptorHeap* const heap = g_heap.Get();
    ID3D12Device* const dev = g_dev.Get();
    if (cache.heap.Get() != heap || cache.queue.Get() != q || cache.dev.Get() != dev || cache.buildGen != g_buildGen) {
        for (auto& set : cache.sets) set = {};
        cache.heap = heap;
        cache.queue = q;
        cache.dev = dev;
        cache.buildGen = g_buildGen;
    }
    C4HeapBinding& binding = cache.sets[ai];
    if (binding.list != cl) {
        binding = {};
        binding.list = cl;
    }
    if (!binding.decided) {
        static const GUID kC4IidReShadeUnwrappedObject =
            { 0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 } };
        // canonical：对象若是 ReShade 代理，QI 私有 IID 得到 _orig；若 E_NOINTERFACE，视为对象本身即原生（别名限制：
        // 其他不转发该 IID 的包装层也会被视为“原生”，之后 IUnknown identity 比较不一致时落入 mismatch）。其它失败 => unknown。
        // 最后取 IID_IUnknown 作为 COM identity。out 为 AddRef 持有，ComPtr 配平。
        auto c4Canon = [](IUnknown* obj, ComPtr<IUnknown>& out) -> HRESULT {
            out.Reset();
            if (!obj) return E_POINTER;
            ComPtr<IUnknown> base;
            void* pBase = nullptr;
            HRESULT hrQ = obj->QueryInterface(kC4IidReShadeUnwrappedObject, &pBase);
            if (SUCCEEDED(hrQ) && pBase) {
                base.Attach(static_cast<IUnknown*>(pBase));
            } else {
                if (pBase) static_cast<IUnknown*>(pBase)->Release();
                if (hrQ != E_NOINTERFACE) return FAILED(hrQ) ? hrQ : E_FAIL;
                base = obj;
            }
            return base.As(&out);
        };
        void* pUnwrapped = nullptr;
        const HRESULT hrUnwrap = heap ? heap->QueryInterface(kC4IidReShadeUnwrappedObject, &pUnwrapped) : E_POINTER;
        ComPtr<ID3D12DescriptorHeap> c4Cand;
        if (SUCCEEDED(hrUnwrap) && pUnwrapped)
            c4Cand.Attach(static_cast<ID3D12DescriptorHeap*>(pUnwrapped));
        else if (pUnwrapped)
            static_cast<IUnknown*>(pUnwrapped)->Release();   // 防御：失败却给了指针时不泄漏，仍走原路径
        // 设备身份：heap 所属设备（候选原生 heap 的 GetDevice；无候选时用 g_heap 仅作日志）/ present 队列设备 / C4 list 设备 / g_dev
        ComPtr<ID3D12Device> c4HpDev, c4QDev, c4LDev;
        ID3D12DescriptorHeap* c4HpOwner = c4Cand ? c4Cand.Get() : heap;
        const HRESULT hrHpDev = c4HpOwner ? c4HpOwner->GetDevice(IID_PPV_ARGS(&c4HpDev)) : E_POINTER;
        const HRESULT hrQDev = q->GetDevice(IID_PPV_ARGS(&c4QDev));
        const HRESULT hrLDev = cl->GetDevice(IID_PPV_ARGS(&c4LDev));
        ComPtr<IUnknown> c4IdG, c4IdH, c4IdQ, c4IdL;
        const HRESULT hrIdG = c4Canon(dev, c4IdG);
        const HRESULT hrIdH = c4Canon(c4HpDev.Get(), c4IdH);
        const HRESULT hrIdQ = c4Canon(c4QDev.Get(), c4IdQ);
        const HRESULT hrIdL = c4Canon(c4LDev.Get(), c4IdL);
        const bool c4IdKnown = SUCCEEDED(hrIdG) && SUCCEEDED(hrIdH) && SUCCEEDED(hrIdQ) && SUCCEEDED(hrIdL)
                               && c4IdG && c4IdH && c4IdQ && c4IdL;
        const bool c4IdMatch = c4IdKnown && c4IdG.Get() == c4IdH.Get() && c4IdG.Get() == c4IdQ.Get() && c4IdG.Get() == c4IdL.Get();
        const bool c4UseUnwrapped = (c4Cand != nullptr) && c4IdMatch;
        if (c4UseUnwrapped) binding.native = c4Cand;
        // E_NOINTERFACE 是稳定结论；其余未知结果允许下次重试，不误记为通过或确定不匹配。
        binding.decided = (c4Cand && c4IdKnown) || (hrUnwrap == E_NOINTERFACE && !pUnwrapped);
        const unsigned probe = ++binding.probes;
        if (probe == 1 || binding.decided || (g_hotDiagOn && (probe % 300) == 0)) {
            Log("C4-PRESENT-TRIM: heap-unwrap ai=%d gen=%d heap=%p unwrapHr=0x%08X candidate=%p identity=%s path=%s cached=%d",
                ai, cache.buildGen, (void*)heap, (unsigned)hrUnwrap, (void*)c4Cand.Get(),
                c4IdKnown ? (c4IdMatch ? "match" : "mismatch") : "unknown",
                c4UseUnwrapped ? "native(unwrapped)" : "fallback(g_heap)", (int)binding.decided);
            Log("C4-S3: heap-unwrap 设备 raw/canon g_dev=%p/%p heapDev=%p/%p qDev=%p/%p listDev=%p/%p hr(heapDev,qDev,listDev)=0x%08X,0x%08X,0x%08X canonHr(g,h,q,l)=0x%08X,0x%08X,0x%08X,0x%08X",
                (void*)dev, (void*)c4IdG.Get(), (void*)c4HpDev.Get(), (void*)c4IdH.Get(),
                (void*)c4QDev.Get(), (void*)c4IdQ.Get(), (void*)c4LDev.Get(), (void*)c4IdL.Get(),
                (unsigned)hrHpDev, (unsigned)hrQDev, (unsigned)hrLDev,
                (unsigned)hrIdG, (unsigned)hrIdH, (unsigned)hrIdQ, (unsigned)hrIdL);
        }
    }
    ID3D12DescriptorHeap* hh[] = { binding.native ? binding.native.Get() : heap };
    cl->SetDescriptorHeaps(1, hh);
    SetPass(cl, g_psoFmt8.Get(), srcSlot, srcSlot, srcSlot, srcSlot, srcSlot, uavSlot, uavSlot, g_outW, g_outH);
    if (rr) {
        auto& pack = g_rrPackedGuides[ai];
        const UINT descriptors = kSrvRrGuides + 4u * ai;
        auto mvFormat = rr->motion->GetDesc().Format;
        if (mvFormat == DXGI_FORMAT_R16G16_TYPELESS) mvFormat = DXGI_FORMAT_R16G16_FLOAT;
        if (mvFormat == DXGI_FORMAT_R16G16B16A16_TYPELESS) mvFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        RrPackGuide(cl, hh[0], descriptors, rr->motion.Get(), mvFormat,
                    pack.motion.Get(), g_psoMvPack.Get(), rr->motionRect);
        RrPackGuide(cl, hh[0], descriptors + 2, rr->depth.Get(), UnwrapDepthSrvFormat(rr->depth->GetDesc().Format),
                    pack.depth.Get(), g_psoDepthPack.Get(), rr->depthRect);
    }
    Barrier(cl, g_outp8[ai].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);   // 2026-11-14 c4outp3
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = g_outp8[ai].Get();   // 2026-11-14 c4outp3：拷贝源改用 ai 索引
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    // 落槽的颜色必须与当前帧号来自同一次采集；wmtOn 时使用另存的 g_outp8Hold[ai]，否则使用 g_outp8[ai]。
    if (!noPublish) {
    Barrier(cl, g_upBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = g_upBuf.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = (UINT64)slot * g_upSlotBytes + g_upOffC;
    dst.PlacedFootprint.Footprint.Format = g_upFmtC;
    dst.PlacedFootprint.Footprint.Width = g_upW;
    dst.PlacedFootprint.Footprint.Height = g_upH;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = g_upPitchC;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    // r28 块4：MV 入槽 —— g_mvHist[frame%8] → g_upBuf(slot, g_upOffM)
    // 在录入 MV 拷贝前用同一帧的专用 fence 排 GPU Wait；失败则只发布颜色，B 取零 MV。
    if (r28Live) { g_r28[slot].mvOk = 0; g_r28[slot].depOk = 0; g_r28[slot].hudlessOk = 0; g_r28[slot].uiOk = 0; }
    if (r28Live && g_hudProtectMode.load(std::memory_order_relaxed) != 0) {
        ID3D12Resource* hudTex = pairedHudTex;
        if (hudTex && BformEnsureHudlessXfer()) {
            const D3D12_RESOURCE_DESC hd = hudTex->GetDesc();
            if (hd.Width == g_upW && hd.Height == g_upH) {
                ID3D12Resource* copySrc = nullptr;
                if (hd.Format == g_upFmtC) {
                    Barrier(cl, hudTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    copySrc = hudTex;
                } else {
                    // Convert hudTex through g_psoFmt8 into g_outp8[ai] using a dedicated SRV slot
                    // (NEVER overwrite srcSlot in the same command list, or BackBuffer's earlier dispatch reads hudTex!).
                    const UINT hudSrcSlot = kSrvBbHudBase + (UINT)ai;
                    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                    sd.Format = hd.Format;
                    if (sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || sd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS)
                        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    else if (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || sd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS)
                        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    else if (sd.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS)
                        sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    else if (sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS)
                        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sd.Texture2D.MipLevels = 1;
                    D3D12_CPU_DESCRIPTOR_HANDLE sh = g_heap->GetCPUDescriptorHandleForHeapStart();
                    sh.ptr += (SIZE_T)hudSrcSlot * g_inc;
                    dev->CreateShaderResourceView(hudTex, &sd, sh);
                    Barrier(cl, g_outp8[ai].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    Barrier(cl, hudTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    SetPass(cl, g_psoFmt8.Get(), hudSrcSlot, hudSrcSlot, hudSrcSlot, hudSrcSlot, hudSrcSlot, uavSlot, uavSlot, g_outW, g_outH);
                    Barrier(cl, hudTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                    Barrier(cl, g_outp8[ai].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    copySrc = g_outp8[ai].Get();
                }
                if (copySrc) {
                    Barrier(cl, g_upHudBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION hDst{};
                    hDst.pResource = g_upHudBuf.Get();
                    hDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    hDst.PlacedFootprint.Offset = (UINT64)slot * g_upHudSlotBytes;
                    hDst.PlacedFootprint.Footprint.Format = g_upFmtC;
                    hDst.PlacedFootprint.Footprint.Width = g_upW;
                    hDst.PlacedFootprint.Footprint.Height = g_upH;
                    hDst.PlacedFootprint.Footprint.Depth = 1;
                    hDst.PlacedFootprint.Footprint.RowPitch = g_upPitchC;
                    D3D12_TEXTURE_COPY_LOCATION hSrc{};
                    hSrc.pResource = copySrc;
                    hSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    hSrc.SubresourceIndex = 0;
                    cl->CopyTextureRegion(&hDst, 0, 0, 0, &hSrc, nullptr);
                    Barrier(cl, g_upHudBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    if (copySrc == hudTex) {
                        Barrier(cl, hudTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                    }
                    g_r28[slot].hudlessOk = 1;
                    static bool s_loggedHudUpload = false;
                    if (!s_loggedHudUpload) {
                        s_loggedHudUpload = true;
                        Log("BFORM-HUD: 首帧无HUD底图已跨卡入槽 slot=%d frame=%d (%ux%u fmt=%d -> %d)",
                            slot, frame, (unsigned)hd.Width, (unsigned)hd.Height, (int)hd.Format, (int)g_upFmtC);
                    }
                }
            }
        }
    }
    if (r28Live && InterlockedCompareExchange(&g_r28MvEn, 0, 0)) {
        const MvFenceRec mv = rr ? rrCapture : MvFenceFor((LONG)frame);
        bool mvReady = rr != nullptr;
        if (!rr && mv.v && g_upMw && g_upMh && g_upPitchM) {
            const UINT64 done = mv.fence->GetCompletedValue();
            const HRESULT hr = (done == UINT64_MAX) ? DXGI_ERROR_DEVICE_REMOVED
                : (done >= mv.v) ? S_OK : q->Wait(mv.fence, mv.v);
            mvReady = SUCCEEDED(hr);
            if (!mvReady) {
                const LONG fails = InterlockedIncrement(&g_mvPairCntWaitFail);
                if (fails <= 5 || fails % 300 == 0)
                    Log("MVPAIR: C4 Wait 失败 frame=%d v=%llu hr=0x%08X → 零 MV", frame, (unsigned long long)mv.v, (unsigned)hr);
            }
        }
        if (mvReady) {
            InterlockedIncrement(&g_mvPairCntC4Ok);
            D3D12_TEXTURE_COPY_LOCATION mvDst{};
            mvDst.pResource = g_upBuf.Get();
            mvDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            mvDst.PlacedFootprint.Offset = (UINT64)slot * g_upSlotBytes + g_upOffM;
            mvDst.PlacedFootprint.Footprint.Format = g_upFmtM;
            mvDst.PlacedFootprint.Footprint.Width  = g_upMw;
            mvDst.PlacedFootprint.Footprint.Height = g_upMh;
            mvDst.PlacedFootprint.Footprint.Depth  = 1;
            mvDst.PlacedFootprint.Footprint.RowPitch = g_upPitchM;
            D3D12_TEXTURE_COPY_LOCATION mvSrc{};
            mvSrc.pResource = rr ? g_rrPackedGuides[ai].motion.Get() : g_mvHist[frame & 7].Get();
            mvSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            mvSrc.SubresourceIndex = 0;
            Barrier(cl, mvSrc.pResource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->CopyTextureRegion(&mvDst, 0, 0, 0, &mvSrc, nullptr);
            Barrier(cl, mvSrc.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            g_r28[slot].guideMvScale = mv.guideMvScale;
            g_r28[slot].mvOk = 1;
            if (g_upDw && g_upDh && g_upPitchD && (rr || g_depthHist[frame & 7])) {
                D3D12_TEXTURE_COPY_LOCATION depDst{};
                depDst.pResource = g_upBuf.Get();
                depDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                depDst.PlacedFootprint.Offset = (UINT64)slot * g_upSlotBytes + g_upOffD;
                depDst.PlacedFootprint.Footprint.Format = g_upFmtD;
                depDst.PlacedFootprint.Footprint.Width  = g_upDw;
                depDst.PlacedFootprint.Footprint.Height = g_upDh;
                depDst.PlacedFootprint.Footprint.Depth  = 1;
                depDst.PlacedFootprint.Footprint.RowPitch = g_upPitchD;
                D3D12_TEXTURE_COPY_LOCATION depSrc{};
                depSrc.pResource = rr ? g_rrPackedGuides[ai].depth.Get() : g_depthHist[frame & 7].Get();
                depSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                depSrc.SubresourceIndex = 0;
                Barrier(cl, depSrc.pResource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cl->CopyTextureRegion(&depDst, 0, 0, 0, &depSrc, nullptr);
                Barrier(cl, depSrc.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                g_r28[slot].depOk = 1;
            }
        } else {
            InterlockedIncrement(&g_mvPairCntC4Rej);
        }
    }
    }
    if (!noPublish) Barrier(cl, g_upBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, g_outp8[ai].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    Barrier(cl, tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    // 成功的 Close/提交细节仅在 F6 诊断时抽样；实际失败仍走原处理。
    static unsigned c4KickLogCount = 0;
    const bool c4KickRlog = g_hotDiagOn && ((c4KickLogCount++ % 300) == 0);
    if (c4KickRlog) Log("C4-S3: KICK 录制完毕，准备 Close（frame=%d）", frame);
    HRESULT hrClose = cl->Close();
    if (c4KickRlog) Log("C4-S3: KICK Close hr=0x%08X（frame=%d）", (unsigned)hrClose, frame);
    if (FAILED(hrClose)) {                                   // 2026-11-13 c4fix 阻断2：录制 Close 失败 → 该套失效（不可再 Reset，只能重建）
        g_bbBad[ai] = true;
        Log("C4-S3: KICK Close 失败 ai=%d hr=0x%08X → 标记失效，等轮到时单独重建", ai, (unsigned)hrClose);
        C4DiagEarly(10, "close_fail");
        return;
    }
    if (c4KickRlog) Log("C4-S3: KICK 录制完成，准备提交（frame=%d slot=%d）", frame, slot);
    ID3D12CommandList* ls[] = { cl };

    if (r28Live) {
        // 给切代封存记录本次写入的退休值；下一次 Signal(bbFe) 使用同一个值。
        g_r28[slot].bvProducer = g_bbFv + 1;
        unsubmitted.slot = -1;
    }
    q->ExecuteCommandLists(1, ls);                          // 提交到 present 队列（FIFO，晚于捕获）
    if (c4KickRlog) Log("C4-S3: KICK 已提交（frame=%d）", frame);
    UINT64 v2 = 0;
    HRESULT hrSigFe2 = S_OK;
    if (!noPublish) {   // step2wm：wmtOnly/noPublish 帧没写槽，不推进共享就绪围栏
        v2 = ++g_xqFv2;
        hrSigFe2 = q->Signal(g_xqFe2.Get(), v2);            // 共享围栏通知 B（★ HOTDIAG：保存返回值；调用顺序/参数不变）
    }
    UINT64 bv = ++g_bbFv;
    HRESULT hrSigBb = q->Signal(g_bbFe.Get(), bv);           // 自己的完成围栏（下帧复用分配器前查）
    // 2026-11-13 方案2 C4三套轮转：把本套登记为 bv。Signal 成功时这是 GPU 真正会到达的值；
    //   Signal 失败时也登记 bv、绝不置 0 —— 置 0 等于宣称"该套无在途提交"，下一轮闸门会放行并 Reset 一个
    //   可能仍在用的 allocator。
    // 2026-11-13 c4fix 阻断3：Signal 失败时没有任何后续机制会把完成值推过 bv（若三套都失败，used=1/2/3、
    //   完成值 0，之后永远 busy、再无提交和 Signal → C4 永久停摆）。因此把 bv 记为欠账 g_bbSigOwed，
    //   下一次 C4Kick 在 busy 判断之前先在同一队列补打 Signal(g_bbFe, 欠账)，成功才清零、失败则本帧不做任何 Reset。
    if (rr) {
        rr->presentFence = g_bbFe;
        rr->presentValue = bv;
    }
    g_bbFvUsed[ai] = bv;                                     // 2026-11-13 方案2：登记本套的围栏值（选中该套时据此判 busy）
    if (FAILED(hrSigBb)) {
        if (bv > g_bbSigOwed) g_bbSigOwed = bv;              // 单调围栏：补打最大的欠账值即覆盖所有更小的
        g_bbSigOwedQ = q;
        Log("C4-S3: KICK Signal(bbFe,%llu) 失败 hr=0x%08X ai=%d → 记欠账，下次 KICK 先补打", (unsigned long long)bv, (unsigned)hrSigBb, ai);
    }
    if (c4KickRlog)
        Log("C4-S3: KICK Signal(bbFe) hr=0x%08X bv=%llu frame=%d", (unsigned)hrSigBb, (unsigned long long)bv, frame);
    // r28 块2 单一事务发布：先写令牌/诊断字段，再 CAS COLW→READY 或 SEALED
    // 注意：UiPublishSlot 两条路径都要调（令牌 valid 字段供 B 侧 UiTokenValid）
    g_slotReadyFv[slot] = v2;   // 诊断/r28<2 读；r28=2 也要写
    // 发布槽位
    UiPublishSlot((int)slot, frame, g_outp8[ai].Get(), v2, 0.0f, 0.0f);
    if (rr) rrLock.unlock();
    if (r28Live) {
        if (FAILED(hrSigFe2)) R28Seal(slot, bv);
        else                  R28PublishReady(slot, v2);
    }
    g_upLastSlot = slot;
    if (g_hotDiagOn) {   // ★ HOTDIAG：成功 KICK 低频记录（每 300 次一条；Signal 失败首次及每 300 次一条）
        g_c4LastOkFrame = frame; g_c4LastOkSlot = slot;
        static volatile LONG okn = 0, sigFail = 0;
        LONG n = InterlockedIncrement(&okn);
        if (FAILED(hrSigFe2)) {
            LONG f = InterlockedIncrement(&sigFail);
            if (f == 1 || (f % 300) == 0)
                Log("HOTDIAG C4SIGFAIL n=%ld frame=%d v2=%llu hr=0x%08X fail=%ld",
                    n, frame, (unsigned long long)v2, (unsigned)hrSigFe2, f);
        }
        if (n == 1 || (n % 300) == 0)
            Log("HOTDIAG C4OK n=%ld frame=%d slot=%d v2=%llu hrSigFe2=0x%08X",
                n, frame, slot, (unsigned long long)v2, (unsigned)hrSigFe2);
    }
    // Without a super-resolution callback this is the sole worker producer.
    if (guidelessFrame && !rr && SUCCEEDED(hrSigFe2) &&
        g_guidelessActive.load(std::memory_order_acquire)) {
        QueueWorkerFrame(frame, slot);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) Log("DX12 Guide-less: C4 queued worker frame=%d slot=%d", frame, slot);
    }
    if (rr && SUCCEEDED(hrSigFe2)) {
        QueueWorkerFrame(frame, slot);
        static unsigned rrPublishes = 0;
        if (++rrPublishes <= 3 || g_hotDiagOn || rrPublishes % 300 == 0)
            Log("OpenRR: C4 published frame=%d slot=%d fence=%llu", frame, slot, (unsigned long long)v2);
    }
    static unsigned cn = 0;
    if ((cn++ % 300) == 0) Log("C4-S3: 已落槽 frame=%d slot=%d 就绪围栏=%llu", frame, slot, (unsigned long long)v2);
}

// 在钩子里判断：这次提交的 list 里是否含"我们录过转换的那条" → 是则 Signal + 启动我们队列上的颜色拷贝
// 改为"每次提交都打一个记号"：不再依赖 list 指针身份（实测游戏提交的 list 与我们录的不是同一对象）
//   记号只会往后排 ⇒ 只要等"最新一次提交的记号"，就能保证此前已入队的换算全都执行完
static void XferMaybeKick(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    static volatile LONG dq = 0; if (InterlockedIncrement(&dq) <= 3) Log("XFERDBG3: XferMaybeKick 被调用 | xqFe=%p xferOwn=%d", (void*)g_xqFe.Get(), (int)g_xferOwn);
    if (!g_xqFe) return;
    // 2026-11-19 mvpair：g_worker.q / g_bpQ 建在 worker 设备（9070）上，对游戏设备的 g_xqFe Signal 必然
    //   E_INVALIDARG（日志 0x80070057 实证），也从不提交含游戏 MV 拷贝的 list。直接跳过：不占 g_xqFv 号、
    //   不改 g_lastSigV（旧行为里失败的 v 永远不会到达，只是被后面更大的值顺带覆盖），因此无任何依赖受损。
    //   g_xqQ 在游戏设备上，旧颜色记号照旧；MV 由 HookECL 独立配对。
    if (q == g_worker.q.Get() || q == g_bpQ.Get()) return;
    UINT64 v = (UINT64)InterlockedIncrement64((volatile LONG64*)&g_xqFv);
    HRESULT hrSig = q->Signal(g_xqFe.Get(), v);
    if (BtIsEnabled()) {
        int om = 0;
        if (lists) for (UINT i = 0; i < n && !om; ++i)
            if ((ID3D12CommandList*)lists[i] == (ID3D12CommandList*)g_ourList) om = 1;
        BtTrace("QUEUE_SIGNAL", g_frame, "dispatch",
                "queue=0x%llx fence=0x%llx side=g value=%llu hr=0x%08lX n=%u our_list_match=%d",
                BtPtr(q), BtPtr(g_xqFe.Get()), (unsigned long long)v, (unsigned long)hrSig, n, om);
    }
    g_lastSigV = v;
}
// 游戏内共享可行性探测：游戏设备 ↔ worker 设备
// ===== R2：跨卡共享 buffer（颜色进 / 答案出）=====
          // 头部 512B，载荷从 +512 开始

static bool MakeXBuf(UINT64 bytes, const char* tag,
                     ComPtr<ID3D12Heap>& hA, ComPtr<ID3D12Resource>& bA,
                     ComPtr<ID3D12Heap>& hB, ComPtr<ID3D12Resource>& bB) {
    const UINT64 ALIGN = 65536;
    UINT64 sz = ((bytes + ALIGN - 1) / ALIGN) * ALIGN;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = sz;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Properties.CreationNodeMask = 1; hd.Properties.VisibleNodeMask = 1;
    hd.Alignment = ALIGN;
    hd.Flags = (D3D12_HEAP_FLAGS)(D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER);
    HRESULT h = g_dev->CreateHeap(&hd, IID_PPV_ARGS(hA.GetAddressOf()));
    if (FAILED(h)) { Log("R2 %s: 建堆 0x%08X", tag, (unsigned)h); return false; }
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = sz; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    h = g_dev->CreatePlacedResource(hA.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bA.GetAddressOf()));
    if (FAILED(h)) { Log("R2 %s: 游戏侧 placed 0x%08X", tag, (unsigned)h); return false; }
    HANDLE sh = nullptr;
    h = g_dev->CreateSharedHandle(hA.Get(), nullptr, GENERIC_ALL, nullptr, &sh);
    if (FAILED(h)) { Log("R2 %s: 导出 0x%08X", tag, (unsigned)h); return false; }
    h = g_worker.dev->OpenSharedHandle(sh, IID_PPV_ARGS(hB.GetAddressOf()));
    CloseHandle(sh);
    if (FAILED(h)) { Log("R2 %s: worker 打开 0x%08X", tag, (unsigned)h); return false; }
    h = g_worker.dev->CreatePlacedResource(hB.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bB.GetAddressOf()));
    if (FAILED(h)) { Log("R2 %s: worker 侧 placed 0x%08X", tag, (unsigned)h); return false; }
    Log("R2 %s: OK (%llu 字节)", tag, (unsigned long long)sz);
    return true;
}

// 可选：游戏目录放 xess_proxy.nrstart.txt，内容 0 → 初始不接管 NR（进场景后按 F10 再开）
static bool g_nrStartChecked = false;
static void NrStartFromFile() {
    static std::once_flag once;
    std::call_once(once, [] {
        g_nrStartChecked = true;
        std::string p = ModuleDir() + "xess_proxy.nrstart.txt";
        FILE* f = nullptr; char b[8] = { 0 };
        if (fopen_s(&f, p.c_str(), "r") == 0 && f) {
            if (fgets(b, sizeof(b), f)) {
                if (b[0] == '0') { g_nrOn = false; Log("启动: xess_proxy.nrstart.txt=0 → NR 初始关闭（进场景后按快捷键开）"); }
                else if (b[0] == '1') { g_nrOn = true; Log("启动: xess_proxy.nrstart.txt=1 → NR 初始开启"); }
            }
            fclose(f);
        }
    });
}

// ===== C4 方案A · S0：addon 把 present 队列原生指针交给核心（只记录，不改时序）=====
// 2077 交换链所属那条 present 队列（DIRECT）；S1 会换挂它的 ExecuteCommandLists 虚表。
// 开关：无。addon 每帧在 on_present 调 AmdNrSetPresentQueue(queue->get_native())，失败无害。
extern "C" __declspec(dllexport) void AmdNrSetPresentQueue(void* queue) {
    if (!queue) return;
    if (queue == g_bpQ.Get() || queue == g_worker.q.Get()) return;
    if (g_worker.dev) {
        ComPtr<ID3D12Device> qDev;
        auto* cq = static_cast<ID3D12CommandQueue*>(queue);
        if (SUCCEEDED(cq->GetDevice(IID_PPV_ARGS(&qDev))) && qDev) {
            if (qDev.Get() == g_worker.dev.Get()) return;
            const LUID a = qDev->GetAdapterLuid();
            const LUID b = g_worker.dev->GetAdapterLuid();
            if (a.LowPart == b.LowPart && a.HighPart == b.HighPart) return;
        }
    }
    g_presentQueue = queue;
    InstallPresentQueueHook();   // S1：首次交到即换挂 ECL 虚表（观察钩子，幂等）
    static int n = 0;
    if ((n++ % 60) == 0) Log("C4-S0: present 队列 = %p（收到 %d 次）", queue, n);
}

// ===== C4 方案A · S2：三导出（NeedFinal 门 / BbHandoff 交接 / BbSlotFree 归还）=====
static std::mutex g_coreInitMtx;
static std::atomic<bool> g_coreInited{false};
static std::atomic<bool> g_coreGaveUp{false};
static std::atomic<bool> g_evalEverSeen{false};

static uint32_t g_guidelessPresentStreak = 0;

static void EnsureStartupSavedParamsLoaded();
static void ApplyMissingPipelineDefaults();
static bool RebuildNetResolution(UINT wantW, UINT wantH, ID3D12Resource* color,
                                 ID3D12Resource* mvRes, ID3D12Resource* depRes, ID3D12Resource* outp,
                                 bool forceBformReset = false);

static bool EnsureGuidelessInitLocked(ID3D12Resource* tex) {
    if (g_coreInited.load(std::memory_order_acquire)) return true;
    if (g_coreGaveUp.load(std::memory_order_acquire) || !tex) return false;
    UiGateBusyGuard initBusyGuard;
    NrStartFromFile();
    R28ReadCfg();
    EnsureStartupSavedParamsLoaded();
    if (FAILED(tex->GetDevice(__uuidof(ID3D12Device), (void**)g_dev.GetAddressOf())) || !g_dev) {
        g_coreGaveUp.store(true, std::memory_order_release);
        return false;
    }
    g_outpRes = tex;
    const D3D12_RESOURCE_DESC td = tex->GetDesc();
    ComputeNetDims((int)g_nrScaleMode, (UINT)td.Width, td.Height, kNetW, kNetH);
    Log("DX12 无超分 Guide-less 启动 NR 推理尺寸: %ux%u (nr_scale_mode=%d, backbuffer=%ux%u fmt=%d)",
        kNetW, kNetH, (int)g_nrScaleMode, (UINT)td.Width, td.Height, (int)td.Format);
    if (!BuildResources(g_dev.Get(), tex, nullptr, nullptr, tex) || !WorkerInit(g_dev.Get())) {
        InterlockedCompareExchange(&nrStartupError, 3, 0);
        g_nrOn = false;
        g_coreGaveUp.store(true, std::memory_order_release);
        Log("!! DX12 Guide-less 初始化失败，永久放弃");
        return false;
    }
    ApplyMissingPipelineDefaults();
    g_bformStage = 6;
    if (!g_gameHwnd) ResolveGameHwnd();
    BformInit(g_dev.Get(), tex, nullptr, nullptr);
    g_worker.th = std::thread(WorkerMain);
    g_guidelessActive.store(true, std::memory_order_release);
    g_coreInited.store(true, std::memory_order_release);
    Log("DX12 Guide-less 初始化完成（无超分 B4K+C4 形态：跨卡 NR + D3D12 HUD 保护，XeFG 自动保持 1x）");
    return true;
}

// S2 仍是观察级：只记录 + log，不录 compute（compute 在 S3）。
extern "C" __declspec(dllexport) int AmdNrNeedFinal() {
    return 1;
}
extern "C" __declspec(dllexport) int AmdNrBbHandoff(void* cl, void* tex, unsigned frameTag) {
    std::optional<ResizeR1::Capture> lease;
    lease.emplace(ResizeR1::epoch.load());
    if (!lease->active) return 1;
    g_c4HandoffSeen.store(true, std::memory_order_release);
    if (!g_evalEverSeen.load(std::memory_order_acquire) && tex && g_guidelessPresentStreak < 60u) {
        ++g_guidelessPresentStreak;
    }
    // DX12 无超分 Guide-less 模式：心跳时间戳必须在 C4GateAllows 闸门前刷新。
    // 否则一旦因首次编译着色器、切屏或加载卡顿 >800ms 进入 UIG_STOPPED，闸门拦住后续帧会
    // 导致 g_g0LastTick 永不更新，UiCloseDetected 永远无法自动恢复（手动关 NR 时 g_nrOn=false 不受影响）。
    if (!g_evalEverSeen.load(std::memory_order_acquire) &&
        g_guidelessActive.load(std::memory_order_acquire) &&
        g_coreInited.load(std::memory_order_acquire) &&
        tex && g_bformOn && !g_disabled && g_nrOn) {
        InterlockedExchange64(&g_g0LastTick, (LONGLONG)GetTickCount64());
        InterlockedExchange(&g_uiPresentsSinceProxy, 0);
    }
    // ★ v4 P13：BbHandoff 闸门（第一道）。UI 停止期间不再登记 pending，并清掉可能残留的旧 pending。
    //   返回 1 而不是 0：addon 侧把返回值当"交接是否被接受"，这里拒收只在内部生效，
    //   不能让它以为链路出错（否则 addon 会走自己的失败路径，行为反而不可控）。
    if (!C4GateAllows()) {
        C4DropPending();
        static int sk = 0;
        if ((sk++ % 60) == 0) Log("C4-S2: BbHandoff 被 UI 闸门拒绝（state 停止/禁用），本帧不登记 pending，累计 %d", sk);
        return 1;
    }
    // DX12 无超分 Guide-less 模式：若游戏从未调用超分接口，则在 Present 侧自动懒初始化并驱动帧号与自适应重建。
    if (!g_evalEverSeen.load(std::memory_order_acquire) && tex && g_bformOn && !g_disabled && g_nrOn) {
        auto* d3dTex = reinterpret_cast<ID3D12Resource*>(tex);
        if (!g_coreInited.load(std::memory_order_acquire)) {
            if (g_guidelessPresentStreak >= 30u) {
                std::lock_guard<std::mutex> initLk(g_coreInitMtx);
                if (!g_evalEverSeen.load(std::memory_order_acquire) && !g_coreInited.load(std::memory_order_acquire)) {
                    EnsureGuidelessInitLocked(d3dTex);
                }
            }
        }
        if (g_guidelessActive.load(std::memory_order_acquire) && g_coreInited.load(std::memory_order_acquire)) {
            InterlockedExchange64(&g_g0LastTick, (LONGLONG)GetTickCount64());
            InterlockedExchange(&g_uiPresentsSinceProxy, 0);
            if (!g_gameHwnd && (frameTag % 60u) == 0u) ResolveGameHwnd();
            g_outpRes = d3dTex;
            const D3D12_RESOURCE_DESC td = d3dTex->GetDesc();
            UINT wantW = 0, wantH = 0;
            ComputeNetDims((int)g_nrScaleMode, (UINT)td.Width, td.Height, wantW, wantH);
            const bool hdrChg = g_bformReady && (BformResolveInputHdrMode() != g_bHdrMode);
            const bool dimChg = (UINT(td.Width) != g_outW || td.Height != g_outH || wantW != kNetW || wantH != kNetH);
            if (dimChg || hdrChg) {
                // 释放本次采集租约后再执行 RebuildNetResolution，避免 ResizeR1::stop 自等
                lease.reset();
                if (RebuildNetResolution(wantW, wantH, d3dTex, nullptr, nullptr, d3dTex, true)) {
                    BformInit(g_dev.Get(), d3dTex, nullptr, nullptr);
                }
                return 1;
            }
            if (!g_bformReady && g_dev) {
                BformInit(g_dev.Get(), d3dTex, nullptr, nullptr);
            }
            ++g_frame;
        }
    }
    ID3D12Resource* pairedHudless = nullptr;
    {
        std::lock_guard<std::mutex> hlk(g_bbHudlessMtx);
        if (g_bbHudlessPendingTex && g_bbHudlessPendingTag == frameTag) {
            pairedHudless = g_bbHudlessPendingTex;
        }
    }
    // v4 P13：pending 三字段的写必须在 g_c4Lock 独占下（与 ClearC4State / C4TakePending 互斥）
    AcquireSRWLockExclusive(&g_c4Lock);
    if (g_rrActive && !g_rrDirectPacked && g_rrPresentFrame < 0) {
        InterlockedExchange(&g_bbPending, 0);
        if (g_rrEvalSeen) {
            // Game did call DLSS-RR this frame; only fallback capture missed. Do NOT hide overlay.
            g_rrEvalSeen = false;
            g_rrMissRun = 0;
            ReleaseSRWLockExclusive(&g_c4Lock);
            return 1;
        }
        const int miss = ++g_rrMissRun;
        ReleaseSRWLockExclusive(&g_c4Lock);
        // 单帧 Present/Evaluate 并发交错不应撕掉覆盖层；连续 4 帧无 RR 才判为真实切入非游戏画面
        if (miss >= 4) {
            if (miss == 4) Log("OpenRR: 连续 %d 帧无 RR 输出，暂卸覆盖层切回直通（恢复后自动重挂）", miss);
            BformPresentShow(false);
        }
        return 1;
    }
    g_rrMissRun = 0;
    g_rrEvalSeen = false;
    g_bbTex = tex;
    g_bbPairedHudlessTex = pairedHudless;
    const bool useLegacyRrC4 = g_rrActive && !g_rrDirectPacked;
    g_bbRayReconstruction = useLegacyRrC4;
    g_bbFrame = useLegacyRrC4 ? g_rrPresentFrame : (LONG)(g_frame - 1);
    g_rrPresentFrame = -1;
    InterlockedExchange(&g_bbPending, 1);   // S3：置 pending，等 present flush 后 C4Kick compute
    ReleaseSRWLockExclusive(&g_c4Lock);
    static int n = 0;
    if ((n++ % 60) == 0) Log("C4-S2: BbHandoff tex=%p frame=%u cl=%p", tex, frameTag, cl);
    return 1;   // 成功（compute 由 C4Kick 在 present 队列上录）
}

extern "C" __declspec(dllexport) int AmdNrIsBformSwapChain(void* sc) {
    if (!sc) return 0;
    if (g_bpSc.Get() == sc) return 1;
    auto* dxgiSc = static_cast<IDXGISwapChain*>(sc);
    if (g_bpOverlayHwnd) {
        ComPtr<IDXGISwapChain1> sc1;
        HWND hwnd = nullptr;
        if (SUCCEEDED(dxgiSc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1 && SUCCEEDED(sc1->GetHwnd(&hwnd)) && hwnd == g_bpOverlayHwnd) {
            return 1;
        }
        DXGI_SWAP_CHAIN_DESC sd{};
        if (SUCCEEDED(dxgiSc->GetDesc(&sd)) && sd.OutputWindow == g_bpOverlayHwnd) return 1;
    }
    if (g_worker.dev) {
        ComPtr<ID3D12Device> scDev;
        if (SUCCEEDED(dxgiSc->GetDevice(IID_PPV_ARGS(&scDev))) && scDev) {
            if (scDev.Get() == g_worker.dev.Get()) return 1;
            const LUID a = scDev->GetAdapterLuid();
            const LUID b = g_worker.dev->GetAdapterLuid();
            if (a.LowPart == b.LowPart && a.HighPart == b.HighPart) return 1;
        }
    }
    return 0;
}

void AmdNrBindOptiFrameLimit(HMODULE host) {
    g_useOptiFrameLimit = true;
    g_optiFrameLimitSetter = nullptr;
    if (host) {
        g_optiFrameLimitSetter = reinterpret_cast<OptiFrameLimitSetter>(
            GetProcAddress(host, "OptiScaler_SetNrFrameLimit"));
    }
    Log("FpsCap: OptiScaler runtime interface %s", g_optiFrameLimitSetter ? "ready" : "unavailable");
}

static bool NrAutoFrameLimitActive(int capMode) {
    return capMode == 1 &&
           BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed)) >= 2 &&
           g_nrOn && !g_disabled && UiGateAllowsNr();
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {

struct NrHighResWaitTimer {
    HANDLE handle = nullptr;
    bool initialized = false;
    ~NrHighResWaitTimer() {
        if (handle) CloseHandle(handle);
    }
    HANDLE Get() {
        if (!initialized) {
            initialized = true;
            handle = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!handle) {
                handle = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
        }
        return handle;
    }
};

static int64_t NrHighResSleepUntilQpc(int64_t targetQpc, int64_t qpcFreq) {
    int64_t nowQpc = TwoRadeonXeFg::NowQpc();
    if (nowQpc >= targetQpc || qpcFreq <= 0) return nowQpc;

    constexpr int64_t kSpinTailNs = 2'000'000LL; // 最后 2ms 用短自旋收口，避免唤醒抖动
    const double remainNsD = (double)(targetQpc - nowQpc) * 1e9 / (double)qpcFreq;
    if (remainNsD > (double)kSpinTailNs) {
        const int64_t timerNs = (int64_t)(remainNsD - (double)kSpinTailNs);
        const int64_t hundredNs = timerNs / 100LL;
        if (hundredNs > 0) {
            static thread_local NrHighResWaitTimer tlTimer;
            HANDLE hTimer = tlTimer.Get();
            if (hTimer) {
                LARGE_INTEGER dueTime{};
                dueTime.QuadPart = -hundredNs;
                if (SetWaitableTimerEx(hTimer, &dueTime, 0, nullptr, nullptr, nullptr, 0)) {
                    WaitForSingleObject(hTimer, 500);
                }
            } else {
                const DWORD ms = (DWORD)(timerNs / 1'000'000LL);
                if (ms > 0) Sleep(ms);
            }
        }
    }

    while ((nowQpc = TwoRadeonXeFg::NowQpc()) < targetQpc) {
        YieldProcessor();
    }
    return nowQpc;
}

struct NrAdaptiveFrameLimiter {
    static constexpr uint32_t kDetectFrames = 24;
    static constexpr double   kOverLimitRatio = 1.035;

    std::mutex mtx;
    bool fallbackActive = false;
    bool loggedNoOpti = false;
    double lastTargetFps = 0.0;
    int lastCapMode = 0;

    uint32_t detectFrames = 0;
    int64_t detectStartQpc = 0;
    int64_t nextDeadlineQpc = 0;

    uint32_t statFrames = 0;
    int64_t statStartQpc = 0;
    double sleepAccumMs = 0.0;
    uint32_t sleepCalls = 0;

    void ResetUnlocked() {
        fallbackActive = false;
        lastTargetFps = 0.0;
        lastCapMode = 0;
        detectFrames = 0;
        detectStartQpc = 0;
        nextDeadlineQpc = 0;
        statFrames = 0;
        statStartQpc = 0;
        sleepAccumMs = 0.0;
        sleepCalls = 0;
    }

    void OnPostPresent(int capMode, double targetFps) {
        static const int64_t kQpcFreq = []() -> int64_t {
            LARGE_INTEGER fq{};
            QueryPerformanceFrequency(&fq);
            return (fq.QuadPart > 0) ? (int64_t)fq.QuadPart : 10'000'000LL;
        }();

        if (targetFps <= 0.0) {
            {
                std::lock_guard<std::mutex> lk(mtx);
                ResetUnlocked();
            }
            if (g_optiFrameLimitSetter) {
                g_optiFrameLimitSetter(0.0f);
            }
            return;
        }

        const int64_t nowQpc = TwoRadeonXeFg::NowQpc();
        const int64_t intervalTicks = (std::max)(
            int64_t(1), (int64_t)std::llround((double)kQpcFreq / targetFps));

        bool useFallback = false;
        bool callOptiSet = false;
        float optiArg = 0.0f;
        bool logNoOptiNow = false;
        bool logSwitchFallback = false;
        double switchMeasuredFps = 0.0;
        uint32_t switchFrames = 0;
        int64_t sleepTargetQpc = 0;

        {
            std::lock_guard<std::mutex> lk(mtx);
            const bool targetChanged = (std::abs(targetFps - lastTargetFps) > 0.05) || (capMode != lastCapMode);
            lastTargetFps = targetFps;
            lastCapMode = capMode;

            if (!g_optiFrameLimitSetter) {
                if (!fallbackActive) {
                    fallbackActive = true;
                    nextDeadlineQpc = nowQpc + intervalTicks;
                    statFrames = 0;
                    statStartQpc = nowQpc;
                    sleepAccumMs = 0.0;
                    sleepCalls = 0;
                    if (!loggedNoOpti) {
                        loggedNoOpti = true;
                        logNoOptiNow = true;
                    }
                }
            } else if (!fallbackActive) {
                callOptiSet = true;
                optiArg = (float)targetFps;
                if (targetChanged || detectStartQpc == 0) {
                    detectStartQpc = nowQpc;
                    detectFrames = 0;
                } else if (++detectFrames >= kDetectFrames) {
                    const double elapsedSec = (double)(nowQpc - detectStartQpc) / (double)kQpcFreq;
                    if (elapsedSec > 0.05) {
                        const double measuredFps = (double)detectFrames / elapsedSec;
                        if (measuredFps > targetFps * kOverLimitRatio) {
                            fallbackActive = true;
                            callOptiSet = true;
                            optiArg = 0.0f; // 释放宿主覆盖，避免双限帧器冲突
                            nextDeadlineQpc = nowQpc + intervalTicks;
                            statFrames = 0;
                            statStartQpc = nowQpc;
                            sleepAccumMs = 0.0;
                            sleepCalls = 0;
                            logSwitchFallback = true;
                            switchMeasuredFps = measuredFps;
                            switchFrames = detectFrames;
                        }
                    }
                    detectStartQpc = nowQpc;
                    detectFrames = 0;
                }
            }

            useFallback = fallbackActive;
            if (useFallback && !logSwitchFallback && !logNoOptiNow) {
                if (nextDeadlineQpc == 0) {
                    nextDeadlineQpc = nowQpc + intervalTicks;
                } else {
                    // 目标帧率调高时立即收缩上限，不沿用旧的长周期
                    if (nextDeadlineQpc > nowQpc + intervalTicks) {
                        nextDeadlineQpc = nowQpc + intervalTicks;
                    }
                    if (nowQpc < nextDeadlineQpc) {
                        sleepTargetQpc = nextDeadlineQpc;
                    } else {
                        // 本帧自然耗时已达到或超过目标周期：不睡眠、不欠账、不补帧突刺
                        nextDeadlineQpc = nowQpc + intervalTicks;
                    }
                }
            }
        }

        if (callOptiSet && g_optiFrameLimitSetter) {
            g_optiFrameLimitSetter(optiArg);
        }
        if (logNoOptiNow) {
            Log("FpsCap: OptiScaler interface unavailable, using plugin fallback limiter (target=%.1fFPS)", targetFps);
        }
        if (logSwitchFallback) {
            Log("FpsCap: OptiScaler ineffective (target=%.1fFPS actual=%.1fFPS over %u frames), switching to plugin fallback limiter",
                targetFps, switchMeasuredFps, switchFrames);
        }

        int64_t afterQpc = nowQpc;
        double waitedMs = 0.0;
        if (sleepTargetQpc > 0) {
            afterQpc = NrHighResSleepUntilQpc(sleepTargetQpc, kQpcFreq);
            waitedMs = (double)(afterQpc - nowQpc) * 1000.0 / (double)kQpcFreq;
            std::lock_guard<std::mutex> lk(mtx);
            if (fallbackActive) {
                nextDeadlineQpc = sleepTargetQpc + intervalTicks;
                // 若系统调度导致过睡超过半帧，直接以当前时刻重对齐，防止下一帧短间隔突刺
                if (afterQpc >= nextDeadlineQpc || (nextDeadlineQpc - afterQpc) < (intervalTicks / 2)) {
                    nextDeadlineQpc = afterQpc + intervalTicks;
                }
                sleepAccumMs += waitedMs;
                ++sleepCalls;
            }
        }

        bool emitStat = false;
        double statActualFps = 0.0;
        double statAvgWaitMs = 0.0;
        bool statFallback = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (statStartQpc == 0) statStartQpc = afterQpc;
            if (++statFrames >= 120) {
                const double elapsedSec = (double)(afterQpc - statStartQpc) / (double)kQpcFreq;
                statActualFps = (elapsedSec > 0.01) ? ((double)statFrames / elapsedSec) : 0.0;
                statAvgWaitMs = (sleepCalls > 0) ? (sleepAccumMs / (double)statFrames) : 0.0;
                statFallback = fallbackActive;
                statFrames = 0;
                statStartQpc = afterQpc;
                sleepAccumMs = 0.0;
                sleepCalls = 0;
                emitStat = true;
            }
        }
        if (emitStat) {
            if (statFallback) {
                Log("FpsCap: backend=PluginFallback mode=%d target=%.1fFPS actual=%.1fFPS avgWait=%.2fms (120帧)",
                    capMode, targetFps, statActualFps, statAvgWaitMs);
            } else {
                Log("FpsCap: backend=OptiScaler mode=%d target=%.1fFPS actual=%.1fFPS (120帧)",
                    capMode, targetFps, statActualFps);
            }
        }
    }
};

static NrAdaptiveFrameLimiter g_adaptiveFrameLimiter;

} // namespace

extern "C" __declspec(dllexport) void AmdNrOnPostPresent() {
    UiGateNoteGamePresent();
    const int capMode = g_xefgFpsCapMode.load(std::memory_order_relaxed);
    const bool allowManual = (capMode == 2);
    const bool allowAuto = NrAutoFrameLimitActive(capMode);
    const int manualFps = g_xefgFpsCapManual.load(std::memory_order_relaxed);
    double targetFps = allowManual ? (double)std::clamp(manualFps, 20, 120) :
                       allowAuto ? g_gameFpsLimiter.AutoTargetFps() : 0.0;
    if (allowAuto && targetFps > 0.0) {
        targetFps = std::round(targetFps * 2.0) / 2.0;
    }
    g_adaptiveFrameLimiter.OnPostPresent(capMode, targetFps);
}
extern "C" __declspec(dllexport) void AmdNrBbSlotFree(unsigned frameTag) {
    static int n = 0;
    if ((n++ % 60) == 0) Log("C4-S2: BbSlotFree frame=%u", frameTag);
}

// ★ 适配层唯一接缝：真派发（XeSS 构建 = g_xessTab[30]；FFX/FSR 构建由适配层注入 ffxDispatch）
extern "C" void* g_realDispatchFn = nullptr;

static void EnsureStartupSavedParamsLoaded() {
    static std::once_flag once;
    std::call_once(once, [] {
        Params params = CaptureParams();
        if (LoadParamsFromFile(params)) ApplyParams(params, false);
        g_sessionStart = CaptureParams();
        g_sessionStartValid = true;
    });
}

static void LoadResolvedNetworkSettings() {
    if(NrBackend::requested()!=NrBackend::Choice::Auto) return;
    static std::once_flag once;
    std::call_once(once, []{
        Params live=CaptureParams(), stored=live;
        if(!LoadParamsFromFile(stored)) return;
        auto update=[&](Params& dst){
            dst.nrIntensity=stored.nrIntensity; dst.nrStyle=stored.nrStyle;
            dst.nrTone=stored.nrTone; dst.nrStruct=stored.nrStruct;
            dst.nrSkin=stored.nrSkin; dst.nrAutoMask=stored.nrAutoMask; dst.nrCtrlOn=stored.nrCtrlOn;
            if(NrBackend::nvidia()){ dst.nvModelPreset=stored.nvModelPreset; return; }
            dst.processing=stored.processing; dst.nrGrade=stored.nrGrade;
            dst.nrPreHistory=stored.nrPreHistory; dst.nrPostHistory=stored.nrPostHistory;
            dst.nrNewNoise=stored.nrNewNoise;
            dst.ppOn=stored.ppOn; dst.ppInverse=stored.ppInverse; dst.ppExpMode=stored.ppExpMode;
            dst.ppBias=stored.ppBias; dst.ppCurve=stored.ppCurve;
            dst.ppContrast=stored.ppContrast; dst.ppSat=stored.ppSat;
        };
        update(live);
        if(g_sessionStartValid) update(g_sessionStart);
        ApplyParams(live, false);
    });
}
namespace ResizeR1 {
static bool waitGpu(const char* name, ID3D12Fence* fence, UINT64 need, ULONGLONG deadline) {
    const auto now = GetTickCount64();
    const bool ok = WaitFenceBounded(fence, need, now < deadline ? DWORD(deadline-now) : 0);
    const UINT64 done = fence ? fence->GetCompletedValue() : 0;
    NrR3::log("r1.fence queue=%s done=%llu need=%llu ok=%d", name, done, need, int(ok && done!=UINT64_MAX));
    return ok && done != UINT64_MAX && done >= need;
}

// This function is called with admission closed and both producer threads idle.
// Outstanding game submissions must still be observable from the queue hooks.
static const char* drainGpu() {
    if (g_bpSyncBroken || g_bbSigOwed || g_hardFail) return "broken queue";
    const auto deadline = GetTickCount64() + 1500;
    while (outstanding.load()) {
        if (GetTickCount64() >= deadline) return "unsubmitted game list";
        Sleep(1);
    }
    if (lost.load()) return "game queue tracking overflow";
    // No recording can be added here. The lock pairs with the last after().
    AcquireSRWLockShared(&lock);
    unsigned count=0;
    while (count < _countof(submitted) && submitted[count]) ++count;
    ReleaseSRWLockShared(&lock);
    for (unsigned i=0;i<count;++i) {
        auto* q = submitted[i].Get();
        ComPtr<ID3D12Device> dev;
        auto& marker = gameMarker;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) ||
            FAILED(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&marker))) ||
            FAILED(q->Signal(marker.Get(),1))) return "game queue marker";
        if (!waitGpu("game",marker.Get(),1,deadline)) return "game queue";
        marker.Reset();
    }
    if (!waitGpu("worker",g_worker.fe.Get(),g_worker.fv,deadline)) return "worker fence";
    // Native presentation can happen after the last copy fence. Include
    // the actual flip, just as the swap-chain resize path does.
    if (!BformDrainPresentForResize()) return "post-present fence";
    if (!waitGpu("present",g_bpFe.Get(),g_bpFv,deadline)) return "present fence";
    const auto capture = (std::max)({g_bbFvUsed[0],g_bbFvUsed[1],g_bbFvUsed[2]});
    if (!waitGpu("capture",g_bbFe.Get(),capture,deadline)) return "capture fence";
    if (!waitGpu("cross",g_xqFe2.Get(),g_xqFv2,deadline)) return "cross fence";
    for (unsigned i=0;i<count;++i) submitted[i].Reset();
    return nullptr;
}

static const char* stop() {
    g_netRebuilding.store(true);
    epoch.fetch_add(1);
    const auto deadline=GetTickCount64()+1000;
    while (captures.load()) {
        if (GetTickCount64() >= deadline) return "capture busy";
        Sleep(1);
    }
    ClearC4State();
    {
        std::unique_lock<std::mutex> lk(g_worker.m);
        g_worker.pauseReq=true;
        g_worker.hasIn=false;
        g_worker.cv.notify_all();
        if (!g_worker.pausedCv.wait_for(lk,std::chrono::milliseconds(2000), []{
            return g_worker.pausedAck || g_worker.quit || g_worker.exited;
        }) || !g_worker.pausedAck || g_worker.quit || g_worker.exited) return "worker pause";
    }
    if (!BformBpThreadDrain()) return "present thread busy";
    return drainGpu();
}

static void invalidate() {
    R28BumpEpoch("resize");
    const auto ep=uint16_t(InterlockedCompareExchange(&g_r28Epoch,0,0));
    for (int i=0;i<K;++i) {
        auto& slot=g_r28[i];
        slot.T.store(-1); slot.fvColor.store(0); slot.leaseRv.store(0);
        slot.bvProducer=0; slot.mvOk=slot.depOk=0; slot.pubQpc.store(0);
        InterlockedExchange(&slot.gate,R28MakeGate(ep,0,R_FREE));
        InterlockedExchange(&g_slotTag[i].valid,0);
        g_slotTag[i].outputTex=nullptr;
        g_slotReadyFv[i]=0;
    }
    for (auto& stamp:g_bCompStamp) stamp={};
    for (auto& p:g_pend) p.valid=false;
    g_xferPendValid=false;
    g_pendValid=false;
    for (auto& heap:g_bbLastHeap) heap=nullptr;
    for (auto& tex:g_bbLastTex) tex=nullptr;
    AcquireSRWLockExclusive(&g_mvPairLock);
    for (auto& p:g_mvPairPend) p={};
    for (auto& f:g_fvMv) f={};
    for (auto& c:g_rrCaptures) c={};
    for (auto& t:g_mvHistT) t=-1;
    MvPairRecountLocked();
    ReleaseSRWLockExclusive(&g_mvPairLock);
    // The guide slots own allocator/source references and their capture
    // records were just invalidated. Retire both halves together.
    {
        std::lock_guard<std::mutex> guard(g_rrGuideMutex);
        for (auto& guide:g_rrGuides) guide=RrGuideFrame{};
    }
    g_worker.detHistValid=false;
    g_bStateCleared=false;
    InterlockedExchange(&g_bDecFrame,-1);
    InterlockedExchange(&g_uiPrimeLastSeq,-1);
    InterlockedExchange(&g_ovGateShownEpoch,-1);
}

static void resume() {
    AcquireSRWLockExclusive(&g_uiStateLock);
    if (g_uiFeatureOn && (g_uiState.state==UIG_RUNNING || g_uiState.state==UIG_STARTING)) {
        g_uiState.state=UIG_STARTING;
        ++g_uiState.epoch; ++g_uiState.attempt;
        g_uiState.minFrame=UINT(g_frame);
        g_uiState.primeLeft=g_uiPrimeFrames;
        g_uiState.timestamp=GetTickCount64();
    }
    ReleaseSRWLockExclusive(&g_uiStateLock);
    {
        std::lock_guard<std::mutex> lk(g_worker.m);
        g_worker.forceHistoryReset=true;
        g_worker.pauseReq=false;
    }
    g_worker.cv.notify_all();
    epoch.fetch_add(1);
    g_netRebuilding.store(false);
}
}

static bool RebuildNetResolution(UINT wantW, UINT wantH, ID3D12Resource* color,
                                 ID3D12Resource* mvRes, ID3D12Resource* depRes, ID3D12Resource* outp,
                                 bool forceBformReset) {
    UiGateBusyGuard busy;
    const bool net = wantW!=kNetW || wantH!=kNetH;
    const bool outChg = outp && (UINT(outp->GetDesc().Width) != g_outW || outp->GetDesc().Height != g_outH);
    const bool guideUpgrade = (!g_upMw && mvRes != nullptr) || (!g_upDw && depRes != nullptr);
    const bool resetBform = net || forceBformReset || outChg || guideUpgrade;
    NrR3::log("r1.begin render=%llux%u oldNet=%ux%u newNet=%ux%u",color->GetDesc().Width,color->GetDesc().Height,kNetW,kNetH,wantW,wantH);
    OverlayGateCancel("resize");
    HideOverlay();
    if (const char* why=ResizeR1::stop()) {
        // Keep the gate shut until shutdown. No old resource may be recycled.
        NrR3::log("r1.abort reason=%s pending=%u",why,ResizeR1::outstanding.load());
        NrHardFail(why);
        return false;
    }
    NrR3::log("r1.drained release.begin rs=%p heap=%p",g_rs.Get(),g_heap.Get());
    ResizeR1::invalidate();
    if (resetBform) {
        for (auto& mh : g_mvHist) mh.Reset();
        for (auto& dh : g_depthHist) dh.Reset();
        g_depthPacked.Reset(); g_depthPackReady = false;
        g_bformReady = false; g_bTexReady = false;
        g_bTexC.Reset(); g_bTexHudless.Reset();
        for (int i = 0; i < kBCompSlots; ++i) { g_bTexM[i].Reset(); g_bTexD[i].Reset(); g_bCompWithHud[i].Reset(); }
        g_upBuf.Reset(); g_upBufW.Reset(); g_upHeap.Reset(); g_upHeapW.Reset();
        g_upHudBuf.Reset(); g_upHudBufW.Reset(); g_upHudHeap.Reset(); g_upHudHeapW.Reset();
        g_upHudSlotBytes = 0;
        g_hudFixEngine.Shutdown();
        g_bDsReady = false; g_bDs1080.Reset(); g_bDs1080Pq.Reset();
        g_bCompReady = false; g_bState.Reset(); g_bStateCleared = false;
    }
    if (net) {
        g_worker.color.Reset(); g_worker.colorFp16.Reset(); g_worker.vel.Reset(); g_worker.depth.Reset();
        g_worker.up.Reset(); g_worker.upPtr = nullptr;
        g_worker.detHist[0].Reset(); g_worker.detHist[1].Reset(); g_worker.detOut.Reset();
        g_worker.detHistValid = false;
        g_worker.bMvZeroUp.Reset(); g_worker.rbPriv.Reset(); g_worker.bytesPriv = 0;
        g_fastEngine.Reset();

        kNetW = wantW; kNetH = wantH;
    }
    ++g_buildGen;
    NrR3::gen.store(g_buildGen);
    if ((net && !WorkerAllocNetResources()) || !BuildResources(g_dev.Get(),color,mvRes,depRes,outp)) {
        NrHardFail("resize allocation");
        return false;
    }
    ResizeR1::resume();
    NrR3::log("r1.resume render=%ux%u net=%ux%u rs=%p heap=%p",g_cw,g_ch,kNetW,kNetH,g_rs.Get(),g_heap.Get());
    return true;
}

namespace renodx {
static constexpr uint32_t kContractDebounceFrames = 4;
}
struct RenderExtentContract {
    uint32_t applied_w = 0, applied_h = 0;
    uint32_t pending_w = 0, pending_h = 0;
    uint32_t pending_frames = 0;
};
static AdapterExtent ApplyRenderExtent(RenderExtentContract& e, uint32_t nw, uint32_t nh, bool settings_changed) {
    if (e.applied_w == 0 || settings_changed || (nw == e.applied_w && nh == e.applied_h)) {
        e.applied_w = nw; e.applied_h = nh; e.pending_frames = 0;
    } else {
        if (nw != e.pending_w || nh != e.pending_h) { e.pending_w = nw; e.pending_h = nh; e.pending_frames = 0; }
        if (++e.pending_frames >= renodx::kContractDebounceFrames) { e.applied_w = nw; e.applied_h = nh; e.pending_frames = 0; }
        else { nw = e.applied_w; nh = e.applied_h; }
    }
    return {nw, nh};
}

// DX12 C4 samples the handed-off present texture, not pColor. Keep the allocated
// format and dimensions intact so leaving this path still detects a real pColor incompatibility.
static bool CanReuseC4ColorSlots(const D3D12_RESOURCE_DESC& input, const D3D12_RESOURCE_DESC& output) {
    C4ColorReuseInput in{};
    in.bformOn = g_bformOn;
    in.bformReady = g_bformReady;
    in.c4DevLost = g_c4DevLost;
    in.c4HandoffSeen = g_c4HandoffSeen.load(std::memory_order_acquire);
    in.inputWidth = UINT(input.Width);
    in.inputHeight = input.Height;
    in.inputFormat = input.Format;
    in.outputWidth = UINT(output.Width);
    in.outputHeight = output.Height;
    in.allocColorW = g_cw;
    in.allocColorH = g_ch;
    in.allocColorFormat = g_cfmt;
    in.allocOutW = g_outW;
    in.allocOutH = g_outH;
    in.upW = g_upW;
    in.upH = g_upH;
    return CanReuseC4ColorSlotsPolicy(in);
}

static AdapterExtent ResolveEffectiveRenderSize(const AdapterFrameDesc* adapterDesc,
                                                const void* params,
                                                const D3D12_RESOURCE_DESC& colorDesc) {
    uint32_t xessInputW = 0, xessInputH = 0;
    if (!adapterDesc && params) {
        const unsigned char* pb = (const unsigned char*)params;
        memcpy(&xessInputW, pb + 64, 4);
        memcpy(&xessInputH, pb + 68, 4);
    }
    return ResolveEffectiveRenderSizePolicy(
        adapterDesc ? &adapterDesc->renderSize : nullptr,
        xessInputW, xessInputH,
        UINT(colorDesc.Width), colorDesc.Height);
}

// Auto-enable DX12 r28/queuehook defaults (DX12 pipeline is fixed to B4K+C4).
static void ApplyMissingPipelineDefaults() {
    if (!g_r28CfgExplicit && InterlockedCompareExchange(&g_r28Mode, 0, 0) < 2) {
        InterlockedExchange(&g_r28Mode, 2);
        Log("R28CFG: 未配置 xess_proxy.r28.txt，自动启用 r28=2");
    }
    if (!g_eclInstalled && !g_origECL && g_worker.q) {
        InstallQueueHook(true);
    }
    XferEnsure();
}

extern "C" int ProxyExecute(void* ctx, void* cmdList, const void* params, float adapterMvScale,
                            const AdapterFrameDesc* adapterDesc) {
    using Fn = int(*)(void*, void*, const void*);
    const int okRc = adapterDesc ? adapterDesc->okCode : 0;
    const int errRc = adapterDesc ? adapterDesc->errCode : -1;
    const bool rr = adapterDesc && adapterDesc->rayReconstruction;
    ResizeR1::Evaluation evaluation;
    if (!evaluation.acquired || g_netRebuilding.load() || g_hardFail) {
        auto forward = (Fn)g_realDispatchFn;
        return forward ? forward(ctx,cmdList,params) : errRc;
    }
    g_evalEverSeen.store(true, std::memory_order_release);
    const bool upgradedFromGuideless = g_guidelessActive.exchange(false, std::memory_order_acq_rel);
    if (upgradedFromGuideless) {
        Log("DX12 Guide-less -> Guides: 检测到游戏调用超分接口，自动无缝升级至完整引导图模式");
    }
    AcquireSRWLockExclusive(&g_c4Lock);
    const bool sourceChanged = g_rrActive != rr;
    if (sourceChanged) {
        g_rrActive = rr;
        g_rrDirectPacked = false;
        g_rrEvalSeen = rr;
        g_rrPresentFrame = -1;
        InterlockedExchange(&g_bbPending, 0);
    } else if (rr && !g_rrDirectPacked) {
        g_rrEvalSeen = true;
        g_rrPresentFrame = -1;
        InterlockedExchange(&g_bbPending, 0);
    }
    ReleaseSRWLockExclusive(&g_c4Lock);
    if (sourceChanged) {
        R28BumpEpoch(rr ? "openrr" : "upscale");
        std::lock_guard<std::mutex> lock(g_worker.m);
        g_worker.hasIn = false;
        g_worker.forceHistoryReset = true;
    }
    // G0 探针：mode==0 时仍调用一次 GetTickCount64（数十纳秒）并做原子计数；日志只在 mode==1 由热键线程输出。
    // ★ G0 探针：入口第一处，在所有早退之前。无日志（统计交给热键线程）。
    {
        const ULONGLONG now = GetTickCount64();
        const LONGLONG prev = InterlockedExchange64(&g_g0LastTick, (LONGLONG)now);
        InterlockedExchange(&g_uiPresentsSinceProxy, 0);
        const LONGLONG iv = prev ? ((LONGLONG)now - prev) : 0;
        // 假设 ProxyExecute 单线程调用（与本文件 g_frame++ 等既有假设一致）；若多线程并发，LastTick 可能短暂倒退，仅影响观测。
        {   // 空档时长由生产侧精确计算：prev 与 now 同一次原子交换得到，不再分两次读
            const LONGLONG thr = InterlockedCompareExchange64(&g_g0ThrMsShared, 0, 0);
            if (prev != 0 && thr != 0 && iv >= thr) {   // thr==0 表示未初始化（含 mode≠1），跳过
                InterlockedExchange64(&g_g0GapLastMs, iv);
                InterlockedExchange64(&g_g0GapEndTick, (LONGLONG)now);
                InterlockedIncrement64(&g_g0GapCount);
            }
        }
        InterlockedIncrement64(&g_g0Seq);
        for (;;) {   // 原子 max：读 cur，interval<=cur 退出，否则 CAS，失败重试
            const LONGLONG cur = InterlockedCompareExchange64(&g_g0MaxIv, 0, 0);
            if (iv <= cur) break;
            if (InterlockedCompareExchange64(&g_g0MaxIv, iv, cur) == cur) break;
        }
        InterlockedIncrement64(&g_g0Count);
    }
    // 首个有效派发即生效；NR/UI 早退和旧存档加载均不影响契约。
    if (std::isfinite(adapterMvScale) && adapterMvScale != MvScaleUv())
        g_mvScale.store(adapterMvScale, std::memory_order_relaxed);
    const AdapterFloat2 guideMvScale = adapterDesc ? AdapterFloat2{adapterDesc->mvScaleX, adapterDesc->mvScaleY} : AdapterFloat2{};
    if (adapterDesc && adapterDesc->flagsKnown)
        g_depthInverted.store(adapterDesc->depthInverted, std::memory_order_relaxed);
    NrStartFromFile();          // ★ 可选：xess_proxy.nrstart.txt=0 → 初始不接管 NR（进场景后按 F10 再开）
    R28ReadCfg();               // r28 块1：开机读一次 xess_proxy.r28.txt，在 g_r28Mode_live() 检查之前调
    Fn real = (Fn)g_realDispatchFn;
    {   // 诊断：确认 ProxyExecute 是否被调用、被哪个条件拦下
        static int dbg = 0;
        if (dbg < 6) {
            ++dbg;
            Log("DIAG-PE[%d]: params=%p cmdList=%p disabled=%d nrOn=%d real=%p",
                dbg, params, cmdList, (int)g_disabled, (int)g_nrOn, (void*)real);
        }
    }
    // CoreParams +60: latch the scene cut even if this dispatch cannot publish a worker input.
    unsigned gameReset = 0;
    if (params) memcpy(&gameReset, (const char*)params + 60, sizeof(gameReset));
    if (gameReset || (rr && !params)) {
        std::lock_guard<std::mutex> lk(g_worker.m);
        g_worker.forceHistoryReset = true;
    }
    if (!params || !cmdList) { InterlockedIncrement64(&g_g0EarlyNull); return real ? real(ctx, cmdList, params) : errRc; }
    if (g_disabled || !g_nrOn) {
        InterlockedIncrement64(&g_g0EarlyOff);
        BformPresentShow(false);   // NR 关掉 → 先卸覆盖层，否则会留一张冻结的 B 画面（F10 "像没生效"）
        return real ? real(ctx, cmdList, params) : errRc;
    }
    // ★ v4 P5：本帧租约 + UI 闸门（设计 §3.2）。闸门拒绝（OFF / STOPPING / STOPPED）⇒
    //   本帧不发布任务，直接走 real()（原生上采样出画，画面不会断）。
    //   UiGateAutoLeave 是 RAII：本函数后面所有 return 都会自动把租约 -1（+1/-1 严格配对）。
    UiGateStatePacket uiSnap;
    const bool uiGateOk = UiGateEnter(&uiSnap);
    UiGateAutoLeave uiLease;
    if (!uiGateOk) {
        InterlockedIncrement64(&g_g0EarlyOff);
        BformPresentShow(false);
        return real ? real(ctx, cmdList, params) : errRc;
    }
    InterlockedIncrement64(&g_g0Pass);   // G0：正常往下走（早退之后，不改控制流）

    // ★ 启动时自动载入用户存档（xess_proxy.saved.ini）
    //   以前只有菜单里的「恢复上次保存」会读它 → 每次启动都退回代码默认值，
    //   用户调好的参数（例如拖尾调优的 gateK=15 / mvConf=2.0）第二天就白调了。
    EnsureStartupSavedParamsLoaded();

    const unsigned __int64* q = (const unsigned __int64*)params;
    ID3D12Resource* color = (ID3D12Resource*)q[0];
    ID3D12Resource* mvRes = (ID3D12Resource*)q[1];
    ID3D12Resource* depRes = (ID3D12Resource*)q[2];
    ID3D12Resource* outp  = (ID3D12Resource*)q[5];
    g_outpRes = outp;                     // ★ 4K 后置模式要用（取 XeSS 上采样之后的画面）
    const D3D12_RESOURCE_STATES colorState = (adapterDesc && adapterDesc->color.valid)
        ? adapterDesc->color.state : D3D12_RESOURCE_STATE_COMMON;
    const D3D12_RESOURCE_STATES mvState = (adapterDesc && adapterDesc->motionVectors.valid)
        ? adapterDesc->motionVectors.state : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES depState = (adapterDesc && adapterDesc->depth.valid)
        ? adapterDesc->depth.state : D3D12_RESOURCE_STATE_DEPTH_READ;
    const D3D12_RESOURCE_STATES outState = (adapterDesc && adapterDesc->output.valid)
        ? adapterDesc->output.state : D3D12_RESOURCE_STATE_COMMON;
    (void)outState;

    // ★ 目标探测：color/output/mv/depth 一旦换资源或改尺寸，记录一次诊断快照
    //   四路均记录最近 2 个交替缓冲指针，避免双缓冲游戏每帧 ping-pong 刷爆诊断日志
    {
        static TargetProbeDedup s_targetDedup;
        D3D12_RESOURCE_DESC dc{}, dop{}, dmv{}, ddep{};
        if (color)  dc   = color->GetDesc();
        if (outp)   dop  = outp->GetDesc();
        if (mvRes)  dmv  = mvRes->GetDesc();
        if (depRes) ddep = depRes->GetDesc();
        TargetProbeSnapshot snap{};
        snap.color     = color;
        snap.output    = outp;
        snap.mv        = mvRes;
        snap.depth     = depRes;
        snap.colorW    = (uint32_t)dc.Width;   snap.colorH  = dc.Height;   snap.colorFmt  = color  ? (int)dc.Format   : -1;
        snap.outputW   = (uint32_t)dop.Width;  snap.outputH = dop.Height;  snap.outputFmt = outp   ? (int)dop.Format  : -1;
        snap.mvW       = (uint32_t)dmv.Width;  snap.mvH     = dmv.Height;  snap.mvFmt     = mvRes  ? (int)dmv.Format  : -1;
        snap.depthW    = (uint32_t)ddep.Width; snap.depthH  = ddep.Height; snap.depthFmt  = depRes ? (int)ddep.Format : -1;
        if (s_targetDedup.ShouldLog(snap)) {
            Log("TARGET: color=%p %ux%u fmt=%d flags=0x%X | output=%p %ux%u fmt=%d | 槽位尺寸=%ux%u fmt=%d",
                (const void*)color, (unsigned)dc.Width, dc.Height, (int)dc.Format, (unsigned)dc.Flags,
                (const void*)outp, (unsigned)dop.Width, dop.Height, (int)dop.Format, g_cw, g_ch, (int)g_cfmt);
            Log("D0-OBS TARGETMV: mv=%p %ux%u fmt=%d | dep=%p %ux%u fmt=%d | initMv=%p boundMv=%p | color=%p output=%p",
                (const void*)mvRes, mvRes ? (unsigned)dmv.Width : 0u, mvRes ? dmv.Height : 0u, mvRes ? (int)dmv.Format : -1,
                (const void*)depRes, depRes ? (unsigned)ddep.Width : 0u, depRes ? ddep.Height : 0u, depRes ? (int)ddep.Format : -1,
                (const void*)g_initMv, (const void*)g_boundMv, (const void*)color, (const void*)outp);
        }
    }

    // ---------- 诊断（与形态无关，前 5 帧一次）：jitter + MV 契约 + 游戏原始 MV 尺寸 ----------
    //   偏移按 intel/xess 的 xess_d3d12_execute_params_t：
    //   +0 pColor +8 pVelocity +16 pDepth +24 pExposure +32 pResponsiveMask +40 pOutput
    //   +48 jitterX +52 jitterY +56 exposureScale +60 resetHistory +64 inputWidth +68 inputHeight
    //   注：XeSS 没有 MV 缩放参数；RE 引擎 MV 是归一化(NDC)单位，像素 = 值 × (W/2)
    if (color) {
        static int mvdbg = 0;
        if (mvdbg < 5) {
            const unsigned char* pb = (const unsigned char*)params;
            float jx0 = 0, jy0 = 0, ev0 = 0; unsigned iw = 0, ih = 0;
            memcpy(&jx0, pb + 48, 4); memcpy(&jy0, pb + 52, 4);
            memcpy(&ev0, pb + 56, 4);
            memcpy(&iw, pb + 64, 4);  memcpy(&ih, pb + 68, 4);
            D3D12_RESOURCE_DESC cd = color->GetDesc();
            D3D12_RESOURCE_DESC md{}; int mf = -1; unsigned mw = 0, mh = 0;
            if (mvRes) { md = mvRes->GetDesc(); mw = (unsigned)md.Width; mh = (unsigned)md.Height; mf = (int)md.Format; }
            Log("DIAG-MV: jitter=(%.6f,%.6f) |len|=%.6f  契约[-0.5,0.5]", jx0, jy0, sqrtf(jx0*jx0 + jy0*jy0));
            Log("DIAG-MV: 契约 input=%ux%u expo=%.4f reset=%u | XeSS 无 MV 缩放参数（单位由引擎定）", iw, ih, ev0, gameReset);
            Log("DIAG-MV: 游戏颜色 %ux%u fmt=%d | 游戏MV %ux%u fmt=%d | 打包 %dx%d | 空间比例=%.4f | 归一化像素=值×%.1f",
                (unsigned)cd.Width, (unsigned)cd.Height, (int)cd.Format, mw, mh, mf, kNetW, kNetH,
                (mw && kNetW) ? ((float)kNetW / (float)mw) : 0.0f, iw ? iw / 2.0f : 0.0f);
            ++mvdbg;
        }
    }
    ID3D12GraphicsCommandList* cl = (ID3D12GraphicsCommandList*)cmdList;
    float jx = 0, jy = 0;
    memcpy(&jx, (const char*)params + 48, 4);
    memcpy(&jy, (const char*)params + 52, 4);

    if (g_coreGaveUp.load(std::memory_order_acquire)) return real ? real(ctx, cmdList, params) : errRc;
    if (!g_coreInited.load(std::memory_order_acquire)) {
        if (!color || !outp) return real ? real(ctx, cmdList, params) : errRc;
        std::lock_guard<std::mutex> initLk(g_coreInitMtx);
        if (!g_coreInited.load(std::memory_order_acquire)) {
            UiGateBusyGuard initBusyGuard;
            if (FAILED(color->GetDevice(__uuidof(ID3D12Device), (void**)g_dev.GetAddressOf())) || !g_dev) {
                g_coreGaveUp.store(true, std::memory_order_release); return real ? real(ctx, cmdList, params) : errRc;
            }
            {
                D3D12_RESOURCE_DESC cdInit = color->GetDesc();
                const AdapterExtent initRenderSize = ResolveEffectiveRenderSize(adapterDesc, params, cdInit);
                ComputeNetDims((int)g_nrScaleMode, initRenderSize.width, initRenderSize.height, kNetW, kNetH);
                Log("启动 NR 推理尺寸: %ux%u (nr_scale_mode=%d, render=%ux%u, phys=%ux%u)",
                    kNetW, kNetH, (int)g_nrScaleMode, initRenderSize.width, initRenderSize.height,
                    (UINT)cdInit.Width, cdInit.Height);
            }
            if (!BuildResources(g_dev.Get(), color, mvRes, depRes, outp) || !WorkerInit(g_dev.Get())) {
                InterlockedCompareExchange(&nrStartupError,3,0); g_nrOn=false; g_coreGaveUp.store(true, std::memory_order_release); Log("!! 初始化失败，永久放弃"); return real ? real(ctx, cmdList, params) : errRc;
            }
            ApplyMissingPipelineDefaults();
            g_bformStage = 6;
            g_worker.th = std::thread(WorkerMain);
            g_coreInited.store(true, std::memory_order_release);
            Log("初始化完成（纯 B4K+C4 形态：R28 %d 槽环形队列 / 异步解耦出画与步调）", K);
        }
    }
    // ★ 自适应：目标尺寸/格式变化（游戏内切超分档位、切全屏、改分辨率）→ 重建尺寸相关资源
    if (g_coreInited.load(std::memory_order_acquire) && color && outp) {
        // BuildResources also runs on network resolution changes. Always compare
        // against the actual allocation, including after a rebuild on an FP16 frame.
        const UINT lw = g_cw, lh = g_ch, low = g_outW, loh = g_outH;
        const DXGI_FORMAT lf = g_cfmt;
        D3D12_RESOURCE_DESC dc2 = color->GetDesc();
        D3D12_RESOURCE_DESC do2 = outp->GetDesc();
        static RenderExtentContract allocation, render;
        static void* lastRenderContext = nullptr;
        const bool c4CanReuse = CanReuseC4ColorSlots(dc2, do2);
        const bool reuseColorFmt = dc2.Format != lf && c4CanReuse;
        const bool reuseColorSize = (UINT(dc2.Width) != lw || dc2.Height != lh) && c4CanReuse;
        if (reuseColorFmt) {
            static unsigned reuseCount = 0;
            if (++reuseCount <= 32 || reuseCount % 600 == 0)
                Log("CG-F1: C4 reuse #%u pColor=%d allocated=%d output=%ux%u gen=%d",
                    reuseCount, (int)dc2.Format, (int)lf, low, loh, g_buildGen);
        }
        const bool settingsChanged = (dc2.Format != lf && !reuseColorFmt) || UINT(do2.Width) != low || do2.Height != loh;
        void* renderContext = adapterDesc ? adapterDesc->contextToken : ctx;
        const bool contextChanged = renderContext != lastRenderContext;
        lastRenderContext = renderContext;
        const auto oldRender = AdapterExtent{render.applied_w, render.applied_h};
        const auto renderSize = ResolveEffectiveRenderSize(adapterDesc, params, dc2);
        if (reuseColorSize) {
            static unsigned reuseSizeCount = 0;
            if (++reuseSizeCount <= 32 || reuseSizeCount % 600 == 0)
                Log("CG-F1: C4 reuse-size #%u pColor=%ux%u allocated=%ux%u render=%ux%u output=%ux%u gen=%d",
                    reuseSizeCount, UINT(dc2.Width), dc2.Height, lw, lh,
                    renderSize.width, renderSize.height, low, loh, g_buildGen);
        }
        const auto confirmedRender = ApplyRenderExtent(render, renderSize.width, renderSize.height,
                                                       settingsChanged || contextChanged);
        const UINT allocReqW = reuseColorSize ? lw : UINT(dc2.Width);
        const UINT allocReqH = reuseColorSize ? lh : dc2.Height;
        const auto confirmedAllocation = ApplyRenderExtent(allocation, allocReqW, allocReqH,
                                                           settingsChanged || contextChanged);
        // CopyResource requires matching physical extents. While the new allocation is
        // pending, forward the live frame unchanged and keep the stable resources.
        if (confirmedAllocation.width != allocReqW || confirmedAllocation.height != allocReqH) {
            ++g_frame;
            return real ? real(ctx, cmdList, params) : errRc;
        }
        const bool chg = settingsChanged || confirmedAllocation.width != lw || confirmedAllocation.height != lh;
        const bool renderChanged = confirmedRender.width != oldRender.width || confirmedRender.height != oldRender.height;
        if (!chg && oldRender.width && (contextChanged ? rr : renderChanged)) {
            std::lock_guard<std::mutex> lk(g_worker.m);
            g_worker.forceHistoryReset = true;
        }
        if (chg) {
            NrR3::log("resize.begin old=%ux%u new=%llux%u out=%llux%u fmt=%u net=%ux%u color=%p mv=%p depth=%p output=%p",lw,lh,dc2.Width,dc2.Height,do2.Width,do2.Height,unsigned(dc2.Format),kNetW,kNetH,color,mvRes,depRes,outp);
            Log("★ 目标变化: 尺寸 %ux%u fmt=%d / 输出 %ux%u → %ux%u fmt=%d / %ux%u，开始重建尺寸相关资源",
                lw, lh, (int)lf, low, loh, (unsigned)dc2.Width, dc2.Height, (int)dc2.Format,
                (unsigned)do2.Width, do2.Height);
        }
        UINT wantW=0,wantH=0;
        const UINT netRefW = confirmedRender.width ? confirmedRender.width : renderSize.width;
        const UINT netRefH = confirmedRender.height ? confirmedRender.height : renderSize.height;
        ComputeNetDims(int(g_nrScaleMode), netRefW, netRefH, wantW, wantH);
        if (chg || upgradedFromGuideless || wantW!=kNetW || wantH!=kNetH) {
            if (!RebuildNetResolution(wantW,wantH,color,mvRes,depRes,outp,upgradedFromGuideless)) {
                g_coreGaveUp.store(true, std::memory_order_release);
                return real ? real(ctx,cmdList,params) : errRc;
            }
            if (upgradedFromGuideless && g_bformOn && !g_bformReady && color && mvRes && depRes) {
                BformInit(g_dev.Get(), color, mvRes, depRes);
            }
            if (chg) NrR3::log("resize.done render=%ux%u net=%ux%u",g_cw,g_ch,kNetW,kNetH);
        }
    }

    if (rr) {
        g_bApiHdrFlag.store(adapterDesc->isHdr, std::memory_order_relaxed);
        g_bApiAutoExpFlag.store(adapterDesc->autoExposure, std::memory_order_relaxed);
    }
    auto tA = Clock::now();
    if ((g_frame % 60) == 0) {
        if (!g_gameHwnd) ResolveGameHwnd();           // ★ 不依赖菜单：主动定位游戏主窗口（B 出画要用）
        // ★ 第 1 步·只观察：尝试截获游戏队列指针（缺 xess_proxy.queuehook.txt 时自动启用，=0 显式关闭）
        {
            static bool qhTried = false;
            if (!qhTried && g_worker.q) { qhTried = true; InstallQueueHook(true); }
        }
        if (g_bformOn && g_bformReady && BformResolveInputHdrMode() != g_bHdrMode) {
            const int wantHdr = BformResolveInputHdrMode();
            Log("BFORM-HDR: 检测到 HDR 模式变更 %d -> %d，重置并按新格式重建", (int)g_bHdrMode, wantHdr);
            BformPresentShow(false);
            if (g_bbFe) {
                UINT64 maxUsed = 0;
                for (int bi = 0; bi < 3; ++bi) if (g_bbFvUsed[bi] > maxUsed) maxUsed = g_bbFvUsed[bi];
                if(NrR3::enabled())NrR3::log("resize.wait capture=%llu/%llu",g_bbFe->GetCompletedValue(),maxUsed);
                if (!WaitFenceBounded(g_bbFe.Get(), maxUsed, kWorkerWaitMs)) {
                    NrHardFail("DX12 HDR change: C4 capture still in flight");
                    return real ? real(ctx, cmdList, params) : errRc;
                }
            }
            R28BumpEpoch("bHdrSwitch");
            g_bformReady = false;
            for (int bi = 0; bi < 3; ++bi) { g_outp8Ready[bi] = false; g_outp8[bi].Reset(); }
            g_bHdrRebuildGen.fetch_add(1, std::memory_order_release);
            { std::lock_guard<std::mutex> lk(g_worker.m); g_worker.cv.notify_one(); }
        } else if (g_bformOn && !g_bformReady && color && mvRes && depRes) {
            BformInit(g_dev.Get(), color, mvRes, depRes);
        }
    }
    // 覆盖层可见性跟随"B 是否真的出画"。
    // ★ v4fix2（本修复的关键一处）：热路径【只许卸载，不许显示】。
    //   原来这里直接 BformPresentShow(g_bformOn && g_bformStage >= 6 && g_bpReady && UiGateAllowsNr())：
    //   UiGateAllowsNr 为了不饿死 STARTING 的预热而放行 STARTING，于是 UI 一关就立刻把覆盖层挂上，
    //   而此刻交换链里还是进 UI 前最后一帧 → 玩家看到"UI 退出后先闪一下冻结的旧画面"。
    //   现在：
    //     · 特性未启用（uigate mode=0）：保持旧行为，直接跟随（默认配置下 B 形态照常出画）；
    //     · 特性启用：这里只负责"该隐藏就隐藏"，显示只有 OnPresentSuccess → OverlayGateTick 一条出路。
    //   ★ step2wm blockB 补充：两个分支在 g_wmtHidden 为真时都不显示覆盖层。
    {
        const bool wantShow = (g_bformOn && g_bformStage >= 6 && g_bpReady && UiGateAllowsNr());
        if (!g_uiFeatureOn) BformPresentShow(wantShow);
        else if (!wantShow) {
            // 本代"已显示过"的记要清掉：否则 stage 掉回 6 以下再回来时，同一代里不会再武装
            // （shown==epoch + applied==0 会被判成"本代已经显示过"）。
            InterlockedExchange(&g_ovGateShownEpoch, -1);
            BformPresentShow(false);
        }
    }
    ID3D12DescriptorHeap* heaps[] = { g_heap.Get() };
    if (!rr) {
        ResizeR1::record(cl);
        cl->SetDescriptorHeaps(1, heaps);
    }

    if (BtIsEnabled()) {   // ★ D5 增强：派发间隔（纯观测）——游戏停帧 / 切 UI 时这里会出现 >200ms 的空档
        static ULONGLONG prevDispatch = 0, lastGapLog = 0;
        const ULONGLONG nowDisp = GetTickCount64();
        if (prevDispatch) {
            const ULONGLONG gap = nowDisp - prevDispatch;
            if (gap > 200 && (nowDisp - lastGapLog) > 500) {
                lastGapLog = nowDisp;
                BtTrace("DISPATCH_GAP", g_frame, "dispatch",
                        "gap_ms=%llu frame=%d", (unsigned long long)gap, (int)g_frame);
            }
        }
        prevDispatch = nowDisp;
    }
    const int N = g_frame++;
    g_frameNow = (int)N;   // Present 钩子用它给画面副本编号
    if(NrR3::enabled()) NrR3::game.store(int(N));
    if (rr) {
        static bool rrAutoConfigured = false;
        if (!rrAutoConfigured) {
            rrAutoConfigured = true;
            ApplyMissingPipelineDefaults();
        }
        const bool directStateReady = g_dev && cl && NrD3d12DirectState::IsReady(g_dev.Get(), cl);
        if (directStateReady && g_bformOn && g_bformReady &&
            mvRes && depRes && g_mvPackReady && g_psoMvPack &&
            g_r28Mode_live() && InterlockedCompareExchange(&g_r28MvEn, 0, 0)) {
            ResizeR1::record(cl);
            static bool s_loggedDirectUnified = false;
            if (!s_loggedDirectUnified) {
                s_loggedDirectUnified = true;
                Log("OpenRR: 已启用直接状态还原统一路径（原地打包进 8 槽 MV/深度环，绕开 4 槽暂存）");
            }
            AcquireSRWLockExclusive(&g_c4Lock);
            g_rrDirectPacked = true;
            g_rrMissRun = 0;
            ReleaseSRWLockExclusive(&g_c4Lock);

            {
                NrD3d12DirectState::Scope stateScope(cl, true);
                if (g_heap) {
                    ID3D12DescriptorHeap* heapsRr[] = { g_heap.Get() };
                    cl->SetDescriptorHeaps(1, heapsRr);
                }
                Barrier(cl, mvRes, mvState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Barrier(cl, g_mvPacked.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                UINT rrMvSrvSlot = kSrvMvCurRing;
                {
                    static ID3D12Resource* lastMvRr = nullptr;
                    static int lastMvRrGen = -1;
                    static UINT mvRrRing = 0u;
                    if (lastMvRr != mvRes || lastMvRrGen != g_buildGen) {
                        if (lastMvRrGen != g_buildGen) mvRrRing = 0u;
                        else mvRrRing = (mvRrRing + 1u) % kGuideSrvRingCount;
                        lastMvRr = mvRes;
                        lastMvRrGen = g_buildGen;
                        D3D12_RESOURCE_DESC md1 = mvRes->GetDesc();
                        D3D12_SHADER_RESOURCE_VIEW_DESC sd1{};
                        sd1.Format = md1.Format;
                        sd1.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        sd1.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        sd1.Texture2D.MipLevels = 1;
                        D3D12_CPU_DESCRIPTOR_HANDLE h1 = g_heap->GetCPUDescriptorHandleForHeapStart();
                        h1.ptr += (SIZE_T)(kSrvMvCurRing + mvRrRing) * g_inc;
                        g_dev->CreateShaderResourceView(mvRes, &sd1, h1);
                        g_boundMv = mvRes;
                    }
                    rrMvSrvSlot = kSrvMvCurRing + mvRrRing;
                }
                SetGuidePackPass(cl, g_psoMvPack.Get(), rrMvSrvSlot, kSrvMvPacked, MvGuideRect(adapterDesc));
                Barrier(cl, g_mvPacked.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cl, mvRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mvState);

                bool didPackDep = false;
                if (g_depthPackReady && g_psoDepthPack && depRes &&
                    !(depRes->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
                    static ID3D12Resource* lastDepRr = nullptr;
                    static int lastDepRrGen = -1;
                    if (lastDepRr != depRes || lastDepRrGen != g_buildGen) {
                        lastDepRr = depRes;
                        lastDepRrGen = g_buildGen;
                        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                        sd.Format = UnwrapDepthSrvFormat(depRes->GetDesc().Format);
                        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        sd.Texture2D.MipLevels = 1;
                        D3D12_CPU_DESCRIPTOR_HANDLE hd0 = g_heap->GetCPUDescriptorHandleForHeapStart();
                        hd0.ptr += (SIZE_T)kSrvDepCur * g_inc;
                        g_dev->CreateShaderResourceView(depRes, &sd, hd0);
                    }
                    Barrier(cl, depRes, depState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Barrier(cl, g_depthPacked.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    SetGuidePackPass(cl, g_psoDepthPack.Get(), kSrvDepCur, kSrvDepPacked, DepthGuideRect(adapterDesc));
                    Barrier(cl, g_depthPacked.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    Barrier(cl, depRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depState);
                    didPackDep = true;
                }

                if (!g_mvHist[0] && g_dev) {
                    for (int i = 0; i < 8; ++i)
                        g_mvHist[i] = MakeTex(g_dev.Get(), kNetW, kNetH, DXGI_FORMAT_R16G16_FLOAT,
                                              D3D12_RESOURCE_STATE_COMMON, false);
                    Log("R28B4: MV暂存环就绪（8×%dx%d RG16F · OpenRR统一路径）", kNetW, kNetH);
                }
                if (didPackDep && !g_depthHist[0] && g_dev) {
                    for (int i = 0; i < 8; ++i)
                        g_depthHist[i] = MakeTex(g_dev.Get(), kNetW, kNetH, DXGI_FORMAT_R32_FLOAT,
                                                 D3D12_RESOURCE_STATE_COMMON, false);
                    Log("R28B4: 深度暂存环就绪（8×%dx%d R32F · OpenRR统一路径）", kNetW, kNetH);
                }
                if (didPackDep && g_depthHist[N & 7]) {
                    Barrier(cl, g_depthHist[N & 7].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    cl->CopyResource(g_depthHist[N & 7].Get(), g_depthPacked.Get());
                    Barrier(cl, g_depthHist[N & 7].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                }
                if (g_mvHist[N & 7]) {
                    Barrier(cl, g_mvHist[N & 7].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    cl->CopyResource(g_mvHist[N & 7].Get(), g_mvPacked.Get());
                    Barrier(cl, g_mvHist[N & 7].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    MvPairRegister((LONG)N, cl, guideMvScale);
                }
                if (didPackDep)
                    Barrier(cl, g_depthPacked.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                Barrier(cl, g_mvPacked.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            }

            const int rc = real ? real(ctx, cmdList, params) : errRc;
            if (adapterDesc) {
                g_bApiHdrFlag.store(adapterDesc->isHdr, std::memory_order_relaxed);
                g_bApiAutoExpFlag.store(adapterDesc->autoExposure, std::memory_order_relaxed);
            }
            XferEnsure();
            QueueWorkerFrame(N, N % K);
            if (N % 300 == 0 || sourceChanged)
                Log("OpenRR: unified direct packed guides frame=%d restores=%llu",
                    N, (unsigned long long)NrD3d12DirectState::GetRuntime().restoreCount.load(std::memory_order_relaxed));
            return rc;
        }

        // Fallback path (first frame before command list Reset/Create observed, or if D3D12Core hooks unavailable)
        if (NrD3d12DirectState::GetRuntime().failed.load(std::memory_order_acquire)) {
            static bool s_loggedHookFallback = false;
            if (!s_loggedHookFallback) {
                s_loggedHookFallback = true;
                Log("OpenRR: 直接状态钩子不可用，回退到 8 槽纯拷贝暂存路径");
            }
        }
        const bool captured = C4GateAllows() && g_r28Mode_live() &&
            InterlockedCompareExchange(&g_r28MvEn, 0, 0) &&
            RrCaptureGuides(N, cl, *adapterDesc);
        if (captured) ResizeR1::record(cl);
        const int rc = real ? real(ctx, cmdList, params) : errRc;
        if (captured && rc == okRc) {
            AcquireSRWLockExclusive(&g_c4Lock);
            g_rrDirectPacked = false;
            g_rrPresentFrame = N;
            ReleaseSRWLockExclusive(&g_c4Lock);
            if (N % 300 == 0 || sourceChanged) Log("OpenRR: captured DX12 guides frame=%d (fallback)", N);
        } else {
            std::lock_guard<std::mutex> lock(g_worker.m);
            g_worker.forceHistoryReset = true;
        }
        return rc;
    }
    int rc = errRc;
    bool didNativeUpscale = false;
    // ---------- ③.5 [GPU] 【B 形态·一趟方案】把本帧原始 MV/深度/4K 底图单向传给 B ----------
    // 一趟方案：A 只做"送原料"，NR / 残差合成 / 上采样 / 出画 全在 B 上做。
    // 好处：少一整次跨卡往返（B→A 的答案回传整条通道可以去掉）、延迟更低、同步退化成单向流。
    if (g_bformOn && g_bformReady && color && mvRes && depRes) {
        if (g_mvPackReady && g_psoMvPack) {
            // 先把 MV 打包成 1080p RG16F（29.5MB → 8.3MB），再把打包结果传过去
            Barrier(cl, mvRes, mvState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Barrier(cl, g_mvPacked.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // D1-FIX: rotate MV SRV across 4-slot ring when the game rotates its MV (no in-place GPU descriptor race).
            UINT bMvSrvSlot = kSrvMvCurRing;
            {
                static ID3D12Resource* lastMvB = nullptr;
                static int lastMvGen = -1;
                static UINT mvBRing = 0u;
                if (lastMvB != mvRes || lastMvGen != g_buildGen) {
                    if (lastMvGen != g_buildGen) mvBRing = 0u;
                    else mvBRing = (mvBRing + 1u) % kGuideSrvRingCount;
                    lastMvGen = g_buildGen;
                    lastMvB = mvRes;
                    D3D12_RESOURCE_DESC md1 = mvRes->GetDesc();
                    D3D12_SHADER_RESOURCE_VIEW_DESC sd1{};
                    sd1.Format = md1.Format;
                    sd1.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    sd1.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sd1.Texture2D.MipLevels = 1;
                    D3D12_CPU_DESCRIPTOR_HANDLE h1 = g_heap->GetCPUDescriptorHandleForHeapStart();
                    h1.ptr += (SIZE_T)(kSrvMvCurRing + mvBRing) * g_inc;
                    g_dev->CreateShaderResourceView(mvRes, &sd1, h1);
                    g_boundMv = mvRes;   // keep D0 probe's boundMv truthful
                    Log("D1-FIX: MV SRV rebound mv=%p fmt=%d ringSlot=%u", (const void*)mvRes, (int)md1.Format, mvBRing);
                }
                bMvSrvSlot = kSrvMvCurRing + mvBRing;
            }
            // D0-OBS: pure logging (no GPU call, no ordering/param change)
            {
                static unsigned s_d0n = 0; static const void* s_d0last = nullptr;
                ++s_d0n;
                if (s_d0n == 1 || s_d0last != (const void*)mvRes || (s_d0n % 300) == 0) {
                    s_d0last = (const void*)mvRes;
                    D3D12_RESOURCE_DESC mdP = mvRes->GetDesc();
                    Log("D0-OBS MVPACK: frame=%d n=%u curMv=%p initMv=%p boundMv=%p stale=%d staleBound=%d mv=%ux%u fmt=%d",
                        (int)g_frame, s_d0n, (const void*)mvRes, (const void*)g_initMv, (const void*)g_boundMv,
                        (mvRes != g_initMv) ? 1 : 0, (mvRes != g_boundMv) ? 1 : 0,
                        (unsigned)mdP.Width, mdP.Height, (int)mdP.Format);
                }
            }
            SetGuidePackPass(cl, g_psoMvPack.Get(), bMvSrvSlot, kSrvMvPacked, MvGuideRect(adapterDesc));
            Barrier(cl, g_mvPacked.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(cl, mvRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mvState);

            bool didPackDep = false;
            if (g_depthPackReady && g_psoDepthPack && depRes &&
                !(depRes->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
                static ID3D12Resource* lastDepB = nullptr;
                static int lastDepBGen = -1;
                static UINT depBRing = 0u;
                if (lastDepB != depRes || lastDepBGen != g_buildGen) {
                    if (lastDepBGen != g_buildGen) depBRing = 0u;
                    else depBRing = (depBRing + 1u) % kGuideSrvRingCount;
                    lastDepB = depRes;
                    lastDepBGen = g_buildGen;
                    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                    sd.Format = UnwrapDepthSrvFormat(depRes->GetDesc().Format);
                    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sd.Texture2D.MipLevels = 1;
                    D3D12_CPU_DESCRIPTOR_HANDLE hd0 = g_heap->GetCPUDescriptorHandleForHeapStart();
                    hd0.ptr += (SIZE_T)(kSrvDepCurRing + depBRing) * g_inc;
                    g_dev->CreateShaderResourceView(depRes, &sd, hd0);
                }
                Barrier(cl, depRes, depState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Barrier(cl, g_depthPacked.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                SetGuidePackPass(cl, g_psoDepthPack.Get(), kSrvDepCurRing + depBRing, kSrvDepPacked, DepthGuideRect(adapterDesc));
                Barrier(cl, g_depthPacked.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cl, depRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depState);
                didPackDep = true;
            }

            // r28 块4：MV + Depth 本地暂存环 —— 把本帧 g_mvPacked / g_depthPacked 拷进 *Hist[N&7]，登记帧号给 XferMaybeKick
            // nowm 后帧标签与 C4 的 g_frame-1 一致；登记 N，不再沿用水印时代的 N+1。
            if (g_r28Mode_live() && InterlockedCompareExchange(&g_r28MvEn, 0, 0)) {
                if (!g_mvHist[0] && g_dev) {
                    for (int i = 0; i < 8; ++i)
                        g_mvHist[i] = MakeTex(g_dev.Get(), kNetW, kNetH, DXGI_FORMAT_R16G16_FLOAT,
                                              D3D12_RESOURCE_STATE_COMMON, false);
                    Log("R28B4: MV暂存环就绪（8×%dx%d RG16F）", kNetW, kNetH);
                }
                if (didPackDep && !g_depthHist[0] && g_dev) {
                    for (int i = 0; i < 8; ++i)
                        g_depthHist[i] = MakeTex(g_dev.Get(), kNetW, kNetH, DXGI_FORMAT_R32_FLOAT,
                                                 D3D12_RESOURCE_STATE_COMMON, false);
                    Log("R28B4: 深度暂存环就绪（8×%dx%d R32F）", kNetW, kNetH);
                }
                const int mvRegT = N;
                if (didPackDep && g_depthHist[mvRegT & 7]) {
                    Barrier(cl, g_depthHist[mvRegT & 7].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    cl->CopyResource(g_depthHist[mvRegT & 7].Get(), g_depthPacked.Get());
                    Barrier(cl, g_depthHist[mvRegT & 7].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                }
                if (g_mvHist[mvRegT & 7]) {
                    Barrier(cl, g_mvHist[mvRegT & 7].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    cl->CopyResource(g_mvHist[mvRegT & 7].Get(), g_mvPacked.Get());
                    Barrier(cl, g_mvHist[mvRegT & 7].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    // 2026-11-19 mvpair：登记 {帧号, 本 cl 身份}；只有含本 cl 的那次 ExecuteCommandLists 才能认领
                    MvPairRegister((LONG)mvRegT, cl, guideMvScale);
                }
            }

            {
                // B4K+C4：执行原生超分，底图由 Present 队列上的 C4Kick 转换并落槽。
                char b4[256]{};
                const size_t copyBytes = g_realDispatchFn ? 72u : sizeof(b4);
                if (params) memcpy(b4, params, copyBytes);
                if (g_jitterScale != 1.0f) {
                    float jx4 = 0, jy4 = 0;
                    memcpy(&jx4, b4 + 48, 4); memcpy(&jy4, b4 + 52, 4);
                    jx4 *= g_jitterScale; jy4 *= g_jitterScale;
                    memcpy(b4 + 48, &jx4, 4); memcpy(b4 + 52, &jy4, 4);
                }
                rc = real ? real(ctx, cl, b4) : errRc;
                didNativeUpscale = true;
                // 外部超分（FSR3/FSR4/XeSS）可能切换了命令列表上的描述符堆；必须恢复 g_heap 再调 ImGui/SetPass
                if (g_heap) {
                    ID3D12DescriptorHeap* heaps4[] = { g_heap.Get() };
                    cl->SetDescriptorHeaps(1, heaps4);
                }
                if (adapterDesc) {
                    g_bApiHdrFlag.store(adapterDesc->isHdr, std::memory_order_relaxed);
                    g_bApiAutoExpFlag.store(adapterDesc->autoExposure, std::memory_order_relaxed);
                }
                TickDx12DispatchHudState(cl, N);
                XferEnsure();   // 必须先建好围栏，确保 Present 队列的 C4Kick 正常推进
                if (didPackDep) Barrier(cl, g_depthPacked.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            Barrier(cl, g_mvPacked.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
    }

    if (!didNativeUpscale) {
        char buf[256]{};
        const size_t copyBytes = g_realDispatchFn ? 72u : sizeof(buf);
        if (params) memcpy(buf, params, copyBytes);
        if (g_jitterScale != 1.0f) {
            float jx4 = 0, jy4 = 0;
            memcpy(&jx4, buf + 48, 4); memcpy(&jy4, buf + 52, 4);
            jx4 *= g_jitterScale; jy4 *= g_jitterScale;
            memcpy(buf + 48, &jx4, 4); memcpy(buf + 52, &jy4, 4);
        }
        rc = real ? real(ctx, cmdList, buf) : errRc;
        if (g_heap) {
            ID3D12DescriptorHeap* heaps6[] = { g_heap.Get() };
            cl->SetDescriptorHeaps(1, heaps6);
        }
        if (adapterDesc) {
            g_bApiHdrFlag.store(adapterDesc->isHdr, std::memory_order_relaxed);
            g_bApiAutoExpFlag.store(adapterDesc->autoExposure, std::memory_order_relaxed);
        }
        TickDx12DispatchHudState(cl, N);
    }


    QueueWorkerFrame(N, N % K);

    if ((g_frame % 300) == 0) BwPollFile();
    BwTick();

    double ms = std::chrono::duration<double, std::milli>(Clock::now() - tA).count();
    if ((N % 150) == 0)
        Log("stats: 帧%d 提交 %.2fms worker=%.1fms #%d (B-only)", N, ms, g_worker.lastMs, g_worker.processed.load(std::memory_order_relaxed));
    return rc;
}


// ---------------- ImGui 覆盖层（Del 唤出，键盘导航） ----------------
struct ImguiGpuResources {
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    ComPtr<ID3D12Resource> texture;
    UINT width = 0, height = 0;
    ComPtr<ID3D12RootSignature> composeRoot;
    ComPtr<ID3D12PipelineState> composePso;
    DXGI_FORMAT composeFormat = DXGI_FORMAT_UNKNOWN;
};
static WNDPROC g_origWndProc = nullptr;

// 菜单打开时把键鼠消息吞掉，不传给游戏（OptiScaler 的做法）
static LRESULT CALLBACK ProxyWndProc(HWND, UINT, WPARAM, LPARAM);   // 前置声明
// 按进程 ID + 面积找游戏主窗口（过滤覆盖层辅助窗，优先前台与无父属顶层窗）
struct FindWndCtx { DWORD pid; HWND fg; HWND best; long bestArea; int bestScore; };
static BOOL CALLBACK FindWndProc(HWND h, LPARAM lp) {
    auto* c = (FindWndCtx*)lp;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid || !IsWindowVisible(h)) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (ex & (WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)) return TRUE;
    RECT r{}; if (!GetClientRect(h, &r)) return TRUE;
    const long cw = r.right - r.left, ch = r.bottom - r.top;
    if (cw <= 0 || ch <= 0) return TRUE;
    const long area = cw * ch;
    int score = 0;
    if (h == c->fg) score += 2;
    if (GetWindow(h, GW_OWNER) == nullptr) score += 1;
    if (!c->best || score > c->bestScore || (score == c->bestScore && area > c->bestArea)) {
        c->best = h;
        c->bestArea = area;
        c->bestScore = score;
    }
    return TRUE;
}
static HWND FindGameWindowOnce() {
    FindWndCtx c{ GetCurrentProcessId(), GetForegroundWindow(), nullptr, 0, -1 };
    EnumWindows(FindWndProc, (LPARAM)&c);
    return c.best;
}
static void SafeGetWindowTextA(HWND h, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!h) return;
    if (GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId()) {
        GetWindowTextA(h, out, cap);
        return;
    }
    // Cross-thread GetWindowText sends WM_GETTEXT synchronously; avoid deadlocking
    // the render thread if the window thread is waiting on us during NR init.
    DWORD_PTR res = 0;
    if (!SendMessageTimeoutA(h, WM_GETTEXT, (WPARAM)cap, (LPARAM)out,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &res)) {
        _snprintf_s(out, (size_t)cap, _TRUNCATE, "(busy)");
    }
}
// 只定位句柄、不装 WndProc：B 形态出画需要它，但装 WndProc（吞键鼠）只在开菜单时才需要。
// 以前两者绑在一起、且唯一入口是 Del → 不开菜单 B 就没有窗口可用。
static HWND ResolveGameHwnd() {
    if (g_gameHwnd && IsWindow(g_gameHwnd)) return g_gameHwnd;
    HWND h = FindGameWindowOnce();
    if (!h) return nullptr;
    RECT r{};
    if (!GetClientRect(h, &r)) return nullptr;
    const long cw = r.right - r.left, ch = r.bottom - r.top;
    if (cw < 640 || ch < 360) return nullptr;   // 太小的窗口（启动器/提示框）不是主渲染窗口
    g_gameHwnd = h;
    char cls[128] = { 0 }, ttl[256] = { 0 };
    GetClassNameA(h, cls, 128); SafeGetWindowTextA(h, ttl, 256);
    Log("WND: 已定位游戏主窗口 类=%s 标题=%s 客户区=%ldx%ld（不依赖菜单）", cls, ttl, cw, ch);
    return g_gameHwnd;
}
// ---- 光标争夺：IAT 挂钩 ClipCursor / SetCursorPos（菜单开着时屏蔽游戏的中置/裁剪，关闭时恢复原裁剪框）----
static BOOL(WINAPI* g_origClipCursor)(const RECT*) = nullptr;
static BOOL(WINAPI* g_origSetCursorPos)(int, int) = nullptr;
static std::mutex g_clipSaveMutex;
static RECT g_savedClipRect{};
static bool g_hasSavedClip = false;
static POINT g_savedCursorPos{};
static bool g_hasSavedCursorPos = false;

static void RawClipCursor(const RECT* r) {
    if (g_origClipCursor) g_origClipCursor(r);
    else NrMenuInputHook::RawClipCursor(r);
}

static bool IsClipRectSubDesktop(const RECT& r) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;
    const RECT vdesk{ vx, vy, vx + vw, vy + vh };
    // Unity locks the cursor to a single point where left==right, top==bottom (e.g. (-1920,1080,-1920,1080)).
    // Any clip rect strictly different from the full virtual desktop is an active game clip.
    return !EqualRect(&r, &vdesk);
}

static void ObserveGameClipCursor(const RECT* r) {
    std::lock_guard<std::mutex> lk(g_clipSaveMutex);
    if (r && IsClipRectSubDesktop(*r)) {
        g_savedClipRect = *r;
        g_hasSavedClip = true;
    } else {
        g_hasSavedClip = false;
    }
}

static void SaveCursorClipBeforeMenuOpen() {
    RECT cur{};
    const BOOL got = GetClipCursor(&cur);
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const bool ok = (got != FALSE) && IsClipRectSubDesktop(cur);
    POINT pt{};
    const bool gotPt = (NrMenuInputHook::RawGetCursorPos(&pt) != FALSE);
    {
        std::lock_guard<std::mutex> lk(g_clipSaveMutex);
        if (ok) {
            g_savedClipRect = cur;
            g_hasSavedClip = true;
        }
        if (gotPt) {
            g_savedCursorPos = pt;
            g_hasSavedCursorPos = true;
        }
    }
    Log("MENU-CLIP save: got=%d sub=%d saved=%d rect=(%ld,%ld,%ld,%ld) vdesk=(%d,%d,%d,%d)",
        (int)got, ok ? 1 : 0, g_hasSavedClip ? 1 : 0, cur.left, cur.top, cur.right, cur.bottom, vx, vy, vx + vw, vy + vh);
    RawClipCursor(nullptr);
}

static void RestoreCursorClipAfterMenuClose(HWND gameHwnd) {
    RECT rc{};
    bool had = false;
    POINT pt{};
    bool hadPt = false;
    {
        std::lock_guard<std::mutex> lk(g_clipSaveMutex);
        had = g_hasSavedClip;
        rc = g_savedClipRect;
        hadPt = g_hasSavedCursorPos;
        pt = g_savedCursorPos;
        g_hasSavedCursorPos = false;
    }
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    const bool fgOk = !gameHwnd || fg == gameHwnd || (fgPid != 0 && fgPid == GetCurrentProcessId());
    BOOL ret = FALSE;
    if (had && fgOk) {
        if (hadPt) {
            if (g_origSetCursorPos) g_origSetCursorPos(pt.x, pt.y);
            else NrMenuInputHook::RawSetCursorPos(pt.x, pt.y);
        }
        RECT applyRc = rc;
        if (applyRc.right <= applyRc.left) applyRc.right = applyRc.left + 1;
        if (applyRc.bottom <= applyRc.top) applyRc.bottom = applyRc.top + 1;
        ret = g_origClipCursor ? g_origClipCursor(&applyRc) : NrMenuInputHook::RawClipCursor(&applyRc);
    }
    Log("MENU-CLIP restore: had=%d fgOk=%d rect=(%ld,%ld,%ld,%ld) ret=%d",
        had ? 1 : 0, fgOk ? 1 : 0, rc.left, rc.top, rc.right, rc.bottom, (int)ret);
}

static BOOL WINAPI HookClipCursor(const RECT* r) {
    ObserveGameClipCursor(r);
    if (g_menuOpen) return TRUE;                      // 菜单开着：记下游戏想要的裁剪框，但暂不生效
    return g_origClipCursor ? g_origClipCursor(r) : TRUE;
}
static BOOL WINAPI HookSetCursorPos(int x, int y) {
    if (g_menuOpen) return TRUE;                      // 菜单开着：不许游戏把光标搬走
    return g_origSetCursorPos ? g_origSetCursorPos(x, y) : TRUE;
}

// ================= 进程内 Present 钩子（取最终画面：tonemap + UI 之后）=================
//   复用本文件已有的 PatchIatEntry：IAT 钩住 dxgi 的建交换链函数 → 拿到交换链 → 钩 vtable Present
static const int SLOT_Present = 8, SLOT_Present1 = 22, SLOT_SetColorSpace1 = 38;
static void** g_pSCOrig = nullptr;      // 原 Present 表
static void** g_pSCNew  = nullptr;      // 我们的表
static std::vector<IDXGISwapChain*> g_scList;   // 已钩到的交换链（防重复）
static HRESULT STDMETHODCALLTYPE Detour_Present(IDXGISwapChain* self, UINT sync, UINT flags);
static HRESULT STDMETHODCALLTYPE Detour_Present1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp);
static HRESULT STDMETHODCALLTYPE Detour_SetColorSpace1(IDXGISwapChain3* self, DXGI_COLOR_SPACE_TYPE cs);

// ===== 向同进程的 dxgi.dll（我们的 present_grab）索取"最终画面" =====
//   成功返回 ID3D12Resource*（已 AddRef，调用方负责 Release），失败返回 nullptr
typedef void* (__cdecl* PFN_PRESENTGRABGET)(int*, int*, int*, int*);
static ID3D12Resource* PresentGrabQuery(int* frameOut, int* w, int* h, int* fmt) {
    static PFN_PRESENTGRABGET fn = nullptr; static bool tried = false;
    static bool ok = false;
    if (!tried) {
        tried = true;
        HMODULE m = GetModuleHandleW(L"dxgi.dll");
        if (m) fn = (PFN_PRESENTGRABGET)GetProcAddress(m, "PresentGrabGet");
        ok = (fn != nullptr);
        Log("Present 抓图: dxgi.dll=%p PresentGrabGet=%p（%s）", (void*)m, (void*)fn, ok ? "可用" : "不可用");
    }
    if (!fn) return nullptr;
    void* r = fn(frameOut, w, h, fmt);
    static int qn = 0;
    if ((qn++ % 120) == 0)
        Log("PresentGrabQuery: tex=%p frame=%d %dx%d fmt=%d", r, frameOut ? *frameOut : -1,
            w ? *w : 0, h ? *h : 0, fmt ? *fmt : 0);
    return (ID3D12Resource*)r;
}

static void ProbeSwapChainHdr(IDXGISwapChain* sc) {
    if (!sc) return;
    static ULONGLONG lastTick = 0;
    const ULONGLONG now = GetTickCount64();
    if (g_scBbFmt.load(std::memory_order_relaxed) != 0 && (now - lastTick) < 1500) return;
    lastTick = now;
    ComPtr<IDXGISwapChain3> sc3;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
        DXGI_SWAP_CHAIN_DESC1 sd1{};
        if (SUCCEEDED(sc3->GetDesc1(&sd1))) {
            UINT outHdr = 0;
            ComPtr<IDXGIOutput> out;
            ComPtr<IDXGIOutput6> out6;
            DXGI_OUTPUT_DESC1 od1{};
            if (SUCCEEDED(sc->GetContainingOutput(&out)) && out &&
                SUCCEEDED(out.As(&out6)) && out6 && SUCCEEDED(out6->GetDesc1(&od1)) &&
                od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                outHdr = 1u;
                g_scWindowsWhiteNits.store(TwoRadeonNrQueryWindowsSdrWhiteByDevice(od1.DeviceName), std::memory_order_relaxed);
            } else {
                g_scWindowsWhiteNits.store(0.0f, std::memory_order_relaxed);
            }
            AmdNrSetSwapChainHdrInfo((unsigned int)sd1.Format, -1, outHdr);
        }
    }
}

static void HookOneSwapChain(IDXGISwapChain* sc) {
    if (!sc || !g_dev) return;
    for (auto* p : g_scList) if (p == sc) return;
    if (!g_pSCOrig) {
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
            void** vtbl = *(void***)sc1;
            g_pSCOrig = (void**)malloc(sizeof(void*) * 44);
            memcpy(g_pSCOrig, vtbl, sizeof(void*) * 44);
            g_pSCNew = (void**)malloc(sizeof(void*) * 44);
            memcpy(g_pSCNew, g_pSCOrig, sizeof(void*) * 44);
            g_pSCNew[SLOT_Present]  = (void*)&Detour_Present;
            g_pSCNew[SLOT_Present1] = (void*)&Detour_Present1;
            IDXGISwapChain3* sc3 = nullptr;
            if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
                g_pSCNew[SLOT_SetColorSpace1] = (void*)&Detour_SetColorSpace1;
                sc3->Release();
            }
            sc1->Release();
        }
    }
    if (!g_pSCOrig || !g_pSCNew) return;
    *(void***)sc = g_pSCNew;      // 换掉该交换链对象的 vtable 指针
    g_scList.push_back(sc);
    Log("Present 钩子: 已挂到交换链 %p（共 %d 条）", (void*)sc, (int)g_scList.size());
}

static HRESULT STDMETHODCALLTYPE Detour_SetColorSpace1(IDXGISwapChain3* self, DXGI_COLOR_SPACE_TYPE cs) {
    g_scColorSpace.store((int)cs, std::memory_order_relaxed);
    using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
    return ((Fn)g_pSCOrig[SLOT_SetColorSpace1])(self, cs);
}

static HRESULT STDMETHODCALLTYPE Detour_Present(IDXGISwapChain* self, UINT sync, UINT flags) {
    ProbeSwapChainHdr(self);
    using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
    const HRESULT hrPres = ((Fn)g_pSCOrig[SLOT_Present])(self, sync, flags);
    // ★ v4 P12/P20：Present 成功 → 递减预热计数（STARTING → RUNNING）。
    //   这里调的是【游戏自己那条交换链】的 Present：一般失败不算我们的硬错（可能只是被遮挡/窗口最小化），
    //   只有设备级失联（REMOVED/RESET/HUNG）才走 NrHardFail。
    if (SUCCEEDED(hrPres))      OnPresentSuccess();
    else if (HrIsDeviceLost(hrPres)) NrHardFail("Present failed (device lost)");
    return hrPres;
}
static HRESULT STDMETHODCALLTYPE Detour_Present1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp) {
    ProbeSwapChainHdr(self);
    using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
    const HRESULT hrPres = ((Fn)g_pSCOrig[SLOT_Present1])(self, sync, flags, pp);
    if (SUCCEEDED(hrPres))           OnPresentSuccess();   // ★ v4 P12
    else if (HrIsDeviceLost(hrPres)) NrHardFail("Present1 failed (device lost)");   // ★ v4 P20
    return hrPres;
}

// dxgi 建交换链的 IAT 桩（拿到交换链立刻挂钩）
typedef HRESULT(WINAPI* PFN_CSCFHWND)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
static PFN_CSCFHWND g_origCSCF = nullptr;
static HRESULT WINAPI Hook_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* out, IDXGISwapChain1** pp) {
    HRESULT hr = g_origCSCF ? g_origCSCF(f, dev, hwnd, d, fd, out, pp) : E_FAIL;
    if (SUCCEEDED(hr) && pp && *pp) { __try { HookOneSwapChain((IDXGISwapChain*)*pp); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}
// 另外两种建交换链入口（2077 可能走其中任一条）
typedef HRESULT(WINAPI* PFN_CSC)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
typedef HRESULT(WINAPI* PFN_CSCFC)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGISwapChain1**);
static PFN_CSC   g_origCSC   = nullptr;
static PFN_CSCFC g_origCSCFC = nullptr;
// ================= 工厂入口钩子（2077 走 COM 虚表，必须钩工厂创建）=================
static const int SLOT_CreateSwapChain = 10, SLOT_CreateSwapChainForHwnd = 15, SLOT_CreateSwapChainForComposition = 24;
static void** g_facOrig = nullptr;
static void** g_facNew  = nullptr;
static std::vector<void*> g_facList;

typedef HRESULT(WINAPI* PFN_DXGI_CF1)(REFIID, void**);
typedef HRESULT(WINAPI* PFN_DXGI_CF2)(UINT, REFIID, void**);
static PFN_DXGI_CF1 g_origCF1 = nullptr;
static PFN_DXGI_CF2 g_origCF2 = nullptr;

static HRESULT WINAPI Detour_FacCSC(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** pp) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
    HRESULT hr = ((Fn)g_facOrig[SLOT_CreateSwapChain])(self, dev, desc, pp);
    if (SUCCEEDED(hr) && pp && *pp) { __try { HookOneSwapChain(*pp); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}
static HRESULT WINAPI Detour_FacCSCFHwnd(IDXGIFactory2* self, IUnknown* dev, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* out, IDXGISwapChain1** pp) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
    HRESULT hr = ((Fn)g_facOrig[SLOT_CreateSwapChainForHwnd])(self, dev, hwnd, d, fd, out, pp);
    if (SUCCEEDED(hr) && pp && *pp) { __try { HookOneSwapChain((IDXGISwapChain*)*pp); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}
static HRESULT WINAPI Detour_FacCSCFComp(IDXGIFactory2* self, IUnknown* dev,
    const DXGI_SWAP_CHAIN_DESC1* d, IDXGISwapChain1** pp) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGISwapChain1**);
    HRESULT hr = ((Fn)g_facOrig[SLOT_CreateSwapChainForComposition])(self, dev, d, pp);
    if (SUCCEEDED(hr) && pp && *pp) { __try { HookOneSwapChain((IDXGISwapChain*)*pp); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}

static void PatchFactory(void* fac) {
    if (!fac) return;
    for (auto* q : g_facList) if (q == fac) return;
    if (!g_facOrig) {
        void** vtbl = *(void***)fac;
        g_facOrig = (void**)malloc(sizeof(void*) * 32);
        memcpy(g_facOrig, vtbl, sizeof(void*) * 32);
        g_facNew = (void**)malloc(sizeof(void*) * 32);
        memcpy(g_facNew, g_facOrig, sizeof(void*) * 32);
        g_facNew[SLOT_CreateSwapChain]              = (void*)&Detour_FacCSC;
        g_facNew[SLOT_CreateSwapChainForHwnd]       = (void*)&Detour_FacCSCFHwnd;
        g_facNew[SLOT_CreateSwapChainForComposition]= (void*)&Detour_FacCSCFComp;
    }
    *(void***)fac = g_facNew;
    g_facList.push_back(fac);
    Log("Factory hook: patched %p (total %d)", fac, (int)g_facList.size());
}

static HRESULT WINAPI Hook_CreateDXGIFactory1(REFIID riid, void** pp) {
    if (!g_origCF1) { HMODULE m = LoadLibraryW(L"dxgi.dll"); if (m) g_origCF1 = (PFN_DXGI_CF1)GetProcAddress(m, "CreateDXGIFactory1"); }
    if (!g_origCF1) return E_FAIL;
    HRESULT hr = g_origCF1(riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) { __try { PatchFactory(*pp); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}
static HRESULT WINAPI Hook_CreateDXGIFactory2(UINT flags, REFIID riid, void** pp) {
    if (!g_origCF2) { HMODULE m = LoadLibraryW(L"dxgi.dll"); if (m) g_origCF2 = (PFN_DXGI_CF2)GetProcAddress(m, "CreateDXGIFactory2"); }
    if (!g_origCF2) return E_FAIL;
    HRESULT hr = g_origCF2(flags, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) { __try { PatchFactory(*pp); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}

static void EnsurePresentHook() {
    static bool done = false;
    if (done) return;
    done = true;
    HMODULE main = GetModuleHandleW(nullptr);
    const bool a = PatchIatEntry(main, "dxgi.dll", "CreateDXGIFactory1", (void*)Hook_CreateDXGIFactory1, (void**)&g_origCF1);
    const bool b = PatchIatEntry(main, "dxgi.dll", "CreateDXGIFactory2", (void*)Hook_CreateDXGIFactory2, (void**)&g_origCF2);
    Log("Present hook: CreateDXGIFactory1=%d CreateDXGIFactory2=%d", (int)a, (int)b);
}
static void EnsureCursorHook() {
    static bool done = false;
    if (done) return;
    done = true;
    int nClip = 0, nPos = 0, nMod = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                nMod++;
                HMODULE mb = (HMODULE)me.modBaseAddr;
                if (mb == g_self) continue;
                if (PatchIatEntry(mb, "USER32.dll", "ClipCursor",   (void*)HookClipCursor,   (void**)&g_origClipCursor)) nClip++;
                if (PatchIatEntry(mb, "USER32.dll", "SetCursorPos", (void*)HookSetCursorPos, (void**)&g_origSetCursorPos)) nPos++;
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    } else {
        HMODULE main = GetModuleHandleW(nullptr);
        if (PatchIatEntry(main, "USER32.dll", "ClipCursor",   (void*)HookClipCursor,   (void**)&g_origClipCursor)) nClip++;
        if (PatchIatEntry(main, "USER32.dll", "SetCursorPos", (void*)HookSetCursorPos, (void**)&g_origSetCursorPos)) nPos++;
    }
    Log("光标钩子: 模块 %d 个 | ClipCursor=%d SetCursorPos=%d（菜单开着时拦截游戏裁剪，关闭时恢复）",
        nMod, nClip, nPos);
}

static void EnsureMenuInputHooksInstalled() {
    if (g_skipMenuInlineHooks.load(std::memory_order_acquire)) {
        NrMenuInputHook::SetSkipInlineHooks(true);
    }
    NrMenuInputHook::BindCallbacks(
        &g_menuOpen,
        &g_vkMenuWheel,
        &ObserveGameClipCursor,
        [](const char* msg) { if (msg && msg[0]) Log("%s", msg); });
    if (!NrMenuInputHook::EnsureInstalled()) {
        PatchInputIAT();
        EnsureCursorHook();
    }
}

static void EnsureWndHook() {
    EnsureMenuInputHooksInstalled();
    ResolveGameHwnd();
    if (g_gameHwnd && !g_origWndProc) {
        g_origWndProc = (WNDPROC)SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, (LONG_PTR)ProxyWndProc);
        char cls2[128] = { 0 }, ttl2[256] = { 0 };
        GetClassNameA(g_gameHwnd, cls2, 128); SafeGetWindowTextA(g_gameHwnd, ttl2, 256);
        RECT rr{}; GetClientRect(g_gameHwnd, &rr);
        Log("ImGui: hook 窗口 类=%s 标题=%s 客户区=%dx%d 原过程=%p", cls2, ttl2, (int)(rr.right-rr.left), (int)(rr.bottom-rr.top), (void*)g_origWndProc);
    }
}
static LRESULT CALLBACK ProxyWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_menuOpen) {
        if (m == WM_MOUSEWHEEL) g_vkMenuWheel.fetch_add(GET_WHEEL_DELTA_WPARAM(w), std::memory_order_relaxed);
#ifdef TWO_RADEON_NR_VULKAN_WORKER
        // Foreground is checked here too, including when Present is suspended on Alt+Tab.
        if (m == WM_KILLFOCUS || (m == WM_ACTIVATEAPP && !w)) g_menuOpen.store(false);
#endif
        switch (m) {
        case WM_INPUT:
            return DefWindowProcW(h, m, w, l);  // 交由默认过程释放 HRAWINPUT 内核句柄
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
            if (NrMenuInputHook::IsPassThroughHotkey((int)w)) break;
            return 0;
        case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        case WM_CHAR:
            return 0;   // 吞掉
        default: break;
        }
    }
    return g_origWndProc ? CallWindowProcW(g_origWndProc, h, m, w, l) : DefWindowProcW(h, m, w, l);
}
static const char* kImguiComposeHlsl = R"HLSL(
cbuffer ComposeCB : register(b0) { uint mode; float scale; float pad0; float pad1; };
Texture2D<float4> menu : register(t0);

struct VSOut { float4 pos : SV_Position; };
VSOut vs(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id & 1u) ? 3.0 : -1.0, (id & 2u) ? -3.0 : 1.0);
    o.pos = float4(p, 0.0, 1.0);
    return o;
}
float3 srgb_to_linear(float3 c) {
    float3 a = c / 12.92;
    float3 b = pow(max((c + 0.055) / 1.055, 1e-6), 2.4);
    return lerp(a, b, step(0.04045, c));
}
float3 pq(float3 n) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 x = max(n, 0.0);
    float3 p = pow(max(x, 1e-7), m1);
    float3 r = pow(max((c1 + c2 * p) / max(1.0 + c3 * p, 1e-6), 1e-7), m2);
    return lerp(float3(0.0, 0.0, 0.0), saturate(r), step(1e-7, x));
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float4 m = menu.Load(int3(int2(pos.xy), 0));
    if (m.a <= 0.0) discard;
    float3 c = saturate(m.rgb / m.a);
    if (mode == 1u) {
        c = srgb_to_linear(c);
    } else if (mode == 2u) {
        c = srgb_to_linear(c) * scale;
    } else if (mode == 3u) {
        float3 l = srgb_to_linear(c);
        float3 w = float3(dot(float3(0.627404, 0.329283, 0.043313), l),
                          dot(float3(0.069097, 0.919540, 0.011362), l),
                          dot(float3(0.016391, 0.088013, 0.895595), l));
        c = pq(w * scale);
    }
    return float4(c * m.a, m.a);
}
)HLSL";

static DXGI_FORMAT ImGuiUnwrapRtvFmt(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return fmt;
    }
}

static bool EnsureImguiOffscreenTarget(ImguiGpuResources& gpu, ID3D12Device* dev, UINT w, UINT h) {
    if (!dev || w == 0 || h == 0) return false;
    if (gpu.texture && gpu.width == w && gpu.height == h) return true;
    gpu.texture.Reset();
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{}; cv.Format = rd.Format;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv, IID_PPV_ARGS(gpu.texture.GetAddressOf())))) {
        return false;
    }
    gpu.width = w; gpu.height = h;
    D3D12_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(gpu.texture.Get(), &rtvd, gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart());

    const UINT srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = gpu.srvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += (SIZE_T)7 * srvInc;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(gpu.texture.Get(), &srvd, srvCpu);
    return true;
}

static bool EnsureImguiComposePso(ImguiGpuResources& gpu, ID3D12Device* dev, DXGI_FORMAT rtvFmt) {
    if (!dev) return false;
    if (!gpu.composeRoot) {
        D3D12_DESCRIPTOR_RANGE rng{};
        rng.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rng.NumDescriptors = 1; rng.BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[0].DescriptorTable.NumDescriptorRanges = 1;
        rp[0].DescriptorTable.pDescriptorRanges = &rng;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[1].Constants.ShaderRegister = 0;
        rp[1].Constants.Num32BitValues = 4;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2; rsd.pParameters = rp;
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
        if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                IID_PPV_ARGS(gpu.composeRoot.GetAddressOf())))) return false;
    }
    if (gpu.composePso && gpu.composeFormat == rtvFmt) return true;
    gpu.composePso.Reset();
    ComPtr<ID3DBlob> vs, ps, err;
    if (FAILED(D3DCompile(kImguiComposeHlsl, strlen(kImguiComposeHlsl), "imgui_hdr_compose.hlsl", nullptr, nullptr,
            "vs", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &err))) return false;
    if (FAILED(D3DCompile(kImguiComposeHlsl, strlen(kImguiComposeHlsl), "imgui_hdr_compose.hlsl", nullptr, nullptr,
            "ps", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &err))) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = gpu.composeRoot.Get();
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = rtvFmt;
    pd.SampleDesc.Count = 1;
    if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(gpu.composePso.GetAddressOf())))) return false;
    gpu.composeFormat = rtvFmt;
    return true;
}

static void DrawImguiOffscreenAndComposite(ImguiGpuResources& gpu, ID3D12Device* dev,
                                           ID3D12GraphicsCommandList* cl, ID3D12Resource* rt,
                                           D3D12_RESOURCE_STATES outputState, int hdrMode, float whiteNits) {
    const auto desc = rt->GetDesc();
    const UINT w = static_cast<UINT>(desc.Width), h = desc.Height;
    const DXGI_FORMAT rtvFmt = ImGuiUnwrapRtvFmt(desc.Format);
    UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE offRtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE dstRtv = offRtv; dstRtv.ptr += rtvInc;
    D3D12_GPU_DESCRIPTOR_HANDLE offSrv = gpu.srvHeap->GetGPUDescriptorHandleForHeapStart();
    offSrv.ptr += (SIZE_T)7 * srvInc;

    Barrier(cl, gpu.texture.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    cl->ClearRenderTargetView(offRtv, clearColor, 0, nullptr);
    cl->OMSetRenderTargets(1, &offRtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{ 0, 0, (float)w, (float)h, 0, 1 };
    D3D12_RECT sc{ 0, 0, (LONG)w, (LONG)h };
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    ID3D12DescriptorHeap* imguiHeaps[] = { gpu.srvHeap.Get() };
    cl->SetDescriptorHeaps(1, imguiHeaps);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cl);
    Barrier(cl, gpu.texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    D3D12_RENDER_TARGET_VIEW_DESC dstRtvDesc{};
    dstRtvDesc.Format = rtvFmt;
    dstRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(rt, &dstRtvDesc, dstRtv);

    Barrier(cl, rt, outputState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->OMSetRenderTargets(1, &dstRtv, FALSE, nullptr);
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetDescriptorHeaps(1, imguiHeaps);
    cl->SetGraphicsRootSignature(gpu.composeRoot.Get());
    cl->SetPipelineState(gpu.composePso.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->SetGraphicsRootDescriptorTable(0, offSrv);
    struct { UINT mode; float scale; float pad0; float pad1; } cb{};
    if (hdrMode == 2) {
        cb.mode = 3;
        cb.scale = whiteNits / 10000.0f;
    } else if (hdrMode == 1) {
        cb.mode = 2;
        cb.scale = whiteNits / 80.0f;
    } else {
        const bool srgbView = rtvFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || rtvFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        cb.mode = srgbView ? 1u : 0u;
        cb.scale = 1.0f;
    }
    cl->SetGraphicsRoot32BitConstants(1, 4, &cb, 0);
    cl->DrawInstanced(3, 1, 0, 0);
    Barrier(cl, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, outputState);
}

static bool AddMenuChineseFont(ImGuiIO& io) {
    static const ImWchar kMenuGlyphRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin Supplement (· × 等)
        0x2000, 0x206F, // General Punctuation (— … 等)
        0x2190, 0x21FF, // Arrows (→ 等)
        0x2500, 0x257F, // Box Drawing (═ 等)
        0x25A0, 0x26FF, // Geometric Shapes + Misc Symbols (★ 等)
        0x3000, 0x30FF, // CJK Symbols & Punctuation (【 】 「 」 、 。 等)
        0x4E00, 0x9FFF, // Complete CJK Unified Ideographs
        0xFF00, 0xFFEF, // Halfwidth & Fullwidth Forms (（ ： 等)
        0,
    };
    const char* cands[] = {
        "C:\\Windows\\Fonts\\msyh.ttc",  "C:\\Windows\\Fonts\\msyhbd.ttc",
        "C:\\Windows\\Fonts\\simhei.ttf","C:\\Windows\\Fonts\\simsun.ttc",
        "C:\\Windows\\Fonts\\Deng.ttf"
    };
    io.Fonts->TexDesiredWidth = 4096;
    for (const char* p : cands) {
        if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) continue;
        if (io.Fonts->AddFontFromFileTTF(p, 20.0f, nullptr, kMenuGlyphRanges)) {
            return true;
        }
    }
    return false;
}

static void FormatTwoRadeonNrMenuTitle(char* out, size_t cap) {
    const std::string keyName = TwoRadeonNrKeyName(g_hotkeys.menuVk.load(std::memory_order_relaxed));
    snprintf(out, cap, "跨卡 NR 参数（%s 开关 · 鼠标操作 · 悬停看说明）###TwoRadeonNrMenuWindow",
             keyName.c_str());
}

static bool InitMenuGpu(ImguiGpuResources& gpu, ID3D12Device* dev, int bufferedFrames) {
    __try {
        D3D12_DESCRIPTOR_HEAP_DESC sh{};
        sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        sh.NumDescriptors = 8;
        sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&sh, IID_PPV_ARGS(gpu.srvHeap.GetAddressOf())))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC rh{};
        rh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rh.NumDescriptors = 2;
        if (FAILED(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(gpu.rtvHeap.GetAddressOf())))) return false;

        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        if (!AddMenuChineseFont(io)) {
            io.Fonts->AddFontDefault();
            Log("ImGui: 未找到中文字体，回退默认字体");
        }
        return ImGui_ImplDX12_Init(dev, bufferedFrames, DXGI_FORMAT_R8G8B8A8_UNORM, gpu.srvHeap.Get(),
                                 gpu.srvHeap->GetCPUDescriptorHandleForHeapStart(),
                                 gpu.srvHeap->GetGPUDescriptorHandleForHeapStart()) &&
               ImGui_ImplDX12_CreateDeviceObjects();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("ImGui: DX12 后端初始化异常");
        return false;
    }
}

#include "ngx_nvidia_backend.h"
#include "f5_engine/f5_engine_adapter.h"
#include "nr_optiscaler_menu.inl"

static const OptiPluginApi kLegacyMenuApi = [] {
    OptiPluginApi api{};
    api.size = sizeof(api);
    api.version = OPTI_PLUGIN_API_VERSION;
    api.Section = [](const char* title) { ImGui::Separator(); ImGui::TextDisabled("%s", title); };
    api.SameLine = [] { ImGui::SameLine(); };
    api.ItemTooltip = [](const char* tip) { ImGui::SetItemTooltip("%s", tip); };
    api.ItemDeactivatedAfterEdit = ImGui::IsItemDeactivatedAfterEdit;
    api.Text = [](const char* value) { ImGui::TextWrapped("%s", value); };
    api.TextDisabled = [](const char* value) { ImGui::TextDisabled("%s", value); };
    api.TextColored = [](float r, float g, float b, float a, const char* value) {
        ImGui::TextColored(ImVec4(r, g, b, a), "%s", value);
    };
    api.Button = [](const char* label) { return ImGui::Button(label); };
    api.Checkbox = ImGui::Checkbox;
    api.SliderFloat = [](const char* label, float* value, float lo, float hi, const char* format) {
        return ImGui::SliderFloat(label, value, lo, hi, format);
    };
    api.SliderInt = [](const char* label, int32_t* value, int32_t lo, int32_t hi, const char* format) {
        return ImGui::SliderInt(label, value, lo, hi, format);
    };
    api.Combo = [](const char* label, int32_t* value, const char* const* items, int32_t count, const bool*) {
        return ImGui::Combo(label, value, items, count);
    };
    api.InputText = [](const char* label, char* buffer, size_t bufferSize) {
        return ImGui::InputText(label, buffer, bufferSize);
    };
    api.ColorEdit = [](const char* label, float* rgba, bool withAlpha) {
        return withAlpha ? ImGui::ColorEdit4(label, rgba) : ImGui::ColorEdit3(label, rgba);
    };
    return api;
}();

static bool WorkerOwnsInFpsTick() {
    if (InterlockedCompareExchange(&g_overlayApplied, 0, 0) != 0) return true;
    return g_nrOn && g_bformOn && g_worker.ok && UiGateReadState() == UIG_RUNNING;
}

static void TickDx12DispatchHudState(ID3D12GraphicsCommandList* cl, int frameIdx) {
    if (frameIdx == 0) {
        static std::atomic<bool> loggedClType{false};
        if (!loggedClType.exchange(true, std::memory_order_relaxed)) {
            Log("CL-TYPE: frame=%d type=%d (0=DIRECT 2=COMPUTE)", frameIdx, cl ? (int)cl->GetType() : -1);
        }
    }
    if (InterlockedCompareExchange(&g_overlayApplied, 0, 0)) return;
    if (!WorkerOwnsInFpsTick()) g_hudInFps.Tick();
    if (g_nrOn && !g_firstWarmupDone.load(std::memory_order_acquire))
        BformUpdateWarmupProgress(false, false);
}

static void DrawDx12DispatchHud(ID3D12GraphicsCommandList* cl, ID3D12Resource* rt,
                                D3D12_RESOURCE_STATES outputState, bool tickFps) {
    if (InterlockedCompareExchange(&g_overlayApplied, 0, 0)) return;
    if (tickFps && !WorkerOwnsInFpsTick()) g_hudInFps.Tick();
    if (g_nrOn && !g_firstWarmupDone.load(std::memory_order_acquire))
        BformUpdateWarmupProgress(false, false);
    if (BformShouldDrawHud() && cl && rt && g_dev) {
        static int hudRing = 0;
        const TwoRadeonHud::HudPayload payload = BformBuildHudPayload(false, 0);
        g_aHudOverlay.Draw(g_dev.Get(), cl, rt, outputState, (hudRing++) & 7, payload);
    }
}

#ifndef TWO_RADEON_NR_VULKAN_WORKER
static constexpr unsigned kDx12MenuFrames = 4;
static std::mutex g_dx12MenuMutex;

struct Dx12MenuRenderer {
    ImguiGpuResources gpu;
    ImGuiContext* context = nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    ImGuiStyle baseStyle;
    float appliedScale = 0.0f;
    UINT64 submitted[kDx12MenuFrames]{};
    unsigned nextSlot = 0;
    ULONGLONG lastError = 0;
    bool broken = false;
    bool unfencedSubmission = false;
};

static Dx12MenuRenderer g_dx12BMenu;
static struct Dx12GameMenu {
    Dx12MenuRenderer renderer;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocators[kDx12MenuFrames];
    ComPtr<ID3D12GraphicsCommandList> lists[kDx12MenuFrames];
    UINT64 fenceValue = 0;
} g_dx12GameMenu;

// Window geometry follows the panel when it moves between two ImGui contexts.
static ImGuiContext* g_lastDx12MenuContext = nullptr;
static ImVec2 g_dx12MenuPosition(80, 80), g_dx12MenuSize(900, 780);
static bool g_dx12MenuWaitForMouseRelease = false;

struct Dx12MenuContextScope {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ~Dx12MenuContextScope() { ImGui::SetCurrentContext(previous); }
};

static bool MenuSameObject(IUnknown* a, IUnknown* b) {
    if (a == b) return a != nullptr;
    ComPtr<IUnknown> aIdentity, bIdentity;
    return a && b && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&aIdentity))) &&
        SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&bIdentity))) && aIdentity.Get() == bIdentity.Get();
}

static bool MenuSameDevice(ID3D12Device* a, ID3D12Device* b) {
    if (MenuSameObject(a, b)) return true;
    if (!a || !b) return false;
    auto* ua = NrD3d12DirectState::UnwrapNative(a);
    auto* ub = NrD3d12DirectState::UnwrapNative(b);
    if (ua && ub && MenuSameObject(ua, ub)) return true;
    // Streamline / DXGI proxy swapchain buffers may return a wrapped device whose IUnknown differs
    // from the bare Present queue device even though both target the exact same adapter & D3D12 device.
    const LUID la = a->GetAdapterLuid();
    const LUID lb = b->GetAdapterLuid();
    return la.LowPart == lb.LowPart && la.HighPart == lb.HighPart;
}

static bool Dx12MenuGpuIdle(const Dx12MenuRenderer& render, UINT64 completed) {
    return std::all_of(std::begin(render.submitted), std::end(render.submitted),
                       [completed](UINT64 value) { return value <= completed; });
}

static bool RetireDx12Menu(Dx12MenuRenderer& render) {
    if (render.fence) {
        const UINT64 done = render.fence->GetCompletedValue();
        const bool removed = done == UINT64_MAX ||
            (render.unfencedSubmission && FAILED(render.device->GetDeviceRemovedReason()));
        if (!removed && (render.unfencedSubmission || !Dx12MenuGpuIdle(render, done))) return false;
    }
    if (render.context) {
        Dx12MenuContextScope scope;
        if (scope.previous == render.context) scope.previous = nullptr;
        ImGui::SetCurrentContext(render.context);
        if (ImGui::GetIO().BackendRendererUserData) ImGui_ImplDX12_Shutdown();
        if (g_lastDx12MenuContext == render.context) g_lastDx12MenuContext = nullptr;
        ImGui::DestroyContext(render.context);
    }
    render = {};
    return true;
}

static void FailDx12Menu(Dx12MenuRenderer& render, const char* stage, HRESULT hr) {
    const ULONGLONG now = GetTickCount64();
    if (!render.lastError || now - render.lastError >= 2000) {
        Log("DX12 menu: %s failed hr=0x%08X", stage, (unsigned)hr);
        render.lastError = now;
    }
    g_menuOpen.store(false, std::memory_order_release);
}

static bool DrawDx12MenuFrame(Dx12MenuRenderer& render, ID3D12GraphicsCommandList* cl,
                              ID3D12Resource* rt, HWND window, D3D12_RESOURCE_STATES outputState, int hdrMode) {
    __try {
        ImGuiIO& io = ImGui::GetIO();
        const auto rtDesc = rt->GetDesc();
        const float dispW = static_cast<float>(rtDesc.Width), dispH = static_cast<float>(rtDesc.Height);
        io.DisplaySize = ImVec2(dispW, dispH);
        io.DeltaTime = 1.0f / 60.0f;
        const bool changedContext = g_lastDx12MenuContext != render.context;
        auto key = [&](ImGuiKey k, int vk) { io.AddKeyEvent(k, (NrMenuInputHook::RawGetAsyncKeyState(vk) & 0x8000) != 0); };
        key(ImGuiKey_UpArrow, VK_UP); key(ImGuiKey_DownArrow, VK_DOWN);
        key(ImGuiKey_LeftArrow, VK_LEFT); key(ImGuiKey_RightArrow, VK_RIGHT);
        key(ImGuiKey_Enter, VK_RETURN); key(ImGuiKey_Escape, VK_ESCAPE);
        key(ImGuiKey_Tab, VK_TAB); key(ImGuiKey_Delete, VK_DELETE);
        POINT p{};
        RECT client{};
        if (NrMenuInputHook::RawGetCursorPos(&p) && ScreenToClient(window, &p) && GetClientRect(window, &client) &&
            client.right > 0 && client.bottom > 0) {
            io.AddMousePosEvent(p.x * dispW / client.right, p.y * dispH / client.bottom);
        }
        const bool leftDown = (NrMenuInputHook::RawGetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        const bool rightDown = (NrMenuInputHook::RawGetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        // A held click must not start a second interaction on the new device.
        g_dx12MenuWaitForMouseRelease = (changedContext || g_dx12MenuWaitForMouseRelease) && (leftDown || rightDown);
        io.AddMouseButtonEvent(0, leftDown && !g_dx12MenuWaitForMouseRelease);
        io.AddMouseButtonEvent(1, rightDown && !g_dx12MenuWaitForMouseRelease);
        const int wheel = g_vkMenuWheel.exchange(0, std::memory_order_relaxed);
        if (wheel) io.AddMouseWheelEvent(0.0f, static_cast<float>(wheel) / WHEEL_DELTA);
        io.MouseDrawCursor = NrMenuInputHook::ShouldDrawImGuiCursor();

        if (g_uiScale != render.appliedScale) {
            render.appliedScale = g_uiScale;
            ImGui::GetStyle() = render.baseStyle;
            ImGui::GetStyle().ScaleAllSizes(1.6f * render.appliedScale);
            io.FontGlobalScale = render.appliedScale;
        }
        ImGui_ImplDX12_NewFrame();
        ImGui::NewFrame();
        if (changedContext) {
            const ImVec2 size(std::min(g_dx12MenuSize.x, dispW), std::min(g_dx12MenuSize.y, dispH));
            ImGui::SetNextWindowSize(size);
            ImGui::SetNextWindowPos(ImVec2(std::clamp(g_dx12MenuPosition.x, 0.0f, dispW - size.x),
                                          std::clamp(g_dx12MenuPosition.y, 0.0f, dispH - size.y)));
            g_lastDx12MenuContext = render.context;
        }
        bool open = true;
        char title[160];
        FormatTwoRadeonNrMenuTitle(title, sizeof(title));
        ImGui::Begin(title, &open, ImGuiWindowFlags_NoCollapse);
        g_dx12MenuPosition = ImGui::GetWindowPos();
        g_dx12MenuSize = ImGui::GetWindowSize();
        DrawTwoRadeonNrOptiMenu(&kLegacyMenuApi, nullptr, nullptr, nullptr);
        ImGui::Separator();
        float scale = g_uiScale;
        if (ImGui::SliderFloat("界面缩放", &scale, 0.6f, 2.5f, "%.2f")) g_uiScale = scale;
        ImGui::SetItemTooltip("默认 1.00，只调整菜单文字与控件大小");
        const auto gpu=NrGpuTiming::eval.snapshot();
        if(gpu.count && g_nrOn && g_hudOn.load())
            ImGui::Text("%.0f FPS | NR GPU %s %.2f ms | 帧 %d",io.Framerate,NrGpuTiming::label(gpu.key),gpu.avg,g_frame);
        else ImGui::Text("%.0f FPS | 帧 %d",io.Framerate,g_frame);
        ImGui::TextWrapped("运行时状态: %s", g_statusLine[0] ? g_statusLine : "(尚未获取)");
        ImGui::End();
        ImGui::Render();
        if (!open) {
            g_menuOpen.store(false, std::memory_order_release);
            return false;
        }
        DrawImguiOffscreenAndComposite(render.gpu, render.device.Get(), cl, rt, outputState,
                                      hdrMode, std::clamp(g_hdrPqWhiteNits, 80.0f, 1000.0f));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        render.broken = true;
        FailDx12Menu(render, "record", E_FAIL);
        return false;
    }
}

static int RecordDx12Menu(Dx12MenuRenderer& render, ID3D12Device* dev, ID3D12Fence* fence,
                          UINT64 completed, ID3D12GraphicsCommandList* cl, ID3D12Resource* rt, HWND window,
                          D3D12_RESOURCE_STATES outputState, int hdrMode) {
    if (render.fence.Get() != fence) {
        if (!RetireDx12Menu(render)) return -1;
        render.device = dev;
        render.fence = fence;
    }
    if (render.broken || completed == UINT64_MAX) return -1;
    // Match ImGui's upload-ring order. All draws for this renderer use this fence's queue.
    const unsigned slot = render.nextSlot;
    if (render.submitted[slot] > completed) return -1;

    ComPtr<ID3D12Device> targetDevice;
    const auto desc = rt->GetDesc();
    const DXGI_FORMAT format = ImGuiUnwrapRtvFmt(desc.Format);
    if (cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !window || !desc.Width || !desc.Height ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        FAILED(rt->GetDevice(IID_PPV_ARGS(&targetDevice))) || !MenuSameDevice(dev, targetDevice.Get())) {
        FailDx12Menu(render, "validate backbuffer", E_INVALIDARG);
        return -1;
    }
    auto& gpu = render.gpu;
    const bool rebuild = !gpu.texture || gpu.width != desc.Width || gpu.height != desc.Height ||
                         !gpu.composePso || gpu.composeFormat != format;
    if (rebuild && !Dx12MenuGpuIdle(render, completed)) return -1;

    Dx12MenuContextScope scope;
    const bool init = !render.context || !gpu.srvHeap;
    UiGateBusyGuard menuWarmup(init || rebuild);
    if (init) {
        const HRESULT removed = dev->GetDeviceRemovedReason();
        if (FAILED(removed)) { FailDx12Menu(render, "initialize device", removed); return -1; }
        IMGUI_CHECKVERSION();
        render.context = ImGui::CreateContext();
        ImGui::SetCurrentContext(render.context);
        if (!InitMenuGpu(gpu, dev, kDx12MenuFrames)) {
            FailDx12Menu(render, "initialize renderer", E_FAIL);
            render.broken = true;
            return -1;
        }
        ImGui::StyleColorsDark();
        render.baseStyle = ImGui::GetStyle();
        Log("DX12 menu: %s backbuffer renderer ready", &render == &g_dx12BMenu ? "DComp" : "game Present");
    } else {
        ImGui::SetCurrentContext(render.context);
    }
    if (rebuild) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
        const auto required = D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_BLENDABLE;
        if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            (support.Support1 & required) != required ||
            !EnsureImguiOffscreenTarget(gpu, dev, static_cast<UINT>(desc.Width), desc.Height) ||
            !EnsureImguiComposePso(gpu, dev, format)) {
            FailDx12Menu(render, "prepare backbuffer format", E_FAIL);
            return -1;
        }
    }
    if (!DrawDx12MenuFrame(render, cl, rt, window, outputState, hdrMode))
        return render.broken ? kDiscardMenuCommands : -1;
    render.nextSlot = (slot + 1) % kDx12MenuFrames;
    return static_cast<int>(slot);
}

static int DrawDx12BformMenu(ID3D12GraphicsCommandList* cl, ID3D12Resource* buffer, UINT64 completed) {
    if (!g_menuOpen.load(std::memory_order_acquire) || !InterlockedCompareExchange(&g_overlayApplied, 0, 0)) return -1;
    std::unique_lock lock(g_dx12MenuMutex, std::try_to_lock);
    if (!lock || !g_menuOpen.load(std::memory_order_acquire) || !InterlockedCompareExchange(&g_overlayApplied, 0, 0)) return -1;
    return RecordDx12Menu(g_dx12BMenu, g_worker.dev.Get(), g_bpFe.Get(), completed, cl, buffer, g_gameHwnd,
                         D3D12_RESOURCE_STATE_COMMON, g_bOutHdrMode.load(std::memory_order_relaxed));
}

static void SignalDx12BformMenu(int slot, UINT64 fenceValue) {
    std::lock_guard lock(g_dx12MenuMutex);
    g_dx12BMenu.submitted[slot] = fenceValue;
    if (fenceValue == UINT64_MAX) {
        g_dx12BMenu.broken = true;
        g_dx12BMenu.unfencedSubmission = true;
    }
}

bool AmdNrWantsGameMenu() {
    return g_menuOpen.load(std::memory_order_acquire) && !InterlockedCompareExchange(&g_overlayApplied, 0, 0);
}

bool AmdNrSubmitGameMenu(ID3D12CommandQueue* queue, ID3D12Resource* backbuffer, HWND window, int hdrMode) {
    if (!queue || !backbuffer || !AmdNrWantsGameMenu() || !window || window != ResolveGameHwnd() ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return false;
    std::unique_lock lock(g_dx12MenuMutex, std::try_to_lock);
    if (!lock || !AmdNrWantsGameMenu()) return false;

    auto& menu = g_dx12GameMenu;
    auto& render = menu.renderer;
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    if (!MenuSameObject(queue, menu.queue.Get())) {
        if (!RetireDx12Menu(render)) return false;
        menu.queue.Reset();
        menu.fenceValue = 0;
        if (const HRESULT hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(menu.fence.ReleaseAndGetAddressOf())); FAILED(hr)) {
            FailDx12Menu(render, "create game Present fence", hr);
            return false;
        }
        for (unsigned i = 0; i < kDx12MenuFrames; ++i) {
            HRESULT hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(menu.allocators[i].ReleaseAndGetAddressOf()));
            if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, menu.allocators[i].Get(),
                                                           nullptr, IID_PPV_ARGS(menu.lists[i].ReleaseAndGetAddressOf()));
            if (SUCCEEDED(hr)) hr = menu.lists[i]->Close();
            if (FAILED(hr)) { FailDx12Menu(render, "create game Present commands", hr); return false; }
        }
        menu.queue = queue;
    }

    const UINT64 completed = menu.fence->GetCompletedValue();
    if (render.broken || completed == UINT64_MAX) {
        FailDx12Menu(render, "game Present fence", dev->GetDeviceRemovedReason());
        return false;
    }
    const unsigned slot = render.nextSlot;
    if (render.submitted[slot] > completed) return false;
    auto* cl = menu.lists[slot].Get();
    HRESULT hr = menu.allocators[slot]->Reset();
    if (SUCCEEDED(hr)) hr = cl->Reset(menu.allocators[slot].Get(), nullptr);
    if (FAILED(hr)) { FailDx12Menu(render, "reset game Present commands", hr); return false; }
    const int recorded = RecordDx12Menu(render, dev.Get(), menu.fence.Get(), completed, cl, backbuffer, window,
                                       D3D12_RESOURCE_STATE_PRESENT, hdrMode);
    hr = cl->Close();
    if (FAILED(hr)) { FailDx12Menu(render, "close game Present commands", hr); return false; }
    if (recorded < 0) return false;
    ID3D12CommandList* lists[] = {cl};
    queue->ExecuteCommandLists(1, lists);
    hr = queue->Signal(menu.fence.Get(), ++menu.fenceValue);
    if (FAILED(hr)) {
        render.broken = true;
        render.unfencedSubmission = true;
        FailDx12Menu(render, "signal game Present commands", hr);
        return false;
    }
    render.submitted[recorded] = menu.fenceValue;
    g_dx12MenuFrameTick.store(GetTickCount64(), std::memory_order_relaxed);
    return true;
}

void AmdNrDrawHudOnPresent(ID3D12GraphicsCommandList* cl, ID3D12Resource* backbuffer) {
    if (!cl || !backbuffer || !g_dev) return;
    if (InterlockedCompareExchange(&g_overlayApplied, 0, 0)) return;
    if (g_nrOn && !g_firstWarmupDone.load(std::memory_order_acquire))
        BformUpdateWarmupProgress(false, false);
    if (!BformShouldDrawHud()) return;
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(backbuffer->GetDevice(IID_PPV_ARGS(&dev))) && MenuSameObject(dev.Get(), g_dev.Get()))
        DrawDx12DispatchHud(cl, backbuffer, D3D12_RESOURCE_STATE_PRESENT, g_rrActive);
}
#endif

static DWORD WINAPI HotkeyThread(LPVOID) {
    PBZ_MARK("plugin.ready 1.2.1 DX12");
    bool p10 = false;
    // ★ 默认开启 UI 自动直通（mode=2 · 800ms 判定阈值 · 300ms 冷却）；若存在 xess_proxy.uigate.txt 则按文件覆盖。
    //   打开 UI（或冻结停帧）时立即卸载 B 覆盖层并走游戏原生画面直通；关闭 UI 恢复出画后重新挂载 NR 覆盖层。
    NrStartFromFile();
    int mode = 2; LONGLONG thrMs = kDefaultUiGateOpenThrMs; long coolMs = 300;
    {
        std::string cp = ModuleDir() + "xess_proxy.uigate.txt";
        FILE* cf = nullptr; char cb[64] = { 0 };
        if (fopen_s(&cf, cp.c_str(), "r") == 0 && cf) {
            if (fgets(cb, sizeof(cb), cf)) {
                int mv = 0; long tv = 0, cv = 0;
                if (sscanf_s(cb, "%d %ld %ld", &mv, &tv, &cv) >= 1) {
                    mode = (mv == 1 || mv == 2) ? mv : 0;
                    if (tv >= 50 && tv <= 5000) thrMs = tv;
                    if (cv >= 0 && cv <= 10000) coolMs = cv;
                }
            }
            fclose(cf);
        }
    }
    InterlockedExchange(&g_uiResumeCoolMs, (LONG)coolMs);
    InterlockedExchange(&g_g0Mode, (mode == 1) ? 1L : 0L);
    InterlockedExchange(&g_g0ModeShared, (mode == 1) ? 1L : 0L);
    if (mode == 1) InterlockedExchange64(&g_g0ThrMsShared, thrMs);   // mode≠1 保持 0，入口跳过 gap 判断
    InterlockedExchange64(&g_g0ThrMs, (mode == 1) ? thrMs : 0);
    UiGateInit((LONG)mode, (LONG)thrMs);   // ★ v4 P21：特性开关 + 初始状态（mode=2 时 RUNNING）
    EnsureStartupSavedParamsLoaded();
    int prevMenuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
    int prevNrVk   = g_hotkeys.nrVk.load(std::memory_order_relaxed);
    int prevHudVk  = g_hotkeys.hudVk.load(std::memory_order_relaxed);
    int prevHudDetVk = g_hotkeys.hudDetailVk.load(std::memory_order_relaxed);
    int prevXefgVk = g_hotkeys.xefgVk.load(std::memory_order_relaxed);
    int prevLayerVk[kMaxNrStackLayers]{};
    bool pLayer[kMaxNrStackLayers]{};
    for (int i = 0; i < kMaxNrStackLayers; ++i)
        prevLayerVk[i] = NrMultiLayer::g_chain.toggleVk[i].load(std::memory_order_relaxed);
    bool pDel = false;
    bool pHud = false;
    bool pHudDet = false;
    bool pXefg = false;
    bool previousPlus = false;
    ULONGLONG captureStarted = 0;
#ifndef TWO_RADEON_NR_VULKAN_WORKER
    HWND menuWindow = nullptr;
    ULONGLONG menuOpenedAt = 0;
    const auto releaseMenuInput = [&] {
        if (!menuWindow) return;
        NrMenuInputHook::OnMenuClosed(menuWindow);
        RestoreCursorClipAfterMenuClose(menuWindow);
        menuWindow = nullptr;
    };
#endif
    while (true) {
        UiGateTick();   // ★ v4 P21：心跳主循环（UI 打开 → STOPPING → 排空 → STOPPED → 关闭 → STARTING；含 P22 热更新）
        // ★ 2077 每帧都会 ClipCursor 把光标锁回画面中心：菜单开着时必须每 tick 清一次，
        //   否则鼠标动不了（只在打开瞬间清一次没用）；用 RawClipCursor 避免覆盖已保存的游戏裁剪框
#ifndef TWO_RADEON_NR_VULKAN_WORKER
        if (g_menuOpen && menuWindow) {
            const HWND foreground = GetForegroundWindow();
            const auto lastFrame = g_dx12MenuFrameTick.load(std::memory_order_relaxed);
            const auto activeSince = std::max(lastFrame, menuOpenedAt);
            if (foreground != menuWindow || GetTickCount64() - activeSince >= 3000) {
                if (foreground == menuWindow) Log("DX12 menu: closed after no visible menu frame");
                g_menuOpen = false;
            }
        }
#endif
        if (g_menuOpen) { RawClipCursor(nullptr); }
        else {
#ifndef TWO_RADEON_NR_VULKAN_WORKER
            releaseMenuInput();
#endif
            g_hotkeys.CancelCapture();
        }

        const bool captureBusy = g_hotkeys.IsCaptureBusy();
        const int menuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
        const int nrVk   = g_hotkeys.nrVk.load(std::memory_order_relaxed);
        const int hudVk  = g_hotkeys.hudVk.load(std::memory_order_relaxed);
        const int hudDetVk = g_hotkeys.hudDetailVk.load(std::memory_order_relaxed);
        const int xefgVk = g_hotkeys.xefgVk.load(std::memory_order_relaxed);

        const bool dXefg = (xefgVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(xefgVk) & 0x8000) != 0);
        if (captureBusy || xefgVk != prevXefgVk) {
            pXefg = dXefg;
        } else if (dXefg && !pXefg) {
            BformToggleXeFgHotkey(xefgVk);
        }
        pXefg = dXefg;
        prevXefgVk = xefgVk;

        for (int li = 0; li < kMaxNrStackLayers; ++li) {
            const int lvk = NrMultiLayer::g_chain.toggleVk[li].load(std::memory_order_relaxed);
            const bool dl = (lvk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(lvk) & 0x8000) != 0);
            if (captureBusy || lvk != prevLayerVk[li]) {
                pLayer[li] = dl;
            } else if (dl && !pLayer[li]) {
                const bool nextFlip = !NrMultiLayer::g_chain.flipped[li].load(std::memory_order_relaxed);
                NrMultiLayer::g_chain.flipped[li].store(nextFlip, std::memory_order_relaxed);
                Log("*** %s: 第 %d 层 NR 运行时翻转 (%s) ***", TwoRadeonNrKeyName(lvk).c_str(), li + 1,
                    nextFlip ? "已翻转" : "恢复原状");
            }
            pLayer[li] = dl;
            prevLayerVk[li] = lvk;
        }

        const bool dHud = (hudVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(hudVk) & 0x8000) != 0);
        if (captureBusy || hudVk != prevHudVk) {
            pHud = dHud;
        } else if (dHud && !pHud) {
            const bool next = !g_hudOn.load(std::memory_order_relaxed);
            g_hudOn.store(next, std::memory_order_relaxed);
            Log("*** %s: 角落帧率浮层 %s ***", TwoRadeonNrKeyName(hudVk).c_str(), next ? "开" : "关");
        }
        pHud = dHud;
        prevHudVk = hudVk;

        const bool dHudDet = (hudDetVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(hudDetVk) & 0x8000) != 0);
        if (captureBusy || hudDetVk != prevHudDetVk) {
            pHudDet = dHudDet;
        } else if (dHudDet && !pHudDet) {
            const bool next = !g_hudDetail.load(std::memory_order_relaxed);
            g_hudDetail.store(next, std::memory_order_relaxed);
            Log("*** %s: 角落浮层切换为 %s ***", TwoRadeonNrKeyName(hudDetVk).c_str(), next ? "详细模式" : "精简模式");
        }
        pHudDet = dHudDet;
        prevHudDetVk = hudDetVk;

        const bool dDel = (menuVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(menuVk) & 0x8000) != 0);
        if (captureBusy || menuVk != prevMenuVk) {
            pDel = dDel;
        } else if (dDel && !pDel) {
            const bool nextOpen = !g_menuOpen;
#ifndef TWO_RADEON_NR_VULKAN_WORKER
            if (nextOpen) {
                const HWND window = ResolveGameHwnd();
                if (window && window == GetForegroundWindow()) {
                    EnsureWndHook();
                    SaveCursorClipBeforeMenuOpen();
                    NrMenuInputHook::OnMenuOpened(window);
                    g_vkMenuWheel.store(0, std::memory_order_relaxed);
                    menuWindow = window;
                    menuOpenedAt = GetTickCount64();
                    g_menuOpen = true;
                    Log("*** %s: 参数菜单 开 ***", TwoRadeonNrKeyName(menuVk).c_str());
                }
            } else {
                g_menuOpen = false;
                releaseMenuInput();
                Log("*** %s: 参数菜单 关 ***", TwoRadeonNrKeyName(menuVk).c_str());
            }
#else
            if (nextOpen) {
                EnsureWndHook();
                SaveCursorClipBeforeMenuOpen();
                NrMenuInputHook::OnMenuOpened(g_gameHwnd);
                g_vkMenuWheel.store(0, std::memory_order_relaxed);
                g_menuOpen = true;
                // 打开瞬间把光标搬到游戏窗口中心一次（之后交给系统，菜单就能拖）
                static bool centered = false;
                if (!centered && g_gameHwnd) {
                    RECT cr{}; GetClientRect(g_gameHwnd, &cr);
                    POINT c{ (cr.right - cr.left) / 2, (cr.bottom - cr.top) / 2 };
                    ClientToScreen(g_gameHwnd, &c);
                    NrMenuInputHook::RawSetCursorPos(c.x, c.y);
                    centered = true;
                }
            }
            else {
                g_menuOpen = false;
                NrMenuInputHook::OnMenuClosed(g_gameHwnd);
                RestoreCursorClipAfterMenuClose(g_gameHwnd);
            }
            Log("*** %s: 参数菜单 %s ***", TwoRadeonNrKeyName(menuVk).c_str(), g_menuOpen ? "开" : "关");
#endif
        }
        pDel = dDel;
        prevMenuVk = menuVk;

        static bool pF9 = false;
        bool dF9 = (NrMenuInputHook::RawGetAsyncKeyState(VK_F9) & 0x8000) != 0;
        F9Id::Tick(dF9 && !pF9);
        pF9 = dF9;

        const bool plus = NrInputCapture::PlusDown((NrMenuInputHook::RawGetAsyncKeyState(VK_ADD) & 0x8000) != 0,
            (NrMenuInputHook::RawGetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0, (NrMenuInputHook::RawGetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        const auto captureNow = GetTickCount64();
        if (captureStarted && captureNow - captureStarted >= NrInputCapture::kDurationMs) {
            Log("NR-CAPTURE: 10-second window ended");
            captureStarted = 0;
        }
        if (plus && !previousPlus && !captureBusy) {
            DWORD foregroundPid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &foregroundPid);
            if (foregroundPid == GetCurrentProcessId() && g_inputCaptureWindow.Start(captureNow)) {
                captureStarted = captureNow;
                Log("NR-CAPTURE: + started 10 seconds, outputs in dlssnr-amd-capture");
            }
        }
        previousPlus = plus;

        const bool d10 = (nrVk > 0) && ((NrMenuInputHook::RawGetAsyncKeyState(nrVk) & 0x8000) != 0);
        // ★ v4 P23：开关 NR 走模式矩阵（特性未启用时内部退回旧行为：只切 g_nrOn）
        if (captureBusy || nrVk != prevNrVk) {
            p10 = d10;
        } else if (d10 && !p10) { UiGateHotkeyToggle(); }
        p10 = d10;
        prevNrVk = nrVk;
        static bool p6 = false;
        bool d6 = (NrMenuInputHook::RawGetAsyncKeyState(VK_F6) & 0x8000) != 0;
        if (d6 && !p6) {   // ★ HOTDIAG：仅切换时写一行（带 HOTDIAG 前缀，便于 grep）；F7 跑马灯逻辑不动
            LONG hon = (g_hotDiagOn == 0) ? 1 : 0;
            InterlockedExchange(&g_hotDiagOn, hon);
            Log("HOTDIAG *** F6: 热诊断 %s ***", hon ? "开" : "关");
        }
        p6 = d6;
        static bool p4 = false;
        bool d4 = false;   // 已停用（改在菜单里调）：VK_F4
        if (d4 && !p4) {
            static int m4 = 0; m4 = (m4 + 1) % 4;
            const float v[4] = { 0.0f, 1.0f, 2.0f, 6.0f };
            g_mvConf = v[m4]; g_mvConfIdx = m4;
            Log("*** F4[%d]: MV 置信衰减 %.1f ***", m4, g_mvConf);
        }
        static bool p2 = false;
        bool d2 = false;   // 已停用（改在菜单里调）：VK_F2
        if (d2 && !p2) {
            static int m2 = 0; m2 = (m2 + 1) % 5;
            const float v[5] = { 0.0f, 2.0f, 6.0f, 15.0f, 40.0f };
            g_gateK = v[m2]; g_gateIdx = m2;
            Log("*** F2[%d]: 逐像素门限 %.1f（0=关）***", m2, g_gateK);
        }
        p2 = d2;
        p4 = d4;
        if (BtIsEnabled()) {   // ★ D1-D5 增强：设备/围栏只读采样（最多 1 次/秒；只调 Get*，不 Signal/Wait/Execute/Reset）
            static ULONGLONG lastFs = 0;
            const ULONGLONG nowFs = GetTickCount64();
            if ((nowFs - lastFs) >= 1000) {
                lastFs = nowFs;
                static bool sessDevDone = false;
                if (!sessDevDone && g_dev && g_worker.dev && g_worker.fe) {
                    sessDevDone = true;
                    const LUID gl = g_dev->GetAdapterLuid();
                    const LUID wl = g_worker.dev->GetAdapterLuid();
                    char wdev[16]; wdev[0] = 0;
                    if (g_workerDevId) _snprintf_s(wdev, sizeof(wdev), _TRUNCATE, "0x%04X", g_workerDevId);
                    else               _snprintf_s(wdev, sizeof(wdev), _TRUNCATE, "-1");
                    BtTrace("SESSION_DEVICE", g_frame, "init",
                            "game_luid=0x%08lX%08lX game_devid=-1 worker_luid=0x%08lX%08lX worker_devid=%s game_fence=0x%llx game_fence_side=g worker_fence=0x%llx worker_fence_side=w",
                            (unsigned long)gl.HighPart, (unsigned long)gl.LowPart,
                            (unsigned long)wl.HighPart, (unsigned long)wl.LowPart, wdev,
                            BtPtr(g_xqFe.Get()), BtPtr(g_worker.fe.Get()));
                }
                if (g_worker.fe) {
                    const UINT64 wc = g_worker.fe->GetCompletedValue();
                    const UINT64 gc = g_xqFe ? g_xqFe->GetCompletedValue() : 0ull;
                    const long wr = g_worker.dev ? (long)g_worker.dev->GetDeviceRemovedReason() : -1L;
                    const long gr = g_dev ? (long)g_dev->GetDeviceRemovedReason() : -1L;
                    BtTrace("FENCE_SAMPLE", g_frame, "fence",
                            "worker_completed=%llu worker_removed_reason=0x%08lX game_completed=%llu game_removed_reason=0x%08lX worker_fence=0x%llx worker_fence_valid=%d game_fence=0x%llx game_fence_valid=%d",
                            (unsigned long long)wc, (unsigned long)wr,
                            (unsigned long long)gc, (unsigned long)gr,
                            BtPtr(g_worker.fe.Get()), (wc == UINT64_MAX) ? 0 : 1,
                            BtPtr(g_xqFe.Get()), (g_xqFe && gc != UINT64_MAX) ? 1 : 0);
                }
            }
        }
        if (BtIsEnabled()) {   // ★ G0 探针：UIGate 只观察（mode==1 才执行；不 Signal/Wait/Execute，不碰覆盖层/g_bformOn/发布/状态）
            static ULONGLONG lastSec = 0;
            static bool      inGap = false;
            static ULONGLONG gapStartTick = 0;   // 打 open 时记下的 tick（恢复调用写入的 lastTick）
            static ULONGLONG lastHold = 0;
            static LONGLONG  seenGapCount = 0;   // 上次看到的生产侧空档计数
            const ULONGLONG now = GetTickCount64();
            if (InterlockedCompareExchange(&g_uiModeCfg, 0, 0) == 1) {   // mode≠1：不做任何 G0 计算、不打 UIGATE 日志（v4：改读热更新后的值）
                const LONGLONG gapCount = InterlockedCompareExchange64(&g_g0GapCount, 0, 0);
                if (gapCount != seenGapCount) {   // 生产侧已精确算出空档结束
                    const LONGLONG grown = gapCount - seenGapCount;   // >1 = 两次采样间发生多次大空档
                    const LONGLONG lastMs = InterlockedCompareExchange64(&g_g0GapLastMs, 0, 0);
                    const LONGLONG endTick = InterlockedCompareExchange64(&g_g0GapEndTick, 0, 0);
                    BtTrace("UIGATE-OBS", g_frame, "g0",
                            "event=end total_gap_ms=%lld end_tick=%lld gaps=%lld",
                            lastMs, endTick, grown);
                    inGap = false;
                    seenGapCount = gapCount;
                }
                const LONGLONG lastTick = InterlockedCompareExchange64(&g_g0LastTick, 0, 0);
                const LONGLONG seq = InterlockedCompareExchange64(&g_g0Seq, 0, 0);
                LONGLONG gap = lastTick ? ((LONGLONG)now - lastTick) : 0;
                if (gap < 0) gap = 0;   // 时间戳倒退按 0 处理，不打 open
                if (lastTick) {
                    if (!inGap && gap >= thrMs) {   // 从 <threshold 跨到 >=threshold（观察，误差 ≤ 一个 40ms 轮询）
                        inGap = true; gapStartTick = (ULONGLONG)lastTick; lastHold = now;
                        BtTrace("UIGATE-OBS", g_frame, "g0",
                                "event=open gap_ms=%lld seq=%lld thr=%lld", gap, seq, thrMs);
                    } else if (inGap && (now - lastHold) >= 250) {   // 空档内每 250 ms
                        lastHold = now;
                        BtTrace("UIGATE-OBS", g_frame, "g0", "event=hold gap_ms=%lld", gap);
                    }
                }
                if ((now - lastSec) >= 1000) {   // 每 1 秒汇总
                    lastSec = now;
                    const LONGLONG disp = InterlockedExchange64(&g_g0Count, 0);
                    const LONGLONG maxiv = InterlockedExchange64(&g_g0MaxIv, 0);
                    const LONGLONG en = InterlockedExchange64(&g_g0EarlyNull, 0);
                    const LONGLONG eo = InterlockedExchange64(&g_g0EarlyOff, 0);
                    const LONGLONG ps = InterlockedExchange64(&g_g0Pass, 0);
                    BtTrace("UIGATE-SEC", g_frame, "g0",
                            "disp=%lld maxiv_ms=%lld early_null=%lld early_off=%lld pass=%lld bform=%d",
                            disp, maxiv, en, eo, ps, (int)g_bformOn);
                }
            }
        }
        DiagLogPollConfig();
        if (BtIsEnabled()) {
            BtFlush(BTRACE1_FLUSH_BATCH);
            FlushBtLogBatch();
        }
        Sleep(40);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID lpvReserved) {
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = mod;
        DisableThreadLibraryCalls(mod);
        SetEnvironmentVariableW(L"DLSS5_MULTI_PASS", L"1");
    }
    return TRUE;
#endif
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = mod;
        DisableThreadLibraryCalls(mod);
        {
            char exe[MAX_PATH] = { 0 };
            if (GetModuleFileNameA(nullptr, exe, MAX_PATH)) {
                const char* s = strrchr(exe, '\\');
                const char* b = s ? (s + 1) : exe;
                if (_stricmp(b, "REDEngineErrorReporter.exe") == 0 || _stricmp(b, "CrashReporter.exe") == 0) {
                    g_disabled = true;
                    return TRUE;
                }
            }
        }
        if constexpr (kBTraceEnabled) {
            BtSetEmit(StageBtLogLine);
            BtSetEnabled(&g_diagLogOn);
        }
        DiagLogInit();
        Log("libxess proxy v9（方案 B：槽位队列 + 延迟呈现）attached");
        Log("D0-OBS: MV probe active (build 2077-BUI-G0OBS-v1-D0)");
        if (BtIsEnabled()) {
            BtSession("2077-BUI-G0OBS-v1", 2, "3C1A78FB8944E240D0F666CA2C74A30D33DE6F57970DE215B56C6321DAD1A1F", "fence-r5");
            FlushBtLogBatch();
        }
        // 模型倍率必须在最早期设好：运行时在建会话时读取并缓存，晚于它初始化再设无效
        // （所以只在 worker 里设是不够的）。这里只碰进程环境块，不做文件 I/O、不调 LoadLibrary。
        SetEnvironmentVariableW(L"DLSS5_MULTI_PASS", L"1");   // 1 = Original 71-block；0.5 = Small
        Log("early: 已设 DLSS5_MULTI_PASS=1（请求 Original 71-block）");
        {
            std::string off = ModuleDir() + "xess_proxy_off.txt";
            if (GetFileAttributesA(off.c_str()) != INVALID_FILE_ATTRIBUTES) {
                g_disabled = true;
                Log("检测到 xess_proxy_off.txt：不接管");
            }
        }
        CreateThread(nullptr, 0, HotkeyThread, nullptr, 0, nullptr);
        Log("转发就绪");
    }
    return TRUE;
}

#ifdef TWO_RADEON_NR_VULKAN_WORKER
#include "vulkan/vulkan_menu.inl"
#include "vulkan/vulkan_b_worker.inl"
#include "dx11/dx11_worker.inl"
#endif
