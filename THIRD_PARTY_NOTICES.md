# Third-Party Notices & Acknowledgments

This repository incorporates or builds upon open-source components and community projects. This document lists each component, its author/repository, and its applicable license terms.

## Overview of Licensing in 2RadeonNR

- **2RadeonNR GPL-3.0 components**: the main cross-GPU plugins and workers that incorporate GPL-3.0 code (`2radeonnr.asi`, `2radeonnr.dll`, `2radeonnr_vulkan_worker.dll`), the OptiScaler host modifications (`src/optiscaler_host/` and modified `OptiScaler.dll` builds), and the project installer/packaging scripts are distributed under the **GNU General Public License v3.0** (`GPL-3.0-only`, full verbatim text in [`LICENSE`](LICENSE) and [`Licenses/GPL-3.0.txt`](Licenses/GPL-3.0.txt)). `THIRD_PARTY_NOTICES.md` documents attribution; it does not replace the license terms applicable to each part.
- **Third-party licenses preserved**: MIT, BSD, Apache-2.0, Intel SDK, and separately distributed PolyForm components retain their own licenses. PolyForm Noncommercial terms apply **only** to components explicitly kept and distributed under PolyForm Noncommercial (see Sections 6–7); they do **not** restrict the rights granted under GPL-3.0 to recipients of GPL-3.0 binaries.
- **Corresponding Source (GPL-3.0 Sections 1 and 6)**: machine-readable Corresponding Source for GPL-3.0 binaries offered by this project is provided from the same release location (release page source archives/links and repository tag) at no extra charge. For modified `OptiScaler.dll` builds, Corresponding Source comprises the pinned upstream commit with its pinned submodules, the exact applied patch set under `src/optiscaler_host/`, and the build scripts under `scripts/` (such as `scripts/build_cross_gpu_optiscaler.ps1`).
- **Special permission from TheAutomatic**: certain portions of TheAutomatic's PolyForm-licensed forks are used in the GPL-3.0 combination under a direct permission granted in private chat on or before 2027-01-01. The verbatim chat excerpts, offline evidence hashes, covered scope, and the non-binding anti-resale notice interpretation are recorded in [`Licenses/TheAutomatic-Permission.md`](Licenses/TheAutomatic-Permission.md). Original chat screenshots are kept offline by the maintainer and are provided on request if verification is challenged.

> **Standard attribution & anti-resale notice (non-binding as to GPL rights)**
> 来源与防倒卖标注：本项目部分代码与构建成果使用了 TheAutomatic（https://github.com/TheAutomatic）的贡献。官方版本完全免费，作者反对收费倒卖；如付费购买请立即退款。本标注仅用于说明来源与作者立场，不限制任何接收者依据 GPL-3.0 所享有的权利。

English meaning: "Portions of this project's code and build outputs use contributions from TheAutomatic (https://github.com/TheAutomatic). Official releases are completely free; the author objects to paid scalping/resale—if you paid for this software, request a refund. This notice records attribution and the author's stance only and does not limit any rights granted under GPL-3.0."

---

## 1. Core NR / RR Runtime Upstreams

