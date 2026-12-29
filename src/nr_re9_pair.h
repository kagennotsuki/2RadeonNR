#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace Re9Pair {
using Microsoft::WRL::ComPtr;
using Logger = void (*)(const char*, ...);

struct Difference {
    unsigned rgb = 0, alpha = 0, overMask = 0, overCoarse = 0, maximum = 0;
    void compare(uint32_t a, uint32_t b) {
        if (a == b) return;
        alpha += (a >> 30) != (b >> 30);
        unsigned delta = 0;
        for (unsigned shift : {0u, 10u, 20u}) {
            const unsigned x = (a >> shift) & 1023;
            const unsigned y = (b >> shift) & 1023;
            delta = std::max(delta, x > y ? x - y : y - x);
        }
        rgb += delta != 0;
        // Same strict thresholds as the normalized RGB mask shader.
        overMask += delta > 8;     // 0.008 * 1023
        overCoarse += delta > 63;  // 1/16 * 1023
        maximum = std::max(maximum, delta);
    }
};

struct Capture {
    ComPtr<ID3D12Resource> buffer;
    std::shared_ptr<void> snapshots;
    uint64_t image = 0, fenceValue = 0, stride = 0;
    unsigned width = 0, height = 0, pitch = 0, row = 0, tag = 0;
    unsigned attempts = 0;
    Difference diff;
    FILE* files[2]{};
    std::string paths[2];

    void reset() {
        for (unsigned i = 0; i < 2; ++i) {
            if (files[i]) {
                fclose(files[i]);
                files[i] = nullptr;
                std::remove((paths[i] + ".part").c_str());
            }
        }
        snapshots.reset();
        buffer.Reset();
        fenceValue = 0;
        row = 0;
        diff = {};
    }

