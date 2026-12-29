#pragma once
#include "dx11_hudcap.h"
#include <dxgi1_6.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace dx11 {
inline DXGI_FORMAT copyFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return writable(format);
    }
}
// The worker accepts only RGBA8/BGRA8 for SDR. Keep PQ and scRGB at native precision.
inline bool packSdr(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE space) {
    return space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        (format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
         format == DXGI_FORMAT_R16G16B16A16_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM);
}
class SdrPack {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
public:
    ID3D11ShaderResourceView* inputView() const { return view.Get(); }
    HRESULT run(ID3D11Device* device, ID3D11DeviceContext1* ctx, ID3DDeviceContextState* scratch,
                ID3D11Texture2D* source, ID3D11UnorderedAccessView* output) {
        using Microsoft::WRL::ComPtr;
        if (!scratch || !output) return E_INVALIDARG;
        if (!shader) {
            static constexpr char code[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<unorm float4> dst : register(u0);
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID) {
    uint w,h; src.GetDimensions(w,h);
    if (id.x<w && id.y<h) dst[id.xy]=saturate(src.Load(int3(id.xy,0)));
})";
            ComPtr<ID3DBlob> blob;
            HRESULT hr = D3DCompile(code,sizeof(code)-1,"dx11_sdr",nullptr,nullptr,"main","cs_5_0",
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,nullptr);
            if (FAILED(hr)) return hr;
            hr = device->CreateComputeShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,&shader);
            if (FAILED(hr)) return hr;
        }
        D3D11_TEXTURE2D_DESC desc{}, old{};
        source->GetDesc(&desc);
        desc.Format = copyFormat(desc.Format);
        if (copy) copy->GetDesc(&old);
        if (old.Width != desc.Width || old.Height != desc.Height || old.Format != desc.Format) {
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.CPUAccessFlags = desc.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> next;
            ComPtr<ID3D11ShaderResourceView> srv;
            HRESULT hr = device->CreateTexture2D(&desc,nullptr,&next);
            if (FAILED(hr)) return hr;
            hr = device->CreateShaderResourceView(next.Get(),nullptr,&srv);
            if (FAILED(hr)) return hr;
            copy = next;
            view = srv;
        }
        ComPtr<ID3DDeviceContextState> previous;
        ctx->SwapDeviceContextState(scratch,&previous);
        ctx->CopyResource(copy.Get(),source);
        ctx->CSSetShader(shader.Get(),nullptr,0);
        ctx->CSSetShaderResources(0,1,view.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(0,1,&output,nullptr);
        ctx->Dispatch((desc.Width+7)/8,(desc.Height+7)/8,1);
        ID3D11ShaderResourceView* empty{};
        ctx->CSSetShaderResources(0,1,&empty);
        output = nullptr;
        ctx->CSSetUnorderedAccessViews(0,1,&output,nullptr);
        ctx->SwapDeviceContextState(previous.Get(),nullptr);
        return S_OK;
    }
};
}