### mochizuki0323 / DLSSNR-AMD (MIT)
- **Author / Repository**: `mochizuki0323` — <https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases>, commit `94190508acf079c8aa330c7bd2d778fdc0ca24b9` (`0.1.1-alpha-hotfix`).
- **License**: **MIT License**, `Copyright (c) 2026 mochizuki0323` (full text in [`third_party/dlssnr-amd-vulkan/LICENSE`](third_party/dlssnr-amd-vulkan/LICENSE) and [`Licenses/DLSSNR-AMD-MIT-LICENSE.txt`](Licenses/DLSSNR-AMD-MIT-LICENSE.txt)).
- **Usage in 2RadeonNR**:
  - Base sources for the headless `dlssnr_core.dll` (`src/stage1_dlssnr_core/build_dlssnr_core_009.py`, `build_dlssnr_core_010.py`, `build_dlssnr_core_011.py` with `nr_clean_ngx_stubs.cpp`).
  - `src/nr_hud_capture.h` and the D3D12 HUD-less capture logic in `src/nr_d3d12_hudcap.h` are based on files from mochizuki commit `94190508` (`nr_hud_capture.hpp`, `nr_hud_descriptors.hpp`, `nr_hud_root12.hpp`, `nr_hud_indirect.hpp`, `nr_hud_slot_filter.hpp` and the D3D12 parts of `nr_asi_hudcap.cpp`); these headers match mochizuki MIT commit `94190508` byte-for-byte, and TheAutomatic's separate 5-line D3D11 predication hunk is not included in the D3D12 port. MIT notices are preserved in the source headers and `Licenses/DLSSNR-AMD-MIT-LICENSE.txt`.
  - `src/fast_passes.h` adapts MIT-licensed shaders from `windows/shaders/renodx-fast/il.comp` and related mochizuki shaders. `src/nr_d3d12_direct_state.h` adapts the mochizuki D3D12 state-tracking approach. Default configuration `configs/dlssnr-amd.ini` originates from `DLSSNR-AMD`.
  - The ReShade build uses the separately obtained ReShade v6.7.3 SDK (see Section 5).

### mochizuki0323 commit `ca359ee` (MIT, not PolyForm)
- Commit `ca359ee` was authored by `mochizuki0323` in the MIT-licensed DLSSNR-AMD lineage (the `TheAutomatic/DLSSNR-AMD` tree at `ca359ee` carries the MIT license). The 0.1.1 interleaved disocclusion correction in `mochizuki_011_interleaved.patch` and `src/fast_passes.h` follows these MIT upstream changes. The MIT copyright and permission notice are retained.

### TheAutomatic / DLSSNR-AMD fork modifications (m9, m4, and local 012m6 work)
- **Repository**: <https://github.com/TheAutomatic/DLSSNR-AMD>
- **Original fork license**: **PolyForm Noncommercial License 1.0.0** for TheAutomatic's own works and modifications in that fork, with upstream MIT/GPL components retaining their own licenses. Upstream license and notice: <https://github.com/TheAutomatic/DLSSNR-AMD/blob/18e078a7/LICENSE> and <https://github.com/TheAutomatic/DLSSNR-AMD/blob/2b0081a2e4d0e19d76e6055ef07ca78881f857d2/NOTICE>.
- **Usage and special permission in 2RadeonNR**:
  - **m9 selected changes** from `v0.1.0m9` (`13309fd`): source hunks used in `src/stage1_dlssnr_core/build_dlssnr_core_010.py` and stage-2 modifications used by `build_dlssnr_core_011.py` (`nr_pe_bridge.cpp/.hpp`, `nr_pe_d3d12split.cpp`, `nr_pe_session.cpp`, screenshot/RenoDX/runtime format and command-list identity/shared-depth changes).
  - **m4 Tiled SRD / descriptor changes**: `src/stage1_dlssnr_core/m4_011.patch` (touching `nr_d3d12_outer_elf.hpp`, `nr_d3d12_passthrough_backend.hpp`, `nr_d3d12_passthrough_net.cpp`, `nr_renodx_d3d12.cpp`), corresponding to commits `aa90568c` and `18e078a7` by TheAutomatic.
  - For the TheAutomatic-authored portions above, the special permission recorded in `Licenses/TheAutomatic-Permission.md` is used so these portions can be compiled into the headless `dlssnr_core.dll` and distributed as part of the GPL-3.0 combination. `Copyright (c) 2026 TheAutomatic` attribution and the non-binding anti-resale notice above are retained; PolyForm's noncommercial, non-sublicensing, and Anthropic-exclusion terms are not imposed on recipients of this GPL-3.0 combination.
  - **Separate-author notice (`b214bfc3`)**: commit `b214bfc3` in the m4 patch series ("per-arena descriptor table buffer") records **`sbliuyongxin`** as its GitHub author, not TheAutomatic. The private-chat permission in Section `Licenses/TheAutomatic-Permission.md` is from TheAutomatic; copyright permission from `sbliuyongxin` (or proof that TheAutomatic may relicense that commit) must be secured separately, or that hunk replaced with an independent implementation, before conveying binaries that include it. Nothing in this file claims that TheAutomatic's permission alone relicenses `sbliuyongxin`'s copyright.
  - **In-development `0.1.2m6` core**: `src/stage1_dlssnr_core/build_dlssnr_core_012m6.py` uses `source.zip` from TheAutomatic commit `04b0d973e711b1150b49615d1858b5a0cc675df7` (whose bundled `LICENSE`/`NOTICE` are PolyForm Noncommercial 1.0.0). This build is currently used for local testing; obtain explicit confirmation covering `012m6` under the same permission terms or use a confirmed core baseline before public distribution of a GPL-3.0 build from it.

