// The DLSS5_Feed resource bindings and motion/depth conventions follow
// mochizuki0323/DLSSNR-AMD's MIT-licensed nr_reshade_addon.cpp.
#include "dx11_capture.h"

#include <reshade.hpp>
#include <wrl/client.h>
#include <atomic>
#include <cstdlib>

using namespace reshade::api;
using Microsoft::WRL::ComPtr;

namespace {
constexpr char feedEffect[] = "DLSS5_Feed.fx";
constexpr char feedTechnique[] = "DLSS5_Feed";
constexpr uint32_t depthInverted = 1u << 3;

struct Frame {
    IDXGISwapChain* swapchain{};
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_CUSTOM;
    bool supported{};
    bool feedRendered{};
};
thread_local Frame frame;

void OnPresent(command_queue*, swapchain* chain, const rect*, const rect*, uint32_t, const rect*) {
    frame = {};
    if (chain->get_device()->get_api() != device_api::d3d11) return;
    frame.swapchain = reinterpret_cast<IDXGISwapChain*>(chain->get_native());
    frame.supported = true;
    switch (chain->get_color_space()) {
        case color_space::srgb: frame.colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709; break;
        case color_space::scrgb: frame.colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709; break;
        case color_space::hdr10_pq: frame.colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020; break;
        case color_space::unknown: break;
        default: frame.supported = false; break;
    }
}

void OnTechnique(effect_runtime* runtime, effect_technique technique, command_list*, resource_view, resource_view) {
    if (!frame.supported || frame.feedRendered ||
        runtime->get_native() != reinterpret_cast<uintptr_t>(frame.swapchain)) return;
    frame.feedRendered = technique == runtime->find_technique(feedEffect, feedTechnique);
}

ComPtr<ID3D11Texture2D> FeedTexture(effect_runtime* runtime, const char* name) {
    ComPtr<ID3D11Texture2D> texture;
    const auto variable = runtime->find_texture_variable(feedEffect, name);
    if (!variable.handle) return texture;
    resource_view linear{}, srgb{};
    runtime->get_texture_binding(variable, &linear, &srgb);
    if (!linear.handle) return texture;
    const auto resource = runtime->get_device()->get_resource_from_view(linear);
    if (resource.handle) reinterpret_cast<IUnknown*>(resource.handle)->QueryInterface(IID_PPV_ARGS(&texture));
    return texture;
}

uint64_t RecordFeed(effect_runtime* runtime) {
    char value[16]{};
    if (runtime->get_preprocessor_definition_for_effect(feedEffect, "DLSS5_MV_PROVIDER", value) &&
        std::atoi(value) == 0) return 0;
    auto motion = FeedTexture(runtime, "DLSS5_MV");
    auto depth = FeedTexture(runtime, "DLSS5_Depth");
    if (!motion || !depth) return 0;

    D3D11_TEXTURE2D_DESC mv{}, dep{};
    motion->GetDesc(&mv);
    depth->GetDesc(&dep);
    const auto back = runtime->get_device()->get_resource_desc(runtime->get_current_back_buffer());
    if (!back.texture.width || !back.texture.height) return 0;
    ComPtr<ID3D11Device> device;
    motion->GetDevice(&device);
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);

    const bool reversed = !(runtime->get_preprocessor_definition_for_effect(feedEffect, "RESHADE_DEPTH_INPUT_IS_REVERSED", value) ||
                            runtime->get_preprocessor_definition("RESHADE_DEPTH_INPUT_IS_REVERSED", value)) || std::atoi(value) != 0;
    TwoRadeonNrDx11Guides guides{};
    guides.size = sizeof(guides);
    guides.context = context.Get();
    guides.feature = reinterpret_cast<uintptr_t>(runtime);
    guides.motion = motion.Get();
    guides.depth = depth.Get();
    guides.motionRect = {0, 0, mv.Width, mv.Height};
    guides.depthRect = {0, 0, dep.Width, dep.Height};
    guides.renderWidth = guides.allocationWidth = back.texture.width;
    guides.renderHeight = guides.allocationHeight = back.texture.height;
    if (reversed) guides.ngxFlags = depthInverted;
    // Feed values are in back-buffer pixels. Capture converts this to the model texture's pixel units.
    guides.motionScaleX = float(mv.Width) / float(back.texture.width);
    guides.motionScaleY = float(mv.Height) / float(back.texture.height);
    return TwoRadeonNrDx11RecordGuides(&guides);
}

void OnEffectsPresented(effect_runtime* runtime) {
    if (!frame.swapchain || runtime->get_native() != reinterpret_cast<uintptr_t>(frame.swapchain)) return;
    const auto capture = frame.supported && frame.feedRendered ? RecordFeed(runtime) : 0;
    if (capture) {
        TwoRadeonNrDx11FinishGuides(capture, true);
        static std::atomic_bool logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed))
            reshade::log::message(reshade::log::level::info, "Captured DLSS5_Feed motion and depth for the secondary GPU.");
    }
    TwoRadeonNrDx11BeforePresent(frame.swapchain, static_cast<HWND>(runtime->get_hwnd()), frame.colorSpace,
                                 frame.supported && frame.feedRendered);
    // ReShade calls this before IDXGISwapChain::Present, so only poll the earlier submissions.
    if (capture) TwoRadeonNrDx11PresentResult(frame.swapchain, S_OK);
    frame = {};
}

void OnDestroyRuntime(effect_runtime* runtime) {
    if (runtime->get_device()->get_api() == device_api::d3d11)
        TwoRadeonNrDx11ReleaseSwapchain(reinterpret_cast<IDXGISwapChain*>(runtime->get_native()));
}
} // namespace

extern "C" __declspec(dllexport) const char* NAME = "2RadeonNR DX11";
extern "C" __declspec(dllexport) const char* DESCRIPTION = "Send the DLSS5_Feed guides and D3D11 frame to the secondary GPU.";

void TwoRadeonNrDx11LogToReShade(const char* message, bool warning) {
    reshade::log::message(warning ? reshade::log::level::warning : reshade::log::level::info, message);
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        if (!reshade::register_addon(module)) return FALSE;
        reshade::register_event<reshade::addon_event::present>(OnPresent);
        reshade::register_event<reshade::addon_event::reshade_render_technique>(OnTechnique);
        reshade::register_event<reshade::addon_event::reshade_present>(OnEffectsPresented);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyRuntime);
    } else if (reason == DLL_PROCESS_DETACH) {
        reshade::unregister_addon(module);
    }
    return TRUE;
}
