// D3D11 capture from DLSSNR-AMD 94190508, windows/src/pe/nr_asi_hudcap.cpp.
#include "dx11_hudcap.h"
#include "dx11_color.h"
#include "dx11_input_probe.h"
#include "../nr_hud_capture.h"
#include <MinHook.h>
#include <atomic>
#include <wrl/client.h>
#include <mutex>
#include <unordered_set>
#include <cstdio>
#include <cstdarg>
namespace nr::asi::hudcap {
namespace {
void log(const char* fmt, ...) {
    char line[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    OutputDebugStringA(line);
}
std::mutex g_hook_install_m;
std::unordered_set<void*> g_failed_hooks;
using nr::hudcap::Rec;
using nr::hudcap::kLost;
using nr::hudcap::kScene;
using nr::hudcap::kOverlay;
using nr::hudcap::kCopy;
using nr::hudcap::kUnknown;
thread_local int t_own = 0;
bool hook(void* object, int slot, void* detour, void** real, const char* name) {
    if (!object) return false;
    std::lock_guard<std::mutex> install_lk(g_hook_install_m);
    if (*real) return true;
    void* fn = (*reinterpret_cast<void***>(object))[slot];
    if (g_failed_hooks.contains(fn)) return false;
    void* orig = nullptr;
    MH_STATUS st = MH_CreateHook(fn, detour, &orig);
    if (st == MH_OK) {
        // Publish *real before enabling; never MH_RemoveHook on enable failure (trampoline may have relocated threads).
        *real = orig;
        st = MH_EnableHook(fn);
        if (st != MH_OK) {
            *real = nullptr;
            if (g_failed_hooks.insert(fn).second)
                log("[nr] HUD FIX capture: %s could not be hooked (%s)", name, MH_StatusToString(st));
            return false;
        }
        return true;
    }
    if (g_failed_hooks.insert(fn).second)
        log("[nr] HUD FIX capture: %s could not be hooked (%s)", name, MH_StatusToString(st));
    return false;
}
template <class F> void* as(F f) { return reinterpret_cast<void*>(f); }

}
Own::Own() { ++t_own; }
Own::~Own() { --t_own; }
namespace {

// Follow the actual last full-size input, never a texture left over from an earlier frame.
using Microsoft::WRL::ComPtr;
struct Chain11 {
    ComPtr<ID3D11Texture2D> target, snapshot, finalInput, ui;
    bool alpha{};
    ComPtr<ID3D11Resource> origin;
    bool overlay{}, linked{}, copied{};
    unsigned inputs{}, transitions{}, writes{};
    int slot{-1};
    void beginFrame() {
        target.Reset(); origin.Reset();
        overlay = linked = copied = alpha = false;
        inputs = transitions = writes = 0;
        slot = -1;
    }
};
struct State11 {
    Chain11 chain;
    InputProbe probe;
    std::atomic<bool> armed{false};
    ID3D11DeviceContext* imm = nullptr;
    uint64_t back_buffer = 0;   // the swap chain's buffer
    uint32_t w = 0, h = 0;
    ID3D11Texture2D* hudless = nullptr;
    bool hooked = false;
    // the immediate context's bindings and this frame's writes (the context's thread)
    uint64_t back = 0;
    bool dsv = false;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds;
    Microsoft::WRL::ComPtr<ID3D11BlendState> bs;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rs;
    D3D11_VIEWPORT vp{};
    D3D11_RECT sc{};
    uint8_t last = 0;
    std::vector<Rec> recs;
    uint32_t places = 0, last_place = 0;
    bool hooks_ok = false;
    void unbind() { chain.target.Reset(); back = 0; dsv = false; ds = nullptr; bs = nullptr; rs = nullptr; vp = {}; sc = {}; }
} g11;

bool on11(ID3D11DeviceContext* ctx) { return g11.armed.load(std::memory_order_acquire) && !t_own && ctx == g11.imm; }

bool eligible11(ID3D11Texture2D* texture) {
    if (!texture || reinterpret_cast<uint64_t>(static_cast<ID3D11Resource*>(texture)) == g11.back_buffer) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Width != g11.w || desc.Height != g11.h || desc.ArraySize != 1 || desc.SampleDesc.Count != 1) return false;
    switch (dx11::copyFormat(desc.Format)) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT: return true;
        default: return false;
    }
}

bool snapshot11(ID3D11DeviceContext* c, ID3D11Texture2D* src, ComPtr<ID3D11Texture2D>& dst) {
    D3D11_TEXTURE2D_DESC desc{}, old{};
    src->GetDesc(&desc);
    desc.Format = dx11::copyFormat(desc.Format);
    if (dst) dst->GetDesc(&old);
    if (!dst || old.Width != desc.Width || old.Height != desc.Height || old.Format != desc.Format) {
        desc.MipLevels = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.MiscFlags = desc.CPUAccessFlags = 0;
        ComPtr<ID3D11Device> dev;
        c->GetDevice(&dev);
        if (FAILED(dev->CreateTexture2D(&desc,nullptr,dst.ReleaseAndGetAddressOf()))) return false;
    }
    Own own;
    D11NoPredication guard(c);
    c->CopySubresourceRegion(dst.Get(),0,0,0,0,src,0,nullptr);
    return true;
}

void beforeOverlay11(ID3D11DeviceContext* c, ID3D11Texture2D* tex) {
    auto& ch = g11.chain;
    if (ch.linked || ch.transitions >= 4 || ch.origin.Get() == tex) return;
    ++ch.transitions;
    if (snapshot11(c,tex,ch.snapshot)) ch.origin = tex;
    else ch.origin.Reset();
}

void finalSource11(ID3D11DeviceContext* c, ID3D11Resource* copy = nullptr) {
    auto& ch = g11.chain;
    ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    const auto pair=g11.probe.binding();
    const bool test=!copy && pair.locked() && pair.pass==ch.writes;
    const UINT n = test || g11.probe.active() ? UINT(ARRAYSIZE(views)) : 16u;
    if (!copy) {
        c->PSGetShaderResources(0,n,views);
        g11.probe.draw(ch.writes,views,n,ch.origin.Get());
    } else if (g11.probe.active()) {
        ComPtr<ID3D11Device> dev;
        c->GetDevice(&dev);
        ComPtr<ID3D11ShaderResourceView> srv;
        if (SUCCEEDED(dev->CreateShaderResourceView(copy,nullptr,&srv)))
            g11.probe.draw(ch.writes,srv.GetAddressOf(),1,ch.origin.Get());
    }
    if(test) {
        auto texture=[&](unsigned slot,unsigned fmt) {
            ComPtr<ID3D11Texture2D> tex;
            if(auto* v=views[slot]) {
                D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; v->GetDesc(&vd);
                if(vd.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D && !vd.Texture2D.MostDetailedMip && unsigned(vd.Format)==fmt) {
                    ComPtr<ID3D11Resource> res; v->GetResource(&res); res.As(&tex);
                }
            }
            return tex;
        };
        auto scene=texture(pair.scene,pair.sf), ui=texture(pair.ui,pair.uf);
        ch.alpha=scene!=ui && eligible11(scene.Get()) && eligible11(ui.Get()) &&
            snapshot11(c,scene.Get(),ch.finalInput) && snapshot11(c,ui.Get(),ch.ui);
    }
    ComPtr<ID3D11Texture2D> first;
    for (unsigned i=0; i<(copy ? 1u : n); ++i) {
        ComPtr<ID3D11Resource> res;
        if (copy) res = copy;
        else if (views[i]) {
            views[i]->GetResource(&res);
            views[i]->Release();
            if (i>=16) continue; // legacy path only; alpha already inspected the entire binding table
        }
        ComPtr<ID3D11Texture2D> tex;
        if (!res || FAILED(res.As(&tex)) || !eligible11(tex.Get())) continue;
        ++ch.inputs;
        if (res.Get()==ch.origin.Get()) { ch.linked = true; ch.slot = int(i); }
        if (!first && !ch.linked) { first = tex; ch.slot = int(i); }
    }
    if (ch.alpha) { ch.copied=true; ch.linked=false; ch.slot=int(pair.scene); }
    else if (!ch.linked && first && ch.writes <= 4)
        ch.copied = snapshot11(c,first.Get(),ch.finalInput);
}

void write11(ID3D11DeviceContext* ctx, uint8_t kind) {
    if (kind == kScene) {
        auto& ch = g11.chain;
        ch.linked = ch.copied = ch.alpha = false;
        ch.slot = -1;
        ++ch.writes;
    }
    if (kind == kOverlay && g11.last == kScene) {
        const uint32_t place = g11.places++;
        if (place == g11.last_place && g11.hudless) {   // the last frame's last place: one copy a frame
            ++t_own;
            D11NoPredication guard(ctx);
            ctx->CopyResource(g11.hudless, reinterpret_cast<ID3D11Resource*>(g11.back_buffer));
            --t_own;
            g11.recs.push_back({kCopy, g11.back_buffer, reinterpret_cast<uint64_t>(g11.hudless)});
        }
    }
    if (g11.recs.size() >= nr::hudcap::kMaxRecs) {
        g11.recs.clear();
        g11.recs.push_back({kLost, g11.back_buffer});
    }
    g11.recs.push_back({kind, g11.back_buffer});
    g11.last = kind;
}

uint8_t draw_kind11(uint32_t vertices, uint32_t instances, bool indirect) {
    nr::hudcap::Draw d;
    d.dsv = g11.dsv;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;   // a null state: the default (depth on)
    if (g11.ds) g11.ds->GetDesc(&dd);
    d.depth = dd.DepthEnable ? 1 : 0;
    D3D11_BLEND_DESC bd{};
    if (g11.bs) g11.bs->GetDesc(&bd);
    d.blend = bd.RenderTarget[0].BlendEnable ? 1 : 0;
    D3D11_RASTERIZER_DESC rd{};
    if (g11.rs) g11.rs->GetDesc(&rd);
    d.scissor_on = rd.ScissorEnable != FALSE;
    d.vp[0] = g11.vp.TopLeftX; d.vp[1] = g11.vp.TopLeftY; d.vp[2] = g11.vp.Width; d.vp[3] = g11.vp.Height;
    d.sc[0] = g11.sc.left; d.sc[1] = g11.sc.top; d.sc[2] = g11.sc.right; d.sc[3] = g11.sc.bottom;
    d.vertices = vertices; d.instances = instances; d.indirect = indirect;
    return nr::hudcap::draw_kind(d, g11.w, g11.h);
}
void draw11(ID3D11DeviceContext* ctx, uint32_t vertices, uint32_t instances, bool indirect) {
    if (!on11(ctx)) return;
    auto& ch = g11.chain;
    if (g11.back) {
        auto kind = draw_kind11(vertices,instances,indirect);
        write11(ctx,kind);
        if (kind == kScene && !indirect && vertices <= 6 && instances <= 1) finalSource11(ctx);
        else if (kind == kScene && g11.probe.active()) {
            ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
            ctx->PSGetShaderResources(0,ARRAYSIZE(views),views);
            g11.probe.draw(ch.writes,views,ARRAYSIZE(views),ch.origin.Get());
            for (auto* v:views) if (v) v->Release();
        }
    } else if (ch.target && !ch.overlay && !g11.dsv) {
        if (draw_kind11(vertices,instances,indirect) == kOverlay) {
            ch.overlay = true;
            beforeOverlay11(ctx,ch.target.Get());
        }
    }
}
bool is_back11(ID3D11Resource* r) { return r && reinterpret_cast<uint64_t>(r) == g11.back_buffer; }
uint64_t back_of(ID3D11RenderTargetView* v) {
    if (!v) return 0;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (!r) return 0;
    const uint64_t at = reinterpret_cast<uint64_t>(r);
    r->Release();
    return at == g11.back_buffer ? at : 0;
}

using PFN11_DrawIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PFN11_Draw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using PFN11_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using PFN11_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using PFN11_SetTargets = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using PFN11_SetTargetsUav = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
                                                     UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using PFN11_Blend = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT);
