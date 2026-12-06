#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>

namespace NrInputCapture {

constexpr ULONGLONG kDurationMs = 10000;
constexpr ULONGLONG kIntervalMs = 250;

class Window {
public:
    bool Start(ULONGLONG now) {
        if (!now || ActiveStart(now)) return false;
        start_.store(now, std::memory_order_relaxed);
        return true;
    }

    ULONGLONG ActiveStart(ULONGLONG now) const {
        const ULONGLONG start = start_.load(std::memory_order_relaxed);
        return start && now >= start && now - start < kDurationMs ? start : 0;
    }

private:
    std::atomic<ULONGLONG> start_{0};
};

inline bool PlusDown(bool numpadAdd, bool oemPlus, bool shift) {
    return numpadAdd || (oemPlus && shift);
}

using Microsoft::WRL::ComPtr;

struct Frame {
    ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_DESC source{};
    ULONGLONG start = 0, elapsed = 0;
    UINT64 rowBytes = 0;
    UINT rows = 0;
};

class Recorder {
public:
    using LogFn = void (*)(const char*, ...);

    explicit Recorder(std::filesystem::path folder, LogFn log)
        : root_(std::move(folder)), log_(log) {}
    ~Recorder() { Finish(); }

    std::optional<Frame> Record(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                                ID3D12Resource* color, D3D12_RESOURCE_STATES current,
                                ULONGLONG start, ULONGLONG now) {
        if (!start || now < start || now - start >= kDurationMs || !color) return std::nullopt;
        const ULONGLONG elapsed = now - start, slot = elapsed / kIntervalMs;
        if (lastStart_ == start && lastSlot_ == slot) return std::nullopt;
        lastStart_ = start;
        lastSlot_ = slot;

        {
            std::lock_guard lock(mutex_);
            if (jobs_.size() >= 3) {
                log_("NR-CAPTURE: skipped %llums (writer busy)", elapsed);
                return std::nullopt;
            }
        }
        if (!thread_.joinable()) {
            try { thread_ = std::thread(&Recorder::WriteLoop, this); }
            catch (...) { log_("NR-CAPTURE: writer unavailable"); return std::nullopt; }
        }

        Frame frame;
        frame.start = start;
        frame.elapsed = elapsed;
        frame.source = color->GetDesc();
        if (!Supported(frame.source)) {
            log_("NR-CAPTURE: unsupported input texture format %u", unsigned(frame.source.Format));
            return std::nullopt;
        }
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&frame.source, 0, 1, 0, &frame.footprint,
                                      &frame.rows, &frame.rowBytes, &bytes);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&frame.readback)))) {
            log_("NR-CAPTURE: readback allocation failed");
            return std::nullopt;
        }

        D3D12_TEXTURE_COPY_LOCATION from{color, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION to{frame.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = frame.footprint;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {color, 0, current, D3D12_RESOURCE_STATE_COPY_SOURCE};
        if (current != D3D12_RESOURCE_STATE_COPY_SOURCE) list->ResourceBarrier(1, &barrier);
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        if (current != D3D12_RESOURCE_STATE_COPY_SOURCE) list->ResourceBarrier(1, &barrier);
        return frame;
    }

    void Submitted(Frame frame, ID3D12Fence* fence, UINT64 value) {
        {
            std::lock_guard lock(mutex_);
            jobs_.push_back({std::move(frame), ComPtr<ID3D12Fence>(fence), value});
        }
        wake_.notify_one();
    }

    void Finish() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }

private:
    struct Job { Frame frame; ComPtr<ID3D12Fence> fence; UINT64 value; };

    static bool Supported(const D3D12_RESOURCE_DESC& d) {
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1) return false;
        switch (d.Format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT:
                return true;
            default: return false;
        }
    }

    static bool Wait(const Job& job) {
        constexpr DWORD kWaitMs = 5000;
        const ULONGLONG deadline = GetTickCount64() + kWaitMs;
        for (;;) {
            const UINT64 done = job.fence->GetCompletedValue();
            if (done == UINT64_MAX) return false;
            if (done >= job.value) return true;
            if (GetTickCount64() >= deadline) return false;
            Sleep(2);
        }
    }

    void WriteLoop() {
        for (;;) {
            Job job;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
                if (jobs_.empty()) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            if (!Wait(job)) {
                // Keep GPU-referenced readbacks alive until their fence completes.
                std::lock_guard lock(mutex_);
                if (job.fence->GetCompletedValue() != UINT64_MAX) timedOut_.push_back(std::move(job));
                log_("NR-CAPTURE: readback fence did not complete in time");
                continue;
            }
            try {
                if (!Write(job.frame)) log_("NR-CAPTURE: frame write failed (%llums)", job.frame.elapsed);
            } catch (const std::exception& e) { log_("NR-CAPTURE: %s", e.what()); }
        }
    }

    bool Write(const Frame& frame) {
        const auto folder = root_ / ("capture-" + std::to_string(GetCurrentProcessId()) + "-" +
                                     std::to_string(frame.start));
        std::filesystem::create_directories(folder);
        char file[36]{};
        std::snprintf(file, sizeof(file), "frame-%05llu.raw", frame.elapsed);
        const auto path = folder / file;
        auto scratch = path;
        scratch += ".tmp";
        std::ofstream out(scratch, std::ios::binary);
        if (!out) return false;
        const auto& fp = frame.footprint;
        const D3D12_RANGE range{0, SIZE_T(fp.Offset + UINT64(fp.Footprint.RowPitch) * (frame.rows - 1) + frame.rowBytes)};
        void* mapped = nullptr;
        if (FAILED(frame.readback->Map(0, &range, &mapped))) return false;
        const auto* data = static_cast<const char*>(mapped) + fp.Offset;
        for (UINT y = 0; y < frame.rows; ++y)
            out.write(data + UINT64(y) * fp.Footprint.RowPitch, std::streamsize(frame.rowBytes));
        const D3D12_RANGE written{0, 0};
        frame.readback->Unmap(0, &written);
        out.close();
        if (!out) return false;
        std::filesystem::rename(scratch, path);

        const auto index = folder / "frames.csv";
        const bool header = !std::filesystem::exists(index);
        std::ofstream manifest(index, std::ios::app);
        if (header) manifest << "file,elapsed_ms,width,height,dxgi_format,row_bytes\n";
        manifest << file << ',' << frame.elapsed << ',' << frame.source.Width << ','
                 << frame.source.Height << ',' << unsigned(frame.source.Format) << ',' << frame.rowBytes << '\n';
        manifest.close();
        if (header && manifest) log_("NR-CAPTURE: first frame saved (%llux%u, format %u)",
            frame.source.Width, frame.source.Height, unsigned(frame.source.Format));
        return bool(manifest);
    }

    std::filesystem::path root_;
    LogFn log_;
    ULONGLONG lastStart_ = 0, lastSlot_ = 0;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_, timedOut_;
    bool stop_ = false;
    std::thread thread_;
};

} // namespace NrInputCapture
