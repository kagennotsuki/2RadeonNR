#pragma once

#include <cstdint>

static constexpr long kDefaultUiGateOpenThrMs = 800;

struct TargetProbeSnapshot {
    const void* color = nullptr;
    const void* output = nullptr;
    const void* mv = nullptr;
    const void* depth = nullptr;
    uint32_t colorW = 0, colorH = 0;
    int colorFmt = -1;
    uint32_t outputW = 0, outputH = 0;
    int outputFmt = -1;
    uint32_t mvW = 0, mvH = 0;
    int mvFmt = -1;
    uint32_t depthW = 0, depthH = 0;
    int depthFmt = -1;
};

// Track the last 2 ping-pong pointers per target resource (color/output/mv/depth)
// so double-buffered games (e.g. UE5 depth buffer ping-pong) do not spam logs every frame.
struct TargetProbeDedup {
    const void* lastC[2]  = { nullptr, nullptr };
    const void* lastO[2]  = { nullptr, nullptr };
    const void* lastMV[2] = { nullptr, nullptr };
    const void* lastDP[2] = { nullptr, nullptr };
    uint32_t lastCW = 0, lastCH = 0, lastOW = 0, lastOH = 0;
    uint32_t lastMVW = 0, lastMVH = 0, lastDPW = 0, lastDPH = 0;
    int lastCFmt = -1, lastOFmt = -1, lastMVFmt = -1, lastDPFmt = -1;

    static bool SeenInPair(const void* ptr, const void* const pair[2]) {
        return ptr == pair[0] || ptr == pair[1];
    }

    static void RecordPair(const void* ptr, const void* pair[2]) {
        if (!SeenInPair(ptr, pair)) {
            pair[1] = pair[0];
            pair[0] = ptr;
        }
    }

    bool ShouldLog(const TargetProbeSnapshot& s) {
        const bool colorSeen = SeenInPair(s.color, lastC);
        const bool outpSeen  = SeenInPair(s.output, lastO);
        const bool mvSeen    = SeenInPair(s.mv, lastMV);
        const bool dpSeen    = SeenInPair(s.depth, lastDP);
        const bool descChanged =
            s.colorW != lastCW || s.colorH != lastCH || s.colorFmt != lastCFmt ||
            s.outputW != lastOW || s.outputH != lastOH || s.outputFmt != lastOFmt ||
            s.mvW != lastMVW || s.mvH != lastMVH || s.mvFmt != lastMVFmt ||
            s.depthW != lastDPW || s.depthH != lastDPH || s.depthFmt != lastDPFmt;

        if (!colorSeen || !outpSeen || !mvSeen || !dpSeen || descChanged) {
            if (descChanged) {
                lastC[0]  = s.color;  lastC[1]  = nullptr;
                lastO[0]  = s.output; lastO[1]  = nullptr;
                lastMV[0] = s.mv;     lastMV[1] = nullptr;
                lastDP[0] = s.depth;  lastDP[1] = nullptr;
            } else {
                RecordPair(s.color, lastC);
                RecordPair(s.output, lastO);
                RecordPair(s.mv, lastMV);
                RecordPair(s.depth, lastDP);
            }
            lastCW = s.colorW;   lastCH = s.colorH;   lastCFmt = s.colorFmt;
            lastOW = s.outputW;  lastOH = s.outputH;  lastOFmt = s.outputFmt;
            lastMVW = s.mvW;     lastMVH = s.mvH;     lastMVFmt = s.mvFmt;
            lastDPW = s.depthW;  lastDPH = s.depthH;  lastDPFmt = s.depthFmt;
            return true;
        }
        return false;
    }
};
