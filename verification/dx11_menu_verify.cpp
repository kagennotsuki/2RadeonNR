// Isolated software-device test. No keyboard injection or live game required.
#include "../src/dx11/dx11_worker.cpp"
int main() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,
        D3D11_SDK_VERSION,&dev,nullptr,&ctx))) return 1;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=1280; desc.Height=720; desc.ArraySize=desc.MipLevels=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
    desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> back, read;
    if (FAILED(dev->CreateTexture2D(&desc,nullptr,&back))) return 2;
    desc.BindFlags=0; desc.Usage=D3D11_USAGE_STAGING; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&desc,nullptr,&read))) return 3;
    ComPtr<ID3D11RenderTargetView> rt;
    if (FAILED(dev->CreateRenderTargetView(back.Get(),nullptr,&rt))) return 4;
    float black[4]{};
    ctx->ClearRenderTargetView(rt.Get(),black);
    auto draw = [&] { return TwoRadeonNrDx11DrawMenu(dev.Get(),ctx.Get(),back.Get()); };
    g_nrOn=false;
    g_vkMenuNrOn=false;
    g_menuOpen=false;
    if (draw()!=S_FALSE) return 5;
    g_menuOpen=true;
    if (draw()!=S_OK || draw()!=S_OK) return 6;
    ctx->CopyResource(read.Get(),back.Get());
    D3D11_MAPPED_SUBRESOURCE data{};
    if (FAILED(ctx->Map(read.Get(),0,D3D11_MAP_READ,0,&data))) return 7;
    unsigned pixels=0;
    for (unsigned y=0;y<desc.Height;++y) {
        auto row=reinterpret_cast<const UINT*>(static_cast<const BYTE*>(data.pData)+y*data.RowPitch);
        for (unsigned x=0;x<desc.Width;++x) if (row[x]&0x3fffffff) ++pixels;
    }
    ctx->Unmap(read.Get(),0);
    g_menuOpen=false;
    printf("DX11 NR off, SDR10 panel: %u colored pixels\n",pixels);
    return pixels>10000 && draw()==S_FALSE && !g_nrOn ? 0 : 8;
}
