#include "dx11_capture.h"
#include "../vulkan/vulkan_b_worker.h"
#include "optiscaler_plugin.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "../nr_gpu_selection.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>
#ifndef TWO_RADEON_NR_RESHADE
#include "dx11_dxgi_hook.h"
#include "dx11_hudcap.h"
#include "dx11_route.h"
#include "dx11_color.h"
#include "dx11_chain.h"
#include <vector>
#include <utility>
#endif

using Microsoft::WRL::ComPtr;

#ifdef TWO_RADEON_NR_RESHADE
void TwoRadeonNrDx11LogToReShade(const char* message, bool warning);
#endif

namespace {
const OptiPluginApi* hostApi{};
OptiPlugin* hostPlugin{};

void Log(const char* operation, HRESULT hr) {
    char message[384];
    std::snprintf(message, sizeof(message), "[2RadeonNR DX11] %s: 0x%08lX", operation, static_cast<unsigned long>(hr));
    if (hostApi && OPTI_API_HAS(hostApi, Log) && hostApi->Log)
        hostApi->Log(hostPlugin, FAILED(hr) ? OptiLog_Warn : OptiLog_Info, message);
#ifdef TWO_RADEON_NR_RESHADE
    TwoRadeonNrDx11LogToReShade(message, FAILED(hr));
#endif
    OutputDebugStringA(message);
}

struct Worker {
    decltype(&TwoRadeonNrVulkanBStartWithDevices) start{};
    decltype(&TwoRadeonNrVulkanBSubmit) submit{};
    decltype(&TwoRadeonNrVulkanBStop) stop{};
    decltype(&TwoRadeonNrVulkanBPoll) poll{};
    decltype(&TwoRadeonNrVulkanBSetVisible) visible{};
    decltype(&TwoRadeonNrVulkanBSetPresentAllowed) allowed{};
    decltype(&TwoRadeonNrVulkanApplyRenderExtent) applyExtent{};
    decltype(&TwoRadeonNrVulkanForgetRenderExtent) forgetExtent{};
    decltype(&TwoRadeonNrVulkanGetNetDims) netDims{};
    decltype(&TwoRadeonNrVulkanSelectMode) mode{};
    decltype(&TwoRadeonNrVulkanMenuInput) menu{};
    decltype(&TwoRadeonNrVulkanOnPostPresent) postPresent{};

#ifndef TWO_RADEON_NR_RESHADE
    decltype(&TwoRadeonNrVulkanGetHudProtectMode) hudMode{};
    decltype(&TwoRadeonNrVulkanSetHudProtectSource) hudSource{};
    decltype(&TwoRadeonNrVulkanGetHotkeys) hotkeys{};
    float (*alphaLimit)(){};
    BOOL (*keyDown)(int){};
    HRESULT (*drawMenu)(ID3D11Device*, ID3D11DeviceContext*, ID3D11Texture2D*){};
#endif
    bool Load() {
        if (start) return true;
        wchar_t filename[32768];
        const auto length = GetModuleFileNameW(nullptr, filename, ARRAYSIZE(filename));
        if (!length || length == ARRAYSIZE(filename)) return false;
        const auto directory = std::filesystem::path(filename).parent_path();
        HMODULE vulkan = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!vulkan) return false;
        HMODULE dll = LoadLibraryExW((directory / L"2radeonnr_vulkan_worker.dll").c_str(), nullptr,
                                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!dll) {
            FreeLibrary(vulkan);
            return false;
        }
        const auto get = [&](auto& proc, const char* name) {
            proc = reinterpret_cast<std::remove_reference_t<decltype(proc)>>(GetProcAddress(dll, name));
            return proc != nullptr;
        };
#ifndef TWO_RADEON_NR_RESHADE
        get(hotkeys, "TwoRadeonNrVulkanGetHotkeys");
        get(alphaLimit,"TwoRadeonNrDx11AlphaLimit");
        get(keyDown, "TwoRadeonNrDx11KeyDown");
        get(drawMenu, "TwoRadeonNrDx11DrawMenu");
        get(hudSource, "TwoRadeonNrVulkanSetHudProtectSource");
        get(hudMode, "TwoRadeonNrVulkanGetHudProtectMode");
#endif
        if (get(start, "TwoRadeonNrVulkanBStartWithDevices") && get(submit, "TwoRadeonNrVulkanBSubmit") &&
            get(stop, "TwoRadeonNrVulkanBStop") &&
            get(poll, "TwoRadeonNrVulkanBPoll") && get(visible, "TwoRadeonNrVulkanBSetVisible") &&
            get(allowed, "TwoRadeonNrVulkanBSetPresentAllowed") && get(applyExtent, "TwoRadeonNrVulkanApplyRenderExtent") &&
            get(forgetExtent, "TwoRadeonNrVulkanForgetRenderExtent") && get(netDims, "TwoRadeonNrVulkanGetNetDims") &&
            get(mode, "TwoRadeonNrVulkanSelectMode") && get(menu, "TwoRadeonNrVulkanMenuInput") &&
            get(postPresent, "TwoRadeonNrVulkanOnPostPresent")) return true;
        *this = {};
        FreeLibrary(dll);
        FreeLibrary(vulkan);
        return false;
    }
};

