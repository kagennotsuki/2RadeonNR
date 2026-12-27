#pragma once
// Self-contained, thread-safe D3D12 corner HUD overlay + rolling FPS counter for 2RadeonNR.
// Renders directly onto any swapchain backbuffer (SDR / HDR10 PQ / scRGB FP16) with a single
// root-CBV fullscreen-clipped DrawInstanced(3, 1, 0, 0) pass — zero ImGui context contention,
// zero descriptor heap switches, zero cursor/input capture.

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace TwoRadeonHud {

using Microsoft::WRL::ComPtr;

// Thread-safe rolling-window FPS counter (updates every ~250ms, decays to 0 after 1.5s idle)
class FpsCounter {
public:
    void Tick() { TickN(1); }

    void TickN(int n) {
        if (n < 1) n = 1;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const int64_t fq = Freq();
        std::lock_guard<std::mutex> lk(mtx_);
        if (lastQpc_ != 0 && now.QuadPart > lastQpc_) {
            const double dtMs = (double)(now.QuadPart - lastQpc_) * 1000.0 / (double)fq;
            if (dtMs > 0.05 && dtMs < 2000.0) {
                const double perFrameMs = dtMs / (double)n;
                emaMs_ = (emaMs_ <= 0.0) ? perFrameMs : (emaMs_ * 0.85 + perFrameMs * 0.15);
            }
        }
        lastQpc_ = now.QuadPart;
        if (winStartQpc_ == 0) {
            winStartQpc_ = now.QuadPart;
            winFrames_ = 0;
        }
        winFrames_ += n;
        const double winSec = (double)(now.QuadPart - winStartQpc_) / (double)fq;
        if (winSec >= 0.25) {
            const double instFps = (double)winFrames_ / winSec;
            const double prev = fps_.load(std::memory_order_relaxed);
            const double sm = (prev <= 0.1) ? instFps : (prev * 0.45 + instFps * 0.55);
            fps_.store(sm, std::memory_order_relaxed);
            frameMs_.store(emaMs_ > 0.0 ? emaMs_ : (1000.0 / (std::max)(sm, 1.0)), std::memory_order_relaxed);
            winStartQpc_ = now.QuadPart;
            winFrames_ = 0;
        }
    }

    void Reset() {
        std::lock_guard<std::mutex> lk(mtx_);
        lastQpc_ = 0;
        winStartQpc_ = 0;
        winFrames_ = 0;
        emaMs_ = 0.0;
        fps_.store(0.0, std::memory_order_relaxed);
        frameMs_.store(0.0, std::memory_order_relaxed);
    }

    double Fps() const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const int64_t last = lastQpc_;
        if (last == 0) return 0.0;
        if ((double)(now.QuadPart - last) / (double)Freq() > 1.5) return 0.0;
        return fps_.load(std::memory_order_relaxed);
    }

    double FrameMs() const {
        if (Fps() <= 0.0) return 0.0;
        return frameMs_.load(std::memory_order_relaxed);
    }

private:
    static int64_t Freq() {
        static int64_t f = [] {
            LARGE_INTEGER li{};
            QueryPerformanceFrequency(&li);
            return li.QuadPart ? li.QuadPart : 10000000LL;
        }();
        return f;
    }

    std::mutex mtx_;
    int64_t lastQpc_ = 0;
    int64_t winStartQpc_ = 0;
    int winFrames_ = 0;
    double emaMs_ = 0.0;
    std::atomic<double> fps_{0.0};
    std::atomic<double> frameMs_{0.0};
};

// Thread-safe EMA tracker for measured B-form + XeFG pipeline added latency (ms)
class LatencyTracker {
public:
    void RecordQpcDelta(int64_t startQpc, int64_t endQpc) {
        if (startQpc <= 0 || endQpc <= startQpc) return;
        const double ms = (double)(endQpc - startQpc) * 1000.0 / (double)Freq();
        RecordMs(ms);
    }

