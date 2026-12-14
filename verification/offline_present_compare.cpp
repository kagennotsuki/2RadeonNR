// Offline comparison host:
// 1. DComp composition swapchain vs HwndOverlay (Lossless-Scaling-style independent HWND + CreateSwapChainForHwnd)
// 2. Staged isolation benchmark T0..T7 (render -> capture -> xfer -> decode/ds -> NR -> compose -> present -> fetch policy)
// 3. NR-off, NR 1x, and XeFG 3x / 4x modes with top-left NR HUD enabled.
#define main SyntheticPresentOnly
#include "dual_present_probe.cpp"
#undef main
#include <atomic>
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include "nr_core_extensions.h"

static std::atomic<unsigned> g_cmpRan{0}, g_cmpPassthrough{0};
static bool offlineCmpProduced() {
    bool success = NgxBackendProducedOutput();
    (success ? g_cmpRan : g_cmpPassthrough).fetch_add(1, std::memory_order_relaxed);
    return success;
}
#define NgxBackendProducedOutput offlineCmpProduced
#include "ffx_core_reuse.cpp"
#undef NgxBackendProducedOutput

extern "C" void NgxBackendShutdown();

namespace OfflineCmp {
struct Params72 { void* tex[6]; float jx, jy, exp; UINT reset, w, h; };
static_assert(sizeof(Params72) == 72);
static int dispatched(void*, void*, const void*) { return 0; }
void need(bool b, const char* msg) { if (!b) throw runtime_error(msg); }

struct Host {
    Lane& a;
    ComPtr<ID3D12Resource> stage[2], guide[3];
    ComPtr<ID3D12CommandAllocator> al[2];
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Fence> fence;
    UINT step = 0; UINT64 serial = 0;
    double capture = 0, slotWait = 0, dispatchTime = 0, kickTime = 0;

    Host(Lane& lane) : a(lane) {
        auto d = a.dev.Get(); auto td = a.bb[0]->GetDesc();
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        OK(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        step = d->GetDescriptorHandleIncrementSize(hd.Type);
        td.Flags = D3D12_RESOURCE_FLAG_NONE;
        for (int i = 0; i < 2; i++) {
            OK(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al[i])));
            OK(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&stage[i])));
        }
        OK(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        OK(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0].Get(), nullptr, IID_PPV_ARGS(&cl)));
        OK(cl->Close());
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; td.Width = 1920; td.Height = 1080;
        DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT};
        for (UINT j = 0; j < 3; j++) {
            td.Format = formats[j];
            OK(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&guide[j])));
        }
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        for (int i = 0; i < 2; i++) {
            d->CreateShaderResourceView(stage[i].Get(), nullptr, cpu); cpu.ptr += step;
            for (auto& g : guide) { d->CreateUnorderedAccessView(g.Get(), nullptr, nullptr, cpu); cpu.ptr += step; }
        }
        D3D12_DESCRIPTOR_RANGE ranges[] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 1}
        };
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rs{1, &param};
        ComPtr<ID3DBlob> blob, cs;
        OK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
        OK(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
        const char* shader = R"(
Texture2D<float4> img:register(t0);
RWTexture2D<float4> color:register(u0);
RWTexture2D<float2> mv:register(u1);
RWTexture2D<float> depth:register(u2);
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 uint2 p=id.xy*2;
 float4 c=(img[p]+img[p+uint2(1,0)]+img[p+uint2(0,1)]+img[p+1])*.25;
 color[id.xy]=c;mv[id.xy]=float2(0,0);depth[id.xy]=.1+.7*id.y/1080.;
})";
        OK(D3DCompile(shader, strlen(shader), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, nullptr));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        OK(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
    }

    // doProxy: run ProxyExecute (capture/pack on main GPU)
    // doHandoff: run AmdNrBbHandoff (cross-GPU copy + ring handoff to worker)
    void frame(bool doPresentA, bool doProxy, bool doHandoff) {
        pump(); a.draw();
        double t = now(); UINT i = UINT(serial % 2);
        if (serial >= 2) need(WaitFenceBounded(fence.Get(), serial - 1, 5000), "capture fence timeout");
        slotWait = now() - t;
        auto b = a.bb[a.swap->GetCurrentBackBufferIndex()].Get();
        auto s = stage[i].Get();
        OK(al[i]->Reset()); OK(cl->Reset(al[i].Get(), pso.Get())); auto c = cl.Get();
        constexpr auto common = D3D12_RESOURCE_STATE_COMMON,
                       uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Barrier(c, b, common, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(c, s, common, D3D12_RESOURCE_STATE_COPY_DEST);
        c->CopyResource(s, b);
        Barrier(c, b, D3D12_RESOURCE_STATE_COPY_SOURCE, common);
        Barrier(c, s, D3D12_RESOURCE_STATE_COPY_DEST, srv);
        for (auto& g : guide) Barrier(c, g.Get(), common, uav);
        auto h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += 4ull * i * step;
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        c->SetDescriptorHeaps(1, heaps); c->SetComputeRootSignature(root.Get());
        c->SetComputeRootDescriptorTable(0, h); c->Dispatch(240, 135, 1);
        for (auto& g : guide) Barrier(c, g.Get(), uav, common);
        Barrier(c, s, srv, common);

        Params72 p{{guide[0].Get(), guide[1].Get(), guide[2].Get(), nullptr, nullptr, s}, 0, 0, 1, UINT(g_frame == 0), 1920, 1080};
        AdapterFrameDesc ad{};
        ad.contextToken = this; ad.commandList = c;
        ad.renderSize = {1920, 1080}; ad.upscaleSize = {3840, 2160};
        ad.color.resource = p.tex[0]; ad.motionVectors.resource = p.tex[1];
        ad.depth.resource = p.tex[2]; ad.output.resource = s;
        ad.reset = !serial; ad.mvScaleX = 1; ad.mvScaleY = 1;
        ad.exposure.valid = ad.reactive.valid = ad.transparencyAndComposition.valid = false;

        double before = now();
        if (doProxy) need(ProxyExecute(this, c, &p, 1.f, &ad) == 0 && !g_hardFail, "ProxyExecute failed");
        dispatchTime = now() - before;
        OK(c->Close()); ID3D12CommandList* lists[] = {c};
        a.q->ExecuteCommandLists(1, lists);

        OK(cl->Reset(al[i].Get(), nullptr)); OK(cl->Close());
        before = now();
        if (doHandoff) need(AmdNrBbHandoff(c, s, UINT(serial + 1)) != 0, "handoff failed");
        a.q->ExecuteCommandLists(1, lists);
        OK(a.q->Signal(fence.Get(), ++serial));
        kickTime = now() - before;
        capture = now() - t;
        if (doPresentA) a.present();
    }
};

