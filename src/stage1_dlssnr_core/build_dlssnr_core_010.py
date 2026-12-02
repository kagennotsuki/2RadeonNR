import argparse
import hashlib
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[2]
WORKSPACE = PROJECT.parent
COMMIT = "c538883e79d0b13601f7ddd0d5e6e231bb619aa9"
REFERENCE = WORKSPACE / "上游与参考/社区项目"
parser = argparse.ArgumentParser(description="Build CoGPU's headless DLSSNR-AMD 0.1.0-hotfix core.")
parser.add_argument("--upstream", type=Path, default=REFERENCE / "DLSSNR-AMD-0.1.0-hotfix" / f"DLSSNR-AMD-{COMMIT}-{COMMIT}")
parser.add_argument("--vulkan-headers", type=Path, default=REFERENCE / "DLSSNR-AMD/toolchain/Vulkan-Headers")
parser.add_argument("--mingw-bin", type=Path, default=WORKSPACE / "工具链/mingw64/bin")
parser.add_argument("--out", type=Path, default=PROJECT / "out/dlssnr-core-010")
args = parser.parse_args()
REPO = args.upstream.resolve()
OUT = args.out.resolve()
MINGW_BIN = args.mingw_bin.resolve()
HEADERS = args.vulkan_headers.resolve()
STUBS = Path(__file__).with_name("nr_clean_ngx_stubs.cpp")
PE = REPO / "windows/src/pe"
CORE = REPO / "windows/src/core"
PATCHED = OUT / "generated"

def edit(source, anchor, replacement, count=1):
    if source.count(anchor) != count:
        raise RuntimeError(f"{COMMIT[:8]} patch anchor changed: {anchor!r}")
    return source.replace(anchor, replacement)

def patched(name, content):
    path = PATCHED / name
    if not path.exists() or path.read_text(encoding="utf-8") != content:
        path.write_text(content, encoding="utf-8")
    return path

