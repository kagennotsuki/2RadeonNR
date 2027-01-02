#pragma once
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mochizuki0323 (DLSSNR-AMD MIT License; full text in Licenses/DLSSNR-AMD-MIT-LICENSE.txt)
// 2RadeonNR adaptations copyright (C) 2026-2027 kagennotsuki.
// D3D12 heuristic + full Chain Capture (write-side + SRV input-side) HUD-less engine based on
// mochizuki0323/DLSSNR-AMD (MIT) commit 94190508 sources (the 5-line D3D11 predication delta in
// TheAutomatic 011-dev is not included here; these base files match mochizuki MIT 94190508):
//   - windows/src/pe/nr_asi_hudcap.cpp
//   - windows/src/pe/nr_hud_capture.hpp
//   - windows/src/pe/nr_hud_descriptors.hpp
//   - windows/src/pe/nr_hud_root12.hpp
//   - windows/src/pe/nr_hud_indirect.hpp
//   - windows/src/pe/nr_hud_slot_filter.hpp

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include "MinHook.h"
#include "nr_hud_capture.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// ---- Verbatim upstream helpers (nr_hud_descriptors.hpp, nr_hud_root12.hpp, nr_hud_indirect.hpp, nr_hud_slot_filter.hpp) ----
namespace nr::hudcap {

struct DescriptorRange { uint32_t type, count, offset; };
struct DescriptorSpan { uint64_t offset, count; };

inline std::vector<DescriptorSpan> srv_spans(const std::vector<DescriptorRange>& ranges, unsigned type = 0) {
    std::vector<DescriptorSpan> out;
    uint64_t next = 0;
    for (const auto& r : ranges) {
        const uint64_t at = r.offset == UINT32_MAX ? next : r.offset;
        const uint64_t end = r.count == UINT32_MAX ? UINT64_MAX : at > UINT64_MAX - r.count ? UINT64_MAX : at + r.count;
        if (r.type == type && at != UINT64_MAX && r.count)
            out.push_back({at, r.count == UINT32_MAX ? UINT64_MAX : r.count});
        next = end;
    }
    return out;
}

inline DescriptorSpan clip_span(DescriptorSpan s, uint64_t available) {
    if (s.offset >= available) return {0, 0};
    const uint64_t left = available - s.offset;
    return {s.offset, s.count < left ? s.count : left};
}

struct RootLayout {
    std::vector<std::vector<DescriptorSpan>> tables, computeReads, computeWrites;
};
inline const GUID kRootLayoutId = {0x069cb498, 0xa1ae, 0x4ca9, {0xa2, 0x4b, 0x12, 0x0d, 0x3e, 0xb2, 0xc9, 0x81}};

struct RootData final : IUnknown {
    std::atomic<ULONG> refs{1};
    std::shared_ptr<const RootLayout> layout;
    explicit RootData(std::shared_ptr<const RootLayout> p) : layout(std::move(p)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        auto n = --refs;
        if (!n) delete this;
        return n;
    }
};

inline std::shared_ptr<const RootLayout> root_layout(ID3D12RootSignature* root) {
    if (!root) return {};
    RootData* data = nullptr;
    UINT bytes = sizeof(data);
    if (FAILED(root->GetPrivateData(kRootLayoutId, &bytes, &data)) || !data) return {};
    auto layout = data->layout;
    data->Release();
    return layout;
}

inline bool attach_root_layout(ID3D12RootSignature* root, const void* bytes, SIZE_T size) {
    using Deserialize = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    auto module = GetModuleHandleW(L"d3d12.dll");
    auto deserialize = module
        ? reinterpret_cast<Deserialize>(GetProcAddress(module, "D3D12CreateVersionedRootSignatureDeserializer"))
        : nullptr;
    if (!deserialize) return false;
    ID3D12VersionedRootSignatureDeserializer* decoder = nullptr;
    if (FAILED(deserialize(bytes, size, IID_PPV_ARGS(&decoder))) || !decoder) return false;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    const HRESULT hr = decoder->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_0, &desc);
    if (FAILED(hr) || !desc) { decoder->Release(); return false; }
    auto result = std::make_shared<RootLayout>();
    const auto& d = desc->Desc_1_0;
    result->tables.resize(d.NumParameters);
    result->computeReads.resize(d.NumParameters);
    result->computeWrites.resize(d.NumParameters);
    const bool pixelAllowed = !(d.Flags & D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
    {
        for (UINT i = 0; i < d.NumParameters; ++i) {
            const auto& p = d.pParameters[i];
            if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                (p.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL && p.ShaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL))
                continue;
            std::vector<DescriptorRange> ranges;
            for (UINT j = 0; j < p.DescriptorTable.NumDescriptorRanges; ++j) {
                const auto& r = p.DescriptorTable.pDescriptorRanges[j];
                ranges.push_back({uint32_t(r.RangeType), r.NumDescriptors, r.OffsetInDescriptorsFromTableStart});
            }
            if (pixelAllowed) result->tables[i] = srv_spans(ranges);
            if (p.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL) {
                result->computeReads[i] = srv_spans(ranges);
                result->computeWrites[i] = srv_spans(ranges, D3D12_DESCRIPTOR_RANGE_TYPE_UAV);
            }
        }
    }
    decoder->Release();
    auto* data = new RootData(std::move(result));
    const HRESULT saved = root->SetPrivateDataInterface(kRootLayoutId, data);
    data->Release();
    return SUCCEEDED(saved);
}

enum class IndirectKind : uint32_t { Unknown, Raster, Dispatch };

template<class Argument>
IndirectKind indirect_kind(uint32_t count, const Argument* args) {
    if (!args || !count || count > 256) return IndirectKind::Unknown;
    bool graphics_binding = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t type = uint32_t(args[i].Type);
        if (type <= 2) {
            if (i + 1 != count) return IndirectKind::Unknown;
            if (type != 2) return IndirectKind::Raster;
            return graphics_binding ? IndirectKind::Unknown : IndirectKind::Dispatch;
        }
        if (type == 3 || type == 4) graphics_binding = true;
        else if (type < 5 || type > 8) return IndirectKind::Unknown;
    }
    return IndirectKind::Unknown;
}

inline bool indirect_cannot_write(IndirectKind kind, uint32_t max_count, bool allow_uav) {
    return max_count == 0 || (kind == IndirectKind::Dispatch && !allow_uav);
}

inline bool compute_cannot_write_by_state(bool known, uint32_t state) {
    return known && state != 0 && (state & 0x8u) == 0;
}

inline bool compute_cannot_write_by_views(bool followed, bool maybe_view) {
    return followed && !maybe_view;
}

inline uint32_t mix64(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return uint32_t(x);
}

struct SlotFilter {
    static constexpr unsigned kPageShift = 12, kGranuleShift = 4;
    static constexpr uint32_t kPages = 1u << 16, kGranules = 1u << 20;
    std::atomic<uint32_t> total{0};
    std::atomic<uint32_t> pages[kPages]{};
    std::atomic<uint32_t> granules[kGranules]{};
    static uint32_t page_of(uint64_t a) { return mix64(a >> kPageShift) & (kPages - 1); }
    static uint32_t granule_of(uint64_t a) { return mix64((a >> kGranuleShift) ^ 0x9e3779b97f4a7c15ull) & (kGranules - 1); }
    void add(uint64_t a) {
        total.fetch_add(1, std::memory_order_relaxed);
        pages[page_of(a)].fetch_add(1, std::memory_order_relaxed);
        granules[granule_of(a)].fetch_add(1, std::memory_order_relaxed);
    }
    void remove(uint64_t a) {
        pages[page_of(a)].fetch_sub(1, std::memory_order_relaxed);
        granules[granule_of(a)].fetch_sub(1, std::memory_order_relaxed);
        total.fetch_sub(1, std::memory_order_relaxed);
    }
    bool maybe_at(uint64_t a) const {
        if (!total.load(std::memory_order_relaxed)) return false;
        return pages[page_of(a)].load(std::memory_order_relaxed) &&
               granules[granule_of(a)].load(std::memory_order_relaxed);
    }
    bool maybe_in(uint64_t begin, uint64_t bytes) const {
        if (!bytes || !total.load(std::memory_order_relaxed)) return false;
        const uint64_t last = begin + bytes - 1 < begin ? ~0ull : begin + bytes - 1;
        for (uint64_t page = begin >> kPageShift;; ++page) {
            if (pages[mix64(page) & (kPages - 1)].load(std::memory_order_relaxed)) {
                const uint64_t lo = page << kPageShift > begin ? page << kPageShift : begin;
                const uint64_t page_last = (page << kPageShift) + ((1ull << kPageShift) - 1);
                const uint64_t hi = page_last < last ? page_last : last;
                for (uint64_t g = lo >> kGranuleShift; g <= hi >> kGranuleShift; ++g)
                    if (granules[mix64(g ^ 0x9e3779b97f4a7c15ull) & (kGranules - 1)].load(std::memory_order_relaxed))
                        return true;
            }
            if (page == last >> kPageShift) return false;
        }
    }
};

struct AddressBloom {
    static constexpr uint32_t kWords = 1u << 16;
    std::atomic<uint64_t> words[kWords]{};
    static uint32_t bit(uint64_t key, uint64_t salt) { return mix64(key ^ salt) & (kWords * 64 - 1); }
    void add(uint64_t key) {
        for (const uint64_t salt : {0x2545f4914f6cdd1dull, 0x9e3779b97f4a7c15ull}) {
            const uint32_t b = bit(key, salt);
            std::atomic<uint64_t>& w = words[b >> 6];
            const uint64_t m = 1ull << (b & 63);
            if (!(w.load(std::memory_order_relaxed) & m)) w.fetch_or(m, std::memory_order_relaxed);
        }
    }
    bool maybe(uint64_t key) const {
        for (const uint64_t salt : {0x2545f4914f6cdd1dull, 0x9e3779b97f4a7c15ull}) {
            const uint32_t b = bit(key, salt);
            if (!(words[b >> 6].load(std::memory_order_relaxed) & (1ull << (b & 63)))) return false;
        }
        return true;
    }
};

struct ViewTable {
    static constexpr unsigned kChunkShift = 12, kShards = 1024;
    struct alignas(64) Shard { std::shared_mutex m; std::map<uint64_t, uint64_t> v; };
    Shard shards[kShards];
    SlotFilter filter;
    Shard& shard(uint64_t a) { return shards[mix64(a >> kChunkShift) & (kShards - 1)]; }
    template <class F> static void chunks(uint64_t begin, uint64_t bytes, F f) {
        if (!bytes) return;
        const uint64_t end = begin + bytes < begin ? ~0ull : begin + bytes;
        for (uint64_t lo = begin; lo < end;) {
            const uint64_t next = ((lo >> kChunkShift) + 1) << kChunkShift;
            const uint64_t hi = next > lo && next < end ? next : end;
            f(lo, hi);
            if (hi == end) break;
            lo = hi;
        }
    }
    void set(uint64_t at, uint64_t res) {
        Shard& s = shard(at);
        std::unique_lock<std::shared_mutex> lk(s.m);
        const auto in = s.v.try_emplace(at, res);
        if (in.second) filter.add(at);
        else in.first->second = res;
    }
    void erase(uint64_t at) {
        if (!filter.maybe_at(at)) return;
        Shard& s = shard(at);
        std::unique_lock<std::shared_mutex> lk(s.m);
        if (s.v.erase(at)) filter.remove(at);
    }
    void clear() {
        for (Shard& s : shards) {
            std::unique_lock<std::shared_mutex> lk(s.m);
            for (const auto& kv : s.v) filter.remove(kv.first);
            s.v.clear();
        }
    }
    template <class F> void each(uint64_t begin, uint64_t end, F f) {
        if (end <= begin) return;
        chunks(begin, end - begin, [&](uint64_t lo, uint64_t hi) {
            if (!filter.maybe_in(lo, hi - lo)) return;
            Shard& s = shard(lo);
            std::shared_lock<std::shared_mutex> lk(s.m);
            for (auto it = s.v.lower_bound(lo); it != s.v.end() && it->first < hi; ++it) f(it->first, it->second);
        });
    }
    template <class F> void copy(uint64_t dst, uint64_t src, uint64_t bytes, F on_copy) {
        if (!bytes || dst == src) return;
        const bool from_any = filter.maybe_in(src, bytes);
        if (!from_any && !filter.maybe_in(dst, bytes)) return;
        thread_local std::vector<std::pair<uint64_t, uint64_t>> snap;
        thread_local std::vector<std::map<uint64_t, uint64_t>::node_type> nodes;
        snap.clear();
        if (from_any) each(src, src + bytes, [&](uint64_t at, uint64_t res) { snap.push_back({at - src, res}); });
        size_t k = 0;
        chunks(dst, bytes, [&](uint64_t lo, uint64_t hi) {
            const size_t first = k;
            while (k < snap.size() && dst + snap[k].first < hi) ++k;
            if (first == k && !filter.maybe_in(lo, hi - lo)) return;
            Shard& s = shard(lo);
            std::unique_lock<std::shared_mutex> lk(s.m);
            for (auto it = s.v.lower_bound(lo); it != s.v.end() && it->first < hi;) {
                filter.remove(it->first);
                nodes.push_back(s.v.extract(it++));
            }
            auto hint = s.v.lower_bound(lo);
            for (size_t j = first; j < k; ++j) {
                const uint64_t at = dst + snap[j].first;
                if (!nodes.empty()) {
                    auto node = std::move(nodes.back());
                    nodes.pop_back();
                    node.key() = at;
                    node.mapped() = snap[j].second;
                    hint = s.v.insert(hint, std::move(node));
                } else {
                    hint = s.v.emplace_hint(hint, at, snap[j].second);
                }
                ++hint;
                filter.add(at);
                on_copy(at, src + snap[j].first, snap[j].second);
            }
            nodes.clear();
        });
        if (snap.capacity() > 65536) { snap.clear(); snap.shrink_to_fit(); }
    }
};

} // namespace nr::hudcap

// ---- D3D12 HUD capture implementation ----
namespace TwoRadeonD3D12HudCap {

using Microsoft::WRL::ComPtr;
using nr::hudcap::Rec;

enum class Result { kOff, kCaptured, kClean, kMissed };
inline constexpr uint8_t kRestrictedInput = 2;
inline constexpr uint8_t kPreDispatch = 3;

struct Frame {
    Result result = Result::kOff;
    ID3D12Resource* hudless = nullptr; // lives in D3D12_RESOURCE_STATE_COMMON when kCaptured
    bool chain = false;                // true when sourced from Chain Capture (needs HudMode 5 check)
    bool chainTrusted = false;         // true after 15 consecutive passing checks
    bool chainZeroDiff = false;        // true after 15 consecutive 0-diff frames (identical copy of backbuffer)
    uint64_t chainImage = 0;           // original game intermediate texture address (for ChainChecked)
    uint64_t validationKey = 0;        // rotating textures can share the same compute pipeline
    uint8_t chainHow = 0;              // 0 = write-side end/before overlay, 1 = final pass SRV input
    std::shared_ptr<void> chainKeep;   // keeps snapshot alive through Present copy
    std::string why;
    std::string recsSummary;           // compact trace of this frame's records on back & chain
    std::string chainDiag;             // non-empty on change: final pass SRV inputs & skipped full-res DXGI formats
    std::string hookDiag;              // reported once: D3D12 device/list hook module & VT fallback details
    bool broken = false;
    size_t recsCount = 0;
    size_t rtvCount = 0;
    size_t psoCount = 0;
    uint32_t backCount = 0;
    uint32_t chainWriteCopies = 0;
    uint32_t chainInputCopies = 0;
    uint32_t finalInputCount = 0;
};

// Marks plugin-owned D3D12 commands so capture hooks ignore them.
struct OwnScope {
    OwnScope();
    ~OwnScope();
    OwnScope(const OwnScope&) = delete;
    OwnScope& operator=(const OwnScope&) = delete;
};

namespace Detail {

inline thread_local int t_own = 0;

// Verbatim upstream reasons on kUnknown records
enum : uint8_t { kWhyPso = 1, kWhySignature = 2, kWhyRaster = 3, kWhyComputeUav = 4, kWhyBundle = 5, kWhyComputeView = 6 };
inline constexpr uint8_t kCleared = 6;
inline constexpr uint64_t kChainSpareKeep = 120;
inline constexpr uint64_t kChainReuseDelayPresents = 4;

inline const GUID kIndirectMetadata = {0x3e2d7614, 0xbcd9, 0x4a7b, {0x99, 0xaf, 0x22, 0x37, 0x6c, 0x9d, 0x13, 0x01}};
struct IndirectMetadata {
    uint32_t version = 1;
    nr::hudcap::IndirectKind kind = nr::hudcap::IndirectKind::Unknown;
};

inline nr::hudcap::IndirectKind SignatureKind(ID3D12CommandSignature* sig) {
    IndirectMetadata data{};
    UINT size = sizeof(data);
    if (!sig || FAILED(sig->GetPrivateData(kIndirectMetadata, &size, &data)) || size != sizeof(data) || data.version != 1)
        return nr::hudcap::IndirectKind::Unknown;
    return data.kind;
}

struct StreamDesc {
    SIZE_T size;
    void* stream;
};

struct PsoFacts {
    int8_t depth = -1; // 1 on, 0 off, -1 default, -2 unknown
    int8_t blend = -1; // 1 on, 0 off, -1 default, -2 unknown
};

inline PsoFacts facts_of_desc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d) {
    PsoFacts f{};
    if (!d) return f;
    f.depth = (d->DepthStencilState.DepthEnable && d->DSVFormat != DXGI_FORMAT_UNKNOWN) ? 1 : 0;
    f.blend = d->BlendState.RenderTarget[0].BlendEnable ? 1 : 0;
    return f;
}

// Verbatim port of upstream nr_asi_hudcap.cpp facts_of_stream()
inline PsoFacts facts_of_stream(const StreamDesc* d) {
    PsoFacts f{};
    if (!d || !d->stream) return f;
    const uint8_t* p = static_cast<const uint8_t*>(d->stream);
    const uint8_t* end = p + d->size;
    static const uint32_t kPayload[30] = {8, 16, 16, 16, 16, 16, 16, 32, 328, 4, 44, 52, 16, 4, 4, 36, 4, 8, 4, 16, 4,
                                          56, 24, 0, 16, 16, 60, 44, 40, 16};
    static const uint32_t kAlign[30] = {8, 8, 8, 8, 8, 8, 8, 8, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 8, 4,
                                        4, 8, 0, 8, 8, 4, 4, 4, 8};
    bool depth_set = false, dsv_known = false, dsv_format = false, whole = true;
    int depth_enable = -1;
    while (p + sizeof(UINT) <= end) {
        UINT type = 0;
        std::memcpy(&type, p, sizeof type);
        if (type >= 30 || !kPayload[type]) { whole = false; break; }
        const size_t at = (sizeof(UINT) + kAlign[type] - 1) / kAlign[type] * kAlign[type];
        const uint8_t* payload = p + at;
        if (payload + kPayload[type] > end) { whole = false; break; }
        if (type == 8) { // BLEND: RenderTarget[0].BlendEnable after two BOOLs
            BOOL b = FALSE;
            std::memcpy(&b, payload + 8, sizeof b);
            f.blend = b ? 1 : 0;
        } else if (type == 11 || type == 21 || type == 26) { // DEPTH_STENCIL / 1 / 2: DepthEnable first
            BOOL b = FALSE;
            std::memcpy(&b, payload, sizeof b);
            depth_enable = b ? 1 : 0;
            depth_set = true;
        } else if (type == 16) { // DEPTH_STENCIL_FORMAT
            DXGI_FORMAT fm = DXGI_FORMAT_UNKNOWN;
            std::memcpy(&fm, payload, sizeof fm);
            dsv_known = true;
            dsv_format = fm != DXGI_FORMAT_UNKNOWN;
        }
        p += (at + kPayload[type] + sizeof(void*) - 1) / sizeof(void*) * sizeof(void*);
    }
    if (depth_set) f.depth = (depth_enable && (!dsv_known || dsv_format)) ? 1 : 0;
    else if (dsv_known && whole) f.depth = dsv_format ? 1 : 0;
    else if (!whole) f.depth = -2;
    if (f.blend < 0) f.blend = whole ? 0 : -2;
    return f;
}

inline int format_group(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 1;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 2;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 3;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 4;
    case DXGI_FORMAT_R11G11B10_FLOAT: return 5;
    default: return 100 + int(f);
    }
}