struct Counts {
    unsigned produced = g_cmpRan.load(), bypass = g_cmpPassthrough.load();
    UINT shown = 0;
    LONG incomplete = g_r28CntNoComp, recycled = g_r28CntReclaimReady, done = g_r28CntAckWater, drop = g_r28CntDropFull;
    int worker = g_worker.processed.load();
    uint32_t presSkip = g_bpStatPresSkip.load(std::memory_order_relaxed);
    Counts() { if (g_bpSc) g_bpSc->GetLastPresentCount(&shown); }
};

void shutdown() {
    { lock_guard lock(g_worker.m); g_worker.quit = true; }
    g_worker.cv.notify_all();
    if (g_worker.th.joinable()) {
        double start = now();
        for (;;) {
            { lock_guard lock(g_worker.m); if (g_worker.exited) break; }
            if (now() - start > 12000) throw runtime_error("worker exit timeout");
            pump(); Sleep(1);
        }
        g_worker.th.join();
    }
    if (g_worker.q && g_worker.fe) {
        OK(g_worker.q->Signal(g_worker.fe.Get(), ++g_worker.fv));
        need(WaitFenceBounded(g_worker.fe.Get(), g_worker.fv, 10000), "worker drain");
    }
    BformDrainPresentForResize();
    BformResetWorkerResources();
    NgxBackendShutdown();
}

struct Options {
    int render = -1, worker = -1;
    bool listOnly = false;
    bool hwndOverlay = false;
    bool staged = false;
    bool quick = false;
    int xefgMult = 0;
    int fixedLoops = 0;
    double measureSec = 6.0;
    string csvPath = "summary.csv";
};

Options parseArgs(int argc, char** argv) {
    Options opt;
    vector<string> pos;
    for (int i = 1; i < argc; i++) {
        string a = argv[i];
        if (a == "--list") opt.listOnly = true;
        else if (a == "--staged") opt.staged = true;
        else if (a == "--quick") { opt.quick = true; opt.measureSec = 1.5; }
        else if (a == "--mode" && i + 1 < argc) {
            string m = argv[++i];
            opt.hwndOverlay = (m == "hwnd" || m == "overlay");
        } else if (a == "--xefg" && i + 1 < argc) {
            opt.xefgMult = stoi(argv[++i]);
        } else if (a == "--loops" && i + 1 < argc) {
            opt.fixedLoops = stoi(argv[++i]);
        } else if (a == "--sec" && i + 1 < argc) {
            opt.measureSec = stod(argv[++i]);
        } else if (a == "--csv" && i + 1 < argc) {
            opt.csvPath = argv[++i];
        } else {
            pos.push_back(a);
        }
    }
    if (pos.size() >= 2) { opt.render = stoi(pos[0]); opt.worker = stoi(pos[1]); }
    return opt;
}