    bool record(ID3D12Device* device, ID3D12GraphicsCommandList* cl, ID3D12Resource* before,
                ID3D12Resource* after, uint64_t address, unsigned frame, Logger log) {
        if (buffer || attempts >= 2 || !before || !after || before == after) return false;
        const auto d = before->GetDesc();
        const auto f = after->GetDesc();
        if (d.Format != DXGI_FORMAT_R10G10B10A2_UNORM || f.Format != d.Format ||
            f.Width != d.Width || f.Height != d.Height || d.Width > 8192 || d.Height > 8192 ||
            d.SampleDesc.Count != 1 || f.SampleDesc.Count != 1) return false;
        ++attempts;
        width = unsigned(d.Width);
        height = d.Height;
        pitch = (width * 4 + 255u) & ~255u;
        stride = (uint64_t(pitch) * height + 511ull) & ~511ull;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = stride * 2;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer));
        if (FAILED(hr)) {
            log("HUDPAIR allocation failed hr=%08x", unsigned(hr));
            return false;
        }
        image = address;
        tag = frame;
        ID3D12Resource* textures[] = {before, after};
        for (unsigned i = 0; i < 2; ++i) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {textures[i], 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = buffer.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Offset = i * stride;
            dst.PlacedFootprint.Footprint = {d.Format, width, height, 1, pitch};
            src.pResource = textures[i];
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->ResourceBarrier(1, &barrier);
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            cl->ResourceBarrier(1, &barrier);
        }
        log("HUDPAIR queued tag=%u image=%p size=%ux%u", tag, (void*)image, width, height);
        return true;
    }

    bool openFiles(const char* base) {
        if (!base || !*base) return false;
        const std::string dir = std::string(base) + "dlssnr-amd-capture\\";
        const std::string prefix = dir + "RE9_" + std::to_string(GetCurrentProcessId()) + "_" +
                                   std::to_string(GetTickCount64()) + "_" + std::to_string(tag);
        // DDS magic, 124-byte header and DX10 extension, tightly packed rows.
        const uint32_t header[37] = {
            0x20534444, 124, 0x100f, height, width, width * 4, 0, 1,
            0,0,0,0,0,0,0,0,0,0,0,
            32, 4, 0x30315844, 0,0,0,0,0, 0x1000, 0,0,0,0,
            DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 0
        };
        for (unsigned i = 0; i < 2; ++i) {
            paths[i] = prefix + (i ? "_post_compute.dds" : "_pre_compute.dds");
            if (fopen_s(&files[i], (paths[i] + ".part").c_str(), "wbx") ||
                fwrite(header, sizeof(header), 1, files[i]) != 1) return false;
        }
        return true;
    }

    // Pump after fence completion, spreading readback and disk work over presents.
    void pump(uint64_t completed, const char* base, Logger log) {
        if (!fenceValue || completed < fenceValue || completed == UINT64_MAX) return;
        snapshots.reset();
        if (!row && !openFiles(base)) {
            log("HUDPAIR open failed tag=%u", tag);
            reset();
            return;
        }
        const unsigned end = std::min(row + 96, height);
        D3D12_RANGE range{size_t(row) * pitch, size_t(stride + uint64_t(end) * pitch)};
        void* data = nullptr;
        if (FAILED(buffer->Map(0, &range, &data))) {
            log("HUDPAIR map failed tag=%u", tag);
            reset();
            return;
        }
        bool ok = true;
        for (; row < end && ok; ++row) {
            const auto* a = static_cast<const uint8_t*>(data) + size_t(row) * pitch;
            const auto* b = a + stride;
            ok = fwrite(a, 4, width, files[0]) == width && fwrite(b, 4, width, files[1]) == width;
            for (unsigned x = 0; x < width; ++x)
                diff.compare(reinterpret_cast<const uint32_t*>(a)[x], reinterpret_cast<const uint32_t*>(b)[x]);
        }
        D3D12_RANGE none{};
        buffer->Unmap(0, &none);
        if (ok && row < height) return;
        for (auto& file : files) {
            if (fclose(file)) ok = false;
            file = nullptr;
        }
        const std::string first = paths[0] + ".part", second = paths[1] + ".part";
        if (ok && MoveFileA(first.c_str(), paths[0].c_str())) {
            if (!MoveFileA(second.c_str(), paths[1].c_str())) {
                DeleteFileA(paths[0].c_str());
                ok = false;
            }
        } else ok = false;
        if (!ok) {
            std::remove(first.c_str());
            std::remove(second.c_str());
            log("HUDPAIR write failed tag=%u", tag);
        } else {
            log("HUDPAIR-CS tag=%u image=%p pixels=%u rgbDiff=%u alphaDiff=%u max10=%u mask=%u coarse=%u before=%s after=%s",
                tag, (void*)image, width * height, diff.rgb, diff.alpha, diff.maximum, diff.overMask,
                diff.overCoarse, paths[0].c_str(), paths[1].c_str());
        }
        reset();
    }
};
} // namespace Re9Pair