struct Texture {
    ComPtr<ID3D11Texture2D> dx11;
    ComPtr<ID3D12Resource> dx12;
    ComPtr<ID3D11UnorderedAccessView> uav;
};

struct Slot {
    Texture color, motion, depth;
#ifndef TWO_RADEON_NR_RESHADE
    Texture hudless;
#endif
    ComPtr<ID3D11Texture2D> motionCopy, depthCopy;
    uint64_t capture{}, ready{}, retired{};
    bool accepted{};
    TwoRadeonNrVulkanBInput input{};
};

struct State {
    std::mutex mutex;
    Worker worker;
    ComPtr<ID3D11Device5> game;
    ComPtr<ID3D11DeviceContext4> context;
    ComPtr<ID3D12Device> render, neural;
    ComPtr<ID3D12Fence> ready, retired;
    ComPtr<ID3D11Fence> gameReady;
    ComPtr<ID3DDeviceContextState> computeState;
    ComPtr<ID3D11ComputeShader> pack;
    ComPtr<ID3D11Buffer> constants;
    std::array<Slot, 6> slots;
    uint64_t latest{}, readyValue{}, retiredValue{};
    uintptr_t feature{};
    UINT netW{}, netH{}, width{}, height{};
    DXGI_FORMAT format{};
    DXGI_COLOR_SPACE_TYPE colorSpace{};
    IDXGISwapChain* swapchain{};
    HWND window{};
    int frame{};
    int enabled{1};
#ifndef TWO_RADEON_NR_RESHADE
    dx11::NrKeyEdge nrKey;
    bool panelDrawn{};
    int lastHudMode{-1};
    unsigned hudFrames{}, hudPairs{}, hudClean{};
    ULONGLONG retryHud{};
    dx11::SdrPack sdr;
    dx11::ChainGate chain;
    ULONGLONG retryStart{};
    bool guided{};
    float whiteNits{};
#endif
    bool started{}, needsReset{true}, failed{};
};

State& CaptureState() {
#ifdef TWO_RADEON_NR_RESHADE
    static auto* state = new State;
#else
    static auto* state = [] {
        auto* initial = new State;
        wchar_t exe[32768];
        const auto len = GetModuleFileNameW(nullptr,exe,ARRAYSIZE(exe));
        if (len && len < ARRAYSIZE(exe)) {
            auto path = std::filesystem::path(exe).parent_path() / L"xess_proxy.nrstart.txt";
            if (auto* file = _wfopen(path.c_str(),L"rb")) {
                initial->enabled = std::fgetc(file) != '0';
                std::fclose(file);
            }
        }
        return initial;
    }();
#endif
    return *state;
}

constexpr char packShader[] = R"(
Texture2D<float4> Motion : register(t0);
Texture2D<float4> Depth : register(t1);
RWTexture2D<float2> MotionOut : register(u0);
RWTexture2D<float> DepthOut : register(u1);
cbuffer Pack : register(b0) { uint2 shape; uint2 padding; uint4 motionRect; uint4 depthRect; };
[numthreads(8,8,1)]
void main(uint3 thread : SV_DispatchThreadID) {
    if (any(thread.xy >= shape)) return;
    float2 uv = (float2(thread.xy) + 0.5) / float2(shape);
    uint2 m = motionRect.xy + min(uint2(uv * motionRect.zw), motionRect.zw - 1);
    uint2 d = depthRect.xy + min(uint2(uv * depthRect.zw), depthRect.zw - 1);
    MotionOut[thread.xy] = Motion.Load(int3(m, 0)).xy;
    DepthOut[thread.xy] = Depth.Load(int3(d, 0)).x;
})";

bool SameLuid(LUID a, LUID b) { return a.HighPart == b.HighPart && a.LowPart == b.LowPart; }