struct ChainSnapshot {
    uint64_t validationKey = 0;
    std::shared_ptr<ChainSnapshot> debugAfter;
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12Resource> dst;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t retiredAt = 0;
    bool ready(uint64_t nowPresent) const { return nowPresent >= retiredAt + kChainReuseDelayPresents; }
};

// Some engines bind a rotating descriptor before the PRESENT -> RENDER_TARGET transition.
// Require two complete rotations and revoke on any gap or mismatch.
struct ReverseRotation {
    uint64_t images[8]{};
    uint64_t base = 0, epoch = 0, frame = 0;
    unsigned next = 0, streak = 0, stride = 0, count = 0;

    template<size_t N>
    bool observe(const uint64_t (&backs)[N], unsigned slot, uint64_t handle,
                 unsigned step, uint64_t generation, uint64_t present, unsigned n = N) {
        if (n < 2 || n > N || n > 8 || slot >= n || !step || handle <= uint64_t(slot) * step) {
            streak = 0;
            return false;
        }
        for (unsigned i = 0; i < n; ++i) {
            if (!backs[i] || std::find(backs, backs + i, backs[i]) != backs + i) {
                streak = 0;
                return false;
            }
        }
        const uint64_t start = handle - uint64_t(slot) * step;
        if (generation != epoch || present != frame + 1 || slot != next || count != n ||
            step != stride || start != base || !std::equal(backs, backs + n, images))
            streak = 0;
        std::copy(backs, backs + n, images);
        count = n;
        base = start;
        epoch = generation;
        frame = present;
        stride = step;
        next = (slot + 1) % n;
        if (streak < 2 * n) ++streak;
        return streak == 2 * n;
    }
};

// Never inject provisional pairs into the normal scene/overlay classifier.
// Identity follows the rendering operation and ordinal, not rotating addresses.
struct PairKey {
    uint64_t epoch=0, pipeline=0;
    unsigned format=0, trial=0, count=0;
    unsigned left=0,right=0;
    bool operator==(const PairKey& other) const {
        // Total count is telemetry. Unrelated textures can appear or disappear
        // while the actual input pair and its verified direction stay stable.
        return epoch==other.epoch && pipeline==other.pipeline && format==other.format &&
               trial==other.trial && left==other.left && right==other.right;
    }
};
struct CaptureChoice { bool seekPair, usePair, validateChain; };
inline CaptureChoice ChooseCapture(bool pq, bool captured, bool chain, bool trusted,
                                   bool zeroDiff, bool pairReady, unsigned probeTick, bool pairApproved) {
    const bool weak=pq && captured && chain && (!trusted || zeroDiff);
    const bool seek=!captured || weak;
    // Give a new chain regular validation samples even with continuous probes.
    const bool sampleChain=weak && !pairApproved && !zeroDiff && probeTick%4==0;
    return {seek,seek && pairReady && !sampleChain,weak};
}
struct PairHistory {
    PairKey key{};
    unsigned direction=0, streak=0, misses=0, last=0;
    bool pq=false;
    // Bridge short probe gaps with direction metadata only. Pixels and GPU
    // scene checks always come from the current present.
    bool recent(const PairKey& k,unsigned frame,bool isPq) const {
        return pq==isPq && k==key && frame-last<=(pq ? (streak>=8 ? 30u : 12u) : 4u);
    }
    unsigned approved(const PairKey& k, unsigned frame,bool isPq=false) const {
        return streak>=8 && recent(k,frame,isPq) ? direction : 0;
    }
    // Results arrive after the matching slot's fence, never synchronously.
    bool observe(const PairKey& k,unsigned frame,unsigned n,unsigned a,unsigned b,unsigned bad,
                 unsigned total,unsigned limit,bool isPq=false) {
        if (!recent(k,frame,isPq)) { *this={}; key=k; pq=isPq; }
        last=frame;
        const unsigned hi=std::max(a,b), lo=std::min(a,b);
        // Small HUD diffs keep the 10% vote floor. Larger translucent or shadowed
        // UI regions can contain many faint pixels below the vote margin alongside
        // thousands of unanimous text/icon votes, so allow >= 2% once >= 256 strong
        // votes agree while keeping >4:1 dominance and clean scene cross-checks.
        const unsigned minVotes=std::max(12u,std::min(n/10u,std::max(256u,n/50u)));
        const bool sceneClean=bad<=total/2048u;
        const bool valid=n>=16 && n<=limit && sceneClean && hi>=minVotes && hi>4u*lo;
        if (!valid) {
            const bool hadTrust=streak>=8 && direction!=0;
            if (hadTrust) {
                // Clean no-HUD frame on an already-verified pair: both inputs still
                // match each other and the final scene, so keep the lock instead of
                // dropping to single-image and rotating candidates.
                if (n<16 && sceneClean) { misses=0; return false; }
                ++misses;
                const unsigned opp=(direction==1) ? b : a;
                const unsigned same=(direction==1) ? a : b;
                const bool contradictory=!sceneClean || n>limit ||
                    (opp>=12u && opp>=same) || (hi>=minVotes && hi<=4u*lo);
                if (!contradictory && misses<6) return false;
                streak=0; direction=0;
                if (misses>=6) { *this={}; return true; }
                return false;
            }
            // Empty or unrelated pairs must not monopolize the search.
            ++misses;
            streak=0; direction=0;
            if (misses>=6) { *this={}; return true; }
            return false;
        }
        const unsigned d=a>b?1:2;
        if (direction!=d) streak=0;
        direction=d; misses=0; streak=std::min(streak+1,8u);
        return false;
    }
};

struct ProbeImage {
    std::shared_ptr<ChainSnapshot> snapshot;
    uint64_t address;
    bool before;
};
struct ProbeBatch {
    PairKey key{};
    uint64_t back = 0, present = 0, epoch = 0;
    ID3D12CommandQueue* queue = nullptr; // identity only
    std::vector<ProbeImage> images;
};
struct ListState {
    std::shared_ptr<ProbeBatch> probe;
    // Sampled command-list history. Addresses here are identifiers only.
    struct Writer {
        std::shared_ptr<ChainSnapshot> beforeDispatch;
        uint64_t image = 0, view = 0, copySource = 0;
        unsigned before = 0, write = 0, after = 0, transitions = 0;
        unsigned draws = 0, indexed = 0, indirect = 0, dispatches = 0, clears = 0;
        bool active = false;
        struct DrawInfo {
            void* pso = nullptr;
            unsigned count = 0, instances = 0;
            float width = 0, height = 0;
            uint64_t heapCpu = 0, heapGpu = 0, heapCount = 0;
            uint64_t tables[4]{};
        } first, last;
    };
    std::vector<Writer> writers;
    ID3D12RootSignature* computeRoot = nullptr;
    std::shared_ptr<const nr::hudcap::RootLayout> computeLayout;
    uint64_t computeTables[64]{}, computeAddresses[64]{};
    bool computeUav[64]{};
    void resetCompute() {
        computeRoot = nullptr;
        computeLayout.reset();
        std::fill_n(computeTables, 64, 0);
        std::fill_n(computeAddresses, 64, 0);
    }
    uint64_t unknownView = 0;
    Writer* writer(uint64_t image, bool create) {
        for (auto& w : writers) if (w.image == image) return &w;
        if (!create || writers.size() >= 24) return nullptr;
        writers.push_back({});
        writers.back().image = image;
        return &writers.back();
    }
    struct ReadableInput {
        ComPtr<ID3D12Resource> resource;
        D3D12_RESOURCE_STATES state;
        uint64_t stamp;
    };
    std::vector<ReadableInput> readable;
    struct Cand {
        uint64_t image = 0;
        uint8_t last = 0;
        uint32_t state = 0;
        bool stateKnown = false;
    };
    struct BackState {
        uint64_t image = 0;
        uint32_t state = 0;
        uint64_t epoch = 0;
        bool valid = false;
    };

    std::mutex mtx;
    uint64_t back = 0;
    uint64_t rt = 0;
    uint64_t pendingView = 0, bindFrame = 0, reverseImage = 0;
    bool directView = false;
    unsigned reverseDraws = 0;
    void clearReverse() {
        if (!directView && reverseImage && back == reverseImage) back = 0;
        directView = false;
        pendingView = bindFrame = reverseImage = reverseDraws = 0;
    }
    bool dsv = false;
    bool inPass = false;
    ID3D12PipelineState* pso = nullptr;
    D3D12_VIEWPORT vp{};
    D3D12_RECT scissor{};
    uint8_t last = 0;
    std::vector<Rec> recs;
    std::vector<Cand> cands;
    ID3D12RootSignature* root = nullptr;
    std::shared_ptr<const nr::hudcap::RootLayout> layout;
    std::vector<uint64_t> tables;
    uint64_t heapCpu = 0, heapGpu = 0, heapCount = 0;
    std::vector<BackState> backStates;

    Cand* cand(uint64_t image, bool make) {
        if (!image) return nullptr;
        for (auto& c : cands) if (c.image == image) return &c;
        if (!make || cands.size() >= 64) return nullptr;
        cands.push_back({image, 0, 0, false});
        return &cands.back();
    }

    BackState* backState(uint64_t image, bool make) {
        if (!image) return nullptr;
        for (auto& b : backStates) if (b.image == image) return &b;
        if (!make || backStates.size() >= 16) return nullptr;
        backStates.push_back({image, 0, 0, false});
        return &backStates.back();
    }

    void reset() {
        clearReverse();
        back = 0; rt = 0; dsv = false; inPass = false;
        pso = nullptr; vp = {}; scissor = {}; last = 0;
        probe.reset();
        recs.clear(); cands.clear(); backStates.clear(); readable.clear();
        writers.clear();
        resetCompute();
        unknownView = 0;
        root = nullptr; layout.reset(); tables.clear();
        heapCpu = heapGpu = heapCount = 0;
    }
};

// Shared by DX12 hosts. Sample short windows, not every draw.
struct CaptureTrace {
    bool savePairs = false;
    std::atomic<bool> requestProbe{false}, seekPair{false};
    std::atomic<unsigned> pairTrial{0};
    std::atomic<unsigned> excludedQueues{0}, foreignQueues{0};
    // COM pointers are aligned. Bit zero distinguishes UAV from SRV in this
    // descriptor map. Never dereference cached identities.
    std::unique_ptr<nr::hudcap::ViewTable> computeViews;
    std::atomic<unsigned> pairsQueued{0};
    std::atomic<unsigned> sceneFallbacks{0};
    std::mutex textureLock;
    std::unordered_map<uint64_t, D3D12_RESOURCE_DESC> textures;
    std::mutex rotationLock;
    ReverseRotation rotation;
    std::atomic<unsigned> candidates{0}, accepted{0}, draws{0}, indexed{0}, indirect{0};
    using Logger = void (*)(const char*, ...);
    std::atomic<Logger> log{nullptr};
    std::atomic<unsigned> frame{0}, budget{0};
    std::atomic<unsigned> barriers{0}, backTransitions{0}, enhanced{0};
    std::atomic<unsigned> bindings{0}, unknownViews{0}, backBindings{0};
    std::atomic<unsigned> submitted{0}, missing{0};
    std::atomic<void*> hookedTable{nullptr};

    Logger drawSample() const {
        const unsigned n = frame.load(std::memory_order_relaxed);
        return (n <= 10 || n == 20 || n == 30 || n == 155 || n % 300 == 0) ? log.load() : nullptr;
    }

    Logger sample() {
        unsigned left = budget.load(std::memory_order_relaxed);
        while (left && !budget.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {}
        return left ? log.load() : nullptr;
    }
};

struct State {
    CaptureTrace trace;
    std::atomic<bool> armed{false};
    std::atomic<uint64_t> armEpoch{1};
    std::atomic<bool> chain{false};
    std::atomic<bool> viewsOn{true};
    std::atomic<bool> hasRtvs{false};
    std::atomic<bool> enhancedUnhooked{false};
    std::atomic<uint32_t> w{0}, h{0};
    std::atomic<int> backGroup{0};
    std::atomic<uint64_t> presents{0};
    std::atomic<uint64_t> chainStamp{0};
    std::atomic<uint32_t> copies{0};
    std::atomic<uint32_t> copiesWrite{0};
    std::atomic<uint32_t> copiesInput{0};
    std::atomic<ID3D12Resource*> hudless{nullptr};
    std::atomic<ID3D12Device*> device{nullptr};
    ComPtr<ID3D12Resource> hudlessHold;
    std::atomic<DXGI_FORMAT> hudlessFmt{DXGI_FORMAT_UNKNOWN};
    uint32_t hudlessW = 0, hudlessH = 0;

    std::atomic<UINT> rtvStep{0};
    std::atomic<UINT> srvStep{0};

    uint64_t cleanAt = 0;
    uint32_t capturedRun = 0;

    std::mutex hookMtx;
    bool earlyHooked = false;
    bool devHooked = false;
    bool listsHooked = false;
    bool listsTried = false;
    bool hooksBroken = false;
    bool hookDiagReported = false;
    std::string hookDiag;
    std::atomic<bool> hasObservedExecCl{false};
    ComPtr<ID3D12GraphicsCommandList> observedExecCl;
    uint32_t listsWaitExecTries = 0;
    std::atomic<bool> seenBackRtv{false};
    std::atomic<uint64_t> inferredBackRtv{0};
    std::atomic<uint64_t> execSeen{0};
    std::atomic<uint64_t> execMatched{0};

    std::mutex watchedMtx;
    std::vector<ID3D12Device*> watchedDevices;

    std::shared_mutex objMtx;
    std::unordered_map<SIZE_T, uint64_t> rtvToRes;
    std::unordered_map<void*, PsoFacts> psoFacts;

    std::atomic<uint64_t> backs[8]{};
    std::atomic<bool> backWatched[8]{};
    std::atomic<uint32_t> backCount{0};

    std::mutex listMtx;
    std::unordered_map<ID3D12GraphicsCommandList*, ListState> lists;

    std::mutex execMtx;
    std::vector<Rec> executed;
    std::shared_ptr<ProbeBatch> submittedProbe; // execMtx
    bool foreign = false;

    struct ChainDst {
        uint64_t image = 0;
        ID3D12Resource* dst = nullptr;
        uint64_t used = 0;
        uint64_t wrote = ~0ull;
        std::shared_ptr<ChainSnapshot> owner;
    };
    struct Check {
        uint64_t image = 0;
        uint64_t at = 0;
        uint32_t ok = 0;
        uint32_t bad = 0;
        uint32_t misfits = 0;
        uint32_t zeroDiffRun = 0;
        bool trusted = false;
        bool fitted = false;
        bool zeroDiff = false;
    };
    struct Refused {
        uint64_t image = 0;
        uint64_t until = 0;
        uint32_t strikes = 0;
    };

    std::mutex chainMtx;
    ChainDst chainDst[8]{};
    std::vector<std::shared_ptr<ChainSnapshot>> chainRetired;
    Check checks[4]{};
    std::vector<Refused> refused;
    uint64_t chainKeys[4]{};
    std::unordered_map<uint64_t, uint64_t> written;

    std::mutex diagMtx;
    std::vector<std::pair<uint64_t, uint32_t>> finalInputs;
    std::vector<std::pair<uint64_t, uint32_t>> finalInputsAll; // all full-res SRVs read by final pass (even other formats)
    std::unordered_set<uint32_t> otherFormats;                 // full-res DXGI formats rejected by format_group
    std::string lastChainDiag;

    nr::hudcap::ViewTable* views = nullptr;
    nr::hudcap::AddressBloom* uavViews = nullptr;

    State() {
        views = new nr::hudcap::ViewTable();
        uavViews = new nr::hudcap::AddressBloom();
    }
};

inline State& S() {
    static auto* s = new State();
    return *s;
}

inline ListState* ListOf(ID3D12GraphicsCommandList* cl) {
    thread_local ID3D12GraphicsCommandList* lastCl = nullptr;
    thread_local ListState* lastLs = nullptr;
    if (cl == lastCl) return lastLs;
    std::lock_guard<std::mutex> lk(S().listMtx);
    ListState* ls = &S().lists[cl];
    lastCl = cl;
    lastLs = ls;
    return ls;
}

inline bool IsBackBuffer(uint64_t resAddr) {
    if (!resAddr) return false;
    auto& st = S();
    for (const auto& b : st.backs) {
        if (b.load(std::memory_order_relaxed) == resAddr) return true;
    }
    return false;
}

inline bool IsArmed() {
    return !nr::hudcap::workerDepth && t_own == 0 && S().armed.load(std::memory_order_relaxed);
}

inline bool IsExcludedDeviceCall(const void* dev) {
    return nr::hudcap::workerDepth != 0 || t_own != 0 || nr::hudcap::IsWorkerDevice(dev);
}

inline UINT CachedDescStep(ID3D12Device* d, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    auto& st = S();
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        UINT step = st.rtvStep.load(std::memory_order_relaxed);
        if (!step && d) {
            step = d->GetDescriptorHandleIncrementSize(type);
            if (step) st.rtvStep.store(step, std::memory_order_relaxed);
        }
        return step;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        UINT step = st.srvStep.load(std::memory_order_relaxed);
        if (!step && d) {
            step = d->GetDescriptorHandleIncrementSize(type);
            if (step) st.srvStep.store(step, std::memory_order_relaxed);
        }
        return step;
    }
    return 0;
}

inline void RememberPso(void** out, const PsoFacts& f) {
    if (!out || !*out) return;
    std::unique_lock<std::shared_mutex> lk(S().objMtx);
    S().psoFacts[*out] = f;
}

inline void CopyRtvViews(SIZE_T dst, SIZE_T src, UINT n, UINT step) {
    if (!step || !n) return;
    std::unique_lock<std::shared_mutex> lk(S().objMtx);
    for (UINT i = 0; i < n; ++i) {
        const auto it = S().rtvToRes.find(src + SIZE_T(i) * step);
        if (it != S().rtvToRes.end()) S().rtvToRes[dst + SIZE_T(i) * step] = it->second;
        else S().rtvToRes.erase(dst + SIZE_T(i) * step);
    }
}