void runSegment(Host& host, Lane& a, FILE* csv, const char* stageName, const char* modeName, int xefgMult,
                bool doProxy, bool doHandoff, bool presentA, int warmupFrames, double measureSec) {
    for (int k = 0; k < warmupFrames; k++) host.frame(presentA, doProxy, doHandoff);
    size_t first = a.rows.size();
    vector<double> ends, capture, dt, pres, waits, dispatch, kicks;
    Counts pre;
    double start = now();
    do {
        host.frame(presentA, doProxy, doHandoff);
        ends.push_back(now() - start);
        capture.push_back(host.capture);
        waits.push_back(host.slotWait);
        dispatch.push_back(host.dispatchTime);
        kicks.push_back(host.kickTime);
    } while (ends.back() < measureSec * 1000.0);
    Counts post;
    auto gpu = NrGpuTiming::eval.snapshot();
    a.drain();

    double ga = 0, wa = 0;
    size_t n = ends.size();
    for (size_t i = 0; i < n; i++) {
        const auto& x = a.rows[first + i];
        ga += x.gpu; wa += x.wait;
        pres.push_back(x.present);
        dt.push_back(ends[i] - (i ? ends[i - 1] : 0));
    }
    double sec = ends.back() / 1000.0;
    double meanMs = ends.back() / n;
    double srcFps = n / sec;
    double outFps = (post.shown >= pre.shown) ? ((post.shown - pre.shown) / sec) : 0.0;
    double p95Frame = p95(dt);
    double renderGpu = ga / n;
    double waitCpu = wa / n;
    double capP95 = p95(capture);
    double presP95 = p95(pres);
    double slotP95 = p95(waits);

    printf("STAGE=%-10s mode=%-11s xefg=%dx n=%-4zu srcFPS=%6.2f outFPS=%6.2f mean=%6.3f p95=%6.3f renderGPU=%6.3f waitCPU=%6.3f slotWaitP95=%6.3f NRavg=%6.3f NRp95=%6.3f noComp=%-4ld reclaim=%-4ld ack=%-4ld drop=%-3ld proc=%-4d prod=%-4u tearing=%d sc=%p\n",
        stageName, modeName, xefgMult <= 1 ? 1 : xefgMult, n, srcFps, outFps, meanMs, p95Frame,
        renderGpu, waitCpu, slotP95, gpu.avg, gpu.p95,
        post.incomplete - pre.incomplete, post.recycled - pre.recycled, post.done - pre.done, post.drop - pre.drop,
        post.worker - pre.worker, post.produced - pre.produced, int(g_bpAllowTearing), g_bpSc.Get());

    if (csv) {
        fprintf(csv, "%s,%s,%d,%zu,%.3f,%.2f,%.2f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%ld,%ld,%ld,%ld,%d,%u,%u,%d,%p\n",
            stageName, modeName, xefgMult <= 1 ? 1 : xefgMult, n, sec, srcFps, outFps, meanMs, p95Frame,
            renderGpu, waitCpu, capP95, presP95, slotP95, gpu.avg, gpu.p95,
            post.incomplete - pre.incomplete, post.recycled - pre.recycled, post.done - pre.done, post.drop - pre.drop,
            post.worker - pre.worker, post.produced - pre.produced, post.bypass - pre.bypass,
            int(g_bpAllowTearing), g_bpSc.Get());
        fflush(csv);
    }
}

