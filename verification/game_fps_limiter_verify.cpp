#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>

#include "bform_xefg.h"

using TwoRadeonXeFg::GameFpsLimiter;

static bool ExpectCap(const GameFpsLimiter& lim, double expected, const char* label) {
    const double actual = lim.AutoTargetFps();
    if (std::fabs(actual - expected) < 0.001) {
        std::printf("[PASS] %s: %.2f FPS\n", label, actual);
        return true;
    }
    std::printf("[FAIL] %s: expected %.2f, got %.2f FPS\n", label, expected, actual);
    return false;
}

static bool ExpectTuning(const GameFpsLimiter& lim, double anchor, double wait, const char* label) {
    uint32_t drops = 0, probes = 0;
    bool inProbe = false;
    double actualAnchor = 0.0, actualWait = 0.0;
    lim.GetDiag(drops, probes, inProbe, &actualAnchor, &actualWait);
    if (std::fabs(actualAnchor - anchor) < 0.001 && std::fabs(actualWait - wait) < 0.001) {
        std::printf("[PASS] %s: anchor=%.2f wait=%.2fs\n", label, actualAnchor, actualWait);
        return true;
    }
    std::printf("[FAIL] %s: expected anchor=%.2f wait=%.2fs, got %.2f/%.2fs\n",
        label, anchor, wait, actualAnchor, actualWait);
    return false;
}

static bool TestWarmupAndDropWindow() {
    GameFpsLimiter lim;
    lim.Reset(100.0);
    lim.ObserveFeed(true, false, 70.0, 100.5);
    lim.ObserveFeed(true, false, 70.0, 100.6);
    bool ok = ExpectCap(lim, 0.0, "six-second warmup suppresses drops");
    lim.ObserveFeed(true, false, 70.0, 106.1);
    ok = ExpectCap(lim, 0.0, "first real drop does not bypass two-drop rule") && ok;
    lim.ObserveFeed(true, false, 70.0, 106.2);
    ok = ExpectCap(lim, 67.0, "second real drop engages cap at minus three") && ok;
    lim.ObserveFeed(true, false, 67.0, 109.0);
    ok = ExpectCap(lim, 67.0, "isolated jitter is tolerated") && ok;
    lim.ObserveFeed(true, false, 67.0, 112.6);
    ok = ExpectCap(lim, 67.0, "expired three-second window starts over") && ok;
    lim.ObserveFeed(true, false, 67.0, 112.7);
    ok = ExpectCap(lim, 64.0, "two drops inside three seconds lower steady cap") && ok;
    return ok;
}

static bool TestFakeDiscontinuityGrace() {
    GameFpsLimiter lim;
    lim.Reset(100.0);
    lim.ObserveFeed(true, false, 60.0, 106.1);
    lim.ObserveFeed(true, false, 60.0, 106.2);
    lim.ObserveFeed(false, true, 57.0, 108.0);
    lim.ObserveFeed(true, false, 57.0, 110.9);
    bool ok = ExpectCap(lim, 57.0, "fake discontinuity grants three-second grace");
    lim.ObserveFeed(true, false, 57.0, 111.1);
    ok = ExpectCap(lim, 57.0, "first post-grace drop only arms window") && ok;
    lim.ObserveFeed(true, false, 57.0, 111.2);
    ok = ExpectCap(lim, 54.0, "second post-grace drop lowers cap") && ok;
    return ok;
}

static bool TestAnchorAndProbeBackoff() {
    GameFpsLimiter lim;
    lim.Reset(200.0);
    lim.ObserveFeed(true, false, 60.0, 206.1);
    lim.ObserveFeed(true, false, 60.0, 206.2);
    lim.ObserveFeed(false, false, 57.0, 223.21);
    bool ok = ExpectTuning(lim, 57.0, 15.0, "fifteen-second anchor survives same-tick probe");
    ok = ExpectCap(lim, 59.0, "initial fifteen-second probe") && ok;
    lim.ObserveFeed(true, false, 59.0, 223.3);
    ok = ExpectCap(lim, 57.0, "probe failure retreats by two") && ok;
    ok = ExpectTuning(lim, 57.0, 25.0, "first probe backoff is twenty-five seconds") && ok;
    lim.ObserveFeed(false, false, 57.0, 250.29);
    ok = ExpectCap(lim, 57.0, "second probe remains blocked before two plus twenty-five seconds") && ok;
    lim.ObserveFeed(false, false, 57.0, 250.31);
    ok = ExpectCap(lim, 59.0, "second probe waits twenty-five seconds") && ok;
    lim.ObserveFeed(true, false, 59.0, 250.4);
    ok = ExpectTuning(lim, 57.0, 40.0, "second probe backoff is forty seconds") && ok;
    lim.ObserveFeed(false, false, 57.0, 292.39);
    ok = ExpectCap(lim, 57.0, "third probe remains blocked before two plus forty seconds") && ok;
    lim.ObserveFeed(false, false, 57.0, 292.41);
    ok = ExpectCap(lim, 59.0, "third probe waits forty seconds") && ok;
    lim.ObserveFeed(true, false, 59.0, 292.5);
    ok = ExpectTuning(lim, 57.0, 40.0, "probe backoff saturates at forty seconds") && ok;
    lim.ObserveFeed(false, false, 57.0, 294.6);
    lim.ObserveFeed(true, false, 57.0, 294.7);
    lim.ObserveFeed(true, false, 57.0, 294.8);
    ok = ExpectTuning(lim, 54.0, 15.0, "sustained drop at anchor lowers anchor") && ok;
    return ok;
}

