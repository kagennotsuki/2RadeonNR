// Run from out/dx11-provider with build_dx11_provider.ps1 -Verify.
#include "../src/dx11/dx11_hudcap.h"
#include "../src/dx11/dx11_dxgi_hook.h"
#include "../src/dx11/dx11_capture.h"
#include "../src/nr_hud_capture.h"
#include <wrl/client.h>
#include <cstdio>
#include "../src/dx11/dx11_route.h"
#include "../src/dx11/dx11_color.h"
#include "../src/dx11/dx11_chain.h"
#include "../src/dx11/dx11_input_probe.h"
#include <array>
using Microsoft::WRL::ComPtr;
static int begins, ends, releases, checks;
static DXGI_COLOR_SPACE_TYPE seen;
void dx11::before(IDXGISwapChain*, HWND, DXGI_COLOR_SPACE_TYPE space, bool) { ++begins; seen = space; }
void dx11::after(IDXGISwapChain*, HRESULT) { ++ends; }
extern "C" uint64_t TwoRadeonNrDx11RecordGuides(const TwoRadeonNrDx11Guides*) { return 0; }
extern "C" void TwoRadeonNrDx11FinishGuides(uint64_t, bool) {}
extern "C" void TwoRadeonNrDx11BeforePresent(IDXGISwapChain*, HWND, DXGI_COLOR_SPACE_TYPE, bool) {}
extern "C" void TwoRadeonNrDx11PresentResult(IDXGISwapChain*, HRESULT) {}
extern "C" void TwoRadeonNrDx11ReleaseSwapchain(IDXGISwapChain*) { ++releases; }
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } ++checks; } while(0)
int main() {
    using namespace nr::hudcap;
    using namespace nr::asi::hudcap;
    {
        AlphaBinding lock{},pair{2,94,65,24,28};
        ProbeWindow window{};
        lock.observe(pair); lock.observe(pair);
        CHECK(!lock.locked());
        lock.observe(pair);
        CHECK(lock.locked());
        for(int i=0;i<8;++i) CHECK(window.retry(i%2?S_FALSE:DXGI_ERROR_WAS_STILL_DRAWING));
        CHECK(!window.retry(DXGI_ERROR_WAS_STILL_DRAWING) && lock.locked());
        CHECK(!window.retry(E_FAIL));
        window.lastGood=100;
        CHECK(!window.expired(279) && window.expired(280));
        lock.observe({}); lock.observe({});
        CHECK(lock.locked() && lock.misses==2);
        lock.observe(pair);
        CHECK(lock.locked() && !lock.misses);
        lock.observe({}); lock.observe({}); lock.observe({});
        CHECK(!lock.locked() && !lock.hits);
        lock.observe(pair); lock.observe(pair); lock.observe(pair);
        ++pair.ui;
        lock.observe(pair);
        CHECK(!lock.locked() && lock.hits==1);
    }
    CHECK(writable(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(writable(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) == DXGI_FORMAT_B8G8R8A8_UNORM);
    CHECK(writable(DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_R16G16B16A16_FLOAT);
    Draw draw{};
    draw.vp[2] = 640; draw.vp[3] = 360; draw.vertices = 3;
    CHECK(draw_kind(draw,640,360) == kScene);
    draw.blend = 1;
    CHECK(draw_kind(draw,640,360) == kOverlay);
    draw.dsv = true;
    CHECK(draw_kind(draw,640,360) == kScene);
    std::string why;
    std::vector<Rec> recs{{kScene,1},{kCopy,1,2},{kOverlay,1}};
    CHECK(verdict(recs,1,false,2,why) == Verdict::kCaptured);
    CHECK(verdict(recs,1,false,3,why) == Verdict::kMissed);
    CHECK(verdict(recs,1,true,2,why) == Verdict::kMissed);
    recs.push_back({kLost,1});
    CHECK(verdict(recs,1,false,2,why) == Verdict::kMissed);

    struct Slot { bool accepted; uint64_t capture, ready, retired; };
    std::array<Slot,2> slots{{{true,4,10,2},{true,5,6,9}}};
    CHECK(dx11::consumeGuides(slots,5) == slots.begin()+1);
    CHECK(dx11::consumeGuides(slots,5) == slots.end());
    CHECK(dx11::consumeGuides(slots,4) == slots.end());
    CHECK(dx11::freeColorSlot(slots,9,8) == slots.end());
    CHECK(dx11::freeColorSlot(slots,10,8) == slots.begin());
    CHECK(dx11::freeColorSlot(slots,9,9) == slots.begin()+1);
    CHECK(dx11::freeColorSlot(slots,UINT64_MAX,9) == slots.end());
    TwoRadeonNrVulkanBInput prior{};
    prior.flags = TWO_RADEON_NR_VK_FLAG_METADATA_VALID;
    prior.jitterX = .75f;
    auto* resource = reinterpret_cast<ID3D12Resource*>(&prior);
    auto route = [&](bool guided) { return dx11::frameInput(guided,prior,resource,resource,resource,
        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,203.f); };
    auto bare = route(false);
    CHECK(bare.color == resource && !bare.mv && !bare.depth && !bare.flags && !bare.jitterX);
    CHECK(bare.size == sizeof(bare) && bare.windowsWhiteNits == 203.f && bare.colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    auto full = route(true);
    CHECK(full.mv == resource && full.depth == resource && full.flags == prior.flags && full.jitterX == prior.jitterX);
    CHECK(!route(false).mv && !route(false).flags);

    prior.hudless = resource;
    for (bool guided : {false,true}) {
        auto input = route(guided);
        CHECK(!input.hudless);
        CHECK(dx11::attachHud(input,2,resource)==2 && input.hudless==resource);
        CHECK(dx11::attachHud(input,2,nullptr)==4 && !input.hudless);
        CHECK(dx11::attachHud(input,1,resource)==4 && !input.hudless);
        CHECK(dx11::attachHud(input,0,resource)==0 && !input.hudless);
        CHECK(input.color==resource && (input.mv!=nullptr)==guided);
    }

    dx11::NrKeyEdge key;
    CHECK(!key.poll(VK_F10,false,true,false));
    CHECK(key.poll(VK_F10,true,true,false));
    CHECK(!key.poll(VK_F10,true,true,false));
    CHECK(!key.poll(VK_DIVIDE,true,true,true));
    CHECK(!key.poll(VK_DIVIDE,true,true,false));
    CHECK(!key.poll(VK_DIVIDE,false,true,false));
    CHECK(!key.poll(VK_DIVIDE,true,false,false));
    CHECK(!key.poll(VK_DIVIDE,true,true,false));
    CHECK(!key.poll(VK_DIVIDE,false,true,false));
    CHECK(key.poll(VK_DIVIDE,true,true,false));
    CHECK(!key.poll(VK_F9,true,true,false));
    InitializeASI();
    InitializeASI();
    HWND window = CreateWindowW(L"STATIC",L"DX11 capture test",WS_POPUP,0,0,640,360,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    CHECK(window);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferDesc.Width=640; sd.BufferDesc.Height=360; sd.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count=1; sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount=2;
    sd.OutputWindow=window; sd.Windowed=TRUE; sd.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain> sc;
    CHECK(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,
        D3D11_SDK_VERSION,&sd,&sc,&device,nullptr,&ctx)));
    sc->Present(0,DXGI_PRESENT_TEST);
    CHECK(!begins && !ends);
    sc->Present(0,0);
    CHECK(begins == 1 && ends == 1);
    ComPtr<IDXGISwapChain3> sc3;
    CHECK(SUCCEEDED(sc.As(&sc3)));
    CHECK(SUCCEEDED(sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)));
    DXGI_PRESENT_PARAMETERS params{};
    sc3->Present1(0,0,&params);
    CHECK(begins == 2 && ends == 2 && seen == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    CHECK(dx11::hostBefore(sc.Get()));
    sc->Present(0,0);
    CHECK(dx11::hostAfter(sc.Get()) && begins == 2 && ends == 2);
    CHECK(SUCCEEDED(sc->ResizeBuffers(2,640,360,sd.BufferDesc.Format,0)) && releases == 1);
    ComPtr<ID3D11Texture2D> back;
    CHECK(SUCCEEDED(sc->GetBuffer(0,IID_PPV_ARGS(&back))));
    ComPtr<ID3D11RenderTargetView> view;
    CHECK(SUCCEEDED(device->CreateRenderTargetView(back.Get(),nullptr,&view)));
    auto frame = [&](bool arm=true) { return d3d11_present(device.Get(),back.Get(),sd.BufferDesc.Format,640,360,arm); };
    auto first=frame();
    if (first.broken) printf("%s\n",first.why.c_str());
    CHECK(!first.broken && first.result == Result::kMissed);
    const float red[]{1,0,0,1};
    auto scene=[&]() { ctx->ClearRenderTargetView(view.Get(),red); };
    auto overlay=[&]() {
        const D3D11_BOX box{0,0,0,1,1,1};
        UINT green=0xff00ff00;
        ctx->UpdateSubresource(back.Get(),0,&box,&green,4,4);
    };
    scene();
    CHECK(frame().result == Result::kClean);
    scene(); overlay();
    auto captured=frame();
    CHECK(captured.result == Result::kCaptured && captured.hudless);
    D3D11_TEXTURE2D_DESC td{};
    captured.hudless->GetDesc(&td);
    td.Usage=D3D11_USAGE_STAGING; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ; td.BindFlags=0;
    ComPtr<ID3D11Texture2D> stage;
    CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&stage)));
    auto pixel=[&](ID3D11Texture2D* image) -> UINT {
        ctx->CopyResource(stage.Get(),image);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(stage.Get(),0,D3D11_MAP_READ,0,&map))) return 0;
        UINT value=*static_cast<UINT*>(map.pData);
        ctx->Unmap(stage.Get(),0);
        return value;
    };
    CHECK(pixel(captured.hudless)==0xff0000ff && pixel(back.Get())==0xff00ff00);
    CHECK(frame().result == Result::kMissed);
    CHECK(dx11::packSdr(DXGI_FORMAT_R10G10B10A2_UNORM,DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    CHECK(!dx11::packSdr(DXGI_FORMAT_R10G10B10A2_UNORM,DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    CHECK(!dx11::packSdr(DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
    CHECK(!dx11::packSdr(DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    ComPtr<ID3D11Device1> dev1;
    ComPtr<ID3D11DeviceContext1> ctx1;
    CHECK(SUCCEEDED(device.As(&dev1)) && SUCCEEDED(ctx.As(&ctx1)));
    ComPtr<ID3DDeviceContextState> scratch;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    CHECK(SUCCEEDED(dev1->CreateDeviceContextState(0,&level,1,D3D11_SDK_VERSION,__uuidof(ID3D11Device),nullptr,&scratch)));
    ComPtr<ID3D11Texture2D> rgba;
    ComPtr<ID3D11UnorderedAccessView> uav;
    td.Usage=D3D11_USAGE_DEFAULT;
    td.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
    td.CPUAccessFlags=0;
    CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&rgba)));
    CHECK(SUCCEEDED(device->CreateUnorderedAccessView(rgba.Get(),nullptr,&uav)));
    dx11::SdrPack pack;
    for (auto fmt : {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8X8_UNORM}) {
        ComPtr<ID3D11Texture2D> src;
        ComPtr<ID3D11RenderTargetView> rtv;
        td.BindFlags=D3D11_BIND_RENDER_TARGET;
        td.Format=fmt;
        CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&src)));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(src.Get(),nullptr,&rtv)));
        const float value[]{1.f,0.5f,0.f,1.f};
        ctx->ClearRenderTargetView(rtv.Get(),value);
        CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),src.Get(),uav.Get())));
        CHECK(pixel(rgba.Get())==0xff0080ff);
    }
    D3D11_QUERY_DESC query{D3D11_QUERY_OCCLUSION_PREDICATE,0};
    ComPtr<ID3D11Predicate> pred, saved;
    CHECK(SUCCEEDED(device->CreatePredicate(&query,&pred)));
    ctx->Begin(pred.Get()); ctx->End(pred.Get());
    ctx->SetPredication(pred.Get(),TRUE);
    BOOL val{};
    { D11NoPredication guard(ctx.Get()); ctx->GetPredication(&saved,&val); CHECK(!saved); }
    ctx->GetPredication(&saved,&val);
    CHECK(saved.Get()==pred.Get() && val);
    ctx->SetPredication(nullptr,FALSE);
    ComPtr<ID3D11DeviceContext> deferred;
    ComPtr<ID3D11CommandList> list;
    CHECK(SUCCEEDED(device->CreateDeferredContext(0,&deferred)));
    deferred->ClearRenderTargetView(view.Get(),red);
    CHECK(SUCCEEDED(deferred->FinishCommandList(FALSE,&list)));
    scene(); overlay(); ctx->ExecuteCommandList(list.Get(),FALSE);
    CHECK(frame().result == Result::kMissed);
    scene(); overlay(); scene(); overlay();
    CHECK(frame().result == Result::kMissed);
    scene(); overlay(); scene(); overlay();
    CHECK(frame().result == Result::kCaptured);
    CHECK(frame(false).result == Result::kOff);
    CHECK(frame().result == Result::kMissed);
    reset11();
    // BG3 SDR: capture a scene before a green HUD pixel, then convert BOTH
    // images in order on the same context using one shared packer.
    ComPtr<ID3D11Texture2D> clean, game;
    ComPtr<ID3D11UnorderedAccessView> cleanOut;
    ComPtr<ID3D11RenderTargetView> gameView;
    td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
    CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&clean)));
    CHECK(SUCCEEDED(device->CreateUnorderedAccessView(clean.Get(),nullptr,&cleanOut)));
    td.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
    td.BindFlags=D3D11_BIND_RENDER_TARGET;
    CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&game)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(game.Get(),nullptr,&gameView)));
    static std::vector<std::string> trace;
    auto capture10=[&] { return d3d11_present(device.Get(),game.Get(),td.Format,640,360,true,false,
        [](const char* line) { trace.emplace_back(line); }); };
    CHECK(!capture10().hudless);
    ctx->ClearRenderTargetView(gameView.Get(),red);
    const D3D11_BOX marker{0,0,0,1,1,1};
    const UINT green10=(3u<<30)|(1023u<<10);
    ctx->UpdateSubresource(game.Get(),0,&marker,&green10,4,4);
    auto pair=capture10();
    CHECK(pair.result==Result::kCaptured && pair.hudless);
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),game.Get(),uav.Get())));
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),pair.hudless,cleanOut.Get())));
    CHECK(pixel(rgba.Get())==0xff00ff00);
    CHECK(pixel(clean.Get())==0xff0000ff);
    CHECK(!capture10().hudless);
    // The HUD is drawn on a different texture and the last write is a full copy.
    ComPtr<ID3D11Texture2D> intermediate;
    ComPtr<ID3D11RenderTargetView> intermediateView;
    td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&intermediate)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(intermediate.Get(),nullptr,&intermediateView)));
    ctx->ClearRenderTargetView(intermediateView.Get(),red);
    ctx->OMSetRenderTargets(1,intermediateView.GetAddressOf(),nullptr);
    const D3D11_BOX region{0,0,0,128,64,1};
    std::vector<UINT> patch(128*64,green10);
    ctx->UpdateSubresource(intermediate.Get(),0,&region,patch.data(),128*4,0);
    ctx->OMSetRenderTargets(0,nullptr,nullptr);
    ctx->CopyResource(game.Get(),intermediate.Get());
    auto linked=capture10();
    CHECK(linked.chain && linked.hudless && linked.transitions==1 && linked.inputs==1);
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),game.Get(),uav.Get())));
    dx11::ChainGate gate;
    auto validate=[&]() { return gate.run(device.Get(),ctx1.Get(),scratch.Get(),pack.inputView(),linked.hudless,cleanOut.Get()); };
    for (int i=0;i<7;++i) {
        CHECK(validate()==(i<6 ? S_FALSE : S_OK));
        CHECK(pixel(rgba.Get())==0xff00ff00);
    }
    CHECK(pixel(clean.Get())==0xff0000ff && gate.match>3072 && gate.different>3);
    CHECK(dx11::attachHud(full,2,resource,true)==3 && full.hudless==resource);
    const float blue[]{0,0,1,1};
    ctx->ClearRenderTargetView(gameView.Get(),blue);
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),game.Get(),uav.Get())));
    CHECK(validate()==S_OK && pixel(clean.Get())==0xffff0000);
    for(int i=0;i<4;++i) { validate(); pixel(clean.Get()); }
    CHECK(gate.mode==0 && validate()==S_FALSE);
    CHECK(!capture10().hudless);
    // Actual fullscreen triangle sampling a nonzero texture slot.
    const char shader[]=R"(
