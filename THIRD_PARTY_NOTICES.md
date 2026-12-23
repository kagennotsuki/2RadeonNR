# Third-Party Notices & Acknowledgments

This repository incorporates or builds upon several open-source components and community projects. This document lists each dependency, its author/repository, and its applicable license terms.

---

## 1. Upstream Inspirations & Core Runtime Reference

### DLSSNR-AMD (v0.0.9, v0.1.0-hotfix, and selected v0.1.1 changes)
- **Author / Repository**: `mochizuki0323` — <https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases>
- **License**: **MIT License** (`Copyright (c) 2026 mochizuki0323`)
- **Usage in This Project**:
  - Provides the AMD secondary-GPU neural rendering runtime. The headless builds use `src/stage1_dlssnr_core/build_dlssnr_core_009.py` or `src/stage1_dlssnr_core/build_dlssnr_core_010.py` with `nr_clean_ngx_stubs.cpp`.
  - The HLSL Interleaved Preset 2 correction in `src/fast_passes.h` adapts the MIT-licensed algorithm in `windows/shaders/renodx-fast/il.comp` from commit `c538883e79d0b13601f7ddd0d5e6e231bb619aa9`. The upstream license text is available in `third_party/dlssnr-amd-vulkan/LICENSE`.
  - The 0.1.1 interleaved disocclusion correction updates both presets. `src/stage1_dlssnr_core/mochizuki_011_interleaved.patch` carries the `il.comp` and `il0.comp` changes, and `src/fast_passes.h` adapts the same correction in HLSL. The headless build also applies the corresponding wilsjo2 motion-scale correction. [Mochizuki 0.1.1 hotfix](https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases/v0.1.1-alpha-hotfix) · [TheAutomatic mirror revision](https://github.com/TheAutomatic/DLSSNR-AMD/tree/ca359ee)
  - The DX11 ReShade add-on follows `nr_reshade_addon.cpp` for the `DLSS5_Feed` input textures and their motion and depth conventions. The ReShade build uses the separately obtained [ReShade v6.7.3 SDK](https://github.com/crosire/reshade/tree/v6.7.3/include). [Upstream add-on source](https://github.com/TheAutomatic/DLSSNR-AMD/blob/ca359ee/windows/src/pe/nr_reshade_addon.cpp)
  - `src/vulkan/vulkan_menu_native.inl` adapts the Vulkan NR Control rendering from the same commit. The two GLSL files in `src/vulkan/menu_shaders/` retain the upstream composition shaders. See `third_party/dlssnr-amd-vulkan/LICENSE`.
  - `src/nr_processing_params.h` reuses the menu rows from the upstream `nr_wilsjo2_keys.hpp` and `nr_renodx_keys.hpp`. The headless worker calls the upstream wilsjo2 and RenoDX processing stages from the same commit. See `third_party/dlssnr-amd-vulkan/LICENSE`.
  - Default configuration `configs/dlssnr-amd.ini` originates from `DLSSNR-AMD`.
  - Model weights, ACO files and shaders are available from the matching upstream release. `src/stage1_dlssnr_core/prepare_assets_010.ps1` stages the 0.1.0-hotfix assets and verifies the generated weights against upstream hashes.

### TheAutomatic / DLSSNR-AMD (experimental v0.1.1m4)

The optional `--m4` headless build applies `src/stage1_dlssnr_core/m4_011.patch` to revision 94190508. It includes per-arena descriptor tables (b214bfc3), their initial UAV state (aa90568c), and RDNA4 texture descriptors (18e078a7). 2RadeonNR adds runtime selection of the original stage 2 recorder. [Source](https://github.com/TheAutomatic/DLSSNR-AMD/tree/18e078a7/windows/src/pe) | [License](https://github.com/TheAutomatic/DLSSNR-AMD/blob/18e078a7/LICENSE) | [Notice](https://github.com/TheAutomatic/DLSSNR-AMD/blob/18e078a7/NOTICE)

### TheAutomatic / DLSSNR-AMD (selected v0.1.0m9 changes)

The headless build applies the fork's RenoDX and runtime color-format changes, screenshot format handling, D3D12 command-list vtable identity check, and shared depth texture checks to the original Hotfix sources. The Vulkan native menu adapts the fork's self-wait guard to 2RadeonNR's effective Present wait list, which may contain a capture relay.

The fork records its additional contributions and upstream attribution in its [NOTICE](https://github.com/TheAutomatic/DLSSNR-AMD/blob/v0.1.0m9/NOTICE) and [LICENSE](https://github.com/TheAutomatic/DLSSNR-AMD/blob/v0.1.0m9/LICENSE). The vtable and Vulkan menu changes credit `donglingsui-del` in the [m9 release notes](https://github.com/TheAutomatic/DLSSNR-AMD/releases/tag/v0.1.0m9).

### Neural-coprocessor (MGPU Bridge)
- **Author / Repository**: `maohgad-web` — <https://github.com/maohgad-web/Neural-coprocessor>
- **License**: **MIT License**
- **Usage in This Project**:
  - Provided the foundational architectural inspiration: splitting DX12 rendering and terminal neural post-processing across two GPUs (Render GPU -> Coprocessor GPU -> composite back to display/swapchain), adapted here into a native AMD dual-GPU pipeline driven by FSR/OptiScaler capture and shared-handle Vulkan/D3D12 interop.

### dlss-5-amd-project
- **Author / Repository**: `TheAutomatic` — <https://github.com/TheAutomatic/dlss-5-amd-project>
- **License**: Hybrid (**PolyForm Noncommercial License 1.0.0** for project scripts/tooling; MIT / GPL-3.0 for respective upstream components)
- **Collaboration**: Reference point for community licensing and `OptiScaler` + `DLSSNR-AMD` integration etiquette; explicitly covered by the Additional Upstream Collaboration Grant in `LICENSE`.

---

## 2. Bundled Source Dependencies (`third_party/`)

### OptiScaler Vulkan provider interface

- The Vulkan provider uses the existing OptiScaler Plugin SDK under its MIT license. See `third_party/optiscaler-plugin-sdk/LICENSE`.
- The provider uses Vulkan headers from KhronosGroup. The build accepts the headers directory as an input.
- Vulkan semaphore retirement was reviewed against mochizuki0323/DLSSNR-AMD commit `9503f6b180df45305b38fbd21cd9f705164f2ab1`. See `third_party/dlssnr-amd-vulkan/LICENSE`.


### Dear ImGui (v1.90.9)
- **Repository**: <https://github.com/ocornut/imgui>
- **License**: **MIT License** (see `third_party/imgui-1.90.9/LICENSE.txt`)
- **Usage**: In-game DX12 and Vulkan parameter overlays, including the upstream Vulkan backend for 1.90.9.

### MinHook
- **Repository**: <https://github.com/TsudaKageyu/minhook>
- **License**: **BSD 2-Clause License** (see `third_party/minhook/LICENSE.txt`)
- **Usage**: Runtime hooking of OptiScaler NGX D3D12 entry points and DXGI SwapChain `Present/Present1`.

---

## 3. External Runtime Host (Not Bundled in Repository)

### OptiScaler (`v10.0.0-pre1` / Nightly `20261030`, commit `e7e3872d`)
- **Repository**: <https://github.com/optiscaler/OptiScaler> (Tested build from <https://github.com/optiscaler/OptiScaler-nightly/releases/tag/nightly-20261030>, also distributed unmodified inside `mochizuki0323/DLSSNR-AMD` v0.0.9)
- **License**: **GNU General Public License v3.0 (GPL-3.0)**
- **Integration Boundary**:
  - `2radeonnr.asi` implements the generic `InitializeASI` plugin entry and runtime NGX/DXGI interface, loaded dynamically by the user's own OptiScaler installation (`LoadAsiPlugins=true`).
  - The separate GPL-3.0 [OptiScaler host patch](src/optiscaler_host/cross_gpu_present.patch) applies to [OptiScaler `a1e0e193`](https://github.com/optiscaler/OptiScaler/tree/a1e0e19335c1da2366d12ee2fdb9276daec7d080). The host build script compiles that external checkout and places the resulting DLL in the requested local output directory.
  - Please respect OptiScaler's GPL-3.0 terms when obtaining and using OptiScaler separately.

## 8. RedOtter Bundle & OpenRR-ASI (TheAutomatic)
- Upstream / Author: TheAutomatic
  - OpenRR-ASI: `https://github.com/TheAutomatic/OpenRR-ASI`
  - DLSSNR-AMD / Model Tools: `https://github.com/TheAutomatic/DLSSNR-AMD`
  - Original Upstream OpenRR: `https://github.com/OpenNeuralRendering/OpenRR` (MIT License)
  - Original Upstream DLSSNR-AMD: `https://gitlab.com/mochizuki0323/DLSSNR-AMD` (MIT License)
- License: **PolyForm Noncommercial License 1.0.0** (`https://polyformproject.org/licenses/noncommercial/1.0.0`) for `openrr-amd.asi`, precompiled ACO records, and RedOtter package additions; upstream components retain their respective MIT / Apache-2.0 / BSD / GPL-3.0 licenses (preserved verbatim under `Licenses/RedOtter/` in installer packages).
- **Required Notice** (preserved verbatim from RedOtter / OpenRR-ASI):
  > Copyright (c) 2026 TheAutomatic (https://github.com/TheAutomatic/OpenRR-ASI)
  > This software is completely free for noncommercial use under PolyForm Noncommercial License 1.0.0 (https://polyformproject.org/licenses/noncommercial/1.0.0). Commercial resale, paid redistribution, paid bundles, paid downloads/groups, and paid installation, tuning, or setup services are strictly prohibited. If you paid for this software, request a refund immediately!
  > Noncommercial modifications and derivative works may credit their own authors, but MUST keep original author attribution (TheAutomatic), the official repository URL, all upstream copyright notices (including OpenNeuralRendering/OpenRR and mochizuki0323/DLSSNR-AMD), and all "Required Notice:" lines intact.

## 9. OpenNR Bundle (OpenNR-Installer / OpenNR-OptiScaler / OpenRR 0.1.8)
- OpenNR-Installer: `https://github.com/zmodelerlover/OpenNR-Installer`
- OpenNR-OptiScaler (`0.7.1-opennr`): `https://github.com/MatheusFerreiraS/OpenNR-OptiScaler` — **GNU General Public License v3.0 (GPL-3.0)** (preserved in `Licenses/OpenNR/OptiScaler_GPL3_LICENSE.txt` and `Licenses/OpenNR/OpenNR_SOURCE.txt`).
- OpenNR OpenRR (`0.1.8`, `OpenNrRrRuntime.dll` & `opennr-rr.aco`): `https://github.com/OpenNeuralRendering/OpenRR` — redistributed in the OpenNR package alongside `Licenses/OpenNR/THEAUTOMATIC-PERMISSION.md`.

## 10. REFramework (`dinput8.dll`)
- Upstream: `https://github.com/praydog/REFramework` (Author: praydog)
- License: **MIT License** (preserved in `Licenses/OpenNR/REFramework-LICENSE.txt`).

## 11. 2RadeonNR Windows Installer & Release Packaging
- Author / Maintainer: `kagennotsuki` (`https://github.com/kagennotsuki/2RadeonNR`)
- License: **PolyForm Noncommercial License 1.0.0** (free for personal noncommercial use; commercial sale, paid redistribution, and paid installation services are strictly prohibited), subject to the 2RadeonNR No Claude Addendum (see the repository's `LICENSE` or the installer's `Licenses/2RadeonNR-LICENSE.txt`) for covered original material. Bundled upstream components are governed by their own licenses.
- **Notes**:
  - The Windows installer (`2RadeonNR-Installer.exe`) aggregates unmodified upstream runtimes (`RedOtter` OptiScaler/OpenRR/OptiPatcher, `OpenNR` OpenNR-OptiScaler/OpenRR/REFramework) solely as separate installable directories under `payload/` alongside each project's full upstream license and source notice.
  - `OptiPatcher.asi` (`https://github.com/optiscaler/OptiPatcher`) is redistributed unmodified under **GNU General Public License v3.0 (GPL-3.0)** (full license text and source notice preserved under `Licenses/RedOtter/`).
  - NVIDIA proprietary DLLs (`nvngx_dlssnr.dll`, `nvngx_dlssd.dll`) and extracted NVIDIA neural weight files (`CC_*.bin`) are **never** distributed in source control or release archives; users supply them locally on their own machine.


---

### dlssg-to-xefg (XeFG Direct API, WaveMatrix WMMA, NetworkPort, HalfInputs, Timing)
- **Upstream**: `FakeMichau/dlssg-to-xefg` — https://github.com/FakeMichau/dlssg-to-xefg
- **License**: GNU General Public License v3.0 (`Licenses/dlssg-to-xefg-GPL3-LICENSE.txt`)
- **Usage in 2RadeonNR**: Ported into `src/xefg/` (including precompiled shader headers in `src/xefg/shaders/`) to power AMD int8 WMMA (`WaveMatrix`), NetworkPort flow/U-Net kernels, `libxess_fg.dll` 1.3.x loader & multi-frame unlock (`XeFG::SetMaxInterpolatedFrames`), and D3D12 GPU timestamp timing inside the official `xefgSwapChain` pipeline. Proprietary `libxess_fg.dll` and `libxell.dll` are NOT bundled and are loaded dynamically at runtime from the user's installation.

### Coldwood1026/OptiScalerDp4aUnlock (`XeFGPacing`)
- **Upstream**: <https://github.com/Coldwood1026/OptiScalerDp4aUnlock>
- **License**: GNU General Public License v3.0 (GPL-3.0)
- **Local license copy**: `Licenses/dlssg-to-xefg-GPL3-LICENSE.txt` (GPL-3.0 text)
- **Usage in 2RadeonNR**: Adapted `OptiScaler/proxies/XeFGPacing.h` into `src/xefg/XeFGPacing.h` to wake up and repair Intel `libxess_fg.dll` (1.3.1.78)'s own internal software frame scheduler (`0x21EE30` / `0x224B30`) for smooth 2x-6x frame pacing on AMD and NVIDIA GPUs.

### janblade/OptiScaler-F5-DLSSNR-Multipass (`dlssnr_forwarder`)
- **Upstream**: <https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass> (`OptiScaler/dlssnr/forwarder` at commit `bc31f277de4921cf35a2c31759742e249d65b384`)
- **License**: GNU General Public License v3.0 (GPL-3.0)
- **Local license copy**: `Licenses/dlssg-to-xefg-GPL3-LICENSE.txt` (GPL-3.0 text)
- **Usage in 2RadeonNR**: The open-source forwarder `nvngx.dll_dlssnr.dll` used by the optional NVIDIA secondary-GPU backend (`src/ngx_nvidia_backend.cpp` and installer option "同时安装 N 卡副卡后端（实验）") is derived from `janblade`'s `dlssnr_forwarder` implementation. Proprietary NVIDIA `nvngx_dlssnr.dll` binaries are never bundled in source control or release packages.

### Intel XeSS-FG & XeLL SDK Headers
- **Files**: `src/xefg/inc/xess_fg/xefg_swapchain.h`, `xefg_swapchain_d3d12.h`, `src/xefg/inc/xell/xell.h`, `xell_d3d12.h`
- **License**: Intel XeSS SDK License (header notices preserved verbatim)
- **Usage in 2RadeonNR**: Public C ABI headers for dynamically calling `libxess_fg.dll` (`xefgSwapChain*`) and `libxell.dll` (`xell*`) at runtime.