    void RecordMs(double ms) {
        if (!(ms >= 0.0 && ms <= 500.0)) return;
        const double prev = emaMs_.load(std::memory_order_relaxed);
        emaMs_.store(prev <= 0.01 ? ms : (prev * 0.85 + ms * 0.15), std::memory_order_relaxed);
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        lastUpdateQpc_.store(now.QuadPart, std::memory_order_relaxed);
    }

    double Ms() const {
        const int64_t last = lastUpdateQpc_.load(std::memory_order_relaxed);
        if (last == 0) return 0.0;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if ((double)(now.QuadPart - last) / (double)Freq() > 1.5) return 0.0;
        return emaMs_.load(std::memory_order_relaxed);
    }

    void Reset() {
        emaMs_.store(0.0, std::memory_order_relaxed);
        lastUpdateQpc_.store(0, std::memory_order_relaxed);
    }

private:
    static int64_t Freq() {
        static int64_t f = [] {
            LARGE_INTEGER li{};
            QueryPerformanceFrequency(&li);
            return li.QuadPart ? li.QuadPart : 10000000LL;
        }();
        return f;
    }
    std::atomic<double> emaMs_{0.0};
    std::atomic<int64_t> lastUpdateQpc_{0};
};

// Single present-thread writer. The HUD reads only the published mode and EMA.
// Match the preceding proxy return to its asynchronous original-frame submit.
// A late submit may occur after the next input arrived, so use the return boundary.
class FgWaitTracker {
public:
    struct Stats {
        unsigned measured{}, overlap{}, restart{}, missing{}, ambiguous{}, invalid{};
    };
    // Called only by the present thread, alongside the 150-frame XeFG report.
    Stats TakeStats() {
        const auto result = stats_;
        stats_ = {};
        return result;
    }
    void Record(int mult, double periodMs, int64_t presentStart, int64_t end,
                int64_t submit, double ticksPerMs, bool discontinuity, bool fromWorker = false) {
        if (mult < 2 || mult > 6 || ticksPerMs <= 0 || presentStart <= 0 ||
            end < presentStart || periodMs < 2 || periodMs > 100) {
            ++stats_.invalid;
            Reset();
            return;
        }
        const int64_t prev = lastEnd_;
        const bool continuous = !discontinuity && prev > 0 && end > prev &&
            end - prev <= 250.0 * ticksPerMs && mult == lastMult_;
        lastEnd_ = end;
        lastMult_ = mult;
        // XeFG can finish burst N-1 on its worker while the caller is already
        // inside Present(N). Only accept a short overlap, never a synchronous
        // submit or a long blocking Present that could have finished N itself.
        const double periodTicks = periodMs * ticksPerMs;
        const bool overlap = submit >= presentStart;
        const bool boundedOverlap = fromWorker && submit <= end &&
            end - presentStart < 0.5 * periodTicks && submit - prev >= 0.25 * periodTicks;
        const bool measured = continuous && submit > prev && submit - prev <= 1.5 * periodTicks &&
            (!overlap || boundedOverlap);
        if (measured) {
            ++stats_.measured;
            if (overlap) ++stats_.overlap;
        } else if (!continuous) ++stats_.restart;
        else if (submit <= prev) ++stats_.missing;
        else ++stats_.ambiguous;
        // A blocking Present can already account for some or all of the wait.
        const double wait = measured ? (submit - prev) / ticksPerMs :
            (std::max)(0.0, periodMs * (mult - 1) / mult - (end - presentStart) / ticksPerMs);
        const int mode = measured ? mult : -mult;
        if (wait == 0.0 || !continuous || mode_.load(std::memory_order_relaxed) != mode) latency_.Reset();
        latency_.RecordMs(wait);
        mode_.store(mode, std::memory_order_release);
    }

    double Ms(int mult, bool& estimated) const {
        const int mode = mode_.load(std::memory_order_acquire);
        estimated = mode == -mult;
        return (mult >= 2 && (mode == mult || estimated)) ? latency_.Ms() : 0.0;
    }