HRESULT Prepare(State& s, ID3D11DeviceContext* context) {
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (s.game) {
        return static_cast<ID3D11Device*>(s.game.Get()) == device.Get() &&
            static_cast<ID3D11DeviceContext*>(s.context.Get()) == context ? S_OK : E_NOTIMPL;
    }
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return E_NOTIMPL;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> parent;
    ComPtr<IDXGIFactory1> factory;
    DXGI_ADAPTER_DESC gameDesc{};
    ComPtr<ID3D11Device5> game;
    ComPtr<ID3D11DeviceContext4> immediate;
    if (FAILED(device.As(&game)) || FAILED(context->QueryInterface(IID_PPV_ARGS(&immediate))) ||
        FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&parent)) || FAILED(parent->GetDesc(&gameDesc)) ||
        FAILED(parent->GetParent(IID_PPV_ARGS(&factory)))) return E_NOTIMPL;

    // The shared textures live on the game's adapter. The worker uses the existing cross-adapter transport.
    auto options=NrGpu::enumerate(gameDesc.AdapterLuid,nullptr,factory.Get());
    if(options.error) return DXGI_ERROR_NOT_FOUND;
    ComPtr<ID3D12Device> render, neural;
    HRESULT hr = D3D12CreateDevice(parent.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&render));
    if (FAILED(hr)) return hr;
    LUID selected{};
    for(const auto& c:options.cards){
        hr=D3D12CreateDevice(c.adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&neural));
        if(SUCCEEDED(hr) && neural && SameLuid(neural->GetAdapterLuid(),c.luid)){
            selected=c.luid;
            break;
        }
        neural.Reset();
    }
    if(!neural) return DXGI_ERROR_NOT_FOUND;
    // ReShade 6.7+ exposes its native device through IID_UnwrappedObject. The worker owns these queues.
    constexpr GUID unwrapped = {0x7f2c9a11, 0x3b4e, 0x4d6a, {0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42}};
    const auto useNativeDevice = [&](ComPtr<ID3D12Device>& device) {
        ComPtr<ID3D12Device> native;
        if (SUCCEEDED(device->QueryInterface(unwrapped, reinterpret_cast<void**>(native.GetAddressOf()))))
            device = std::move(native);
    };
    useNativeDevice(render);
    useNativeDevice(neural);
    if (!SameLuid(neural->GetAdapterLuid(),selected) || !SameLuid(render->GetAdapterLuid(), gameDesc.AdapterLuid) || SameLuid(render->GetAdapterLuid(), neural->GetAdapterLuid()))
        return DXGI_ERROR_INVALID_CALL;

    ComPtr<ID3D12Fence> ready, retired;
    ComPtr<ID3D11Fence> gameReady;
    hr = render->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready));
    if (SUCCEEDED(hr)) hr = render->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&retired));
    HANDLE handle{};
    if (SUCCEEDED(hr)) hr = render->CreateSharedHandle(ready.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (SUCCEEDED(hr)) hr = game->OpenSharedFence(handle, IID_PPV_ARGS(&gameReady));
    if (handle) CloseHandle(handle);
    if (FAILED(hr)) return hr;

    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3DDeviceContextState> computeState;
    hr = game->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &computeState);
    ComPtr<ID3DBlob> shader;
    if (SUCCEEDED(hr)) hr = D3DCompile(packShader, sizeof(packShader) - 1, "dx11_guides", nullptr, nullptr,
                                       "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, nullptr);
    ComPtr<ID3D11ComputeShader> pack;
    if (SUCCEEDED(hr)) hr = game->CreateComputeShader(shader->GetBufferPointer(), shader->GetBufferSize(), nullptr, &pack);
    ComPtr<ID3D11Buffer> constants;
    const D3D11_BUFFER_DESC description{48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (SUCCEEDED(hr)) hr = game->CreateBuffer(&description, nullptr, &constants);
    if (FAILED(hr)) return hr;
    if (!s.worker.Load()) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);

    s.game = std::move(game);
    s.context = std::move(immediate);
    s.render = std::move(render);
    s.neural = std::move(neural);
    s.ready = std::move(ready);
    s.retired = std::move(retired);
    s.gameReady = std::move(gameReady);
    s.computeState = std::move(computeState);
    s.pack = std::move(pack);
    s.constants = std::move(constants);
    Log("native D3D11 producer and distinct target worker initialized", S_OK);
    return S_OK;
}