using PFN11_Depth = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
using PFN11_DrawAuto = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using PFN11_DrawIndirect = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using PFN11_Raster = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RasterizerState*);
using PFN11_Viewports = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using PFN11_Scissors = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
using PFN11_CopyRegion = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT,
                                                  const D3D11_BOX*);
using PFN11_Copy = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using PFN11_Update = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using PFN11_Clear = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT*);
using PFN11_Resolve = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
using PFN11_Execute = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using PFN11_ClearState = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);

PFN11_DrawIndexed r11_draw_indexed;
PFN11_Draw r11_draw;
PFN11_DrawIndexedInstanced r11_draw_indexed_instanced;
PFN11_DrawInstanced r11_draw_instanced;
PFN11_SetTargets r11_set_targets;
PFN11_SetTargetsUav r11_set_targets_uav;
PFN11_Blend r11_blend;
PFN11_Depth r11_depth;
PFN11_DrawAuto r11_draw_auto;
PFN11_DrawIndirect r11_draw_indexed_indirect, r11_draw_indirect;
PFN11_Raster r11_raster;
PFN11_Viewports r11_viewports;
PFN11_Scissors r11_scissors;
PFN11_CopyRegion r11_copy_region;
PFN11_Copy r11_copy;
PFN11_Update r11_update;
PFN11_Clear r11_clear;
PFN11_Resolve r11_resolve;
PFN11_Execute r11_execute;
PFN11_ClearState r11_clear_state;

