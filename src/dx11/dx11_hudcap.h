#pragma once
#include <d3d11.h>
#include <string>
#include <cstdint>

namespace nr::asi::hudcap {
enum class Result { kOff, kMissed, kClean, kCaptured };
struct Frame11 {
    Result result = Result::kOff;
    ID3D11Texture2D* hudless = nullptr; // borrowed until next present
    ID3D11Texture2D* ui = nullptr;
    std::string why;
    bool broken = false;
    bool chain = false;
    unsigned inputs{}, transitions{}, backWrites{};
    int inputSlot{-1};
};
Frame11 d3d11_present(ID3D11Device*, ID3D11Texture2D*, DXGI_FORMAT, uint32_t, uint32_t, bool, bool guides=false, void (*logger)(const char*)=nullptr);
void reset11();
struct Own {
    Own();
    ~Own();
    Own(const Own&) = delete;
};
}
struct D11NoPredication {
    ID3D11DeviceContext* context;
    ID3D11Predicate* saved{};
    BOOL value{};
    explicit D11NoPredication(ID3D11DeviceContext* ctx) : context(ctx) {
        ctx->GetPredication(&saved, &value);
        if (saved) ctx->SetPredication(nullptr, FALSE);
    }
    ~D11NoPredication() {
        if (saved) { context->SetPredication(saved, value); saved->Release(); }
    }
    D11NoPredication(const D11NoPredication&) = delete;
};
inline DXGI_FORMAT writable(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        default: return f;
    }
}