Texture2D<float4> tex : register(t3);
float4 vs(uint v:SV_VertexID):SV_Position {
    return float4(v==1?3:-1,v==2?-3:1,0,1);
}
float4 ps(float4 p:SV_Position):SV_Target { return tex.Load(int3(p.xy,0)); }
)";
    ComPtr<ID3DBlob> vsCode,psCode;
    CHECK(SUCCEEDED(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"vs","vs_5_0",0,0,&vsCode,nullptr)));
    CHECK(SUCCEEDED(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,&psCode,nullptr)));
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ShaderResourceView> inputView;
    CHECK(SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(),vsCode->GetBufferSize(),nullptr,&vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(),psCode->GetBufferSize(),nullptr,&ps)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(intermediate.Get(),nullptr,&inputView)));
    D3D11_VIEWPORT viewport{0,0,640,360,0,1};
    ctx->RSSetViewports(1,&viewport);
    ctx->VSSetShader(vs.Get(),nullptr,0);
    ctx->PSSetShader(ps.Get(),nullptr,0);
    reset11();
    trace.clear();
    CHECK(!capture10().hudless);
    // Pass one sees blue. Reusing the same texture for red+green must not
    // retroactively change its sampled colors at Present.
    ctx->ClearRenderTargetView(intermediateView.Get(),blue);
    ctx->OMSetRenderTargets(1,gameView.GetAddressOf(),nullptr);
    ctx->RSSetViewports(1,&viewport);
    ctx->PSSetShaderResources(3,1,inputView.GetAddressOf());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->Draw(3,0);
    ID3D11ShaderResourceView* unbind=nullptr;
    ctx->PSSetShaderResources(3,1,&unbind);
    ctx->OMSetRenderTargets(1,intermediateView.GetAddressOf(),nullptr);
    ctx->ClearRenderTargetView(intermediateView.Get(),red);
    ctx->UpdateSubresource(intermediate.Get(),0,&region,patch.data(),128*4,0);
    ctx->OMSetRenderTargets(1,gameView.GetAddressOf(),nullptr);
    ctx->RSSetViewports(1,&viewport);
    ctx->PSSetShaderResources(3,1,inputView.GetAddressOf());
    ctx->PSSetShaderResources(57,1,inputView.GetAddressOf());
    ctx->PSSetShaderResources(127,1,inputView.GetAddressOf());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->Draw(3,0);
    auto drawn=capture10();
    CHECK(drawn.chain && drawn.hudless && drawn.inputSlot==3 && drawn.inputs==2);
    ctx->ClearState();
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),game.Get(),uav.Get())));
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),drawn.hudless,cleanOut.Get())));
    CHECK(pixel(rgba.Get())==0xff00ff00 && pixel(clean.Get())==0xff0000ff);
    capture10();
    for (const auto& line:trace) printf("%s\n",line.c_str());
    CHECK(std::any_of(trace.begin(),trace.end(),[](const auto& line) {
        return line.find("pass=1 t=3 raw=0/4096/")!=std::string::npos;
    }));
    CHECK(std::any_of(trace.begin(),trace.end(),[](const auto& line) {
        return line.find("writes=2 lastPass=2 bound=4")!=std::string::npos;
    }));
    for (int slot : {3,57,127}) {
        auto expected = std::string("pass=2 t=")+std::to_string(slot)+" raw=4096/0/0.0000";
        CHECK(std::any_of(trace.begin(),trace.end(),[&](const auto& line) { return line.find(expected)!=std::string::npos; }));
    }
    reset11();
    // Independent UI and scene use high slots. The same resources
    // are rebound, so stale learned slots must never produce a valid mask.
    const char blend[]=R"(