void STDMETHODCALLTYPE k11_draw_indexed(ID3D11DeviceContext* c, UINT n, UINT s, INT b) { draw11(c, n, 1, false); r11_draw_indexed(c, n, s, b); }
void STDMETHODCALLTYPE k11_draw(ID3D11DeviceContext* c, UINT n, UINT s) { draw11(c, n, 1, false); r11_draw(c, n, s); }
void STDMETHODCALLTYPE k11_draw_indexed_instanced(ID3D11DeviceContext* c, UINT n, UINT i, UINT s, INT b, UINT si) {
    draw11(c, n, i, false);
    r11_draw_indexed_instanced(c, n, i, s, b, si);
}
void STDMETHODCALLTYPE k11_draw_instanced(ID3D11DeviceContext* c, UINT n, UINT i, UINT s, UINT si) {
    draw11(c, n, i, false);
    r11_draw_instanced(c, n, i, s, si);
}
void STDMETHODCALLTYPE k11_draw_auto(ID3D11DeviceContext* c) { draw11(c, 0, 0, true); r11_draw_auto(c); }
void STDMETHODCALLTYPE k11_draw_indexed_indirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    draw11(c, 0, 0, true);
    r11_draw_indexed_indirect(c, b, o);
}
void STDMETHODCALLTYPE k11_draw_indirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    draw11(c, 0, 0, true);
    r11_draw_indirect(c, b, o);
}
void targets11(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!on11(c)) return;
    g11.back = 0;
    g11.dsv = dsv != nullptr;
    auto& ch = g11.chain;
    ch.target.Reset();
    ch.overlay = false;
    if (n == 1 && !dsv && rtvs && rtvs[0]) {
        ComPtr<ID3D11Resource> r;
        rtvs[0]->GetResource(&r);
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)) && eligible11(t.Get())) ch.target = t;
    }
    for (UINT i = 0; rtvs && i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (const uint64_t b = back_of(rtvs[i])) { g11.back = b; break; }
}
void STDMETHODCALLTYPE k11_set_targets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    targets11(c, n, rtvs, dsv);
    r11_set_targets(c, n, rtvs, dsv);
}
void STDMETHODCALLTYPE k11_set_targets_uav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
                                           UINT us, UINT un, ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) targets11(c, n, rtvs, dsv);
    r11_set_targets_uav(c, n, rtvs, dsv, us, un, uavs, counts);
}
void STDMETHODCALLTYPE k11_blend(ID3D11DeviceContext* c, ID3D11BlendState* s, const FLOAT* f, UINT m) {
    if (on11(c)) g11.bs = s;
    r11_blend(c, s, f, m);
}
void STDMETHODCALLTYPE k11_depth(ID3D11DeviceContext* c, ID3D11DepthStencilState* s, UINT r) {
    if (on11(c)) g11.ds = s;
    r11_depth(c, s, r);
}
void STDMETHODCALLTYPE k11_raster(ID3D11DeviceContext* c, ID3D11RasterizerState* s) {
    if (on11(c)) g11.rs = s;
    r11_raster(c, s);
}
void STDMETHODCALLTYPE k11_viewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) {
    if (on11(c) && n && v) g11.vp = v[0];
    r11_viewports(c, n, v);
}
void STDMETHODCALLTYPE k11_scissors(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* r) {
    if (on11(c) && n && r) g11.sc = r[0];
    r11_scissors(c, n, r);
}
bool whole11(UINT x, UINT y, ID3D11Resource* src, const D3D11_BOX* box) {
    if (x || y) return false;
    if (box) return box->right - box->left >= g11.w && box->bottom - box->top >= g11.h;
    ID3D11Texture2D* t = nullptr;
    if (!src || FAILED(src->QueryInterface(IID_PPV_ARGS(&t))) || !t) return false;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    t->Release();
    return d.Width >= g11.w && d.Height >= g11.h;
}
void STDMETHODCALLTYPE k11_copy_region(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource* src,
                                       UINT ss, const D3D11_BOX* box) {
    if (on11(c) && is_back11(dst)) {
        const bool full = whole11(x,y,src,box);
        write11(c,full ? kScene : kOverlay);
        if (full && !ss && !ds) finalSource11(c,src);
    }
    r11_copy_region(c, dst, ds, x, y, z, src, ss, box);
}
void STDMETHODCALLTYPE k11_copy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    if (on11(c) && is_back11(dst)) { write11(c, kScene); finalSource11(c,src); }
    r11_copy(c, dst, src);
}
void STDMETHODCALLTYPE k11_update(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* data,
                                  UINT pitch, UINT depth) {
    if (on11(c) && is_back11(dst))
        write11(c, !box || (box->left == 0 && box->top == 0 && box->right >= g11.w && box->bottom >= g11.h) ? kScene : kOverlay);
    else if (on11(c) && box && !sub && dst == g11.chain.target.Get() &&
             (box->right-box->left < g11.w || box->bottom-box->top < g11.h))
        beforeOverlay11(c,g11.chain.target.Get());
    r11_update(c, dst, sub, box, data, pitch, depth);
}
void STDMETHODCALLTYPE k11_clear(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT* colour) {
    if (on11(c) && back_of(v)) write11(c, kScene);
    r11_clear(c, v, colour);
}
void STDMETHODCALLTYPE k11_resolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, ID3D11Resource* src, UINT ss, DXGI_FORMAT f) {
    if (on11(c) && is_back11(dst)) write11(c, kScene);
    r11_resolve(c, dst, ds, src, ss, f);
}
void STDMETHODCALLTYPE k11_execute(ID3D11DeviceContext* c, ID3D11CommandList* l, BOOL restore) {
    r11_execute(c, l, restore);
    if (on11(c)) {
        // a deferred context's work: its writes on the back buffer are not seen - after it the frame is not trusted
        write11(c, kUnknown);
        g11.last = kOverlay;
        if (!restore) g11.unbind();   // the context's state cleared after it
    }
}
void STDMETHODCALLTYPE k11_clear_state(ID3D11DeviceContext* c) {
    r11_clear_state(c);
    if (on11(c)) g11.unbind();
}

