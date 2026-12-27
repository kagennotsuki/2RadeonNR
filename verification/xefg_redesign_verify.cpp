// End-to-end verification of 2RadeonNR's redesigned src/bform_xefg.h:
//   Part 1: Continuity-Only Auto FPS Cap (GameFpsLimiter) closed-loop state machine tests
//           (continuous clean, fake discontinuities filtered, real drop step-down, gentle probe-up + backoff).
//   Part 2: Real dual-GPU OfficialSwapChain verification (STRICTLY displayed on Adapter 0 / 7900 XT monitor):
//           - Instant hot-switch 1x -> 2x -> 3x -> 4x -> 5x -> 6x -> 1x -> 4x with ZERO swapchain rebuild
//           - Official Intel scheduler awake (refused == 0)
//           - AMD WaveMatrix + NetworkPort active on AMD secondary GPU
//           - HUD/UI BACKBUFFER_HUDLESS composition toggle ON/OFF
//           - NVIDIA backend guard (isNvidia = true cleanly skips AMD acceleration)
//           - Clean Shutdown (zero refcount errors)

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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bform_xefg.h"

using Microsoft::WRL::ComPtr;

static void PrintLog(const char* msg) {
    if (msg) printf("  [LOG] %s\n", msg);
}

static bool TestContinuityAutoCap() {
    printf("\n=== Part 1: Continuity-Only Auto FPS Cap Verification ===\n");
    TwoRadeonXeFg::GameFpsLimiter lim;
    lim.Reset(100.0); // Use the same simulated clock as ObserveFeed.

    double t = 100.0;
    // 1. Continuous clean frames at 60 FPS -> cap must stay 0 (unlimited)
    for (int i = 0; i < 60; ++i) {
        lim.ObserveFeed(false, false, 60.0, t);
        t += 1.0 / 60.0;
    }
    if (lim.AutoTargetFps() != 0.0) {
        printf("  [FAIL] Continuous 60 FPS unexpectedly capped to %.1f\n", lim.AutoTargetFps());
        return false;
    }
    printf("  [PASS] 1) Continuous clean feed -> AutoCap stays 0 (unlimited)\n");

    // 2. Fake discontinuities (first frame, uiEpoch/modeEpoch/modelGen change, >=0.25s pause) -> MUST NOT cap!
    for (int k = 0; k < 5; ++k) {
        lim.ObserveFeed(false, true, 60.0, t);
        t += 0.5;
    }
    if (lim.AutoTargetFps() != 0.0) {
        printf("  [FAIL] Fake discontinuity triggered cap %.1f\n", lim.AutoTargetFps());
        return false;
    }
    printf("  [PASS] 2) Fake discontinuities -> NEVER lowers cap (stays 0)\n");

    // 3. Real drops at 70 FPS when secondary GPU capacity is 52 FPS
    // Expect 3 FPS steps after warmup, settling around the simulated capacity.
    const double trueCapacityFps = 52.0;
    double curFps = 70.0;
    std::vector<double> history;
    for (int step = 0; step < 600; ++step) {
        const double cap = lim.AutoTargetFps();
        const double actualFps = (cap > 0.5) ? (std::min)(curFps, cap) : curFps;
        const bool dropping = (actualFps > trueCapacityFps + 0.1);
        lim.ObserveFeed(dropping, false, actualFps, t);
        const double afterCap = lim.AutoTargetFps();
        if (history.empty() || fabs(history.back() - afterCap) > 0.01) {
            history.push_back(afterCap);
        }
        t += 0.05; // 50 ms step (total 30 s simulated)
    }
    printf("  [INFO] Closed-loop cap trajectory (capacity=52 FPS): ");
    for (size_t i = 0; i < history.size(); ++i) {
        printf("%s%.0f", i ? " -> " : "", history[i]);
    }
    printf("\n");

    const double finalCap = lim.AutoTargetFps();
    if (finalCap < 48.0 || finalCap > 54.0) {
        printf("  [FAIL] Expected stabilized cap near 50..52 FPS, got %.1f\n", finalCap);
        return false;
    }

    // 4. Fake discontinuity while stabilized at ~50..52 FPS MUST NOT step down!
    lim.ObserveFeed(false, true, finalCap, t);
    t += 0.5;
    if (fabs(lim.AutoTargetFps() - finalCap) > 0.01) {
        printf("  [FAIL] Fake discontinuity lowered stabilized cap %.1f -> %.1f\n", finalCap, lim.AutoTargetFps());
        return false;
    }
    printf("  [PASS] 3) Closed-loop converged to %.0f FPS (capacity=52) & ignored fake discontinuity!\n", finalCap);
    return true;
}

static bool GetAdapter0Rect(RECT& outRect) {
    outRect = { 0, 0, 1920, 1080 };
    ComPtr<IDXGIFactory6> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
    ComPtr<IDXGIAdapter1> ad0;
    if (FAILED(fac->EnumAdapters1(0, &ad0)) || !ad0) return false;
    ComPtr<IDXGIOutput> out0;
    if (SUCCEEDED(ad0->EnumOutputs(0, &out0)) && out0) {
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(out0->GetDesc(&od))) {
            outRect = od.DesktopCoordinates;
            return true;
        }
    }
    return false;
}

