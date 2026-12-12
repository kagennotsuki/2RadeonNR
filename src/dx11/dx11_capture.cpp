#include "dx11_capture.h"
#include "../vulkan/vulkan_b_worker.h"
#include "optiscaler_plugin.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "../nr_backend_config.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>

using Microsoft::WRL::ComPtr;

#ifdef TWO_RADEON_NR_RESHADE
void TwoRadeonNrDx11LogToReShade(const char* message, bool warning);
#endif

namespace {
const OptiPluginApi* hostApi{};
OptiPlugin* hostPlugin{};

void Log(const char* operation, HRESULT hr) {
    char message[180];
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
    bool started{}, needsReset{true}, failed{};
};

State& CaptureState() {
    static auto* state = new State;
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
    ComPtr<IDXGIAdapter1> other;
    unsigned bestRank = 0;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || SameLuid(desc.AdapterLuid, gameDesc.AdapterLuid) ||
            !NrBackend::matches(NrBackend::current(),desc.VendorId,gameDesc.AdapterLuid,desc.AdapterLuid) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        const unsigned rank = NrBackend::nvidia() ? 1u : desc.DeviceId == 0x7550 ? 3u : (desc.DeviceId & 0xff00) == 0x7500 ? 2u : 1u;
        if (rank > bestRank) { bestRank = rank; other = std::move(adapter); }
    }
    if (!other) return DXGI_ERROR_NOT_FOUND;
    ComPtr<ID3D12Device> render, neural;
    HRESULT hr = D3D12CreateDevice(parent.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&render));
    if (SUCCEEDED(hr)) hr = D3D12CreateDevice(other.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&neural));
    if (FAILED(hr)) return hr;
    // ReShade 6.7+ exposes its native device through IID_UnwrappedObject. The worker owns these queues.
    constexpr GUID unwrapped = {0x7f2c9a11, 0x3b4e, 0x4d6a, {0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42}};
    const auto useNativeDevice = [&](ComPtr<ID3D12Device>& device) {
        ComPtr<ID3D12Device> native;
        if (SUCCEEDED(device->QueryInterface(unwrapped, reinterpret_cast<void**>(native.GetAddressOf()))))
            device = std::move(native);
    };
    useNativeDevice(render);
    useNativeDevice(neural);
    if (!SameLuid(render->GetAdapterLuid(), gameDesc.AdapterLuid) || SameLuid(render->GetAdapterLuid(), neural->GetAdapterLuid()))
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
        if (old.Width == width && old.Height == height && old.Format == format) return true;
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
    return true;
}

extern "C" __declspec(dllexport) uint64_t TwoRadeonNrDx11RecordGuides(const TwoRadeonNrDx11Guides* guides) {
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
    if (capture != s.latest) return;
    for (auto& slot : s.slots)
        if (slot.capture == capture) { slot.accepted = success; break; }
    if (!success) s.needsReset = true;
}

extern "C" __declspec(dllexport) void TwoRadeonNrDx11BeforePresent(IDXGISwapChain* swapchain, HWND window,
                                                                    DXGI_COLOR_SPACE_TYPE colorSpace, bool allowed) {
    auto& s = CaptureState();
    std::lock_guard lock(s.mutex);
    if (!s.game || s.failed || !swapchain || !window) return;
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;
    ComPtr<ID3D11Device> device;
    backBuffer->GetDevice(&device);
    if (device.Get() != static_cast<ID3D11Device*>(s.game.Get())) return;
    const HWND top = GetAncestor(window, GA_ROOT);
    const bool foreground = top && GetForegroundWindow() == top && !IsIconic(top);
    s.worker.menu(top, foreground && allowed, &s.enabled);
    if (!allowed || !s.enabled || !foreground) {
        if (s.started) s.worker.visible(FALSE);
        s.needsReset = true;
        for (auto& slot : s.slots) slot.accepted = false;
        return;
    }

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
    if (colorSpace == DXGI_COLOR_SPACE_CUSTOM) {
        colorSpace = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
            ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
    if (s.started && (s.swapchain != swapchain || s.window != top || s.width != desc.Width || s.height != desc.Height ||
                     s.format != desc.Format || s.colorSpace != colorSpace)) Stop(s);
    if (s.failed || !Share(s, slot.color, desc.Width, desc.Height, desc.Format, false)) return;
    if (!s.started) {
        const auto hr = s.worker.start(s.render.Get(), s.neural.Get(), slot.color.dx12.Get(), top, colorSpace);
        if (FAILED(hr)) { Log("start DX11 presentation", hr); return; }
        s.started = true;
        s.swapchain = swapchain;
        s.window = top;
        s.width = desc.Width;
        s.height = desc.Height;
        s.format = desc.Format;
        s.colorSpace = colorSpace;
    }
    if (FAILED(s.worker.mode(TRUE, s.netW, s.netH))) return;
    s.context->CopyResource(slot.color.dx11.Get(), backBuffer.Get());
    slot.ready = Signal(s);
    if (!slot.ready) return;
    s.context->Flush();

    auto input = slot.input;
    input.color = slot.color.dx12.Get();
    input.mv = slot.motion.dx12.Get();
    input.depth = slot.depth.dx12.Get();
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
        slot.retired = ++s.retiredValue;
        s.needsReset = false;
    } else if (FAILED(result)) {
        Log("submit DX11 frame", result);
        Stop(s);
    }
}

extern "C" __declspec(dllexport) void TwoRadeonNrDx11PresentResult(IDXGISwapChain* swapchain, HRESULT result) {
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
    if (s.swapchain == swapchain) Stop(s);
}