    void Reset() {
        mode_.store(0, std::memory_order_release);
        latency_.Reset();
        lastEnd_ = 0;
        lastMult_ = 0;
    }
private:
    Stats stats_{};
    LatencyTracker latency_;
    std::atomic<int> mode_{0};
    int64_t lastEnd_ = 0;
    int lastMult_ = 0;
};

struct HudLine {
    char text[64] = {};
    uint32_t rgba = 0xFFFFFFFFu; // 0xAABBGGRR
};

struct HudPayload {
    static constexpr int kMaxLines = 6;
    HudLine lines[kMaxLines];
    int lineCount = 0;
    int corner = 0;      // 0=TL, 1=TR, 2=BL, 3=BR
    float scale = 1.0f;  // 0.6..2.0
    int hdrMode = 0;     // 0=SDR, 1=scRGB FP16, 2=HDR10 PQ
    uint32_t accentRgba = 0xFFE6C832u; // cyan/teal accent
};

// Crisp 8x8 ASCII bitmap font for printable chars 32..126 (each row: bit 7 = leftmost pixel)
static constexpr uint8_t kFont8x8[96][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' 32
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00}, // '#'
    {0x18,0x7E,0xC0,0x7C,0x06,0xFC,0x18,0x00}, // '$'
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, // '%'
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, // '&'
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, // '''
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, // '('
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, // ','
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, // '.'
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, // '/'
    {0x7C,0xC6,0xCE,0xD6,0xE6,0xC6,0x7C,0x00}, // '0'
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, // '1'
    {0x7C,0xC6,0x06,0x1C,0x30,0x60,0xFE,0x00}, // '2'
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, // '3'
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x00}, // '4'
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, // '5'
    {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, // '6'
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, // '7'
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, // '8'
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, // '9'
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, // ':'
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30}, // ';'
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00}, // '<'
    {0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00}, // '='
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, // '>'
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, // '?'
    {0x7C,0xC6,0xDE,0xDE,0xDE,0xC0,0x78,0x00}, // '@'
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'A'
    {0xFC,0x66,0x66,0x7C,0x66,0x66,0xFC,0x00}, // 'B'
    {0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00}, // 'C'
    {0xF8,0x6C,0x66,0x66,0x66,0x6C,0xF8,0x00}, // 'D'
    {0xFE,0x62,0x68,0x78,0x68,0x62,0xFE,0x00}, // 'E'
    {0xFE,0x62,0x68,0x78,0x68,0x60,0xF0,0x00}, // 'F'
    {0x3C,0x66,0xC0,0xC0,0xCE,0x66,0x3E,0x00}, // 'G'
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'H'
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'I'
    {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00}, // 'J'
    {0xE6,0x66,0x6C,0x78,0x6C,0x66,0xE6,0x00}, // 'K'
    {0xF0,0x60,0x60,0x60,0x62,0x66,0xFE,0x00}, // 'L'
    {0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00}, // 'M'
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, // 'N'
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'O'
    {0xFC,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00}, // 'P'
    {0x7C,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x06}, // 'Q'
    {0xFC,0x66,0x66,0x7C,0x6C,0x66,0xE6,0x00}, // 'R'
    {0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00}, // 'S'
    {0x7E,0x5A,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'T'
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'U'
    {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'V'
    {0xC6,0xC6,0xD6,0xFE,0xFE,0xEE,0xC6,0x00}, // 'W'
    {0xC6,0x6C,0x38,0x38,0x6C,0xC6,0xC6,0x00}, // 'X'
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x3C,0x00}, // 'Y'
    {0xFE,0xC6,0x8C,0x18,0x32,0x66,0xFE,0x00}, // 'Z'
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, // '['
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, // '\'
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, // ']'
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_'
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00}, // 'a'
    {0xE0,0x60,0x7C,0x66,0x66,0x66,0xDC,0x00}, // 'b'
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, // 'c'
    {0x1C,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00}, // 'd'
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'e'
    {0x38,0x6C,0x60,0xF0,0x60,0x60,0xF0,0x00}, // 'f'
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0xF8}, // 'g'
    {0xE0,0x60,0x6C,0x76,0x66,0x66,0xE6,0x00}, // 'h'
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, // 'i'
    {0x06,0x00,0x0E,0x06,0x06,0x66,0x66,0x3C}, // 'j'
    {0xE0,0x60,0x66,0x6C,0x78,0x6C,0xE6,0x00}, // 'k'
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'l'
    {0x00,0x00,0xCC,0xFE,0xFE,0xD6,0xC6,0x00}, // 'm'
    {0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x00}, // 'n'
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, // 'o'
    {0x00,0x00,0xDC,0x66,0x66,0x7C,0x60,0xF0}, // 'p'
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x1E}, // 'q'
    {0x00,0x00,0xDC,0x76,0x60,0x60,0xF0,0x00}, // 'r'
    {0x00,0x00,0x7C,0xC0,0x7C,0x06,0xFC,0x00}, // 's'
    {0x30,0x30,0x7C,0x30,0x30,0x34,0x18,0x00}, // 't'
    {0x00,0x00,0xCC,0xCC,0xCC,0xCC,0x76,0x00}, // 'u'
    {0x00,0x00,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'v'
    {0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x6C,0x00}, // 'w'
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, // 'x'
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0xFC}, // 'y'
    {0x00,0x00,0xFE,0x8C,0x18,0x32,0xFE,0x00}, // 'z'
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, // '{'
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // '|'
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, // '}'
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, // '~'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // 127
};

