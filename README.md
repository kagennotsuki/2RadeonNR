# 2RadeonNR

> **本软件完全免费，如付费购买请立即退款！**
> 作者 / 维护者：`kagennotsuki` · 仓库：<https://github.com/kagennotsuki/2RadeonNR>
> 许可：**PolyForm Noncommercial License 1.0.0**（仅限个人非商业使用；禁止任何形式的倒卖、收费分发、付费群/付费网盘打包或付费安装代调试；各上游与聚合组件许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）。

**2RadeonNR**（原 CoGPU_NR 路线全量更名升级版）用于在双 AMD Radeon GPU 环境下运行 **Neural Radiance Caching / Ray Reconstruction (跨卡 NR)** 管线：游戏运行于主卡，神经网络推理离线/异步卸载至副卡（支持 DX12、RE 引擎 / REFramework 与 Vulkan 路线）。

---

## 本次主要更新（自 `v2026.12.02` 以来）

1. **全新图形离线安装器（`installer/`，`2RadeonNR-Installer.exe`）**
   - Release 采用**三压缩包分块发布**（解压合并到同一目录即可使用）：
     1. **Part 1 — 跨卡 NR 与安装器** (`2RadeonNR-1-Core-and-Installer-*.zip`)：安装器主程序、`2RadeonNR` 核心插件与 `RDNA3 ultra-new` 增量资产、使用说明与自身许可。
     2. **Part 2 — DX12 与 Vulkan 文件（RedOtter）** (`2RadeonNR-2-DX12-Vulkan-RedOtter-*.zip`)：`RedOtter` (`OptiScaler 10.0.0-dev` + `openrr-amd`) 载荷、宿主补丁与上游许可。
     3. **Part 3 — RE 引擎文件（OpenNR）** (`2RadeonNR-3-RE-Engine-OpenNR-*.zip`)：`OpenNR` (`OptiScaler 0.7.1-opennr` + `OpenRR 0.1.8` + `REFramework`) 载荷与完整许可/源码说明。
   - **独立层级与 OptiScaler 来源选择**：
     - `OptiScaler`、`OpenRR`、`跨卡 NR` 三个安装项相互独立勾选。
     - 支持在 **RedOtter**（DX12/Vulkan/常规游戏推荐）与 **OpenNR**（RE 引擎推荐）之间显式切换，自动完成备份、冲突清理与卸载还原。
   - **强前置检查与本地权重缓存**：
     - 安装 **OpenRR** 前硬性校验用户提供的 `nvngx_dlssd.dll`（要求 `>= 310.9.1`），RE 引擎目录自动备份并在卸载/关闭 OpenRR 时恢复原文件。
     - 安装 **跨卡 NR** 前硬性校验本地权重（不提供权重时拒绝安装跨卡 NR）：支持直接选择含 `CC_*.bin` 的目录，或选择 NVIDIA `nvngx_dlssnr.dll` 自动离线提取并量化生成：
       - `310.8.0`：仅支持 **Silver** 模型（界面自动灰掉并拦截 Small 模型）
       - `310.9.16`：支持 **Silver** 与 **Small** 模型
     - 提取与生成的 `CC_*.bin` 会自动留存在安装器同级目录 `dlssnr-amd\` 下（无写权限时回退 `%LOCALAPPDATA%\2RadeonNR\Installer\model-cache\`），后续给其他游戏安装时直接复用，无需重复提取。
   - 自动检测并清理旧版 `cogpu_*` 历史残留文件。

2. **RDNA3（RX 7000 系）`20261204-ultra-new` 模型优化**
   - 为 RX 7000 系解锁 **Silver / Small** 全套优化档位，并新增 **实验版超级性能（`Layers = 4`）**，默认开启 `NR_TCHAIN=1`。
   - 修复 `block62` / `block63` 注意力位置偏置导致的全屏噪点（`assets/rdna3-ultra-new/` 由 `scripts/sync_rdna3_ultra_new.py` 生成；RDNA4 / RX 9000 系保持原版逐字节不变）。

3. **RE 引擎 / REFramework 原生插件支持（RE9 实机验证）**
   - 新增 `prebuilt/reframework/plugins/2radeonnr.dll`（导出 `reframework_plugin_initialize`）。
   - 修复 `_storage_` 镜像路径剥离与 `Worker::~Worker()` 退出竞态。
   - 新增 B 形态 DirectComposition 合成交换链路线，绕开 OpenNR OptiScaler 外部包装冲突，并修复 SDR `R10G10B10A2_UNORM` 下的 `hdrMode=0` 处理。

4. **DX12 + OpenRR 路线稳定性与交互修复（赛博朋克 2077 实机验证）**
   - 引入 256 MB 单一共享堆 `HeapPool`，避免频繁 `CreateSharedHandle` 失败。
   - 通过 `SafeGetWindowTextA` 与 `g_proxyInitializing` 修复 F10 菜单跨线程死锁。
   - OpenRR 模式下在 `Present` 阶段通过 `AmdNrDrawMenuOnPresent` 绘制独立菜单；缺失 `c4/r28/queuehook` 时自动启用默认 `C4-S3` / `r28=2` / `QUEUEHOOK`。

5. **全量更名与工程清理**
   - 统一由 `CoGPU` / `cogpu_*` 迁移为 `2RadeonNR` / `2radeonnr*`（文件名、导出符号、配置项与构建脚本同步更新）。

---

## 仓库目录结构

- `src/`：`2radeonnr.asi` / `2radeonnr.dll`（DX12 & REFramework）、`dlssnr_core.dll`（`stage1_dlssnr_core/`）、`amd_fidelityfx_upscaler_dx12.dll` 以及 `src/vulkan/`（`2radeonnr_vk.asi`、`2radeonnr_vulkan_worker.dll`）源码。
- `installer/`：C# WinForms 离线安装器源码（`Catalog.cs`、`Deployment.cs`、`SetupWindow.cs`、`Verification.cs`）及打包脚本 `Build-Installer.ps1`。
- `prebuilt/`：已编译落盘的 Release 二进制制品。
- `configs/`：`dlssnr-amd.ini` 与 `xess_proxy.gpu.txt` 默认配置模板。
- `scripts/`：构建脚本与 `sync_rdna3_ultra_new.py`。
- `verification/`：`fingerprints.tsv` 与验证探针代码。

---

## 三分包安装使用指南（Windows）

> **重要提醒**：本仓库及 Release 压缩包**不包含任何 NVIDIA 专有 DLL 与模型 `.bin` 权重文件**，请自行准备合法来源的本地文件。

1. 将三个分包下载后**解压合并到同一个根目录**（例如 `D:\Tools\2RadeonNR-Installer\`），确认至少包含：
   - `2RadeonNR-Installer.exe`、`payload.json`、`payload\2radeonnr\`
   - 若安装常规 DX12 / Vulkan 游戏，同时解压 Part 2（`payload\redotter\`）
   - 若安装 RE 引擎游戏，同时解压 Part 3（`payload\opennr\`）
2. 运行 `2RadeonNR-Installer.exe`（仅安装跨卡 NR 时无需下载 Part 2/3，按需选择即可）：
   - 选择游戏主程序所在目录，确认图形接口（**DX12** / **Vulkan** / **RE 引擎**）。
   - 若勾选 **OptiScaler**，按提示选择来源：**非 RE 引擎选 RedOtter，RE 引擎选 OpenNR**。
   - 若勾选 **安装 OpenRR**，点击选择本机 `nvngx_dlssd.dll`（版本需 `>= 310.9.1`）。
   - 若勾选 **安装 跨卡 NR**：
     - 首次运行请点击 **选 DLL…** 指定 `nvngx_dlssnr.dll`（`310.8.0` 仅可用 Silver；`310.9.16` 可用 Silver/Small），或点击 **选目录…** 指定已有 `CC_*.bin` 目录；
     - 成功提取后，安装包同级 `dlssnr-amd\` 目录会保留生成的权重，后续无需再次提供 DLL。
3. 点击安装即可；安装器会记录安装清单，支持在同界面一键完整卸载并恢复原文件。

---

## 预编译二进制指纹（`verification/fingerprints.tsv`）

| 文件 | 大小 (Bytes) | SHA-256 |
| --- | ---: | --- |
| `prebuilt/OptiScaler/plugins/2radeonnr.asi` | 1,262,592 | `067230BA9FDC1B81A9C767B8B81C80ED851A6A2777E0276FD32C441327D14CE9` |
| `prebuilt/reframework/plugins/2radeonnr.dll` | 1,262,592 | `067230BA9FDC1B81A9C767B8B81C80ED851A6A2777E0276FD32C441327D14CE9` |
| `prebuilt/dlssnr_core.dll` | 6,514,582 | `46D8DCA6A667725FBA5E7F1E7A426944FEE645E84C51DFAE497DDDB1847088B8` |
| `prebuilt/standalone_ffx_proxy/amd_fidelityfx_upscaler_dx12.dll` | 1,210,368 | `6ECBD9A887D313A071266A4C44CAF1A9F956FF4DA5D9B01388A560424A2B696B` |
| `prebuilt/vulkan/2radeonnr_vk.asi` | 281,600 | `AB5E7282C91992DAC852DD78D1267E2181A03BCD258B8F559453836921690F30` |
| `prebuilt/vulkan/2radeonnr_vulkan_worker.dll` | 1,259,520 | `49C1E92D9DAE89AF8C23C6C3F0381033946C105B7CD28943AA4E8E2009317630` |

---

## 上游项目与致谢

完整许可与声明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)：

- **2RadeonNR 与图形安装器**：[`kagennotsuki/2RadeonNR`](https://github.com/kagennotsuki/2RadeonNR)（PolyForm Noncommercial 1.0.0）
- **RedOtter / OpenRR-ASI / DLSSNR-AMD**：[TheAutomatic](https://github.com/TheAutomatic/OpenRR-ASI) · [`TheAutomatic/DLSSNR-AMD`](https://github.com/TheAutomatic/DLSSNR-AMD)（PolyForm Noncommercial 1.0.0）
- **DLSSNR-AMD 原作者**：[`mochizuki0323/DLSSNR-AMD`](https://gitlab.com/mochizuki0323/DLSSNR-AMD)（MIT）
- **OpenRR**：[`OpenNeuralRendering/OpenRR`](https://github.com/OpenNeuralRendering/OpenRR)（MIT）
- **OpenNR（RE 引擎包）**：[`zmodelerlover/OpenNR-Installer`](https://github.com/zmodelerlover/OpenNR-Installer) · [`MatheusFerreiraS/OpenNR-OptiScaler`](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler)（GPL-3.0）
- **REFramework**：[`praydog/REFramework`](https://github.com/praydog/REFramework)（MIT）
- **OptiScaler**：`10.0.0-dev` / `0.7.1-opennr`（GPL-3.0）
- **Dear ImGui**（MIT）· **MinHook**（BSD-2-Clause）
