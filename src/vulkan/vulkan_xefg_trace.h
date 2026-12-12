#pragma once

#include <windows.h>
#include <TraceLoggingProvider.h>
#include <cstdint>

namespace VulkanXeFgTrace {

TRACELOGGING_DEFINE_PROVIDER(provider, "2RadeonNR-Vulkan-XeFG",
    (0xbdad998f, 0x39c2, 0x49a4, 0xa9, 0xdb, 0x5a, 0x45, 0x67, 0xeb, 0x05, 0xaa));

inline bool Enabled() {
    // TraceLoggingWrite uses level 5 unless an event overrides it.
    return TraceLoggingProviderEnabled(provider, 5, 1);
}

inline bool GpuTimingEnabled() {
    return TraceLoggingProviderEnabled(provider, 5, 2);
}

inline int64_t NowQpc() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

struct Batch {
    int64_t previous = -1;
    int64_t current = -1;
    uint64_t composeFence = 0;
};

inline void Stage(const char* stage, const Batch& batch, uint64_t fenceValue = 0,
                  uint32_t result = 0, uint32_t index = 0, const void* fence = nullptr) {
    TraceLoggingWrite(provider, "Stage", TraceLoggingKeyword(1), TraceLoggingInt64(NowQpc(), "event_qpc"),
        TraceLoggingString(stage, "stage"), TraceLoggingInt64(batch.previous, "previous_frame"),
        TraceLoggingInt64(batch.current, "current_frame"),
        TraceLoggingUInt64(batch.composeFence, "compose_fence"),
        TraceLoggingUInt64(fenceValue, "fence_value"), TraceLoggingPointer(fence, "fence"),
        TraceLoggingHexUInt32(result, "result"), TraceLoggingUInt32(index, "index"));
}

inline void Input(const Batch& batch, int64_t published, int64_t claimed, uint64_t producerFence) {
    LARGE_INTEGER frequency{};
    if (!Enabled()) return;
    QueryPerformanceFrequency(&frequency);
    TraceLoggingWrite(provider, "Input", TraceLoggingKeyword(1), TraceLoggingInt64(NowQpc(), "event_qpc"),
        TraceLoggingInt64(batch.current, "current_frame"),
        TraceLoggingInt64(published, "published_qpc"), TraceLoggingInt64(claimed, "claimed_qpc"),
        TraceLoggingInt64(frequency.QuadPart, "qpc_frequency"),
        TraceLoggingUInt64(producerFence, "producer_fence"));
}

inline void Pair(const Batch& batch, double previousArrival, double currentArrival,
                 double previousMoment, double currentMoment, double estimatedPeriod,
                 int multiplier, bool continuous) {
    TraceLoggingWrite(provider, "Pair", TraceLoggingKeyword(1), TraceLoggingInt64(NowQpc(), "event_qpc"),
        TraceLoggingInt64(batch.previous, "previous_frame"),
        TraceLoggingInt64(batch.current, "current_frame"),
        TraceLoggingUInt64(batch.composeFence, "compose_fence"),
        TraceLoggingFloat64(previousArrival, "previous_arrival_sec"),
        TraceLoggingFloat64(currentArrival, "current_arrival_sec"),
        TraceLoggingFloat64(previousMoment, "previous_moment_sec"),
        TraceLoggingFloat64(currentMoment, "current_moment_sec"),
        TraceLoggingFloat64(estimatedPeriod, "estimated_period_sec"),
        TraceLoggingInt32(multiplier, "multiplier"), TraceLoggingBool(continuous, "continuous"));
}

inline void GpuInterpolation(const Batch& batch, uint32_t index, uint64_t fenceValue,
                             double startSec, double endSec) {
    TraceLoggingWrite(provider, "GpuInterpolation", TraceLoggingKeyword(2),
        TraceLoggingInt64(NowQpc(), "event_qpc"), TraceLoggingInt64(batch.previous, "previous_frame"),
        TraceLoggingInt64(batch.current, "current_frame"), TraceLoggingUInt64(batch.composeFence, "compose_fence"),
        TraceLoggingUInt32(index, "index"), TraceLoggingUInt64(fenceValue, "fence_value"),
        TraceLoggingFloat64(startSec, "start_sec"), TraceLoggingFloat64(endSec, "end_sec"));
}

struct Delay {
    double rawNeed = 0;
    double cap = 0;
    double wanted = 0;
    bool ignored = false;
};

inline void Schedule(const Batch& batch, const Delay& decision, double previousDelay,
                     double appliedDelay, double firstTarget, double step, double generationDone,
                     double dequeue, int queueTarget) {
    TraceLoggingWrite(provider, "Schedule", TraceLoggingKeyword(1), TraceLoggingInt64(NowQpc(), "event_qpc"),
        TraceLoggingInt64(batch.previous, "previous_frame"),
        TraceLoggingInt64(batch.current, "current_frame"),
        TraceLoggingUInt64(batch.composeFence, "compose_fence"),
        TraceLoggingFloat64(decision.rawNeed, "raw_need_sec"),
        TraceLoggingFloat64(decision.cap, "cap_sec"), TraceLoggingFloat64(decision.wanted, "wanted_sec"),
        TraceLoggingBool(decision.ignored, "sample_ignored"),
        TraceLoggingFloat64(previousDelay, "previous_delay_sec"),
        TraceLoggingFloat64(appliedDelay, "delay_sec"), TraceLoggingFloat64(firstTarget, "first_target_sec"),
        TraceLoggingFloat64(step, "step_sec"), TraceLoggingFloat64(generationDone, "generation_done_sec"),
        TraceLoggingFloat64(dequeue, "dequeue_sec"), TraceLoggingInt32(queueTarget, "queue_target"));
}

struct Output {
    Batch batch{};
    uint32_t index = 0;
    double planned = 0;
    double target = 0;

    void Mark(const char* stage, uint32_t result = 0, uint64_t fenceValue = 0) const {
        TraceLoggingWrite(provider, "Output", TraceLoggingKeyword(1), TraceLoggingInt64(NowQpc(), "event_qpc"),
            TraceLoggingString(stage, "stage"),
            TraceLoggingInt64(batch.previous, "previous_frame"),
            TraceLoggingInt64(batch.current, "current_frame"),
            TraceLoggingUInt64(batch.composeFence, "compose_fence"),
            TraceLoggingUInt32(index, "index"), TraceLoggingFloat64(planned, "planned_sec"),
            TraceLoggingFloat64(target, "target_sec"), TraceLoggingHexUInt32(result, "result"),
            TraceLoggingUInt64(fenceValue, "copy_fence"));
    }
};

} // namespace VulkanXeFgTrace
