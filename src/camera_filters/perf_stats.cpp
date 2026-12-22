#include "perf_stats.h"

#include <cstdio>
#include <cstring>
#include <mutex>

namespace cfx {
namespace perf {
namespace {

std::mutex g_mutex;
Snapshot g_snap;

void CopyText(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0)
        return;
    if (!src)
        src = "";
    std::snprintf(dst, cap, "%s", src);
}

} // namespace

Snapshot Get()
{
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_snap;
}

void SetFrame(int api, int width, int height, const char* renderPath, const char* shaderVariant, int shaderPasses,
              int fullscreenCopies, bool filterActive, bool histogramOnly, bool timingEnabled,
              bool timingAvailable)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    g_snap.api = api;
    g_snap.width = width;
    g_snap.height = height;
    CopyText(g_snap.renderPath, sizeof(g_snap.renderPath), renderPath);
    CopyText(g_snap.shaderVariant, sizeof(g_snap.shaderVariant), shaderVariant);
    g_snap.shaderPasses = shaderPasses;
    g_snap.fullscreenCopies = fullscreenCopies;
    g_snap.filterActive = filterActive;
    g_snap.histogramOnly = histogramOnly;
    g_snap.timingEnabled = timingEnabled;
    g_snap.timingAvailable = timingAvailable;
    g_snap.lightweightVariant = shaderVariant && shaderVariant[0] && std::strcmp(shaderVariant, "Full") != 0;
}

void SetHistogramMode(const char* mode, bool gpuReadbackAsync)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    CopyText(g_snap.histogramMode, sizeof(g_snap.histogramMode), mode);
    g_snap.gpuReadbackAsync = gpuReadbackAsync;
}

void SetGpuStages(float totalMs, float gradeMs, float bloomMs, float compositeMs, float extraMs)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    g_snap.gpuTotalMs = totalMs > 0.0f ? totalMs : 0.0f;
    g_snap.gpuGradeMs = gradeMs > 0.0f ? gradeMs : 0.0f;
    g_snap.gpuBloomMs = bloomMs > 0.0f ? bloomMs : 0.0f;
    g_snap.gpuCompositeMs = compositeMs > 0.0f ? compositeMs : 0.0f;
    g_snap.gpuExtraMs = extraMs > 0.0f ? extraMs : 0.0f;
}

void SetCpuSubmitMs(float ms)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    g_snap.cpuSubmitMs = ms > 0.0f ? ms : 0.0f;
}

void SetVramBytes(uint64_t bytes)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    g_snap.vramBytes = bytes;
}

void SetFrameGen(int mode, bool active)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    g_snap.frameGenMode = mode;
    g_snap.frameGenActive = active ? 1 : 0;
}

void SetBudget(bool active, int mode, int step)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    g_snap.budgetActive = active;
    g_snap.budgetMode = mode;
    g_snap.budgetStep = step;
}

} // namespace perf
} // namespace cfx