inline void CopySrvViews(SIZE_T dst, SIZE_T src, UINT n, UINT step) {
    if (!step || !n) return;
    S().views->copy(dst, src, uint64_t(n) * step, [](uint64_t, uint64_t, uint64_t) {});
    if (auto* views = S().trace.computeViews.get())
        views->copy(dst, src, uint64_t(n) * step, [](uint64_t, uint64_t, uint64_t) {});
}

inline void MarkWritten(uint64_t image) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.chainMtx);
    if (st.written.size() > 4096) st.written.clear();
    st.written[image] = st.chainStamp.load(std::memory_order_relaxed);
}

inline bool ChainCandidate(ID3D12Resource* r) {
    if (!r || !S().chain.load(std::memory_order_relaxed)) return false;
    const uint64_t h = reinterpret_cast<uint64_t>(r);
    if (IsBackBuffer(h)) return false;
    const auto& st = S();
    const uint32_t bw = st.w.load(std::memory_order_relaxed);
    const uint32_t bh = st.h.load(std::memory_order_relaxed);
    if (!bw || !bh) return false;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != bw || d.Height != bh ||
        d.DepthOrArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1)
        return false;
    if (format_group(d.Format) != st.backGroup.load(std::memory_order_relaxed)) {
        auto& mutSt = S();
        std::lock_guard<std::mutex> dlk(mutSt.diagMtx);
        mutSt.otherFormats.insert(uint32_t(d.Format));
        return false;
    }
    return true;
}

inline bool ChainWanted(uint64_t image) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.chainMtx);
    const uint64_t now = st.chainStamp.load(std::memory_order_relaxed);
    for (const auto& x : st.refused) {
        if (x.image == image && x.until > now) return false;
    }
    return true;
}

// Under chainMtx
inline std::shared_ptr<ChainSnapshot> ChainPruneLocked(uint64_t now, bool take, DXGI_FORMAT requested = DXGI_FORMAT_UNKNOWN) {
    auto& st = S();
    ID3D12Device* dev = st.device.load(std::memory_order_relaxed);
    const uint32_t bw = st.w.load(std::memory_order_relaxed);
    const uint32_t bh = st.h.load(std::memory_order_relaxed);
    const DXGI_FORMAT fmt = requested == DXGI_FORMAT_UNKNOWN ? st.hudlessFmt.load() : requested;
    auto fits = [&](const std::shared_ptr<ChainSnapshot>& s) {
        return s && s->device == dev && s->w == bw && s->h == bh && s->format == fmt;
    };
    std::shared_ptr<ChainSnapshot> snapshot;
    if (take) {
        auto best = st.chainRetired.end();
        for (auto it = st.chainRetired.begin(); it != st.chainRetired.end(); ++it) {
            if (it->use_count() == 1 && fits(*it) && (*it)->ready(now) &&
                (best == st.chainRetired.end() || (*it)->retiredAt >= (*best)->retiredAt)) {
                best = it;
            }
        }
        if (best != st.chainRetired.end()) {
            snapshot = std::move(*best);
            st.chainRetired.erase(best);
        }
    }
    for (auto it = st.chainRetired.begin(); it != st.chainRetired.end();) {
        if (it->use_count() != 1 || !(*it)->ready(now) || ((*it)->device == dev && (*it)->w == bw && (*it)->h == bh &&
                now - (*it)->retiredAt < kChainSpareKeep)) {
            ++it;
            continue;
        }
        it = st.chainRetired.erase(it);
    }
    return snapshot;
}

inline void ChainRetireLocked(std::shared_ptr<ChainSnapshot>&& s) {
    if (!s) return;
    s->retiredAt = S().chainStamp.load(std::memory_order_relaxed);
    S().chainRetired.push_back(std::move(s));
}

inline std::shared_ptr<ChainSnapshot> ChainDstFor(uint64_t image, DXGI_FORMAT requested = DXGI_FORMAT_UNKNOWN) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.chainMtx);
    const uint64_t now = st.chainStamp.load(std::memory_order_relaxed);
    State::ChainDst* slot = nullptr;
    for (auto& e : st.chainDst) {
        if (e.used != now || !e.dst) {
            if (!slot || e.used < slot->used) slot = &e;
        }
    }
    if (!slot) return {};
    if (slot->owner) ChainRetireLocked(std::move(slot->owner));
    *slot = {};
    std::shared_ptr<ChainSnapshot> snap = ChainPruneLocked(now, true, requested);
    ID3D12Device* dev = st.device.load(std::memory_order_relaxed);
    if (!dev || !st.w.load() || !st.h.load() || st.hudlessFmt == DXGI_FORMAT_UNKNOWN) return {};
    if (!snap) {
        snap = std::make_shared<ChainSnapshot>();
        snap->device = dev;
        snap->w = st.w.load(std::memory_order_relaxed);
        snap->h = st.h.load(std::memory_order_relaxed);
        snap->format = requested == DXGI_FORMAT_UNKNOWN ? st.hudlessFmt.load() : requested;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = snap->w; rd.Height = snap->h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = snap->format; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&snap->dst)))) {
            return {};
        }
    }
    snap->validationKey = 0;
    snap->debugAfter.reset();
    *slot = {image, snap->dst.Get(), now, ~0ull, snap};
    return snap;
}

// ---- Original function pointers ----
using PFN_CreateDevice       = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_CreateGraphicsPSO  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_CreateStreamPSO    = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const StreamDesc*, REFIID, void**);
using PFN_LoadGraphicsPSO    = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_LoadStreamPSO      = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, LPCWSTR, const StreamDesc*, REFIID, void**);
using PFN_CreateRootSig      = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using PFN_CreateCmdSig       = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
using PFN_CreateCBV          = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CreateSRV          = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CreateUAV          = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CreateRTV          = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CopyDescSimple     = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CopyDesc           = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);

using PFN_Reset              = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using PFN_DrawInstanced      = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using PFN_TraceDispatch      = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_DrawIndexed        = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using PFN_CopyTexRegion      = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using PFN_CopyResource       = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);
using PFN_Resolve            = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
using PFN_RSSetViewports     = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using PFN_RSSetScissorRects  = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);
using PFN_SetPSO             = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_ResourceBarrier    = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using PFN_ExecuteBundle      = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12GraphicsCommandList*);
using PFN_SetDescHeaps       = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using PFN_SetRootSig         = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using PFN_SetRootTable       = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using PFN_OMSetRT            = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_ClearRTV           = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT, const D3D12_RECT*);
using PFN_ExecuteIndirect    = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using PFN_BeginRenderPass    = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using PFN_EndRenderPass      = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*);
using PFN_Barrier7           = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const void*);

inline PFN_CreateDevice      real_create_device = nullptr;
inline PFN_CreateGraphicsPSO real_create_pso = nullptr;
inline PFN_CreateStreamPSO   real_create_stream = nullptr;
inline PFN_LoadGraphicsPSO   real_load_graphics = nullptr;
inline PFN_LoadStreamPSO     real_load_stream = nullptr;
inline PFN_CreateRootSig     real_create_root = nullptr;
inline PFN_CreateCmdSig      real_create_sig = nullptr;
inline PFN_CreateCBV         real_create_cbv = nullptr;
inline PFN_CreateSRV         real_create_srv = nullptr;
inline PFN_CreateUAV         real_create_uav = nullptr;
inline PFN_CreateRTV         real_create_rtv = nullptr;
inline PFN_CopyDescSimple    real_copy_desc_simple = nullptr;
inline PFN_CopyDesc          real_copy_desc = nullptr;

inline PFN_Reset             real_reset = nullptr;
inline PFN_DrawInstanced     real_draw = nullptr;
inline PFN_TraceDispatch     real_trace_dispatch = nullptr;
inline PFN_DrawIndexed       real_draw_indexed = nullptr;
inline PFN_CopyTexRegion     real_copy_region = nullptr;
inline PFN_CopyResource      real_copy_resource = nullptr;
inline PFN_Resolve           real_resolve = nullptr;
inline PFN_RSSetViewports    real_viewports = nullptr;
inline PFN_RSSetScissorRects real_scissors = nullptr;
inline PFN_SetPSO            real_set_pso = nullptr;
inline PFN_ResourceBarrier   real_barrier = nullptr;
inline PFN_ExecuteBundle     real_execute_bundle = nullptr;
inline PFN_SetDescHeaps      real_set_heaps = nullptr;
inline PFN_SetRootSig        real_set_root_sig = nullptr;
inline PFN_SetRootTable      real_set_table = nullptr;
inline PFN_SetRootSig        real_compute_root = nullptr;
inline PFN_SetRootTable      real_compute_table = nullptr;
using ComputeAddressFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
inline ComputeAddressFn real_compute_srv = nullptr, real_compute_uav = nullptr;
inline PFN_OMSetRT           real_set_targets = nullptr;
inline PFN_ClearRTV          real_clear_target = nullptr;
inline PFN_ExecuteIndirect   real_execute_indirect = nullptr;
inline PFN_BeginRenderPass   real_begin_pass = nullptr;
inline PFN_EndRenderPass     real_end_pass = nullptr;
inline PFN_Barrier7          real_barrier7 = nullptr;

inline bool EnsureDeviceHooked(ID3D12Device* dev);

inline void TransitionOwn(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (!cl || !r || a == b) return;
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    if (real_barrier) real_barrier(cl, 1, &bar);
    else cl->ResourceBarrier(1, &bar);
}