bool Share(State& s, Texture& texture, UINT width, UINT height, DXGI_FORMAT format, bool computeWrite) {
    if (texture.dx12) {
        const auto old = texture.dx12->GetDesc();
        if (old.Width == width && old.Height == height && old.Format == format && (!computeWrite || texture.uav)) return true;
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (computeWrite) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    Texture next;
    auto hr = s.render->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_PPV_ARGS(&next.dx12));
    HANDLE handle{};
    if (SUCCEEDED(hr)) hr = s.render->CreateSharedHandle(next.dx12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (SUCCEEDED(hr)) hr = s.game->OpenSharedResource1(handle, IID_PPV_ARGS(&next.dx11));
    if (handle) CloseHandle(handle);
    if (SUCCEEDED(hr) && computeWrite) hr = s.game->CreateUnorderedAccessView(next.dx11.Get(), nullptr, &next.uav);
    if (FAILED(hr)) { Log("create shared D3D11/D3D12 texture", hr); return false; }
    texture = std::move(next);
    return true;
}

DXGI_FORMAT GuideFormat(DXGI_FORMAT format, bool depth) {
    if (depth) {
        switch (format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }
    switch (format) {
    case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R32G32B32A32_FLOAT: return format;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

ComPtr<ID3D11ShaderResourceView> GuideView(State& s, ID3D11Resource* source, bool depth,
                                          TwoRadeonNrDx11Rect& rect, ComPtr<ID3D11Texture2D>& copy) {
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(source->QueryInterface(IID_PPV_ARGS(&tex)))) return {};
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    const auto format = GuideFormat(desc.Format, depth);
    if (format == DXGI_FORMAT_UNKNOWN || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
        rect.x >= desc.Width || rect.y >= desc.Height) return {};
    rect.width = std::min(rect.width, desc.Width - rect.x);
    rect.height = std::min(rect.height, desc.Height - rect.y);
    if (!rect.width || !rect.height) return {};
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> view;
    if (SUCCEEDED(s.game->CreateShaderResourceView(tex.Get(), &srv, &view))) return view;

    // Mochizuki's DX11 path copies the game resource before evaluating the upscaler.
    // A shader-readable copy also covers depth buffers created with only D3D11_BIND_DEPTH_STENCIL.
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS; break;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: desc.Format = DXGI_FORMAT_R24G8_TYPELESS; break;
    case DXGI_FORMAT_R32_FLOAT: desc.Format = DXGI_FORMAT_R32_TYPELESS; break;
    case DXGI_FORMAT_R16_UNORM: desc.Format = DXGI_FORMAT_R16_TYPELESS; break;
    default: break;
    }
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC cached{};
    if (copy) copy->GetDesc(&cached);
    if (cached.Width != desc.Width || cached.Height != desc.Height || cached.Format != desc.Format || cached.MipLevels != desc.MipLevels) {
        ComPtr<ID3D11Texture2D> next;
        if (FAILED(s.game->CreateTexture2D(&desc, nullptr, &next))) return {};
        copy = std::move(next);
    }
    if (FAILED(s.game->CreateShaderResourceView(copy.Get(), &srv, &view))) return {};
    s.context->CopyResource(copy.Get(), tex.Get());
    return view;
}

uint64_t Signal(State& s) {
    const auto value = s.readyValue + 1;
    const auto hr = s.context->Signal(s.gameReady.Get(), value);
    if (FAILED(hr)) {
        s.failed = true;
        Log("signal game D3D11 context fence", hr);
        return 0;
    }
    return s.readyValue = value;
}

void Stop(State& s) {
    if (s.started) {
        s.worker.visible(FALSE);
        const auto result = s.worker.stop();
        if (FAILED(result)) { s.failed = true; Log("stop presentation", result); }
        s.started = false;
    }
    s.swapchain = nullptr;
    s.needsReset = true;
}
} // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    hostApi = api;
    hostPlugin = plugin;
#ifndef TWO_RADEON_NR_RESHADE
    InitializeASI();
#endif
    return true;
}

