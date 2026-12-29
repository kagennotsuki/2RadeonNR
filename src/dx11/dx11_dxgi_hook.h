#pragma once
#include <dxgi1_6.h>
#include <cstdint>
extern "C" __declspec(dllexport) void InitializeASI();
namespace dx11 {
inline thread_local uint64_t externalGuide{};
bool hostBefore(IDXGISwapChain*);
bool hostAfter(IDXGISwapChain*);
void before(IDXGISwapChain*, HWND, DXGI_COLOR_SPACE_TYPE, bool);
void after(IDXGISwapChain*, HRESULT);
}
