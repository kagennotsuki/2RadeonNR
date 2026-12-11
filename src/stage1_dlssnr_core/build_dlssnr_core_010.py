import argparse
import hashlib
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[2]
WORKSPACE = PROJECT.parent
COMMIT = "c538883e79d0b13601f7ddd0d5e6e231bb619aa9"
REFERENCE = WORKSPACE / "上游与参考/社区项目"
parser = argparse.ArgumentParser(description="Build 2RadeonNR's headless DLSSNR-AMD 0.1.0-hotfix core.")
parser.add_argument("--upstream", type=Path, default=REFERENCE / "DLSSNR-AMD-0.1.0-hotfix" / f"DLSSNR-AMD-{COMMIT}-{COMMIT}")
parser.add_argument("--vulkan-headers", type=Path, default=REFERENCE / "DLSSNR-AMD/toolchain/Vulkan-Headers")
parser.add_argument("--mingw-bin", type=Path, default=WORKSPACE / "工具链/mingw64/bin")
parser.add_argument("--out", type=Path, default=PROJECT / "out/dlssnr-core-010")
args = parser.parse_args()
REPO = args.upstream.resolve()
OUT = args.out.resolve()
MINGW_BIN = args.mingw_bin.resolve()
HEADERS = args.vulkan_headers.resolve()
STUBS = Path(__file__).with_name("nr_clean_ngx_stubs.cpp")
PE = REPO / "windows/src/pe"
CORE = REPO / "windows/src/core"
PATCHED = OUT / "generated"

def edit(source, anchor, replacement, count=1):
    if source.count(anchor) != count:
        raise RuntimeError(f"{COMMIT[:8]} patch anchor changed: {anchor!r}")
    return source.replace(anchor, replacement)

def patched(name, content):
    path = PATCHED / name
    if not path.exists() or path.read_text(encoding="utf-8") != content:
        path.write_text(content, encoding="utf-8")
    return path

# Selected source hunks from TheAutomatic/DLSSNR-AMD v0.1.0m9 (13309fd).
# Apply before 2RadeonNR-specific source edits.
M9_EDITS = {
    "nr_renodx.cpp": (
        (
            '''        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            return 1;''',
            '''        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R16G16B16_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return 1;''',
        ),
        (
            '''    static const bool w0_frame_off = [] { const char* e = std::getenv("NR_RDX_W0_FRAME"); return e && e[0] == '0'; }();
    // B10G11R11 too: every 11/10-bit pattern reads the same 32-bit floats directly and through work0's RGBA16F
    // (half/r11_copy) - but not when pass 0 has no strength (its copy of the running image, vkCmdCopyImage, needs''',
            '''    static const bool w0_frame_off = [] { const char* e = std::getenv("NR_RDX_W0_FRAME"); return e && e[0] == '0'; }();
    // B10G11R11 and E5B9G9R9 too: their patterns read as 32-bit floats directly and through work0's RGBA16F
    // (half/r11_copy) - but not when pass 0 has no strength (its copy of the running image, vkCmdCopyImage, needs''',
        ),
        (
            '''    const bool w0_format = fr.colour.format == VK_FORMAT_R16G16B16A16_SFLOAT ||
                           (fr.colour.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && (t0 > 0.f || c0 > 0.f));
    // (Preprocess's forward binds work0 as an rgba16f storage image - with Preprocess on, only an RGBA16F''',
            '''    const bool w0_format = fr.colour.format == VK_FORMAT_R16G16B16A16_SFLOAT ||
                           ((fr.colour.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                             fr.colour.format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) &&
                            (t0 > 0.f || c0 > 0.f));
    // (Preprocess's forward binds work0 as an rgba16f storage image - with Preprocess on, only an RGBA16F''',
        ),
    ),
    "nr_runtime.cpp": (
        (
            '''        // blit is the same UNORM <-> float conversion, without the two copies.
        case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: return Transfer::Encoded;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM:''',
            '''        // blit is the same UNORM <-> float conversion, without the two copies.
        case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            return Transfer::Encoded;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM:''',
        ),
        (
            '''        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        default: return format;''',
            '''        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return format;''',
        ),
        (
            '''    impl_->round_u8 = config.colour_format == VK_FORMAT_R8G8B8A8_UNORM || config.colour_format == VK_FORMAT_R8G8B8A8_SRGB ||
                      config.colour_format == VK_FORMAT_B8G8R8A8_UNORM || config.colour_format == VK_FORMAT_B8G8R8A8_SRGB;
    impl_->colour_format = config.colour_format;''',
            '''    impl_->round_u8 = config.colour_format == VK_FORMAT_R8G8B8A8_UNORM || config.colour_format == VK_FORMAT_R8G8B8A8_SRGB ||
                      config.colour_format == VK_FORMAT_B8G8R8A8_UNORM || config.colour_format == VK_FORMAT_B8G8R8A8_SRGB ||
                      config.colour_format == VK_FORMAT_A8B8G8R8_UNORM_PACK32 || config.colour_format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    impl_->colour_format = config.colour_format;''',
        ),
        (
            '''        // 1080p, 6 temporal frames: 8-bit UNORM/SRGB - the post block rounds
        // those to k/255 itself - FP16, 16-bit UNORM, 11/11/10 float). Not the
        // 10-bit UNORM ones: there the blit comes out one step lower on ~18%''',
            '''        // 1080p, 6 temporal frames: 8-bit UNORM/SRGB - the post block rounds
        // those to k/255 itself - FP16, 16-bit UNORM, 11/11/10 float, E5B9G9R9). Not the
        // 10-bit UNORM ones: there the blit comes out one step lower on ~18%''',
        ),
        (
            '''        const bool store_matches_blit = impl_->round_u8 || config.colour_format == VK_FORMAT_R16G16B16A16_SFLOAT ||
            config.colour_format == VK_FORMAT_R16G16B16A16_UNORM || config.colour_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        VkFormatProperties3 f3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};''',
            '''        const bool store_matches_blit = impl_->round_u8 || config.colour_format == VK_FORMAT_R16G16B16A16_SFLOAT ||
            config.colour_format == VK_FORMAT_R16G16B16A16_UNORM || config.colour_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
            config.colour_format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
        VkFormatProperties3 f3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};''',
        ),
    ),
    "nr_screenshot.cpp": (
        (
            '''                    b = DecodeUnsignedFloat((v >> 22) & 0x3ffu, 5);
                    break;''',
            '''                    b = DecodeUnsignedFloat((v >> 22) & 0x3ffu, 5);
                    break;
                }
                case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: {    // DXGI R9G9B9E5_SHAREDEXP
                    uint32_t v; std::memcpy(&v, row + x * 4u, 4);
                    const float sc = std::ldexp(1.f, static_cast<int>(v >> 27) - 15 - 9);
                    r = static_cast<float>(v & 0x1ffu) * sc;
                    g = static_cast<float>((v >> 9) & 0x1ffu) * sc;
                    b = static_cast<float>((v >> 18) & 0x1ffu) * sc;
                    break;
                }
                case VK_FORMAT_R16G16B16A16_UNORM: {
                    uint16_t q[3]; std::memcpy(q, row + x * 8u, sizeof q);
                    r = q[0] / 65535.f; g = q[1] / 65535.f; b = q[2] / 65535.f;
                    break;''',
        ),
        (
            '''        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;''',
            '''        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;''',
        ),
    ),
    "nr_pe_d3d12split.cpp": (
        (
            '''unsigned slot_count(ID3D12GraphicsCommandList* list) {
    struct { const GUID* iid; unsigned slots; } versions[] = {''',
            '''unsigned slot_count(ID3D12GraphicsCommandList* list) {
    void** const vt = list ? *reinterpret_cast<void***>(list) : nullptr;
    if (!vt) return 60;
    struct { const GUID* iid; unsigned slots; } versions[] = {''',
        ),
        (
            '''        if (SUCCEEDED(list->QueryInterface(*v.iid, reinterpret_cast<void**>(&p))) && p) {
            p->Release();
            return v.slots;
        }''',
            '''        if (SUCCEEDED(list->QueryInterface(*v.iid, reinterpret_cast<void**>(&p))) && p) {
            const bool same_vtable = (*reinterpret_cast<void***>(p) == vt);
            p->Release();
            if (same_vtable) return v.slots;
        }''',
        ),
    ),
    "nr_pe_bridge.cpp": (
        (
            '''bool Device::create_d3d12(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                          std::string* why) {
    destroy(*out);''',
            '''bool Device::create_d3d12(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                          std::string* why, bool require_storage) {
    destroy(*out);''',
        ),
        (
            '''    const auto type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    const VkImageUsageFlags base =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    bool dedicated = false;
    if (storage && !external_ok(vk, base | VK_IMAGE_USAGE_STORAGE_BIT, type, &dedicated)) storage = false;
    if (!storage && !external_ok(vk, base, type, &dedicated)) {''',
            '''    const auto type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    const VkImageUsageFlags base =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    bool dedicated = false;
    if (storage && !external_ok(vk, base | VK_IMAGE_USAGE_STORAGE_BIT, type, &dedicated)) storage = false;
    if (require_storage && !storage) {
        *why = "the shared depth image cannot be written by a shader";
        return false;
    }
    if (!storage && !external_ok(vk, base, type, &dedicated)) {''',
        ),
        (
            '''bool Device::create_d3d11(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                          std::string* why) {''',
            '''bool Device::create_d3d11(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                          std::string* why, bool require_storage) {''',
        ),
        (
            '''    if (!storage && !external_ok(vk, base, type, &dedicated)) {
        *why = "the driver cannot import a D3D11 texture of VkFormat "''',
            '''    if (require_storage && !storage) {
        *why = "the shared depth image cannot be written by a shader";
        return false;
    }
    if (!storage && !external_ok(vk, base, type, &dedicated)) {
        *why = "the driver cannot import a D3D11 texture of VkFormat "''',
        ),
    ),
    "nr_pe_session.cpp": (
        (
            '''    t.used = bridge_runs;
    const bool ok = d12 ? bdev->create_d3d12(d12, w, h, format, &t.image, why)
                  : d11 ? bdev->create_d3d11(d11, w, h, format, &t.image, why)
                        : bdev->create_d3d10(d10, w, h, format, &t.image, why);''',
            '''    t.used = bridge_runs;
    const bool ok = d12 ? bdev->create_d3d12(d12, w, h, format, &t.image, why, depth)
                  : d11 ? bdev->create_d3d11(d11, w, h, format, &t.image, why, depth)
                        : bdev->create_d3d10(d10, w, h, format, &t.image, why);''',
        ),
        (
            '''        *why = "the shared depth image cannot be written by a shader";
        retired_images.push_back({t.image, bridge_runs + 16});
        return nullptr;''',
            '''        *why = "the shared depth image cannot be written by a shader";
        bdev->destroy(t.image);
        return nullptr;''',
        ),
        (
            '''                                colour.format == VK_FORMAT_R32G32B32A32_SFLOAT ||
                                colour.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
            capture->pair.hdr_mode = rf.present ? (rf.present == 2 ? 2 : rf.present == 3 ? 1 : 0)''',
            '''                                colour.format == VK_FORMAT_R32G32B32A32_SFLOAT ||
                                colour.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                                colour.format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
            capture->pair.hdr_mode = rf.present ? (rf.present == 2 ? 2 : rf.present == 3 ? 1 : 0)''',
        ),
    ),
    "nr_pe_bridge.hpp": (
        (
            '''    bool create_d3d12(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                      std::string* why);
    bool create_d3d11(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                      std::string* why);''',
            '''    bool create_d3d12(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                      std::string* why, bool require_storage = false);
    bool create_d3d11(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, Image* out,
                      std::string* why, bool require_storage = false);''',
        ),
    ),
}


def m9_source(path):
    source = path.read_text(encoding="utf-8")
    for original, updated in M9_EDITS[path.name]:
        if source.count(original) != 1:
            raise RuntimeError(f"{path.name}: m9 port anchor missing or ambiguous: {original!r}")
        source = edit(source, original, updated)
    return source