int run(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDPIAware();
    Options opt = parseArgs(argc, argv);

    ComPtr<IDXGIFactory5> fac;
    OK(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));
    BOOL tear = FALSE;
    OK(fac->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear)));
    flags = tear ? DXGI_PRESENT_ALLOW_TEARING : 0;

    vector<Card> cards;
    int worker = opt.worker, render = opt.render;
    for (UINT i = 0;; i++) {
        Card c; HRESULT hr = fac->EnumAdapters1(i, &c.ad);
        if (hr == DXGI_ERROR_NOT_FOUND) break; OK(hr);
        OK(c.ad->GetDesc1(&c.desc)); auto& d = c.desc;
        for (UINT j = 0;; j++) {
            ComPtr<IDXGIOutput> o; hr = c.ad->EnumOutputs(j, &o);
            if (hr == DXGI_ERROR_NOT_FOUND) break; OK(hr);
            DXGI_OUTPUT_DESC out{}; OK(o->GetDesc(&out));
            if (!out.AttachedToDesktop) continue;
            c.area = out.DesktopCoordinates;
            if (c.area.left == 0 && c.area.top == 0) { c.primary = true; break; }
        }
        printf("%u %ls %04x:%04x LUID=%08x:%08x VRAM=%lluMiB primary=%d desktop=%ldx%ld\n",
            i, d.Description, d.VendorId, d.DeviceId,
            unsigned(d.AdapterLuid.HighPart), d.AdapterLuid.LowPart,
            d.DedicatedVideoMemory >> 20, c.primary, c.area.right - c.area.left, c.area.bottom - c.area.top);
        c.bus = NrIdentity::queryBus(d.AdapterLuid);
        cards.push_back(c);
        if (worker < 0 && c.primary) worker = int(i);
    }
    if (opt.listOnly) return 0;

    if (worker < 0 || worker >= int(cards.size()) || IsRectEmpty(&cards[worker].area))
        throw runtime_error("Worker must own a desktop monitor");
    if (render < 0) {
        for (int i = 0; i < int(cards.size()); i++) {
            if (i != worker && (!cards[i].bus.known || cards[i].bus.pci) &&
                cards[i].desc.DedicatedVideoMemory >= (2ull << 30) &&
                !(cards[i].desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                render = i; break;
            }
        }
    }
    need(render >= 0 && render != worker && render < int(cards.size()), "Need two distinct GPUs");

    const char* modeName = opt.hwndOverlay ? "HwndOverlay" : "DComp";
    printf("CONFIG render=%d worker=%d mode=%s xefg=%d staged=%d quick=%d sec=%.1f tearingSupport=%d\n",
        render, worker, modeName, opt.xefgMult, int(opt.staged), int(opt.quick), opt.measureSec, int(tear));

    auto r = cards[worker].area;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (opt.quick) { w = min(w, 1280); h = min(h, 720); }
    window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"Offline NR Compare",
        WS_POPUP, r.left, r.top, w, h, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    need(window != nullptr, "CreateWindow failed");

    Lane a; a.init(fac.Get(), cards[render], window);
    ShowWindow(window, SW_SHOWNOACTIVATE); pump();

    if (opt.fixedLoops > 0) {
        a.loops = UINT(clamp(opt.fixedLoops, 1, 4096));
    } else {
        a.loops = 64;
        for (int j = 0; j < 4; j++) {
            for (int i = 0; i < 20; i++) { pump(); a.draw(); a.present(); }
            a.drain();
            double ms = 0;
            for (size_t i = a.rows.size() - 12; i < a.rows.size(); i++) ms += a.rows[i].gpu / 12.0;
            a.loops = UINT(clamp(a.loops * clamp(16.0 / max(ms, 0.01), 0.25, 6.0), 1.0, 4096.0));
        }
    }
    printf("calibrated loops=%u window=%dx%d\n", a.loops, w, h);

    Host host(a);
    FILE* csv = nullptr;
    need(!fopen_s(&csv, opt.csvPath.c_str(), "w") && csv, "cannot open summary CSV");
    fprintf(csv, "stage,mode,xefg,frames,sec,sourceFPS,outputFPS,frameMeanMs,frameP95Ms,renderGpuMs,renderWaitMs,captureCpuP95Ms,presentCpuP95Ms,slotWaitP95Ms,nrAvg120Ms,nrP95Ms,noComp,reclaim,ack,drop,processed,produced,bypass,tearing,scPtr\n");

    const int warm = opt.quick ? 20 : 60;
    // T0: NR-off baseline (render + guide generation + main GPU present)
    runSegment(host, a, csv, "T0_NR_OFF", modeName, 1, false, false, true, warm, opt.measureSec);

    // Initialize NR worker with selected presentation mode & XeFG multiplier
    DiagLogInit();
    g_gameHwnd = window;
    g_realDispatchFn = reinterpret_cast<void*>(&dispatched);
    SetEnvironmentVariableW(L"DLSS5_MULTI_PASS", L"1");
    SetEnvironmentVariableW(L"NR_PRESENT_MODE", opt.hwndOverlay ? L"hwnd" : L"dcomp");
    EnsureStartupSavedParamsLoaded();
    g_bpUseHwndOverlay = opt.hwndOverlay;
    g_nrOn = true;
    g_hudOn = true;
    g_xefgMult.store(opt.xefgMult, std::memory_order_relaxed);
    g_xefgFpsCapMode = 0;
    g_nrScaleMode = 0;
    g_diagSkipNgxEval = false;
    g_diagForceFifo = -1;
    UiGateInit(0, 200);
    AmdNrSetSwapChainHdrInfo(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 0);
    AmdNrSetPresentQueue(a.q.Get());

    double begin = now();
    for (int j = 0;; j++) {
        host.frame(true, true, true);
        if (!j) {
            auto id = g_worker.dev->GetAdapterLuid(), want = cards[worker].desc.AdapterLuid;
            need(id.LowPart == want.LowPart && id.HighPart == want.HighPart, "Worker LUID mismatch");
        }
        auto stat = NrGpuTiming::eval.snapshot();
        if (j % 120 == 0) printf("warmup %d processed=%d gpuN=%u overlay=%ld mode=%s sc=%p tearing=%d\n",
            j, g_worker.processed.load(), stat.count, g_overlayApplied, modeName, g_bpSc.Get(), int(g_bpAllowTearing));
        const unsigned wantWarmSamples = opt.quick ? 30u : 120u;
        if (stat.count >= wantWarmSamples && g_overlayApplied && g_bPresTick > 0) break;
        need(now() - begin < 90000 && !(j > 220 && g_xqFv2 == 0), "no sustained NR output");
    }

    if (opt.staged) {
        // T1: + main GPU capture/pack only (no cross-GPU handoff)
        BformPresentShow(false);
        g_bformStage = 2;
        runSegment(host, a, csv, "T1_CAPTURE", modeName, 1, true, false, true, warm, opt.measureSec);

        // T2: + cross-GPU transfer & sync (worker acks without decode/NR/compose/present)
        g_bformStage = 2;
        g_diagSkipNgxEval = true;
        runSegment(host, a, csv, "T2_XFER", modeName, 1, true, true, true, warm, opt.measureSec);

        // T3: + secondary GPU decode & downsample (skip NR eval)
        g_bformStage = 3;
        g_diagSkipNgxEval = true;
        runSegment(host, a, csv, "T3_DEC_DS", modeName, 1, true, true, true, warm, opt.measureSec);

        // T4: + NR inference (skip compose/upscale/present)
        g_bformStage = 3;
        g_diagSkipNgxEval = false;
        runSegment(host, a, csv, "T4_NR_EVAL", modeName, 1, true, true, true, warm, opt.measureSec);

        // T5: + residual compose & 4K upscale (skip present)
        g_bformStage = 5;
        g_diagSkipNgxEval = false;
        runSegment(host, a, csv, "T5_COMPOSE", modeName, 1, true, true, true, warm, opt.measureSec);

        // T6: + secondary GPU present (full pipeline)
        g_bformStage = 6;
        g_diagForceFifo = 0;
        BformPresentShow(true);
        runSegment(host, a, csv, "T6_PRESENT", modeName, opt.xefgMult, true, true, true, warm, opt.measureSec);

        // T7: fetch policy comparison (latest-first vs FIFO)
        g_diagForceFifo = 0;
        runSegment(host, a, csv, "T7_LATEST", modeName, opt.xefgMult, true, true, true, warm, opt.measureSec);
        g_diagForceFifo = 1;
        runSegment(host, a, csv, "T7_FIFO", modeName, opt.xefgMult, true, true, true, warm, opt.measureSec);
        g_diagForceFifo = -1;
    } else {
        g_bformStage = 6;
        g_diagSkipNgxEval = false;
        g_diagForceFifo = -1;
        BformPresentShow(true);
        const char* tag = (opt.xefgMult >= 2) ? (opt.xefgMult == 3 ? "NR_XEFG3X" : (opt.xefgMult == 4 ? "NR_XEFG4X" : "NR_XEFG")) : "NR_1X";
        runSegment(host, a, csv, tag, modeName, opt.xefgMult, true, true, true, warm, opt.measureSec);
    }

    // Verify NR-off teardown / overlay hide restores baseline cleanly
    BformPresentShow(false);
    g_nrOn = false;
    runSegment(host, a, csv, "T0_OFF_END", modeName, 1, false, false, true, warm, opt.quick ? 1.5 : 4.0);

    fclose(csv);
    shutdown();
    DestroyWindow(window);
    puts("PASS");
    return 0;
}
} // namespace OfflineCmp

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    try { return OfflineCmp::run(argc, argv); }
    catch (const std::exception& e) {
        fprintf(stderr, "FAIL: %s\n", e.what());
        fflush(nullptr);
        ExitProcess(1);
    }
}
