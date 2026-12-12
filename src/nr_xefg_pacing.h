#pragma once
#include <algorithm>

namespace NrXeFg {
// One display grid per generated batch. At 40 x 4 the normal spacing is
// 6.25 ms. Permit 2% phase recovery instead of chasing at 2.19 ms.
// Use the GPU completion timestamp, not the dequeue time, so queuing
// delays cannot keep pushing the next real frame into the future.
struct BatchClock {
    double start, nextReal, step, gap;
    BatchClock(double nominal, double ready, double span, int factor, bool even)
        : start(even ? (std::max)(nominal, ready) : nominal),
          nextReal(start + span), step(span / (std::max)(1, factor)),
          gap(step * (even ? 0.98 : 0.35)) {}

    double target(unsigned index, double previous) const {
        const double ideal = start + index * step;
        return previous > 0.0 ? (std::max)(ideal, previous + gap) : ideal;
    }
};


// Times use the same QPC seconds as MomentDelayPacer. A single queued batch
// can simply be early. Keep an on-time interpolation until the next real
// deadline, but do not hold both output trays to wait through a backlog.
enum class Action { Present, SkipSlot, YieldBatch };

inline Action decide(int pending, double now, double target, double nextReal, double step) {
    if (pending <= 0) return Action::Present;
    if (pending > 1 || step <= 0.0 ||
        (std::max)(target, now) + 0.35 * step >= nextReal)
        return Action::YieldBatch;
    if (now > target + 0.65 * step) return Action::SkipSlot;
    return Action::Present;
}

// Single writer on the presentation thread. Increase headroom only in
// Auto mode after sustained misses. Publish a ceiling, never a higher FPS.
struct AutoHeadroom {
    int mult = 0;
    unsigned batches = 0, requested = 0, missed = 0;
    double ceiling = 0.0;
    double update(int factor, unsigned count, unsigned lost, double budgetFps) {
        if (mult != factor || budgetFps <= 0.0) {
            *this = {};
            mult = factor;
        }
        if (budgetFps <= 0.0 || !count) return 0.0;
        requested += count;
        missed += lost;
        if (++batches >= 24) {
            if (missed * 2 >= requested) {
                const double current = ceiling > 0 ? (std::min)(ceiling, budgetFps) : budgetFps;
                ceiling = (std::max)(20.0, current * 0.90);
            } else if (missed * 10 <= requested && ceiling > 0) {
                ceiling += 0.5;
                if (ceiling >= budgetFps) ceiling = 0.0;
            }
            batches = requested = missed = 0;
        }
        return ceiling;
    }
};
}