// Independent diagnostic export. No image from this queue feeds the game.
namespace HudCandidates {
using Microsoft::WRL::ComPtr;
using Logger = void (*)(const char*, ...);
struct Input {
    ID3D12Resource* texture;
    uint64_t address;
    const char* role;
};
struct Capture {
    struct Entry {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        unsigned rowBytes = 0;
        std::string path;
    };
    ComPtr<ID3D12Resource> buffer;
    std::shared_ptr<void> leases;
    std::vector<Entry> entries;
    uint64_t fenceValue = 0;
    unsigned index = 0, row = 0;
    FILE* file = nullptr;
    void reset() {
        if (file) {
            fclose(file);
            std::remove((entries[index].path + ".part").c_str());
            file = nullptr;
        }
        buffer.Reset(); leases.reset(); entries.clear();
        row = index = 0; fenceValue = 0;
    }
    bool record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, const std::vector<Input>& inputs,
                const std::string& prefix, Logger log) {
        if (buffer || !dev || !cl || inputs.empty() || inputs.size() > 8) return false;
        entries.clear();
        UINT64 bytes = 0;
        for (const auto& item : inputs) {
            if (!item.texture) return false;
            const auto d = item.texture->GetDesc();
            if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.MipLevels != 1 ||
                d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 || d.Width > 8192 || d.Height > 8192) return false;
            Entry e;
            UINT rows = 0;
            UINT64 rowSize = 0;
            dev->GetCopyableFootprints(&d, 0, 1, (bytes+511)&~511ull, &e.fp, &rows, &rowSize, nullptr);
            if (rows != d.Height || !rowSize || rowSize > e.fp.Footprint.RowPitch ||
                (rowSize != d.Width*4 && rowSize != d.Width*8)) return false;
            bytes = e.fp.Offset + uint64_t(e.fp.Footprint.RowPitch)*rows;
            if (bytes > (384ull<<20)) return false;
            e.rowBytes = unsigned(rowSize);
            char suffix[128]{};
            std::snprintf(suffix, sizeof(suffix), "_%u_%s_fmt%u_%llx.dds", unsigned(entries.size()),
                          item.role, unsigned(d.Format), item.address);
            e.path = prefix + suffix;
            entries.push_back(std::move(e));
        }
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes; rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr,IID_PPV_ARGS(&buffer)))) return false;
        for (size_t i=0; i<inputs.size(); ++i) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {inputs[i].texture,0,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};
            D3D12_TEXTURE_COPY_LOCATION dst{},src{};
            dst.pResource=buffer.Get(); dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint=entries[i].fp;
            src.pResource=inputs[i].texture; src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->ResourceBarrier(1,&b);
            cl->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
            cl->ResourceBarrier(1,&b);
        }
        log("HUD-DUMP queued count=%u bytes=%llu prefix=%s",unsigned(entries.size()),bytes,prefix.c_str());
        return true;
    }
    void pump(uint64_t completed, Logger log) {
        if (!fenceValue || completed < fenceValue || completed == UINT64_MAX) return;
        leases.reset();
        auto& e = entries[index];
        const auto& f=e.fp.Footprint;
        const auto tmp=e.path+".part";
        if (!file) {
            const uint32_t header[37] = {
                0x20534444,124,0x100f,f.Height,f.Width,e.rowBytes,0,1,
                0,0,0,0,0,0,0,0,0,0,0,
                32,4,0x30315844,0,0,0,0,0,0x1000,0,0,0,0,
                uint32_t(f.Format),D3D12_RESOURCE_DIMENSION_TEXTURE2D,0,1,0};
            if (fopen_s(&file,tmp.c_str(),"wbx") || fwrite(header,sizeof(header),1,file)!=1) {
                log("HUD-DUMP open failed %s",tmp.c_str()); reset(); return;
            }
        }
        unsigned end=std::min(row+96,f.Height);
        D3D12_RANGE range{size_t(e.fp.Offset)+size_t(row)*f.RowPitch,size_t(e.fp.Offset)+size_t(end)*f.RowPitch};
        void* ptr=nullptr;
        if (FAILED(buffer->Map(0,&range,&ptr))) {log("HUD-DUMP map failed");reset();return;}
        bool ok=true;
        for (; row<end && ok; ++row)
            ok=fwrite(static_cast<const uint8_t*>(ptr)+e.fp.Offset+size_t(row)*f.RowPitch,e.rowBytes,1,file)==1;
        D3D12_RANGE none{0,0}; buffer->Unmap(0,&none);
        if (!ok) {log("HUD-DUMP write failed");reset();return;}
        if (row!=f.Height) return;
        const bool closed=fclose(file)==0; file=nullptr;
        if (!closed || !MoveFileA(tmp.c_str(),e.path.c_str())) {
            log("HUD-DUMP finalize failed %s",tmp.c_str());reset();return;
        }
        log("HUD-DUMP saved %s",e.path.c_str());
        row=0;
        if (++index==entries.size()) {log("HUD-DUMP complete count=%u",index);reset();}
    }
};
} // namespace HudCandidates
