#include <cstdio>
#include "nr_target_probe_dedup.h"

static int g_pass = 0;
static int g_fail = 0;

static void Expect(bool cond, const char* name) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", name);
    }
}

static TargetProbeSnapshot MakeSnap(const void* c, const void* o, const void* m, const void* d,
                                    uint32_t ch = 720, int cf = 26) {
    TargetProbeSnapshot s{};
    s.color = c; s.output = o; s.mv = m; s.depth = d;
    s.colorW = 1280; s.colorH = ch; s.colorFmt = cf;
    s.outputW = 2560; s.outputH = 1440; s.outputFmt = 10;
    s.mvW = 1280; s.mvH = 720; s.mvFmt = 34;
    s.depthW = 1280; s.depthH = 720; s.depthFmt = 41;
    return s;
}

int main() {
    Expect(kDefaultUiGateOpenThrMs == 800, "default_uigate_threshold_is_800ms");

    const void* c0 = (const void*)0x1000;
    const void* c1 = (const void*)0x1001;
    const void* o0 = (const void*)0x2000;
    const void* m0 = (const void*)0x3000;
    const void* m1 = (const void*)0x3001;
    const void* d0 = (const void*)0x4000;
    const void* d1 = (const void*)0x4001;
    const void* d2 = (const void*)0x4002;

    TargetProbeDedup dedup;

    // Frame 1: first observation logs
    Expect(dedup.ShouldLog(MakeSnap(c0, o0, m0, d0)), "first_frame_logs");
    // Frame 2: same pointers do not log
    Expect(!dedup.ShouldLog(MakeSnap(c0, o0, m0, d0)), "same_pointers_suppress_log");
    // Frame 3: double-buffered color/mv/depth ping-pong logs once when second pointer first appears
    Expect(dedup.ShouldLog(MakeSnap(c1, o0, m1, d1)), "second_ping_pong_pointer_logs_once");
    // Frames 4..100: alternating between pair[0] and pair[1] must never log again
    bool anyPingPongSpam = false;
    for (int i = 0; i < 100; ++i) {
        const bool odd = (i & 1) != 0;
        if (dedup.ShouldLog(MakeSnap(odd ? c1 : c0, o0, odd ? m1 : m0, odd ? d1 : d0))) {
            anyPingPongSpam = true;
            break;
        }
    }
    Expect(!anyPingPongSpam, "double_buffered_depth_mv_color_zero_spam");

    // Third unseen depth pointer triggers log
    Expect(dedup.ShouldLog(MakeSnap(c0, o0, m0, d2)), "third_unseen_depth_pointer_logs");
    // Descriptor change (e.g. UE5 pool height 1024) triggers log and resets pair history
    Expect(dedup.ShouldLog(MakeSnap(c0, o0, m0, d0, 1024, 26)), "desc_change_logs");
    Expect(!dedup.ShouldLog(MakeSnap(c0, o0, m0, d0, 1024, 26)), "same_desc_after_change_suppresses");
    // Format change triggers log
    Expect(dedup.ShouldLog(MakeSnap(c0, o0, m0, d0, 1024, 10)), "format_change_logs");

    std::printf("[target_probe_dedup_verify] pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