static bool TestFastRecovery() {
    GameFpsLimiter lim;
    lim.Reset(300.0);
    lim.ObserveFeed(true, false, 68.0, 306.1);
    lim.ObserveFeed(true, false, 68.0, 306.2);
    lim.ObserveFeed(false, false, 65.0, 323.21);
    bool ok = ExpectTuning(lim, 65.0, 15.0, "high stable anchor recorded");
    lim.ObserveFeed(false, true, 67.0, 323.3);
    for (int step = 0; step < 3; ++step) {
        const double at = 326.4 + step * 2.2;
        lim.ObserveFeed(true, false, lim.AutoTargetFps(), at);
        lim.ObserveFeed(true, false, lim.AutoTargetFps(), at + 0.1);
    }
    ok = ExpectCap(lim, 58.0, "three sustained overload steps reach minus nine") && ok;
    ok = ExpectTuning(lim, 65.0, 15.0, "drops below anchor preserve historical anchor") && ok;
    lim.ObserveFeed(false, false, 58.0, 335.89);
    ok = ExpectCap(lim, 58.0, "fast recovery waits three seconds") && ok;
    lim.ObserveFeed(false, false, 58.0, 335.91);
    ok = ExpectCap(lim, 62.0, "fast recovery adds four after three seconds") && ok;
    lim.ObserveFeed(false, false, 62.0, 337.42);
    ok = ExpectCap(lim, 66.0, "subsequent fast step adds four after one-point-five seconds") && ok;
    lim.ObserveFeed(false, false, 66.0, 341.43);
    ok = ExpectCap(lim, 68.0, "fine probing above anchor adds two after four seconds") && ok;
    lim.Reset(400.0);
    ok = ExpectCap(lim, 0.0, "reset clears target") && ok;
    ok = ExpectTuning(lim, 0.0, 15.0, "reset clears anchor and probe backoff") && ok;
    return ok;
}

static bool TestAnchorRestartsAfterUnverifiedProbe() {
    GameFpsLimiter lim;
    lim.Reset(100.0);
    lim.ObserveFeed(true, false, 60.0, 106.1);
    lim.ObserveFeed(true, false, 60.0, 106.2);
    for (int tick = 10621; tick <= 12324; ++tick)
        lim.ObserveFeed(false, false, 57.0, tick / 100.0);
    bool ok = ExpectCap(lim, 59.0, "continuous four-second probes never inherit an unverified anchor");
    lim.ObserveFeed(false, false, 57.0, 123.25);
    ok = ExpectCap(lim, 59.0, "steady fifty-seven starts its own probe after fifteen seconds") && ok;
    ok = ExpectTuning(lim, 57.0, 15.0, "same-tick probe preserves only the verified anchor") && ok;
    lim.ObserveFeed(true, false, 59.0, 123.25);
    ok = ExpectCap(lim, 57.0, "failed probe returns to fifty-seven") && ok;
    ok = ExpectTuning(lim, 57.0, 25.0, "failed probe does not record fifty-nine as stable") && ok;
    return ok;
}