Texture2D<float4> world : register(t91);
Texture2D<float4> maskPixels : register(t23);
float4 ps(float4 p:SV_Position):SV_Target {
    float4 ui=maskPixels.Load(int3(p.xy,0));
    return float4(lerp(world.Load(int3(p.xy,0)).rgb+.04,ui.rgb,ui.a),1);
})";
    CHECK(SUCCEEDED(D3DCompile(blend,sizeof(blend)-1,nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,psCode.ReleaseAndGetAddressOf(),nullptr)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(),psCode->GetBufferSize(),nullptr,ps.ReleaseAndGetAddressOf())));
    auto maskDesc=td; maskDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    maskDesc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> layer;
    ComPtr<ID3D11ShaderResourceView> layerView;
    CHECK(SUCCEEDED(device->CreateTexture2D(&maskDesc,nullptr,&layer)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(layer.Get(),nullptr,&layerView)));
    std::vector<UINT> world(640*360),maskPixels(world.size());
    for(unsigned i=0;i<world.size();++i) {
        world[i]=0xc0000000u|((i%640)<<10);
        maskPixels[i]=i%640<80 ? 0x800000ff : 0;
    }
    ctx->UpdateSubresource(intermediate.Get(),0,nullptr,world.data(),640*4,0);
    ctx->UpdateSubresource(layer.Get(),0,nullptr,maskPixels.data(),640*4,0);
    capture10();
    ctx->OMSetRenderTargets(1,gameView.GetAddressOf(),nullptr);
    ctx->RSSetViewports(1,&viewport);
    ctx->VSSetShader(vs.Get(),nullptr,0);
    ctx->PSSetShader(ps.Get(),nullptr,0);
    ctx->PSSetShaderResources(91,1,inputView.GetAddressOf());
    ctx->PSSetShaderResources(23,1,layerView.GetAddressOf());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    trace.clear();
    Frame11 learned;
    for(int i=0;i<52;++i) {
        ctx->OMSetRenderTargets(1,gameView.GetAddressOf(),nullptr);
        ctx->RSSetViewports(1,&viewport);
        ctx->Draw(3,0);
        learned=capture10();
        if(i<20) CHECK(!learned.ui);
        pixel(rgba.Get());
    }
    for(auto& line:trace) printf("%s\n",line.c_str());
    CHECK(learned.chain && learned.ui && learned.inputSlot==91);
    CHECK(SUCCEEDED(pack.run(device.Get(),ctx1.Get(),scratch.Get(),game.Get(),uav.Get())));
    auto alphaGate=[&](float limit) {
        return gate.run(device.Get(),ctx1.Get(),scratch.Get(),pack.inputView(),learned.hudless,cleanOut.Get(),learned.ui,limit);
    };
    CHECK(alphaGate(25)==S_OK);
    auto firstPixel=pixel(clean.Get());
    CHECK((firstPixel>>24)==128 && (firstPixel&255)<16);
    CHECK(alphaGate(3)==S_OK && (pixel(clean.Get())>>24)==255);
    for(unsigned i=0;i<maskPixels.size();++i) maskPixels[i]=i%640>=560 ? 0x800000ff : 0;
    ctx->UpdateSubresource(learned.ui,0,nullptr,maskPixels.data(),640*4,0);
    CHECK(alphaGate(25)==S_OK && pixel(clean.Get())==(pixel(rgba.Get())&0xffffff));
    std::fill(maskPixels.begin(),maskPixels.end(),0xffffffffu);
    ctx->UpdateSubresource(learned.ui,0,nullptr,maskPixels.data(),640*4,0);
    CHECK(alphaGate(25)==S_OK && pixel(clean.Get())==pixel(rgba.Get()));
    std::fill(maskPixels.begin(),maskPixels.end(),0);
    ctx->UpdateSubresource(learned.ui,0,nullptr,maskPixels.data(),640*4,0);
    CHECK(alphaGate(25)==S_OK && (pixel(clean.Get())>>24)==0);
    // One missing view on the scheduled sample (frame 92) must suppress
    // only that frame. Persistent removal must eventually require relearning.
    auto renderLayer=[&](bool present) {
        ctx->OMSetRenderTargets(1,gameView.GetAddressOf(),nullptr);
        ctx->RSSetViewports(1,&viewport);
        ctx->PSSetShaderResources(23,1,present?layerView.GetAddressOf():&unbind);
        ctx->Draw(3,0);
        auto result=capture10();
        pixel(rgba.Get());
        return result.ui!=nullptr;
    };
    bool stable=true;
    for(int frame=54;frame<=115;++frame) {
        const bool bound=frame!=92;
        if(renderLayer(bound)!=bound) stable=false;
    }
    CHECK(stable);
    CHECK(std::any_of(trace.begin(),trace.end(),[](const auto& line) {
        return line.find("misses=1 ")!=std::string::npos;
    }));
    bool stale=false;
    for(int frame=116;frame<=154;++frame) if(renderLayer(false)) stale=true;
    CHECK(!stale);
    CHECK(!renderLayer(true));
    bool recovered=false;
    for(int i=0;i<48;++i) recovered=renderLayer(true);
    CHECK(recovered);
    ctx->OMSetRenderTargets(1,gameView.GetAddressOf(),nullptr);
    ctx->Draw(3,0);
    CHECK(!d3d11_present(device.Get(),game.Get(),td.Format,640,360,true,true,
        [](const char* line) { trace.emplace_back(line); }).ui);
    ctx->ClearState();
    reset11();
    HWND other = CreateWindowW(L"STATIC",L"Factory test",WS_POPUP,0,0,640,360,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    CHECK(other);
    ComPtr<IDXGIFactory2> factory;
    CHECK(SUCCEEDED(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory))));
    DXGI_SWAP_CHAIN_DESC1 config{};
    config.Width=640; config.Height=360; config.Format=sd.BufferDesc.Format; config.SampleDesc.Count=1;
    config.BufferUsage=sd.BufferUsage; config.BufferCount=2; config.SwapEffect=sd.SwapEffect;
    ComPtr<IDXGISwapChain1> second;
    CHECK(SUCCEEDED(factory->CreateSwapChainForHwnd(device.Get(),other,&config,nullptr,nullptr,&second)));
    second->Present1(0,0,&params);
    CHECK(begins==3 && ends==3);
    second.Reset();
    DestroyWindow(other);
    DestroyWindow(window);
    printf("PASS %d checks, WARP DXGI + D3D11 HUD capture\n",checks);
}