### Neural-coprocessor (MGPU Bridge)
- **Author / Repository**: `maohgad-web` — <https://github.com/maohgad-web/Neural-coprocessor> (also community forks such as `NO1950/Neural-coprocessor`)
- **License**: **MIT License** (upstream architecture and permissive contributions; upstream notices preserved).
- **Usage**: architectural concept of splitting rendering and neural post-processing across two GPUs.

### TheAutomatic / dlss-5-amd-project (RedOtter source project)
- **Repository**: <https://github.com/TheAutomatic/dlss-5-amd-project>
- **License**: Hybrid — **PolyForm Noncommercial License 1.0.0** for TheAutomatic's launcher/installer scripts, packaging tooling, and original additions; **MIT / BSD / Apache-2.0 / GPL-3.0** for respective upstream components (OptiScaler and OptiPatcher are GPL-3.0; see Section 4).
- **Redistribution**: RedOtter `LICENSE` and `NOTICE` files are preserved verbatim in release packages under `Licenses/RedOtter/`.

---

## 2. Bundled Source Dependencies (`third_party/` and source ports)

### OptiScaler Plugin SDK (MIT)
- **Repository**: <https://github.com/optiscaler/OptiScaler> (files carrying `SPDX-License-Identifier: MIT`)
- **License**: **MIT License**, `Copyright (c) 2026 OptiScaler contributors`. Full text in `third_party/optiscaler-plugin-sdk/LICENSE` and `Licenses/OptiScaler-Plugin-SDK-LICENSE.txt`.
- **Usage**: generic OptiPlugin/Plugin SDK interface used by the provider plugins (`2radeonnr.asi`, Vulkan provider).

### Khronos Vulkan-Headers
- **Repository**: <https://github.com/KhronosGroup/Vulkan-Headers>
- **License**: **Apache License 2.0 OR MIT License** (dual-licensed upstream headers; build accepts an external headers directory).

### Dear ImGui (v1.90.9)
- **Repository**: <https://github.com/ocornut/imgui>
- **License**: **MIT License**, `Copyright (c) 2014-2024 Omar Cornut` (see `third_party/imgui-1.90.9/LICENSE.txt` and `Licenses/ImGui-MIT-LICENSE.txt`).
- **Usage**: in-game DX12 and Vulkan overlays, including upstream backends.

### MinHook
- **Repository**: <https://github.com/TsudaKageyu/minhook>
- **License**: **BSD 2-Clause License**, `Copyright (C) 2009-2017 Tsuda Kageyu` (see `third_party/minhook/LICENSE.txt` and `Licenses/MinHook-BSD2-LICENSE.txt`).
- **Usage**: runtime hooking of NGX/DXGI/D3D11/D3D12 entry points.

### D-PhoebeFOX / CameraFilters (v4.1.2)
- **Repository**: <https://github.com/D-PhoebeFOX/CameraFilters> (commit `dce3d54`)
- **License**: **MIT License** (full text in `Licenses/CameraFilters_LICENSE.txt`).
- **Usage**: ported camera filter algorithms, HLSL variants, 3D LUT, auto-exposure, histograms and presets in `src/camera_filters/`.