extern "C" __declspec(dllexport) uint64_t TwoRadeonNrDx11RecordGuides(const TwoRadeonNrDx11Guides* guides) {
#ifndef TWO_RADEON_NR_RESHADE
    if (dx11::externalGuide) return 0; // nested patched host: outer NGX evaluation owns this ticket
#endif
    if (!guides || guides->size < sizeof(*guides) || !guides->context || !guides->feature || !guides->motion || !guides->depth ||
        !guides->renderWidth || !guides->renderHeight || !guides->allocationWidth || !guides->allocationHeight) return 0;
    auto& s = CaptureState();
    std::lock_guard lock(s.mutex);
    if (s.failed || !s.enabled) return 0;
    const auto setup = Prepare(s, guides->context);
    if (FAILED(setup)) {
        if (!s.game) { s.failed = true; Log("initialize D3D11 capture", setup); }
        return 0;
    }

    const bool changed = guides->feature != s.feature;
    if (changed && s.feature) s.worker.forgetExtent(reinterpret_cast<void*>(s.feature));
    s.feature = guides->feature;
    TwoRadeonNrVulkanExtent extent{};
    if (FAILED(s.worker.applyExtent(reinterpret_cast<void*>(s.feature), guides->renderWidth, guides->renderHeight,
            guides->allocationWidth, guides->allocationHeight, changed, &extent)) || extent.allocationPending) return 0;
    UINT width{}, height{};
    if (FAILED(s.worker.netDims(extent.renderW, extent.renderH, &width, &height)) || !width || !height) return 0;
    const auto produced = s.ready->GetCompletedValue(), retired = s.retired->GetCompletedValue();
    if (produced == UINT64_MAX || retired == UINT64_MAX) return 0;
    auto it = std::find_if(s.slots.begin(), s.slots.end(), [&](const Slot& slot) {
        return (!slot.accepted || slot.capture < s.latest) && slot.ready <= produced && slot.retired <= retired;
    });
    if (it == s.slots.end()) return 0;
    auto& slot = *it;
    auto motion = guides->motionRect, depth = guides->depthRect;
    if (!Share(s, slot.motion, width, height, DXGI_FORMAT_R16G16_FLOAT, true) ||
        !Share(s, slot.depth, width, height, DXGI_FORMAT_R32_FLOAT, true)) return 0;

    ComPtr<ID3DDeviceContextState> previous;
#ifndef TWO_RADEON_NR_RESHADE
    nr::asi::hudcap::Own own;
    D11NoPredication unconditional(s.context.Get());
#endif
    s.context->SwapDeviceContextState(s.computeState.Get(), &previous);
    const auto motionView = GuideView(s, guides->motion, false, motion, slot.motionCopy);
    const auto depthView = GuideView(s, guides->depth, true, depth, slot.depthCopy);
    if (motionView && depthView) {
        const UINT constants[]{width, height, 0, 0, motion.x, motion.y, motion.width, motion.height,
                               depth.x, depth.y, depth.width, depth.height};
        ID3D11ShaderResourceView* views[]{motionView.Get(), depthView.Get()};
        ID3D11UnorderedAccessView* outputs[]{slot.motion.uav.Get(), slot.depth.uav.Get()};
        s.context->UpdateSubresource(s.constants.Get(), 0, nullptr, constants, 0, 0);
        s.context->CSSetConstantBuffers(0, 1, s.constants.GetAddressOf());
        s.context->CSSetShader(s.pack.Get(), nullptr, 0);
        s.context->CSSetShaderResources(0, 2, views);
        s.context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
        s.context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        ID3D11ShaderResourceView* emptyViews[2]{};
        ID3D11UnorderedAccessView* emptyOutputs[2]{};
        s.context->CSSetShaderResources(0, 2, emptyViews);
        s.context->CSSetUnorderedAccessViews(0, 2, emptyOutputs, nullptr);
    }
    s.context->SwapDeviceContextState(previous.Get(), nullptr);
    // A failed second view can still leave a first CopyResource on the context.
    slot.ready = Signal(s);
    slot.accepted = false;
    if (!slot.ready || !motionView || !depthView) {
        static bool logged = false;
        if (!logged) {
            Log(!motionView ? "read motion texture" : !depthView ? "read depth texture" : "signal packed guides", E_FAIL);
            logged = true;
        }
        return 0;
    }

    slot.capture = slot.ready;
    slot.input = {};
    slot.input.jitterX = guides->jitterX;
    slot.input.jitterY = guides->jitterY;
    const auto scale = [](float value) { return std::isfinite(value) && value != 0.0f ? value : 1.0f; };
    slot.input.mvScaleX = scale(guides->motionScaleX) * float(width) / float(motion.width);
    slot.input.mvScaleY = scale(guides->motionScaleY) * float(height) / float(motion.height);
    slot.input.flags = TWO_RADEON_NR_VK_FLAG_METADATA_VALID;
    if (guides->ngxFlags & (1u << 3)) slot.input.flags |= TWO_RADEON_NR_VK_FLAG_DEPTH_INVERTED;
    if (!(guides->ngxFlags & (1u << 1))) slot.input.flags |= TWO_RADEON_NR_VK_FLAG_MV_DISPLAY_RES;
    if (guides->ngxFlags & (1u << 6)) slot.input.flags |= TWO_RADEON_NR_VK_FLAG_AUTO_EXPOSURE;
    if (changed || guides->reset || s.netW != width || s.netH != height || extent.renderChanged) s.needsReset = true;
    s.netW = width;
    s.netH = height;
    s.latest = slot.capture;
    return slot.capture;
}

extern "C" __declspec(dllexport) void TwoRadeonNrDx11FinishGuides(uint64_t capture, bool success) {
    auto& s = CaptureState();
    std::lock_guard lock(s.mutex);
#ifndef TWO_RADEON_NR_RESHADE
    if (!capture) return;
#endif
    if (capture != s.latest) return;
    for (auto& slot : s.slots)
        if (slot.capture == capture) { slot.accepted = success; break; }
    if (!success) s.needsReset = true;
}