def prepare_sources():
    PATCHED.mkdir(parents=True, exist_ok=True)
    model = (PE / "nr_dlssnr_model.cpp").read_text(encoding="utf-8")
    model = edit(model, '#include "nr_dlssnr_model.hpp"',
                 '#include "nr_dlssnr_model.hpp"\n#include "nr_core_extensions.h"\n#include <cstdio>\n#include <cwctype>\n#include <tlhelp32.h>\n'
                 'namespace nr::pe::bridge { void cogpu_shutdown_all(); }\n'
                 'namespace nr::pe::split { void cogpu_shutdown_all(); }')
    model = edit(model, "namespace nr::dlssnr {", """namespace nr::dlssnr {

static thread_local int cogpu_pre_history = -1, cogpu_new_noise = -1;
static thread_local float cogpu_post_history = -1.0f;
void cogpu_temporal(int pre, float post, int noise) {
    cogpu_pre_history = pre;
    cogpu_post_history = post;
    cogpu_new_noise = noise;
}""")
    sessions = "std::unique_ptr<nr::pe::Session> g_d3d12_session;"
    model = edit(model, sessions, "[[maybe_unused]] auto& cogpu_stats_lifetime = nr::pe::stats::store();\n" + sessions)
    controls = "    c.model_capture_allowed = in.model_capture_allowed;"
    model = edit(model, controls, controls + """
    if (cogpu_pre_history >= 0) c.pre_history = cogpu_pre_history != 0;
    if (cogpu_post_history >= 0.0f) c.history_strength = cogpu_post_history;
    if (cogpu_new_noise >= 0) {
        c.noise_every_frame = cogpu_new_noise != 0;
        c.seed_fixed = !c.noise_every_frame;
    }""")
    begin = model.index("int evaluate_d3d12(")
    end = model.index("\nvoid keep_caller_state()", begin)
    evaluate = model[begin:end]
    evaluate = edit(evaluate, "    if (!skipped && !seed_always) {",
                    """    if (cogpu_processing) {
        if (!skipped) {
            // Flush vkd3d-proton transfer batches before the upstream stages record raw Vulkan.
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            cmd->ResourceBarrier(1, &uav);
            if (cogpu_processing->mode == NrProcessing::Wilsjo2) {
                seed();
                auto settings = cogpu_processing_settings().wilsjo2;
                cogpu_processing_fast(settings, cogpu_processing->fast);
                settings.style = f->controls.style;
                settings.intensity = f->controls.intensity;
                settings.local_structure = f->controls.local_structure;
                settings.local_tone = f->controls.local_tone;
                settings.skin_structure = f->controls.skin_structure;
                settings.auto_mask = f->controls.automatic_mask;
                settings.pre_history = cogpu_pre_history != 0;
                settings.history_strength = cogpu_post_history < 0.0f ? 1.0f : cogpu_post_history;
                settings.noise_every_frame = cogpu_new_noise != 0;
                nr::pe::Session::Wilsjo2Frame wf;
                wf.settings = &settings;
                wf.preprocess = f->controls.preprocess;
                wf.at_present = (cogpu_processing->flags & NrProcessing::kFormB) != 0;
                wf.before_upscale = !wf.at_present;
                wf.fast_motion = resources.motion != nullptr;
                if (cogpu_hdr) {
                    if (wf.at_present) {
                        uint32_t w2e = cogpu_w2_present_encoding(
                            cogpu_hdr->colorSpace, (cogpu_hdr->flags & NrProcessing::kHdrColorSpaceKnown) != 0,
                            DXGI_FORMAT(cogpu_hdr->dxgiFormat));
                        if (!w2e) w2e = cogpu_hdr->presentEncoding;
                        wf.hdr = (w2e != 1u && w2e != 0u);
                        wf.pq_convert = (w2e == 2u);
                        wf.pre_exposure = 1.0f;
                        if (wf.hdr) {
                            settings.white_point_scale = 203.0f / 80.0f;
                            settings.white_point_source = 0;
                        }
                    } else {
                        wf.hdr = (cogpu_hdr->flags & NrProcessing::kHdrIsHdr) != 0;
                        wf.pq_convert = (cogpu_hdr->flags & NrProcessing::kHdrPqConvert) != 0;
                        wf.pre_exposure = cogpu_hdr->preExposure > 0.0f ? cogpu_hdr->preExposure : 1.0f;
                        wf.exposure = static_cast<ID3D12Resource*>(cogpu_hdr->exposureResource);
                        wf.exposure_state = static_cast<D3D12_RESOURCE_STATES>(cogpu_hdr->exposureState);
                    }
                }
                resources.wilsjo2 = &wf;
                ran = session.run_after(device, cmd, output, kOutputState, resources, f->controls);
                resources.wilsjo2 = nullptr;
            } else {
                nr::pe::Session::RenoDXFrame rf;
                rf.settings = cogpu_processing_settings().renodx.values;
                cogpu_processing_fast(rf.settings, cogpu_processing->fast);
                rf.settings.style = f->controls.style;
                rf.settings.intensity = f->controls.intensity;
                rf.settings.local_structure = f->controls.local_structure;
                rf.settings.local_tone = f->controls.local_tone;
                rf.settings.skin_structure = f->controls.skin_structure;
                rf.settings.auto_mask = f->controls.automatic_mask;
                rf.settings.noise_every_frame = cogpu_new_noise != 0;
                rf.settings.pre_history = cogpu_pre_history != 0;
                rf.settings.post_history = cogpu_post_history < 0.0f ? 1.0f : cogpu_post_history;
                rf.preprocess = f->controls.preprocess;
                rf.after_upscale = (cogpu_processing->flags & NrProcessing::kFormB) != 0;
                rf.fast_motion_available = resources.motion != nullptr;
                if (cogpu_hdr) {
                    if (rf.after_upscale) {
                        uint32_t enc = cogpu_present_encoding(
                            rf.settings, cogpu_hdr->colorSpace,
                            (cogpu_hdr->flags & NrProcessing::kHdrColorSpaceKnown) != 0,
                            DXGI_FORMAT(cogpu_hdr->dxgiFormat));
                        if (!enc) enc = cogpu_hdr->presentEncoding;
                        rf.present = enc ? enc : 1u;
                        rf.present_white_nits = cogpu_present_white_of(rf.settings, cogpu_hdr->windowsWhiteNits);
                        rf.hdr_flag = (rf.present == 3u);
                        rf.create_flags_known = false;
                    } else {
                        rf.present = 0u;
                        rf.hdr_flag = (cogpu_hdr->flags & NrProcessing::kHdrIsHdr) != 0;
                        rf.exposure = static_cast<ID3D12Resource*>(cogpu_hdr->exposureResource);
                        rf.exposure_state = static_cast<D3D12_RESOURCE_STATES>(cogpu_hdr->exposureState);
                        rf.pre_exposure = cogpu_hdr->preExposure > 0.0f ? cogpu_hdr->preExposure : 1.0f;
                        rf.exposure_scale = cogpu_hdr->exposureScale;
                        rf.auto_exposure = (cogpu_hdr->flags & NrProcessing::kHdrAutoExposure) != 0;
                        rf.create_flags_known = (cogpu_hdr->flags & NrProcessing::kHdrCreateFlagsKnown) != 0;
                    }
                } else {
                    // CoGPU supplies an SDR editing proxy even when its storage is FP16.
                    rf.present = 1;
                    if (!rf.after_upscale) rf.settings.present_guides = 0;
                }
                ran = session.run_renodx(device, cmd, output, kOutputState, resources,
                                         f->controls, color, kColorState, rf);
                if (!ran) seed();
            }
        } else {
            seed();
        }
    } else if (!skipped && !seed_always) {""")
    evaluate = edit(evaluate, "    if (!ran) {\n        seed();",
                    "    if (!cogpu_processing && !ran) {\n        seed();")
    evaluate = edit(evaluate, "    g_last_error.clear();",
                    "    g_last_error.clear();\n    cogpu_produced_d3d12 = false;")
    evaluate = edit(evaluate, "        if (backend(frame)) {",
                    "        if (backend(frame)) {\n"
                    "            cogpu_produced_d3d12 = nr::pe::d3d12_passthrough::backend_produced();")
    evaluate = edit(evaluate, "        if (!ran && session.failed()) return",
                    "        cogpu_produced_d3d12 = ran;\n        if (!ran && session.failed()) return", count=2)
    evaluate = edit(evaluate, "    const char* why = ran ? nullptr",
                    "    cogpu_produced_d3d12 = ran;\n    const char* why = ran ? nullptr")
    status = """
#include "nr_processing_core.inl"

static thread_local bool cogpu_produced_d3d12 = false;
extern "C" __declspec(dllexport) unsigned CoGpuNrProducedOutputV1() noexcept {
    return cogpu_produced_d3d12 ? 1u : 0u;
}

extern "C" __declspec(dllexport) int CoGpuNrGetStatusV1(CoGpuNrStatus* out) {
    if (!out || out->size != sizeof(*out)) return 0;
    std::unique_lock<std::recursive_mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return 0;
    *out = {};
    out->size = sizeof(*out);
    if (!g_d3d12_session) return 1;
    const auto s = g_d3d12_session->state();
    if (s.aco_rdna3) out->flags |= kCoGpuNrRdn3;
    if (s.aco != 0 && !s.aco_rdna3) out->flags |= kCoGpuNrRdn4;
    if (s.building) out->flags |= kCoGpuNrBuilding;
    for (int i = 0; i < nr::kNetworkChoices; ++i)
        if (!s.unavailable[i].empty()) out->unavailableModels |= 1u << i;
    if (s.running_net >= 0)
        std::snprintf(out->running, sizeof(out->running), "%s", nr::network_label(s.running_net));
    if (s.want_net >= 0)
        std::snprintf(out->requested, sizeof(out->requested), "%s", nr::network_label(s.want_net));
    const std::string reason = !s.status.empty() ? s.status
        : (s.want_net >= 0 && s.want_net < nr::kNetworkChoices ? s.unavailable[s.want_net] : std::string());
    std::snprintf(out->reason, sizeof(out->reason), "%s", reason.c_str());
    return 1;
}

"""
    model = model[:begin] + status + evaluate + model[end:]
    model = edit(model, "void abandon_at_exit() {", """
void shutdown_d3d12() {
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        if (g_d3d12_session) g_d3d12_session->log_totals();
        g_split_d3d12.reset();
        g_d3d12_session.reset();
        g_last_error.clear();
    }
    nr::pe::split::cogpu_shutdown_all();
    nr::pe::bridge::cogpu_shutdown_all();
}

void abandon_at_exit() {""")
    patched("nr_dlssnr_model.cpp", model)

    ngx = (PE / "nr_ngx_core.cpp").read_text(encoding="utf-8")
    ngx = edit(ngx, '#include "nr_dlssnr_model.hpp"',
               '#include "nr_dlssnr_model.hpp"\n#include "nr_pe_bridge.hpp"\n'
               '#include <cmath>\n#include <vector>\n'
               'namespace nr::dlssnr { void shutdown_d3d12(); void cogpu_temporal(int, float, int); }\n'
               'namespace nr::pe::split { void abandon_at_exit(); }')
    eval_begin = ngx.index("NR_EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_EvaluateFeature(")
    eval_end = ngx.index("\n}", eval_begin)
    evaluate = ngx[eval_begin:eval_end]
    read_anchor = "    const int result ="
    evaluate = edit(evaluate, read_anchor, '''
    unsigned int on = 0;
    float strength = -1.0f, value = 0.0f;
    const int pre = r.uint("DLSSNR.CoGpu.PreHistory", &on) ? int(on != 0) : -1;
    const int noise = r.uint("DLSSNR.CoGpu.NewNoiseEveryFrame", &on) ? int(on != 0) : -1;
    if (r.real("DLSSNR.CoGpu.PostHistory", &value) && std::isfinite(value))
        strength = value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
    struct ResetTemporal {
        ~ResetTemporal() { nr::dlssnr::cogpu_temporal(-1, -1.0f, -1); }
    } clear_temporal;
    nr::dlssnr::cogpu_temporal(pre, strength, noise);
''' + read_anchor)
    ngx = ngx[:eval_begin] + evaluate + ngx[eval_end:]
    ngx = edit(ngx, """NR_EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_Shutdown(void) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_d3d12_inited = false;
    return NVSDK_NGX_Result_Success;
}""", """NR_EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_Shutdown(void) {
    {
        std::lock_guard<std::mutex> guard(g_feature_lock);
        std::vector<NgxFeature*> frames;
        for (auto* f : g_features)
            if (f->api == NgxFeature::Api::D3D12) frames.push_back(f);
        for (auto* f : frames) {
            g_features.erase(f);
            if (f->foreign) forwarder().release(f->foreign);
            else if (f->model) nr::dlssnr::release_d3d12(f->model);
            delete f;
        }
    }
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_d3d12_inited = false;
    }
    nr::dlssnr::shutdown_d3d12();
    return NVSDK_NGX_Result_Success;
}""")
    ngx = edit(ngx, "        nr::pe::fix_optiscaler();\n    }\n    return TRUE;",
               "        nr::pe::fix_optiscaler();\n    } else if (reason == DLL_PROCESS_DETACH && reserved) {\n"
               "        nr::pe::split::abandon_at_exit();\n"
               "        nr::dlssnr::abandon_at_exit();\n        nr::pe::bridge::Device::abandon_at_exit();\n"
               "    }\n    return TRUE;")
    patched("nr_ngx_core.cpp", ngx)

    bridge = (PE / "nr_pe_bridge.cpp").read_text(encoding="utf-8")
    anchor = "void Device::abandon_at_exit() {"
    bridge = edit(bridge, anchor, """void cogpu_shutdown_all() {
    std::lock_guard<std::mutex> lock(g_device_mutex);
    g_own_device.store(VK_NULL_HANDLE);
    g_adapters.clear();
}

""" + anchor)
    patched("nr_pe_bridge.cpp", bridge)

    split = (PE / "nr_pe_d3d12split.cpp").read_text(encoding="utf-8")
    split = edit(split, "std::atomic<int> g_held_count{0};",
                 "std::atomic<int> g_held_count{0};\nstd::atomic<bool> g_exiting{false};")
    split = edit(split, "void forget_list(void* self) {",
                 "void forget_list(void* self) {\n    if (g_exiting.load(std::memory_order_acquire)) return;")
    split = edit(split, "    const ULONG left = orig_fn<ULONG(STDMETHODCALLTYPE*)(List*)>(self, kRelease)(self);",
                 "    const ULONG left = orig_fn<ULONG(STDMETHODCALLTYPE*)(List*)>(self, kRelease)(self);\n"
                 "    if (g_exiting.load(std::memory_order_acquire)) return left;")
    split = edit(split, "HRESULT STDMETHODCALLTYPE hk_Reset(List* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {",
                 "HRESULT STDMETHODCALLTYPE hk_Reset(List* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {\n"
                 "    if (g_exiting.load(std::memory_order_acquire))\n"
                 "        return orig_fn<HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*)>(self, kReset)(self, allocator, pso);")
    split = edit(split, "    const PFN_Execute execute = execute_of(q);",
                 "    const PFN_Execute execute = execute_of(q);\n"
                 "    if (g_exiting.load(std::memory_order_acquire)) { execute(q, n, lists); return; }")
    split = edit(split, "    const HRESULT hr = create(d, mask, type, alloc, pso, riid, out);",
                 "    const HRESULT hr = create(d, mask, type, alloc, pso, riid, out);\n"
                 "    if (g_exiting.load(std::memory_order_acquire)) return hr;")
    anchor = "ID3D12CommandQueue* last_direct_queue() { return t_last_direct; }"
    split = edit(split, anchor, """void abandon_at_exit() {
    g_exiting.store(true, std::memory_order_release);
    g_pending.store(0, std::memory_order_release);
    g_held_count.store(0, std::memory_order_release);
    g_booked.store(false, std::memory_order_release);
    g_rt.active = 0;
}

void cogpu_shutdown_all() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (auto& p : g_rt.pairs) { p.from = nullptr; p.to = nullptr; }
    g_rt.active = 0;
    g_cuts.clear();
    g_pending.store(0, std::memory_order_release);
    g_held.clear();
    g_held_count.store(0, std::memory_order_release);
    g_recordings.clear();
    g_booked.store(false, std::memory_order_release);
    for (auto& c : g_conts) {
        if (c->list) c->list->Release();
        if (c->allocator) c->allocator->Release();
        if (c->device) c->device->Release();
    }
    g_conts.clear();
    for (auto& qf : g_queue_fences) {
        if (qf.fence) qf.fence->Release();
        if (qf.queue) qf.queue->Release();
    }
    g_queue_fences.clear();
    t_last_direct = nullptr;
    t_last_seen = nullptr;
}

""" + anchor)
    patched("nr_pe_d3d12split.cpp", split)

    crash = (PE / "nr_pe_crash.cpp").read_text(encoding="utf-8")
    anchor = "LONG CALLBACK on_exception(EXCEPTION_POINTERS* ep) {\n    LastErrorGuard guard;"
    crash = edit(crash, anchor, anchor + """
    static thread_local bool inside = false;
    if (inside) return EXCEPTION_CONTINUE_SEARCH;
    struct ReentryGuard {
        bool& active;
        explicit ReentryGuard(bool& value) : active(value) { active = true; }
        ~ReentryGuard() { active = false; }
    } reentry(inside);""")
    anchor = "void install_crash_watch(void* host_addr) {\n    if (handler) return;"
    crash = edit(crash, anchor, anchor + """
    char skip[8]{};
    if (GetEnvironmentVariableA("NR_NO_CRASH_WATCH", skip, sizeof skip) && skip[0] == '1') return;""")
    patched("nr_pe_crash.cpp", crash)

    stubs = STUBS.read_text(encoding="utf-8")
    stubs = edit(stubs, "void set_enabled(bool) {}", "uint32_t set_enabled(bool) { return ERROR_NOT_SUPPORTED; }")
    stubs = edit(stubs, "bool enabled() { return false; }",
                 "bool enabled() { return false; }\nbool fell_back_recently() { return false; }")
    patched("nr_clean_ngx_stubs.cpp", stubs)

    session_hpp = (PE / "nr_pe_session.hpp").read_text(encoding="utf-8")
    session_hpp = edit(session_hpp, "        float pre_exposure = 1.0f;\n    };",
                       "        float pre_exposure = 1.0f;\n"
                       "        ID3D12Resource* exposure = nullptr;\n"
                       "        D3D12_RESOURCE_STATES exposure_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;\n"
                       "        bool pq_convert = false;\n    };")
    patched("nr_pe_session.hpp", session_hpp)

    session_cpp = (PE / "nr_pe_session.cpp").read_text(encoding="utf-8")
    session_cpp = edit(session_cpp, "    bool w2_facts_known = false;",
                       "    bool w2_facts_known = false;\n    ColourFrame w2_exposure{};")
    session_cpp = edit(session_cpp,
                       "        if (resources.depth && fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))\n"
                       "            apply_guide_subrect(&engine.depth, resources.depth_subrect, \"depth\", &engine.depth_x, &engine.depth_y);",
                       "        if (resources.depth && fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))\n"
                       "            apply_guide_subrect(&engine.depth, resources.depth_subrect, \"depth\", &engine.depth_x, &engine.depth_y);\n"
                       "        s.w2_exposure = {};\n"
                       "        if (resources.wilsjo2->exposure) {\n"
                       "            const D3D12_RESOURCE_DESC ed = resources.wilsjo2->exposure->GetDesc();\n"
                       "            if (ed.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && ed.SampleDesc.Count == 1 && ed.DepthOrArraySize == 1) {\n"
                       "                ResourceHandle eh = s.lookup12(rec, resources.wilsjo2->exposure, resources.wilsjo2->exposure_state, false);\n"
                       "                if (eh.image && eh.format == VK_FORMAT_UNDEFINED) {\n"
                       "                    switch (eh.dxgi) {\n"
                       "                        case DXGI_FORMAT_R32_TYPELESS: eh.format = VK_FORMAT_R32_SFLOAT; break;\n"
                       "                        case DXGI_FORMAT_R16_TYPELESS: eh.format = VK_FORMAT_R16_SFLOAT; break;\n"
                       "                        case DXGI_FORMAT_R32G32B32A32_TYPELESS: eh.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;\n"
                       "                        default: break;\n"
                       "                    }\n"
                       "                }\n"
                       "                fill(&s.w2_exposure, eh);\n"
                       "            }\n"
                       "        }")
    session_cpp = edit(session_cpp, "        s.leave_list(device, list, rec);\n        return ran;",
                       "        s.w2_exposure = {};\n        s.leave_list(device, list, rec);\n        return ran;")
    session_cpp = edit(session_cpp, "    nr::wilsjo2::Surf motion() { return engine_.motion.image ? nr::wilsjo2::Surf{&engine_.motion} : nr::wilsjo2::Surf{}; }",
                       "    nr::wilsjo2::Surf motion() { return engine_.motion.image ? nr::wilsjo2::Surf{&engine_.motion} : nr::wilsjo2::Surf{}; }\n"
                       "    nr::wilsjo2::Surf exposure() { return s_.w2_exposure.image ? nr::wilsjo2::Surf{&s_.w2_exposure} : nr::wilsjo2::Surf{}; }")
    session_cpp = edit(session_cpp, "            } else if (x.h == &engine_.depth || x.h == &engine_.motion) {",
                       "            } else if (x.h == &engine_.depth || x.h == &engine_.motion || x.h == &s_.w2_exposure) {")
    session_cpp = edit(session_cpp,
                       "    if (wf.hdr && frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering() &&\n"
                       "        f==VK_FORMAT_A2B10G10R10_UNORM_PACK32) f=VK_FORMAT_R16G16B16A16_SFLOAT;",
                       "    if (wf.hdr && (wf.pq_convert || (frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering())) &&\n"
                       "        (f==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f==VK_FORMAT_A2R10G10B10_UNORM_PACK32)) f=VK_FORMAT_R16G16B16A16_SFLOAT;")
    session_cpp = edit(session_cpp,
                       "    if (wf.hdr && (colour.format==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || colour.format==VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&\n"
                       "        frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering()) {",
                       "    if (wf.hdr && (colour.format==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || colour.format==VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&\n"
                       "        (wf.pq_convert || (frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering()))) {")
    session_cpp = edit(session_cpp,
                       "        if (!record_wilsjo2_flow(cmd,linear,e,net,wf,split,history)) return false;",
                       "        Session::Wilsjo2Frame wf_lin = wf; wf_lin.pq_convert = false;\n"
                       "        if (!record_wilsjo2_flow(cmd,linear,e,net,wf_lin,split,history)) return false;")
    session_cpp = edit(session_cpp, "    ff.motion = io.motion();",
                       "    ff.motion = io.motion();\n"
                       "    if (w2_exposure.image != VK_NULL_HANDLE) { ff.exposure = io.exposure(); ff.exposure_valid = true; }")
    patched("nr_pe_session.cpp", session_cpp)

