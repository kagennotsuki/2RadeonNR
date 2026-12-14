// dxgi_spoof_alias_verify.cpp -- Live verification of NrGpu::enumerate() under
// OptiScaler-style Spoofing.Dxgi=auto/true (spoofing IDXGIAdapter1::GetDesc1 VendorId/DeviceId
// to NVIDIA RTX 4090 10DE:2684) using a REAL non-PCI shadow render alias LUID on this machine.
#define TWO_RADEON_NR_ASI_BUILD 1
#define NOMINMAX 1
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include "MinHook.h"
#include "nr_gpu_selection.h"

using Microsoft::WRL::ComPtr;

using PFN_GetDesc1 = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter1*, DXGI_ADAPTER_DESC1*);
static PFN_GetDesc1 o_GetDesc1 = nullptr;
static bool g_spoofActive = false;

static HRESULT STDMETHODCALLTYPE hk_GetDesc1(IDXGIAdapter1* self, DXGI_ADAPTER_DESC1* desc) {
    const HRESULT hr = o_GetDesc1(self, desc);
    if (SUCCEEDED(hr) && desc && g_spoofActive && desc->VendorId != 0x1414u) {
        // Exact OptiScaler DxgiSpoofing::hkGetDesc1 behavior (Dxgi = auto / true):
        desc->VendorId = 0x10DEu;
        desc->DeviceId = 0x2684u;
        wcscpy_s(desc->Description, L"NVIDIA GeForce RTX 4090");
    }
    return hr;
}

int main() {
    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        fprintf(stderr, "[FAIL] CreateDXGIFactory1 failed\n");
        return 1;
    }

    // Find a real non-PCI shadow alias LUID on this dual-GPU machine, plus confirm physical cards
    LUID shadowLuid{};
    bool foundShadow = false;
    void* getDesc1Addr = nullptr;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> ad;
        if (fac->EnumAdapters1(i, &ad) != S_OK) break;
        if (!getDesc1Addr) {
            void** vt = *reinterpret_cast<void***>(ad.Get());
            getDesc1Addr = vt[10]; // IDXGIAdapter1::GetDesc1
        }
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(ad->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        const auto bus = NrIdentity::queryBus(d.AdapterLuid);
        const auto ids = NrIdentity::queryDeviceIds(d.AdapterLuid);
        printf("[scan] DXGI[%u] LUID=%08X:%08X dxgi=%04X:%04X sub=%08X | kmtKnown=%d kmt=%04X:%04X sub=%08X | pci=%d (%u:%u:%u)\n",
               i, unsigned(d.AdapterLuid.HighPart), d.AdapterLuid.LowPart,
               d.VendorId, d.DeviceId, d.SubSysId,
               int(ids.known), ids.vendorId, ids.deviceId, ids.subSysId,
               int(bus.pci), bus.bus, bus.device, bus.function);
        if (!ids.known || ids.vendorId != d.VendorId || ids.deviceId != d.DeviceId || ids.subSysId != d.SubSysId) {
            fprintf(stderr, "[FAIL] D3DKMT queryDeviceIds mismatch against real DXGI!\n");
            return 1;
        }
        if (bus.known && !bus.pci && bus.bus == 0xFFFFFFFFu && !foundShadow) {
            shadowLuid = d.AdapterLuid;
            foundShadow = true;
        }
    }
    if (!foundShadow || !getDesc1Addr) {
        fprintf(stderr, "[FAIL] No non-PCI shadow alias LUID found on this machine to test\n");
        return 1;
    }
    printf("[info] Testing real shadow render alias LUID=%08X:%08X under Spoofing.Dxgi=true\n",
           unsigned(shadowLuid.HighPart), shadowLuid.LowPart);

    // Install OptiScaler-identical GetDesc1 spoofing hook
    if (MH_Initialize() != MH_OK ||
        MH_CreateHook(getDesc1Addr, reinterpret_cast<void*>(&hk_GetDesc1), reinterpret_cast<void**>(&o_GetDesc1)) != MH_OK ||
        MH_EnableHook(getDesc1Addr) != MH_OK) {
        fprintf(stderr, "[FAIL] Failed to hook IDXGIAdapter1::GetDesc1\n");
        return 1;
    }
    g_spoofActive = true;

    // Confirm DXGI GetDesc1 is genuinely spoofed to RTX 4090 (10DE:2684)
    {
        ComPtr<IDXGIAdapter1> ad0;
        DXGI_ADAPTER_DESC1 d0{};
        if (fac->EnumAdapters1(0, &ad0) != S_OK || FAILED(ad0->GetDesc1(&d0)) ||
            d0.VendorId != 0x10DEu || d0.DeviceId != 0x2684u) {
            fprintf(stderr, "[FAIL] Pre-check: GetDesc1 spoofing hook did not trigger!\n");
            return 1;
        }
        printf("[ok] Pre-check: DXGI GetDesc1 actively spoofed -> %04X:%04X (%ls)\n",
               d0.VendorId, d0.DeviceId, d0.Description);
    }

    // Now run production NrGpu::enumerate(shadowLuid) under active RTX 4090 spoofing!
    const auto opts = NrGpu::enumerate(shadowLuid);
    if (opts.error || opts.cards.empty()) {
        fprintf(stderr, "[FAIL] NrGpu::enumerate(shadowLuid) under Spoofing.Dxgi=true failed: %s\n",
                opts.error ? opts.error : "no worker cards");
        return 1;
    }
    printf("[ok] Resolved physical render: %04X:%04X LUID=%08X:%08X PCI=%u:%u:%u\n",
           opts.render.id.vendorID, opts.render.id.deviceID,
           unsigned(opts.render.luid.HighPart), opts.render.luid.LowPart,
           opts.render.bus.bus, opts.render.bus.device, opts.render.bus.function);
    printf("[ok] Selected distinct worker: %04X:%04X LUID=%08X:%08X PCI=%u:%u:%u\n",
           opts.cards[0].id.vendorID, opts.cards[0].id.deviceID,
           unsigned(opts.cards[0].luid.HighPart), opts.cards[0].luid.LowPart,
           opts.cards[0].bus.bus, opts.cards[0].bus.device, opts.cards[0].bus.function);
    if (NrGpu::same(opts.render.luid, opts.cards[0].luid)) {
        fprintf(stderr, "[FAIL] Worker LUID equals render LUID!\n");
        return 1;
    }
    printf("[PASS] Shadow render alias resolved cleanly & distinct worker picked under Spoofing.Dxgi=true!\n");
    return 0;
}
