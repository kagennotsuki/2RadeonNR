#pragma once

#include "vulkan_xefg_trace.h"

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstring>

namespace VulkanXeFgTrace {

// Sample a patch on the guide grid, including the corresponding XeFG color.
// The worker reads it after the compose fence it already waits on.
class GuideSamples {
public:
    bool Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, int64_t frame,
                ID3D12Resource* color, ID3D12Resource* motion, ID3D12Resource* depth) {
        if (!TraceLoggingProviderEnabled(provider, 5, 4) || disabled_ || fence_ || !color || !motion || !depth)
            return false;
        const auto motionDesc = motion->GetDesc();
        const auto depthDesc = depth->GetDesc();
        if (motionDesc.Format != DXGI_FORMAT_R16G16_FLOAT || depthDesc.Format != DXGI_FORMAT_R32_FLOAT ||
            motionDesc.Width != depthDesc.Width || motionDesc.Height != depthDesc.Height ||
            motionDesc.Width < kWidth || motionDesc.Height < kHeight) return false;

        guideWidth_ = static_cast<UINT>(motionDesc.Width);
        guideHeight_ = motionDesc.Height;
        x_ = (guideWidth_ - kWidth) / 3;
        y_ = (guideHeight_ - kHeight) / 3;
        const std::array<ID3D12Resource*, 3> textures{color, motion, depth};
        UINT64 required = 0;
        for (size_t i = 0; i < textures.size(); ++i) {
            const auto source = textures[i]->GetDesc();
            switch (source.Format) {
                case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM:
                case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT:
                case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT:
                    break;
                default:
                    return false;
            }
            auto& plane = planes_[i];
            plane.fullWidth = static_cast<UINT>(source.Width);
            plane.fullHeight = source.Height;
            plane.bytesPerPixel = source.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
            const UINT left = MapPixel(x_, plane.fullWidth, guideWidth_);
            const UINT top = MapPixel(y_, plane.fullHeight, guideHeight_);
            const UINT right = MapPixel(x_ + kWidth - 1, plane.fullWidth, guideWidth_) + 1;
            const UINT bottom = MapPixel(y_ + kHeight - 1, plane.fullHeight, guideHeight_) + 1;
            plane.box = {left, top, 0, right, bottom, 1};
            auto cropped = source;
            cropped.Width = right - left;
            cropped.Height = bottom - top;
            cropped.Alignment = 0;
            required = (required + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                       ~(UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1);
            UINT64 bytes = 0;
            device->GetCopyableFootprints(&cropped, 0, 1, 0, &plane.footprint, nullptr, nullptr, &bytes);
            if (!bytes || bytes == UINT64_MAX) return false;
            plane.footprint.Offset = required;
            required += bytes;
        }
        if (device_.Get() != device || !buffer_ || buffer_->GetDesc().Width < required) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            heap.CreationNodeMask = heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = required;
            desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(buffer_.ReleaseAndGetAddressOf())))) return false;
            device_ = device;
        }
        for (size_t i = 0; i < textures.size(); ++i) {
            const auto& plane = planes_[i];
            D3D12_TEXTURE_COPY_LOCATION from{textures[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION to{buffer_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = plane.footprint;
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {textures[i], 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1, &barrier);
            list->CopyTextureRegion(&to, 0, 0, 0, &from, &plane.box);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &barrier);
        }
        frame_ = frame;
        bytes_ = required;
        return true;
    }

    void Submitted(ID3D12Fence* fence, UINT64 value) { fence_ = fence; pending_ = value; }

    // ExecuteCommandLists may already be in flight when the queue Signal fails.
    void FailedSubmission() { disabled_ = true; }

    void ReadCompleted() {
        if (!fence_) return;
        const UINT64 done = fence_->GetCompletedValue();
        if (done != UINT64_MAX && done < pending_) return;
        fence_.Reset();
        if (done == UINT64_MAX || !TraceLoggingProviderEnabled(provider, 5, 4)) return;
        const D3D12_RANGE range{0, SIZE_T(bytes_)};
        void* mapped = nullptr;
        if (FAILED(buffer_->Map(0, &range, &mapped))) return;
        const char* names[] = {"color", "motion", "depth"};
        std::array<char, kWidth * kHeight * 8> pixels;
        for (size_t i = 0; i < planes_.size(); ++i) {
            const auto& plane = planes_[i];
            const auto* source = static_cast<const char*>(mapped) + plane.footprint.Offset;
            char* destination = pixels.data();
            for (UINT y = 0; y < kHeight; ++y) {
                const UINT sy = MapPixel(y_ + y, plane.fullHeight, guideHeight_) - plane.box.top;
                const char* row = source + UINT64(sy) * plane.footprint.Footprint.RowPitch;
                for (UINT x = 0; x < kWidth; ++x) {
                    const UINT sx = MapPixel(x_ + x, plane.fullWidth, guideWidth_) - plane.box.left;
                    std::memcpy(destination, row + sx * plane.bytesPerPixel, plane.bytesPerPixel);
                    destination += plane.bytesPerPixel;
                }
            }
            TraceLoggingWrite(provider, "GuidePatch", TraceLoggingKeyword(4),
                TraceLoggingInt64(frame_, "current_frame"), TraceLoggingString(names[i], "plane"),
                TraceLoggingUInt32(plane.footprint.Footprint.Format, "dxgi_format"),
                TraceLoggingUInt32(x_, "x"), TraceLoggingUInt32(y_, "y"),
                TraceLoggingUInt32(kWidth, "width"), TraceLoggingUInt32(kHeight, "height"),
                TraceLoggingUInt32(guideWidth_, "guide_width"), TraceLoggingUInt32(guideHeight_, "guide_height"),
                TraceLoggingBinary(pixels.data(), ULONG(destination - pixels.data()), "pixels"));
        }
        const D3D12_RANGE noWrites{0, 0};
        buffer_->Unmap(0, &noWrites);
    }

    void ReleaseCompleted() {
        ReadCompleted();
        if (fence_ || disabled_) return;
        buffer_.Reset();
        device_.Reset();
    }

private:
    static constexpr UINT kWidth = 128, kHeight = 48;
    static UINT MapPixel(UINT pixel, UINT size, UINT grid) {
        return static_cast<UINT>(((2 * UINT64(pixel) + 1) * size) / (2 * UINT64(grid)));
    }

    struct Plane {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        D3D12_BOX box{};
        UINT fullWidth = 0, fullHeight = 0, bytesPerPixel = 0;
    };
    std::array<Plane, 3> planes_{};
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    bool disabled_ = false;
    UINT64 bytes_ = 0, pending_ = 0;
    int64_t frame_ = -1;
    UINT x_ = 0, y_ = 0, guideWidth_ = 0, guideHeight_ = 0;
};

} // namespace VulkanXeFgTrace