inline void CopySnapshot(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                         D3D12_RESOURCE_STATES state, ID3D12Resource* dst) {
    ++t_own;
    TransitionOwn(cl, src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionOwn(cl, dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    if (real_copy_resource) real_copy_resource(cl, dst, src);
    else cl->CopyResource(dst, src);
    TransitionOwn(cl, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    TransitionOwn(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    --t_own;
}

// Called with ls.mtx held.
inline void ChainCopy(ID3D12GraphicsCommandList* cl, ListState& ls, uint64_t image, D3D12_RESOURCE_STATES state, uint8_t how = 0) {
    if (ls.inPass || !image || !ChainWanted(image)) return;
    auto& st = S();
    const uint64_t now = st.chainStamp.load(std::memory_order_relaxed);
    if (how != 0) {
        std::lock_guard<std::mutex> lk(st.chainMtx);
        for (const auto& e : st.chainDst) if (e.image == image && e.wrote == now) return;
    }
    if (st.copies.fetch_add(1, std::memory_order_relaxed) >= 2 * nr::hudcap::kMaxCopies) return;
    const auto snap = ChainDstFor(image, how == kRestrictedInput ?
        reinterpret_cast<ID3D12Resource*>(image)->GetDesc().Format : DXGI_FORMAT_UNKNOWN);
    if (!snap || !snap->dst) return;
    if (how == 0) {
        std::lock_guard<std::mutex> lk(st.chainMtx);
        for (auto& e : st.chainDst) if (e.image == image) e.wrote = now;
    }
    (how ? st.copiesInput : st.copiesWrite).fetch_add(1, std::memory_order_relaxed);
    ID3D12Resource* src = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(image));
    ID3D12Resource* dst = snap->dst.Get();
    CopySnapshot(cl, src, state, dst);
    if (ls.recs.size() >= nr::hudcap::kMaxRecs) {
        ls.recs.clear();
        ls.recs.push_back({nr::hudcap::kLost, 0});
    }
    ls.recs.push_back({nr::hudcap::kChain, image, reinterpret_cast<uint64_t>(dst), how, snap});
}

// Descriptor addresses alone are not proof of resource lifetime.
inline void TraceTexture(CaptureTrace::Logger log, uint64_t gpu, uint64_t image, bool hint) {
    auto& st = S();
    D3D12_RESOURCE_DESC desc{};
    {
        std::lock_guard<std::mutex> lock(st.trace.textureLock);
        auto it = st.trace.textures.find(image);
        if (it != st.trace.textures.end()) desc = it->second;
    }
    log("HUDTRACE-SRV frame=%u source=%s gpu=%p resource=%p size=%llux%u fmt=%u full=%d compatible=%d",
        st.trace.frame.load(), hint ? "tableHint" : "declaredRange", (void*)gpu, (void*)image,
        desc.Width, desc.Height, unsigned(desc.Format), int(desc.Width == st.w && desc.Height == st.h),
        int(desc.Width && format_group(desc.Format) == st.backGroup));
}

// Only typed scene-color inputs that mode 5 can sample as float4. Signed
// normals, depth, integer and ambiguous typeless views are not color proof.
inline bool SceneColor(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: return true;
    default: return false;
    }
}

inline bool IsReadableTransition(const D3D12_RESOURCE_BARRIER& barrier) {
    if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
        barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) return false;
    const auto& t = barrier.Transition;
    constexpr unsigned writes = unsigned(D3D12_RESOURCE_STATE_RENDER_TARGET) | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                                D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST;
    constexpr unsigned reads = unsigned(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    return (t.Subresource == 0 || t.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) &&
           (unsigned(t.StateBefore) & writes) && (t.StateAfter & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
           !(unsigned(t.StateAfter) & ~reads);
}

// Retain only live resources observed on this list. Any later state change
// invalidates the proof, including a split transition or aliasing barrier.
inline void TrackReadableInput(ListState& ls, const D3D12_RESOURCE_BARRIER& barrier) {
    if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) ls.readable.clear();
    if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) return;
    auto* resource = barrier.Transition.pResource;
    auto& inputs = ls.readable;
    std::erase_if(inputs, [resource](const auto& item) { return item.resource.Get() == resource; });
    if (!resource || !IsReadableTransition(barrier) || inputs.size() >= 16 ||
        IsBackBuffer(reinterpret_cast<uint64_t>(resource))) return;
    auto& st = S();
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.Width != st.w.load() ||
        desc.Height != st.h.load()) return;
    if (auto log = st.trace.sample())
        log("HUDTRACE-LIVE frame=%u image=%p fmt=%u before=%x after=%x eligible=%d",
            st.trace.frame.load(), resource, unsigned(desc.Format), unsigned(barrier.Transition.StateBefore),
            unsigned(barrier.Transition.StateAfter), int(SceneColor(desc.Format)));
    if (!SceneColor(desc.Format) || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return;
    ComPtr<ID3D12Device> device;
    if (FAILED(resource->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != st.device.load()) return;
    inputs.push_back({ComPtr<ID3D12Resource>(resource), barrier.Transition.StateAfter, st.chainStamp.load()});
}

struct InputHint {
    uint64_t image = 0;
    size_t table = 0;
    uint64_t slot = 0;
    bool ambiguous = false;

    void add(uint64_t candidate, size_t index, uint64_t offset) {
        if (image && image != candidate) ambiguous = true;
        if (!image) {
            image = candidate;
            table = index;
            slot = offset;
        }
    }
};

inline void TraceWriterBarrier(ListState& ls, const D3D12_RESOURCE_BARRIER& barrier) {
    if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        for (auto& w : ls.writers) {
            w.active = false;
            w.beforeDispatch.reset();
        }
        return;
    }
    if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) return;
    const auto& t = barrier.Transition;
    const auto image = reinterpret_cast<uint64_t>(t.pResource);
    if (!image || IsBackBuffer(image)) return;
    constexpr unsigned writeMask = unsigned(D3D12_RESOURCE_STATE_RENDER_TARGET) |
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST;
    if (!((unsigned(t.StateBefore) | unsigned(t.StateAfter)) & writeMask)) return;
    auto& st = S();
    if (t.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET ||
        t.StateAfter != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        if (!ls.writer(image, false) && !st.trace.drawSample()) return;
    }
    const auto d = t.pResource->GetDesc();
    if (d.Width != st.w.load() || d.Height != st.h.load() || !SceneColor(d.Format)) return;
    // Avoid attributing dispatches from other devices to the game.
    ComPtr<ID3D12Device> owner;
    if (FAILED(t.pResource->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != st.device.load()) return;
    auto* w = ls.writer(image, true);
    if (!w) return;
    ++w->transitions;
    w->active = (unsigned(t.StateAfter) & writeMask) && barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
    if (w->active) {
        w->beforeDispatch.reset();
        w->dispatches = 0;
        w->before = unsigned(t.StateBefore);
        w->write = unsigned(t.StateAfter);
        w->view = ls.unknownView;
    } else {
        w->write = unsigned(t.StateBefore);
        w->after = unsigned(t.StateAfter);
    }
}

// The game's barrier batch has not executed yet. Do not move a copy across
// another transition of this resource or an aliasing barrier in the batch.
inline void CaptureBeforeDispatch(ID3D12GraphicsCommandList* cl, ListState& ls,
                                  const D3D12_RESOURCE_BARRIER* barriers, UINT index) {
    auto& st = S();
    const auto& b = barriers[index];
    if (ls.inPass || b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
        b.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) return;
    const auto& t = b.Transition;
    if (!t.pResource || t.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET ||
        t.StateAfter != D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
        (t.Subresource && t.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)) return;
    const uint64_t image = reinterpret_cast<uint64_t>(t.pResource);
    auto* writer = ls.writer(image, false);
    if (!writer || !writer->active || writer->beforeDispatch || writer->dispatches) return;
    const unsigned frame = st.trace.frame.load();
    for (UINT i = 0; i < index; ++i) {
        if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING ||
            (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
             barriers[i].Transition.pResource == t.pResource)) return;
    }
    const auto d = t.pResource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !SceneColor(d.Format) || (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        d.MipLevels != 1 || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        d.Width != st.w.load() || d.Height != st.h.load() || IsBackBuffer(image)) return;
    ComPtr<ID3D12Device> device;
    if (FAILED(t.pResource->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != st.device.load()) return;
    if (st.copies.fetch_add(1, std::memory_order_relaxed) >= 2 * nr::hudcap::kMaxCopies) return;
    auto snap = ChainDstFor(image, d.Format);
    if (!snap || snap->device != device.Get() || snap->format != d.Format ||
        snap->w != d.Width || snap->h != d.Height) return;
    CopySnapshot(cl, t.pResource, t.StateBefore, snap->dst.Get());
    writer->beforeDispatch = std::move(snap);
    if (auto log = st.trace.drawSample())
        log("HUDPRE frame=%u cl=%p image=%p state=4->8 snapshot=%p", frame, cl,
            t.pResource, writer->beforeDispatch->dst.Get());
}

inline void ReportWriter(CaptureTrace::Logger log, ID3D12GraphicsCommandList* cl, ListState& ls,
                         uint64_t image, unsigned step) {
    auto* w = ls.writer(image, false);
    if (!w) return;
    log("HUDTRACE-WRITER frame=%u cl=%p image=%p transitions=%u states=%x->%x->%x unknownView=%p draws=%u indexed=%u indirect=%u dispatchInWindow=%u clears=%u copySrc=%p",
        S().trace.frame.load(), cl, (void*)image, w->transitions, w->before, w->write, w->after,
        (void*)w->view, w->draws, w->indexed, w->indirect, w->dispatches, w->clears, (void*)w->copySource);
    const unsigned count = w->draws + w->indexed + w->indirect;
    for (unsigned i = 0; i < std::min(2u, count); ++i) {
        const auto& draw = i ? w->last : w->first;
        log("HUDTRACE-WRITE-DRAW image=%p which=%s pso=%p count=%u instances=%u vp=%.0fx%.0f",
            (void*)image, i ? "last" : "first", draw.pso, draw.count, draw.instances, draw.width, draw.height);
        for (unsigned index = 0; index < 4; ++index) {
            const auto table = draw.tables[index];
            if (!table || table < draw.heapGpu || (table - draw.heapGpu) % step) continue;
            const uint64_t base = (table - draw.heapGpu) / step;
            if (base >= draw.heapCount) continue;
            const uint64_t begin = draw.heapCpu + base * step;
            const uint64_t end = begin + std::min<uint64_t>(8, draw.heapCount - base) * step;
            S().views->each(begin, end, [&](uint64_t at, uint64_t src) {
                if (!src || src == image) return;
                auto& trace = S().trace;
                std::lock_guard<std::mutex> lock(trace.textureLock);
                const auto it = trace.textures.find(src);
                if (it == trace.textures.end()) return;
                const auto& d = it->second;
                log("HUDTRACE-UPSTREAM-HINT table=%u slot=%llu src=%p size=%llux%u fmt=%u",
                    index, (at - begin) / step, (void*)src, d.Width, d.Height, unsigned(d.Format));
            });
        }
    }
}

// Match the actual UAV rather than a game-specific root index. With
// no root metadata only the start of a bound table is unambiguous.
inline bool FullDispatch(UINT width, UINT height, UINT x, UINT y, UINT z) {
    if (!width || !height || !x || !y || z != 1) return false;
    for (unsigned sx : {4u, 8u, 16u, 32u})
        for (unsigned sy : {4u, 8u, 16u, 32u})
            if (x == (width - 1) / sx + 1 && y == (height - 1) / sy + 1) return true;
    return false;
}

inline bool MatchesHudDispatch(const ListState& ls, uint64_t image, UINT x, UINT y, UINT z) {
    auto& st = S();
    const UINT step = st.srvStep.load();
    if (!ls.pso || !ls.computeRoot || !st.trace.computeViews || !step || !image ||
        !FullDispatch(st.w.load(), st.h.load(), x, y, z)) return false;
    unsigned matches = 0;
    for (unsigned i = 0; i < 64; ++i) {
        const auto table = ls.computeTables[i];
        if (!table || table < ls.heapGpu || (table - ls.heapGpu) % step) continue;
        const uint64_t base = (table - ls.heapGpu) / step;
        if (base >= ls.heapCount) continue;
        auto inspect = [&](nr::hudcap::DescriptorSpan span) {
            span = nr::hudcap::clip_span(span, ls.heapCount - base);
            if (!span.count || span.count > 64) return;
            const uint64_t begin = ls.heapCpu + (base + span.offset) * step;
            st.trace.computeViews->each(begin, begin + span.count * step, [&](uint64_t at, uint64_t value) {
                if (value == (image | 1ull) && (at - begin) % step == 0) ++matches;
            });
        };
        if (!ls.computeLayout) inspect({0, 1});
        else if (i < ls.computeLayout->computeWrites.size())
            for (auto span : ls.computeLayout->computeWrites[i]) inspect(span);
    }
    return matches == 1;
}

inline bool SelectPreDispatch(ID3D12GraphicsCommandList* cl, ListState& ls, UINT step) {
    auto& st = S();
    const uint64_t stamp = st.chainStamp.load();
    const ListState::ReadableInput* selected = nullptr;
    std::shared_ptr<ChainSnapshot> snap;
    for (const auto& input : ls.readable) {
        if (input.stamp != stamp) continue;
        const uint64_t image = reinterpret_cast<uint64_t>(input.resource.Get());
        auto* w = ls.writer(image, false);
        if (!w || !w->beforeDispatch || !w->beforeDispatch->validationKey ||
            w->dispatches != 1 || w->active || w->write != D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
            w->after != unsigned(input.state)) continue;
        if (selected) return false;
        selected = &input;
        snap = w->beforeDispatch;
    }
    if (!selected || !ChainWanted(snap->validationKey) || ls.recs.size() >= nr::hudcap::kMaxRecs) return false;
    const auto image = reinterpret_cast<uint64_t>(selected->resource.Get());
    auto& trace = st.trace;
    const unsigned frame = trace.frame.load();
    const unsigned saved = trace.pairsQueued.load();
    if (trace.savePairs && saved < 2 && frame >= (saved ? 155u : 20u) && !snap->debugAfter) {
        auto after = ChainDstFor(image, snap->format);
        if (after && after->dst && after->device == snap->device && after->format == snap->format &&
            after->w == snap->w && after->h == snap->h) {
            CopySnapshot(cl, selected->resource.Get(), selected->state, after->dst.Get());
            snap->debugAfter = std::move(after);
        }
    }
    ls.recs.push_back({nr::hudcap::kChain, image, reinterpret_cast<uint64_t>(snap->dst.Get()), kPreDispatch, snap});
    ++st.copiesInput;
    {
        std::lock_guard<std::mutex> lock(st.diagMtx);
        st.finalInputs = {{image, unsigned(snap->format)}};
        st.finalInputsAll = st.finalInputs;
    }
    if (auto log = trace.drawSample()) {
        log("HUDPRE-SELECT frame=%u image=%p key=%llx snapshot=%p", frame, (void*)image,
            snap->validationKey, snap->dst.Get());
        if (trace.savePairs) ReportWriter(log, cl, ls, image, step);
    }
    return true;
}

inline void RestrictedInputs(ID3D12GraphicsCommandList* cl, ListState& ls, UINT step) {
    auto& st = S();
    auto log = st.trace.drawSample();
    InputHint hint;
    unsigned samples = 0;
    const auto stamp = st.chainStamp.load();
    for (size_t index = 0; index < ls.tables.size(); ++index) {
        const auto table = ls.tables[index];
        if (!table || table < ls.heapGpu || (table - ls.heapGpu) % step) continue;
        const uint64_t base = (table - ls.heapGpu) / step;
        if (base >= ls.heapCount) continue;
        auto inspect = [&](nr::hudcap::DescriptorSpan span) {
            span = nr::hudcap::clip_span(span, ls.heapCount - base);
            if (!span.count) return;
            const uint64_t begin = ls.heapCpu + (base + span.offset) * step;
            const uint64_t end = begin + std::min<uint64_t>(64, span.count) * step;
            st.views->each(begin, end, [&](uint64_t at, uint64_t image) {
                if (!image || IsBackBuffer(image) || (at - begin) % step) return;
                if (log && samples++ < 12) TraceTexture(log, ls.heapGpu + (at - ls.heapCpu), image, true);
                // Descriptors can outlive the resource. Join only with an
                // owned, still-readable same-list resource from this frame.
                for (const auto& item : ls.readable)
                    if (item.stamp == stamp && reinterpret_cast<uint64_t>(item.resource.Get()) == image)
                        hint.add(image, index, span.offset + (at - begin) / step);
            });
        };
        if (!ls.layout) inspect({0, 16});
        else if (index < ls.layout->tables.size())
            for (auto span : ls.layout->tables[index]) inspect(span);
    }
    const auto input = std::find_if(ls.readable.begin(), ls.readable.end(), [&](const auto& item) {
        return item.stamp == stamp && reinterpret_cast<uint64_t>(item.resource.Get()) == hint.image;
    });
    const char* status = "no-match";
    if (hint.ambiguous) status = "ambiguous";
    else if (hint.image && input == ls.readable.end()) status = "no-live-transition";
    else if (hint.image) {
        if (log) ReportWriter(log, cl, ls, hint.image, step);
        const size_t before = ls.recs.size();
        ChainCopy(cl, ls, hint.image, input->state, kRestrictedInput);
        const bool copied = ls.recs.size() > before && ls.recs.back().kind == nr::hudcap::kChain;
        status = copied ? "copied" : "copy-skipped";
        if (copied) {
            std::lock_guard<std::mutex> lock(st.diagMtx);
            st.finalInputs = {{hint.image, unsigned(input->resource->GetDesc().Format)}};
            st.finalInputsAll = st.finalInputs;
        }
    }
    if (log) log("HUDTRACE-RESTRICT frame=%u table=%zu slot=%llu image=%p live=%zu state=%x status=%s",
        st.trace.frame.load(), hint.table, hint.slot, (void*)hint.image, ls.readable.size(),
        input == ls.readable.end() ? 0u : unsigned(input->state), status);
}

// Called with ls.mtx held.
inline void ProbeFinalInputs(ID3D12GraphicsCommandList* cl, ListState& ls) {
    auto& st = S();
    const bool dump=st.trace.requestProbe.load();
    if ((!dump && !st.trace.seekPair.load()) || ls.probe || ls.inPass || !ls.back ||
        ls.readable.empty() || !cl || cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    ComPtr<ID3D12Device> dev;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev))) || dev.Get() != st.device.load()) return;
    auto probe = std::make_shared<ProbeBatch>();
    probe->present = st.presents.load();
    probe->epoch = st.armEpoch.load();
    probe->back = ls.back;
    const auto stamp = st.chainStamp.load();
    if (!dump) {
        if (!ls.pso || ls.readable.size()<2) return;
        struct Live { const ListState::ReadableInput* input; DXGI_FORMAT format; };
        Live live[16]{};
        unsigned n=0;
        for(auto i=ls.readable.rbegin();i!=ls.readable.rend() && n<16;++i) {
            if(i->stamp!=stamp || !i->resource) continue;
            const auto d=i->resource->GetDesc();
            if(SceneColor(d.Format) && d.Width==st.w.load() && d.Height==st.h.load())
                live[n++]={&*i,d.Format};
        }
        // Bounded by 16 live transitions. Test one pair per frame; adjacent
        // writes first. Only two GPU copies, irrespective of candidate count.
        struct Pick { unsigned a,b; };
        Pick choices[120]{};
        unsigned count=0;
        for(unsigned gap=1;gap<n;++gap) for(unsigned i=0;i+gap<n;++i)
            if(live[i].format==live[i+gap].format &&
               live[i].input->resource.Get()!=live[i+gap].input->resource.Get())
                choices[count++]={i,i+gap};
        if(!count) return;
        const unsigned trial=st.trace.pairTrial.load();
        const auto choice=choices[trial%count];
        probe->key={probe->epoch,reinterpret_cast<uint64_t>(ls.pso),
                    unsigned(live[choice.a].format),trial,count,choice.a,choice.b};
        for(unsigned idx:{choice.a,choice.b}) {
            auto& in=*live[idx].input;
            auto image=reinterpret_cast<uint64_t>(in.resource.Get());
            auto snap=ChainDstFor(image,live[idx].format);
            if(!snap || snap->device!=dev.Get() || snap->format!=live[idx].format ||
                snap->w!=st.w.load() || snap->h!=st.h.load()) return;
            probe->images.push_back({std::move(snap),image,false});
        }
        CopySnapshot(cl,live[choice.a].input->resource.Get(),live[choice.a].input->state,
                     probe->images[0].snapshot->dst.Get());
        CopySnapshot(cl,live[choice.b].input->resource.Get(),live[choice.b].input->state,
                     probe->images[1].snapshot->dst.Get());
        ls.probe=std::move(probe);
        return;
    }
    // Reuse existing pre-dispatch copies. Never read a raw descriptor address.
    for (const auto& w : ls.writers) {
        if (probe->images.size() >= 2) break;
        if (w.beforeDispatch && w.beforeDispatch->device == dev.Get()) {
            const bool dup = std::any_of(probe->images.begin(), probe->images.end(),
                [&](const ProbeImage& p) { return p.before && p.address == w.image; });
            if (!dup) probe->images.push_back({w.beforeDispatch, w.image, true});
        }
    }
    for (auto it = ls.readable.rbegin(); it != ls.readable.rend() && probe->images.size() < 8; ++it) {
        if (it->stamp != stamp || !it->resource) continue;
        const auto d = it->resource->GetDesc();
        if (!SceneColor(d.Format) || d.Width != st.w.load() || d.Height != st.h.load()) continue;
        const auto image = reinterpret_cast<uint64_t>(it->resource.Get());
        const bool dup = std::any_of(probe->images.begin(), probe->images.end(),
            [&](const ProbeImage& p) { return !p.before && p.address == image; });
        if (dup) continue;
        auto snap = ChainDstFor(image, d.Format);
        if (!snap || snap->device != dev.Get() || snap->format != d.Format ||
            snap->w != d.Width || snap->h != d.Height) continue;
        CopySnapshot(cl, it->resource.Get(), it->state, snap->dst.Get());
        probe->images.push_back({std::move(snap), image, false});
    }
    if (!probe->images.empty()) ls.probe = std::move(probe);
}

inline void ChainInputs(ID3D12GraphicsCommandList* cl, ListState& ls, bool verifiedTriangle = false) {
    auto& st = S();
    const UINT srvStep = st.srvStep.load(std::memory_order_relaxed);
    auto log = ls.reverseImage ? st.trace.drawSample() : nullptr;
    if (log) {
        log("HUDTRACE-INPUT frame=%u root=%p layout=%d tables=%zu bound=%zu heap=%llu step=%u",
            st.trace.frame.load(), ls.root, int(bool(ls.layout)), ls.tables.size(),
            size_t(std::count_if(ls.tables.begin(), ls.tables.end(), [](uint64_t t) { return t != 0; })),
            ls.heapCount, srvStep);
    }
    if (verifiedTriangle && ls.root && srvStep && ls.heapCount && !ls.inPass &&
        ls.reverseImage && ls.reverseImage == ls.back && ls.reverseDraws == 1 && ls.bindFrame == st.presents.load()) {
        ProbeFinalInputs(cl, ls);
        if (SelectPreDispatch(cl, ls, srvStep)) return;
        const auto before = ls.recs.size();
        RestrictedInputs(cl, ls, srvStep);
        if (before != ls.recs.size()) return;
    }
    if (!ls.layout || !srvStep || !ls.heapCount) return;
    std::vector<std::pair<uint64_t, uint64_t>> probes;
    for (size_t i = 0; i < ls.tables.size() && i < ls.layout->tables.size(); ++i) {
        const uint64_t table = ls.tables[i];
        if (table < ls.heapGpu || (table - ls.heapGpu) % srvStep) continue;
        const uint64_t base = (table - ls.heapGpu) / srvStep;
        if (base >= ls.heapCount) continue;
        for (auto span : ls.layout->tables[i]) {
            span = nr::hudcap::clip_span(span, ls.heapCount - base);
            if (!span.count) continue;
            const uint64_t begin = ls.heapCpu + (base + span.offset) * srvStep;
            const uint64_t end = begin + span.count * srvStep;
            st.views->each(begin, end, [&](uint64_t at, uint64_t res) {
                probes.push_back({ls.heapGpu + (at - ls.heapCpu), res});
            });
        }
    }
    std::vector<std::pair<uint64_t, uint32_t>> seen;
    std::vector<std::pair<uint64_t, uint32_t>> seenAll;
    if (log) {
        log("HUDTRACE-RANGES frame=%u descriptors=%zu", st.trace.frame.load(), probes.size());
        for (size_t i = 0; i < probes.size() && i < 16; ++i)
            TraceTexture(log, probes[i].first, probes[i].second, false);
    }
    const uint32_t bw = st.w.load(std::memory_order_relaxed);
    const uint32_t bh = st.h.load(std::memory_order_relaxed);
    for (const auto& probe : probes) {
        const uint64_t image = probe.second;
        if (!image) continue;
        auto* res = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(image));
        // A declared table (especially large bindless heaps) can contain unused, stale
        // descriptors pointing to destroyed textures after level/save reload. Never
        // dereference res->GetDesc() on unverified probe addresses; always read the
        // creation-time metadata cache until a live current-frame write is proven.
        if (!IsBackBuffer(image) && bw && bh) {
            bool foundMeta = false;
            D3D12_RESOURCE_DESC rd{};
            {
                std::lock_guard<std::mutex> lock(st.trace.textureLock);
                auto it = st.trace.textures.find(image);
                if (it != st.trace.textures.end()) { rd = it->second; foundMeta = true; }
            }
            if (ls.reverseImage && !foundMeta) continue;
            if (foundMeta) {
                if (ls.reverseImage && (rd.Width != bw || rd.Height != bh)) continue;
                if (rd.Width == bw && rd.Height == bh) {
                    const auto entry = std::make_pair(image, uint32_t(rd.Format));
                    if (std::find(seenAll.begin(), seenAll.end(), entry) == seenAll.end()) seenAll.push_back(entry);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(st.chainMtx);
            const auto it = st.written.find(image);
            const uint64_t now = st.chainStamp.load(std::memory_order_relaxed);
            if (it == st.written.end() || it->second != now) continue;
        }
        bool dup = false;
        for (const auto& x : seen) dup = dup || x.first == image;
        if (dup || !ChainCandidate(res)) continue;
        seen.push_back({image, uint32_t(res->GetDesc().Format)});
        const ListState::Cand* c = ls.cand(image, false);
        const D3D12_RESOURCE_STATES curSt = c && c->stateKnown
            ? D3D12_RESOURCE_STATES(c->state)
            : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        ChainCopy(cl, ls, image, curSt, 1);
    }
    std::lock_guard<std::mutex> lk(st.diagMtx);
    st.finalInputs = std::move(seen);
    st.finalInputsAll = std::move(seenAll);
}

// Verbatim upstream chain_write() (called with ls.mtx held)
inline void ChainWrite(ID3D12GraphicsCommandList* cl, ListState& ls, uint64_t image, uint8_t kind, D3D12_RESOURCE_STATES state) {
    MarkWritten(image);
    ListState::Cand* c = ls.cand(image, true);
    if (!c) return;
    if (kind == nr::hudcap::kOverlay && c->last == nr::hudcap::kScene) ChainCopy(cl, ls, image, state, 0);
    c->last = kind;
}

// Verbatim upstream write() (called with ls.mtx held)
inline void RecordWrite(ID3D12GraphicsCommandList* cl, ListState& ls, uint64_t backAddr, uint8_t kind,
                        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET) {
    if (!backAddr) return;
    auto& st = S();
    if (kind == nr::hudcap::kOverlay && ls.last != nr::hudcap::kOverlay) {
        if (!ls.inPass && st.hudless.load(std::memory_order_acquire) &&
            st.copies.fetch_add(1, std::memory_order_relaxed) < nr::hudcap::kMaxCopies) {
            ID3D12Resource* dst = st.hudless.load(std::memory_order_acquire);
            if (dst) {
                ++t_own;
                ID3D12Resource* src = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(backAddr));
                TransitionOwn(cl, src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                TransitionOwn(cl, dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                if (real_copy_resource) real_copy_resource(cl, dst, src);
                else cl->CopyResource(dst, src);
                TransitionOwn(cl, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                TransitionOwn(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
                --t_own;
                ls.recs.push_back({nr::hudcap::kCopy, backAddr, reinterpret_cast<uint64_t>(dst)});
            }
        }
    }
    if (ls.recs.size() >= nr::hudcap::kMaxRecs) {
        ls.recs.clear();
        ls.recs.push_back({nr::hudcap::kLost, backAddr});
    }
    ls.recs.push_back({kind, backAddr, 0, uint8_t(kind == nr::hudcap::kUnknown ? kWhyPso : 0)});
    ls.last = kind;
}

// Verbatim upstream draw_kind()
inline uint8_t ClassifyDraw(const ListState& ls, uint32_t vertices, uint32_t instances, bool indirect,
                            bool directBackDraw = false) {
    PsoFacts f{};
    bool registered = false;
    if (ls.pso) {
        std::shared_lock<std::shared_mutex> lk(S().objMtx);
        if (auto it = S().psoFacts.find(ls.pso); it != S().psoFacts.end()) {
            f = it->second;
            registered = true;
        } else {
            f.depth = -2;
            f.blend = -2;
        }
    }
    nr::hudcap::Draw d{};
    d.dsv = ls.dsv;
    d.depth = f.depth;
    d.blend = f.blend;
    d.scissor_on = true; // D3D12 always cuts by its scissor (verbatim upstream)
    d.vp[0] = ls.vp.TopLeftX; d.vp[1] = ls.vp.TopLeftY;
    d.vp[2] = ls.vp.Width;    d.vp[3] = ls.vp.Height;
    d.sc[0] = ls.scissor.left; d.sc[1] = ls.scissor.top;
    d.sc[2] = ls.scissor.right; d.sc[3] = ls.scissor.bottom;
    d.vertices = vertices;
    d.instances = instances;
    d.indirect = indirect;
    const unsigned width = S().w.load(std::memory_order_relaxed);
    const unsigned height = S().h.load(std::memory_order_relaxed);
    const auto kind = nr::hudcap::draw_kind(d, width, height);
    if (!directBackDraw || !ls.reverseImage || ls.reverseImage != ls.back) return kind;

    // Only the first direct fullscreen triangle on a verified binding.
    // Keep the heuristic local to this draw, never cache guessed PSO facts.
    const bool fallback = kind == nr::hudcap::kUnknown && ls.pso && f.blend == -2 &&
        !indirect && !ls.dsv && !ls.inPass && ls.reverseDraws == 1 && vertices == 3 && instances == 1 &&
        width && height && ls.vp.TopLeftX == 0 && ls.vp.TopLeftY == 0 &&
        ls.vp.Width == float(width) && ls.vp.Height == float(height) &&
        ls.scissor.left <= 0 && ls.scissor.top <= 0 &&
        ls.scissor.right >= LONG(width) && ls.scissor.bottom >= LONG(height);
    auto& trace = S().trace;
    if (fallback) ++trace.sceneFallbacks;
    if (auto log = trace.drawSample()) {
        log("HUDTRACE-PSO frame=%u pso=%p registered=%d blend=%d depth=%d scissor=%ld,%ld,%ld,%ld raw=%u fallback=%d",
            trace.frame.load(), ls.pso, int(registered), int(f.blend), int(f.depth),
            ls.scissor.left, ls.scissor.top, ls.scissor.right, ls.scissor.bottom, unsigned(kind), int(fallback));
    }
    return fallback ? uint8_t(nr::hudcap::kScene) : kind;
}

// ---- Device & Pipeline Library hooks ----
inline HRESULT WINAPI hk_create_device(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** out) {
    const HRESULT hr = real_create_device(adapter, level, iid, out);
    if (SUCCEEDED(hr) && out && *out && t_own == 0 && !nr::hudcap::workerDepth) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&d))) && d) {
            if (!nr::hudcap::IsWorkerDevice(d) && EnsureDeviceHooked(d)) {
                auto& st = S();
                std::lock_guard<std::mutex> lk(st.watchedMtx);
                if (std::find(st.watchedDevices.begin(), st.watchedDevices.end(), d) == st.watchedDevices.end()) {
                    st.watchedDevices.push_back(d);
                }
            }
            d->Release();
        }
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hk_create_pso(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    const HRESULT hr = real_create_pso(dev, desc, riid, out);
    if (SUCCEEDED(hr) && !IsExcludedDeviceCall(dev)) RememberPso(out, facts_of_desc(desc));
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hk_create_stream(ID3D12Device* dev, const StreamDesc* desc, REFIID riid, void** out) {
    const HRESULT hr = real_create_stream(dev, desc, riid, out);
    if (SUCCEEDED(hr) && !IsExcludedDeviceCall(dev)) RememberPso(out, facts_of_stream(desc));
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hk_load_graphics(IUnknown* lib, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    const HRESULT hr = real_load_graphics(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && t_own == 0 && !nr::hudcap::workerDepth) RememberPso(out, facts_of_desc(desc));
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hk_load_stream(IUnknown* lib, LPCWSTR name, const StreamDesc* desc, REFIID riid, void** out) {
    const HRESULT hr = real_load_stream(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && t_own == 0 && !nr::hudcap::workerDepth) RememberPso(out, facts_of_stream(desc));
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hk_create_root(ID3D12Device* d, UINT node, const void* bytes, SIZE_T size, REFIID iid, void** out) {
    const HRESULT hr = real_create_root(d, node, bytes, size, iid, out);
    if (SUCCEEDED(hr) && out && *out && !IsExcludedDeviceCall(d)) {
        ID3D12RootSignature* root = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&root))) && root) {
            nr::hudcap::attach_root_layout(root, bytes, size);
            root->Release();
        }
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE hk_create_sig(ID3D12Device* d, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                               ID3D12RootSignature* root, REFIID iid, void** out) {
    const HRESULT hr = real_create_sig(d, desc, root, iid, out);
    if (SUCCEEDED(hr) && out && *out && desc && !IsExcludedDeviceCall(d)) {
        ID3D12CommandSignature* sig = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&sig))) && sig) {
            IndirectMetadata data{};
            data.kind = nr::hudcap::indirect_kind(desc->NumArgumentDescs, desc->pArgumentDescs);
            sig->SetPrivateData(kIndirectMetadata, sizeof(data), &data);
            sig->Release();
        }
    }
    return hr;
}