static bool TestFastRecoveryHonorsProbeBackoff() {
    GameFpsLimiter lim;
    lim.Reset(300.0);
    lim.ObserveFeed(true, false, 68.0, 306.1);
    lim.ObserveFeed(true, false, 68.0, 306.2);
    lim.ObserveFeed(false, false, 65.0, 323.21);
    lim.ObserveFeed(false, true, 67.0, 323.3);
    for (int step = 0; step < 3; ++step) {
        const double at = 326.4 + step * 2.2;
        lim.ObserveFeed(true, false, lim.AutoTargetFps(), at);
        lim.ObserveFeed(true, false, lim.AutoTargetFps(), at + 0.1);
    }
    lim.ObserveFeed(false, false, 58.0, 335.91);
    bool ok = ExpectCap(lim, 62.0, "regression setup reaches fast recovery below anchor");
    lim.ObserveFeed(true, false, 60.0, 336.0);
    ok = ExpectCap(lim, 60.0, "probe failure during fast recovery retreats two") && ok;
    ok = ExpectTuning(lim, 65.0, 25.0, "probe failure during fast recovery sets twenty-five-second backoff") && ok;
    for (int tick = 33601; tick <= 36299; ++tick)
        lim.ObserveFeed(false, false, 60.0, tick / 100.0);
    ok = ExpectCap(lim, 60.0, "fast recovery cannot bypass two plus twenty-five-second backoff") && ok;
    lim.ObserveFeed(false, false, 60.0, 363.0);
    ok = ExpectCap(lim, 64.0, "fast recovery resumes after two plus twenty-five seconds") && ok;
    lim.ObserveFeed(false, false, 64.0, 367.0);
    ok = ExpectCap(lim, 66.0, "post-backoff step near anchor returns to fine probing") && ok;

    lim.Reset(500.0);
    lim.ObserveFeed(true, false, 73.0, 506.1);
    lim.ObserveFeed(true, false, 73.0, 506.2);
    lim.ObserveFeed(false, false, 70.0, 523.21);
    lim.ObserveFeed(false, true, 72.0, 523.3);
    for (int step = 0; step < 4; ++step) {
        const double at = 526.4 + step * 2.2;
        lim.ObserveFeed(true, false, lim.AutoTargetFps(), at);
        lim.ObserveFeed(true, false, lim.AutoTargetFps(), at + 0.1);
    }
    lim.ObserveFeed(false, false, 60.0, 538.11);
    ok = ExpectCap(lim, 64.0, "second setup starts fast recovery below high anchor") && ok;
    lim.ObserveFeed(true, false, 64.0, 538.2);
    lim.ObserveFeed(false, false, 62.0, 565.19);
    ok = ExpectCap(lim, 62.0, "high-anchor recovery remains blocked before first retry") && ok;
    lim.ObserveFeed(false, false, 62.0, 565.21);
    ok = ExpectCap(lim, 66.0, "high-anchor recovery retries after two plus twenty-five seconds") && ok;
    lim.ObserveFeed(false, false, 66.0, 566.71);
    ok = ExpectCap(lim, 70.0, "successful fast recovery returns to one-point-five-second steps") && ok;
    return ok;
}

static bool TestNonOverloadUpstreamStutter() {
    bool ok = true;
    GameFpsLimiter limiter;
    limiter.Reset(400.0);

    // After 6s warmup, repeated upstream stutter drops (isOverloadDrop=false) must NOT engage cap.
    for (int i = 0; i < 6; ++i) {
        limiter.ObserveFeed(true, false, 35.0, 407.0 + i * 0.5, false);
    }
    ok = ExpectCap(limiter, 0.0, "upstream stutter does not engage cap") && ok;

    // Now trigger a real overload step-down to 47 FPS and establish stable anchor at 47 FPS.
    limiter.ObserveFeed(true, false, 50.0, 412.0, true);
    limiter.ObserveFeed(true, false, 50.0, 412.5, true);
    ok = ExpectCap(limiter, 47.0, "real overload steps down to 47") && ok;
    // At t=430.0 (15.5s after 414.5 cooldown), anchor=47 is recorded and initial probe steps to 49 FPS.
    limiter.ObserveFeed(false, false, 47.0, 414.5);
    limiter.ObserveFeed(false, false, 47.0, 430.0);
    ok = ExpectCap(limiter, 49.0, "same-tick probe steps to 49") && ok;
    ok = ExpectTuning(limiter, 47.0, 15.0, "anchor established at 47 before stutter") && ok;

    // Upstream stutter drops (isOverloadDrop=false) must NOT step down 49 FPS or lower anchor,
    // and must pause clean streak so it does not probe up further during stutter.
    for (int i = 0; i < 10; ++i) {
        limiter.ObserveFeed(true, false, 30.0, 431.0 + i * 2.0, false);
    }
    ok = ExpectCap(limiter, 49.0, "upstream stutter preserves 49 FPS cap") && ok;
    ok = ExpectTuning(limiter, 47.0, 15.0, "upstream stutter preserves 47 FPS anchor") && ok;

    // Real overload drop during probe retreats 49 -> 47; two steady overload drops after cooldown step 47 -> 44.
    limiter.ObserveFeed(true, false, 49.0, 452.0, true);
    ok = ExpectCap(limiter, 47.0, "real overload during probe retreats to 47") && ok;
    limiter.ObserveFeed(true, false, 47.0, 454.5, true);
    limiter.ObserveFeed(true, false, 47.0, 455.0, true);
    ok = ExpectCap(limiter, 44.0, "real overload still steps down to 44") && ok;
    return ok;
}