def run(cmd):
    result = subprocess.run([str(x) for x in cmd], env=env, text=True, encoding="utf-8",
                            errors="replace", capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{' '.join(map(str, cmd))}\n{result.stdout}{result.stderr}")
    return result

if not (PE / "nr_ngx_core.cpp").is_file() or not (HEADERS / "registry/vk.xml").is_file():
    raise SystemExit("Pass the pinned hotfix checkout and Vulkan-Headers with --upstream and --vulkan-headers.")
prepare_sources()
CXX = MINGW_BIN / "g++.exe"
CC = MINGW_BIN / "gcc.exe"
OBJDUMP = MINGW_BIN / "objdump.exe"
env = os.environ.copy()
env["PATH"] = str(MINGW_BIN) + os.pathsep + env.get("PATH", "")
run([sys.executable, REPO / "windows/build/generate_device_chain.py", HEADERS, OUT / "nr_device_chain_sizes.hpp"])
arch = (REPO / "windows/build/arch/rdna4.sh").read_text(encoding="utf-8")
flags = re.search(r"NR_PRODUCT_DEFINES=\(\s*(.*?)\n\)", arch, re.S).group(1).split()
minhook = PROJECT / "third_party/minhook"
includes = [f"-I{x}" for x in (PATCHED, PROJECT / "src", Path(__file__).parent, HEADERS / "include", CORE, PE, OUT, minhook / "include")]
cxxflags = ["-std=c++17", "-O2", "-DNDEBUG", '-DNR_BUILD_STAMP="0.1.0-hotfix-cogpu"', "-DNR_INT4=1", *includes]
units = [(CORE / f"{name}.cpp", flags if name == "nr_runtime" else []) for name in
         ("nr_runtime", "nr_native_plan", "nr_renodx", "nr_frame_reuse", "nr_wilsjo2")]
units += [(PE / f"{name}.cpp", []) for name in ("nr_pe_log", "nr_pe_interop", "nr_vram_ledger",
          "nr_pe_vkdevice", "nr_pe_config", "nr_pe_renodx_route", "nr_screenshot")]
units += [(PATCHED / f"{name}.cpp", []) for name in ("nr_pe_crash", "nr_pe_bridge", "nr_pe_d3d12split",
          "nr_pe_session", "nr_dlssnr_model", "nr_ngx_core")]
units.append((PATCHED / STUBS.name, []))
commands = [(OUT / f"{src.stem}.o", [CXX, *cxxflags, *extra, "-c", src]) for src, extra in units]
commands += [(OUT / f"mh_{src.stem}.o", [CC, "-O2", f"-I{minhook / 'include'}", "-c", src])
             for src in (minhook / "src" / unit for unit in
                         ("hook.c", "buffer.c", "trampoline.c", "hde/hde64.c"))]

def compile_unit(job):
    obj, argv = job
    stamp = obj.with_suffix(".cmd")
    key = hashlib.sha256("\0".join(map(str, argv)).encode("utf-8")).hexdigest()
    if (not obj.exists() or not stamp.exists() or stamp.read_text() != key or
            max(header_time, argv[-1].stat().st_mtime_ns) > obj.stat().st_mtime_ns):
        print(f"Compiling {obj.stem}", flush=True)
        run([*argv, "-o", obj])
        stamp.write_text(key)
    return obj

header_time = max(p.stat().st_mtime_ns for directory in (CORE, PE, PROJECT / "src")
                  for p in directory.glob("*.h*") if p.is_file())
processing_core = Path(__file__).with_name("nr_processing_core.inl")
header_time = max(header_time, processing_core.stat().st_mtime_ns)
with ThreadPoolExecutor(max_workers=5) as pool:
    objs = list(pool.map(compile_unit, commands))

ldflags = ["-ld3d12", "-ldxgi", "-lole32", "-lversion", "-static", "-static-libgcc", "-static-libstdc++"]

# 2. Probe undefined vk* symbols for lazy loading
probe = subprocess.run([str(CXX), "-shared", "-o", "NUL", *map(str, objs), *ldflags],
                       env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
probe_text = (probe.stdout or "") + "\n" + (probe.stderr or "")
vk_syms = sorted(set(re.findall(r"(?:undefined reference|more undefined references) to `_*?(vk[A-Za-z0-9_]+)'", probe_text))
                 | set(re.findall(r"(?:undefined reference|more undefined references) to `nr_vk_p_(vk[A-Za-z0-9_]+)'", probe_text)))
non_vk_errors = [line for line in probe_text.splitlines()
                 if "undefined reference" in line
                 and not re.search(r"to `_*?(?:vk|nr_vk_)[A-Za-z0-9_]+'", line)]
if non_vk_errors:
    print("NON-VK UNDEFINED REFERENCES:")
    for message in non_vk_errors:
        print(message.encode(sys.stdout.encoding or "utf-8", errors="replace").decode(sys.stdout.encoding or "utf-8"))
    sys.exit(1)

print(f"Found {len(vk_syms)} lazy Vulkan symbols")

# Generate vulkan_lazy.s and vulkan_lazy.c (matching windows/build/vulkan_lazy.sh)
s_lines = ["// Generated for clean 0.1.0-hotfix dlssnr_core.dll", "    .text"]
for sym in vk_syms:
    s_lines.append(f"    .globl {sym}\n{sym}:\n    jmp *nr_vk_p_{sym}(%rip)")
s_lines.append("    .data")
for sym in vk_syms:
    s_lines.append(f"    .globl nr_vk_p_{sym}\n    .align 8\nnr_vk_p_{sym}:\n    .quad nr_vk_unresolved")
(OUT / "vulkan_lazy.s").write_text("\n".join(s_lines) + "\n", encoding="utf-8")

inst_re = re.compile(
    r"^vk(CreateInstance|DestroyInstance|EnumerateInstance.*|EnumeratePhysicalDevice.*|"
    r"GetPhysicalDevice.*|CreateDevice|EnumerateDevice.*|GetInstanceProcAddr|GetDeviceProcAddr|"
    r"Create.*SurfaceKHR|DestroySurfaceKHR|.*DebugUtils.*|.*DebugReport.*)$"
)
c_head = [
    "// Generated for clean 0.1.0-hotfix dlssnr_core.dll",
    "#include <windows.h>",
    "long nr_vk_unresolved(void) { return -3; }",
]
for sym in vk_syms:
    c_head.append(f"extern void* nr_vk_p_{sym};")
c_head.append("static const char* const nr_vk_names[] = {" + ", ".join(f'"{s}"' for s in vk_syms) + "};")
c_head.append("static void* const nr_vk_fallbacks[] = {" +
              ", ".join("(void*)nr_vk_unresolved" for _ in vk_syms) + "};")
c_head.append("static void** const nr_vk_slots[] = {" + ", ".join(f"&nr_vk_p_{s}" for s in vk_syms) + "};")
c_head.append("static const unsigned char nr_vk_device_level[] = {" +
              ", ".join("0" if inst_re.match(s) else "1" for s in vk_syms) + "};")

vulkan_lazy_sh = (REPO / "windows/build/vulkan_lazy.sh").read_text(encoding="utf-8")
c_tail = vulkan_lazy_sh.split("cat <<'C'\n", 1)[1].rsplit("\nC\n", 1)[0]
(OUT / "vulkan_lazy.c").write_text("\n".join(c_head) + "\n" + c_tail + "\n", encoding="utf-8")

run([CC, "-c", str(OUT / "vulkan_lazy.s"), "-o", str(OUT / "vulkan_lazy_s.o")])
run([CC, "-O2", "-c", str(OUT / "vulkan_lazy.c"), "-o", str(OUT / "vulkan_lazy_c.o")])

dll_out = OUT / "dlssnr_core.dll"
print("Linking dlssnr_core.dll...")
run([CXX, "-shared", "-o", str(dll_out), *objs, str(OUT / "vulkan_lazy_s.o"), str(OUT / "vulkan_lazy_c.o"), *ldflags])

p_exp = run([OBJDUMP, "-p", str(dll_out)])
exports = sorted(set(re.findall(r"\bNVSDK_NGX_[A-Za-z0-9_]+", p_exp.stdout)))
dll_imports = re.findall(r"DLL Name:\s+(\S+)", p_exp.stdout)
print(f"SUCCESS: {dll_out} ({dll_out.stat().st_size} bytes)")
print(f"NGX exports ({len(exports)}): {', '.join(exports[:10])} ...")
print(f"DLL imports: {', '.join(dll_imports)}")