inline void STDMETHODCALLTYPE hk_create_cbv(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_create_cbv(d, desc, h);
    if (!S().viewsOn.load(std::memory_order_relaxed) || IsExcludedDeviceCall(d)) return;
    S().views->erase(h.ptr);
    if (auto* views = S().trace.computeViews.get()) views->erase(h.ptr);
}

inline void STDMETHODCALLTYPE hk_create_uav(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                                            const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_create_uav(d, r, counter, desc, h);
    if (!S().viewsOn.load(std::memory_order_relaxed) || IsExcludedDeviceCall(d)) return;
    bool keepUav = false;
    if (r && (!desc || desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)) {
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        keepUav = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.MipLevels == 1 &&
                  rd.SampleDesc.Count == 1 && rd.DepthOrArraySize == 1 &&
                  rd.Width >= 640 && rd.Height >= 360;
        if (keepUav) S().uavViews->add(reinterpret_cast<uint64_t>(r));
    }
    if (auto* views = S().trace.computeViews.get()) {
        if (keepUav) views->set(h.ptr, reinterpret_cast<uint64_t>(r) | 1ull);
        else views->erase(h.ptr);
    }
    S().views->erase(h.ptr);
}

inline void STDMETHODCALLTYPE hk_create_srv(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                            D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_create_srv(d, r, desc, h);
    if (!S().viewsOn.load(std::memory_order_relaxed) || IsExcludedDeviceCall(d)) return;
    bool keep = r && (!desc || desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D);
    if (keep) {
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        keep = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.MipLevels == 1 && rd.SampleDesc.Count == 1 &&
               rd.DepthOrArraySize == 1 && rd.Width >= 640 && rd.Height >= 360;
        auto& trace = S().trace;
        if (keep) {
            std::lock_guard<std::mutex> lock(trace.textureLock);
            if (trace.textures.size() >= 8192) trace.textures.clear();
            trace.textures[reinterpret_cast<uint64_t>(r)] = rd;
        }
    }
    if (keep) S().views->set(h.ptr, reinterpret_cast<uint64_t>(r));
    else S().views->erase(h.ptr);
    if (auto* views = S().trace.computeViews.get()) views->erase(h.ptr);
}

inline void STDMETHODCALLTYPE hk_create_rtv(ID3D12Device* dev, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    real_create_rtv(dev, res, desc, dest);
    if (IsExcludedDeviceCall(dev)) return;
    std::unique_lock<std::shared_mutex> lk(S().objMtx);
    if (res) {
        S().rtvToRes[dest.ptr] = reinterpret_cast<uint64_t>(res);
        S().hasRtvs.store(true, std::memory_order_relaxed);
    } else {
        S().rtvToRes.erase(dest.ptr);
    }
}

inline void STDMETHODCALLTYPE hk_copy_desc_simple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    real_copy_desc_simple(d, n, dst, src, type);
    if (!d || IsExcludedDeviceCall(d)) return;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        if (S().hasRtvs.load(std::memory_order_relaxed))
            CopyRtvViews(dst.ptr, src.ptr, n, CachedDescStep(d, type));
    } else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && S().viewsOn.load(std::memory_order_relaxed)) {
        CopySrvViews(dst.ptr, src.ptr, n, CachedDescStep(d, type));
    }
}

inline void STDMETHODCALLTYPE hk_copy_desc(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* dst, const UINT* dsizes,
                                           UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* ssizes,
                                           D3D12_DESCRIPTOR_HEAP_TYPE type) {
    real_copy_desc(d, nd, dst, dsizes, ns, src, ssizes, type);
    if (!d || !dst || !src || IsExcludedDeviceCall(d)) return;
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && !S().hasRtvs.load(std::memory_order_relaxed)) return;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !S().viewsOn.load(std::memory_order_relaxed)) return;
    const UINT step = CachedDescStep(d, type);
    if (!step) return;
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < nd && si < ns) {
        const UINT dn = dsizes ? dsizes[di] : 1, sn = ssizes ? ssizes[si] : 1;
        const UINT n = (std::min)(dn - doff, sn - soff);
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
            CopyRtvViews(dst[di].ptr + SIZE_T(doff) * step, src[si].ptr + SIZE_T(soff) * step, n, step);
        else
            CopySrvViews(dst[di].ptr + SIZE_T(doff) * step, src[si].ptr + SIZE_T(soff) * step, n, step);
        doff += n; soff += n;
        if (doff == dn) { ++di; doff = 0; }
        if (soff == sn) { ++si; soff = 0; }
    }
}

// ---- Command list hooks (verbatim upstream) ----
inline HRESULT STDMETHODCALLTYPE hk_reset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso) {
    const HRESULT hr = real_reset(cl, alloc, pso);
    if (SUCCEEDED(hr) && IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->reset();
        ls->pso = pso;
    }
    return hr;
}

inline void STDMETHODCALLTYPE hk_set_pso(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->pso = pso;
    }
    real_set_pso(cl, pso);
}

inline void STDMETHODCALLTYPE hk_viewports(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_VIEWPORT* vps) {
    if (IsArmed() && n > 0 && vps) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->vp = vps[0];
    }
    real_viewports(cl, n, vps);
}

inline void STDMETHODCALLTYPE hk_scissors(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RECT* scs) {
    if (IsArmed() && n > 0 && scs) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->scissor = scs[0];
    }
    real_scissors(cl, n, scs);
}

// Verbatim upstream hk_set_targets(): loops all n RTVs with rtv_step!
inline void STDMETHODCALLTYPE hk_set_targets(ID3D12GraphicsCommandList* cl, UINT numRtv,
                                             const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL singleRange,
                                             const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    if (IsArmed()) {
        uint64_t foundBack = 0, first = 0;
        if (rtvs && numRtv > 0) {
            const UINT rtvStep = S().rtvStep.load(std::memory_order_relaxed);
            std::shared_lock<std::shared_mutex> lk(S().objMtx);
            for (UINT i = 0; i < numRtv; ++i) {
                const SIZE_T at = singleRange ? (rtvs[0].ptr + SIZE_T(i) * rtvStep) : rtvs[i].ptr;
                const auto it = S().rtvToRes.find(at);
                if (i == 0 && it != S().rtvToRes.end()) first = it->second;
                if (it != S().rtvToRes.end() && IsBackBuffer(it->second)) {
                    foundBack = it->second;
                    break;
                }
            }
        }
        if (foundBack) {
            S().seenBackRtv.store(true, std::memory_order_relaxed);
        }
        auto& trace = S().trace;
        if (trace.log.load(std::memory_order_relaxed) && numRtv) {
            ++trace.bindings;
            if (!first) ++trace.unknownViews;
            if (foundBack) ++trace.backBindings;
        }
        uint64_t foundRt = 0;
        if (!foundBack && first && ChainCandidate(reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(first)))) {
            foundRt = first;
        }
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        // Late-load fallback (e.g. REFramework plugin loaded after swapchain RTV creation):
        // if this command list explicitly transitioned exactly one back buffer into RENDER_TARGET
        // and OMSetRenderTargets binds a single unknown RTV handle, bind it as the back buffer.
        if (!foundBack && numRtv == 1 && first == 0 && !S().seenBackRtv.load(std::memory_order_relaxed)) {
            const uint64_t epoch = S().armEpoch.load(std::memory_order_relaxed);
            uint64_t activeBack = 0;
            int activeCnt = 0;
            for (const auto& bs : ls->backStates) {
                if (bs.valid && bs.epoch == epoch && bs.state == uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET)) {
                    activeBack = bs.image;
                    ++activeCnt;
                }
            }
            if (activeCnt == 1 && activeBack) {
                foundBack = activeBack;
                S().inferredBackRtv.fetch_add(1, std::memory_order_relaxed);
            }
        }
        ls->clearReverse();
        // A directly mapped RTV can follow the same bind-before-transition
        // order as an unknown RTV. Keep its identity for the barrier check.
        if (trace.log.load(std::memory_order_relaxed) && foundBack == first &&
            rtvs && numRtv == 1 && !ls->inPass) {
            ls->pendingView = rtvs[0].ptr;
            ls->bindFrame = S().presents.load();
            ls->directView = foundBack != 0;
            if (ls->directView) {
                const auto* bs = ls->backState(foundBack, false);
                if (bs && bs->valid && bs->epoch == S().armEpoch.load() &&
                    bs->state == D3D12_RESOURCE_STATE_RENDER_TARGET) ls->reverseImage = foundBack;
            }
        }
        ls->back = foundBack;
        ls->rt = foundRt;
        ls->unknownView = (!first && !foundBack && numRtv == 1 && rtvs) ? rtvs[0].ptr : 0;
        if (numRtv && rtvs && (foundBack || !first)) {
            if (auto log = trace.sample()) {
                log("HUDTRACE-BIND frame=%u cl=%p n=%u handle=%p first=%p back=%p",
                    trace.frame.load(), cl, numRtv, (void*)rtvs[0].ptr, (void*)first, (void*)foundBack);
            }
        }
        ls->dsv = (dsv != nullptr);
    }
    real_set_targets(cl, numRtv, rtvs, singleRange, dsv);
}

inline void STDMETHODCALLTYPE hk_set_heaps(ID3D12GraphicsCommandList* cl, UINT n, ID3D12DescriptorHeap* const* heaps) {
    if (IsArmed()) {
        uint64_t cpu = 0, gpu = 0, count = 0;
        if (heaps) {
            for (UINT i = 0; i < n; ++i) {
                auto* h = heaps[i];
                if (!h) continue;
                const auto d = h->GetDesc();
                if (d.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
                    continue;
                cpu = h->GetCPUDescriptorHandleForHeapStart().ptr;
                gpu = h->GetGPUDescriptorHandleForHeapStart().ptr;
                count = d.NumDescriptors;
            }
        }
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        if (ls->heapCpu != cpu || ls->heapGpu != gpu || ls->heapCount != count) {
            for (auto& t : ls->tables) t = 0;
            std::fill_n(ls->computeTables, 64, 0);
        }
        ls->heapCpu = cpu;
        ls->heapGpu = gpu;
        ls->heapCount = count;
    }
    real_set_heaps(cl, n, heaps);
}

inline void STDMETHODCALLTYPE hk_set_root_sig(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* r) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        if (ls->root != r) {
            ls->root = r;
            ls->layout = nr::hudcap::root_layout(r);
            ls->tables.assign(ls->layout ? ls->layout->tables.size() : 0, 0);
        }
    }
    real_set_root_sig(cl, r);
}

inline void STDMETHODCALLTYPE hk_set_table(ID3D12GraphicsCommandList* cl, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        if (!ls->layout && index < 64 && index >= ls->tables.size() && S().trace.log.load())
            ls->tables.resize(index + 1);
        if (index < ls->tables.size()) ls->tables[index] = h.ptr;
    }
    real_set_table(cl, index, h);
}

inline void STDMETHODCALLTYPE hk_begin_pass(ID3D12GraphicsCommandList4* cl4, UINT n,
                                            const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                            const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds,
                                            D3D12_RENDER_PASS_FLAGS flags) {
    if (IsArmed()) {
        uint64_t foundRes = 0;
        if (n > 0 && rts) {
            std::shared_lock<std::shared_mutex> lk(S().objMtx);
            if (auto it = S().rtvToRes.find(rts[0].cpuDescriptor.ptr); it != S().rtvToRes.end())
                foundRes = it->second;
        }
        ListState* ls = ListOf(cl4);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->back = 0;
        ls->dsv = (ds != nullptr);
        ls->clearReverse();
        ls->inPass = true;
        if (foundRes) {
            if (IsBackBuffer(foundRes)) {
                ls->back = foundRes;
                if (rts[0].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
                    RecordWrite(cl4, *ls, foundRes, nr::hudcap::kScene, D3D12_RESOURCE_STATE_RENDER_TARGET);
                }
            } else if (ChainCandidate(reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(foundRes)))) {
                ls->rt = foundRes;
                if (rts[0].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
                    if (auto* c = ls->cand(foundRes, true)) c->last = kCleared;
                }
            }
        }
    }
    real_begin_pass(cl4, n, rts, ds, flags);
}

inline void STDMETHODCALLTYPE hk_end_pass(ID3D12GraphicsCommandList4* cl4) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl4);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->inPass = false;
        ls->back = 0;
        ls->rt = 0;
    }
    real_end_pass(cl4);
}

enum class DrawApi { Direct, Indexed, Indirect };

