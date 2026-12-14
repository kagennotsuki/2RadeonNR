#pragma once
#include <windows.h>
// PCI query adapted from the N5 collaborator snapshot. Unknown is distinct from non-PCI.
namespace NrIdentity {

struct BusAddr {
    unsigned bus = 0, device = 0, function = 0;
    bool known = false;   // 查询是否真正执行成功
    bool pci = false;     // 是否有真实 PCI 地址（全 1 哨兵 = false）
};

struct DeviceIds {
    unsigned vendorId = 0, deviceId = 0, subSysId = 0, revision = 0;
    bool known = false;
};

namespace kmt_detail {

struct open_luid { LUID AdapterLuid; UINT hAdapter; };
struct close_adapter { UINT hAdapter; };
struct query_info { UINT hAdapter; UINT type; void* data; UINT bytes; };
struct address { UINT bus; UINT device; UINT function; };
struct device_ids {
    UINT vendorId;
    UINT deviceId;
    UINT subVendorId;
    UINT subSystemId;
    UINT revisionId;
    UINT busType;
};
struct query_device_ids {
    UINT physicalAdapterIndex;
    device_ids ids;
};

typedef LONG(WINAPI* pfn_open)(open_luid*);
typedef LONG(WINAPI* pfn_close)(const close_adapter*);
typedef LONG(WINAPI* pfn_query)(const query_info*);

struct api {
    pfn_open open = nullptr;
    pfn_close close = nullptr;
    pfn_query query = nullptr;
};

inline const api& get() {
    static const api a = [] {
        api r{};
        HMODULE g = GetModuleHandleW(L"gdi32.dll");
        if (!g) g = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (g) {
            r.open = reinterpret_cast<pfn_open>(reinterpret_cast<void*>(GetProcAddress(g, "D3DKMTOpenAdapterFromLuid")));
            r.close = reinterpret_cast<pfn_close>(reinterpret_cast<void*>(GetProcAddress(g, "D3DKMTCloseAdapter")));
            r.query = reinterpret_cast<pfn_query>(reinterpret_cast<void*>(GetProcAddress(g, "D3DKMTQueryAdapterInfo")));
        }
        return r;
    }();
    return a;
}

}  // namespace kmt_detail

inline BusAddr queryBus(LUID luid) {
    BusAddr out{};
    const auto& a = kmt_detail::get();
    if (!a.open || !a.close || !a.query) return out;
    kmt_detail::open_luid o{};
    o.AdapterLuid = luid;
    if (a.open(&o) != 0) return out;
    kmt_detail::address addr{};
    kmt_detail::query_info q{};
    q.hAdapter = o.hAdapter;
    q.type = 6u;  // KMTQAITYPE_ADAPTERADDRESS
    q.data = &addr;
    q.bytes = static_cast<UINT>(sizeof addr);
    const LONG rc = a.query(&q);
    kmt_detail::close_adapter c{};
    c.hAdapter = o.hAdapter;
    a.close(&c);
    if (rc != 0) return out;
    out.known = true;
    out.bus = addr.bus;
    out.device = addr.device;
    out.function = addr.function;
    out.pci = addr.bus <= 255 && addr.device <= 31 && addr.function <= 7;
    return out;
}

// Kernel WDDM query (KMTQAITYPE_PHYSICALADAPTERDEVICEIDS = 31): returns true hardware
// VendorId/DeviceId/SubSysId directly from dxgkrnl.sys, immune to DXGI GetDesc1 spoofing
// (e.g., OptiScaler Spoofing.Dxgi=auto/true reporting AMD GPUs as RTX 4090).
inline DeviceIds queryDeviceIds(LUID luid) {
    DeviceIds out{};
    const auto& a = kmt_detail::get();
    if (!a.open || !a.close || !a.query) return out;
    kmt_detail::open_luid o{};
    o.AdapterLuid = luid;
    if (a.open(&o) != 0) return out;
    kmt_detail::query_device_ids qdev{};
    qdev.physicalAdapterIndex = 0u;
    kmt_detail::query_info q{};
    q.hAdapter = o.hAdapter;
    q.type = 31u;  // KMTQAITYPE_PHYSICALADAPTERDEVICEIDS
    q.data = &qdev;
    q.bytes = static_cast<UINT>(sizeof qdev);
    const LONG rc = a.query(&q);
    kmt_detail::close_adapter c{};
    c.hAdapter = o.hAdapter;
    a.close(&c);
    if (rc != 0) return out;
    out.vendorId = qdev.ids.vendorId;
    out.deviceId = qdev.ids.deviceId;
    out.subSysId = (qdev.ids.subSystemId << 16) | (qdev.ids.subVendorId & 0xFFFFu);
    out.revision = qdev.ids.revisionId;
    out.known = (out.vendorId != 0u && out.deviceId != 0u);
    return out;
}
} // namespace NrIdentity
