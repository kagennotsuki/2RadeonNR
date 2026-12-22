// CameraFilters - renderer performance statistics shared with the menus.
//
// The renderers publish one coherent snapshot per frame: active API, render
// path, shader variant, pass/copy counts, GPU timestamps per stage, CPU submit
// time and allocated VRAM. Both the standalone ImGui window and the
// OptiScaler plugin tab read it for the performance monitor panel.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace cfx {
namespace perf {

struct Snapshot {
    int api = 0; // cfx::RenderApi
    int width = 0;
    int height = 0;
    char renderPath[48] = {};
    char shaderVariant[24] = {};
    int shaderPasses = 0;
    int fullscreenCopies = 0;
    bool filterActive = false;
    bool histogramOnly = false;
    bool timingEnabled = false;
    bool timingAvailable = false;
    bool gpuReadbackAsync = false;
    char histogramMode[48] = {};
    float gpuTotalMs = 0.0f;
    float gpuGradeMs = 0.0f;
    float gpuBloomMs = 0.0f;
    float gpuCompositeMs = 0.0f;
    float gpuExtraMs = 0.0f;
    float cpuSubmitMs = 0.0f;
    uint64_t vramBytes = 0;
    int frameGenActive = 0;
    int frameGenMode = 0;
    bool budgetActive = false;
    int budgetStep = 0;
    int budgetMode = 0;
    bool lightweightVariant = false;
};

Snapshot Get();

// Per-frame state published by the renderer.
void SetFrame(int api, int width, int height, const char* renderPath, const char* shaderVariant, int shaderPasses,
              int fullscreenCopies, bool filterActive, bool histogramOnly, bool timingEnabled, bool timingAvailable);
void SetHistogramMode(const char* mode, bool gpuReadbackAsync);
void SetGpuStages(float totalMs, float gradeMs, float bloomMs, float compositeMs, float extraMs);
void SetCpuSubmitMs(float ms);
void SetVramBytes(uint64_t bytes);
void SetFrameGen(int mode, bool active);
void SetBudget(bool active, int mode, int step);

} // namespace perf
} // namespace cfx