inline void TraceReverseDraw(ID3D12GraphicsCommandList* cl, ListState& ls, DrawApi api,
                             UINT count, UINT instances) {
    if (!ls.back && !ls.writers.empty()) {
        for (auto& w : ls.writers) {
            if (!w.active || w.write != D3D12_RESOURCE_STATE_RENDER_TARGET) continue;
            if (w.image != ls.rt && !(ls.unknownView && ls.unknownView == w.view)) continue;
            auto& draw = w.last;
            draw.pso = ls.pso;
            draw.count = count;
            draw.instances = instances;
            draw.width = ls.vp.Width;
            draw.height = ls.vp.Height;
            draw.heapCpu = ls.heapCpu;
            draw.heapGpu = ls.heapGpu;
            draw.heapCount = ls.heapCount;
            for (size_t i = 0; i < 4; ++i) draw.tables[i] = i < ls.tables.size() ? ls.tables[i] : 0;
            if (!w.draws && !w.indexed && !w.indirect) w.first = draw;
            if (api == DrawApi::Indexed) ++w.indexed;
            else if (api == DrawApi::Indirect) ++w.indirect;
            else ++w.draws;
        }
    }
    if (!ls.pendingView) return;
    if (!ls.reverseImage) {
        // An intervening draw used this view before the back buffer became writable.
        ls.clearReverse();
        return;
    }
    auto& trace = S().trace;
    const bool indirect = api == DrawApi::Indirect;
    if (indirect) ++trace.indirect;
    else if (api == DrawApi::Indexed) ++trace.indexed;
    else ++trace.draws;
    if (++ls.reverseDraws > 6) return;
    if (auto log = trace.drawSample()) {
        const unsigned frame = trace.frame.load();
        log("HUDTRACE-DRAW frame=%u cl=%p api=%s count=%u instances=%u view=%p image=%p accepted=%d pso=%p dsv=%d vp=%.0fx%.0f kind=%d direct=%d",
            frame, cl, indirect ? "ExecuteIndirect" : (api == DrawApi::Indexed ? "Indexed" : "Draw"),
            count, instances, (void*)ls.pendingView, (void*)ls.reverseImage,
            int(ls.back == ls.reverseImage), ls.pso, int(ls.dsv), ls.vp.Width, ls.vp.Height,
            indirect ? -1 : int(ClassifyDraw(ls, count, instances, false)), int(ls.directView));
    }
}

inline void STDMETHODCALLTYPE hk_draw(ID3D12GraphicsCommandList* cl, UINT vc, UINT ic, UINT sv, UINT si) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        TraceReverseDraw(cl, *ls, DrawApi::Direct, vc, ic);
        if (ls->back) {
            const uint8_t kind = ClassifyDraw(*ls, vc, ic, false, true);
            if (kind == nr::hudcap::kScene && !ls->dsv && S().chain.load(std::memory_order_relaxed)) {
                ChainInputs(cl, *ls, vc == 3 && ic == 1 && ls->vp.Width == S().w.load() &&
                            ls->vp.Height == S().h.load() && ls->vp.TopLeftX == 0 && ls->vp.TopLeftY == 0);
            }
            RecordWrite(cl, *ls, ls->back, kind, D3D12_RESOURCE_STATE_RENDER_TARGET);
        } else if (ls->rt) {
            ChainWrite(cl, *ls, ls->rt, ClassifyDraw(*ls, vc, ic, false), D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
    real_draw(cl, vc, ic, sv, si);
}

inline void STDMETHODCALLTYPE hk_draw_indexed(ID3D12GraphicsCommandList* cl, UINT idxCount, UINT ic, UINT startIdx, INT baseV, UINT startInst) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        TraceReverseDraw(cl, *ls, DrawApi::Indexed, idxCount, ic);
        if (ls->back) {
            const uint8_t kind = ClassifyDraw(*ls, idxCount, ic, false);
            if (kind == nr::hudcap::kScene && !ls->dsv && S().chain.load(std::memory_order_relaxed)) {
                ChainInputs(cl, *ls);
            }
            RecordWrite(cl, *ls, ls->back, kind, D3D12_RESOURCE_STATE_RENDER_TARGET);
        } else if (ls->rt) {
            ChainWrite(cl, *ls, ls->rt, ClassifyDraw(*ls, idxCount, ic, false), D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
    real_draw_indexed(cl, idxCount, ic, startIdx, baseV, startInst);
}

inline void STDMETHODCALLTYPE hk_compute_root(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* root) {
    if (IsArmed()) {
        auto* ls = ListOf(cl);
        std::lock_guard<std::mutex> lock(ls->mtx);
        if (root != ls->computeRoot) {
            ls->resetCompute();
            ls->computeRoot = root;
            ls->computeLayout = nr::hudcap::root_layout(root);
        }
    }
    real_compute_root(cl, root);
}

inline void STDMETHODCALLTYPE hk_compute_table(ID3D12GraphicsCommandList* cl, UINT index,
                                               D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    if (IsArmed() && index < 64) {
        auto* ls = ListOf(cl);
        std::lock_guard<std::mutex> lock(ls->mtx);
        ls->computeTables[index] = handle.ptr;
        ls->computeAddresses[index] = 0;
    }
    real_compute_table(cl, index, handle);
}

template<bool Uav>
inline void STDMETHODCALLTYPE hk_compute_address(ID3D12GraphicsCommandList* cl, UINT index,
                                                 D3D12_GPU_VIRTUAL_ADDRESS address) {
    if (IsArmed() && index < 64) {
        auto* ls = ListOf(cl);
        std::lock_guard<std::mutex> lock(ls->mtx);
        ls->computeTables[index] = 0;
        ls->computeAddresses[index] = address;
        ls->computeUav[index] = Uav;
    }
    (Uav ? real_compute_uav : real_compute_srv)(cl, index, address);
}

inline void TraceComputeBindings(ID3D12GraphicsCommandList* cl, const ListState& ls,
                                 uint64_t target, UINT x, UINT y, UINT z) {
    auto& trace = S().trace;
    auto log = trace.drawSample();
    if (!log || !trace.computeViews) return;
    const unsigned step = S().srvStep.load();
    log("HUDCS frame=%u cl=%p target=%p pso=%p groups=%u,%u,%u root=%p layout=%d heap=%llu step=%u",
        trace.frame.load(), cl, (void*)target, ls.pso, x, y, z, ls.computeRoot,
        int(bool(ls.computeLayout)), ls.heapCount, step);
    unsigned reported = 0;
    for (unsigned i = 0; i < 64; ++i) {
        if (ls.computeAddresses[i])
            log("HUDCS-ROOT index=%u type=%s gpuVA=%llx", i, ls.computeUav[i] ? "UAV" : "SRV", ls.computeAddresses[i]);
        const uint64_t table = ls.computeTables[i];
        if (!step || !table || table < ls.heapGpu || (table - ls.heapGpu) % step) continue;
        const uint64_t base = (table - ls.heapGpu) / step;
        if (base >= ls.heapCount) continue;
        const uint64_t start = ls.heapCpu + base * step;
        auto inspect = [&](nr::hudcap::DescriptorSpan span, int expected) {
            span = nr::hudcap::clip_span(span, ls.heapCount - base);
            if (!span.count) return;
            const uint64_t begin = start + span.offset * step;
            const uint64_t end = begin + std::min<uint64_t>(span.count, 64) * step;
            auto emit = [&](uint64_t at, uint64_t value) {
                const bool uav = (value & 1) != 0;
                const uint64_t image = value & ~1ull;
                if ((expected >= 0 && expected != int(uav)) || (reported >= 32 && image != target)) return;
                D3D12_RESOURCE_DESC d{};
                {
                    std::lock_guard<std::mutex> lock(trace.textureLock);
                    const auto it = trace.textures.find(image);
                    if (it != trace.textures.end()) d = it->second;
                }
                ++reported;
                log("HUDCS-VIEW table=%u slot=%llu type=%s source=%s resource=%p targetMatch=%d size=%llux%u fmt=%u",
                    i, (at - start) / step, uav ? "UAV" : "SRV", expected < 0 ? "hint" : "declared",
                    (void*)image, int(image == target), d.Width, d.Height, unsigned(d.Format));
            };
            if (expected != 0) trace.computeViews->each(begin, end, emit);
            if (expected != 1) S().views->each(begin, end, emit);
        };
        if (ls.computeLayout && i < ls.computeLayout->computeReads.size()) {
            for (auto span : ls.computeLayout->computeReads[i]) inspect(span, 0);
            for (auto span : ls.computeLayout->computeWrites[i]) inspect(span, 1);
        } else {
            inspect({0, 16}, -1);
        }
    }
}

inline void STDMETHODCALLTYPE hk_trace_dispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) {
    if (IsArmed() && S().chain.load(std::memory_order_relaxed)) {
        auto* ls = ListOf(cl);
        std::lock_guard<std::mutex> lock(ls->mtx);
        for (auto& w : ls->writers) {
            if (!w.active || w.write != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) continue;
            ++w.dispatches;
            if (w.beforeDispatch && w.dispatches == 1 && MatchesHudDispatch(*ls, w.image, x, y, z))
                w.beforeDispatch->validationKey = reinterpret_cast<uint64_t>(ls->pso) | 1ull;
            if ((S().trace.savePairs || S().trace.sample()) && w.dispatches <= 2)
                TraceComputeBindings(cl, *ls, w.image, x, y, z);
        }
    }
    real_trace_dispatch(cl, x, y, z);
}

// Verbatim upstream hk_execute_indirect()
inline void STDMETHODCALLTYPE hk_execute_indirect(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig, UINT maxCnt,
                                                  ID3D12Resource* argBuf, UINT64 argOff, ID3D12Resource* cntBuf, UINT64 cntOff) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        TraceReverseDraw(cl, *ls, DrawApi::Indirect, maxCnt, 0);
        const uint64_t target = ls->back ? ls->back : ls->rt;
        if (target) {
            const auto kind = SignatureKind(sig);
            const bool allowUav = (reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(target))->GetDesc().Flags &
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
            bool byState = false;
            if (kind == nr::hudcap::IndirectKind::Dispatch && maxCnt && allowUav && ls->back == target &&
                !S().enhancedUnhooked.load(std::memory_order_relaxed)) {
                const ListState::BackState* st = ls->backState(target, false);
                byState = nr::hudcap::compute_cannot_write_by_state(
                    st && st->valid && st->epoch == S().armEpoch.load(std::memory_order_relaxed),
                    st ? st->state : 0);
            }
            if (byState) {
                // Proven not writable by state: skip
            } else if (kind == nr::hudcap::IndirectKind::Dispatch && maxCnt && allowUav && ls->back == target) {
                if (ls->recs.size() >= nr::hudcap::kMaxRecs) {
                    ls->recs.clear();
                    ls->recs.push_back({nr::hudcap::kLost, ls->back});
                }
                ls->recs.push_back({nr::hudcap::kUnknown, ls->back, 0, kWhyComputeView});
            } else if (nr::hudcap::indirect_cannot_write(kind, maxCnt, allowUav)) {
                // Proven not writable: skip
            } else {
                const uint8_t why = kind == nr::hudcap::IndirectKind::Dispatch ? kWhyComputeUav :
                    kind == nr::hudcap::IndirectKind::Raster ? kWhyRaster : kWhySignature;
                if (ls->back) {
                    if (ls->recs.size() >= nr::hudcap::kMaxRecs) {
                        ls->recs.clear();
                        ls->recs.push_back({nr::hudcap::kLost, ls->back});
                    }
                    ls->recs.push_back({nr::hudcap::kUnknown, ls->back, 0, why});
                    ls->last = nr::hudcap::kOverlay;
                } else if (auto* c = ls->cand(ls->rt, true)) {
                    c->last = nr::hudcap::kUnknown;
                }
            }
        }
    }
    real_execute_indirect(cl, sig, maxCnt, argBuf, argOff, cntBuf, cntOff);
}

// Verbatim upstream hk_execute_bundle()
inline void STDMETHODCALLTYPE hk_execute_bundle(ID3D12GraphicsCommandList* cl, ID3D12GraphicsCommandList* bundle) {
    if (IsArmed()) {
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        if (ls->back) {
            ls->recs.push_back({nr::hudcap::kUnknown, ls->back, 0, kWhyBundle});
            ls->last = nr::hudcap::kOverlay;
        }
    }
    real_execute_bundle(cl, bundle);
}

inline void ResolveReverseBinding(ID3D12GraphicsCommandList* cl, ListState& ls,
                                  const D3D12_RESOURCE_BARRIER& barrier, uint64_t image) {
    auto& state = S();
    const uint64_t present = state.presents.load();
    if (ls.reverseImage || ls.bindFrame != present || state.backCount.load() < 2 ||
        barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
        barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
        barrier.Transition.StateBefore != D3D12_RESOURCE_STATE_PRESENT ||
        barrier.Transition.StateAfter != D3D12_RESOURCE_STATE_RENDER_TARGET ||
        (barrier.Transition.Subresource != 0 &&
         barrier.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)) {
        ls.clearReverse();
        return;
    }
    if (ls.directView) {
        // The view map and transition must identify the same back buffer.
        // This evidence is independent of the unknown-view rotation history.
        if (image == ls.back) ls.reverseImage = image;
        else ls.clearReverse();
        return;
    }
    uint64_t backs[8]{};
    const unsigned count = state.backCount.load();
    if (count < 2 || count > 8) { ls.clearReverse(); return; }
    for (unsigned i = 0; i < count; ++i) backs[i] = state.backs[i].load();
    unsigned slot = 0;
    while (slot < count && backs[slot] != image) ++slot;
    auto& trace = state.trace;
    const unsigned step = state.rtvStep.load();
    unsigned streak;
    bool accepted;
    {
        std::lock_guard<std::mutex> lock(trace.rotationLock);
        accepted = trace.rotation.observe(backs, slot, ls.pendingView, step, state.armEpoch.load(), present, count);
        streak = trace.rotation.streak;
    }
    ls.reverseImage = image;
    const unsigned sample = ++trace.candidates;
    if (accepted) {
        ls.back = image;
        ++trace.accepted;
        ++state.inferredBackRtv;
    }
    if (sample <= 12 || sample % 300 == 0) {
        if (auto log = trace.log.load()) {
            log("HUDTRACE-REVERSE frame=%u cl=%p view=%p back=%p slot=%u step=%u streak=%u accepted=%d",
                trace.frame.load(), cl, (void*)ls.pendingView, (void*)image, slot, step, streak, int(accepted));
        }
    }
}

// Track back-buffer states and write-side chain capture.
inline void STDMETHODCALLTYPE hk_barrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (IsArmed() && b) {
        ListState* ls = nullptr;
        std::unique_lock<std::mutex> lsLk;
        auto lockLs = [&]() -> ListState& {
            if (!ls) {
                ls = ListOf(cl);
                lsLk = std::unique_lock<std::mutex>(ls->mtx);
            }
            return *ls;
        };

        // 1. Back buffer states for indirect compute proof
        auto& trace = S().trace;
        if (trace.log.load(std::memory_order_relaxed)) ++trace.barriers;
        for (UINT i = 0; i < n; ++i) {
            uint64_t image = 0;
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
                image = reinterpret_cast<uint64_t>(b[i].Transition.pResource);
            else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                const uint64_t a0 = reinterpret_cast<uint64_t>(b[i].Aliasing.pResourceBefore);
                const uint64_t a1 = reinterpret_cast<uint64_t>(b[i].Aliasing.pResourceAfter);
                image = IsBackBuffer(a0) ? a0 : a1;
            }
            if (!IsBackBuffer(image)) continue;
            if (trace.log.load(std::memory_order_relaxed) && b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                ++trace.backTransitions;
                if (auto log = trace.sample()) {
                    log("HUDTRACE-BARRIER frame=%u cl=%p back=%p state=%x->%x",
                        trace.frame.load(), cl, (void*)image, b[i].Transition.StateBefore, b[i].Transition.StateAfter);
                }
            }
            ListState& s = lockLs();
            if (s.pendingView) ResolveReverseBinding(cl, s, b[i], image);
            if (auto* st = s.backState(image, true)) {
                st->epoch = S().armEpoch.load(std::memory_order_relaxed);
                if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
                    (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ||
                    (b[i].Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && b[i].Transition.Subresource != 0)) {
                    st->valid = false;
                } else {
                    st->state = uint32_t(b[i].Transition.StateAfter);
                    st->valid = true;
                }
            }
        }

        // 2. Chain Capture transitions
        if (S().chain.load(std::memory_order_relaxed)) {
            const uint32_t kWrites = uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET) |
                                     uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
                                     uint32_t(D3D12_RESOURCE_STATE_COPY_DEST) |
                                     uint32_t(D3D12_RESOURCE_STATE_RESOLVE_DEST);
            ListState& s = lockLs();
            for (UINT i = 0; i < n; ++i) {
                if (trace.log.load(std::memory_order_relaxed)) {
                    TrackReadableInput(s, b[i]);
                    TraceWriterBarrier(s, b[i]);
                    CaptureBeforeDispatch(cl, s, b, i);
                }
                if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
                    (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY))
                    continue;
                const D3D12_RESOURCE_STATES stBefore = b[i].Transition.StateBefore;
                ID3D12Resource* r = b[i].Transition.pResource;
                if (!r) continue;
                const uint64_t image = reinterpret_cast<uint64_t>(r);
                if (!(uint32_t(stBefore) & kWrites)) {
                    ListState::Cand* c = s.cand(image, false);
                    if (!c && (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == 0 && ChainCandidate(r))
                        c = s.cand(image, true);
                    if (c) {
                        c->state = uint32_t(b[i].Transition.StateAfter);
                        c->stateKnown = (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == 0;
                    }
                    continue;
                }
                ListState::Cand* c = s.cand(image, false);
                uint8_t last = c ? c->last : 0;
                if (!c) {
                    if (!(stBefore & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) || !ChainCandidate(r)) continue;
                    last = nr::hudcap::kScene;
                }
                if (c || last == nr::hudcap::kScene) MarkWritten(image);
                if (last == nr::hudcap::kScene) ChainCopy(cl, s, image, stBefore, 0);
                if (!c) c = s.cand(image, true);
                if (c) {
                    c->last = 0;
                    c->state = uint32_t(b[i].Transition.StateAfter);
                    c->stateKnown = (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == 0;
                }
            }
        }
    }
    real_barrier(cl, n, b);
}

inline void STDMETHODCALLTYPE hk_barrier7(ID3D12GraphicsCommandList* cl, UINT n, const void* groups) {
    if (IsArmed()) {
        if (S().trace.log.load(std::memory_order_relaxed)) ++S().trace.enhanced;
        ListState* ls = ListOf(cl);
        std::lock_guard<std::mutex> lk(ls->mtx);
        ls->clearReverse();
        ls->readable.clear();
        ls->writers.clear();
        for (auto& st : ls->backStates) st.valid = false;
    }
    real_barrier7(cl, n, groups);
}

inline void STDMETHODCALLTYPE hk_copy_resource(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src) {
    if (IsArmed() && dst) {
        const uint64_t addr = reinterpret_cast<uint64_t>(dst);
        if (IsBackBuffer(addr)) {
            ListState* ls = ListOf(cl);
            std::lock_guard<std::mutex> lk(ls->mtx);
            RecordWrite(cl, *ls, addr, nr::hudcap::kScene, D3D12_RESOURCE_STATE_COPY_DEST);
        } else if (S().chain.load(std::memory_order_relaxed) && ChainCandidate(dst)) {
            ListState* ls = ListOf(cl);
            std::lock_guard<std::mutex> lk(ls->mtx);
            if (S().trace.drawSample()) {
                if (auto* w = ls->writer(addr, true)) w->copySource = reinterpret_cast<uint64_t>(src);
            }
            ChainWrite(cl, *ls, addr, nr::hudcap::kScene, D3D12_RESOURCE_STATE_COPY_DEST);
        }
    }
    real_copy_resource(cl, dst, src);
}