bool hook11(ID3D11DeviceContext* ctx) {
    if (g11.hooked) return g11.hooks_ok;
    g11.hooked = true;
    MH_Initialize();
    const struct { int slot; void* detour; void** real; const char* name; } hooks[] = {
        {12, as(&k11_draw_indexed), reinterpret_cast<void**>(&r11_draw_indexed), "DrawIndexed"},
        {13, as(&k11_draw), reinterpret_cast<void**>(&r11_draw), "Draw"},
        {20, as(&k11_draw_indexed_instanced), reinterpret_cast<void**>(&r11_draw_indexed_instanced), "DrawIndexedInstanced"},
        {21, as(&k11_draw_instanced), reinterpret_cast<void**>(&r11_draw_instanced), "DrawInstanced"},
        {33, as(&k11_set_targets), reinterpret_cast<void**>(&r11_set_targets), "OMSetRenderTargets"},
        {34, as(&k11_set_targets_uav), reinterpret_cast<void**>(&r11_set_targets_uav), "OMSetRenderTargetsAndUnorderedAccessViews"},
        {35, as(&k11_blend), reinterpret_cast<void**>(&r11_blend), "OMSetBlendState"},
        {36, as(&k11_depth), reinterpret_cast<void**>(&r11_depth), "OMSetDepthStencilState"},
        {38, as(&k11_draw_auto), reinterpret_cast<void**>(&r11_draw_auto), "DrawAuto"},
        {39, as(&k11_draw_indexed_indirect), reinterpret_cast<void**>(&r11_draw_indexed_indirect), "DrawIndexedInstancedIndirect"},
        {40, as(&k11_draw_indirect), reinterpret_cast<void**>(&r11_draw_indirect), "DrawInstancedIndirect"},
        {43, as(&k11_raster), reinterpret_cast<void**>(&r11_raster), "RSSetState"},
        {44, as(&k11_viewports), reinterpret_cast<void**>(&r11_viewports), "RSSetViewports"},
        {45, as(&k11_scissors), reinterpret_cast<void**>(&r11_scissors), "RSSetScissorRects"},
        {46, as(&k11_copy_region), reinterpret_cast<void**>(&r11_copy_region), "CopySubresourceRegion"},
        {47, as(&k11_copy), reinterpret_cast<void**>(&r11_copy), "CopyResource"},
        {48, as(&k11_update), reinterpret_cast<void**>(&r11_update), "UpdateSubresource"},
        {50, as(&k11_clear), reinterpret_cast<void**>(&r11_clear), "ClearRenderTargetView"},
        {57, as(&k11_resolve), reinterpret_cast<void**>(&r11_resolve), "ResolveSubresource"},
        {58, as(&k11_execute), reinterpret_cast<void**>(&r11_execute), "ExecuteCommandList"},
        {110, as(&k11_clear_state), reinterpret_cast<void**>(&r11_clear_state), "ClearState"},
    };
    static_assert(ARRAYSIZE(hooks) == 21);
    bool ok = true;
    for (const auto& k : hooks) ok = hook(ctx, k.slot, k.detour, k.real, k.name) && ok;
    log("[nr] HUD FIX capture (D3D11): the immediate context is followed%s", ok ? "" : " - NOT in full (above): it does not run");
    g11.hooks_ok = ok;
    return ok;
}

}  // namespace