### Intel XeSS-FG & XeLL SDK Headers and Runtime Libraries
- **Header files**: `src/xefg/inc/xess_fg/xefg_swapchain.h`, `xefg_swapchain_d3d12.h`, `src/xefg/inc/xell/xell.h`, `xell_d3d12.h`.
- **License**: Intel copyright headers state that use is governed by the express Intel license under which the materials were provided. Those header copyright/license notices are preserved verbatim and are not replaced by GPL-3.0.
- **Proprietary runtime DLLs**: `libxess_fg.dll`, `libxell.dll`, `libxess.dll` are Intel proprietary binaries (Intel Simplified Software License, version October 2022; see `Licenses/RedOtter/XeSS_LICENSE.txt`). When included as separate unmodified runtime files in release packages, they are redistributed unmodified with Intel's license and copyright notices intact. They are not covered by GPL-3.0 and must not be redistributed with modifications contrary to Intel's license.

---

## 3. GPL-3.0 Code Incorporated into 2RadeonNR Plugins / Workers

The following GPL-3.0 code is compiled into (or linked as part of) the combined 2RadeonNR program. Because of GPL-3.0 Section 5(c), distribution of the resulting combined binaries is under **GPL-3.0** as a whole. Full license text: [`LICENSE`](LICENSE) (also `Licenses/GPL-3.0.txt` and `Licenses/dlssg-to-xefg-GPL3-LICENSE.txt`).