// Verbatim upstream hk_copy_region()
inline void STDMETHODCALLTYPE hk_copy_region(ID3D12GraphicsCommandList* cl, const D3D12_TEXTURE_COPY_LOCATION* dst,
                                             UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    if (IsArmed() && dst && dst->pResource) {
        const uint64_t addr = reinterpret_cast<uint64_t>(dst->pResource);
        const uint32_t bw = S().w.load(std::memory_order_relaxed);
        const uint32_t bh = S().h.load(std::memory_order_relaxed);
        if (IsBackBuffer(addr)) {
            uint64_t cw = 0, ch = 0;
            if (box) {
                cw = box->right - box->left;
                ch = box->bottom - box->top;
            } else if (src && src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
                cw = src->PlacedFootprint.Footprint.Width;
                ch = src->PlacedFootprint.Footprint.Height;
            } else if (src && src->pResource) {
                const D3D12_RESOURCE_DESC sd = src->pResource->GetDesc();
                cw = sd.Width;
                ch = sd.Height;
            }
            const bool whole = (x == 0 && y == 0 && cw >= bw && ch >= bh);
            ListState* ls = ListOf(cl);
            std::lock_guard<std::mutex> lk(ls->mtx);
            RecordWrite(cl, *ls, addr, whole ? nr::hudcap::kScene : nr::hudcap::kOverlay, D3D12_RESOURCE_STATE_COPY_DEST);
        } else if (S().chain.load(std::memory_order_relaxed) &&
                   dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && ChainCandidate(dst->pResource)) {
            const bool whole = (x == 0 && y == 0 && (!box || (box->right - box->left >= bw && box->bottom - box->top >= bh)));
            ListState* ls = ListOf(cl);
            std::lock_guard<std::mutex> lk(ls->mtx);
            if (src && S().trace.drawSample()) {
                if (auto* w = ls->writer(addr, true)) w->copySource = reinterpret_cast<uint64_t>(src->pResource);
            }
            ChainWrite(cl, *ls, addr, whole ? nr::hudcap::kScene : nr::hudcap::kOverlay, D3D12_RESOURCE_STATE_COPY_DEST);
        }
    }
    real_copy_region(cl, dst, x, y, z, src, box);
}

inline void STDMETHODCALLTYPE hk_resolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, UINT ds, ID3D12Resource* src, UINT ss, DXGI_FORMAT f) {
    if (IsArmed() && dst) {
        const uint64_t addr = reinterpret_cast<uint64_t>(dst);
        if (IsBackBuffer(addr)) {
            ListState* ls = ListOf(cl);
            std::lock_guard<std::mutex> lk(ls->mtx);
            RecordWrite(cl, *ls, addr, nr::hudcap::kScene, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        }
    }
    real_resolve(cl, dst, ds, src, ss, f);
}

inline void STDMETHODCALLTYPE hk_clear_target(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                                              const FLOAT color[4], UINT numRects, const D3D12_RECT* rects) {
    if (IsArmed()) {
        uint64_t addr = 0;
        {
            std::shared_lock<std::shared_mutex> lk(S().objMtx);
            if (auto it = S().rtvToRes.find(rtv.ptr); it != S().rtvToRes.end()) addr = it->second;
        }
        if (addr) {
            if (IsBackBuffer(addr)) {
                S().seenBackRtv.store(true, std::memory_order_relaxed);
                ListState* ls = ListOf(cl);
                std::lock_guard<std::mutex> lk(ls->mtx);
                RecordWrite(cl, *ls, addr, numRects == 0 ? nr::hudcap::kScene : nr::hudcap::kOverlay, D3D12_RESOURCE_STATE_RENDER_TARGET);
            } else if (S().chain.load(std::memory_order_relaxed)) {
                ListState* ls = ListOf(cl);
                std::lock_guard<std::mutex> lk(ls->mtx);
                if (auto* w = ls->writer(addr, false)) ++w->clears;
                if (addr == ls->rt || ls->cand(addr, false) ||
                    ChainCandidate(reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(addr)))) {
                    ChainWrite(cl, *ls, addr, numRects ? nr::hudcap::kOverlay : kCleared, D3D12_RESOURCE_STATE_RENDER_TARGET);
                }
            }
        } else if (!S().seenBackRtv.load(std::memory_order_relaxed)) {
            ListState* ls = ListOf(cl);
            std::lock_guard<std::mutex> lk(ls->mtx);
            const uint64_t epoch = S().armEpoch.load(std::memory_order_relaxed);
            uint64_t activeBack = 0;
            int activeCnt = 0;
            for (const auto& bs : ls->backStates) {
                if (bs.valid && bs.epoch == epoch && bs.state == uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET)) {
                    activeBack = bs.image;
                    ++activeCnt;
                }
            }
            if (activeCnt == 1 && activeBack) {
                S().inferredBackRtv.fetch_add(1, std::memory_order_relaxed);
                RecordWrite(cl, *ls, activeBack, numRects == 0 ? nr::hudcap::kScene : nr::hudcap::kOverlay, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
        }
    }
    real_clear_target(cl, rtv, color, numRects, rects);
}

inline std::string ModuleBaseNameOf(const void* addr) {
    if (!addr) return "null";
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addr), &mod) || !mod) {
        return "unknown";
    }
    char path[MAX_PATH]{};
    const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    if (!n) return "unknown";
    const char* slash = std::strrchr(path, '\\');
    return slash ? std::string(slash + 1) : std::string(path);
}

inline void AppendHookDiag(std::string& diag, const std::string& item) {
    if (item.empty()) return;
    if (!diag.empty()) diag += ' ';
    diag += item;
}

template <class Fn>
inline bool HookVTable(void* obj, int slot, Fn detour, Fn* orig,
                       const char* tag = nullptr, std::string* diagOut = nullptr) {
    if (!obj) return false;
    void** vt = *reinterpret_cast<void***>(obj);
    if (!vt) return false;
    void* target = vt[slot];
    if (!target) return false;
    if (target == reinterpret_cast<void*>(detour)) return true;

    MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(orig));
    if (st == MH_OK || (st == MH_ERROR_ALREADY_CREATED && orig && *orig)) {
        const MH_STATUS stEn = MH_EnableHook(target);
        if (stEn == MH_OK || stEn == MH_ERROR_ENABLED) return true;
        st = stEn;
    }

    // Fallback: when MinHook cannot inline-hook an already-detoured or tiny wrapper thunk,
    // swap the vtable pointer directly without touching target code bytes.
    if (orig) {
        *orig = reinterpret_cast<Fn>(target);
        std::atomic_thread_fence(std::memory_order_release);
    }
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        InterlockedExchangePointer(&vt[slot], reinterpret_cast<void*>(detour));
        DWORD tmpProt = 0;
        VirtualProtect(&vt[slot], sizeof(void*), oldProt, &tmpProt);
        if (diagOut && tag) {
            AppendHookDiag(*diagOut, std::string(tag) + "#" + std::to_string(slot) + "=VT(mh=" + std::to_string((int)st) + ")");
        }
        return true;
    }
    const DWORD vpErr = GetLastError();
    if (diagOut && tag) {
        AppendHookDiag(*diagOut, std::string(tag) + "#" + std::to_string(slot) + "=FAIL(mh=" + std::to_string((int)st) +
                                 ",vp=" + std::to_string((unsigned long)vpErr) + ")");
    }
    return false;
}

inline bool EnsureDeviceHooked(ID3D12Device* dev) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.hookMtx);
    if (dev) {
        if (st.rtvStep.load(std::memory_order_relaxed) == 0)
            st.rtvStep.store(dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), std::memory_order_relaxed);
        if (st.srvStep.load(std::memory_order_relaxed) == 0)
            st.srvStep.store(dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), std::memory_order_relaxed);
    }
    if (st.devHooked) return true;
    if (!dev) return false;
    MH_Initialize();
    void** devVt = *reinterpret_cast<void***>(dev);
    AppendHookDiag(st.hookDiag, "devMod=" + ModuleBaseNameOf(devVt ? devVt[10] : nullptr));
    bool ok = true;
    ok &= HookVTable(dev, 10, &hk_create_pso, &real_create_pso, "D", &st.hookDiag);
    ok &= HookVTable(dev, 16, &hk_create_root, &real_create_root, "D", &st.hookDiag);
    ok &= HookVTable(dev, 17, &hk_create_cbv, &real_create_cbv, "D", &st.hookDiag);
    ok &= HookVTable(dev, 18, &hk_create_srv, &real_create_srv, "D", &st.hookDiag);
    ok &= HookVTable(dev, 19, &hk_create_uav, &real_create_uav, "D", &st.hookDiag);
    ok &= HookVTable(dev, 20, &hk_create_rtv, &real_create_rtv, "D", &st.hookDiag);
    ok &= HookVTable(dev, 23, &hk_copy_desc, &real_copy_desc, "D", &st.hookDiag);
    ok &= HookVTable(dev, 24, &hk_copy_desc_simple, &real_copy_desc_simple, "D", &st.hookDiag);
    ok &= HookVTable(dev, 41, &hk_create_sig, &real_create_sig, "D", &st.hookDiag);

    static const GUID kDevice2 = {0x30baa41e, 0xb15b, 0x475c, {0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28}};
    IUnknown* d2 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(kDevice2, reinterpret_cast<void**>(&d2))) && d2) {
        HookVTable(d2, 47, &hk_create_stream, &real_create_stream, "D2", &st.hookDiag);
        d2->Release();
    }

    static const GUID kDevice1  = {0x77acce80, 0x638e, 0x4e65, {0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e}};
    static const GUID kLibrary  = {0xc64226a8, 0x9201, 0x46af, {0xb4, 0xcc, 0x53, 0xfb, 0x9f, 0xf7, 0x41, 0x4f}};
    static const GUID kLibrary1 = {0x80eabf42, 0x2568, 0x4e5e, {0xbd, 0x82, 0xc3, 0x7f, 0x86, 0x96, 0x1d, 0xc3}};
    IUnknown* d1 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(kDevice1, reinterpret_cast<void**>(&d1))) && d1) {
        using PFN_CreateLib = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, const void*, SIZE_T, REFIID, void**);
        auto createLib = reinterpret_cast<PFN_CreateLib>((*reinterpret_cast<void***>(d1))[44]);
        IUnknown* lib = nullptr;
        if (createLib && SUCCEEDED(createLib(d1, nullptr, 0, kLibrary, reinterpret_cast<void**>(&lib))) && lib) {
            HookVTable(lib, 9, &hk_load_graphics, &real_load_graphics, "Lib", &st.hookDiag);
            IUnknown* lib1 = nullptr;
            if (SUCCEEDED(lib->QueryInterface(kLibrary1, reinterpret_cast<void**>(&lib1))) && lib1) {
                HookVTable(lib1, 13, &hk_load_stream, &real_load_stream, "Lib1", &st.hookDiag);
                lib1->Release();
            }
            lib->Release();
        }
        d1->Release();
    }

    st.devHooked = ok;
    if (!ok) st.hooksBroken = true;
    return ok;
}

inline bool EnsureListsHooked(ID3D12Device* dev) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.hookMtx);
    if (st.listsHooked) return true;
    if (st.listsTried || !dev) return false;

    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> cl;
    const char* clSrc = "createCl";
    if (st.observedExecCl) {
        // Prefer the actual ID3D12GraphicsCommandList concrete class submitted to ExecuteCommandLists
        // so that st.lists[cl] keys always match OnExecuteCommandLists(lists[i]) even when a host
        // proxy wraps CreateCommandList and unwraps on ExecuteCommandLists.
        cl = std::move(st.observedExecCl);
        clSrc = "execCl";
    } else {
        ++t_own;
        const HRESULT hrA = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
        const HRESULT hrL = SUCCEEDED(hrA)
            ? dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&cl))
            : E_FAIL;
        --t_own;
        if (FAILED(hrL) || !cl) {
            st.listsTried = true;
            char buf[96];
            std::snprintf(buf, sizeof(buf), "clCreateFail(hrA=0x%08X,hrL=0x%08X)", (unsigned)hrA, (unsigned)hrL);
            AppendHookDiag(st.hookDiag, buf);
            st.hooksBroken = true;
            return false;
        }
        void** tmpVt = *reinterpret_cast<void***>(cl.Get());
        const std::string tmpMod = ModuleBaseNameOf(tmpVt ? tmpVt[10] : nullptr);
        if (_stricmp(tmpMod.c_str(), "D3D12Core.dll") != 0 && st.listsWaitExecTries < 10) {
            ++st.listsWaitExecTries;
            return false;
        }
    }
    st.listsTried = true;
    void** clVt = *reinterpret_cast<void***>(cl.Get());
    st.trace.hookedTable.store(clVt);
    AppendHookDiag(st.hookDiag, std::string("clSrc=") + clSrc + " clMod=" + ModuleBaseNameOf(clVt ? clVt[10] : nullptr));
    bool ok = true;
    ok &= HookVTable(cl.Get(), 10, &hk_reset, &real_reset, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 12, &hk_draw, &real_draw, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 13, &hk_draw_indexed, &real_draw_indexed, "L", &st.hookDiag);
    if (st.trace.log.load()) {
        HookVTable(cl.Get(), 14, &hk_trace_dispatch, &real_trace_dispatch, "L", &st.hookDiag);
        HookVTable(cl.Get(), 29, &hk_compute_root, &real_compute_root, "L", &st.hookDiag);
        HookVTable(cl.Get(), 31, &hk_compute_table, &real_compute_table, "L", &st.hookDiag);
        HookVTable(cl.Get(), 39, &hk_compute_address<false>, &real_compute_srv, "L", &st.hookDiag);
        HookVTable(cl.Get(), 41, &hk_compute_address<true>, &real_compute_uav, "L", &st.hookDiag);
    }
    ok &= HookVTable(cl.Get(), 16, &hk_copy_region, &real_copy_region, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 17, &hk_copy_resource, &real_copy_resource, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 19, &hk_resolve, &real_resolve, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 21, &hk_viewports, &real_viewports, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 22, &hk_scissors, &real_scissors, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 25, &hk_set_pso, &real_set_pso, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 26, &hk_barrier, &real_barrier, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 27, &hk_execute_bundle, &real_execute_bundle, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 28, &hk_set_heaps, &real_set_heaps, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 30, &hk_set_root_sig, &real_set_root_sig, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 32, &hk_set_table, &real_set_table, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 46, &hk_set_targets, &real_set_targets, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 48, &hk_clear_target, &real_clear_target, "L", &st.hookDiag);
    ok &= HookVTable(cl.Get(), 59, &hk_execute_indirect, &real_execute_indirect, "L", &st.hookDiag);

    ComPtr<ID3D12GraphicsCommandList4> cl4;
    if (SUCCEEDED(cl.As(&cl4)) && cl4) {
        HookVTable(cl4.Get(), 68, &hk_begin_pass, &real_begin_pass, "L4", &st.hookDiag);
        HookVTable(cl4.Get(), 69, &hk_end_pass, &real_end_pass, "L4", &st.hookDiag);
    }

    static const GUID kList7 = {0xdd171223, 0x8b61, 0x4769, {0x90, 0xe3, 0x16, 0x0c, 0xcd, 0xe4, 0xe2, 0xc1}};
    IUnknown* l7 = nullptr;
    if (SUCCEEDED(cl->QueryInterface(kList7, reinterpret_cast<void**>(&l7))) && l7) {
        if (!HookVTable(l7, 80, &hk_barrier7, &real_barrier7, "L7", &st.hookDiag)) {
            st.enhancedUnhooked.store(true, std::memory_order_relaxed);
        }
        l7->Release();
    }

    st.listsHooked = ok;
    if (!ok) st.hooksBroken = true;
    return ok;
}

inline std::string SummarizeRecs(const std::vector<Rec>& recs, uint64_t backAddr) {
    std::string out;
    size_t shown = 0;
    for (const auto& r : recs) {
        if (r.kind != nr::hudcap::kChain && r.kind != nr::hudcap::kLost && r.back != backAddr) continue;
        if (!out.empty()) out.push_back(',');
        if (shown >= 16) { out += "..."; break; }
        switch (r.kind) {
        case nr::hudcap::kLost:    out += "L"; break;
        case nr::hudcap::kScene:   out += "S"; break;
        case nr::hudcap::kOverlay: out += "O"; break;
        case nr::hudcap::kCopy:    out += "C"; break;
        case nr::hudcap::kUnknown: out += "U(" + std::to_string(r.how) + ")"; break;
        case nr::hudcap::kChain:   out += (r.how ? "Ki" : "Kw"); break;
        default:                   out += "?"; break;
        }
        ++shown;
    }
    return out;
}

} // namespace Detail

inline OwnScope::OwnScope() { ++Detail::t_own; }
inline OwnScope::~OwnScope() { --Detail::t_own; }

inline void InstallEarlyDeviceHook() {
    auto& st = Detail::S();
    std::lock_guard<std::mutex> lk(st.hookMtx);
    if (st.earlyHooked) return;
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) d3d12 = LoadLibraryW(L"d3d12.dll");
    if (!d3d12) return;
    void* fn = reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice"));
    if (!fn) return;
    MH_Initialize();
    if (MH_CreateHook(fn, reinterpret_cast<void*>(&Detail::hk_create_device),
                      reinterpret_cast<void**>(&Detail::real_create_device)) == MH_OK) {
        MH_EnableHook(fn);
        st.earlyHooked = true;
    }
}

inline void SetViewsEnabled(bool enabled) {
    Detail::S().viewsOn.store(enabled, std::memory_order_release);
}

inline bool NeedsExecuteHook() {
    if (nr::hudcap::workerDepth || Detail::t_own) return false;
    const auto& st = Detail::S();
    return st.armed.load(std::memory_order_relaxed) ||
           !st.hasObservedExecCl.load(std::memory_order_relaxed);
}

inline void OnDevice(ID3D12Device* dev, bool armedNow) {
    if (!dev || Detail::IsExcludedDeviceCall(dev)) return;
    if (armedNow) Detail::S().viewsOn.store(true, std::memory_order_release);
    Detail::EnsureDeviceHooked(dev);
    if (armedNow) Detail::EnsureListsHooked(dev);
}