def prepare_sources():
    PATCHED.mkdir(parents=True, exist_ok=True)
    for path in (CORE / "nr_runtime.cpp", CORE / "nr_renodx.cpp", PE / "nr_screenshot.cpp"):
        patched(path.name, m9_source(path))

    # Mochizuki 0.1.1: the motion surface still uses the original frame's units.
    wilsjo2_flow = (CORE / "nr_wilsjo2_flow.hpp").read_text(encoding="utf-8")
    wilsjo2_flow = edit(wilsjo2_flow,
                        "    call.mv_x = spatial ? 1.0f : f.mv_x * (float(work_w) / float(w));\n"
                        "    call.mv_y = spatial ? 1.0f : f.mv_y * (float(work_h) / float(h));",
                        "    call.mv_x = spatial ? 1.0f : f.mv_x;\n"
                        "    call.mv_y = spatial ? 1.0f : f.mv_y;")
    patched("nr_wilsjo2_flow.hpp", wilsjo2_flow)

    ini_net_hpp = (CORE / "nr_ini_network.hpp").read_text(encoding="utf-8")
    ini_net_hpp = edit(
        ini_net_hpp,
        "    kSmallFp8OptimizedPerformance = 7, kSmallFp8OptimizedUltra = 8, kNetworkChoices = 9",
        "    kSmallFp8OptimizedPerformance = 7, kSmallFp8OptimizedUltra = 8,\n"
        "    kSilverAardwoldOptimizedExperimental = 9, kSmallFp8OptimizedExperimental = 10, kNetworkChoices = 11",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline constexpr int kLayersQuality = 0, kLayersBalanced = 1, kLayersPerformance = 2, kLayersUltra = 3,\n"
        "                     kLayersDefault = kLayersUltra, kSmallFp8LayersDefault = kLayersQuality, kLayersCount = 4;",
        "inline constexpr int kLayersQuality = 0, kLayersBalanced = 1, kLayersPerformance = 2, kLayersUltra = 3,\n"
        "                     kLayersExperimentalUltra = 4,\n"
        "                     kLayersDefault = kLayersUltra, kSmallFp8LayersDefault = kLayersQuality, kLayersCount = 5;",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline bool network_silver_aardwold_optimized(int n) {\n"
        "    return n == kSilverAardwoldOptimized || n == kSilverAardwoldOptimizedFp8 || n == kSilverAardwoldOptimizedPerformance ||\n"
        "           n == kSilverAardwoldOptimizedUltra;\n"
        "}",
        "inline bool network_silver_aardwold_optimized(int n) {\n"
        "    return n == kSilverAardwoldOptimized || n == kSilverAardwoldOptimizedFp8 || n == kSilverAardwoldOptimizedPerformance ||\n"
        "           n == kSilverAardwoldOptimizedUltra || n == kSilverAardwoldOptimizedExperimental;\n"
        "}",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline bool network_small_fp8_optimized(int n) {\n"
        "    return n == kSmallFp8Optimized || n == kSmallFp8OptimizedPerformance || n == kSmallFp8OptimizedUltra;\n"
        "}",
        "inline bool network_small_fp8_optimized(int n) {\n"
        "    return n == kSmallFp8Optimized || n == kSmallFp8OptimizedPerformance || n == kSmallFp8OptimizedUltra ||\n"
        "           n == kSmallFp8OptimizedExperimental;\n"
        "}",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline int network_with_layers(int n, int level) {\n"
        "    if (network_small_fp8_optimized(n))\n"
        "        return level == kLayersUltra ? kSmallFp8OptimizedUltra\n"
        "             : level == kLayersPerformance ? kSmallFp8OptimizedPerformance : kSmallFp8Optimized;\n"
        "    return !network_silver_aardwold_optimized(n) ? n : level == kLayersQuality ? kSilverAardwoldOptimizedFp8\n"
        "         : level == kLayersPerformance ? kSilverAardwoldOptimizedPerformance\n"
        "         : level == kLayersUltra ? kSilverAardwoldOptimizedUltra : kSilverAardwoldOptimized;\n"
        "}",
        "inline int network_with_layers(int n, int level) {\n"
        "    if (network_small_fp8_optimized(n))\n"
        "        return level == kLayersExperimentalUltra ? kSmallFp8OptimizedExperimental\n"
        "             : level == kLayersUltra ? kSmallFp8OptimizedUltra\n"
        "             : level == kLayersPerformance ? kSmallFp8OptimizedPerformance : kSmallFp8Optimized;\n"
        "    return !network_silver_aardwold_optimized(n) ? n : level == kLayersQuality ? kSilverAardwoldOptimizedFp8\n"
        "         : level == kLayersPerformance ? kSilverAardwoldOptimizedPerformance\n"
        "         : level == kLayersUltra ? kSilverAardwoldOptimizedUltra\n"
        "         : level == kLayersExperimentalUltra ? kSilverAardwoldOptimizedExperimental : kSilverAardwoldOptimized;\n"
        "}",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline int network_layers(int n) {\n"
        "    if (network_small_fp8_optimized(n))\n"
        "        return n == kSmallFp8OptimizedUltra ? kLayersUltra : n == kSmallFp8OptimizedPerformance ? kLayersPerformance\n"
        "             : kLayersQuality;\n"
        "    return n == kSilverAardwoldOptimizedFp8 ? kLayersQuality : n == kSilverAardwoldOptimizedPerformance ? kLayersPerformance\n"
        "         : n == kSilverAardwoldOptimizedUltra ? kLayersUltra : kLayersBalanced;\n"
        "}",
        "inline int network_layers(int n) {\n"
        "    if (network_small_fp8_optimized(n))\n"
        "        return n == kSmallFp8OptimizedExperimental ? kLayersExperimentalUltra : n == kSmallFp8OptimizedUltra ? kLayersUltra\n"
        "             : n == kSmallFp8OptimizedPerformance ? kLayersPerformance : kLayersQuality;\n"
        "    return n == kSilverAardwoldOptimizedFp8 ? kLayersQuality : n == kSilverAardwoldOptimizedPerformance ? kLayersPerformance\n"
        "         : n == kSilverAardwoldOptimizedUltra ? kLayersUltra\n"
        "         : n == kSilverAardwoldOptimizedExperimental ? kLayersExperimentalUltra : kLayersBalanced;\n"
        "}",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline const char* layers_word(int level) {\n"
        "    return level == kLayersQuality ? \"quality\" : level == kLayersPerformance ? \"performance\"\n"
        "         : level == kLayersUltra ? \"ultra performance\" : \"balanced\";\n"
        "}",
        "inline const char* layers_word(int level) {\n"
        "    return level == kLayersQuality ? \"quality\" : level == kLayersPerformance ? \"performance\"\n"
        "         : level == kLayersUltra ? \"ultra performance\"\n"
        "         : level == kLayersExperimentalUltra ? \"experimental ultra performance\" : \"balanced\";\n"
        "}",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "inline constexpr int kNetworkOrder[kNetworkChoices] = {kSmallFp8, kSmallFp8Optimized, kSmallFp8OptimizedPerformance,\n"
        "    kSmallFp8OptimizedUltra, kSilverAardwold, kSilverAardwoldOptimizedFp8, kSilverAardwoldOptimized, kSilverAardwoldOptimizedPerformance,\n"
        "    kSilverAardwoldOptimizedUltra};",
        "inline constexpr int kNetworkOrder[kNetworkChoices] = {kSmallFp8, kSmallFp8Optimized, kSmallFp8OptimizedPerformance,\n"
        "    kSmallFp8OptimizedUltra, kSmallFp8OptimizedExperimental, kSilverAardwold, kSilverAardwoldOptimizedFp8,\n"
        "    kSilverAardwoldOptimized, kSilverAardwoldOptimizedPerformance, kSilverAardwoldOptimizedUltra,\n"
        "    kSilverAardwoldOptimizedExperimental};",
    )
    ini_net_hpp = edit(
        ini_net_hpp,
        "         : n == kSmallFp8OptimizedUltra ? \"CC_SMALL_FP8_OPTIMIZED (layers: ultra performance)\"",
        "         : n == kSilverAardwoldOptimizedExperimental ? \"CC_SILVER_AARDWOLD_OPTIMIZED (layers: experimental ultra performance)\"\n"
        "         : n == kSmallFp8OptimizedUltra ? \"CC_SMALL_FP8_OPTIMIZED (layers: ultra performance)\"\n"
        "         : n == kSmallFp8OptimizedExperimental ? \"CC_SMALL_FP8_OPTIMIZED (layers: experimental ultra performance)\"",
    )
    ini_net_hpp = "#ifndef NR_INI_NETWORK_HPP_GUARD\n#define NR_INI_NETWORK_HPP_GUARD\n" + ini_net_hpp + "\n#endif\n"
    patched("nr_ini_network.hpp", ini_net_hpp)
    patched("nr_control_shared.hpp", (CORE / "nr_control_shared.hpp").read_text(encoding="utf-8"))

    ini_int4_hpp = (CORE / "nr_ini_int4.hpp").read_text(encoding="utf-8")
    ini_int4_hpp = edit(
        ini_int4_hpp,
        "    if (v == \"3\" || v == \"ultra performance\" || v == \"ultraperformance\" || v == \"ultra\") return 3;",
        "    if (v == \"3\" || v == \"ultra performance\" || v == \"ultraperformance\" || v == \"ultra\") return 3;\n"
        "    if (v == \"4\" || v == \"experimental\" || v == \"experimental ultra\" || v == \"experimental ultra performance\" || v == \"ultra-new\") return 4;",
    )
    patched("nr_ini_int4.hpp", ini_int4_hpp)

    graph_cpp = (CORE / "nr_graph.cpp").read_text(encoding="utf-8")
    graph_cpp = edit(
        graph_cpp,
        "    if (rdna3) {\n"
        "        // RDNA3 initial default: explicit barriers. Chaining is opt-in via NR_TCHAIN=1.\n"
        "        return e && *e && std::atoi(e) != 0;\n"
        "    } else {",
        "    if (rdna3) {\n"
        "        // 2RadeonNR: RDNA3 defaults NR_TCHAIN on cleanly (matching 20261204-ultra-new benchmarks); NR_TCHAIN=0 opts out.\n"
        "        return !(e && *e && std::atoi(e) == 0);\n"
        "    } else {",
    )
    graph_cpp = edit(
        graph_cpp,
        "    std::vector<uint8_t> host_weights;\n"
        "    size_t act_want{};\n"
        "    ~GraphArenas() {",
        "    std::vector<uint8_t> host_weights;\n"
        "    size_t act_want{};\n"
        "    std::vector<uint16_t> student_weights;\n"
        "    VkDeviceSize student_wgt_off{};\n"
        "    ~GraphArenas() {",
    )
    graph_cpp = edit(
        graph_cpp,
        "            {\n"
        "                const std::vector<float> raw = load_f16(std::string(base) + \".attn_pos_bias.bin\");\n"
        "                std::vector<float> bias(size_t(heads) * 4096);",
        "            {\n"
        "                std::string bias_path = std::string(base) + \".attn_pos_bias.bin\";\n"
        "                if (const char* ov = nr::build_cfg(\"NR_RDNA3_ATTN_DIR\"); ov && *ov && !pre && !post && s.layer == 0 && (s.block == 62 || s.block == 63)) {\n"
        "                    const std::string cand = std::string(ov) + \"/block\" + std::to_string(s.block) + \".layer0.layer.attn_pos_bias.bin\";\n"
        "                    if (std::filesystem::is_regular_file(nr::u8::path(cand))) bias_path = cand;\n"
        "                }\n"
        "                const std::vector<float> raw = load_f16(bias_path);\n"
        "                std::vector<float> bias(size_t(heads) * 4096);",
    )
    graph_cpp = edit(
        graph_cpp,
        "                if (fixed_attention && !swin_bias_f16 && heads == 1 && C == 32) {\n"
        "                    // the fixed probability table right after the bias: [query][key] = e4m3(f16(baked bias)), the\n"
        "                    // trained probabilities (attn_pos_bias.bin carries them as bias = (P - 1.30078125) / 0.044921875)\n"
        "                    std::vector<uint8_t> blob(bias.size() * 4 + 4096);\n"
        "                    std::memcpy(blob.data(), bias.data(), bias.size() * 4);\n"
        "                    for (size_t i = 0; i < 4096; ++i) blob[bias.size() * 4 + i] = tin::f_to_e4m3(tin::round_f16(bias[i]));\n"
        "                    p.b_off = uint32_t(put(blob, 16) / 4);\n"
        "                } else",
        "                if (fixed_attention && !swin_bias_f16 && ((heads == 1 && C == 32) ||\n"
        "                    (nr::build_cfg(\"NR_RDNA3_ATTN_DIR\") && *nr::build_cfg(\"NR_RDNA3_ATTN_DIR\") && !pre && !post && s.layer == 0 && (s.block == 62 || s.block == 63)))) {\n"
        "                    // the fixed probability table right after the bias: [head][query][key] = e4m3(f16(baked bias)), the\n"
        "                    // trained probabilities (attn_pos_bias.bin carries them as bias = (P - 1.30078125) / 0.044921875)\n"
        "                    std::vector<uint8_t> blob(bias.size() * 4 + bias.size());\n"
        "                    std::memcpy(blob.data(), bias.data(), bias.size() * 4);\n"
        "                    for (size_t i = 0; i < bias.size(); ++i) blob[bias.size() * 4 + i] = tin::f_to_e4m3(tin::round_f16(bias[i]));\n"
        "                    p.b_off = uint32_t(put(blob, 16) / 4);\n"
        "                } else",
    )
    patched("nr_graph.cpp", graph_cpp)

    runtime_cpp = (PATCHED / "nr_runtime.cpp").read_text(encoding="utf-8")
    runtime_cpp = edit(
        runtime_cpp,
        "    bool silver_aardwold_optimized{};   // CC_SILVER_AARDWOLD_OPTIMIZED (Runtime::optimized)",
        "    bool silver_aardwold_optimized{};   // CC_SILVER_AARDWOLD_OPTIMIZED (Runtime::optimized)\n"
        "    size_t student_step{size_t(-1)};\n"
        "    nrvk::Kernel student_shader{};",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "        for (auto& entry : s.kern) if (entry.second.device) entry.second.destroy();",
        "        if (student_shader.pool) student_shader.destroy();\n"
        "        for (auto& entry : s.kern) if (entry.second.device) entry.second.destroy();",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "    std::filesystem::path i4root = data / (level == nr::kLayersPerformance ? \"CC_SILVER_AARDWOLD_OPTIMIZED-performance\"\n"
        "                                           : level == nr::kLayersUltra ? \"CC_SILVER_AARDWOLD_OPTIMIZED-ultra\"\n"
        "                                           : \"CC_SILVER_AARDWOLD_OPTIMIZED-balanced\");\n"
        "    // The int4 levels' SPIR-V: the Linux network's in i4root/shaders on RDNA4; on RDNA3 the bundle's own gfx11 builds\n"
        "    // (aco/rdna3/<the level's folder>/shaders, stand-ins naming their records in aco/rdna3/int4/records). The tables (vit/, swin/, settings.txt) are i4root's on both: the same int4 network.\n"
        "    std::filesystem::path i4spv = (aco_rdna3 ? std::filesystem::path(aco) / i4root.filename() : i4root) / \"shaders\";\n"
        "    std::filesystem::path i4weights = data / \"CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin\";\n"
        "    if (level >= nr::kLayersBalanced && (silver_aardwold_optimized || !installed)) {\n"
        "        std::error_code ec;\n"
        "        const std::string incomplete = \"dlssnr-amd/\" + i4root.filename().string() + \"/ is incomplete\";\n"
        "        const std::string no_weights = \"dlssnr-amd/\" + i4weights.filename().string() + \" is missing (run install.ps1 again)\";\n"
        "        const char* missing = network == NetworkModel::SmallFp8 ? \"CC_SMALL_FP8 has no int4 layers\"\n"
        "            : !installed ? \"not an installed tree\"\n"
        "            : !std::filesystem::is_directory(i4spv / \"temporal\", ec) || !std::filesystem::is_directory(i4root / \"vit\", ec) ||\n"
        "                      !std::filesystem::is_regular_file(i4root / \"settings.txt\", ec) ? incomplete.c_str()\n"
        "            : !std::filesystem::is_regular_file(i4weights, ec) ? no_weights.c_str()\n"
        "            : nr::binary::directory().empty() || !nr::binary::enabled(host.device) ? \"ACO Mode is off or pipeline binaries are unavailable\"\n"
        "            : nullptr;\n"
        "        if (missing) {\n"
        "            nr::logf(\"[nr] optimized layers %s requested (%s) but %s: CC_SILVER_AARDWOLD_OPTIMIZED at quality\",\n"
        "                     nr::layers_word(level), int4_from, missing);\n"
        "            impl_->network_note = missing;\n"
        "        } else {\n"
        "            if (!std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec))\n"
        "                throw std::runtime_error(\"the ACO INT4 records are missing\");\n"
        "            int4 = true;\n"
        "            int4_cfg[\"NR_I4_DIR\"] = (i4root / \"vit\").string();\n"
        "            if (std::filesystem::is_directory(i4root / \"swin\", ec)) int4_cfg[\"NR_SWI4_DIR\"] = (i4root / \"swin\").string();\n"
        "            int4_cfg[\"NR_I4_WEIGHTS\"] = i4weights.string();\n"
        "            // the rewritten pipeline binaries (nrvk.hpp create_iu4), keyed by driver like pipeline.cache\n"
        "            std::filesystem::create_directories(writable_under(data, i4root / \"pipeline-binaries\"), ec);\n"
        "            if (!ec) int4_cfg[\"NR_I4_CACHE\"] = writable_under(data, i4root / \"pipeline-binaries\").string();\n"
        "            const auto t = slurp((i4root / \"settings.txt\").string());\n"
        "            nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);\n"
        "            nr::logf(\"[nr] CC_SILVER_AARDWOLD_OPTIMIZED (layers: %s) (%s)\", nr::layers_word(level), int4_from);\n"
        "        }\n"
        "    }",
        "    const bool rdna3_silver_exp = silver_aardwold_optimized && aco_rdna3 && level == nr::kLayersExperimentalUltra;\n"
        "    const std::filesystem::path silver_rdna3_exp_dir = std::filesystem::path(aco) / \"CC_SILVER_AARDWOLD_OPTIMIZED-experimental\";\n"
        "    std::filesystem::path i4root = data / (level == nr::kLayersPerformance || level == nr::kLayersExperimentalUltra ? \"CC_SILVER_AARDWOLD_OPTIMIZED-performance\"\n"
        "                                           : level == nr::kLayersUltra ? \"CC_SILVER_AARDWOLD_OPTIMIZED-ultra\"\n"
        "                                           : \"CC_SILVER_AARDWOLD_OPTIMIZED-balanced\");\n"
        "    // The int4 levels' SPIR-V: the Linux network's in i4root/shaders on RDNA4; on RDNA3 the bundle's own gfx11 builds\n"
        "    // (aco/rdna3/<the level's folder>/shaders, stand-ins naming their records in aco/rdna3/int4/records). Experimental Ultra uses aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED-experimental/.\n"
        "    std::filesystem::path i4spv = (rdna3_silver_exp ? silver_rdna3_exp_dir : (aco_rdna3 ? std::filesystem::path(aco) / i4root.filename() : i4root)) / \"shaders\";\n"
        "    std::filesystem::path i4settings = (rdna3_silver_exp ? silver_rdna3_exp_dir : i4root) / \"settings.txt\";\n"
        "    std::filesystem::path i4weights = data / \"CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin\";\n"
        "    if (level >= nr::kLayersBalanced && (silver_aardwold_optimized || !installed)) {\n"
        "        std::error_code ec;\n"
        "        const std::string incomplete = \"dlssnr-amd/\" + i4root.filename().string() + \"/ is incomplete\";\n"
        "        const std::string no_weights = \"dlssnr-amd/\" + i4weights.filename().string() + \" is missing (run install.ps1 again)\";\n"
        "        const char* missing = network == NetworkModel::SmallFp8 ? \"CC_SMALL_FP8 has no int4 layers\"\n"
        "            : level == nr::kLayersExperimentalUltra && !aco_rdna3 ? \"experimental ultra performance is RDNA3-only (use Ultra Performance on RDNA4)\"\n"
        "            : !installed ? \"not an installed tree\"\n"
        "            : rdna3_silver_exp && (!std::filesystem::is_regular_file(silver_rdna3_exp_dir / \"width128.bin\", ec) ||\n"
        "                                   !std::filesystem::is_regular_file(i4spv / \"g_fswin256_student.spv\", ec) ||\n"
        "                                   !std::filesystem::is_regular_file(silver_rdna3_exp_dir / \"block62.layer0.layer.attn_pos_bias.bin\", ec) ||\n"
        "                                   !std::filesystem::is_regular_file(silver_rdna3_exp_dir / \"block63.layer0.layer.attn_pos_bias.bin\", ec))\n"
        "              ? \"dlssnr-amd/aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED-experimental/ is incomplete\"\n"
        "            : !std::filesystem::is_directory(i4spv / \"temporal\", ec) || !std::filesystem::is_directory(i4root / \"vit\", ec) ||\n"
        "                      !std::filesystem::is_regular_file(i4settings, ec) ? incomplete.c_str()\n"
        "            : !std::filesystem::is_regular_file(i4weights, ec) ? no_weights.c_str()\n"
        "            : nr::binary::directory().empty() || !nr::binary::enabled(host.device) ? \"ACO Mode is off or pipeline binaries are unavailable\"\n"
        "            : nullptr;\n"
        "        if (missing) {\n"
        "            nr::logf(\"[nr] optimized layers %s requested (%s) but %s: CC_SILVER_AARDWOLD_OPTIMIZED at quality\",\n"
        "                     nr::layers_word(level), int4_from, missing);\n"
        "            impl_->network_note = missing;\n"
        "        } else {\n"
        "            if (!std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec))\n"
        "                throw std::runtime_error(\"the ACO INT4 records are missing\");\n"
        "            int4 = true;\n"
        "            int4_cfg[\"NR_I4_DIR\"] = (i4root / \"vit\").string();\n"
        "            if (!rdna3_silver_exp && std::filesystem::is_directory(i4root / \"swin\", ec)) int4_cfg[\"NR_SWI4_DIR\"] = (i4root / \"swin\").string();\n"
        "            if (rdna3_silver_exp) int4_cfg[\"NR_RDNA3_ATTN_DIR\"] = silver_rdna3_exp_dir.string();\n"
        "            int4_cfg[\"NR_I4_WEIGHTS\"] = i4weights.string();\n"
        "            // the rewritten pipeline binaries (nrvk.hpp create_iu4), keyed by driver like pipeline.cache\n"
        "            const auto cache_root = rdna3_silver_exp ? silver_rdna3_exp_dir : i4root;\n"
        "            std::filesystem::create_directories(writable_under(data, cache_root / \"pipeline-binaries\"), ec);\n"
        "            if (!ec) int4_cfg[\"NR_I4_CACHE\"] = writable_under(data, cache_root / \"pipeline-binaries\").string();\n"
        "            const auto t = slurp(i4settings.string());\n"
        "            nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);\n"
        "            nr::logf(\"[nr] CC_SILVER_AARDWOLD_OPTIMIZED (layers: %s) (%s)\", nr::layers_word(level), int4_from);\n"
        "        }\n"
        "    }",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "        const int want = nr::network_with_layers(nr::kSmallFp8Optimized, lv);\n"
        "        bool perf = want != nr::kSmallFp8Optimized, ultra = want == nr::kSmallFp8OptimizedUltra;\n"
        "        std::error_code ec;\n"
        "        if (perf && (!std::filesystem::is_regular_file(sroot / \"shaders\" / \"vit-kv-pool.txt\", ec) ||\n"
        "                     !std::filesystem::is_directory(sroot / \"shaders\" / \"temporal\", ec))) {\n"
        "            nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED (layers: performance) requested but dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/ is \"\n"
        "                     \"incomplete: quality\");\n"
        "            impl_->network_note = \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/ is incomplete\";\n"
        "            perf = ultra = false;\n"
        "        }\n"
        "#if NR_INT4\n"
        "        if (ultra) {\n"
        "            const std::filesystem::path uroot = data / \"CC_SMALL_FP8_OPTIMIZED-ultra\", uweights = data / \"CC_SMALL_FP8_OPTIMIZED_INT4.bin\";\n"
        "            const char* missing = !installed ? \"not an installed tree\"\n"
        "                : !std::filesystem::is_directory(uroot / \"shaders\" / \"temporal\", ec) || !std::filesystem::is_directory(uroot / \"vit\", ec) ||\n"
        "                          !std::filesystem::is_regular_file(uroot / \"settings.txt\", ec) ? \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra/ is incomplete\"\n"
        "                : !std::filesystem::is_regular_file(uweights, ec) ? \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin is missing (run install.ps1 again)\"\n"
        "                : aco_rdna3 ? \"its int4 layers do not run on RDNA3 / RDNA3.5 yet\"\n"
        "                : nr::binary::directory().empty() || !nr::binary::enabled(host.device) ? \"ACO Mode is off or pipeline binaries are unavailable\"\n"
        "                : !std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec) ? \"the ACO INT4 records are missing\"\n"
        "                : nullptr;\n"
        "            if (missing) {\n"
        "                nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED (layers: ultra performance) requested but %s: performance\", missing);\n"
        "                impl_->network_note = missing;\n"
        "                ultra = false;\n"
        "            } else {\n"
        "                int4 = true; i4root = uroot; i4spv = uroot / \"shaders\"; i4weights = uweights;\n"
        "                int4_cfg.clear();\n"
        "                int4_cfg[\"NR_I4_DIR\"] = (i4root / \"vit\").string();\n"
        "                int4_cfg[\"NR_I4_WEIGHTS\"] = i4weights.string();\n"
        "                // at rasters padded only from the image's edge (1440p class) the later ViT blocks' own tables and weights\n"
        "                // (nr_graph.cpp g_vit_sink); without them the int4 layers stay off there and Performance runs\n"
        "                const std::filesystem::path sweights = data / \"CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin\";\n"
        "                if (std::filesystem::is_directory(i4root / \"vit-sink\", ec) && std::filesystem::is_regular_file(sweights, ec)) {\n"
        "                    int4_cfg[\"NR_I4_DIR_SINK\"] = (i4root / \"vit-sink\").string();\n"
        "                    int4_cfg[\"NR_I4_WEIGHTS_SINK\"] = sweights.string();\n"
        "                } else {\n"
        "                    nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED ultra performance: no int4 weights for 1440p-class frames \"\n"
        "                             \"(CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin; run install.ps1 again): Performance there\");\n"
        "                }\n"
        "                std::filesystem::create_directories(writable_under(data, i4root / \"pipeline-binaries\"), ec);\n"
        "                if (!ec) int4_cfg[\"NR_I4_CACHE\"] = writable_under(data, i4root / \"pipeline-binaries\").string();\n"
        "                const auto t = slurp((i4root / \"settings.txt\").string());\n"
        "                nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);\n"
        "            }\n"
        "        }\n"
        "        impl_->int4 = int4;\n"
        "#else\n"
        "        ultra = false;\n"
        "#endif\n"
        "        nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED (layers: %s)\", ultra ? \"ultra performance\" : perf ? \"performance\" : \"quality\");\n"
        "        impl_->small_fp8_performance = perf;\n"
        "        impl_->small_fp8_ultra = ultra;\n"
        "        impl_->layers = ultra ? nr::kLayersUltra : perf ? nr::kLayersPerformance : nr::kLayersQuality;",
        "        const int want = nr::network_with_layers(nr::kSmallFp8Optimized, lv);\n"
        "        bool perf = want != nr::kSmallFp8Optimized;\n"
        "        bool ultra = want == nr::kSmallFp8OptimizedUltra || want == nr::kSmallFp8OptimizedExperimental;\n"
        "        bool small_exp = want == nr::kSmallFp8OptimizedExperimental;\n"
        "        std::error_code ec;\n"
        "        if (perf && (!std::filesystem::is_regular_file(sroot / \"shaders\" / \"vit-kv-pool.txt\", ec) ||\n"
        "                     !std::filesystem::is_directory(sroot / \"shaders\" / \"temporal\", ec))) {\n"
        "            nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED (layers: performance) requested but %s is incomplete: quality\", sroot.string().c_str());\n"
        "            impl_->network_note = \"CC_SMALL_FP8_OPTIMIZED-performance/ is incomplete\";\n"
        "            perf = ultra = small_exp = false;\n"
        "        }\n"
        "#if NR_INT4\n"
        "        if (ultra) {\n"
        "            const std::filesystem::path uroot = data / \"CC_SMALL_FP8_OPTIMIZED-ultra\", uweights = data / \"CC_SMALL_FP8_OPTIMIZED_INT4.bin\";\n"
        "            const std::filesystem::path u_exp_root = std::filesystem::path(aco) / \"CC_SMALL_FP8_OPTIMIZED-experimental\";\n"
        "            const std::filesystem::path ush = (aco_rdna3 ? (small_exp ? u_exp_root : std::filesystem::path(aco) / uroot.filename()) : uroot) / \"shaders\";\n"
        "            const char* missing = !installed ? \"not an installed tree\"\n"
        "                : small_exp && !aco_rdna3 ? \"experimental ultra performance is RDNA3-only (use Ultra Performance on RDNA4)\"\n"
        "                : !std::filesystem::is_directory(ush / \"temporal\", ec) || !std::filesystem::is_directory(uroot / \"vit\", ec) ||\n"
        "                          !std::filesystem::is_regular_file(uroot / \"settings.txt\", ec) ||\n"
        "                          (aco_rdna3 && !std::filesystem::is_regular_file(ush / \"vit-int4.txt\", ec))\n"
        "                  ? (small_exp ? \"dlssnr-amd/aco/rdna3/CC_SMALL_FP8_OPTIMIZED-experimental/ is incomplete\" : \"CC_SMALL_FP8_OPTIMIZED-ultra/ is incomplete\")\n"
        "                : !std::filesystem::is_regular_file(uweights, ec) ? \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin is missing (run install.ps1 again)\"\n"
        "                : nr::binary::directory().empty() || !nr::binary::enabled(host.device) ? \"ACO Mode is off or pipeline binaries are unavailable\"\n"
        "                : !std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec) ? \"the ACO INT4 records are missing\"\n"
        "                : nullptr;\n"
        "            if (missing) {\n"
        "                nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED (layers: %s) requested but %s: performance\",\n"
        "                         small_exp ? \"experimental ultra performance\" : \"ultra performance\", missing);\n"
        "                impl_->network_note = missing;\n"
        "                ultra = small_exp = false;\n"
        "            } else {\n"
        "                int4 = true; i4root = uroot; i4spv = ush; i4weights = uweights;\n"
        "                int4_cfg.clear();\n"
        "                int4_cfg[\"NR_I4_DIR\"] = (i4root / \"vit\").string();\n"
        "                int4_cfg[\"NR_I4_WEIGHTS\"] = i4weights.string();\n"
        "                // at rasters padded only from the image's edge (1440p class) the later ViT blocks' own tables and weights\n"
        "                // (nr_graph.cpp g_vit_sink); without them the int4 layers stay off there and Performance runs\n"
        "                const std::filesystem::path sweights = data / \"CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin\";\n"
        "                if (std::filesystem::is_directory(i4root / \"vit-sink\", ec) && std::filesystem::is_regular_file(sweights, ec)) {\n"
        "                    int4_cfg[\"NR_I4_DIR_SINK\"] = (i4root / \"vit-sink\").string();\n"
        "                    int4_cfg[\"NR_I4_WEIGHTS_SINK\"] = sweights.string();\n"
        "                } else {\n"
        "                    nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED ultra performance: no int4 weights for 1440p-class frames \"\n"
        "                             \"(CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin; run install.ps1 again): Performance there\");\n"
        "                }\n"
        "                const auto cache_root = small_exp ? u_exp_root : i4root;\n"
        "                std::filesystem::create_directories(writable_under(data, cache_root / \"pipeline-binaries\"), ec);\n"
        "                if (!ec) int4_cfg[\"NR_I4_CACHE\"] = writable_under(data, cache_root / \"pipeline-binaries\").string();\n"
        "                const auto t = slurp((i4root / \"settings.txt\").string());\n"
        "                nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);\n"
        "            }\n"
        "        }\n"
        "        impl_->int4 = int4;\n"
        "#else\n"
        "        ultra = small_exp = false;\n"
        "#endif\n"
        "        impl_->small_fp8_performance = perf;\n"
        "        impl_->small_fp8_ultra = ultra;\n"
        "        impl_->layers = small_exp ? nr::kLayersExperimentalUltra : ultra ? nr::kLayersUltra : perf ? nr::kLayersPerformance : nr::kLayersQuality;\n"
        "        nr::logf(\"[nr] CC_SMALL_FP8_OPTIMIZED (layers: %s)\", nr::layers_word(impl_->layers));",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "    if (int4)   // with the int4 layers: their own shaders and pipeline cache\n"
        "        for (size_t i = 0; i + 1 < arguments.size(); ++i) {\n"
        "            if (arguments[i] == \"--spv-dir\") arguments[i + 1] = i4spv.string();\n"
        "            if (arguments[i] == \"--pipeline-cache\") arguments[i + 1] = writable_under(data, i4root / \"pipeline.cache\").string();\n"
        "        }",
        "    if (int4) {   // with the int4 layers: their own shaders and pipeline cache\n"
        "        const auto cache_root = rdna3_silver_exp ? silver_rdna3_exp_dir\n"
        "                              : (small_fp8_optimized && impl_->layers == nr::kLayersExperimentalUltra)\n"
        "                                ? (std::filesystem::path(aco) / \"CC_SMALL_FP8_OPTIMIZED-experimental\")\n"
        "                                : i4root;\n"
        "        for (size_t i = 0; i + 1 < arguments.size(); ++i) {\n"
        "            if (arguments[i] == \"--spv-dir\") arguments[i + 1] = i4spv.string();\n"
        "            if (arguments[i] == \"--pipeline-cache\") arguments[i + 1] = writable_under(data, cache_root / \"pipeline.cache\").string();\n"
        "        }\n"
        "    }",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "    const int built = s.build(int(argv.size()), argv.data(), &prepared_plan);\n"
        "    if (built != (config.plan_only ? 4 : 0) || !s.missing.empty())\n"
        "        throw std::runtime_error(\"NR graph initialization failed\");\n"
        "    timer.mark(\"graph\");",
        "    const int built = s.build(int(argv.size()), argv.data(), &prepared_plan);\n"
        "    if (built != (config.plan_only ? 4 : 0) || !s.missing.empty())\n"
        "        throw std::runtime_error(\"NR graph initialization failed\");\n"
        "    if (rdna3_silver_exp && !config.plan_only) {\n"
        "        size_t selected = size_t(-1);\n"
        "        for (size_t i = 0; i < s.disp.size(); ++i) {\n"
        "            const auto& d = s.disp[i];\n"
        "            if (!d.s || d.s->block != 15 || d.s->layer != 0) continue;\n"
        "            if (selected != size_t(-1) || i >= s.steps.size() || d.kern != \"fswin256\")\n"
        "                throw std::runtime_error(\"Silver experimental: unexpected block 15 dispatch\");\n"
        "            selected = i;\n"
        "        }\n"
        "        if (selected == size_t(-1)) throw std::runtime_error(\"Silver experimental: missing block 15 dispatch\");\n"
        "        const auto& step = s.steps[selected];\n"
        "        PushFSwin push{};\n"
        "        if (step.push_bytes < sizeof(PushFSwin)) throw std::runtime_error(\"Silver experimental: short block 15 push\");\n"
        "        std::memcpy(&push, step.push, sizeof push);\n"
        "        std::vector<uint16_t> values(256 * 256);\n"
        "        const VkDeviceSize bytes = VkDeviceSize(values.size()) * 2;\n"
        "        std::ifstream wfile(nr::u8::path(silver_rdna3_exp_dir / \"width128.bin\"), std::ios::binary);\n"
        "        if (!wfile.read(reinterpret_cast<char*>(values.data()), std::streamsize(bytes)) || wfile.peek() != EOF)\n"
        "            throw std::runtime_error(\"Silver experimental: invalid width128.bin\");\n"
        "        const VkDeviceSize offset = VkDeviceSize(push.ct_off) * 2;\n"
        "        if (!config.share) {\n"
        "            if (offset + bytes > s.wgt_e.bytes) throw std::runtime_error(\"Silver experimental: student weight offset out of bounds\");\n"
        "            s.ctx.upload(s.wgt_e, offset, values.data(), bytes);\n"
        "            if (s.arenas) {\n"
        "                s.arenas->student_wgt_off = offset;\n"
        "                s.arenas->student_weights = std::move(values);\n"
        "            }\n"
        "        }\n"
        "        impl_->student_shader.create(s.ctx, (i4spv / \"g_fswin256_student.spv\").string(),\n"
        "                                     {s.act.handle, s.act.handle, s.wgt.handle, s.wgt.handle, s.wgt.handle, s.act.handle},\n"
        "                                     step.push_bytes);\n"
        "        impl_->student_step = selected;\n"
        "        nr::logf(\"[nr] [student] block 15 student ct_off=%u step=%zu\", push.ct_off, selected);\n"
        "    }\n"
        "    timer.mark(\"graph\");",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "        if (ctx.rdna3) {\n"
        "            std::array<uint16_t, 256> to_f16{};\n"
        "            for (int i = 0; i < 256; ++i) to_f16[size_t(i)] = tin::f_to_f16(tin::e4m3_to_f(uint8_t(i)));\n"
        "            std::vector<uint8_t> f16_buf(a->host_weights.size() * 2);\n"
        "            uint16_t* out = reinterpret_cast<uint16_t*>(f16_buf.data());\n"
        "            for (size_t i = 0; i < a->host_weights.size(); ++i) out[i] = to_f16[a->host_weights[i]];\n"
        "            ctx.upload(w_e, 0, f16_buf.data(), f16_buf.size());\n"
        "        }",
        "        if (ctx.rdna3) {\n"
        "            std::array<uint16_t, 256> to_f16{};\n"
        "            for (int i = 0; i < 256; ++i) to_f16[size_t(i)] = tin::f_to_f16(tin::e4m3_to_f(uint8_t(i)));\n"
        "            std::vector<uint8_t> f16_buf(a->host_weights.size() * 2);\n"
        "            uint16_t* out = reinterpret_cast<uint16_t*>(f16_buf.data());\n"
        "            for (size_t i = 0; i < a->host_weights.size(); ++i) out[i] = to_f16[a->host_weights[i]];\n"
        "            ctx.upload(w_e, 0, f16_buf.data(), f16_buf.size());\n"
        "            if (!a->student_weights.empty() && a->student_wgt_off + a->student_weights.size() * 2 <= w_e.bytes)\n"
        "                ctx.upload(w_e, a->student_wgt_off, a->student_weights.data(), a->student_weights.size() * 2);\n"
        "        }",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "            const auto& step = s.steps[i];\n"
        "            const nrvk::Kernel* use = step.k;",
        "            const auto& step = s.steps[i];\n"
        "            const nrvk::Kernel* use = (i == impl_->student_step && impl_->student_shader.pipeline) ? &impl_->student_shader : step.k;",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "        std::filesystem::path i4root = data / \"CC_SILVER_AARDWOLD_OPTIMIZED-balanced\";\n"
        "        // the int4 levels' SPIR-V: i4root's on RDNA4; RDNA3's own stand-ins in aco/rdna3/<level>/shaders (the tables -\n"
        "        // vit/, swin/, settings.txt - are i4root's on both, as the Vulkan runtime's i4spv)\n"
        "        const auto i4spv = [&] { return rdna3 ? std::filesystem::path(aco) / i4root.filename() / \"shaders\" : i4root / \"shaders\"; };",
        "        std::filesystem::path i4root = data / \"CC_SILVER_AARDWOLD_OPTIMIZED-balanced\";\n"
        "        std::filesystem::path i4spv_override;\n"
        "        // the int4 levels' SPIR-V: i4root's on RDNA4; RDNA3's own stand-ins in aco/rdna3/<level>/shaders\n"
        "        const auto i4spv = [&] { return !i4spv_override.empty() ? i4spv_override : rdna3 ? std::filesystem::path(aco) / i4root.filename() / \"shaders\" : i4root / \"shaders\"; };",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "                i4root = data / (level == nr::kLayersPerformance ? \"CC_SILVER_AARDWOLD_OPTIMIZED-performance\"\n"
        "                                 : level == nr::kLayersUltra ? \"CC_SILVER_AARDWOLD_OPTIMIZED-ultra\"\n"
        "                                 : \"CC_SILVER_AARDWOLD_OPTIMIZED-balanced\");\n"
        "                const auto i4weights = data / \"CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin\";\n"
        "                if (level >= nr::kLayersBalanced) {\n"
        "                    const std::string incomplete = \"dlssnr-amd/\" + i4root.filename().string() + \"/ is incomplete\";\n"
        "                    const char* missing = !std::filesystem::is_directory(i4spv() / \"temporal\", ec) || !std::filesystem::is_directory(i4root / \"vit\", ec) ||\n"
        "                                          !std::filesystem::is_regular_file(i4root / \"settings.txt\", ec) ? incomplete.c_str()\n"
        "                        : !std::filesystem::is_regular_file(i4weights, ec) ? \"dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin is missing\"\n"
        "                        : !std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec) ? \"the ACO INT4 records are missing\"\n"
        "                        : nullptr;\n"
        "                    if (missing) {\n"
        "                        out->note = std::string(\"optimized layers \") + nr::layers_word(level) + \" requested, but \" + missing + \": CC_SILVER_AARDWOLD_OPTIMIZED at quality\";\n"
        "                        level = nr::kLayersQuality;\n"
        "                    } else {\n"
        "                        int4 = true;\n"
        "                        int4_cfg[\"NR_I4_DIR\"] = (i4root / \"vit\").string();\n"
        "                        if (std::filesystem::is_directory(i4root / \"swin\", ec)) int4_cfg[\"NR_SWI4_DIR\"] = (i4root / \"swin\").string();\n"
        "                        int4_cfg[\"NR_I4_WEIGHTS\"] = i4weights.string();\n"
        "                        const auto t = slurp((i4root / \"settings.txt\").string());\n"
        "                        nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);\n"
        "                    }\n"
        "                }",
        "                const bool silver_exp = rdna3 && level == nr::kLayersExperimentalUltra;\n"
        "                const auto silver_exp_dir = std::filesystem::path(aco) / \"CC_SILVER_AARDWOLD_OPTIMIZED-experimental\";\n"
        "                i4root = data / (level == nr::kLayersPerformance || level == nr::kLayersExperimentalUltra ? \"CC_SILVER_AARDWOLD_OPTIMIZED-performance\"\n"
        "                                 : level == nr::kLayersUltra ? \"CC_SILVER_AARDWOLD_OPTIMIZED-ultra\"\n"
        "                                 : \"CC_SILVER_AARDWOLD_OPTIMIZED-balanced\");\n"
        "                if (silver_exp) i4spv_override = silver_exp_dir / \"shaders\";\n"
        "                const auto i4settings = (silver_exp ? silver_exp_dir : i4root) / \"settings.txt\";\n"
        "                const auto i4weights = data / \"CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin\";\n"
        "                if (level >= nr::kLayersBalanced) {\n"
        "                    const std::string incomplete = \"dlssnr-amd/\" + i4root.filename().string() + \"/ is incomplete\";\n"
        "                    const char* missing = (level == nr::kLayersExperimentalUltra && !rdna3) ? \"experimental ultra performance is RDNA3-only (use Ultra Performance on RDNA4)\"\n"
        "                        : silver_exp && (!std::filesystem::is_regular_file(silver_exp_dir / \"width128.bin\", ec) ||\n"
        "                                         !std::filesystem::is_regular_file(i4spv() / \"g_fswin256_student.spv\", ec) ||\n"
        "                                         !std::filesystem::is_regular_file(silver_exp_dir / \"block62.layer0.layer.attn_pos_bias.bin\", ec) ||\n"
        "                                         !std::filesystem::is_regular_file(silver_exp_dir / \"block63.layer0.layer.attn_pos_bias.bin\", ec))\n"
        "                          ? \"dlssnr-amd/aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED-experimental/ is incomplete\"\n"
        "                        : !std::filesystem::is_directory(i4spv() / \"temporal\", ec) || !std::filesystem::is_directory(i4root / \"vit\", ec) ||\n"
        "                                          !std::filesystem::is_regular_file(i4settings, ec) ? incomplete.c_str()\n"
        "                        : !std::filesystem::is_regular_file(i4weights, ec) ? \"dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin is missing\"\n"
        "                        : !std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec) ? \"the ACO INT4 records are missing\"\n"
        "                        : nullptr;\n"
        "                    if (missing) {\n"
        "                        out->note = std::string(\"optimized layers \") + nr::layers_word(level) + \" requested, but \" + missing + \": CC_SILVER_AARDWOLD_OPTIMIZED at quality\";\n"
        "                        level = nr::kLayersQuality;\n"
        "                        i4spv_override.clear();\n"
        "                    } else {\n"
        "                        int4 = true;\n"
        "                        int4_cfg[\"NR_I4_DIR\"] = (i4root / \"vit\").string();\n"
        "                        if (!silver_exp && std::filesystem::is_directory(i4root / \"swin\", ec)) int4_cfg[\"NR_SWI4_DIR\"] = (i4root / \"swin\").string();\n"
        "                        if (silver_exp) int4_cfg[\"NR_RDNA3_ATTN_DIR\"] = silver_exp_dir.string();\n"
        "                        int4_cfg[\"NR_I4_WEIGHTS\"] = i4weights.string();\n"
        "                        const auto t = slurp(i4settings.string());\n"
        "                        nr::int4_settings(std::string(t.begin(), t.end()), int4_cfg);\n"
        "                    }\n"
        "                }",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "                const int want = nr::network_with_layers(nr::kSmallFp8Optimized, lv);\n"
        "                bool perf = want != nr::kSmallFp8Optimized, ultra = want == nr::kSmallFp8OptimizedUltra;\n"
        "                if (perf && (!std::filesystem::is_regular_file(sroot / \"shaders\" / \"vit-kv-pool.txt\", ec) ||\n"
        "                             !std::filesystem::is_directory(sroot / \"shaders\" / \"temporal\", ec))) {\n"
        "                    out->note = \"CC_SMALL_FP8_OPTIMIZED performance, but dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-performance/ is incomplete: quality\";\n"
        "                    perf = ultra = false;\n"
        "                }\n"
        "#if NR_INT4\n"
        "                if (ultra) {\n"
        "                    const auto uroot = data / \"CC_SMALL_FP8_OPTIMIZED-ultra\", uweights = data / \"CC_SMALL_FP8_OPTIMIZED_INT4.bin\";\n"
        "                    const char* missing = rdna3 ? \"its int4 layers do not run on RDNA3 / RDNA3.5 yet\"\n"
        "                        : !std::filesystem::is_directory(uroot / \"shaders\" / \"temporal\", ec) || !std::filesystem::is_directory(uroot / \"vit\", ec) ||\n"
        "                                  !std::filesystem::is_regular_file(uroot / \"settings.txt\", ec) ? \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra/ is incomplete\"\n"
        "                        : !std::filesystem::is_regular_file(uweights, ec) ? \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin is missing\"\n"
        "                        : !std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec) ? \"the ACO INT4 records are missing\"\n"
        "                        : nullptr;\n"
        "                    if (missing) {\n"
        "                        out->note = std::string(\"CC_SMALL_FP8_OPTIMIZED ultra performance, but \") + missing + \": performance\";\n"
        "                        ultra = false;\n"
        "                    } else {",
        "                const int want = nr::network_with_layers(nr::kSmallFp8Optimized, lv);\n"
        "                bool perf = want != nr::kSmallFp8Optimized;\n"
        "                bool ultra = want == nr::kSmallFp8OptimizedUltra || want == nr::kSmallFp8OptimizedExperimental;\n"
        "                bool small_exp = want == nr::kSmallFp8OptimizedExperimental;\n"
        "                if (perf && (!std::filesystem::is_regular_file(sroot / \"shaders\" / \"vit-kv-pool.txt\", ec) ||\n"
        "                             !std::filesystem::is_directory(sroot / \"shaders\" / \"temporal\", ec))) {\n"
        "                    out->note = \"CC_SMALL_FP8_OPTIMIZED performance, but CC_SMALL_FP8_OPTIMIZED-performance/ is incomplete: quality\";\n"
        "                    perf = ultra = small_exp = false;\n"
        "                }\n"
        "#if NR_INT4\n"
        "                if (ultra) {\n"
        "                    const auto uroot = data / \"CC_SMALL_FP8_OPTIMIZED-ultra\", uweights = data / \"CC_SMALL_FP8_OPTIMIZED_INT4.bin\";\n"
        "                    const auto ush = (rdna3 ? std::filesystem::path(aco) / (small_exp ? \"CC_SMALL_FP8_OPTIMIZED-experimental\" : \"CC_SMALL_FP8_OPTIMIZED-ultra\") : uroot) / \"shaders\";\n"
        "                    const char* missing = (small_exp && !rdna3) ? \"experimental ultra performance is RDNA3-only (use Ultra Performance on RDNA4)\"\n"
        "                        : !std::filesystem::is_directory(ush / \"temporal\", ec) || !std::filesystem::is_directory(uroot / \"vit\", ec) ||\n"
        "                                  !std::filesystem::is_regular_file(uroot / \"settings.txt\", ec) ||\n"
        "                                  (rdna3 && !std::filesystem::is_regular_file(ush / \"vit-int4.txt\", ec))\n"
        "                          ? (small_exp ? \"dlssnr-amd/aco/rdna3/CC_SMALL_FP8_OPTIMIZED-experimental/ is incomplete\" : \"CC_SMALL_FP8_OPTIMIZED-ultra/ is incomplete\")\n"
        "                        : !std::filesystem::is_regular_file(uweights, ec) ? \"dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin is missing\"\n"
        "                        : !std::filesystem::is_directory(std::filesystem::path(aco) / \"int4/records\", ec) ? \"the ACO INT4 records are missing\"\n"
        "                        : nullptr;\n"
        "                    if (missing) {\n"
        "                        out->note = std::string(\"CC_SMALL_FP8_OPTIMIZED ultra performance, but \") + missing + \": performance\";\n"
        "                        ultra = small_exp = false;\n"
        "                    } else {\n"
        "                        i4spv_override = ush;",
    )
    runtime_cpp = edit(
        runtime_cpp,
        "#else\n"
        "                ultra = false;\n"
        "#endif\n"
        "                small_fp8_performance = perf;\n"
        "                level = ultra ? nr::kLayersUltra : perf ? nr::kLayersPerformance : nr::kLayersQuality;",
        "#else\n"
        "                ultra = small_exp = false;\n"
        "#endif\n"
        "                small_fp8_performance = perf;\n"
        "                level = small_exp ? nr::kLayersExperimentalUltra : ultra ? nr::kLayersUltra : perf ? nr::kLayersPerformance : nr::kLayersQuality;",
    )
    patched("nr_runtime.cpp", runtime_cpp)

    config_cpp = (PE / "nr_pe_config.cpp").read_text(encoding="utf-8")
    config_cpp = edit(
        config_cpp,
        "        {nr::kSmallFp8OptimizedPerformance, nr::kSmallFp8Optimized, nr::kSmallFp8, nr::kSilverAardwold}};     // kSmallFp8OptimizedUltra",
        "        {nr::kSmallFp8OptimizedPerformance, nr::kSmallFp8Optimized, nr::kSmallFp8, nr::kSilverAardwold},     // kSmallFp8OptimizedUltra\n"
        "        {nr::kSilverAardwoldOptimizedUltra, nr::kSilverAardwoldOptimizedPerformance, nr::kSilverAardwoldOptimized, nr::kSilverAardwold},   // kSilverAardwoldOptimizedExperimental\n"
        "        {nr::kSmallFp8OptimizedUltra, nr::kSmallFp8OptimizedPerformance, nr::kSmallFp8Optimized, nr::kSmallFp8}};                         // kSmallFp8OptimizedExperimental",
    )
    config_cpp = edit(
        config_cpp,
        "    int n = nr::network_with_levels(c, file_.silver_aardwold_layers, file_.small_fp8_layers);\n"
        "    if (n == nr::kSmallFp8OptimizedUltra && !available(n)) n = nr::kSmallFp8OptimizedPerformance;\n"
        "    if (n == nr::kSmallFp8OptimizedPerformance && !available(n)) return nr::kSmallFp8Optimized;\n"
        "    if (n == nr::kSilverAardwoldOptimizedUltra && !available(n)) n = nr::kSilverAardwoldOptimizedPerformance;",
        "    int n = nr::network_with_levels(c, file_.silver_aardwold_layers, file_.small_fp8_layers);\n"
        "    if (n == nr::kSmallFp8OptimizedExperimental && !available(n)) n = nr::kSmallFp8OptimizedUltra;\n"
        "    if (n == nr::kSmallFp8OptimizedUltra && !available(n)) n = nr::kSmallFp8OptimizedPerformance;\n"
        "    if (n == nr::kSmallFp8OptimizedPerformance && !available(n)) return nr::kSmallFp8Optimized;\n"
        "    if (n == nr::kSilverAardwoldOptimizedExperimental && !available(n)) n = nr::kSilverAardwoldOptimizedUltra;\n"
        "    if (n == nr::kSilverAardwoldOptimizedUltra && !available(n)) n = nr::kSilverAardwoldOptimizedPerformance;",
    )
    patched("nr_pe_config.cpp", config_cpp)
    bridge_hpp = m9_source(PE / "nr_pe_bridge.hpp")
    bridge_hpp = edit(
        bridge_hpp,
        "    const void* device{};   // the D3D device that created the D3D side (its resources are not another's)",
        "    const void* device{};   // the D3D device that created the D3D side (its resources are not another's)\n"
        "    void* heap_pool{};      // non-null when placed inside a Device shared heap pool\n"
        "    uint64_t heap_offset{};\n"
        "    uint64_t heap_size{};",
    )
    bridge_hpp = edit(
        bridge_hpp,
        "    struct Buried { IUnknown* d3d; uint64_t mark; IUnknown* queue; };   // `mark` on `queue`'s shared fence",
        "    struct HeapPool;\n"
        "    struct Buried {\n"
        "        IUnknown* d3d;\n"
        "        uint64_t mark;\n"
        "        IUnknown* queue;\n"
        "        HeapPool* heap_pool{};\n"
        "        uint64_t heap_offset{};\n"
        "        uint64_t heap_size{};\n"
        "    };   // `mark` on `queue`'s shared fence",
    )
    bridge_hpp = edit(
        bridge_hpp,
        "    bool import_image(HANDLE handle, VkExternalMemoryHandleTypeFlagBits type, uint32_t width, uint32_t height,\n"
        "                      VkFormat format, bool storage, Image* out, std::string* why);",
        "    std::mutex pool_mutex_;\n"
        "    std::vector<std::unique_ptr<HeapPool>> pools_;\n"
        "    bool create_d3d12_pooled(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format,\n"
        "                             VkFormat vk, bool storage, Image* out, std::string* why);\n"
        "    void release_pool_region(HeapPool* pool, uint64_t offset, uint64_t size);\n"
        "    void sweep_buried();\n"
        "    bool import_image(HANDLE handle, VkExternalMemoryHandleTypeFlagBits type, uint32_t width, uint32_t height,\n"
        "                      VkFormat format, bool storage, Image* out, std::string* why);",
    )
    patched("nr_pe_bridge.hpp", bridge_hpp)
    # Compile all consumers of the bridge class with the generated header.
    patched("nr_pe_vkdevice.cpp", (PE / "nr_pe_vkdevice.cpp").read_text(encoding="utf-8"))
    model = (PE / "nr_dlssnr_model.cpp").read_text(encoding="utf-8")
    model = edit(model, '#include "nr_dlssnr_model.hpp"',
                 '#include "nr_dlssnr_model.hpp"\n#include "nr_core_extensions.h"\n#include <cstdio>\n#include <cwctype>\n#include <tlhelp32.h>\n'
                 'namespace nr::pe::bridge { void two_radeon_nr_shutdown_all(); }\n'
                 'namespace nr::pe::split { void two_radeon_nr_shutdown_all(); }')
    model = edit(model, "namespace nr::dlssnr {", """namespace nr::dlssnr {

static thread_local int two_radeon_nr_pre_history = -1, two_radeon_nr_new_noise = -1;
static thread_local float two_radeon_nr_post_history = -1.0f;
void two_radeon_nr_temporal(int pre, float post, int noise) {
    two_radeon_nr_pre_history = pre;
    two_radeon_nr_post_history = post;
    two_radeon_nr_new_noise = noise;
}""")
    sessions = "std::unique_ptr<nr::pe::Session> g_d3d12_session;"
    model = edit(model, sessions, "[[maybe_unused]] auto& two_radeon_nr_stats_lifetime = nr::pe::stats::store();\n" + sessions)
    controls = "    c.model_capture_allowed = in.model_capture_allowed;"
    model = edit(model, controls, controls + """
    if (two_radeon_nr_pre_history >= 0) c.pre_history = two_radeon_nr_pre_history != 0;
    if (two_radeon_nr_post_history >= 0.0f) c.history_strength = two_radeon_nr_post_history;
    if (two_radeon_nr_new_noise >= 0) {
        c.noise_every_frame = two_radeon_nr_new_noise != 0;
        c.seed_fixed = !c.noise_every_frame;
    }""")
    begin = model.index("int evaluate_d3d12(")
    end = model.index("\nvoid keep_caller_state()", begin)
    evaluate = model[begin:end]
    evaluate = edit(evaluate, "    if (!skipped && !seed_always) {",
                    """    if (two_radeon_nr_processing) {
        if (!skipped) {
            // Flush vkd3d-proton transfer batches before the upstream stages record raw Vulkan.
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            cmd->ResourceBarrier(1, &uav);
            if (two_radeon_nr_processing->mode == NrProcessing::Wilsjo2) {
                seed();
                auto settings = two_radeon_nr_processing_settings().wilsjo2;
                two_radeon_nr_processing_fast(settings, two_radeon_nr_processing->fast);
                settings.style = f->controls.style;
                settings.intensity = f->controls.intensity;
                settings.local_structure = f->controls.local_structure;
                settings.local_tone = f->controls.local_tone;
                settings.skin_structure = f->controls.skin_structure;
                settings.auto_mask = f->controls.automatic_mask;
                settings.pre_history = two_radeon_nr_pre_history != 0;
                settings.history_strength = two_radeon_nr_post_history < 0.0f ? 1.0f : two_radeon_nr_post_history;
                settings.noise_every_frame = two_radeon_nr_new_noise != 0;
                nr::pe::Session::Wilsjo2Frame wf;
                wf.settings = &settings;
                wf.preprocess = f->controls.preprocess;
                wf.at_present = (two_radeon_nr_processing->flags & NrProcessing::kFormB) != 0;
                wf.before_upscale = !wf.at_present;
                wf.fast_motion = resources.motion != nullptr;
                if (two_radeon_nr_hdr) {
                    if (wf.at_present) {
                        uint32_t w2e = two_radeon_nr_w2_present_encoding(
                            two_radeon_nr_hdr->colorSpace, (two_radeon_nr_hdr->flags & NrProcessing::kHdrColorSpaceKnown) != 0,
                            DXGI_FORMAT(two_radeon_nr_hdr->dxgiFormat));
                        if (!w2e) w2e = two_radeon_nr_hdr->presentEncoding;
                        wf.hdr = (w2e != 1u && w2e != 0u);
                        wf.pq_convert = (w2e == 2u);
                        wf.pre_exposure = 1.0f;
                        if (wf.hdr) {
                            settings.white_point_scale = 203.0f / 80.0f;
                            settings.white_point_source = 0;
                        }
                    } else {
                        wf.hdr = (two_radeon_nr_hdr->flags & NrProcessing::kHdrIsHdr) != 0;
                        wf.pq_convert = (two_radeon_nr_hdr->flags & NrProcessing::kHdrPqConvert) != 0;
                        wf.pre_exposure = two_radeon_nr_hdr->preExposure > 0.0f ? two_radeon_nr_hdr->preExposure : 1.0f;
                        wf.exposure = static_cast<ID3D12Resource*>(two_radeon_nr_hdr->exposureResource);
                        wf.exposure_state = static_cast<D3D12_RESOURCE_STATES>(two_radeon_nr_hdr->exposureState);
                    }
                }
                resources.wilsjo2 = &wf;
                ran = session.run_after(device, cmd, output, kOutputState, resources, f->controls);
                resources.wilsjo2 = nullptr;
            } else {
                nr::pe::Session::RenoDXFrame rf;
                rf.settings = two_radeon_nr_processing_settings().renodx.values;
                two_radeon_nr_processing_fast(rf.settings, two_radeon_nr_processing->fast);
                rf.settings.style = f->controls.style;
                rf.settings.intensity = f->controls.intensity;
                rf.settings.local_structure = f->controls.local_structure;
                rf.settings.local_tone = f->controls.local_tone;
                rf.settings.skin_structure = f->controls.skin_structure;
                rf.settings.auto_mask = f->controls.automatic_mask;
                rf.settings.noise_every_frame = two_radeon_nr_new_noise != 0;
                rf.settings.pre_history = two_radeon_nr_pre_history != 0;
                rf.settings.post_history = two_radeon_nr_post_history < 0.0f ? 1.0f : two_radeon_nr_post_history;
                rf.preprocess = f->controls.preprocess;
                rf.after_upscale = (two_radeon_nr_processing->flags & NrProcessing::kFormB) != 0;
                rf.fast_motion_available = resources.motion != nullptr;
                if (two_radeon_nr_hdr) {
                    if (rf.after_upscale) {
                        uint32_t enc = two_radeon_nr_present_encoding(
                            rf.settings, two_radeon_nr_hdr->colorSpace,
                            (two_radeon_nr_hdr->flags & NrProcessing::kHdrColorSpaceKnown) != 0,
                            DXGI_FORMAT(two_radeon_nr_hdr->dxgiFormat));
                        if (!enc) enc = two_radeon_nr_hdr->presentEncoding;
                        rf.present = enc ? enc : 1u;
                        rf.present_white_nits = two_radeon_nr_present_white_of(rf.settings, two_radeon_nr_hdr->windowsWhiteNits);
                        rf.hdr_flag = (rf.present == 3u);
                        rf.create_flags_known = false;
                    } else {
                        rf.present = 0u;
                        rf.hdr_flag = (two_radeon_nr_hdr->flags & NrProcessing::kHdrIsHdr) != 0;
                        rf.exposure = static_cast<ID3D12Resource*>(two_radeon_nr_hdr->exposureResource);
                        rf.exposure_state = static_cast<D3D12_RESOURCE_STATES>(two_radeon_nr_hdr->exposureState);
                        rf.pre_exposure = two_radeon_nr_hdr->preExposure > 0.0f ? two_radeon_nr_hdr->preExposure : 1.0f;
                        rf.exposure_scale = two_radeon_nr_hdr->exposureScale;
                        rf.auto_exposure = (two_radeon_nr_hdr->flags & NrProcessing::kHdrAutoExposure) != 0;
                        rf.create_flags_known = (two_radeon_nr_hdr->flags & NrProcessing::kHdrCreateFlagsKnown) != 0;
                    }
                } else {
                    // 2RadeonNR supplies an SDR editing proxy even when its storage is FP16.
                    rf.present = 1;
                    if (!rf.after_upscale) rf.settings.present_guides = 0;
                }
                ran = session.run_renodx(device, cmd, output, kOutputState, resources,
                                         f->controls, color, kColorState, rf);
                if (!ran) seed();
            }
        } else {
            seed();
        }
    } else if (!skipped && !seed_always) {""")
    evaluate = edit(evaluate, "    if (!ran) {\n        seed();",
                    "    if (!two_radeon_nr_processing && !ran) {\n        seed();")
    evaluate = edit(evaluate, "    g_last_error.clear();",
                    "    g_last_error.clear();\n    two_radeon_nr_produced_d3d12 = false;")
    evaluate = edit(evaluate, "        if (backend(frame)) {",
                    "        if (backend(frame)) {\n"
                    "            two_radeon_nr_produced_d3d12 = nr::pe::d3d12_passthrough::backend_produced();")
    evaluate = edit(evaluate, "        if (!ran && session.failed()) return",
                    "        two_radeon_nr_produced_d3d12 = ran;\n        if (!ran && session.failed()) return", count=2)
    evaluate = edit(evaluate, "    const char* why = ran ? nullptr",
                    "    two_radeon_nr_produced_d3d12 = ran;\n    const char* why = ran ? nullptr")
    status = """
#include "nr_processing_core.inl"

static thread_local bool two_radeon_nr_produced_d3d12 = false;
extern "C" __declspec(dllexport) unsigned TwoRadeonNrProducedOutputV1() noexcept {
    return two_radeon_nr_produced_d3d12 ? 1u : 0u;
}

extern "C" __declspec(dllexport) int TwoRadeonNrGetStatusV1(TwoRadeonNrStatus* out) {
    if (!out || out->size != sizeof(*out)) return 0;
    std::unique_lock<std::recursive_mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return 0;
    *out = {};
    out->size = sizeof(*out);
    if (!g_d3d12_session) return 1;
    const auto s = g_d3d12_session->state();
    if (s.aco_rdna3) out->flags |= kTwoRadeonNrRdn3;
    if (s.aco != 0 && !s.aco_rdna3) out->flags |= kTwoRadeonNrRdn4;
    if (s.building) out->flags |= kTwoRadeonNrBuilding;
    for (int i = 0; i < nr::kNetworkChoices; ++i)
        if (!s.unavailable[i].empty()) out->unavailableModels |= 1u << i;
    if (s.running_net >= 0)
        std::snprintf(out->running, sizeof(out->running), "%s", nr::network_label(s.running_net));
    if (s.want_net >= 0)
        std::snprintf(out->requested, sizeof(out->requested), "%s", nr::network_label(s.want_net));
    const std::string reason = !s.status.empty() ? s.status
        : (s.want_net >= 0 && s.want_net < nr::kNetworkChoices ? s.unavailable[s.want_net] : std::string());
    std::snprintf(out->reason, sizeof(out->reason), "%s", reason.c_str());
    return 1;
}

"""
    model = model[:begin] + status + evaluate + model[end:]
    model = edit(model, "void abandon_at_exit() {", """
void shutdown_d3d12() {
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        if (g_d3d12_session) g_d3d12_session->log_totals();
        g_split_d3d12.reset();
        g_d3d12_session.reset();
        g_last_error.clear();
    }
    nr::pe::split::two_radeon_nr_shutdown_all();
    nr::pe::bridge::two_radeon_nr_shutdown_all();
}

void abandon_at_exit() {""")
    patched("nr_dlssnr_model.cpp", model)

    ngx = (PE / "nr_ngx_core.cpp").read_text(encoding="utf-8")
    ngx = edit(ngx, '#include "nr_dlssnr_model.hpp"',
               '#include "nr_dlssnr_model.hpp"\n#include "nr_pe_bridge.hpp"\n'
               '#include <cmath>\n#include <vector>\n'
               'namespace nr::dlssnr { void shutdown_d3d12(); void two_radeon_nr_temporal(int, float, int); }\n'
               'namespace nr::pe::split { void abandon_at_exit(); }')
    eval_begin = ngx.index("NR_EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_EvaluateFeature(")
    eval_end = ngx.index("\n}", eval_begin)
    evaluate = ngx[eval_begin:eval_end]
    read_anchor = "    const int result ="
    evaluate = edit(evaluate, read_anchor, '''
    unsigned int on = 0;
    float strength = -1.0f, value = 0.0f;
    const int pre = r.uint("DLSSNR.2RadeonNR.PreHistory", &on) ? int(on != 0) : -1;
    const int noise = r.uint("DLSSNR.2RadeonNR.NewNoiseEveryFrame", &on) ? int(on != 0) : -1;
    if (r.real("DLSSNR.2RadeonNR.PostHistory", &value) && std::isfinite(value))
        strength = value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
    struct ResetTemporal {
        ~ResetTemporal() { nr::dlssnr::two_radeon_nr_temporal(-1, -1.0f, -1); }
    } clear_temporal;
    nr::dlssnr::two_radeon_nr_temporal(pre, strength, noise);
''' + read_anchor)
    ngx = ngx[:eval_begin] + evaluate + ngx[eval_end:]
    ngx = edit(ngx, """NR_EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_Shutdown(void) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_d3d12_inited = false;
    return NVSDK_NGX_Result_Success;
}""", """NR_EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_Shutdown(void) {
    {
        std::lock_guard<std::mutex> guard(g_feature_lock);
        std::vector<NgxFeature*> frames;
        for (auto* f : g_features)
            if (f->api == NgxFeature::Api::D3D12) frames.push_back(f);
        for (auto* f : frames) {
            g_features.erase(f);
            if (f->foreign) forwarder().release(f->foreign);
            else if (f->model) nr::dlssnr::release_d3d12(f->model);
            delete f;
        }
    }
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_d3d12_inited = false;
    }
    nr::dlssnr::shutdown_d3d12();
    return NVSDK_NGX_Result_Success;
}""")
    ngx = edit(ngx, "        nr::pe::fix_optiscaler();\n    }\n    return TRUE;",
               "        nr::pe::fix_optiscaler();\n    } else if (reason == DLL_PROCESS_DETACH && reserved) {\n"
               "        nr::pe::split::abandon_at_exit();\n"
               "        nr::dlssnr::abandon_at_exit();\n        nr::pe::bridge::Device::abandon_at_exit();\n"
               "    }\n    return TRUE;")
    patched("nr_ngx_core.cpp", ngx)

    bridge = m9_source(PE / "nr_pe_bridge.cpp")
    bridge = edit(
        bridge,
        '''Device::~Device() {
    // Process exit: the driver may already be gone; only what is certainly safe.
    if (device_) {
        vkDeviceWaitIdle(device_);
        for (auto& j : jobs_) if (j->fence) vkDestroyFence(device_, j->fence, nullptr);
        if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
        if (layout_pool_) vkDestroyCommandPool(device_, layout_pool_, nullptr);
        for (auto& t : timelines_) {
            if (t.semaphore) vkDestroySemaphore(device_, t.semaphore, nullptr);
            if (t.fence) t.fence->Release();
            if (t.owner) t.owner->Release();
        }
        nr::binary::forget(device_);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_) vkDestroyInstance(instance_, nullptr);
}''',
        '''struct Device::HeapPool {
    struct Block { uint64_t offset; uint64_t size; };
    ID3D12Device* d3d_device{};
    ID3D12Heap* d3d_heap{};
    VkDeviceMemory vk_memory{};
    uint64_t size_bytes{};
    uint32_t vk_memory_type{};
    uint32_t live_allocs{};
    std::vector<Block> free_blocks;

    bool alloc_block(uint64_t size, uint64_t align, uint64_t* out_off) {
        for (size_t i = 0; i < free_blocks.size(); ++i) {
            const Block blk = free_blocks[i];
            const uint64_t aligned = ((blk.offset + align - 1) / align) * align;
            if (aligned < blk.offset || aligned + size > blk.offset + blk.size) continue;
            const uint64_t tail_off = aligned + size;
            const uint64_t tail_sz = (blk.offset + blk.size) - tail_off;
            free_blocks.erase(free_blocks.begin() + long(i));
            if (tail_sz > 0) free_blocks.insert(free_blocks.begin() + long(i), {tail_off, tail_sz});
            if (aligned > blk.offset) free_blocks.insert(free_blocks.begin() + long(i), {blk.offset, aligned - blk.offset});
            *out_off = aligned;
            return true;
        }
        return false;
    }
};

Device::~Device() {
    // Process exit: the driver may already be gone; only what is certainly safe.
    if (device_) {
        vkDeviceWaitIdle(device_);
        for (auto& b : buried_) {
            if (b.d3d) b.d3d->Release();
        }
        buried_.clear();
        for (auto& p : pools_) {
            if (p->vk_memory) vkFreeMemory(device_, p->vk_memory, nullptr);
            if (p->d3d_heap) p->d3d_heap->Release();
        }
        pools_.clear();
        for (auto& j : jobs_) if (j->fence) vkDestroyFence(device_, j->fence, nullptr);
        if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
        if (layout_pool_) vkDestroyCommandPool(device_, layout_pool_, nullptr);
        for (auto& t : timelines_) {
            if (t.semaphore) vkDestroySemaphore(device_, t.semaphore, nullptr);
            if (t.fence) t.fence->Release();
            if (t.owner) t.owner->Release();
        }
        nr::binary::forget(device_);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_) vkDestroyInstance(instance_, nullptr);
}''',
    )
    bridge = edit(
        bridge,
        '''    if (!storage && !external_ok(vk, base, type, &dedicated)) {
        *why = "the driver cannot import a D3D12 texture of VkFormat " + std::to_string(unsigned(vk));
        return false;
    }''',
        '''    if (!storage && !external_ok(vk, base, type, &dedicated)) {
        *why = "the driver cannot import a D3D12 texture of VkFormat " + std::to_string(unsigned(vk));
        return false;
    }
    std::string pool_why;
    if (create_d3d12_pooled(device, width, height, format, vk, storage, out, &pool_why)) return true;
    static bool noted_pool_fallback = false;
    if (!noted_pool_fallback && !pool_why.empty()) {
        noted_pool_fallback = true;
        log("[nr] bridge: shared heap pool unavailable (%s); using per-resource shared handle", pool_why.c_str());
    }''',
    )
    bridge = edit(
        bridge,
        '''    hr = device->CreateSharedHandle(resource, nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr) || !handle) {
        resource->Release();
        *why = "could not share the D3D12 texture";
        return false;
    }''',
        '''    hr = device->CreateSharedHandle(resource, nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr) || !handle) {
        const DWORD gle = GetLastError();
        const HRESULT rem = device->GetDeviceRemovedReason();
        resource->Release();
        char text[192];
        std::snprintf(text, sizeof text,
                      "could not share the D3D12 texture (hr=0x%08lX handle=%p gle=%lu rem=0x%08lX dev=%p %ux%u fmt=%u flags=0x%x)",
                      (unsigned long)hr, handle, (unsigned long)gle, (unsigned long)rem, (void*)device,
                      width, height, unsigned(format), unsigned(desc.Flags));
        *why = text;
        return false;
    }''',
    )
    bridge = edit(
        bridge,
        '''void Device::bury(Image& image) {
    if (image.image) vkDestroyImage(device_, image.image, nullptr);
    if (image.memory) vkFreeMemory(device_, image.memory, nullptr);
    ID3D12Resource* r12 = nullptr;
    if (image.d3d && (FAILED(image.d3d->QueryInterface(IID_PPV_ARGS(&r12))) || !r12)) {
        image.d3d->Release();   // D3D10/11 keep a released resource alive for their own pending work
        image.d3d = nullptr;
    }
    if (r12) r12->Release();
    if (image.d3d) {
        std::lock_guard<std::mutex> guard(sync_mutex_);
        uint64_t mark = 0;
        for (auto& t : timelines_) if (t.owner == hand_over_queue_ && t.semaphore) mark = t.value;
        buried_.push_back({image.d3d, mark, hand_over_queue_});
    }
    image = Image{};
}

void Device::sweep_buried_locked() {
    for (size_t i = buried_.size(); i-- > 0;) {
        // each on the queue whose frames it was copied in (the hand-over may have moved since)
        bool known = false;
        const uint64_t completed = completed_locked(buried_[i].queue ? buried_[i].queue : hand_over_queue_, &known);
        if (known && (completed == UINT64_MAX || completed > buried_[i].mark)) {
            buried_[i].d3d->Release();
            buried_.erase(buried_.begin() + long(i));
        }
    }
}''',
        '''void Device::release_pool_region(HeapPool* pool, uint64_t offset, uint64_t size) {
    if (!pool || !size) return;
    std::lock_guard<std::mutex> guard(pool_mutex_);
    for (size_t idx = 0; idx < pools_.size(); ++idx) {
        if (pools_[idx].get() != pool) continue;
        if (pool->live_allocs > 0) --pool->live_allocs;
        auto& blocks = pool->free_blocks;
        auto it = blocks.begin();
        while (it != blocks.end() && it->offset < offset) ++it;
        it = blocks.insert(it, {offset, size});
        if (it + 1 != blocks.end() && it->offset + it->size == (it + 1)->offset) {
            it->size += (it + 1)->size;
            blocks.erase(it + 1);
        }
        if (it != blocks.begin() && (it - 1)->offset + (it - 1)->size == it->offset) {
            (it - 1)->size += it->size;
            blocks.erase(it);
        }
        if (pool->live_allocs == 0 && pools_.size() > 1) {
            if (pool->vk_memory && device_) vkFreeMemory(device_, pool->vk_memory, nullptr);
            if (pool->d3d_heap) pool->d3d_heap->Release();
            pools_.erase(pools_.begin() + long(idx));
        }
        return;
    }
}

void Device::sweep_buried() {
    std::lock_guard<std::mutex> guard(sync_mutex_);
    sweep_buried_locked();
}

bool Device::create_d3d12_pooled(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format,
                                 VkFormat vk, bool storage, Image* out, std::string* why) {
    static const bool enabled = [] {
        char value[2]{};
        const DWORD n = GetEnvironmentVariableA("NR_D3D12_HEAP_POOL", value, sizeof value);
        return !(n == 1 && value[0] == '0');
    }();
    if (!enabled) { *why = "disabled by NR_D3D12_HEAP_POOL=0"; return false; }

    sweep_buried();

    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &ext;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = vk; ci.extent = {width, height, 1};
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage vk_img = VK_NULL_HANDLE;
    if (vkCreateImage(device_, &ci, nullptr, &vk_img) != VK_SUCCESS) {
        *why = "vkCreateImage(D3D12_HEAP_BIT) failed";
        return false;
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, vk_img, &req);

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width; desc.Height = height; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.Format = format; desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = storage ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    const D3D12_RESOURCE_ALLOCATION_INFO rai = device->GetResourceAllocationInfo(0, 1, &desc);
    if (rai.SizeInBytes == 0 || rai.SizeInBytes == UINT64_MAX) {
        vkDestroyImage(device_, vk_img, nullptr);
        *why = "GetResourceAllocationInfo failed";
        return false;
    }
    const uint64_t alloc_size = std::max<uint64_t>(rai.SizeInBytes, req.size);
    const uint64_t alloc_align = std::max<uint64_t>({
        rai.Alignment ? rai.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
        req.alignment ? req.alignment : 1ULL,
        uint64_t(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT),
    });

    HeapPool* chosen_pool = nullptr;
    uint64_t alloc_offset = 0;
    {
        std::lock_guard<std::mutex> guard(pool_mutex_);
        for (auto& p : pools_) {
            if (p->d3d_device != device) continue;
            if (((1u << p->vk_memory_type) & req.memoryTypeBits) == 0) continue;
            if (p->alloc_block(alloc_size, alloc_align, &alloc_offset)) {
                ++p->live_allocs;
                chosen_pool = p.get();
                break;
            }
        }
        if (!chosen_pool) {
            const uint64_t min_mb = ((alloc_size + (1ULL << 20) - 1) / (1ULL << 20)) * (1ULL << 20);
            const uint64_t cands[] = {
                std::max<uint64_t>(256ULL << 20, min_mb),
                std::max<uint64_t>(128ULL << 20, min_mb),
                std::max<uint64_t>(64ULL << 20, min_mb),
            };
            for (size_t ci_sz = 0; ci_sz < 3 && !chosen_pool; ++ci_sz) {
                if (ci_sz > 0 && cands[ci_sz] == cands[ci_sz - 1]) continue;
                D3D12_HEAP_DESC hd{};
                hd.SizeInBytes = cands[ci_sz];
                hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
                hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                hd.Flags = D3D12_HEAP_FLAG_SHARED;
                ID3D12Heap* d3d_heap = nullptr;
                HRESULT hhr = device->CreateHeap(&hd, IID_PPV_ARGS(&d3d_heap));
                if (FAILED(hhr) || !d3d_heap) {
                    char msg[96];
                    std::snprintf(msg, sizeof msg, "CreateHeap(%lluMB)=0x%08lX",
                                  (unsigned long long)(hd.SizeInBytes >> 20), (unsigned long)hhr);
                    *why = msg;
                    continue;
                }
                HANDLE sh = nullptr;
                HRESULT shr = device->CreateSharedHandle(d3d_heap, nullptr, GENERIC_ALL, nullptr, &sh);
                if (FAILED(shr) || !sh) {
                    d3d_heap->Release();
                    char msg[96];
                    std::snprintf(msg, sizeof msg, "CreateSharedHandle(heap)=0x%08lX", (unsigned long)shr);
                    *why = msg;
                    break;
                }
                VkMemoryWin32HandlePropertiesKHR hp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
                const VkResult pr = get_handle_properties_(device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT, sh, &hp);
                if (pr != VK_SUCCESS || !hp.memoryTypeBits) {
                    CloseHandle(sh);
                    d3d_heap->Release();
                    *why = "vkGetMemoryWin32HandlePropertiesKHR(D3D12_HEAP_BIT) failed (" + std::to_string(int(pr)) + ")";
                    break;
                }
                const uint32_t bits = req.memoryTypeBits & hp.memoryTypeBits;
                uint32_t type_index = memory_.memoryTypeCount;
                for (uint32_t i = 0; i < memory_.memoryTypeCount && type_index == memory_.memoryTypeCount; ++i)
                    if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                        type_index = i;
                for (uint32_t i = 0; i < memory_.memoryTypeCount && type_index == memory_.memoryTypeCount; ++i)
                    if (bits & (1u << i)) type_index = i;
                if (type_index == memory_.memoryTypeCount) {
                    CloseHandle(sh);
                    d3d_heap->Release();
                    *why = "no compatible Vulkan memory type for D3D12_HEAP_BIT";
                    break;
                }
                VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
                imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT;
                imp.handle = sh;
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                mai.pNext = &imp;
                mai.allocationSize = hd.SizeInBytes;
                mai.memoryTypeIndex = type_index;
                VkDeviceMemory vk_mem = VK_NULL_HANDLE;
                const VkResult ar = vkAllocateMemory(device_, &mai, nullptr, &vk_mem);
                CloseHandle(sh);
                if (ar != VK_SUCCESS || !vk_mem) {
                    d3d_heap->Release();
                    *why = "vkAllocateMemory(D3D12_HEAP_BIT) failed (" + std::to_string(int(ar)) + ")";
                    break;
                }
                auto np = std::make_unique<HeapPool>();
                np->d3d_device = device;
                np->d3d_heap = d3d_heap;
                np->vk_memory = vk_mem;
                np->size_bytes = hd.SizeInBytes;
                np->vk_memory_type = type_index;
                np->free_blocks.push_back({0, hd.SizeInBytes});
                np->alloc_block(alloc_size, alloc_align, &alloc_offset);
                np->live_allocs = 1;
                chosen_pool = np.get();
                pools_.push_back(std::move(np));
                log("[nr] bridge: shared D3D12 heap pool %llu MB ready (dev=%p memType=%u pools=%zu)",
                    (unsigned long long)(hd.SizeInBytes >> 20), (void*)device, type_index, pools_.size());
            }
        }
    }

    if (!chosen_pool) {
        vkDestroyImage(device_, vk_img, nullptr);
        if (why->empty()) *why = "shared heap pool exhausted";
        return false;
    }

    ID3D12Resource* resource = nullptr;
    const HRESULT phr = device->CreatePlacedResource(chosen_pool->d3d_heap, alloc_offset, &desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(phr) || !resource) {
        release_pool_region(chosen_pool, alloc_offset, alloc_size);
        vkDestroyImage(device_, vk_img, nullptr);
        char msg[96];
        std::snprintf(msg, sizeof msg, "CreatePlacedResource=0x%08lX", (unsigned long)phr);
        *why = msg;
        return false;
    }
    const VkResult br = vkBindImageMemory(device_, vk_img, chosen_pool->vk_memory, alloc_offset);
    if (br != VK_SUCCESS) {
        resource->Release();
        release_pool_region(chosen_pool, alloc_offset, alloc_size);
        vkDestroyImage(device_, vk_img, nullptr);
        *why = "vkBindImageMemory(pool) failed (" + std::to_string(int(br)) + ")";
        return false;
    }
    if (!initial_layout(vk_img, why)) {
        resource->Release();
        release_pool_region(chosen_pool, alloc_offset, alloc_size);
        vkDestroyImage(device_, vk_img, nullptr);
        return false;
    }
    out->d3d = resource;
    out->dxgi = format;
    out->image = vk_img;
    out->memory = VK_NULL_HANDLE;
    out->format = vk;
    out->usage = ci.usage;
    out->width = width;
    out->height = height;
    out->storage = storage;
    out->device = device;
    out->heap_pool = chosen_pool;
    out->heap_offset = alloc_offset;
    out->heap_size = alloc_size;
    return true;
}

void Device::bury(Image& image) {
    if (image.image) vkDestroyImage(device_, image.image, nullptr);
    if (image.memory) vkFreeMemory(device_, image.memory, nullptr);
    ID3D12Resource* r12 = nullptr;
    if (image.d3d && (FAILED(image.d3d->QueryInterface(IID_PPV_ARGS(&r12))) || !r12)) {
        image.d3d->Release();   // D3D10/11 keep a released resource alive for their own pending work
        image.d3d = nullptr;
    }
    if (r12) r12->Release();
    if (image.d3d) {
        std::lock_guard<std::mutex> guard(sync_mutex_);
        uint64_t mark = 0;
        for (auto& t : timelines_) if (t.owner == hand_over_queue_ && t.semaphore) mark = t.value;
        buried_.push_back({image.d3d, mark, hand_over_queue_,
                           static_cast<HeapPool*>(image.heap_pool), image.heap_offset, image.heap_size});
    } else if (image.heap_pool) {
        release_pool_region(static_cast<HeapPool*>(image.heap_pool), image.heap_offset, image.heap_size);
    }
    image = Image{};
}

void Device::sweep_buried_locked() {
    for (size_t i = buried_.size(); i-- > 0;) {
        // each on the queue whose frames it was copied in (the hand-over may have moved since)
        bool known = false;
        const uint64_t completed = completed_locked(buried_[i].queue ? buried_[i].queue : hand_over_queue_, &known);
        if (known && (completed == UINT64_MAX || completed > buried_[i].mark)) {
            buried_[i].d3d->Release();
            if (buried_[i].heap_pool) {
                release_pool_region(buried_[i].heap_pool, buried_[i].heap_offset, buried_[i].heap_size);
            }
            buried_.erase(buried_.begin() + long(i));
        }
    }
}''',
    )
    bridge = edit(
        bridge,
        '''void Device::destroy(Image& image) {
    if (image.image) vkDestroyImage(device_, image.image, nullptr);
    if (image.memory) vkFreeMemory(device_, image.memory, nullptr);
    if (image.d3d) image.d3d->Release();
    image = Image{};
}''',
        '''void Device::destroy(Image& image) {
    if (image.image) vkDestroyImage(device_, image.image, nullptr);
    if (image.memory) vkFreeMemory(device_, image.memory, nullptr);
    if (image.d3d) image.d3d->Release();
    if (image.heap_pool) release_pool_region(static_cast<HeapPool*>(image.heap_pool), image.heap_offset, image.heap_size);
    image = Image{};
}''',
    )
    anchor = "void Device::abandon_at_exit() {"
    bridge = edit(bridge, anchor, """void two_radeon_nr_shutdown_all() {
    std::lock_guard<std::mutex> lock(g_device_mutex);
    g_own_device.store(VK_NULL_HANDLE);
    g_adapters.clear();
}

""" + anchor)
    patched("nr_pe_bridge.cpp", bridge)

    split = m9_source(PE / "nr_pe_d3d12split.cpp")
    split = edit(split, "std::atomic<int> g_held_count{0};",
                 "std::atomic<int> g_held_count{0};\nstd::atomic<bool> g_exiting{false};")
    split = edit(split, "void forget_list(void* self) {",
                 "void forget_list(void* self) {\n    if (g_exiting.load(std::memory_order_acquire)) return;")
    split = edit(split, "    const ULONG left = orig_fn<ULONG(STDMETHODCALLTYPE*)(List*)>(self, kRelease)(self);",
                 "    const ULONG left = orig_fn<ULONG(STDMETHODCALLTYPE*)(List*)>(self, kRelease)(self);\n"
                 "    if (g_exiting.load(std::memory_order_acquire)) return left;")
    split = edit(split, "HRESULT STDMETHODCALLTYPE hk_Reset(List* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {",
                 "HRESULT STDMETHODCALLTYPE hk_Reset(List* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {\n"
                 "    if (g_exiting.load(std::memory_order_acquire))\n"
                 "        return orig_fn<HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*)>(self, kReset)(self, allocator, pso);")
    split = edit(split, "    const PFN_Execute execute = execute_of(q);",
                 "    const PFN_Execute execute = execute_of(q);\n"
                 "    if (g_exiting.load(std::memory_order_acquire)) { execute(q, n, lists); return; }")
    split = edit(split, "    const HRESULT hr = create(d, mask, type, alloc, pso, riid, out);",
                 "    const HRESULT hr = create(d, mask, type, alloc, pso, riid, out);\n"
                 "    if (g_exiting.load(std::memory_order_acquire)) return hr;")
    anchor = "ID3D12CommandQueue* last_direct_queue() { return t_last_direct; }"
    split = edit(split, anchor, """void abandon_at_exit() {
    g_exiting.store(true, std::memory_order_release);
    g_pending.store(0, std::memory_order_release);
    g_held_count.store(0, std::memory_order_release);
    g_booked.store(false, std::memory_order_release);
    g_rt.active = 0;
}

void two_radeon_nr_shutdown_all() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (auto& p : g_rt.pairs) { p.from = nullptr; p.to = nullptr; }
    g_rt.active = 0;
    g_cuts.clear();
    g_pending.store(0, std::memory_order_release);
    g_held.clear();
    g_held_count.store(0, std::memory_order_release);
    g_recordings.clear();
    g_booked.store(false, std::memory_order_release);
    for (auto& c : g_conts) {
        if (c->list) c->list->Release();
        if (c->allocator) c->allocator->Release();
        if (c->device) c->device->Release();
    }
    g_conts.clear();
    for (auto& qf : g_queue_fences) {
        if (qf.fence) qf.fence->Release();
        if (qf.queue) qf.queue->Release();
    }
    g_queue_fences.clear();
    t_last_direct = nullptr;
    t_last_seen = nullptr;
}

""" + anchor)
    patched("nr_pe_d3d12split.cpp", split)

    crash = (PE / "nr_pe_crash.cpp").read_text(encoding="utf-8")
    anchor = "LONG CALLBACK on_exception(EXCEPTION_POINTERS* ep) {\n    LastErrorGuard guard;"
    crash = edit(crash, anchor, anchor + """
    static thread_local bool inside = false;
    if (inside) return EXCEPTION_CONTINUE_SEARCH;
    struct ReentryGuard {
        bool& active;
        explicit ReentryGuard(bool& value) : active(value) { active = true; }
        ~ReentryGuard() { active = false; }
    } reentry(inside);""")
    anchor = "void install_crash_watch(void* host_addr) {\n    if (handler) return;"
    crash = edit(crash, anchor, anchor + """
    char skip[8]{};
    if (GetEnvironmentVariableA("NR_NO_CRASH_WATCH", skip, sizeof skip) && skip[0] == '1') return;""")
    patched("nr_pe_crash.cpp", crash)

    stubs = STUBS.read_text(encoding="utf-8")
    stubs = edit(stubs, "void set_enabled(bool) {}", "uint32_t set_enabled(bool) { return ERROR_NOT_SUPPORTED; }")
    stubs = edit(stubs, "bool enabled() { return false; }",
                 "bool enabled() { return false; }\nbool fell_back_recently() { return false; }")
    patched("nr_clean_ngx_stubs.cpp", stubs)

    session_hpp = (PE / "nr_pe_session.hpp").read_text(encoding="utf-8")
    session_hpp = edit(session_hpp, "        float pre_exposure = 1.0f;\n    };",
                       "        float pre_exposure = 1.0f;\n"
                       "        ID3D12Resource* exposure = nullptr;\n"
                       "        D3D12_RESOURCE_STATES exposure_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;\n"
                       "        bool pq_convert = false;\n    };")
    patched("nr_pe_session.hpp", session_hpp)

    session_cpp = m9_source(PE / "nr_pe_session.cpp")
    session_cpp = edit(
        session_cpp,
        '''    log("[nr] bridge: twin %ux%u, DXGI format %u -> %u, VkFormat %u%s", w, h, unsigned(source_format), unsigned(format),
        unsigned(t.image.format), depth ? " (depth)" : "");''',
        '''    log("[nr] bridge: twin %ux%u, DXGI format %u -> %u, VkFormat %u%s [r=%p d12=%p]", w, h, unsigned(source_format),
        unsigned(format), unsigned(t.image.format), depth ? " (depth)" : "", resource, (const void*)d12);''',
    )
    session_cpp = edit(
        session_cpp,
        '''    ID3D12Device* owner = nullptr;
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&owner))) || !owner) { owner = rec.device; owner->AddRef(); }
    Twin* t = format == DXGI_FORMAT_UNKNOWN ? nullptr
            : twin_for(r, h.width, h.height, d.Format, depth, format, owner, nullptr, nullptr, &why);
    owner->Release();   // (the device outlives its resources; the twin keeps the pointer only to match by)
    if (!t) {
        thread_local std::string said;
        if (said != why) { said = why; log("[nr] bridge: a resource is not carried: %s", why.c_str()); }
        return h;
    }''',
        '''    ID3D12Device* owner = nullptr;
    const HRESULT owner_hr = r->GetDevice(IID_PPV_ARGS(&owner));
    if (FAILED(owner_hr) || !owner) { owner = rec.device; owner->AddRef(); }
    Twin* t = format == DXGI_FORMAT_UNKNOWN ? nullptr
            : twin_for(r, h.width, h.height, d.Format, depth, format, owner, nullptr, nullptr, &why);
    if (!t) {
        thread_local std::string said;
        if (said != why) {
            said = why;
            log("[nr] bridge: a resource is not carried: %s [r=%p rec=%p owner=%p getdev=0x%08lX %ux%u fmt=%u->%u flags=0x%x]",
                why.c_str(), (const void*)r, (const void*)rec.device, (const void*)owner,
                (unsigned long)owner_hr, h.width, h.height, unsigned(d.Format), unsigned(format), unsigned(d.Flags));
        }
        owner->Release();
        return h;
    }
    owner->Release();   // (the device outlives its resources; the twin keeps the pointer only to match by)''',
    )
    session_cpp = edit(session_cpp, "    bool w2_facts_known = false;",
                       "    bool w2_facts_known = false;\n    ColourFrame w2_exposure{};")
    session_cpp = edit(session_cpp,
                       "        if (resources.depth && fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))\n"
                       "            apply_guide_subrect(&engine.depth, resources.depth_subrect, \"depth\", &engine.depth_x, &engine.depth_y);",
                       "        if (resources.depth && fill(&engine.depth, s.lookup12(rec, resources.depth, resources.depth_state, false)))\n"
                       "            apply_guide_subrect(&engine.depth, resources.depth_subrect, \"depth\", &engine.depth_x, &engine.depth_y);\n"
                       "        s.w2_exposure = {};\n"
                       "        if (resources.wilsjo2->exposure) {\n"
                       "            const D3D12_RESOURCE_DESC ed = resources.wilsjo2->exposure->GetDesc();\n"
                       "            if (ed.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && ed.SampleDesc.Count == 1 && ed.DepthOrArraySize == 1) {\n"
                       "                ResourceHandle eh = s.lookup12(rec, resources.wilsjo2->exposure, resources.wilsjo2->exposure_state, false);\n"
                       "                if (eh.image && eh.format == VK_FORMAT_UNDEFINED) {\n"
                       "                    switch (eh.dxgi) {\n"
                       "                        case DXGI_FORMAT_R32_TYPELESS: eh.format = VK_FORMAT_R32_SFLOAT; break;\n"
                       "                        case DXGI_FORMAT_R16_TYPELESS: eh.format = VK_FORMAT_R16_SFLOAT; break;\n"
                       "                        case DXGI_FORMAT_R32G32B32A32_TYPELESS: eh.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;\n"
                       "                        default: break;\n"
                       "                    }\n"
                       "                }\n"
                       "                fill(&s.w2_exposure, eh);\n"
                       "            }\n"
                       "        }")
    session_cpp = edit(session_cpp, "        s.leave_list(device, list, rec);\n        return ran;",
                       "        s.w2_exposure = {};\n        s.leave_list(device, list, rec);\n        return ran;")
    session_cpp = edit(session_cpp, "    nr::wilsjo2::Surf motion() { return engine_.motion.image ? nr::wilsjo2::Surf{&engine_.motion} : nr::wilsjo2::Surf{}; }",
                       "    nr::wilsjo2::Surf motion() { return engine_.motion.image ? nr::wilsjo2::Surf{&engine_.motion} : nr::wilsjo2::Surf{}; }\n"
                       "    nr::wilsjo2::Surf exposure() { return s_.w2_exposure.image ? nr::wilsjo2::Surf{&s_.w2_exposure} : nr::wilsjo2::Surf{}; }")
    session_cpp = edit(session_cpp, "            } else if (x.h == &engine_.depth || x.h == &engine_.motion) {",
                       "            } else if (x.h == &engine_.depth || x.h == &engine_.motion || x.h == &s_.w2_exposure) {")
    session_cpp = edit(session_cpp,
                       "    if (wf.hdr && frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering() &&\n"
                       "        f==VK_FORMAT_A2B10G10R10_UNORM_PACK32) f=VK_FORMAT_R16G16B16A16_SFLOAT;",
                       "    if (wf.hdr && (wf.pq_convert || (frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering())) &&\n"
                       "        (f==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f==VK_FORMAT_A2R10G10B10_UNORM_PACK32)) f=VK_FORMAT_R16G16B16A16_SFLOAT;")
    session_cpp = edit(session_cpp,
                       "    if (wf.hdr && (colour.format==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || colour.format==VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&\n"
                       "        frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering()) {",
                       "    if (wf.hdr && (colour.format==VK_FORMAT_A2B10G10R10_UNORM_PACK32 || colour.format==VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&\n"
                       "        (wf.pq_convert || (frame_pair::PresentAge::active && frame_pair::PresentAge::active->gathering()))) {")
    session_cpp = edit(session_cpp,
                       "        if (!record_wilsjo2_flow(cmd,linear,e,net,wf,split,history)) return false;",
                       "        Session::Wilsjo2Frame wf_lin = wf; wf_lin.pq_convert = false;\n"
                       "        if (!record_wilsjo2_flow(cmd,linear,e,net,wf_lin,split,history)) return false;")
    session_cpp = edit(session_cpp, "    ff.motion = io.motion();",
                       "    ff.motion = io.motion();\n"
                       "    if (w2_exposure.image != VK_NULL_HANDLE) { ff.exposure = io.exposure(); ff.exposure_valid = true; }")
    session_cpp = edit(
        session_cpp,
        "        if (layer == nr::kSmallFp8OptimizedUltra && !net_switch.available(layer)) layer = nr::kSmallFp8OptimizedPerformance;\n"
        "        if (layer == nr::kSmallFp8OptimizedPerformance && !net_switch.available(layer)) layer = nr::kSmallFp8Optimized;\n"
        "        if (layer == nr::kSilverAardwoldOptimizedUltra && !net_switch.available(layer)) layer = nr::kSilverAardwoldOptimizedPerformance;",
        "        if (layer == nr::kSmallFp8OptimizedExperimental && !net_switch.available(layer)) layer = nr::kSmallFp8OptimizedUltra;\n"
        "        if (layer == nr::kSmallFp8OptimizedUltra && !net_switch.available(layer)) layer = nr::kSmallFp8OptimizedPerformance;\n"
        "        if (layer == nr::kSmallFp8OptimizedPerformance && !net_switch.available(layer)) layer = nr::kSmallFp8Optimized;\n"
        "        if (layer == nr::kSilverAardwoldOptimizedExperimental && !net_switch.available(layer)) layer = nr::kSilverAardwoldOptimizedUltra;\n"
        "        if (layer == nr::kSilverAardwoldOptimizedUltra && !net_switch.available(layer)) layer = nr::kSilverAardwoldOptimizedPerformance;",
    )
    session_cpp = edit(
        session_cpp,
        "        case nr::kSmallFp8OptimizedUltra: return {NR_MEM_SMALL};",
        "        case nr::kSmallFp8OptimizedUltra: case nr::kSmallFp8OptimizedExperimental: return {NR_MEM_SMALL};",
    )
    session_cpp = edit(
        session_cpp,
        "        case nr::kSilverAardwoldOptimizedUltra: return {NR_MEM_OPT_ULTRA};",
        "        case nr::kSilverAardwoldOptimizedUltra: case nr::kSilverAardwoldOptimizedExperimental: return {NR_MEM_OPT_ULTRA};",
    )
    session_cpp = edit(
        session_cpp,
        "    if (!net_switch.reason(nr::kSmallFp8Optimized).empty())\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, net_switch.reason(nr::kSmallFp8Optimized));\n"
        "    else if (rdna3)   // (no gfx11 builds of Performance's kernels in the package: \"install again\" would not help)\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, \"not on RDNA3 / RDNA3.5 yet\");\n"
        "    else if (!exists(xp_pool))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, \"not installed (run install.bat again)\");\n"
        "    if (!net_switch.reason(nr::kSmallFp8OptimizedPerformance).empty())\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, net_switch.reason(nr::kSmallFp8OptimizedPerformance));\n"
        "#if NR_INT4\n"
        "    else if (!exists(\"dlssnr-amd\\\\CC_SMALL_FP8_OPTIMIZED-ultra\\\\settings.txt\"))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its int4 layers are not installed (run install.bat again)\");\n"
        "    else if (!exists(\"dlssnr-amd\\\\CC_SMALL_FP8_OPTIMIZED_INT4.bin\"))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its int4 weights were not made at install (run install.bat again)\");\n"
        "#else\n"
        "    else\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its int4 layers are not in this build\");\n"
        "#endif",
        "    if (!net_switch.reason(nr::kSmallFp8Optimized).empty())\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, net_switch.reason(nr::kSmallFp8Optimized));\n"
        "    else if (!exists(xp_pool))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedPerformance, \"not installed (run install.bat again)\");\n"
        "    if (!net_switch.reason(nr::kSmallFp8OptimizedPerformance).empty())\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, net_switch.reason(nr::kSmallFp8OptimizedPerformance));\n"
        "#if NR_INT4\n"
        "    else if (rdna3 && !exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SMALL_FP8_OPTIMIZED-ultra\\\\shaders\\\\vit-int4.txt\"))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its RDNA3 int4 shaders are not installed\");\n"
        "    else if (!exists(\"dlssnr-amd\\\\CC_SMALL_FP8_OPTIMIZED-ultra\\\\settings.txt\"))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its int4 layers are not installed (run install.bat again)\");\n"
        "    else if (!exists(\"dlssnr-amd\\\\CC_SMALL_FP8_OPTIMIZED_INT4.bin\"))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its int4 weights were not made at install (run install.bat again)\");\n"
        "#else\n"
        "    else\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedUltra, \"its int4 layers are not in this build\");\n"
        "#endif\n"
        "    if (!rdna3)\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedExperimental, \"experimental ultra performance is RDNA3-only (use Ultra Performance on RDNA4)\");\n"
        "    else if (!net_switch.reason(nr::kSmallFp8OptimizedUltra).empty())\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedExperimental, net_switch.reason(nr::kSmallFp8OptimizedUltra));\n"
        "    else if (!exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SMALL_FP8_OPTIMIZED-experimental\\\\shaders\\\\vit-int4.txt\"))\n"
        "        net_switch.unavailable(nr::kSmallFp8OptimizedExperimental, \"its RDNA3 experimental ultra shaders are not installed\");",
    )
    session_cpp = edit(
        session_cpp,
        "    for (const auto& [lv, dir] : {std::pair<int, const char*>{nr::kSilverAardwoldOptimizedPerformance, \"dlssnr-amd\\\\CC_SILVER_AARDWOLD_OPTIMIZED-performance\\\\settings.txt\"},\n"
        "                                  std::pair<int, const char*>{nr::kSilverAardwoldOptimizedUltra, \"dlssnr-amd\\\\CC_SILVER_AARDWOLD_OPTIMIZED-ultra\\\\settings.txt\"}}) {\n"
        "        if (!net_switch.reason(nr::kSilverAardwoldOptimized).empty())\n"
        "            net_switch.unavailable(lv, net_switch.reason(nr::kSilverAardwoldOptimized));\n"
        "        else if (!exists(dir))\n"
        "            net_switch.unavailable(lv, \"not installed (run install.bat again)\");\n"
        "    }",
        "    for (const auto& [lv, dir] : {std::pair<int, const char*>{nr::kSilverAardwoldOptimizedPerformance, \"dlssnr-amd\\\\CC_SILVER_AARDWOLD_OPTIMIZED-performance\\\\settings.txt\"},\n"
        "                                  std::pair<int, const char*>{nr::kSilverAardwoldOptimizedUltra, \"dlssnr-amd\\\\CC_SILVER_AARDWOLD_OPTIMIZED-ultra\\\\settings.txt\"}}) {\n"
        "        if (!net_switch.reason(nr::kSilverAardwoldOptimized).empty())\n"
        "            net_switch.unavailable(lv, net_switch.reason(nr::kSilverAardwoldOptimized));\n"
        "        else if (!exists(dir))\n"
        "            net_switch.unavailable(lv, \"not installed (run install.bat again)\");\n"
        "    }\n"
        "    if (!rdna3)\n"
        "        net_switch.unavailable(nr::kSilverAardwoldOptimizedExperimental, \"experimental ultra performance is RDNA3-only (use Ultra Performance on RDNA4)\");\n"
        "    else if (!net_switch.reason(nr::kSilverAardwoldOptimized).empty())\n"
        "        net_switch.unavailable(nr::kSilverAardwoldOptimizedExperimental, net_switch.reason(nr::kSilverAardwoldOptimized));\n"
        "    else if (!exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\\\\settings.txt\") ||\n"
        "             !exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\\\\shaders\\\\g_fswin256_student.spv\") ||\n"
        "             !exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\\\\width128.bin\") ||\n"
        "             !exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\\\\block62.layer0.layer.attn_pos_bias.bin\") ||\n"
        "             !exists(\"dlssnr-amd\\\\aco\\\\rdna3\\\\CC_SILVER_AARDWOLD_OPTIMIZED-experimental\\\\block63.layer0.layer.attn_pos_bias.bin\"))\n"
        "        net_switch.unavailable(nr::kSilverAardwoldOptimizedExperimental, \"its RDNA3 experimental ultra assets/weights are not installed\");",
    )
    patched("nr_pe_session.cpp", session_cpp)

    pe_log_cpp = (PE / "nr_pe_log.cpp").read_text(encoding="utf-8")
    pe_log_cpp = edit(
        pe_log_cpp,
        "std::string resolve_folder() {\n"
        "    HMODULE self = self_module;\n"
        "    if (!self)\n"
        "        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |\n"
        "                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,\n"
        "                           reinterpret_cast<LPCSTR>(&resolve_folder), &self);\n"
        "    if (self) {\n"
        "        std::string folder = folder_of(self);\n"
        "        if (!folder.empty()) return folder;\n"
        "    }\n"
        "    // Last resort: the executable's own directory, which is where a drop-in\n"
        "    // module was copied to in the first place.\n"
        "    return folder_of(nullptr);\n"
        "}",
        "std::string unmirror_reframework_storage(std::string folder) {\n"
        "    while (folder.size() > 1 && (folder.back() == '\\\\' || folder.back() == '/')) folder.pop_back();\n"
        "    const auto slash = folder.find_last_of(\"\\\\/\");\n"
        "    if (slash == std::string::npos) return folder;\n"
        "    if (_stricmp(folder.c_str() + slash + 1, \"_storage_\") != 0) return folder;\n"
        "    const std::string parent = folder.substr(0, slash);\n"
        "    if (parent.empty()) return folder;\n"
        "    auto exists_u8 = [](const std::string& u8) {\n"
        "        wchar_t w[MAX_PATH * 4]{};\n"
        "        if (!MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, w, MAX_PATH * 4)) return false;\n"
        "        return GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;\n"
        "    };\n"
        "    if (exists_u8(parent + \"\\\\dlssnr-amd\") || exists_u8(parent + \"\\\\dlssnr_core.dll\"))\n"
        "        return parent;\n"
        "    return folder;\n"
        "}\n"
        "\n"
        "std::string resolve_folder() {\n"
        "    HMODULE self = self_module;\n"
        "    if (!self)\n"
        "        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |\n"
        "                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,\n"
        "                           reinterpret_cast<LPCSTR>(&resolve_folder), &self);\n"
        "    if (self) {\n"
        "        std::string folder = folder_of(self);\n"
        "        if (!folder.empty()) return unmirror_reframework_storage(std::move(folder));\n"
        "    }\n"
        "    // Last resort: the executable's own directory, which is where a drop-in\n"
        "    // module was copied to in the first place.\n"
        "    return unmirror_reframework_storage(folder_of(nullptr));\n"
        "}",
    )
    patched("nr_pe_log.cpp", pe_log_cpp)

def run(cmd):
    result = subprocess.run([str(x) for x in cmd], env=env, text=True, encoding="utf-8",
                            errors="replace", capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{' '.join(map(str, cmd))}\n{result.stdout}{result.stderr}")
    return result

if not (PE / "nr_ngx_core.cpp").is_file() or not (HEADERS / "registry/vk.xml").is_file():
    raise SystemExit("Pass the pinned hotfix checkout and Vulkan-Headers with --upstream and --vulkan-headers.")
prepare_sources()
CXX = MINGW_BIN / "g++.exe"
CC = MINGW_BIN / "gcc.exe"
OBJDUMP = MINGW_BIN / "objdump.exe"
env = os.environ.copy()
env["PATH"] = str(MINGW_BIN) + os.pathsep + env.get("PATH", "")
run([sys.executable, REPO / "windows/build/generate_device_chain.py", HEADERS, OUT / "nr_device_chain_sizes.hpp"])
arch = (REPO / "windows/build/arch/rdna4.sh").read_text(encoding="utf-8")
flags = re.search(r"NR_PRODUCT_DEFINES=\(\s*(.*?)\n\)", arch, re.S).group(1).split()
minhook = PROJECT / "third_party/minhook"
includes = [f"-I{x}" for x in (PATCHED, PROJECT / "src", Path(__file__).parent, HEADERS / "include", CORE, PE, OUT, minhook / "include")]
cxxflags = ["-std=c++17", "-O2", "-DNDEBUG", '-DNR_BUILD_STAMP="0.1.0-hotfix-2radeonnr+m9-selected"', "-DNR_INT4=1", *includes]
units = [(PATCHED / "nr_runtime.cpp", flags)]
units += [(CORE / f"{name}.cpp", []) for name in ("nr_native_plan", "nr_frame_reuse", "nr_wilsjo2")]
units += [(PE / f"{name}.cpp", []) for name in ("nr_pe_interop", "nr_vram_ledger", "nr_pe_renodx_route")]
units += [(PATCHED / f"{name}.cpp", []) for name in ("nr_pe_log", "nr_pe_config", "nr_renodx", "nr_screenshot", "nr_pe_vkdevice",
          "nr_pe_crash", "nr_pe_bridge", "nr_pe_d3d12split", "nr_pe_session", "nr_dlssnr_model", "nr_ngx_core")]
units.append((PATCHED / STUBS.name, []))
commands = [(OUT / f"{src.stem}.o", [CXX, *cxxflags, *extra, "-c", src]) for src, extra in units]
commands += [(OUT / f"mh_{src.stem}.o", [CC, "-O2", f"-I{minhook / 'include'}", "-c", src])
             for src in (minhook / "src" / unit for unit in
                         ("hook.c", "buffer.c", "trampoline.c", "hde/hde64.c"))]

def compile_unit(job):
    obj, argv = job
    stamp = obj.with_suffix(".cmd")
    key = hashlib.sha256("\0".join(map(str, argv)).encode("utf-8")).hexdigest()
    if (not obj.exists() or not stamp.exists() or stamp.read_text() != key or
            max(header_time, argv[-1].stat().st_mtime_ns) > obj.stat().st_mtime_ns):
        print(f"Compiling {obj.stem}", flush=True)
        run([*argv, "-o", obj])
        stamp.write_text(key)
    return obj

header_time = max(p.stat().st_mtime_ns for directory in (PATCHED, CORE, PE, PROJECT / "src")
                  for p in directory.glob("*.h*") if p.is_file())
processing_core = Path(__file__).with_name("nr_processing_core.inl")
header_time = max(header_time, processing_core.stat().st_mtime_ns)
with ThreadPoolExecutor(max_workers=5) as pool:
    objs = list(pool.map(compile_unit, commands))

ldflags = ["-ld3d12", "-ldxgi", "-lole32", "-lversion", "-static", "-static-libgcc", "-static-libstdc++"]

# 2. Probe undefined vk* symbols for lazy loading
probe = subprocess.run([str(CXX), "-shared", "-o", "NUL", *map(str, objs), *ldflags],
                       env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
probe_text = (probe.stdout or "") + "\n" + (probe.stderr or "")
vk_syms = sorted(set(re.findall(r"(?:undefined reference|more undefined references) to `_*?(vk[A-Za-z0-9_]+)'", probe_text))
                 | set(re.findall(r"(?:undefined reference|more undefined references) to `nr_vk_p_(vk[A-Za-z0-9_]+)'", probe_text)))
non_vk_errors = [line for line in probe_text.splitlines()
                 if "undefined reference" in line
                 and not re.search(r"to `_*?(?:vk|nr_vk_)[A-Za-z0-9_]+'", line)]
if non_vk_errors:
    print("NON-VK UNDEFINED REFERENCES:")
    for message in non_vk_errors:
        print(message.encode(sys.stdout.encoding or "utf-8", errors="replace").decode(sys.stdout.encoding or "utf-8"))
    sys.exit(1)

print(f"Found {len(vk_syms)} lazy Vulkan symbols")

# Generate vulkan_lazy.s and vulkan_lazy.c (matching windows/build/vulkan_lazy.sh)
s_lines = ["// Generated for clean 0.1.0-hotfix dlssnr_core.dll", "    .text"]
for sym in vk_syms:
    s_lines.append(f"    .globl {sym}\n{sym}:\n    jmp *nr_vk_p_{sym}(%rip)")
s_lines.append("    .data")
for sym in vk_syms:
    s_lines.append(f"    .globl nr_vk_p_{sym}\n    .align 8\nnr_vk_p_{sym}:\n    .quad nr_vk_unresolved")
(OUT / "vulkan_lazy.s").write_text("\n".join(s_lines) + "\n", encoding="utf-8")

inst_re = re.compile(
    r"^vk(CreateInstance|DestroyInstance|EnumerateInstance.*|EnumeratePhysicalDevice.*|"
    r"GetPhysicalDevice.*|CreateDevice|EnumerateDevice.*|GetInstanceProcAddr|GetDeviceProcAddr|"
    r"Create.*SurfaceKHR|DestroySurfaceKHR|.*DebugUtils.*|.*DebugReport.*)$"
)
c_head = [
    "// Generated for clean 0.1.0-hotfix dlssnr_core.dll",
    "#include <windows.h>",
    "long nr_vk_unresolved(void) { return -3; }",
]
for sym in vk_syms:
    c_head.append(f"extern void* nr_vk_p_{sym};")
c_head.append("static const char* const nr_vk_names[] = {" + ", ".join(f'"{s}"' for s in vk_syms) + "};")
c_head.append("static void* const nr_vk_fallbacks[] = {" +
              ", ".join("(void*)nr_vk_unresolved" for _ in vk_syms) + "};")
c_head.append("static void** const nr_vk_slots[] = {" + ", ".join(f"&nr_vk_p_{s}" for s in vk_syms) + "};")
c_head.append("static const unsigned char nr_vk_device_level[] = {" +
              ", ".join("0" if inst_re.match(s) else "1" for s in vk_syms) + "};")

vulkan_lazy_sh = (REPO / "windows/build/vulkan_lazy.sh").read_text(encoding="utf-8")
c_tail = vulkan_lazy_sh.split("cat <<'C'\n", 1)[1].rsplit("\nC\n", 1)[0]
(OUT / "vulkan_lazy.c").write_text("\n".join(c_head) + "\n" + c_tail + "\n", encoding="utf-8")

run([CC, "-c", str(OUT / "vulkan_lazy.s"), "-o", str(OUT / "vulkan_lazy_s.o")])
run([CC, "-O2", "-c", str(OUT / "vulkan_lazy.c"), "-o", str(OUT / "vulkan_lazy_c.o")])

dll_out = OUT / "dlssnr_core.dll"
print("Linking dlssnr_core.dll...")
run([CXX, "-shared", "-o", str(dll_out), *objs, str(OUT / "vulkan_lazy_s.o"), str(OUT / "vulkan_lazy_c.o"), *ldflags])

p_exp = run([OBJDUMP, "-p", str(dll_out)])
exports = sorted(set(re.findall(r"\bNVSDK_NGX_[A-Za-z0-9_]+", p_exp.stdout)))
dll_imports = re.findall(r"DLL Name:\s+(\S+)", p_exp.stdout)
print(f"SUCCESS: {dll_out} ({dll_out.stat().st_size} bytes)")
print(f"NGX exports ({len(exports)}): {', '.join(exports[:10])} ...")
print(f"DLL imports: {', '.join(dll_imports)}")