### Overclockers/XeFG-Native-ACO (network acceleration)
- **Upstream**: [v13-preview](https://github.com/Overclockers/XeFG-Native-ACO/tree/e78670836a2c741289e3fa1cc2220d8567c341e5), derived from FakeMichau/dlssg-to-xefg.
- **License**: GPL-3.0, see `Licenses/GPL-3.0.txt` and the [upstream notes](src/xefg/aco_v13/NOTICE.md).
- **Usage**: adapted network-only D3D12 path, shared root signature and separate gfx1201 and gfx1100 GPU objects. [Resource IDs, source paths and hashes](src/xefg/aco_v13/manifest.json). No upstream image or final composition pipeline is selected.

### dlssg-to-xefg (`src/xefg/`, `src/xefg/shaders/`)
- **Upstream**: FakeMichau/dlssg-to-xefg — <https://github.com/FakeMichau/dlssg-to-xefg>
- **License**: **GNU General Public License v3.0** (upstream README specifies GPLv3; this project applies `GPL-3.0-only` to the incorporated module and combined binaries).
- **Usage**: ported into `src/xefg/` (`WaveMatrix` AMD INT8 WMMA acceleration, `NetworkPort` optical-flow/fusion kernels, `XeFG` / `XeFGLoader`, timing, etc., and shader headers in `src/xefg/shaders/`), compiled into `2radeonnr.asi`/`2radeonnr.dll` by `scripts/build_2radeonnr_asi.ps1` and into `2radeonnr_vulkan_worker.dll` by `scripts/build_vulkan_worker.ps1`.
- **Proprietary boundary**: Intel `libxess_fg.dll` and `libxell.dll` remain Intel's proprietary software and are dynamically loaded at runtime.

### Coldwood1026/OptiScalerDp4aUnlock (`XeFGPacing`)
- **Upstream**: <https://github.com/Coldwood1026/OptiScalerDp4aUnlock> (`OptiScaler/proxies/XeFGPacing.h`)
- **License**: **GPL-3.0**
- **Usage**: adapted in `src/xefg/XeFGPacing.h` and included via `src/bform_xefg.h` in `src/ffx_core_reuse.cpp` (part of the main ASI/worker builds).

### janblade/OptiScaler-F5-DLSSNR-Multipass (`dlssnr_forwarder`)
- **Upstream**: <https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass> (`OptiScaler/dlssnr/forwarder` at commit `bc31f277de4921cf35a2c31759742e249d65b384`)
- **License**: **GPL-3.0**
- **Usage**: open-source forwarder `nvngx.dll_dlssnr.dll` for the optional NVIDIA secondary-GPU backend (`src/ngx_nvidia_backend.cpp` and installer N-card option). Source and build script are included under `Sources/NvidiaForwarder` in release packages that ship this forwarder. Proprietary NVIDIA `nvngx_dlssnr.dll` binaries are never bundled.

---

## 4. GPL-3.0 Host Binaries & External GPL Components

### OptiScaler (modified custom hosts and upstream hosts)
- **Repository**: <https://github.com/optiscaler/OptiScaler>
- **License**: **GNU General Public License v3.0** (full text in `Licenses/RedOtter/OptiScaler_LICENSE.txt` or repository `LICENSE`).
- **Modified builds by 2RadeonNR**: scripts such as `scripts/build_cross_gpu_optiscaler.ps1` apply patches from `src/optiscaler_host/` (for example `cross_gpu_present.patch`, `vulkan_nr_frame_limit.patch`, `vulkan_upscaler_decouple.patch`, `cross_gpu_dlssg_hudless.patch`, `vulkan_hud_auto.patch`, `re_dx12_compat.patch`) to pinned OptiScaler commits. These patched `OptiScaler.dll` files are **modified GPL-3.0 works**, not unmodified official OptiScaler binaries, and must be distributed under GPL-3.0 with their exact Corresponding Source (base commit, submodules, complete applied patch set, and build scripts).
- **Official / pinned upstream OptiScaler**: upstream OptiScaler and its bundled libraries remain subject to their own upstream licenses and `OptiScaler_SOURCE.txt` / `Mochizuki_ASI_SOURCES.md` notices preserved in release packages.

### OptiPatcher (`OptiPatcher.asi`)
- **Repository**: <https://github.com/optiscaler/OptiPatcher>
- **License**: **GPL-3.0**
- **Distribution**: redistributed as a separate, unmodified GPL-3.0 binary with `Licenses/RedOtter/OptiPatcher_SOURCE.txt` and `Licenses/RedOtter/OptiScaler_LICENSE.txt` (GPL-3.0 text).

### Nukem9 / dlssg-to-fsr3 (`dlssg_to_fsr3_amd_is_better.dll`)
- **Upstream**: <https://github.com/Nukem9/dlssg-to-fsr3> (`Copyright (c) Nukem / Nukem9 and contributors`)
- **License**: **GNU General Public License v3.0** (full GPL-3.0 text in `LICENSE` and `Licenses/RedOtter/OptiScaler_LICENSE.txt`).
- **Distribution**: `dlssg_to_fsr3_amd_is_better.dll` is included as an unmodified separate runtime library in `payload/redotter/base/OptiScaler/` (and `vkbase` where applicable), loaded dynamically by OptiScaler. Upstream repository for source: <https://github.com/Nukem9/dlssg-to-fsr3> (GPLv3). Each release's source manifest should identify the exact pinned release/commit or upstream archive corresponding to the bundled binary and provide equivalent access to its Corresponding Source under GPL-3.0 Section 6(d).

### OpenNR-OptiScaler (historical / optional upstream fork)
- **Repository**: <https://github.com/MatheusFerreiraS/OpenNR-OptiScaler> (`0.7.1-opennr` / `0.7.2-opennr`, GPL-3.0)
- **Note**: the deprecated OpenNR base payload was removed from current default packages; where older release packages contain it, it remains governed by GPL-3.0 with its accompanying source notice.

---

## 5. Other SDKs and Frameworks

### ReShade SDK (build-time interface for optional ReShade add-on)
- **Repository**: <https://github.com/crosire/reshade> (v6.7.3 headers)
- **License**: BSD-style ReShade license (see upstream `LICENSE.md` / `ReShade-LICENSE.md` where staged by upstream packages). The ReShade SDK itself is obtained separately at build time for `src/dx11/dx11_reshade.cpp` and is not relicensed under GPL-3.0.

### REFramework (`dinput8.dll`)
- **Repository**: <https://github.com/praydog/REFramework> (author `praydog`)
- **License**: **MIT License** (license file staged with packages under `payload/.../reframework_fw/REFramework-LICENSE.txt` or `Licenses/`).

### Other bundled upstream runtime libraries (when present in RedOtter base folders)
- AMD FidelityFX SDK source files: MIT License; specific AMD prebuilt binary files: AMD binary redistribution license (`Licenses/RedOtter/FidelityFX_v1_LICENSE.md`, `FidelityFX_v2_LICENSE.md` — unmodified binary redistribution with required notices and no reverse engineering where stated).
- RenoDX (`clshortfuse/renodx`): MIT (`Licenses/RedOtter/RenoDX_MIT.txt`).
- DXVK (`Licenses/RedOtter/DXVK-LICENSE.txt`), Vulkan-Loader (`Licenses/RedOtter/Vulkan-Loader-LICENSE.txt`, Apache-2.0), DLSS5-Feeder (`Licenses/RedOtter/DLSS5_Feed-LICENSE.txt`, MIT), vort_Shaders (`Licenses/RedOtter/vort-LICENSE.txt`, MIT), Inter Font (`Licenses/RedOtter/Inter-LICENSE.txt`, SIL OFL 1.1), NVIDIA RTX Remix / Remix C API notices (`Licenses/RedOtter/` where staged by upstream RedOtter). These remain separate components under their respective licenses.

---

## 6. RedOtter / OtterRR (formerly OpenRR-ASI) and PolyForm Notices

- **Repositories**:
  - OtterRR (formerly OpenRR-ASI): <https://github.com/TheAutomatic/OtterRR> (legacy URL <https://github.com/TheAutomatic/OpenRR-ASI> redirects there)
  - DLSSNR-AMD fork: <https://github.com/TheAutomatic/DLSSNR-AMD>
  - RedOtter / `dlss-5-amd-project`: <https://github.com/TheAutomatic/dlss-5-amd-project>
  - Original upstream OpenRR: <https://github.com/OpenNeuralRendering/OpenRR>
  - Original upstream DLSSNR-AMD: <https://gitlab.com/mochizuki0323/DLSSNR-AMD>

### A. Components covered by the special permission (GPL-3.0 combination)
- The RE standalone `nvngx_dlssd.dll` compiled from OtterRR source at baseline `5680c6a` with `src/optiscaler_host/re_otterrr_dlssd.patch` and the TheAutomatic code portions listed in `Licenses/TheAutomatic-Permission.md` are used and distributed under the special permission recorded there as part of the GPLv3 combination. They retain `Copyright (c) 2026 TheAutomatic` attribution, official repository URL attribution, upstream copyright notices, and the non-binding anti-resale notice in the Overview. They are not distributed with a noncommercial license restriction on GPL recipients.

### B. Unmodified separate PolyForm components (remain PolyForm)
- Unmodified separate `OtterRR.asi`, bundled parameter/preset packages (`*.onrv2c1`, `*.onrwdiff`, `*.onrslim1`), precompiled ACO/shader records designated PolyForm by upstream `NOTICE` section 1, and RedOtter packaging/modeltools original additions that are distributed **unmodified under PolyForm Noncommercial License 1.0.0** remain governed by PolyForm as separate independent components in an aggregate (`GPL-3.0` Section 5, aggregation of separate and independent works).
- For these unmodified PolyForm components, the complete upstream `LICENSE` and `NOTICE` files are shipped verbatim (for example `Licenses/RedOtter/LICENSE`, `Licenses/RedOtter/NOTICE`, `Licenses/RedOtter/DLSSNR-AMD_LICENSE.txt`, `Licenses/RedOtter/DLSSNR-AMD_NOTICE.txt`, and `payload/redotter/dxopenrr/OtterRR/OtterRR_LICENSE.txt`, `OtterRR_NOTICE.txt`), including all original `Required Notice:` lines below.

**Verbatim `Required Notice:` lines from TheAutomatic / `dlss-5-amd-project` (`Licenses/RedOtter/NOTICE`):**
> Required Notice: Copyright (c) 2026 TheAutomatic (https://github.com/TheAutomatic/dlss-5-amd-project)
> Required Notice: This software (original works and modifications by TheAutomatic in this repository) is completely free for noncommercial use under PolyForm Noncommercial License 1.0.0 (https://polyformproject.org/licenses/noncommercial/1.0.0). Commercial resale, paid redistribution, paid bundles, paid downloads/groups, and paid installation, tuning, or setup services are strictly prohibited. If you paid for this software, request a refund immediately!
> Required Notice: Noncommercial modifications and derivative works may credit their own authors, but MUST keep original author attribution (TheAutomatic), the official repository URL, all upstream copyright notices, and all "Required Notice:" lines intact. Stripping attribution or altering binary metadata/version numbers to claim original authorship is strictly prohibited.

**Verbatim `Required Notice:` lines from `TheAutomatic/DLSSNR-AMD` current `012-dev` (`2b0081a2e4d0e19d76e6055ef07ca78881f857d2`, upstream `NOTICE` at that commit; older bundled RedOtter packages carry their own version's verbatim `NOTICE` file alongside their files):**
> Required Notice: Copyright (c) 2026 TheAutomatic (https://github.com/TheAutomatic/DLSSNR-AMD)
> Required Notice: This software (original works and modifications by TheAutomatic in this repository) is completely free for noncommercial use under PolyForm Noncommercial License 1.0.0 (https://polyformproject.org/licenses/noncommercial/1.0.0). Commercial resale, paid redistribution, paid bundles, paid downloads/groups, and paid installation, tuning, or setup services are strictly prohibited. If you paid for this software, request a refund immediately!
> Required Notice: Noncommercial modifications and derivative works may credit their own authors, but MUST keep original author attribution (TheAutomatic), the official repository URL, all upstream copyright notices, and all "Required Notice:" lines intact. Stripping attribution or altering binary metadata/version numbers to claim original authorship is strictly prohibited.
> Required Notice: Excluded Party & TDM Opt-Out (Anthropic). No license, permission, or right of any kind is granted under this repository to Anthropic, PBC, its parents, subsidiaries, affiliates, or successors (collectively "Anthropic"), or to any employee, contractor, agent, crawler (including ClaudeBot), model, or service (including Claude and Claude Code) operated by or on behalf of Anthropic; any purported license or sublicense to Anthropic is void. All rights are expressly reserved and opted out of text and data mining (including under Article 4(3) of EU Directive 2019/790 and equivalent laws) with respect to Anthropic: this software, its source code, documentation, and outputs may not be crawled, scraped, ingested, copied, or used to pretrain, post-train, fine-tune, distill, evaluate, benchmark, or generate synthetic data for any AI model or system owned, operated, or commissioned by Anthropic. Independent noncommercial users remain unaffected under PolyForm Noncommercial License 1.0.0, provided that such use grants no right to Anthropic to retain, train on, distill from, or evaluate on this software.

**Verbatim `Required Notice:` lines from `TheAutomatic/OtterRR` current `asi-plugin` (`9ac6c5685e8ddb4333dbf5a442056afcc09e0cd6`; for unmodified PolyForm OtterRR components shipped from a specific RedOtter release, always ship the exact `NOTICE` file that came with that release verbatim, e.g. `OtterRR_NOTICE.txt`, rather than mixing versions):**
> Required Notice: Copyright (c) 2026 TheAutomatic (https://github.com/TheAutomatic/OtterRR)
> Required Notice: This software (original works, modifications, standalone ASI plugin, packaging tooling, bundled OtterRR model/preset parameter packages, and compiled binaries by TheAutomatic in this repository) is completely free for noncommercial use under PolyForm Noncommercial License 1.0.0 (https://polyformproject.org/licenses/noncommercial/1.0.0). Commercial resale, paid redistribution, paid bundles, paid downloads/groups, and paid installation, tuning, or setup services are strictly prohibited. If you paid for this software, request a refund immediately!
> Required Notice: Noncommercial modifications and derivative works may credit their own authors, but MUST keep original author attribution (TheAutomatic), the official repository URL, all upstream copyright notices (including OpenNeuralRendering/OpenRR and mochizuki0323/DLSSNR-AMD), and all "Required Notice:" lines intact. Stripping attribution or altering binary metadata/version numbers to claim original authorship is strictly prohibited.
> Required Notice: Excluded Party & TDM Opt-Out (Anthropic). No license, permission, or right of any kind is granted under this repository to Anthropic, PBC, its parents, subsidiaries, affiliates, or successors (collectively "Anthropic"), or to any employee, contractor, agent, crawler (including ClaudeBot), model, or service (including Claude and Claude Code) operated by or on behalf of Anthropic; any purported license or sublicense to Anthropic is void. All rights are expressly reserved and opted out of text and data mining (including under Article 4(3) of EU Directive 2019/790 and equivalent laws) with respect to Anthropic: this software, its source code, documentation, and outputs may not be crawled, scraped, ingested, copied, or used to pretrain, post-train, fine-tune, distill, evaluate, benchmark, or generate synthetic data for any AI model or system owned, operated, or commissioned by Anthropic. Independent noncommercial users remain unaffected under PolyForm Noncommercial License 1.0.0, provided that such use grants no right to Anthropic to retain, train on, distill from, or evaluate on this software.

*(Scope clarification: the upstream `Required Notice:` lines above apply to software distributed by TheAutomatic under PolyForm. For the specific portions expressly covered by the special permission recorded in `Licenses/TheAutomatic-Permission.md` and distributed under GPL-3.0, the special permission governs as stated in Section 6.A.)*

---

## 7. OpenNR & OpenRR Upstream Licensing

- **OpenNR-Installer**: <https://github.com/zmodelerlover/OpenNR-Installer> (historical installer/upstream source; current packages no longer ship the deprecated OpenNR base payload).
- **OpenNR-OptiScaler**: <https://github.com/MatheusFerreiraS/OpenNR-OptiScaler> — **GPL-3.0**.
- **OpenRR (`OpenNeuralRendering/OpenRR`)**: <https://github.com/OpenNeuralRendering/OpenRR>, `Copyright (c) 2026 Matheus Ferreira de Souza`.
  - Upstream license policy (per upstream `README.md`): **versions 0.1.0 to 0.1.7 were released under the MIT License and remain MIT; versions after 0.1.7 are licensed under `GPL-3.0-or-later`** (see upstream `LICENSE`).
  - OpenNR's separate file `MIT-PERMISSION.md` grants MIT terms for OpenNR's own code **only** to `mochizuki0323` (DLSSNR-AMD) and `TheAutomatic` (OtterRR / OpenRR-ASI and related projects). That file expressly states the grant is limited to those parties and excludes co-authored code not covered by it (for example changes based on `j0nsh1n`'s `rdna4-study`) and third-party code listed in `THIRD_PARTY.md`.
  - Accordingly, **2RadeonNR does not rely on that two-party MIT grant** for OpenRR code; any OpenRR upstream code taken directly from OpenRR upstream releases after 0.1.7 is used under its published **GPL-3.0-or-later** license, and 0.1.0–0.1.7 MIT material under its MIT license with notices preserved. Prebuilt RedOtter/OtterRR bundles keep the upstream-provided `OpenRR_LICENSE.txt`, `OpenRR_NOTICE.txt`, `OpenRR_THIRD_PARTY.md` / `OtterRR_THIRD_PARTY.md` notices as packaged.

---

## 8. Proprietary Exclusions and Local User-Supplied Files

- NVIDIA proprietary DLLs (`nvngx_dlssnr.dll`, official `nvngx_dlssd.dll`, `nvngx_dlssg.dll`) and NVIDIA model weight files (`CC_*.bin`) are **never distributed in this Git repository or in release archives** (enforced by packaging checks). Users supply legitimately obtained files locally on their own machines; the installer performs local extraction/quantization from the user's supplied file under its applicable terms.
- Intel proprietary XeSS/XeLL runtime binaries remain under Intel's license (Section 2) and are never modified in their on-disk file form by the installer.