// Verbatim upstream executed(): NEVER clears it->second.recs (records stay until hk_reset!)
inline void OnExecuteCommandLists(UINT numLists, ID3D12CommandList* const* lists,
                                  ID3D12CommandQueue* queue = nullptr) {
    auto& st = Detail::S();
    if (nr::hudcap::workerDepth) {
        ++st.trace.excludedQueues;
        return;
    }
    if (Detail::t_own) return;
    const bool isArmed = st.armed.load(std::memory_order_acquire);
    if (queue && isArmed) {
        ComPtr<ID3D12Device> owner;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != st.device.load()) {
            ++st.trace.foreignQueues;
            return;
        }
    }
    if (!st.hasObservedExecCl.load(std::memory_order_relaxed) && Detail::t_own == 0 && numLists > 0 && lists) {
        for (UINT i = 0; i < numLists; ++i) {
            if (!lists[i]) continue;
            ComPtr<ID3D12GraphicsCommandList> gcl;
            if (SUCCEEDED(lists[i]->QueryInterface(IID_PPV_ARGS(&gcl))) && gcl) {
                std::lock_guard<std::mutex> hlk(st.hookMtx);
                if (!st.hasObservedExecCl.load(std::memory_order_relaxed)) {
                    st.observedExecCl = std::move(gcl);
                    st.hasObservedExecCl.store(true, std::memory_order_release);
                }
                break;
            }
        }
    }
    if (!isArmed || !st.listsHooked || Detail::t_own > 0 || !numLists || !lists) return;
    st.execSeen.fetch_add(numLists, std::memory_order_relaxed);
    std::vector<Rec> batch;
    std::shared_ptr<Detail::ProbeBatch> submitted;
    for (UINT i = 0; i < numLists; ++i) {
        auto* cl = reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]);
        Detail::ListState* ls = nullptr;
        {
            std::lock_guard<std::mutex> lk(st.listMtx);
            auto it = st.lists.find(cl);
            if (it != st.lists.end()) ls = &it->second;
        }
        auto& trace = st.trace;
        if (queue && cl && trace.log.load(std::memory_order_relaxed) && st.armed.load()) {
            ++trace.submitted;
            const unsigned miss = ls ? 0 : ++trace.missing;
            if (auto log = miss && (miss <= 8 || miss % 300 == 0) ? trace.log.load() : trace.sample()) {
                ComPtr<ID3D12Device> device;
                queue->GetDevice(IID_PPV_ARGS(&device));
                void** table = *reinterpret_cast<void***>(lists[i]);
                ComPtr<ID3D12GraphicsCommandList> graphics;
                lists[i]->QueryInterface(IID_PPV_ARGS(&graphics));
                void** methods = graphics ? *reinterpret_cast<void***>(graphics.Get()) : nullptr;
                log("HUDTRACE-EXEC frame=%u q=%p dev=%p cl=%p graphics=%p matched=%d vt=%p sameVT=%d vtMod=%s reset=%s draw=%s barrier=%s",
                    trace.frame.load(), queue, device.Get(), cl, graphics.Get(), int(ls != nullptr), table,
                    int(table == trace.hookedTable.load()), Detail::ModuleBaseNameOf(table).c_str(),
                    Detail::ModuleBaseNameOf(methods ? methods[10] : nullptr).c_str(),
                    Detail::ModuleBaseNameOf(methods ? methods[12] : nullptr).c_str(),
                    Detail::ModuleBaseNameOf(methods ? methods[26] : nullptr).c_str());
            }
        }
        if (!ls) continue;
        st.execMatched.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> llk(ls->mtx);
        if (ls->probe && queue && ls->probe->present == st.presents.load() &&
            ls->probe->epoch == st.armEpoch.load()) {
            submitted = std::move(ls->probe);
            submitted->queue = queue;
        }
        if (ls->recs.empty()) continue;
        // Upstream invariant: its records stay until the list is reset: executed again, its copies run again.
        batch.insert(batch.end(), ls->recs.begin(), ls->recs.end());
    }
    if (submitted || !batch.empty()) {
        std::lock_guard<std::mutex> elk(st.execMtx);
        if (submitted) st.submittedProbe = std::move(submitted);
        auto& ex = st.executed;
        if (ex.size() < 16384) {
            ex.insert(ex.end(), batch.begin(), batch.end());
        }
    }
}

// Upstream chain_checked() 15-pass trust / 3-fail revoke / 30-misfit backoff gate.
// Intentional extension: syncs HudMode 2 film-grain tolerance (coarse <= limitPx && hud < 95% of frame),
// honors menu HudLimit %, and tracks 15+ consecutive 0-diff frames (zeroDiff) for diagnostics.
inline void ChainChecked(uint64_t image, uint32_t hud, uint32_t coarse, uint32_t total, float limitPct = 25.0f) {
    if (!image || !total) return;
    auto& st = Detail::S();
    std::lock_guard<std::mutex> lk(st.chainMtx);
    const uint64_t now = st.presents.load(std::memory_order_relaxed);
    for (const auto& x : st.refused) {
        if (x.image == image && x.until > now) return;
    }
    const double clampedPct = (limitPct < 1.0f) ? 1.0 : ((limitPct > 90.0f) ? 90.0 : double(limitPct));
    const uint64_t limitPx = static_cast<uint64_t>(double(total) * clampedPct / 100.0);
    const bool fits = (uint64_t(hud) <= limitPx) ||
                      (uint64_t(coarse) <= limitPx && uint64_t(hud) * 100ull < uint64_t(total) * 95ull);
    Detail::State::Check* c = nullptr;
    for (auto& x : st.checks) if (x.image == image) c = &x;
    if (!c) {
        c = &st.checks[0];
        for (auto& x : st.checks) if (x.at < c->at) c = &x;
        *c = {};
        c->image = image;
        for (const auto& x : st.refused) if (x.image == image && x.strikes == 0) c->fitted = true;
    }
    c->at = now;
    if (hud == 0 && coarse == 0) {
        if (++c->zeroDiffRun >= 15) c->zeroDiff = true;
    } else {
        c->zeroDiffRun = 0;
        c->zeroDiff = false;
    }
    if (c->trusted) {
        if (fits) c->bad = 0;
        else if (++c->bad >= 3) { c->trusted = false; c->ok = 0; c->bad = 0; }
        return;
    }
    if (fits) {
        c->fitted = true;
        c->misfits = 0;
        if (++c->ok >= 15) c->trusted = true;
        return;
    }
    c->ok = 0;
    if (++c->misfits < 30) return;
    if (c->fitted) {
        st.refused.erase(std::remove_if(st.refused.begin(), st.refused.end(),
            [image](const auto& x) { return x.image == image; }), st.refused.end());
        st.refused.push_back({image, now + 60, 0});
        if (st.refused.size() > 16) st.refused.erase(st.refused.begin());
        for (uint64_t& k : st.chainKeys) if (k == image) k = 0;
        c->misfits = 0;
        return;
    }
    uint32_t strikes = 1;
    for (auto it = st.refused.begin(); it != st.refused.end();) {
        if (it->image == image) {
            strikes = (std::min)(it->strikes + 1u, 6u);
            it = st.refused.erase(it);
        } else {
            ++it;
        }
    }
    st.refused.push_back({image, now + (600ull << (strikes - 1)), strikes});
    if (st.refused.size() > 16) st.refused.erase(st.refused.begin());
    for (uint64_t& k : st.chainKeys) if (k == image) k = 0;
    *c = {};
}

inline void ChainChecked(uint64_t image, uint32_t hud, uint32_t total) {
    ChainChecked(image, hud, hud, total, 25.0f);
}

inline void TracePresent(ID3D12CommandQueue* queue, ID3D12Device* device, ID3D12Resource* current) {
    auto& st = Detail::S();
    auto& trace = st.trace;
    auto log = trace.log.load();
    if (!log) return;
    const unsigned frame = ++trace.frame;
    if (frame > 4 && frame != 30 && frame % 300 != 0) return;
    trace.budget.store(frame <= 3 || frame == 30 ? 32 : 0);
    unsigned mapped = 0;
    {
        std::shared_lock<std::shared_mutex> lock(st.objMtx);
        for (const auto& view : st.rtvToRes) {
            if (Detail::IsBackBuffer(view.second)) ++mapped;
        }
    }
    log("HUD-ISOLATION frame=%u ignoredWorkerSubmits=%u ignoredForeignSubmits=%u",
        frame, trace.excludedQueues.load(), trace.foreignQueues.load());
    log("HUDTRACE-ROTATION frame=%u candidates=%u accepted=%u draws=%u indexed=%u indirect=%u sceneFallbacks=%u",
        frame, trace.candidates.load(), trace.accepted.load(), trace.draws.load(),
        trace.indexed.load(), trace.indirect.load(), trace.sceneFallbacks.load());
    log("HUDTRACE-SUM frame=%u gameQ=%p gameDev=%p current=%p backs=%p,%p,%p hookedVT=%p mappedRTV=%u "
        "totalExec=%u missing=%u barriers=%u backTransitions=%u enhanced=%u binds=%u unknownFirst=%u directBack=%u inferred=%llu",
        frame, queue, device, current, (void*)st.backs[0].load(), (void*)st.backs[1].load(),
        (void*)st.backs[2].load(), trace.hookedTable.load(), mapped, trace.submitted.load(),
        trace.missing.load(), trace.barriers.load(), trace.backTransitions.load(), trace.enhanced.load(),
        trace.bindings.load(), trace.unknownViews.load(), trace.backBindings.load(), st.inferredBackRtv.load());
}

inline Frame OnPresent(ID3D12Device* dev, IDXGISwapChain* sc, ID3D12Resource* back,
                       DXGI_FORMAT fmt, uint32_t w, uint32_t h, bool armed) {
    Frame out{};
    auto& st = Detail::S();
    const uint64_t pres = st.presents.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool was = st.armed.load(std::memory_order_relaxed);
    if (!armed || !dev || !sc || !back || !w || !h) {
        if (was) {
            st.trace.seekPair.store(false);
            st.armed.store(false, std::memory_order_relaxed);
            st.chain.store(false, std::memory_order_relaxed);
            std::lock_guard<std::mutex> elk(st.execMtx);
            st.executed.clear();
            st.foreign = false;
        }
        return out;
    }

    st.viewsOn.store(true, std::memory_order_release);
    const bool devOk = Detail::EnsureDeviceHooked(dev);
    const bool listsOk = devOk ? Detail::EnsureListsHooked(dev) : false;
    {
        std::lock_guard<std::mutex> hlk(st.hookMtx);
        if (!st.hookDiagReported && !st.hookDiag.empty()) {
            out.hookDiag = st.hookDiag;
            st.hookDiagReported = true;
        }
    }
    if (!devOk || !listsOk) {
        out.result = Result::kMissed;
        out.broken = true;
        out.why = "D3D12 HUD capture hooks incomplete";
        if (!out.hookDiag.empty()) out.why += " [" + out.hookDiag + "]";
        return out;
    }

    // Store swapchain back buffers & whether each buffer's device was watched from creation
    uint32_t cnt = 0;
    {
        DXGI_SWAP_CHAIN_DESC sd{};
        uint64_t tmp[8]{};
        bool tmpW[8]{};
        auto checkWatched = [&](ID3D12Resource* r) -> bool {
            if (!r) return false;
            ID3D12Device* rd = nullptr;
            if (FAILED(r->GetDevice(IID_PPV_ARGS(&rd))) || !rd) return false;
            bool wFound = false;
            {
                std::lock_guard<std::mutex> wlk(st.watchedMtx);
                wFound = std::find(st.watchedDevices.begin(), st.watchedDevices.end(), rd) != st.watchedDevices.end();
            }
            rd->Release();
            return wFound;
        };
        if (SUCCEEDED(sc->GetDesc(&sd))) {
            const UINT n = (sd.BufferCount < 8u) ? sd.BufferCount : 8u;
            for (UINT i = 0; i < n; ++i) {
                ComPtr<ID3D12Resource> b;
                if (SUCCEEDED(sc->GetBuffer(i, IID_PPV_ARGS(&b))) && b) {
                    tmp[cnt] = reinterpret_cast<uint64_t>(b.Get());
                    tmpW[cnt] = checkWatched(b.Get());
                    ++cnt;
                }
            }
        }
        if (cnt == 0) {
            tmp[0] = reinterpret_cast<uint64_t>(back);
            tmpW[0] = checkWatched(back);
            cnt = 1;
        }
        for (uint32_t i = 0; i < 8; ++i) {
            st.backs[i].store(i < cnt ? tmp[i] : 0, std::memory_order_relaxed);
            st.backWatched[i].store(i < cnt ? tmpW[i] : false, std::memory_order_relaxed);
        }
        st.backCount.store(cnt, std::memory_order_relaxed);
    }
    out.backCount = cnt;

    const bool resized = (st.device.load() != dev || st.hudlessW != w || st.hudlessH != h || st.hudlessFmt != fmt);
    if (resized) {
        std::lock_guard<std::mutex> clk(st.chainMtx);
        for (auto& e : st.chainDst) {
            if (e.owner) Detail::ChainRetireLocked(std::move(e.owner));
            e = {};
        }
        for (uint64_t& k : st.chainKeys) k = 0;
        for (auto& c : st.checks) c = {};
        st.written.clear();
        st.refused.clear();
    }

    st.device.store(dev, std::memory_order_relaxed);
    st.w.store(w, std::memory_order_relaxed);
    st.h.store(h, std::memory_order_relaxed);
    st.backGroup.store(Detail::format_group(fmt), std::memory_order_relaxed);
    st.chainStamp.store(pres, std::memory_order_relaxed);

    if (!st.hudlessHold || resized) {
        st.hudless.store(nullptr, std::memory_order_release);
        st.hudlessHold.Reset();
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = fmt; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> tex;
        if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex)))) {
            st.hudlessHold = std::move(tex);
            st.hudlessW = w; st.hudlessH = h; st.hudlessFmt = fmt;
            st.hudless.store(st.hudlessHold.Get(), std::memory_order_release);
        }
    }

    if (!was) st.armEpoch.fetch_add(1, std::memory_order_relaxed);
    st.armed.store(true, std::memory_order_release);

    std::vector<Rec> recs;
    bool foreign = false;
    {
        std::lock_guard<std::mutex> elk(st.execMtx);
        recs.swap(st.executed);
        foreign = st.foreign;
        st.foreign = false;
    }
    st.copies.store(0, std::memory_order_relaxed);
    out.chainWriteCopies = st.copiesWrite.exchange(0, std::memory_order_relaxed);
    out.chainInputCopies = st.copiesInput.exchange(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> dlk(st.diagMtx);
        out.finalInputCount = static_cast<uint32_t>(st.finalInputs.size());
        if (!st.finalInputsAll.empty() || !st.otherFormats.empty()) {
            std::string d = "finalSRVs(" + std::to_string(st.finalInputsAll.size()) + "):";
            char buf[64];
            for (const auto& x : st.finalInputsAll) {
                std::snprintf(buf, sizeof(buf), " 0x%llx(fmt=%u)", (unsigned long long)x.first, x.second);
                d += buf;
            }
            d += " | otherFullResFmts:";
            std::vector<uint32_t> fmts(st.otherFormats.begin(), st.otherFormats.end());
            std::sort(fmts.begin(), fmts.end());
            for (uint32_t fm : fmts) {
                std::snprintf(buf, sizeof(buf), " %u", fm);
                d += buf;
            }
            if (d != st.lastChainDiag) {
                st.lastChainDiag = d;
                out.chainDiag = std::move(d);
            }
        }
        st.finalInputs.clear();
        st.finalInputsAll.clear();
    }
    {
        std::shared_lock<std::shared_mutex> lk(st.objMtx);
        out.rtvCount = st.rtvToRes.size();
        out.psoCount = st.psoFacts.size();
    }

    if (pres % 120 == 0) {
        std::lock_guard<std::mutex> clk(st.chainMtx);
        (void)Detail::ChainPruneLocked(pres, false);
    }

    if (!was) {
        out.result = Result::kMissed;
        out.why = "capture armed; starts on next frame";
        st.chain.store(true, std::memory_order_relaxed);
        st.cleanAt = pres;
        return out;
    }

    // Verbatim upstream indirect compute UAV-view filter at Present
    {
        size_t kept = 0;
        for (size_t i = 0; i < recs.size(); ++i) {
            Rec& rec = recs[i];
            if (rec.kind == nr::hudcap::kUnknown && rec.how == Detail::kWhyComputeView) {
                bool watched = false;
                for (int k = 0; k < 8; ++k) {
                    if (st.backs[k].load(std::memory_order_relaxed) == rec.back) {
                        watched = st.backWatched[k].load(std::memory_order_relaxed);
                    }
                }
                if (nr::hudcap::compute_cannot_write_by_views(watched, st.uavViews->maybe(rec.back))) {
                    continue;
                }
                rec.how = Detail::kWhyComputeUav;
            }
            if (kept != i) recs[kept] = std::move(rec);
            ++kept;
        }
        recs.resize(kept);
    }

    const uint64_t backAddr = reinterpret_cast<uint64_t>(back);
    out.recsCount = recs.size();
    out.recsSummary = Detail::SummarizeRecs(recs, backAddr);

    ID3D12Resource* hl = st.hudless.load(std::memory_order_acquire);
    const nr::hudcap::Verdict v = nr::hudcap::verdict(
        recs, backAddr, foreign, reinterpret_cast<uint64_t>(hl), out.why);
    if (v == nr::hudcap::Verdict::kCaptured && hl) {
        out.result = Result::kCaptured;
        out.hudless = hl;
        ++st.capturedRun;
    } else if (v == nr::hudcap::Verdict::kClean) {
        out.result = Result::kClean;
        st.capturedRun = 0;
        st.cleanAt = pres;
        st.chain.store(true, std::memory_order_relaxed);

        // Verbatim upstream Chain Capture selection on kClean
        std::string cwhy;
        const auto picks = nr::hudcap::chain_picks(recs, backAddr, cwhy);
        nr::hudcap::ChainCopy pick{};
        {
            std::lock_guard<std::mutex> clk(st.chainMtx);
            for (const auto& c : picks) {
                if (c.how == kPreDispatch && c.keep) {
                    pick = c;
                    break;
                }
                for (const auto& k : st.checks) {
                    if (k.trusted && k.image == c.image) pick = c;
                }
            }
            if (!pick.dst) {
                for (const auto& c : picks) if (c.how == 0) pick = c;
            }
            if (!pick.dst) {
                for (const auto& c : picks) if (c.how == 1) { pick = c; break; }
            }
            if (!pick.dst) {
                for (const auto& c : picks) if (c.how == kRestrictedInput) { pick = c; break; }
            }
            if (pick.dst) {
                out.result = Result::kCaptured;
                out.hudless = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(pick.dst));
                out.chain = true;
                out.chainImage = pick.image;
                out.chainHow = pick.how;
                out.chainKeep = pick.keep;
                out.validationKey = pick.how == kPreDispatch
                    ? std::static_pointer_cast<Detail::ChainSnapshot>(pick.keep)->validationKey : pick.image;
                for (const auto& k : st.checks) {
                    if (k.image == out.validationKey) {
                        out.chainTrusted = out.chainTrusted || k.trusted;
                        out.chainZeroDiff = out.chainZeroDiff || k.zeroDiff;
                    }
                }
                out.why.clear();
                bool keyed = false;
                for (uint64_t k : st.chainKeys) keyed = keyed || k == pick.image;
                if (!keyed) {
                    for (int i = 3; i > 0; --i) st.chainKeys[i] = st.chainKeys[i - 1];
                    st.chainKeys[0] = pick.image;
                }
            } else {
                out.why = "chain: " + cwhy;
            }
        }
    } else {
        out.result = Result::kMissed;
        st.capturedRun = 0;
    }

    if (out.result != Result::kClean && !out.chain && st.chain.load(std::memory_order_relaxed) &&
        (pres - st.cleanAt > 600 || st.capturedRun >= 60)) {
        st.chain.store(false, std::memory_order_relaxed);
    }
    if (out.recsCount == 0 && out.result == Result::kMissed) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), " [exec=%llu/%llu infRtv=%llu]",
                      (unsigned long long)st.execSeen.load(std::memory_order_relaxed),
                      (unsigned long long)st.execMatched.load(std::memory_order_relaxed),
                      (unsigned long long)st.inferredBackRtv.load(std::memory_order_relaxed));
        out.why += buf;
    }
    return out;
}

} // namespace TwoRadeonD3D12HudCap
