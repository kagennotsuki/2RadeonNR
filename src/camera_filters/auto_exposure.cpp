// CameraFilters - histogram-driven auto exposure and GPU budget state.
//
// Kept in its own translation unit so the shader/CB builder can call
// AutoExposureGain() without pulling in the whole menu implementation.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "filter.h"

namespace cfx {
namespace filter {
namespace {

std::atomic<float> g_targetLog{ 0.0f };
std::atomic<float> g_currentLog{ 0.0f };
std::atomic<float> g_gpuTimingMs{ 0.0f };
std::atomic<bool> g_gpuTimingSupported{ false };
std::atomic<long long> g_lastExposureQpc{ 0 };
std::atomic<long long> g_qpcFreq{ 0 };

// GPU budget hysteresis state.
std::atomic<int> g_budgetStep{ 0 };
std::atomic<int> g_budgetMode{ -1 };
std::atomic<int> g_budgetCooldown{ 0 };
std::atomic<int> g_budgetOver{ 0 };
std::atomic<int> g_budgetUnder{ 0 };

long long QueryQpc()
{
    LARGE_INTEGER li = {};
    QueryPerformanceCounter(&li);
    return static_cast<long long>(li.QuadPart);
}

long long QpcFrequency()
{
    long long f = g_qpcFreq.load(std::memory_order_relaxed);
    if (f <= 0) {
        LARGE_INTEGER li = {};
        QueryPerformanceFrequency(&li);
        f = li.QuadPart > 0 ? static_cast<long long>(li.QuadPart) : 1;
        g_qpcFreq.store(f, std::memory_order_relaxed);
    }
    return f;
}

// Dark adaptation (brightening the image) is intentionally a little slower
// than bright adaptation (dropping the gain), roughly like human vision.
constexpr float kTauGainUp = 0.80f;   // target > current: image was too dark
constexpr float kTauGainDown = 0.25f; // target < current: image was too bright

} // namespace

void SubmitAutoExposure(float averageLog2, float target, float strength)
{
    const float safeTarget = target > 0.001f ? target : 0.18f;
    float delta = std::log2(safeTarget) - averageLog2;
    delta = std::max(-2.5f, std::min(2.5f, delta));
    delta *= std::max(0.0f, std::min(1.0f, strength));
    g_targetLog.store(delta, std::memory_order_relaxed);
}

void AutoExposureAdvance(float dtSeconds)
{
    const float target = g_targetLog.load(std::memory_order_relaxed);
    float current = g_currentLog.load(std::memory_order_relaxed);
    float diff = target - current;
    if (std::fabs(diff) < 0.03f)
        diff = 0.0f;
    if (dtSeconds <= 0.0f || !std::isfinite(dtSeconds))
        return;
    const float dt = std::max(0.001f, std::min(0.25f, dtSeconds));
    const float tau = diff > 0.0f ? kTauGainUp : kTauGainDown;
    const float alpha = 1.0f - std::exp(-dt / tau);
    current += diff * alpha;
    current = std::max(-2.5f, std::min(2.5f, current));
    g_currentLog.store(current, std::memory_order_relaxed);
}

float AutoExposureGain()
{
    const float target = g_targetLog.load(std::memory_order_relaxed);
    float current = g_currentLog.load(std::memory_order_relaxed);
    const long long now = QueryQpc();
    const long long prev = g_lastExposureQpc.exchange(now, std::memory_order_relaxed);
    if (prev > 0) {
        const float dt = static_cast<float>(now - prev) / static_cast<float>(QpcFrequency());
        if (dt >= 0.0005f) {
            // In-frame: advance directly (do not exchange twice).
            if (std::fabs(target - current) >= 0.03f) {
                const float cdt = std::max(0.001f, std::min(0.25f, dt));
                const float tau = target > current ? kTauGainUp : kTauGainDown;
                current += (target - current) * (1.0f - std::exp(-cdt / tau));
                current = std::max(-2.5f, std::min(2.5f, current));
                g_currentLog.store(current, std::memory_order_relaxed);
            }
        }
    }
    return std::exp2(current);
}

void ResetAutoExposure()
{
    g_targetLog.store(0.0f, std::memory_order_relaxed);
    g_currentLog.store(0.0f, std::memory_order_relaxed);
    g_lastExposureQpc.store(0, std::memory_order_relaxed);

}

void SetGpuTimingMs(float ms)
{
    g_gpuTimingMs.store(ms, std::memory_order_relaxed);
}

float GpuTimingMs()
{
    return g_gpuTimingMs.load(std::memory_order_relaxed);
}

void SetGpuTimingSupported(bool supported)
{
    g_gpuTimingSupported.store(supported, std::memory_order_relaxed);
}

bool GpuTimingSupported()
{
    return g_gpuTimingSupported.load(std::memory_order_relaxed);
}

float GpuBudgetMs(int mode)
{
    switch (mode) {
    case 1:
        return 0.2f; // esports
    case 2:
        return 0.5f; // performance
    case 3:
        return 1.0f; // balanced
    case 4:
        return 2.0f; // quality
    default:
        return 0.0f; // off / unlimited
    }
}

void ResetGpuBudgetState()
{
    g_budgetStep.store(0, std::memory_order_relaxed);
    g_budgetMode.store(-1, std::memory_order_relaxed);
    g_budgetCooldown.store(0, std::memory_order_relaxed);
    g_budgetOver.store(0, std::memory_order_relaxed);
    g_budgetUnder.store(0, std::memory_order_relaxed);
}

int GpuBudgetStep(int mode, bool timingSupported)
{
    constexpr int kMaxStep = 5;
    if (mode <= 0 || mode >= 5 || !timingSupported) {
        g_budgetStep.store(0, std::memory_order_relaxed);
        g_budgetMode.store(-1, std::memory_order_relaxed);
        g_budgetCooldown.store(0, std::memory_order_relaxed);
        g_budgetOver.store(0, std::memory_order_relaxed);
        g_budgetUnder.store(0, std::memory_order_relaxed);
        return 0;
    }
    if (g_budgetMode.exchange(mode, std::memory_order_relaxed) != mode) {
        g_budgetStep.store(0, std::memory_order_relaxed);
        g_budgetCooldown.store(0, std::memory_order_relaxed);
        g_budgetOver.store(0, std::memory_order_relaxed);
        g_budgetUnder.store(0, std::memory_order_relaxed);
        return 0;
    }
    int cur = g_budgetStep.load(std::memory_order_relaxed);
    int cooldown = g_budgetCooldown.load(std::memory_order_relaxed);
    if (cooldown > 0) {
        g_budgetCooldown.store(cooldown - 1, std::memory_order_relaxed);
        return cur;
    }
    const float ms = GpuTimingMs();
    const float budget = GpuBudgetMs(mode);
    if (!(ms > 0.0f) || !std::isfinite(ms) || budget <= 0.0f) {
        g_budgetOver.store(0, std::memory_order_relaxed);
        g_budgetUnder.store(0, std::memory_order_relaxed);
        return cur;
    }
    if (ms > budget) {
        const int over = g_budgetOver.load(std::memory_order_relaxed) + 1;
        g_budgetUnder.store(0, std::memory_order_relaxed);
        if (over >= 2 && cur < kMaxStep) {
            ++cur;
            g_budgetStep.store(cur, std::memory_order_relaxed);
            g_budgetOver.store(0, std::memory_order_relaxed);
            g_budgetCooldown.store(60, std::memory_order_relaxed); // ~1 s at 60 fps
            return cur;
        }
        g_budgetOver.store(over, std::memory_order_relaxed);
    } else if (ms < budget * 0.7f) {
        const int under = g_budgetUnder.load(std::memory_order_relaxed) + 1;
        g_budgetOver.store(0, std::memory_order_relaxed);
        if (under >= 240 && cur > 0) {
            --cur;
            g_budgetStep.store(cur, std::memory_order_relaxed);
            g_budgetUnder.store(0, std::memory_order_relaxed);
            g_budgetCooldown.store(120, std::memory_order_relaxed); // ~2 s at 60 fps
            return cur;
        }
        g_budgetUnder.store(under, std::memory_order_relaxed);
    } else {
        g_budgetOver.store(0, std::memory_order_relaxed);
        g_budgetUnder.store(0, std::memory_order_relaxed);
    }
    return cur;
}

unsigned LuminanceSampleIntervalMs(bool autoExposure)
{
    // Time based so 30, 60, 120 and 240 Hz displays (and frame generation) get
    // the same exposure response: ~6.7 Hz for eye adaptation, 4 Hz for the UI.
    return autoExposure ? 150u : 250u;
}

bool LuminanceSampleDue(unsigned long long nowMs, unsigned long long& lastMs, unsigned intervalMs)
{
    if (intervalMs == 0)
        return false;
    if (lastMs == 0 || nowMs < lastMs || nowMs - lastMs >= intervalMs) {
        lastMs = nowMs;
        return true;
    }
    return false;
}

int AdaptiveQualityTier(int requested, bool enabled)
{
    static std::atomic<int> g_tier{ 0 };
    static std::atomic<int> g_lastRequested{ 0 };
    static std::atomic<unsigned> g_cooldown{ 0 };
    const int want = std::max(0, std::min(3, requested));
    if (!enabled || want <= 1 || !GpuTimingSupported()) {
        g_tier.store(want, std::memory_order_relaxed);
        g_lastRequested.store(want, std::memory_order_relaxed);
        g_cooldown.store(0, std::memory_order_relaxed);
        return want;
    }
    int current = g_tier.load(std::memory_order_relaxed);
    if (g_lastRequested.exchange(want, std::memory_order_relaxed) != want || current == 0)
        current = want;
    unsigned cooldown = g_cooldown.load(std::memory_order_relaxed);
    if (cooldown > 0) {
        g_cooldown.store(cooldown - 1, std::memory_order_relaxed);
        current = std::min(current, want);
        g_tier.store(current, std::memory_order_relaxed);
        return current;
    }

    const float ms = GpuTimingMs();
    if (!(ms > 0.0f) || !std::isfinite(ms)) {
        // A disabled/unsupported/stale timer is not evidence that the GPU has
        // spare budget. Keep the requested tier and discard old timing state.
        current = want;
        g_tier.store(current, std::memory_order_relaxed);
        g_cooldown.store(0, std::memory_order_relaxed);
        return current;
    }
    if (ms > 4.0f && current > 1)
        --current;
    else if (ms < 1.5f && current < want)
        ++current;
    current = std::min(current, want);
    g_tier.store(current, std::memory_order_relaxed);
    g_cooldown.store(120, std::memory_order_relaxed); // ~2 s at 60 fps
    return current;
}

} // namespace filter
} // namespace cfx