static bool TestGpuBusySkipsProbeUp() {
    GameFpsLimiter lim;
    lim.Reset(600.0);
    // Drop twice after warmup (606.0) to establish 57 FPS cap.
    lim.ObserveFeed(true, false, 60.0, 606.1, true, false);
    lim.ObserveFeed(true, false, 60.0, 606.2, true, false);
    bool ok = ExpectCap(lim, 57.0, "gpu-busy test seeds 57 FPS");

    // Clean streak reaches 15s (cooldown ended at 608.2 -> probe due at 623.2),
    // but either GPU >= 95% (blockProbeUp=true) must skip the upward probe.
    lim.ObserveFeed(false, false, 57.0, 608.2, true, true);
    lim.ObserveFeed(false, false, 57.0, 623.25, true, true);
    ok = ExpectCap(lim, 57.0, "gpu >= 95% skips initial probe up") && ok;

    uint32_t drops = 0, probes = 0, skippedBusy = 0;
    bool inProbe = false;
    lim.GetDiag(drops, probes, inProbe, nullptr, nullptr, &skippedBusy);
    if (probes != 0 || inProbe || skippedBusy != 1) {
        std::printf("[FAIL] gpu >= 95%% diag expected probes=0 inProbe=0 skipped=1, got %u/%d/%u\n",
                    probes, int(inProbe), skippedBusy);
        ok = false;
    }

    // Another 15s while still >= 95%: still skipped, cap stays 57 FPS.
    lim.ObserveFeed(false, false, 57.0, 638.30, true, true);
    ok = ExpectCap(lim, 57.0, "sustained gpu >= 95% keeps skipping probe up") && ok;
    lim.GetDiag(drops, probes, inProbe, nullptr, nullptr, &skippedBusy);
    if (probes != 0 || skippedBusy != 2) {
        std::printf("[FAIL] sustained gpu >= 95%% diag expected probes=0 skipped=2, got %u/%u\n",
                    probes, skippedBusy);
        ok = false;
    }

    // Once both GPUs drop below 95% (blockProbeUp=false), after 15s clean streak it probes up to 59 FPS.
    lim.ObserveFeed(false, false, 57.0, 653.35, true, false);
    ok = ExpectCap(lim, 59.0, "below 95% resumes probe up to 59") && ok;

    // While inProbeUp_ (4s step interval), if GPU hits >= 95% again, skip the next probe step and clear inProbeUp_.
    lim.ObserveFeed(false, false, 59.0, 657.40, true, true);
    ok = ExpectCap(lim, 59.0, "gpu >= 95% skips subsequent probe step") && ok;
    lim.GetDiag(drops, probes, inProbe, nullptr, nullptr, &skippedBusy);
    if (inProbe || skippedBusy != 3) {
        std::printf("[FAIL] subsequent gpu >= 95%% expected inProbe=0 skipped=3, got %d/%u\n",
                    int(inProbe), skippedBusy);
        ok = false;
    }
    return ok;
}

static bool TestStepDownUsesLowerActualSrcFps() {
    GameFpsLimiter lim;
    lim.Reset(700.0);
    // Initial burst seeds cap at 56 FPS (from 59 FPS burst).
    lim.ObserveFeed(true, false, 59.0, 706.1, true, false);
    lim.ObserveFeed(true, false, 59.0, 706.2, true, false);
    bool ok = ExpectCap(lim, 56.0, "inflated initial cap seeds at 56 FPS");

    // Actual sustained game FPS is 52 FPS, yet secondary GPU still drops frames:
    // stepping down must base on min(56, floor(52)) - 3 = 49 FPS immediately.
    lim.ObserveFeed(true, false, 52.4, 708.5, true, false);
    lim.ObserveFeed(true, false, 52.2, 708.6, true, false);
    ok = ExpectCap(lim, 49.0, "step down clamps base to actual 52 FPS -> 49 FPS") && ok;
    return ok;
}

int main() {
    bool ok = true;
    ok = TestWarmupAndDropWindow() && ok;
    ok = TestFakeDiscontinuityGrace() && ok;
    ok = TestAnchorAndProbeBackoff() && ok;
    ok = TestFastRecovery() && ok;
    ok = TestAnchorRestartsAfterUnverifiedProbe() && ok;
    ok = TestFastRecoveryHonorsProbeBackoff() && ok;
    ok = TestNonOverloadUpstreamStutter() && ok;
    ok = TestGpuBusySkipsProbeUp() && ok;
    ok = TestStepDownUsesLowerActualSrcFps() && ok;
    std::printf("%s\n", ok ? "ALL GAME FPS LIMITER CHECKS PASSED" : "GAME FPS LIMITER CHECKS FAILED");
    return ok ? 0 : 1;
}