class Overlay {
public:
    static constexpr int kRingSlots = 8;
    static constexpr size_t kSlotStride = 4096; // 256-byte aligned CBV slot

    void Reset() {
        if (cbBuf_ && cbMapped_) {
            cbBuf_->Unmap(0, nullptr);
            cbMapped_ = nullptr;
        }
        cbBuf_.Reset();
        rtvHeap_.Reset();
        pso_.Reset();
        rs_.Reset();
        vsBlob_.Reset();
        psBlob_.Reset();
        dev_ = nullptr;
        psoFmt_ = DXGI_FORMAT_UNKNOWN;
        failed_ = false;
    }

    // Draws the corner HUD onto `rt` (which must currently be in `rtState`, restored back to `rtState`).
    bool Draw(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* rt,
              D3D12_RESOURCE_STATES rtState, int ringIdx, const HudPayload& p) {
        if (!dev || !cl || !rt || p.lineCount <= 0 || failed_) return false;
        if (cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
        const D3D12_RESOURCE_DESC rd = rt->GetDesc();
        const DXGI_FORMAT fmt = rd.Format;
        const UINT rtW = (UINT)rd.Width;
        const UINT rtH = rd.Height;
        if (rtW < 64 || rtH < 64 || (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) return false;

        if (!EnsureReady(dev, fmt)) return false;

        const float sc = std::clamp(p.scale, 0.6f, 2.0f);
        const float pxScale = (float)(std::max)(1.0f, floorf((rtH >= 1600 ? 2.0f : 1.5f) * sc + 0.5f));
        const float charW = 8.0f * pxScale;
        const float charH = 8.0f * pxScale;
        const float lineStep = 11.0f * pxScale;
        const float padX = 10.0f * sc;
        const float padY = 8.0f * sc;
        const float accentW = 3.0f * sc;
        const float margin = 14.0f * sc;

        int maxCols = 0;
        const int lines = std::clamp(p.lineCount, 1, HudPayload::kMaxLines);
        for (int i = 0; i < lines; ++i) {
            const int len = (int)strnlen(p.lines[i].text, 63);
            if (len > maxCols) maxCols = len;
        }
        if (maxCols <= 0) return false;

        const float boxW = accentW + padX * 2.0f + (float)maxCols * charW;
        const float boxH = padY * 2.0f + (float)lines * lineStep - (lineStep - charH);

        float boxX = margin;
        float boxY = margin;
        if (p.corner == 1 || p.corner == 3) boxX = (std::max)(margin, (float)rtW - boxW - margin);
        if (p.corner == 2 || p.corner == 3) boxY = (std::max)(margin, (float)rtH - boxH - margin);

        // Fill ring-buffered CBV
        const int slot = (ringIdx >= 0) ? (ringIdx % kRingSlots) : 0;
        CbData* cb = reinterpret_cast<CbData*>(cbMapped_ + (size_t)slot * kSlotStride);
        cb->boxRect[0] = boxX;
        cb->boxRect[1] = boxY;
        cb->boxRect[2] = boxW;
        cb->boxRect[3] = boxH;
        cb->metrics[0] = pxScale;
        cb->metrics[1] = lineStep;
        cb->metrics[2] = padX + accentW;
        cb->metrics[3] = padY;
        cb->params[0] = (float)lines;
        cb->params[1] = (float)p.hdrMode;
        cb->params[2] = accentW;
        cb->params[3] = (float)rtW;
        cb->accentColor[0] = (float)(p.accentRgba & 0xFF) / 255.0f;
        cb->accentColor[1] = (float)((p.accentRgba >> 8) & 0xFF) / 255.0f;
        cb->accentColor[2] = (float)((p.accentRgba >> 16) & 0xFF) / 255.0f;
        cb->accentColor[3] = 1.0f;

        for (int i = 0; i < HudPayload::kMaxLines; ++i) {
            const uint32_t c = (i < lines) ? p.lines[i].rgba : 0xFFFFFFFFu;
            cb->lineColor[i][0] = (float)(c & 0xFF) / 255.0f;
            cb->lineColor[i][1] = (float)((c >> 8) & 0xFF) / 255.0f;
            cb->lineColor[i][2] = (float)((c >> 16) & 0xFF) / 255.0f;
            cb->lineColor[i][3] = (float)((c >> 24) & 0xFF) / 255.0f;
        }
        memset(cb->text, 0, sizeof(cb->text));
        for (int i = 0; i < lines; ++i) {
            const char* s = p.lines[i].text;
            for (int c = 0; c < 64 && s[c]; ++c) {
                const uint8_t ch = (uint8_t)s[c];
                const uint8_t g = (ch >= 32 && ch <= 126) ? (uint8_t)(ch - 32) : 0u;
                const int idx = i * 16 + (c >> 2);
                cb->text[idx >> 2][idx & 3] |= ((uint32_t)g << ((c & 3) * 8));
            }
        }
        if (!fontInit_[slot]) {
            for (int g = 0; g < 96; ++g) {
                uint32_t lo = (uint32_t)kFont8x8[g][0]
                            | ((uint32_t)kFont8x8[g][1] << 8)
                            | ((uint32_t)kFont8x8[g][2] << 16)
                            | ((uint32_t)kFont8x8[g][3] << 24);
                uint32_t hi = (uint32_t)kFont8x8[g][4]
                            | ((uint32_t)kFont8x8[g][5] << 8)
                            | ((uint32_t)kFont8x8[g][6] << 16)
                            | ((uint32_t)kFont8x8[g][7] << 24);
                const int base = g * 2;
                cb->font[base >> 2][base & 3] = lo;
                cb->font[(base + 1) >> 2][(base + 1) & 3] = hi;
            }
            fontInit_[slot] = true;
        }

        // Create transient RTV in our 1-slot CPU RTV heap
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(rt, nullptr, rtv);

        if (rtState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = rt;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = rtState;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            cl->ResourceBarrier(1, &b);
        }

        D3D12_VIEWPORT vp{ 0.0f, 0.0f, (float)rtW, (float)rtH, 0.0f, 1.0f };
        D3D12_RECT scRect{
            (LONG)(std::max)(0.0f, floorf(boxX)),
            (LONG)(std::max)(0.0f, floorf(boxY)),
            (LONG)(std::min)((float)rtW, ceilf(boxX + boxW)),
            (LONG)(std::min)((float)rtH, ceilf(boxY + boxH))
        };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &scRect);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->SetGraphicsRootSignature(rs_.Get());
        cl->SetPipelineState(pso_.Get());
        cl->SetGraphicsRootConstantBufferView(0, cbBuf_->GetGPUVirtualAddress() + (UINT64)slot * kSlotStride);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->DrawInstanced(3, 1, 0, 0);

        if (rtState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = rt;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = rtState;
            cl->ResourceBarrier(1, &b);
        }
        return true;
    }

private:
    struct alignas(16) CbData {
        float boxRect[4];          // x, y, w, h
        float metrics[4];          // pxScale, lineStep, textOffX, textOffY
        float params[4];           // lineCount, hdrMode, accentW, rtW
        float accentColor[4];      // rgba
        float lineColor[6][4];     // per-line rgba
        uint32_t text[24][4];      // 6 lines * 64 chars packed (16 uints/line = 96 uints = 24 uint4)
        uint32_t font[48][4];      // 96 glyphs * 2 uints = 192 uints = 48 uint4
    };

    bool EnsureReady(ID3D12Device* dev, DXGI_FORMAT fmt) {
        if (dev_ != dev) {
            Reset();
            dev_ = dev;
            memset(fontInit_, 0, sizeof(fontInit_));
        }
        if (pso_ && psoFmt_ == fmt) return true;

        if (!rtvHeap_) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = 1;
            if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap_)))) { failed_ = true; return false; }
        }
        if (!cbBuf_) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = kSlotStride * kRingSlots;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbBuf_)))) {
                failed_ = true;
                return false;
            }
            void* mapped = nullptr;
            if (FAILED(cbBuf_->Map(0, nullptr, &mapped)) || !mapped) { failed_ = true; return false; }
            cbMapped_ = static_cast<uint8_t*>(mapped);
        }
        if (!rs_) {
            D3D12_ROOT_PARAMETER rp{};
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rp.Descriptor.ShaderRegister = 0;
            rp.Descriptor.RegisterSpace = 0;
            rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 1;
            rsd.pParameters = &rp;
            ComPtr<ID3DBlob> sig, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
                FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&rs_)))) {
                failed_ = true;
                return false;
            }
        }
        if (!vsBlob_ || !psBlob_) {
            static const char* kVsSrc = R"(
                float4 main(uint vid : SV_VertexID) : SV_Position {
                    float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);
                    return float4(p, 0.0, 1.0);
                }
            )";
            static const char* kPsSrc = R"(
                cbuffer HudCb : register(b0) {
                    float4 boxRect;
                    float4 metrics;
                    float4 params;
                    float4 accentColor;
                    float4 lineColor[6];
                    uint4 text[24];
                    uint4 font[48];
                };
                float3 SrgbToLin(float3 c) {
                    return pow(max(c, 0.0), 2.2);
                }
                float3 Lin709To2020(float3 c) {
                    return float3(
                        dot(c, float3(0.6274040, 0.3292820, 0.0433136)),
                        dot(c, float3(0.0690970, 0.9195400, 0.0113612)),
                        dot(c, float3(0.0163916, 0.0880132, 0.8955950))
                    );
                }
                float3 LinToPq(float3 linNits) {
                    float3 y = saturate(linNits / 10000.0);
                    const float m1 = 0.1593017578125;
                    const float m2 = 78.84375;
                    const float c1 = 0.8359375;
                    const float c2 = 18.8515625;
                    const float c3 = 18.6875;
                    float3 ym1 = pow(max(y, 1e-8), m1);
                    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
                }
                float3 MapHdr(float3 srgb) {
                    if (params.y > 1.5) {
                        // HDR10 PQ (~180 nits white)
                        return LinToPq(Lin709To2020(SrgbToLin(srgb)) * 180.0);
                    } else if (params.y > 0.5) {
                        // scRGB FP16 (~200 nits = 2.5)
                        return SrgbToLin(srgb) * 2.5;
                    }
                    return srgb;
                }
                uint FetchChar(int lineIdx, int colIdx) {
                    int flat = lineIdx * 16 + (colIdx >> 2);
                    uint word = text[flat >> 2][flat & 3];
                    return (word >> ((colIdx & 3) * 8)) & 0xFFu;
                }
                bool SampleGlyph(uint glyph, int gx, int gy) {
                    if (gx < 0 || gx >= 8 || gy < 0 || gy >= 8 || glyph >= 96u) return false;
                    int base = (int)glyph * 2 + (gy >> 2);
                    uint word = font[base >> 2][base & 3];
                    uint rowBits = (word >> ((gy & 3) * 8)) & 0xFFu;
                    return ((rowBits >> (7 - gx)) & 1u) != 0u;
                }
                float4 main(float4 pos : SV_Position) : SV_Target {
                    float2 p = pos.xy - boxRect.xy;
                    if (p.x < 0.0 || p.y < 0.0 || p.x >= boxRect.z || p.y >= boxRect.w) discard;

                    // Background + subtle 1px border + left accent bar
                    float3 col = float3(0.05, 0.06, 0.08);
                    float alpha = 0.74;
                    if (p.x < params.z) {
                        col = accentColor.rgb;
                        alpha = 0.95;
                    } else if (p.x < 1.0 || p.y < 1.0 || p.x >= boxRect.z - 1.0 || p.y >= boxRect.w - 1.0) {
                        col = float3(0.28, 0.34, 0.42);
                        alpha = 0.85;
                    }

                    // Sample text grid
                    float2 tp = p - metrics.zw;
                    if (tp.x >= 0.0 && tp.y >= 0.0) {
                        float pxScale = metrics.x;
                        float lineStep = metrics.y;
                        int li = (int)floor(tp.y / lineStep);
                        int maxL = (int)params.x;
                        if (li >= 0 && li < maxL) {
                            float ly = tp.y - (float)li * lineStep;
                            float charW = 8.0 * pxScale;
                            int ci = (int)floor(tp.x / charW);
                            if (ci >= 0 && ci < 64) {
                                int gx = (int)floor((tp.x - (float)ci * charW) / pxScale);
                                int gy = (int)floor(ly / pxScale);
                                uint ch = FetchChar(li, ci);
                                if (SampleGlyph(ch, gx, gy)) {
                                    col = lineColor[li].rgb;
                                    alpha = lineColor[li].a;
                                } else {
                                    // 1px drop shadow for contrast
                                    float2 sp = tp - float2(1.0, 1.0);
                                    if (sp.x >= 0.0 && sp.y >= 0.0) {
                                        int sci = (int)floor(sp.x / charW);
                                        int sgx = (int)floor((sp.x - (float)sci * charW) / pxScale);
                                        int sgy = (int)floor((sp.y - (float)li * lineStep) / pxScale);
                                        if (sci >= 0 && sci < 64 && SampleGlyph(FetchChar(li, sci), sgx, sgy)) {
                                            col = float3(0.0, 0.0, 0.0);
                                            alpha = 0.88;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    return float4(MapHdr(col), alpha);
                }
            )";
            ComPtr<ID3DBlob> err;
            if (FAILED(D3DCompile(kVsSrc, strlen(kVsSrc), "hud_vs", nullptr, nullptr, "main", "vs_5_0",
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob_, &err)) ||
                FAILED(D3DCompile(kPsSrc, strlen(kPsSrc), "hud_ps", nullptr, nullptr, "main", "ps_5_0",
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob_, &err))) {
                failed_ = true;
                return false;
            }
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs_.Get();
        pd.VS = { vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize() };
        pd.PS = { psBlob_->GetBufferPointer(), psBlob_->GetBufferSize() };
        pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
        pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
        pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = fmt;
        pd.SampleDesc.Count = 1;

        pso_.Reset();
        if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso_)))) {
            failed_ = true;
            return false;
        }
        psoFmt_ = fmt;
        return true;
    }

    ID3D12Device* dev_ = nullptr;
    DXGI_FORMAT psoFmt_ = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    ComPtr<ID3D12Resource> cbBuf_;
    uint8_t* cbMapped_ = nullptr;
    ComPtr<ID3D12RootSignature> rs_;
    ComPtr<ID3D12PipelineState> pso_;
    ComPtr<ID3DBlob> vsBlob_, psBlob_;
    bool fontInit_[kRingSlots] = {};
    bool failed_ = false;
};

} // namespace TwoRadeonHud
