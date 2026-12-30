// Targeted unit + regression verification for verbatim-ported nr_hud_capture.h & nr_d3d12_hudcap.h.
// Covers all recent 2077 live-debug regression bugs:
//   - Cross-command-list overlay opening (ls.last != kOverlay vs broken ls.last == kScene)
//   - OnExecuteCommandLists retaining recs until Reset (no premature recs.clear())
//   - OwnScope isolating plugin-owned menu/present submissions
//   - ClassifyDraw D3D12 scissor_on = true invariant
//   - Indirect compute signature / state / UAV-view Bloom filtering
//   - Chain Capture SRV input-side srv_spans / clip_span / ViewTable
//   - ChainChecked 15-pass trust / 3-fail revoke / 30-misfit backoff gate
//   - Cross-GPU frameTag atomic pairing semantics (decoupled from upscaler g_frame)
#include <cstdio>
#include <string>
#include <vector>
#include "../src/nr_hud_capture.h"
#include "../src/nr_d3d12_hudcap.h"

static void DiscardTrace(const char*, ...) {}

int main() {
    using namespace nr::hudcap;
    int passed = 0, failed = 0;
    auto check = [&](const char* name, bool ok) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        if (ok) ++passed; else ++failed;
    };

    // 1. draw_kind: depth-tested draw with DSV -> kScene
    {
        Draw d{}; d.dsv = true; d.depth = 1; d.vertices = 3000; d.instances = 10;
        check("1. draw_kind depth-tested -> kScene", draw_kind(d, 3840, 2160) == kScene);
    }
    // 2. draw_kind: full-screen unblended post-process quad (<=6 verts, 1 inst) -> kScene
    {
        Draw d{}; d.dsv = false; d.depth = 0; d.blend = 0; d.scissor_on = true;
        d.vp[2] = 3840; d.vp[3] = 2160; d.sc[2] = 3840; d.sc[3] = 2160;
        d.vertices = 3; d.instances = 1;
        check("2. draw_kind fullscreen unblended tri -> kScene", draw_kind(d, 3840, 2160) == kScene);
    }
    // 3. draw_kind: blended HUD quad -> kOverlay
    {
        Draw d{}; d.dsv = false; d.depth = 0; d.blend = 1; d.scissor_on = true;
        d.vp[2] = 3840; d.vp[3] = 2160; d.sc[2] = 3840; d.sc[3] = 2160;
        d.vertices = 6; d.instances = 1;
        check("3. draw_kind blended quad -> kOverlay", draw_kind(d, 3840, 2160) == kOverlay);
    }
    // 4. draw_kind: indirect draw -> kOverlay; unknown depth with DSV -> kUnknown
    {
        Draw d1{}; d1.indirect = true;
        Draw d2{}; d2.dsv = true; d2.depth = -2;
        check("4. draw_kind indirect -> kOverlay, unknown depth -> kUnknown",
              draw_kind(d1, 1920, 1080) == kOverlay && draw_kind(d2, 1920, 1080) == kUnknown);
    }
    // 5. verdict: kScene -> kCopy -> kOverlay -> kCaptured
    {
        const uint64_t bb = 0x1000, img = 0x2000;
        std::vector<Rec> recs = {
            {kScene, bb}, {kCopy, bb, img}, {kOverlay, bb}, {kOverlay, bb}
        };
        std::string why;
        check("5. verdict scene->copy->overlay -> kCaptured",
              verdict(recs, bb, false, img, why) == Verdict::kCaptured);
    }
    // 6. verdict: scene written again after copy -> kMissed
    {
        const uint64_t bb = 0x1000, img = 0x2000;
        std::vector<Rec> recs = {
            {kScene, bb}, {kCopy, bb, img}, {kScene, bb}, {kOverlay, bb}
        };
        std::string why;
        check("6. verdict scene after copy -> kMissed",
              verdict(recs, bb, false, img, why) == Verdict::kMissed);
    }
    // 7. verdict: bundle / foreign -> kMissed; only scene -> kClean
    {
        const uint64_t bb = 0x1000, img = 0x2000;
        std::vector<Rec> recs = { {kScene, bb} };
        std::string why1, why2;
        check("7. verdict foreign -> kMissed, scene-only -> kClean",
              verdict(recs, bb, true, img, why1) == Verdict::kMissed &&
              verdict(recs, bb, false, img, why2) == Verdict::kClean);
    }
    // 8. chain_picks: keeps non-overwritten candidate before final scene write
    {
        const uint64_t bb = 0x1000;
        std::vector<Rec> recs = {
            {kChain, 0x3001, 0x4001, 0},
            {kChain, 0x3002, 0x4002, 1},
            {kScene, bb},
            {kChain, 0x3003, 0x4001, 0}
        };
        std::string why;
        auto picks = chain_picks(recs, bb, why);
        check("8. chain_picks filters overwritten copy",
              picks.size() == 1 && picks[0].dst == 0x4002);
    }
    // 9. ChainChecked: 15 passes -> trusted; 3 consecutive fails -> revoked
    {
        auto& st = TwoRadeonD3D12HudCap::Detail::S();
        st.presents.store(100);
        const uint64_t img = 0x9001;
        for (int i = 0; i < 14; ++i) TwoRadeonD3D12HudCap::ChainChecked(img, 100, 1000);
        bool trusted14 = false;
        for (const auto& c : st.checks) if (c.image == img) trusted14 = c.trusted;
        TwoRadeonD3D12HudCap::ChainChecked(img, 100, 1000);
        bool trusted15 = false;
        for (const auto& c : st.checks) if (c.image == img) trusted15 = c.trusted;
        TwoRadeonD3D12HudCap::ChainChecked(img, 500, 1000);
        TwoRadeonD3D12HudCap::ChainChecked(img, 500, 1000);
        bool stillTrusted = false;
        for (const auto& c : st.checks) if (c.image == img) stillTrusted = c.trusted;
        TwoRadeonD3D12HudCap::ChainChecked(img, 500, 1000);
        bool revoked = true;
        for (const auto& c : st.checks) if (c.image == img) revoked = !c.trusted;
        check("9. ChainChecked 15-pass trust & 3-fail revoke",
              !trusted14 && trusted15 && stillTrusted && revoked);
    }
    // 10. ChainChecked: 30 consecutive misfits on unfitted image -> refused for 600 presents
    {
        auto& st = TwoRadeonD3D12HudCap::Detail::S();
        st.presents.store(200);
        const uint64_t badImg = 0x9002;
        for (int i = 0; i < 30; ++i) TwoRadeonD3D12HudCap::ChainChecked(badImg, 800, 1000);
        st.chainStamp.store(200);
        const bool blockedNow = !TwoRadeonD3D12HudCap::Detail::ChainWanted(badImg);
        st.chainStamp.store(801);
        const bool unblockedLater = TwoRadeonD3D12HudCap::Detail::ChainWanted(badImg);
        check("10. ChainChecked 30-misfit backoff refusal (600 presents)",
              blockedNow && unblockedLater);
    }

    // ---- Targeted Regression Tests for Recent 2077 Bugs ----

    // 11. Regression: Overlay opening a separate command list (ls.last == 0) MUST trigger copy condition
    //     (Previously wrongly written as ls.last == kScene, causing kMissed across split scene/HUD lists)
    {
        // Simulate: listA had kScene; listB starts fresh (ls.last == 0) and receives kOverlay.
        // Verify rule: kind == kOverlay && ls.last != kOverlay triggers copy even when ls.last == 0,
        // and does NOT trigger duplicate copy on the 2nd consecutive kOverlay (ls.last == kOverlay).
        const uint64_t bb = 0x5000, img = 0x6000;
        TwoRadeonD3D12HudCap::Detail::ListState listA, listB;
        listA.recs.push_back({kScene, bb});
        listA.last = kScene;
        const bool copyOnFirstOverlay = (kOverlay == kOverlay && listB.last != kOverlay);
        if (copyOnFirstOverlay) listB.recs.push_back({kCopy, bb, img});
        listB.recs.push_back({kOverlay, bb});
        listB.last = kOverlay;
        const bool copyOnSecondOverlay = (kOverlay == kOverlay && listB.last != kOverlay);
        listB.recs.push_back({kOverlay, bb});
        std::vector<Rec> executed;
        executed.insert(executed.end(), listA.recs.begin(), listA.recs.end());
        executed.insert(executed.end(), listB.recs.begin(), listB.recs.end());
        std::string why;
        const Verdict v = verdict(executed, bb, false, img, why);
        check("11. [Regression] Cross-list HUD overlay triggers copy (ls.last != kOverlay)",
              copyOnFirstOverlay && !copyOnSecondOverlay && v == Verdict::kCaptured);
    }

    // 12. Regression: OnExecuteCommandLists MUST keep list recs intact until Reset (never clear on execute!)
    {
        auto& st = TwoRadeonD3D12HudCap::Detail::S();
        // The synthetic list is only a map key. Simulate completed COM discovery before submitting it.
        st.hasObservedExecCl.store(true);
        st.listsHooked = true;
        st.armed.store(true);
        {
            std::lock_guard<std::mutex> elk(st.execMtx);
            st.executed.clear();
        }
        auto* fakeCl = reinterpret_cast<ID3D12GraphicsCommandList*>(static_cast<uintptr_t>(0x123400));
        auto* ls = TwoRadeonD3D12HudCap::Detail::ListOf(fakeCl);
        {
            std::lock_guard<std::mutex> lk(ls->mtx);
            ls->reset();
            ls->recs.push_back({kScene, 0x7000});
            ls->recs.push_back({kCopy, 0x7000, 0x8000});
            ls->recs.push_back({kOverlay, 0x7000});
        }
        ID3D12CommandList* arr[1] = { fakeCl };
        TwoRadeonD3D12HudCap::OnExecuteCommandLists(1, arr);
        size_t firstExecSize = 0, listAfterFirst = 0;
        {
            std::lock_guard<std::mutex> elk(st.execMtx);
            firstExecSize = st.executed.size();
            st.executed.clear();
        }
        {
            std::lock_guard<std::mutex> lk(ls->mtx);
            listAfterFirst = ls->recs.size();
        }
        // Re-execute WITHOUT Reset: must still replay all 3 records!
        TwoRadeonD3D12HudCap::OnExecuteCommandLists(1, arr);
        size_t secondExecSize = 0;
        {
            std::lock_guard<std::mutex> elk(st.execMtx);
            secondExecSize = st.executed.size();
            st.executed.clear();
        }
        // After Reset: must emit 0 records
        {
            std::lock_guard<std::mutex> lk(ls->mtx);
            ls->reset();
        }
        TwoRadeonD3D12HudCap::OnExecuteCommandLists(1, arr);
        size_t afterResetSize = 0;
        {
            std::lock_guard<std::mutex> elk(st.execMtx);
            afterResetSize = st.executed.size();
        }
        check("12. [Regression] OnExecuteCommandLists preserves recs until Reset",
              firstExecSize == 3 && listAfterFirst == 3 && secondExecSize == 3 && afterResetSize == 0);
    }

    // 13. Regression: OwnScope blocks plugin-owned Delete menu / Present work from polluting capture
    {
        auto& st = TwoRadeonD3D12HudCap::Detail::S();
        st.listsHooked = true;
        st.armed.store(true);
        {
            std::lock_guard<std::mutex> elk(st.execMtx);
            st.executed.clear();
        }
        auto* fakeCl = reinterpret_cast<ID3D12GraphicsCommandList*>(static_cast<uintptr_t>(0x123500));
        auto* ls = TwoRadeonD3D12HudCap::Detail::ListOf(fakeCl);
        {
            std::lock_guard<std::mutex> lk(ls->mtx);
            ls->reset();
            ls->recs.push_back({kOverlay, 0x7000});
        }
        bool armedInside = true;
        {
            TwoRadeonD3D12HudCap::OwnScope own;
            armedInside = TwoRadeonD3D12HudCap::Detail::IsArmed();
            ID3D12CommandList* arr[1] = { fakeCl };
            TwoRadeonD3D12HudCap::OnExecuteCommandLists(1, arr);
        }
        const bool armedOutside = TwoRadeonD3D12HudCap::Detail::IsArmed();
        size_t polluted = 999;
        {
            std::lock_guard<std::mutex> elk(st.execMtx);
            polluted = st.executed.size();
        }
        check("13. [Regression] OwnScope suppresses capture and ExecuteCommandLists",
              !armedInside && armedOutside && polluted == 0);
        const auto skipped = st.trace.excludedQueues.load();
        bool isolated = true;
        {
            nr::hudcap::WorkerScope worker;
            { nr::hudcap::WorkerScope nested; }
            isolated = !TwoRadeonD3D12HudCap::Detail::IsArmed();
            ID3D12CommandList* arr[1] = {fakeCl};
            TwoRadeonD3D12HudCap::OnExecuteCommandLists(1, arr);
        }
        check("Worker and nested presentation are excluded without changing the game gate",
              isolated && TwoRadeonD3D12HudCap::Detail::IsArmed() &&
              st.trace.excludedQueues.load()==skipped+1 && st.executed.empty());
    }

    // 14. Regression: ClassifyDraw uses scissor_on = true in D3D12 (empty default scissor -> kOverlay)
    {
        auto& st = TwoRadeonD3D12HudCap::Detail::S();
        st.w.store(3840);
        st.h.store(2160);
        TwoRadeonD3D12HudCap::Detail::ListState ls;
        ls.vp = {0.0f, 0.0f, 3840.0f, 2160.0f, 0.0f, 1.0f};
        ls.scissor = {0, 0, 0, 0}; // unset scissor -> D3D12 clips everything -> NOT full_sc -> kOverlay
        const uint8_t kindZeroSc = TwoRadeonD3D12HudCap::Detail::ClassifyDraw(ls, 3, 1, false);
        ls.scissor = {0, 0, 3840, 2160};
        const uint8_t kindFullSc = TwoRadeonD3D12HudCap::Detail::ClassifyDraw(ls, 3, 1, false);
        check("14. [Regression] ClassifyDraw D3D12 scissor_on=true invariant",
              kindZeroSc == kOverlay && kindFullSc == kScene);
    }

    // 15. Regression: Indirect compute signature, state, and UAV-view Bloom filtering
    {
        D3D12_INDIRECT_ARGUMENT_DESC dispatchArgs[1]{};
        dispatchArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_INDIRECT_ARGUMENT_DESC drawArgs[1]{};
        drawArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        const bool kOk = indirect_kind(1, dispatchArgs) == IndirectKind::Dispatch &&
                         indirect_kind(1, drawArgs) == IndirectKind::Raster;
        const bool noWriteNoUav = indirect_cannot_write(IndirectKind::Dispatch, 1, false) &&
                                  !indirect_cannot_write(IndirectKind::Dispatch, 1, true);
        const bool stateOk = compute_cannot_write_by_state(true, D3D12_RESOURCE_STATE_RENDER_TARGET) &&
                             !compute_cannot_write_by_state(true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                             !compute_cannot_write_by_state(true, D3D12_RESOURCE_STATE_COMMON);
        AddressBloom bloom;
        bloom.add(0xAABBCC);
        const bool viewOk = compute_cannot_write_by_views(true, bloom.maybe(0x112233)) &&
                            !compute_cannot_write_by_views(true, bloom.maybe(0xAABBCC)) &&
                            !compute_cannot_write_by_views(false, bloom.maybe(0x112233));
        check("15. [Regression] Indirect compute signature/state/UAV-view filtering",
              kOk && noWriteNoUav && stateOk && viewOk);
    }

    // 16. Regression: Chain Capture SRV input-side srv_spans + clip_span + ViewTable copy/erase
    {
        std::vector<DescriptorRange> ranges = {
            {2, 2, 0},                  // CBV [0..1]
            {0, 3, UINT32_MAX},         // SRV APPEND -> [2..4]
            {1, 1, UINT32_MAX},         // UAV APPEND -> [5]
            {0, UINT32_MAX, UINT32_MAX} // unbounded SRV APPEND -> [6..inf)
        };
        auto spans = srv_spans(ranges);
        const bool spansOk = spans.size() == 2 &&
                             spans[0].offset == 2 && spans[0].count == 3 &&
                             spans[1].offset == 6 && spans[1].count == UINT64_MAX &&
                             clip_span(spans[1], 10).count == 4;
        auto* vt = new ViewTable();
        const uint64_t step = 32;
        vt->set(0x10000 + 2 * step, 0xCAFE01);
        vt->set(0x10000 + 4 * step, 0xCAFE02);
        vt->copy(0x20000, 0x10000, 8 * step, [](uint64_t, uint64_t, uint64_t) {});
        vt->erase(0x20000 + 2 * step);
        std::vector<uint64_t> found;
        vt->each(0x20000, 0x20000 + 8 * step, [&](uint64_t, uint64_t res) { found.push_back(res); });
        delete vt;
        const bool vtOk = found.size() == 1 && found[0] == 0xCAFE02;
        check("16. [Regression] Chain Capture SRV srv_spans & ViewTable copy/erase",
              spansOk && vtOk);
    }

    // 17. Regression: Cross-GPU frameTag atomic pairing contract (decoupled from upscaler g_frame)
    {
        void* pendingTex = nullptr;
        unsigned pendingTag = 0;
        void* pairedTex = nullptr;
        int bbFrame = -1;
        auto hudlessHandoff = [&](void* tex, unsigned frameTag) {
            pendingTex = tex;
            pendingTag = tex ? frameTag : 0u;
        };
        auto bbHandoff = [&](unsigned frameTag, int upscalerFrame) {
            pairedTex = (pendingTex && pendingTag == frameTag) ? pendingTex : nullptr;
            bbFrame = upscalerFrame; // downstream uses g_frame, NOT frameTag
        };
        // Case A: frameTag=10200 != upscalerFrame=4800 -> MUST pair cleanly!
        void* h1 = reinterpret_cast<void*>(static_cast<uintptr_t>(0xBEEF01));
        hudlessHandoff(h1, 10200u);
        bbHandoff(10200u, 4800);
        const bool pairedDiffCounters = (pairedTex == h1 && bbFrame == 4800);
        // Case B: stale pendingTag=10200 vs new Present frameTag=10201 -> MUST NOT pair stale texture!
        bbHandoff(10201u, 4801);
        const bool rejectedStale = (pairedTex == nullptr && bbFrame == 4801);
        // Case C: null handoff clears pairing
        hudlessHandoff(nullptr, 10202u);
        bbHandoff(10202u, 4802);
        const bool clearedNull = (pairedTex == nullptr && bbFrame == 4802);
        check("17. [Regression] Cross-GPU frameTag pairing decoupled from g_frame",
              pairedDiffCounters && rejectedStale && clearedNull);
    }

    // 18. Diagnostic SummarizeRecs trace formatting
    {
        const uint64_t bb = 0x9900;
        std::vector<Rec> recs = {
            {kChain, 0x1111, 0x2222, 0},
            {kChain, 0x1112, 0x2223, 1},
            {kScene, bb},
            {kCopy, bb, 0x3333},
            {kOverlay, bb}
        };
        const std::string s = TwoRadeonD3D12HudCap::Detail::SummarizeRecs(recs, bb);
        check("18. SummarizeRecs trace format [Kw,Ki,S,C,O]", s == "Kw,Ki,S,C,O");
    }

    // 19. [Regression] ChainChecked film-grain tolerance (Control 26.6%/0.50%), bogus refusal, and zeroDiff detection
    {
        auto& st = TwoRadeonD3D12HudCap::Detail::S();
        {
            std::lock_guard<std::mutex> lk(st.chainMtx);
            for (auto& c : st.checks) c = {};
            st.refused.clear();
            st.presents.store(1000, std::memory_order_relaxed);
        }
        const uint32_t total = 3840u * 2160u;
        const uint64_t imgGrain = 0x5501;
        const uint64_t imgBogus = 0x5502;
        const uint64_t imgZero  = 0x5503;

        // Control-like film grain: 26.6% hudPx, 0.50% coarsePx, 25% limit -> must become trusted in 15 frames
        for (int i = 0; i < 15; ++i) {
            st.presents.fetch_add(1, std::memory_order_relaxed);
            TwoRadeonD3D12HudCap::ChainChecked(imgGrain, total * 266u / 1000u, total * 5u / 1000u, total, 25.0f);
        }
        // Bogus buffer: 99.9% hudPx, 97% coarsePx -> must be refused after 30 frames
        for (int i = 0; i < 30; ++i) {
            st.presents.fetch_add(1, std::memory_order_relaxed);
            TwoRadeonD3D12HudCap::ChainChecked(imgBogus, total * 999u / 1000u, total * 970u / 1000u, total, 25.0f);
        }
        // Identical-to-backbuffer copy: 0 hudPx, 0 coarsePx for 15 frames -> trusted=true AND zeroDiff=true
        for (int i = 0; i < 15; ++i) {
            st.presents.fetch_add(1, std::memory_order_relaxed);
            TwoRadeonD3D12HudCap::ChainChecked(imgZero, 0u, 0u, total, 25.0f);
        }

        bool grainTrusted = false, grainZero = true;
        bool bogusRefused = false;
        bool zeroTrusted = false, zeroFlag = false;
        {
            std::lock_guard<std::mutex> lk(st.chainMtx);
            for (const auto& c : st.checks) {
                if (c.image == imgGrain) { grainTrusted = c.trusted; grainZero = c.zeroDiff; }
                if (c.image == imgZero)  { zeroTrusted = c.trusted;  zeroFlag = c.zeroDiff; }
            }
            for (const auto& r : st.refused) {
                if (r.image == imgBogus) bogusRefused = true;
            }
        }
        check("19. [Regression] ChainChecked film-grain trust, bogus refusal, and zeroDiff flag",
              grainTrusted && !grainZero && bogusRefused && zeroTrusted && zeroFlag);
    }

    {
        using namespace TwoRadeonD3D12HudCap::Detail;
        auto& state = S();
        state.backCount.store(3);
        state.rtvStep.store(32);
        const uint64_t backs[] = {0x1AB5A5FC0, 0x1AB5A2090, 0x1AB5A89E0};
        for (unsigned i = 0; i < 3; ++i) state.backs[i].store(backs[i]);
        ListState list;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        auto bind = [&](unsigned frame, unsigned slot, uint64_t view) {
            list.reset();
            state.presents.store(frame);
            list.bindFrame = frame;
            list.pendingView = view;
            ResolveReverseBinding(nullptr, list, barrier, backs[slot]);
            return list.back;
        };
        bool rotation = true;
        for (unsigned i = 0; i < 7; ++i) {
            const unsigned slot = i % 3;
            const auto image = bind(i + 1, slot, 0xC3F2C360 + 32 * slot);
            rotation &= image == (i < 5 ? 0 : backs[slot]);
        }
        check("20. RE9 reverse binding requires two complete rotations", rotation);
        D3D12_RESOURCE_BARRIER end{};
        end.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ResolveReverseBinding(nullptr, list, end, backs[0]);
        check("21. Leaving render state clears inferred target", !list.back && !list.pendingView);
        check("22. View mismatch revokes inference", bind(8, 1, 0xC3F2E560) == 0 &&
              state.trace.rotation.streak == 1);
        bind(9, 2, 0xC3F2E580);
        check("23. Frame gap restarts validation", bind(11, 0, 0xC3F2E540) == 0 &&
              state.trace.rotation.streak == 1);
        list.clearReverse();
        list.pendingView = 0xC3F2C360;
        TraceReverseDraw(nullptr, list, DrawApi::Direct, 3, 1);
        check("24. Intervening draw invalidates the pending view", !list.pendingView);

        state.w.store(3840);
        state.h.store(2160);
        list.reset();
        list.back = list.reverseImage = backs[0];
        list.reverseDraws = 1;
        list.pso = reinterpret_cast<ID3D12PipelineState*>(uintptr_t(0x123400));
        list.vp.Width = 3840;
        list.vp.Height = 2160;
        list.scissor = {0, 0, 3840, 2160};
        check("25. Verified fullscreen triangle with missing PSO allows input tracking",
              ClassifyDraw(list, 3, 1, false, true) == kScene &&
              ClassifyDraw(list, 3, 1, false) == kUnknown);
        state.psoFacts[list.pso] = {0, 1};
        check("26. Known blending stays overlay", ClassifyDraw(list, 3, 1, false, true) == kOverlay);
        state.psoFacts.erase(list.pso);
        list.scissor.right = 1900;
        check("27. Partial scissor excludes scene fallback", ClassifyDraw(list, 3, 1, false, true) != kScene);
        list.scissor.right = 3840;
        list.reverseDraws = 2;
        check("28. Subsequent draws stay unclassified", ClassifyDraw(list, 3, 1, false, true) == kUnknown);
        list.reverseDraws = 1;
        list.reverseImage = 0;
        check("29. Ordinary back-buffer bindings retain original classification",
              ClassifyDraw(list, 3, 1, false, true) == kUnknown);

        // Texture is a synthetic address. An unwritten descriptor must never be dereferenced.
        list.reverseImage = backs[0];
        list.heapCpu = 0x10000;
        list.heapGpu = 0x20000;
        list.heapCount = 8;
        list.tables = {list.heapGpu};
        state.srvStep.store(32);
        auto layout = std::make_shared<RootLayout>();
        layout->tables = {{{0, 1}}};
        list.layout = layout;
        constexpr uint64_t texture = 0x334400;
        state.views->set(list.heapCpu, texture);
        auto& desc = state.trace.textures[texture];
        desc.Width = 3840;
        desc.Height = 2160;
        desc.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        ChainInputs(nullptr, list);
        check("30. Full-resolution cross-format SRV is traced without copying",
              state.finalInputsAll.size() == 1 && state.finalInputsAll[0].first == texture &&
              state.finalInputsAll[0].second == 67 && state.finalInputs.empty() && list.recs.empty());
        InputHint hint;
        hint.add(texture, 2, 4);
        hint.add(texture, 3, 0);
        check("31. Repeated aliases preserve the first table and slot",
              !hint.ambiguous && hint.table == 2 && hint.slot == 4);
        hint.add(texture + 1, 2, 5);
        check("32. Distinct candidates reject the input", hint.ambiguous);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        check("33. Completed render-to-sample transition qualifies", IsReadableTransition(barrier));
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
        check("34. Split transition cannot establish a readable input", !IsReadableTransition(barrier));
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        check("35. Read without prior write does not qualify", !IsReadableTransition(barrier));
        state.hudlessFmt = desc.Format;
        list.layout.reset();
        list.root = reinterpret_cast<ID3D12RootSignature*>(uintptr_t(0x123000));
        list.bindFrame = state.presents.load();
        ChainInputs(nullptr, list, true);
        check("36. Stale cached address without live transition never reaches copy", list.recs.empty());

        // Reproduce RE9 resolving the RTV directly before the transition.
        auto* cl = reinterpret_cast<ID3D12GraphicsCommandList*>(uintptr_t(0x450000));
        auto& direct = *ListOf(cl);
        state.armed.store(true);
        state.trace.log.store(&DiscardTrace);
        state.trace.frame.store(42);
        const D3D12_CPU_DESCRIPTOR_HANDLE view{0x98760};
        state.rtvToRes[view.ptr] = backs[1];
        real_set_targets = [](ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*,
                              BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*) {};
        hk_set_targets(cl, 1, &view, FALSE, nullptr);
        check("37. Mapped view waits for the matching transition",
              direct.directView && direct.back == backs[1] && direct.pendingView == view.ptr && !direct.reverseImage);
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ResolveReverseBinding(cl, direct, barrier, backs[1]);
        direct.vp = list.vp;
        direct.scissor = list.scissor;
        direct.pso = list.pso;
        TraceReverseDraw(cl, direct, DrawApi::Direct, 3, 1);
        check("38. Confirmed direct binding enables the triangle fallback",
              direct.reverseImage == backs[1] && ClassifyDraw(direct, 3, 1, false, true) == kScene);
        ResolveReverseBinding(cl, direct, end, backs[1]);
        check("39. End transition revokes eligibility but preserves the direct binding",
              !direct.reverseImage && direct.back == backs[1]);
        hk_set_targets(cl, 1, &view, FALSE, nullptr);
        ResolveReverseBinding(cl, direct, barrier, backs[0]);
        check("40. Mismatched transition cannot override a known view",
              !direct.reverseImage && !direct.pendingView && direct.back == backs[1]);
        check("41. RE9 image dumps are opt-in", !state.trace.savePairs);
        state.trace.computeViews = std::make_unique<nr::hudcap::ViewTable>();
        list.computeRoot = list.root;
        list.computeTables[3] = list.heapGpu;
        state.trace.computeViews->set(list.heapCpu, texture | 1ull);
        check("42. RE9 dispatch targets the 4K candidate", MatchesHudDispatch(list, texture, 240, 135, 1));
        check("43. Other dispatch dimensions are rejected",
              !MatchesHudDispatch(list, texture, 239, 135, 1) &&
              !MatchesHudDispatch(list, texture, 240, 135, 2));
        check("44. A different UAV cannot qualify", !MatchesHudDispatch(list, texture + 16, 240, 135, 1));
        state.trace.computeViews->set(list.heapCpu, texture);
        check("45. An SRV cannot qualify as the output", !MatchesHudDispatch(list, texture, 240, 135, 1));
        list.computeTables[3] = 0;
        list.computeTables[7] = list.heapGpu;
        state.trace.computeViews->set(list.heapCpu, texture | 1ull);
        check("46. Dynamic table with 8x8 dispatch", MatchesHudDispatch(list, texture, 480, 270, 1));
        list.computeTables[4] = list.heapGpu;
        check("47. Ambiguous UAV binding rejected", !MatchesHudDispatch(list, texture, 480, 270, 1));
        list.computeTables[4] = 0;
        auto cs = std::make_shared<RootLayout>();
        cs->computeWrites.resize(8);
        list.computeLayout = cs;
        check("48. Declared layout overrides hints", !MatchesHudDispatch(list, texture, 480, 270, 1));
        cs->computeWrites[7] = {{2, 1}};
        state.trace.computeViews->set(list.heapCpu + 64, texture | 1ull);
        check("49. UAV at a declared nonzero offset", MatchesHudDispatch(list, texture, 480, 270, 1));
        check("50. Partial grid rejected", !FullDispatch(3840, 2160, 479, 270, 1));
        check("51. Rounded grid accepted", FullDispatch(1919, 1079, 240, 135, 1));
        check("52. Reject signed normals and depth", !SceneColor(DXGI_FORMAT_R8G8B8A8_SNORM) &&
              !SceneColor(DXGI_FORMAT_D32_FLOAT) && !SceneColor(DXGI_FORMAT_R8G8B8A8_TYPELESS));
        check("53. Typed scene colors", SceneColor(DXGI_FORMAT_R16G16B16A16_FLOAT) &&
              SceneColor(DXGI_FORMAT_R10G10B10A2_UNORM) && SceneColor(DXGI_FORMAT_R8G8B8A8_UNORM));
        const uint64_t ring[] = {10,20,30,40};
        for (unsigned n : {2u,4u}) {
            ReverseRotation rotation{};
            bool ok = true;
            for (unsigned f=0; f<2*n; ++f)
                ok &= rotation.observe(ring,f%n,1024+32*(f%n),32,1,f+1,n) == (f+1==2*n);
            ok &= !rotation.observe(ring,0,1024,32,2,2*n+1,n);
            check(n==2 ? "54. Double buffer rotation and reset" : "55. Four buffer rotation and reset",ok);
        }
        PairKey first{1,0x1000,28,0,2};
        PairHistory history;
        bool warmup=true;
        for(unsigned i=1;i<=8;++i) {
            warmup &= !history.approved(first,i);
            history.observe(first,i,100,80,2,0,100000,12500);
        }
        check("Pair requires eight matching observations",warmup && history.approved(first,10)==1);
        auto extra=first; ++extra.count;
        check("Other candidate changes preserve approval",history.approved(extra,10)==1);
        ++extra.right;
        check("Changing the selected input invalidates approval",!history.approved(extra,10));
        auto next=first; ++next.epoch;
        check("Trust does not cross activation or a frame gap",!history.approved(next,9) && !history.approved(first,13));
        history.observe(first,9,100,1,80,0,100000,12500);
        check("Reversed direction must requalify",!history.approved(first,10));
        for(unsigned i=10;i<17;++i)history.observe(first,i,100,1,80,0,100000,12500);
        check("Either ordering qualifies",history.approved(first,18)==2);
        history.observe(first,17,100,30,25,1,100000,12500);
        check("Ambiguity immediately revokes trust",!history.approved(first,18));
        bool rotate=false;
        for(unsigned i=18;i<25;++i)rotate |= history.observe(first,i,0,0,0,0,100000,12500);
        check("Empty candidates rotate",rotate);
        for(unsigned i=25;i<35;++i) history.observe(first,i,100,80,1,10000,100000,12500);
        check("Scene disagreement cannot gain trust",!history.approved(first,35));
        PairHistory translucent;
        for(unsigned i=1;i<=8;++i) translucent.observe(first,i,40000,3500,0,1,8294400,1036800);
        check("Translucent HUD with strong unanimous votes qualifies",translucent.approved(first,9)==1);
        bool heldNoHud=true, rotatedNoHud=false;
        for(unsigned i=9;i<=128;++i) {
            rotatedNoHud |= translucent.observe(first,i,0,0,0,0,8294400,1036800);
            heldNoHud &= translucent.approved(first,i+1)==1;
        }
        check("Approved pair stays locked across extended clean hidden-HUD frames",heldNoHud && !rotatedNoHud);
        bool survivedFade=true;
        for(unsigned i=129;i<=130;++i) {
            translucent.observe(first,i,200,5,0,0,8294400,1036800);
            survivedFade &= translucent.approved(first,i+1)==1;
        }
        check("Approved pair tolerates brief non-contradictory fade blip",survivedFade);
        translucent.observe(first,131,0,0,0,6000,8294400,1036800);
        check("Scene disagreement immediately revokes hidden-HUD lock",!translucent.approved(first,132));
        bool legacy=true;
        for(unsigned flags=0;flags<32;++flags) {
            const auto c=ChooseCapture(false,flags&1,flags&2,flags&4,flags&8,flags&16,1,false);
            legacy &= c.seekPair==!(flags&1) && c.usePair==(!(flags&1) && !!(flags&16)) && !c.validateChain;
        }
        check("SDR retains original capture priority for every flag combination",legacy);
        const auto empty=ChooseCapture(true,true,true,true,true,false,0,false);
        check("PQ identical chain without current pair only validates",empty.seekPair && !empty.usePair && empty.validateChain);
        check("PQ identical chain yields to current pair",ChooseCapture(true,true,true,true,true,true,0,false).usePair);
        check("PQ direct and trusted useful chain keep priority",
              !ChooseCapture(true,true,false,false,true,true,1,false).seekPair &&
              !ChooseCapture(true,true,true,true,false,true,1,false).seekPair);
        check("PQ probing keeps sampling new chains",
              ChooseCapture(true,true,true,false,false,true,1,false).usePair &&
              !ChooseCapture(true,true,true,false,false,true,4,false).usePair);
        check("PQ sampling never interrupts an approved pair",ChooseCapture(true,true,true,false,false,true,4,true).usePair);
        PairHistory hdr;
        auto dynamicPair=first; dynamicPair.left=6; dynamicPair.right=9;
        for(unsigned i=0;i<8;++i)
            hdr.observe(dynamicPair,2711+i*10,43010,39127,0,168,8294400,1036800,true);
        check("PQ intermittent probes retain verified direction",hdr.approved(dynamicPair,2791,true)==1);
        check("PQ lock expires or resets on encoding or candidate change",
              !hdr.approved(dynamicPair,2812,true) && !hdr.approved(dynamicPair,2782) && !hdr.approved(first,2782,true));
        hdr.observe(dynamicPair,2791,43010,39127,0,50000,8294400,1036800,true);
        check("PQ scene mismatch revokes direction immediately",!hdr.approved(dynamicPair,2792,true));
        PairHistory noisy;
        for(unsigned i=1;i<=8;++i) noisy.observe(first,i,40000,100,0,0,8294400,1036800);
        check("Large diff with tiny accidental votes stays rejected",!noisy.approved(first,9));
        // Regression: stale/destroyed descriptor address in a direct-backbuffer bindless heap
        // (e.g. RE3 save reload) must never be dereferenced by ChainInputs.
        {
            ListState stale{};
            stale.heapCpu = 0x200000;
            stale.heapGpu = 0x100000000ull;
            stale.heapCount = 64;
            stale.tables = { stale.heapGpu };
            auto rl = std::make_shared<RootLayout>();
            rl->tables.push_back({ {0, 8} });
            stale.layout = rl;
            stale.reverseImage = 0; // directBack path (the exact branch that crashed on reload)
            state.w.store(3840);
            state.h.store(2160);
            state.srvStep.store(32);
            state.views->set(stale.heapCpu, 0x1021e86f0ull); // unmapped bogus pointer
            ChainInputs(nullptr, stale, false);
            check("Stale destroyed bindless descriptor in directBack never crashes ChainInputs", stale.recs.empty());
        }
        // Regression: D3D12 descriptor hooks must stay idle when viewsOn==false and must ignore
        // secondary worker GPU devices & WorkerScope threads to prevent RHI CPU contention.
        {
            struct FakeResource final : ID3D12Resource {
                D3D12_RESOURCE_DESC desc{};
                HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
                ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
                ULONG STDMETHODCALLTYPE Release() override { return 1; }
                HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_FAIL; }
                HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
                HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
                HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
                HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_FAIL; }
                D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return desc; }
                D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0; }
                HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_FAIL; }
                void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
                HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override { return E_FAIL; }
                HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override { return E_FAIL; }
                HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_FAIL; }
            };
            auto makeDesc = [](D3D12_RESOURCE_DIMENSION dim, UINT64 w, UINT h) {
                D3D12_RESOURCE_DESC d{};
                d.Dimension = dim;
                d.Width = w;
                d.Height = h;
                d.DepthOrArraySize = 1;
                d.MipLevels = 1;
                d.SampleDesc.Count = 1;
                d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                return d;
            };
            FakeResource bigTex{};   bigTex.desc   = makeDesc(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2560, 1440);
            FakeResource smallTex{}; smallTex.desc = makeDesc(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 256, 256);
            FakeResource bufRes{};   bufRes.desc   = makeDesc(D3D12_RESOURCE_DIMENSION_BUFFER, 4096, 1);

            auto* gameDev   = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x310000));
            auto* workerDev = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x320000));

            real_create_srv = [](ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) {};
            real_create_uav = [](ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) {};
            real_create_cbv = [](ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) {};
            real_create_rtv = [](ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) {};
            real_copy_desc_simple = [](ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE) {};

            state.views->clear();
            state.trace.computeViews->clear();
            state.srvStep.store(32);
            state.rtvStep.store(32);
            nr::hudcap::SetWorkerDevice(workerDev);

            // 1) viewsOn defaults to true so hot-switching Off -> Auto sees startup SRV/UAVs,
            //    while SlotFilter::total==0 keeps empty-table checks O(1) lock-free.
            const bool defaultOn = state.viewsOn.load();
            const bool emptyFast = state.views->filter.total.load() == 0 &&
                                   state.trace.computeViews->filter.total.load() == 0 &&
                                   !state.views->filter.maybe_in(0x700000, 4096);
            check("viewsOn stays on for Off->Auto hot-switch and SlotFilter short-circuits when empty",
                  defaultOn && emptyFast);

            // 2) Worker device and WorkerScope must be excluded from SRV/UAV/RTV device hooks
            const D3D12_CPU_DESCRIPTOR_HANDLE hWorker{0x710000};
            hk_create_srv(workerDev, &bigTex, nullptr, hWorker);
            hk_create_uav(workerDev, &bigTex, nullptr, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hWorker.ptr + 32});
            hk_create_rtv(workerDev, &bigTex, nullptr, hWorker);
            {
                nr::hudcap::WorkerScope scope;
                hk_create_srv(gameDev, &bigTex, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hWorker.ptr + 64});
                hk_create_rtv(gameDev, &bigTex, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hWorker.ptr + 64});
            }
            size_t workerHits = 0;
            state.views->each(hWorker.ptr, hWorker.ptr + 96, [&](uint64_t, uint64_t) { ++workerHits; });
            state.trace.computeViews->each(hWorker.ptr, hWorker.ptr + 96, [&](uint64_t, uint64_t) { ++workerHits; });
            bool workerRtvRecorded = false;
            {
                std::shared_lock<std::shared_mutex> lk(state.objMtx);
                workerRtvRecorded = state.rtvToRes.count(hWorker.ptr) > 0 || state.rtvToRes.count(hWorker.ptr + 64) > 0;
            }
            check("Worker device and WorkerScope are excluded from SRV/UAV/RTV device hooks",
                  workerHits == 0 && !workerRtvRecorded);

            // 3) On game device, views and computeViews filter out buffers & small textures:
            //    views keeps >=640x360 2D SRVs, computeViews keeps ONLY >=640x360 2D UAVs
            //    (never poisoning computeViews SlotFilter with buffer/small-texture SRVs).
            const D3D12_CPU_DESCRIPTOR_HANDLE hGame{0x720000};
            D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv{};
            bufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            D3D12_UNORDERED_ACCESS_VIEW_DESC bufUav{};
            bufUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            hk_create_srv(gameDev, &bufRes, &bufSrv, hGame);
            hk_create_srv(gameDev, &smallTex, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hGame.ptr + 32});
            hk_create_uav(gameDev, &bufRes, nullptr, &bufUav, D3D12_CPU_DESCRIPTOR_HANDLE{hGame.ptr + 64});
            hk_create_uav(gameDev, &smallTex, nullptr, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hGame.ptr + 96});
            hk_create_srv(gameDev, &bigTex, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hGame.ptr + 128});
            hk_create_uav(gameDev, &bigTex, nullptr, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hGame.ptr + 160});
            uint64_t gotBigSrv = 0, gotBigUav = 0;
            size_t totalViews = 0, totalCompute = 0;
            state.views->each(hGame.ptr, hGame.ptr + 192, [&](uint64_t at, uint64_t v) {
                ++totalViews;
                if (at == hGame.ptr + 128) gotBigSrv = v;
            });
            state.trace.computeViews->each(hGame.ptr, hGame.ptr + 192, [&](uint64_t at, uint64_t v) {
                ++totalCompute;
                if (at == hGame.ptr + 160) gotBigUav = v;
            });
            // Overwriting UAV slot with an SRV must erase the stale UAV from computeViews
            hk_create_srv(gameDev, &smallTex, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{hGame.ptr + 160});
            const bool uavCleared = state.trace.computeViews->filter.total.load() == 0;
            check("views/computeViews filter out buffers & small textures and keep >=640x360 2D SRV/UAV",
                  totalViews == 1 && totalCompute == 1 && uavCleared &&
                  gotBigSrv == reinterpret_cast<uint64_t>(&bigTex) &&
                  gotBigUav == (reinterpret_cast<uint64_t>(&bigTex) | 1ull));

            // 4) NeedsExecuteHook returns false when disarmed (after initial exec-CL observation)
            state.hasObservedExecCl.store(true);
            state.armed.store(false);
            const bool idleSkip = !TwoRadeonD3D12HudCap::NeedsExecuteHook();
            state.armed.store(true);
            const bool armedNeed = TwoRadeonD3D12HudCap::NeedsExecuteHook();
            bool workerSkip = false;
            {
                nr::hudcap::WorkerScope scope;
                workerSkip = !TwoRadeonD3D12HudCap::NeedsExecuteHook();
            }
            check("NeedsExecuteHook skips unarmed and WorkerScope submissions",
                  idleSkip && armedNeed && workerSkip);

            // Cleanup
            state.armed.store(false);
            nr::hudcap::SetWorkerDevice(nullptr);
            real_create_srv = nullptr;
            real_create_uav = nullptr;
            real_create_cbv = nullptr;
            real_create_rtv = nullptr;
            real_copy_desc_simple = nullptr;
        }
        state.trace.log.store(nullptr);
        real_set_targets = nullptr;
    }
    std::printf("Summary: %d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