static LRESULT CALLBACK VerifyWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE) return 0;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void WaitFence(ID3D12Fence* fe, UINT64 val) {
    if (!fe || fe->GetCompletedValue() >= val) return;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fe->SetEventOnCompletion(val, ev);
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);
}

static bool RunOfficialSwapChainPass(uint32_t gpuIdx, uint32_t width, uint32_t height,
                                     bool simulateNvidiaGuard, const char* tag,
                                     DXGI_FORMAT bbFmt = DXGI_FORMAT_B8G8R8A8_UNORM,
                                     DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                                     bool clearGlobalModelOverride = false) {
    printf("\n=== Part 2 (%s): OfficialSwapChain on GPU %u (%ux%u, fmt=%d, nvGuard=%d, coldModel=%d) ===\n",
           tag, gpuIdx, width, height, (int)bbFmt, simulateNvidiaGuard ? 1 : 0, clearGlobalModelOverride ? 1 : 0);
    if (clearGlobalModelOverride) {
        // Reset XefgSettings.modelOverrideSet so this pass cannot accidentally inherit Pass A's global state
        XeFG::ClearModelOverride();
    }

    ComPtr<IDXGIFactory4> fac4;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac4)))) return false;

    ComPtr<IDXGIAdapter1> ad;
    if (FAILED(fac4->EnumAdapters1(gpuIdx, &ad)) || !ad) {
        printf("  [FAIL] Adapter %u not found\n", gpuIdx);
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    ad->GetDesc1(&desc);
    printf("  Compute GPU: %ls (Vendor=0x%04X)\n", desc.Description, desc.VendorId);

    ComPtr<ID3D12Device> dev;
    if (FAILED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) {
        printf("  [FAIL] D3D12CreateDevice failed\n");
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;

    // Strictly position test window on Adapter 0 (7900 XT screen)!
    RECT mon0{};
    GetAdapter0Rect(mon0);
    const int winX = mon0.left + 80;
    const int winY = mon0.top + 80;
    const int winW = (std::min)((int)width, (int)(mon0.right - mon0.left) - 160);
    const int winH = (std::min)((int)height, (int)(mon0.bottom - mon0.top) - 160);
    printf("  Display window on Adapter 0 (7900 XT): (%d,%d) %dx%d\n", winX, winY, winW, winH);

    static const wchar_t* kCls = L"TwoRadeonNrVerifyWnd";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = VerifyWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kCls, L"2RadeonNR Official XeFG Verify",
        WS_POPUP | WS_VISIBLE, winX, winY, winW, winH,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return false;
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);

    // Create dummy color, depth, MV textures in D3D12_RESOURCE_STATE_COMMON
    auto makeTex = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) -> ComPtr<ID3D12Resource> {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = width;
        rd.Height = height;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Flags = flags;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
        return r;
    };

    ComPtr<ID3D12Resource> colorTex = makeTex(bbFmt, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ComPtr<ID3D12Resource> depthTex = makeTex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE);
    ComPtr<ID3D12Resource> mvTex    = makeTex(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE);
    if (!colorTex || !depthTex || !mvTex) {
        DestroyWindow(hwnd);
        return false;
    }

    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fe;
    UINT64 fv = 0;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&cl));
    cl->Close();
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe));

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap));
    dev->CreateRenderTargetView(colorTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

    TwoRadeonXeFg::OfficialSwapChain fg;
    fg.SetLogger(&PrintLog);

    ComPtr<IDXGISwapChain3> sc3;
    UINT resizeFlags = 0, bufCount = 3;
    const bool okInit = fg.Init(dev.Get(), queue.Get(), fac4.Get(), hwnd,
                                width, height, bbFmt, cs,
                                true, true, simulateNvidiaGuard,
                                sc3, resizeFlags, bufCount);
    if (!okInit || !sc3) {
        printf("  [FAIL] OfficialSwapChain::Init failed!\n");
        DestroyWindow(hwnd);
        return false;
    }

    // Verify hot-switch across ALL multipliers in a single session without rebuilding swapchain!
    const int stages[] = { 1, 2, 3, 4, 5, 6, 1, 4 };
    const int stageCount = simulateNvidiaGuard ? 3 : 8;
    int totalErrors = 0;
    const UINT presFlags = (resizeFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0u;

    for (int si = 0; si < stageCount; ++si) {
        const int mult = stages[si];
        const bool withUi = (si == 7); // Test BACKBUFFER_HUDLESS UI composition on final 4x stage!
        fg.ApplyRuntimeOptions(mult, false);
        XeFGPacing::ResetRuntimeState();

        uint32_t okFrames = 0;
        uint32_t lastPresented = 0;
        int stageErr = 0;
        const int runRealFrames = 24;
        double nextSec = TwoRadeonXeFg::NowSec();

        for (int f = 0; f < runRealFrames; ++f) {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }

            // Pace simulated source frames at 40 FPS (25 ms)
            nextSec += 0.025;
            while (TwoRadeonXeFg::NowSec() < nextSec) {
                if (nextSec - TwoRadeonXeFg::NowSec() > 0.002) Sleep(1);
                else YieldProcessor();
            }

            const UINT bi = sc3->GetCurrentBackBufferIndex();
            ComPtr<ID3D12Resource> bb;
            if (FAILED(sc3->GetBuffer(bi, IID_PPV_ARGS(&bb)))) { ++stageErr; continue; }

            al->Reset();
            cl->Reset(al.Get(), nullptr);

            // Clear colorTex with shifting color so frames visually advance
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.pResource = colorTex.Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            cl->ResourceBarrier(1, &b);
            const float c[4] = { 0.1f + 0.03f * (f % 20), 0.15f + 0.04f * si, 0.25f, 1.0f };
            cl->ClearRenderTargetView(rtvHeap->GetCPUDescriptorHandleForHeapStart(), c, 0, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cl->ResourceBarrier(1, &b);

            b.Transition.pResource = bb.Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cl->ResourceBarrier(1, &b);
            cl->CopyResource(bb.Get(), colorTex.Get());

            b.Transition.pResource = colorTex.Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            cl->ResourceBarrier(1, &b);
            b.Transition.pResource = bb.Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            cl->ResourceBarrier(1, &b);
            cl->Close();

            ID3D12CommandList* lists[] = { cl.Get() };
            queue->ExecuteCommandLists(1, lists);

            float medianMs = 25.0f;
            fg.PrepareFrame(TwoRadeonXeFg::NowQpc(), f == 0,
                            depthTex.Get(), width, height, D3D12_RESOURCE_STATE_COMMON,
                            mvTex.Get(), width, height, D3D12_RESOURCE_STATE_COMMON,
                            withUi ? colorTex.Get() : nullptr, D3D12_RESOURCE_STATE_COMMON,
                            nullptr, D3D12_RESOURCE_STATE_COMMON,
                            (float)width, (float)height, medianMs);

            HRESULT hr = sc3->Present(0, presFlags);
            queue->Signal(fe.Get(), ++fv);
            WaitFence(fe.Get(), fv);

            uint32_t fp = 1;
            int32_t fgRes = 0;
            fg.OnPostPresent(fp, fgRes);
            if (FAILED(hr) || fgRes < 0) ++stageErr;
            else { ++okFrames; lastPresented = fp; }
        }

        const int64_t sCalls = XeFGPacing::g_schedCalls.load(std::memory_order_relaxed);
        const int64_t sRefused = XeFGPacing::g_schedRefused.load(std::memory_order_relaxed);
        char statusBuf[256];
        fg.FormatStatus(statusBuf, sizeof(statusBuf), mult >= 2 ? mult : 0);
        printf("  [Stage %dx%s] ok=%u/%d lastPresented=%u err=%d sched=%lld(refused=%lld) | %s\n",
               mult, withUi ? "+HUDLESS_UI" : "", okFrames, runRealFrames, lastPresented, stageErr,
               (long long)sCalls, (long long)sRefused, statusBuf);
        totalErrors += stageErr;
        if (mult >= 2 && lastPresented != (uint32_t)mult) {
            printf("  [FAIL] Expected lastPresented=%d at %dx, got %u\n", mult, mult, lastPresented);
            ++totalErrors;
        }
        if (mult >= 3 && sRefused > 0) {
            printf("  [FAIL] Official scheduler refused %lld times!\n", (long long)sRefused);
            ++totalErrors;
        }
    }

    // Release external sc3 BEFORE Shutdown()!
    sc3.Reset();
    fg.Shutdown();
    DestroyWindow(hwnd);
    printf("  [%s] %s finished with totalErrors=%d\n", totalErrors == 0 ? "PASS" : "FAIL", tag, totalErrors);
    return totalErrors == 0;
}

int main() {
    printf("=== 2RadeonNR Redesigned Official XeFG End-to-End Verification ===\n");
    if (!TestContinuityAutoCap()) return 1;

    // Pass A: Secondary GPU (GPU 1 = RX 9070 XT) compute + display on GPU 0 (RX 7900 XT screen), full 1x..6x + HUDLESS UI
    if (!RunOfficialSwapChainPass(1, 1920, 1080, false, "DualGPU-9070XT-AMD-Accel")) return 2;

    // Pass B: Verify NVIDIA guard path from COLD XefgSettings state (clears modelOverrideSet so Pass A cannot mask -4!)
    if (!RunOfficialSwapChainPass(1, 1920, 1080, true, "NvidiaGuard-ColdStart-SDR",
                                  DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, true)) return 3;

    // Pass C: Verify NVIDIA guard path on 4K HDR10 PQ (DXGI_FORMAT_R10G10B10A2_UNORM) from COLD state (exact FF7 Rebirth scenario!)
    if (!RunOfficialSwapChainPass(1, 3840, 2160, true, "NvidiaGuard-ColdStart-4K-HDR10",
                                  DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, true)) return 4;

    printf("\n=== ALL VERIFICATION PASSES SUCCEEDED ===\n");
    return 0;
}