Frame11 d3d11_present(ID3D11Device* device, ID3D11Texture2D* back, DXGI_FORMAT format, uint32_t w, uint32_t h, bool armed, bool guides, void (*logger)(const char*)) {
    Frame11 f;
    if (back && g11.back_buffer && g11.back_buffer != reinterpret_cast<uint64_t>(static_cast<ID3D11Resource*>(back))) reset11();
    const bool was = g11.armed.load();
    if (!armed || !device || !back) {
        if (was) reset11();
        return f;
    }
    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    if (!ctx) { f.result = Result::kMissed; f.why = "the game's context was not found"; return f; }
    ctx->Release();   // the device holds it
    if (g11.imm != ctx || g11.w!=w || g11.h!=h) {   // another device: its own copy image
        g11.probe = {};
        g11.chain = {};
        g11.imm = ctx;
        g11.unbind();
        if (g11.hudless) { g11.hudless->Release(); g11.hudless = nullptr; }
    }
    if (!hook11(ctx)) {
        f.result = Result::kMissed;
        f.why = "the game's D3D11 context could not be followed (see the log)";
        f.broken = true;
        return f;
    }
    g11.back_buffer = reinterpret_cast<uint64_t>(static_cast<ID3D11Resource*>(back));
    g11.w = w; g11.h = h;
    bool image = false;
    if (g11.hudless) {
        D3D11_TEXTURE2D_DESC d{};
        g11.hudless->GetDesc(&d);
        if (d.Width == w && d.Height == h && d.Format == format) image = true;
        else { g11.hudless->Release(); g11.hudless = nullptr; }   // D3D11 keeps it while the GPU uses it
    }
    if (!image) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = format; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        image = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g11.hudless)) && g11.hudless;
        if (!image) { g11.hudless = nullptr; log("[nr] HUD FIX capture (D3D11): its image (format %u) could not be made", unsigned(format)); }
    }
    g11.back = 0; // flip-model Present unbinds the back buffer without OMSetRenderTargets
    g11.armed.store(true, std::memory_order_release);
    std::vector<Rec> recs;
    recs.swap(g11.recs);
    g11.last = 0;
    g11.last_place = g11.places ? g11.places - 1 : 0;
    g11.places = 0;
    auto& chain = g11.chain;
    g11.probe.finish(device,ctx,back,chain.writes,guides,logger);
    f.inputs = chain.inputs;
    f.transitions = chain.transitions;
    f.backWrites = chain.writes;
    f.inputSlot = chain.slot;
    auto* candidate = chain.linked ? chain.snapshot.Get() : chain.copied ? chain.finalInput.Get() : nullptr;
    auto* alpha=chain.alpha && g11.probe.binding().locked() ? chain.ui.Get() : nullptr;
    if(chain.alpha && !alpha) candidate=nullptr;
    chain.beginFrame();
    if (!was) { f.result = Result::kMissed; f.why = "it starts with the next frame"; return f; }
    const nr::hudcap::Verdict v =
        nr::hudcap::verdict(recs, g11.back_buffer, false, image ? reinterpret_cast<uint64_t>(g11.hudless) : 0, f.why);
    f.result = v == nr::hudcap::Verdict::kCaptured ? Result::kCaptured
               : v == nr::hudcap::Verdict::kClean ? Result::kClean : Result::kMissed;
    if (f.result == Result::kCaptured) f.hudless = g11.hudless;
    if (f.result == Result::kClean && candidate) {
        f.chain = true;
        f.hudless = candidate;
        f.ui = alpha;
    }
    return f;

}
void reset11() {
    g11.armed.store(false);
    g11.recs.clear();
    g11.unbind();
    g11.probe = {};
    g11.chain = {};
    g11.back_buffer = 0;
    g11.places = g11.last_place = g11.last = 0;
    if (g11.hudless) { g11.hudless->Release(); g11.hudless = nullptr; }
}
}