#ifndef TWO_RADEON_NR_RESHADE
static float TwoRadeonNrQueryWindowsSdrWhiteByDevice(const wchar_t* deviceName) {
    if (!deviceName || !deviceName[0]) return 0.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    UINT32 path_count = 0;
    while (result == ERROR_INSUFFICIENT_BUFFER) {
        UINT32 mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return 0.0f;
        paths.resize(path_count);
        modes.resize(mode_count);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
    }
    if (result != ERROR_SUCCESS) return 0.0f;
    for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, deviceName) != 0)
            continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) return 0.0f;
        const float nits = float(white.SDRWhiteLevel) / 1000.0f * 80.0f;
        return nits == 200.0f ? 203.0f : nits;
    }
    return 0.0f;
}
extern "C" __declspec(dllexport) void TwoRadeonNrDx11BeforePresent(IDXGISwapChain* swapchain, HWND window,
                                                                    DXGI_COLOR_SPACE_TYPE colorSpace, bool allowed) {
    if (dx11::hostBefore(swapchain)) dx11::before(swapchain, window, colorSpace, allowed);
}
void dx11::before(IDXGISwapChain* swapchain, HWND window, DXGI_COLOR_SPACE_TYPE colorSpace, bool allowed) {
#else
extern "C" __declspec(dllexport) void TwoRadeonNrDx11BeforePresent(IDXGISwapChain* swapchain, HWND window,
                                                                    DXGI_COLOR_SPACE_TYPE colorSpace, bool allowed) {
#endif
    auto& s = CaptureState();
    std::lock_guard lock(s.mutex);
    if (s.failed || !swapchain || !window) return;
#ifdef TWO_RADEON_NR_RESHADE
    if (!s.game) return;
#else
    nr::asi::hudcap::Own own;
#endif
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;
    ComPtr<ID3D11Device> device;
    backBuffer->GetDevice(&device);
#ifndef TWO_RADEON_NR_RESHADE
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    const auto sourceFormat = dx11::copyFormat(desc.Format);
    if (colorSpace == DXGI_COLOR_SPACE_CUSTOM)
        colorSpace = sourceFormat == DXGI_FORMAT_R16G16B16A16_FLOAT
            ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (s.game && device.Get() != static_cast<ID3D11Device*>(s.game.Get())) return;
    if (s.started && s.swapchain != swapchain && GetAncestor(window, GA_ROOT) != GetForegroundWindow()) return;
    if (desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1 ||
        !desc.Width || !desc.Height) {
        if (s.swapchain == swapchain) { Stop(s); nr::asi::hudcap::reset11(); s.latest = 0; }
        return;
    }
    const auto ticket = std::exchange(s.latest, uint64_t{});
    if (!s.game) {
        if (!allowed || GetForegroundWindow() != GetAncestor(window, GA_ROOT) || IsIconic(window)) return;
        ComPtr<ID3D11DeviceContext> immediate;
        device->GetImmediateContext(&immediate);
        if (!immediate) return;
        static ULONGLONG retryAt{};
        if (GetTickCount64() < retryAt) return;
        const HRESULT hr = Prepare(s, immediate.Get());
        if (FAILED(hr)) { retryAt = GetTickCount64() + 2000; Log("initialize guideless D3D11 capture", hr); return; }
    }
#endif
    if (device.Get() != static_cast<ID3D11Device*>(s.game.Get())) return;
    const HWND top = GetAncestor(window, GA_ROOT);
    const bool foreground = top && GetForegroundWindow() == top && !IsIconic(top);
#ifndef TWO_RADEON_NR_RESHADE
    const bool convert = dx11::packSdr(sourceFormat, colorSpace) ||
        (colorSpace==DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 && s.worker.alphaLimit &&
         sourceFormat==DXGI_FORMAT_B8G8R8A8_UNORM);
    const auto format = convert ? DXGI_FORMAT_R8G8B8A8_UNORM : sourceFormat;
    const int previousEnabled = s.enabled;
    if (s.worker.hotkeys) {
        int key{};
        BOOL busy{};
        s.worker.hotkeys(nullptr, &key, &busy);
        const bool down = key > 0 && (s.worker.keyDown ? s.worker.keyDown(key) != FALSE :
                                     (GetAsyncKeyState(key) & 0x8000) != 0);
        if (s.nrKey.poll(key,down,foreground && allowed,busy != FALSE)) {
            s.enabled = !s.enabled;
            Log(s.enabled ? "hotkey NR on" : "hotkey NR off", S_OK);
        }
    }
#endif
    s.worker.menu(top, foreground && allowed, &s.enabled);
#ifndef TWO_RADEON_NR_RESHADE
    if (previousEnabled != s.enabled) {
        s.needsReset = true;
        if (s.started && !s.enabled) s.worker.mode(FALSE,0,0);
    }
    if (s.enabled) s.panelDrawn = false;
#endif
    if (!allowed || !s.enabled || !foreground) {
        if (s.started) s.worker.visible(FALSE);
        s.needsReset = true;
        for (auto& slot : s.slots) slot.accepted = false;
#ifndef TWO_RADEON_NR_RESHADE
        nr::asi::hudcap::reset11();
        if (s.worker.hudSource) s.worker.hudSource(0);
        s.lastHudMode = -1;
        s.chain.reset();
        if (!s.enabled && foreground && allowed && s.worker.drawMenu) {
            D11NoPredication unconditional(s.context.Get());
            ComPtr<ID3DDeviceContextState> saved;
            s.context->SwapDeviceContextState(s.computeState.Get(),&saved);
            const HRESULT draw = s.worker.drawMenu(device.Get(),s.context.Get(),backBuffer.Get());
            s.context->SwapDeviceContextState(saved.Get(),nullptr);
            if (draw != S_FALSE && !s.panelDrawn) Log("NR off: native DX11 menu",draw);
            s.panelDrawn = draw != S_FALSE;
        }
#endif
        return;
    }

#ifdef TWO_RADEON_NR_RESHADE
    auto it = std::find_if(s.slots.begin(), s.slots.end(), [&](const Slot& slot) {
        return slot.accepted && slot.capture == s.latest;
    });
    if (it == s.slots.end()) {
        if (s.started) s.worker.visible(FALSE);
        s.needsReset = true;
        return;
    }
    auto& slot = *it;
    slot.accepted = false;

    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1) return;
    const auto format = desc.Format;
    constexpr bool convert = false;
#else
    const int hudMode = s.worker.hudMode ? s.worker.hudMode() : 0;
    auto it = dx11::consumeGuides(s.slots, ticket);
    const bool guided = it != s.slots.end();
    const auto hud = nr::asi::hudcap::d3d11_present(device.Get(), backBuffer.Get(), sourceFormat,
        desc.Width, desc.Height, hudMode == 2, guided, [](const char* msg) { Log(msg,S_OK); });
    ID3D12Resource* currentHud = nullptr;
    if (hud.broken) { static bool warned{}; if (!warned) { Log(hud.why.c_str(), E_FAIL); warned = true; } }
    if (!guided) {
        const auto produced = s.ready->GetCompletedValue(), retired = s.retired->GetCompletedValue();
        if (produced == UINT64_MAX || retired == UINT64_MAX) { Stop(s); return; }
        it = dx11::freeColorSlot(s.slots, produced, retired);
        UINT w{}, h{};
        if (it == s.slots.end() || FAILED(s.worker.netDims(desc.Width, desc.Height, &w, &h)) || !w || !h) {
            s.needsReset = true;
            return;
        }
        if (w != s.netW || h != s.netH) s.needsReset = true;
        s.netW = w;
        s.netH = h;
    }
    if (s.guided != guided) { s.guided = guided; s.needsReset = true; }
    auto& slot = *it;
#endif
    if (colorSpace == DXGI_COLOR_SPACE_CUSTOM) {
        colorSpace = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
            ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
    if (s.started && (s.swapchain != swapchain || s.window != top || s.width != desc.Width || s.height != desc.Height ||
                     s.format != format || s.colorSpace != colorSpace)) Stop(s);
#ifndef TWO_RADEON_NR_RESHADE
    if (!s.started && GetTickCount64() < s.retryStart) return;
    if (!s.started) {
        char msg[160];
        std::snprintf(msg,sizeof(msg),"start %ux%u source=%u shared=%u space=%d packSDR=%d guides=%d",
            desc.Width,desc.Height,unsigned(desc.Format),unsigned(format),int(colorSpace),int(convert),int(guided));
        Log(msg,S_OK);
        s.retryStart = GetTickCount64() + 3000;
    }
#endif
    if (s.failed || !Share(s, slot.color, desc.Width, desc.Height, format, convert)) return;
    if (!s.started) {
        const auto hr = s.worker.start(s.render.Get(), s.neural.Get(), slot.color.dx12.Get(), top, colorSpace);
        if (FAILED(hr)) { Log("start DX11 presentation", hr); return; }
#ifndef TWO_RADEON_NR_RESHADE
        s.retryStart = 0;
        Log("DX11 presentation started",hr);
#endif
        s.started = true;
        s.swapchain = swapchain;
        s.window = top;
        s.width = desc.Width;
        s.height = desc.Height;
        s.format = format;
#ifndef TWO_RADEON_NR_RESHADE
        s.whiteNits = 0;
        if (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
            colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(MonitorFromWindow(top, MONITOR_DEFAULTTONEAREST), &mi))
                s.whiteNits = TwoRadeonNrQueryWindowsSdrWhiteByDevice(mi.szDevice);
        }
#endif
        s.colorSpace = colorSpace;
    }
    if (FAILED(s.worker.mode(TRUE, s.netW, s.netH))) return;
    {
#ifndef TWO_RADEON_NR_RESHADE
        D11NoPredication unconditional(s.context.Get());
        const auto recordColor = [&](ID3D11Texture2D* src, Texture& dst) -> HRESULT {
            if (convert)
                return s.sdr.run(device.Get(),s.context.Get(),s.computeState.Get(),src,dst.uav.Get());
            s.context->CopyResource(dst.dx11.Get(),src);
            return S_OK;
        };
        const HRESULT hr = recordColor(backBuffer.Get(), slot.color);
        if (FAILED(hr)) {
            Log("convert SDR back buffer",hr);
            Stop(s);
            s.retryStart = GetTickCount64() + 3000;
            return;
        }
        // Both copies precede the same ready signal. The slot cannot be reused
        // until the worker retires both reads. A failed second copy is optional.
        ComPtr<ID3D11ShaderResourceView> direct;
        if (!convert && hud.ui && s.worker.alphaLimit && format==DXGI_FORMAT_R8G8B8A8_UNORM &&
            colorSpace==DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
            device->CreateShaderResourceView(slot.color.dx11.Get(),nullptr,&direct);
        const bool chain = hud.chain && (convert || direct) && (!hud.ui || s.worker.alphaLimit);
        if (!chain || s.needsReset) s.chain.reset();
        if (hudMode == 2 && (hud.result == nr::asi::hudcap::Result::kCaptured || chain) && hud.hudless &&
            GetTickCount64() >= s.retryHud) {
            if (Share(s,slot.hudless,desc.Width,desc.Height,format,convert || chain)) {
                const HRESULT packed = chain
                    ? s.chain.run(device.Get(),s.context.Get(),s.computeState.Get(),convert?s.sdr.inputView():direct.Get(),
                                  hud.hudless,slot.hudless.uav.Get(),hud.ui,hud.ui?s.worker.alphaLimit():25.f)
                    : recordColor(hud.hudless,slot.hudless);
                if (packed == S_OK) currentHud = slot.hudless.dx12.Get();
                else if (FAILED(packed)) {
                    Log("pack HUD-less frame",packed);
                    s.retryHud = GetTickCount64() + 2000;
                }
            } else s.retryHud = GetTickCount64() + 2000;
        }
#else
        s.context->CopyResource(slot.color.dx11.Get(), backBuffer.Get());
#endif
    }
    slot.ready = Signal(s);
    if (!slot.ready) return;
    s.context->Flush();

#ifdef TWO_RADEON_NR_RESHADE
    auto input = slot.input;
    input.color = slot.color.dx12.Get();
    input.mv = slot.motion.dx12.Get();
    input.depth = slot.depth.dx12.Get();
#else
    auto input = dx11::frameInput(guided, slot.input, slot.color.dx12.Get(), slot.motion.dx12.Get(),
                                  slot.depth.dx12.Get(), colorSpace, s.whiteNits);
    if(currentHud && hud.ui) input.flags |= TWO_RADEON_NR_VK_FLAG_HUD_ALPHA_MASK; // unified worker, mask in hudless.a
    const int source = dx11::attachHud(input,hudMode,currentHud,hud.chain);
#endif
    input.ready = s.ready.Get();
    input.readyValue = slot.ready;
    input.retired = s.retired.Get();
    input.retiredValue = s.retiredValue + 1;
    input.frame = ++s.frame;
    // The color space and Windows white level were set together by Worker::start.
    if (s.needsReset) input.flags |= TWO_RADEON_NR_VK_FLAG_RESET_HISTORY;
    if (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
        input.flags |= TWO_RADEON_NR_VK_FLAG_HDR | TWO_RADEON_NR_VK_FLAG_PQ;
    else if (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) input.flags |= TWO_RADEON_NR_VK_FLAG_HDR;
    s.worker.allowed(TRUE);
    s.worker.visible(TRUE);
    const auto result = s.worker.submit(&input);
    if (result == S_OK) {
#ifndef TWO_RADEON_NR_RESHADE
        if (s.worker.hudSource) s.worker.hudSource(source);
        const bool changed = s.lastHudMode != hudMode || s.needsReset;
        if (changed) {
            s.hudFrames = s.hudPairs = s.hudClean = 0;
            s.lastHudMode = hudMode;
        }
        ++s.hudFrames;
        s.hudPairs += input.hudless != nullptr;
        s.hudClean += hud.result == nr::asi::hudcap::Result::kClean;
        if (changed || (hudMode == 2 && ((currentHud && (s.hudPairs == 1 || (hud.ui && s.hudPairs == 8))) || s.hudFrames % 300 == 0))) {
            char msg[150];
            std::snprintf(msg,sizeof(msg),"HUD mode=%d src=%d guides=%d pair=%u/%u clean=%u %.61s",
                hudMode,source,int(guided),s.hudPairs,s.hudFrames,s.hudClean,hud.why.c_str());
            Log(msg,result);
            if (hudMode==2) {
                std::snprintf(msg,sizeof(msg),"HUD chain writes=%u inputs=%u slot=%d overlays=%u candidate=%d alpha=%d lowOrMatch=%u highOrDiff=%u gate=%u",
                    hud.backWrites,hud.inputs,hud.inputSlot,hud.transitions,int(hud.chain),int(hud.ui!=nullptr),s.chain.match,s.chain.different,s.chain.mode);
                Log(msg,result);
            }
        }
        if (s.needsReset) Log(guided ? "DX11 submitted with guides" : "DX11 submitted without guides",result);
#endif
        slot.retired = ++s.retiredValue;
        s.needsReset = false;
    } else if (FAILED(result)) {
        Log("submit DX11 frame", result);
        Stop(s);
    }
}

extern "C" __declspec(dllexport) void TwoRadeonNrDx11PresentResult(IDXGISwapChain* swapchain, HRESULT result) {
#ifndef TWO_RADEON_NR_RESHADE
    if (dx11::hostAfter(swapchain)) dx11::after(swapchain, result);
}
void dx11::after(IDXGISwapChain* swapchain, HRESULT result) {
#endif
    auto& s = CaptureState();
    std::lock_guard lock(s.mutex);
    if (!s.started || s.swapchain != swapchain) return;
    if (result == S_OK) {
        s.worker.poll();
        s.worker.postPresent();
    } else {
        s.worker.visible(FALSE);
        s.needsReset = true;
    }
}

extern "C" __declspec(dllexport) void TwoRadeonNrDx11ReleaseSwapchain(IDXGISwapChain* swapchain) {
    auto& s = CaptureState();
    std::lock_guard lock(s.mutex);
    if (s.swapchain == swapchain) {
#ifndef TWO_RADEON_NR_RESHADE
        nr::asi::hudcap::reset11();
        s.latest = 0;
        for (auto& slot : s.slots) slot.accepted = false;
#endif
        Stop(s);
    }
}
