# 2RadeonNR（原 CoGPU-For-FSRtoAMD）

> **本软件完全免费，如付费购买请立即退款！**
> 作者 / 维护者：[`kagennotsuki`](https://github.com/kagennotsuki) · 仓库：<https://github.com/kagennotsuki/2RadeonNR>
> 许可：**PolyForm Noncommercial License 1.0.0**（仅限个人非商业使用；禁止任何形式的商业倒卖、付费分发、付费群/付费网盘打包或收费代装；上游协作特别 MIT 授权与第三方声明见下方及 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）。

**基于 OptiScaler / FSR / REFramework 注入采集游戏渲染帧数据：渲染与超分 / OpenRR 光线重建由主卡执行，AMD 副卡仅独立执行 Neural Radiance（NR）推理与合成，并通过 DComp 透明覆盖层直接呈现在副卡显示器上的双卡协同方案。**

项目已全面完成 **`2RadeonNR` 全量更名**（迁移 `cogpu_*` 文件名、宏与导出符号至 `2radeonnr*`），支持 **DX12**（如《赛博朋克 2077》）、**RE 引擎 / REFramework**（如 RE9）与 **Vulkan**（如《明日方舟：终末地》）三条路线，并提供**三分包离线图形安装器（`2RadeonNR-Installer.exe`）**。

---

## 本版更新要点（`v2026.12.08` · 基于 `v2026.12.02` 以来全部更新）

- **B 形态副卡后置 XeFG 多倍帧生成（`2x–6x`）与双线程锁相架构（DX12 / RE 引擎）**：
  - 集成并适配 [`FakeMichau/dlssg-to-xefg`](https://github.com/FakeMichau/dlssg-to-xefg)（GPL-3.0）底层直调、`Model 18`、AMD RDNA4/RDNA3 INT8 WMMA、`NetworkPort` 自研光流/U-Net 核、`ShareFlows`、半分辨率 MV/Depth 与 `XeFGSplatPadded`，运行时动态加载本地 `libxess_fg.dll`（包内不夹带 Intel 专有 DLL）；
  - 重构为 `GenThread` + `PresentThread` 真双线程解耦 Ping-Pong 输出池与 6 槽引脚池，结合自研 `PhaseClock` + `MomentDelayPacer` 锁相步调器（`Queue target` / `Even pacing`）、`FLIP_DISCARD`、`DXGI_PRESENT_DO_NOT_WAIT` 防倒灌与 `Auto backpressure` 自适应防丢帧背压。
- **全端原帧锁帧器（`GameFpsLimiter`）与角落帧率/延迟浮层（HUD）**：
  - 在 DX12、RE 引擎与 Vulkan 主交换链 `Present` 出口适配高精度原帧锁帧器（支持 **关闭（默认）/ 自动贴合副卡 / 手动固定 `20–120 FPS`**，并隔离副卡合成交换链防止错锁跌帧）；
  - 新增无锁角落性能浮层（兼容 SDR / HDR10 PQ / scRGB 与 Vulkan 原生直通画面），支持精简/详细模式，展示主卡输入帧率、副卡 NR+FG 输出帧率、副卡+补帧附加延迟（`B+FG`）与估算 `PCL`。
- **全端统一热键与 `Home` 一键开关 XeFG**：
  - 将 DX12 / RE 引擎 / Vulkan 默认快捷键统一为 **`Del` 独立面板 / `End` 开关 NR / `Home` 开关 XeFG（在 `1x` 与上次记忆倍率间切换，默认 `2x`）/ `Page Up` 浮层开关 / `Page Down` 浮层精简详细**，全部支持面板内单键重绑与保存；
  - 清理 A 形态残留与误导日志，修复 OpenRR 单帧竞态误卸覆盖层、`PatchIatEntry` SEH 防《巫师3》等进程按 `Del` 闪退，以及首次打开菜单触发 UI Gate 短暂退 NR 误判。
- **全新三分包离线图形安装器（`installer/`，`2RadeonNR-Installer.exe`）**：
  - 按「Part 1 跨卡 NR 与安装器 / Part 2 DX12 与 Vulkan（RedOtter）/ Part 3 RE 引擎（OpenNR）」拆分为 3 个可合并解压至同一目录的压缩包，界面与许可清单同步标注 `dlssg-to-xefg`（GPL-3.0）及所有上游来源；
  - 将 **OptiScaler（支持显式选择 RedOtter vs OpenNR）**、**安装 OptiPatcher（可选）**、**OpenRR**、**跨卡 NR** 拆分为独立勾选层，解除游戏适配名单与硬件门槛灰锁并支持自定义 `.exe` 列表持久化与移除；
  - **OpenRR 强前置检查**：安装 OpenRR 前强制要求本机提供 `nvngx_dlssd.dll (>= 310.9.1)`，RE 引擎目录替换前自动备份并在卸载/关闭时还原；
  - **跨卡 NR 硬性权重检查与安装器目录缓存**：未提供权重时禁止安装跨卡 NR；支持已有 `CC_*.bin` 目录或选择 `nvngx_dlssnr.dll` 自动离线提取与量化生成（**`310.8.0` 仅允许使用 Silver 模型**并部署全 Silver 档位权重；**`310.9.16` 自动一并提取并部署 Silver + Small 两套全部 7 个权重**，进游戏可自由互切）；安装包已完整内置 Silver/Small 优化档位目录与 RDNA3 偏置资源，提取后的 `CC_*.bin` 会留存在安装器同级目录 `dlssnr-amd\`，后续安装无需重复提取；
  - 自动检测并清理旧版 `cogpu_*` 遗留，卸载时彻底移除游戏目录内由安装器写入的模型权重与缓存，同时保留安装器目录缓存。
- **RDNA3（RX 7000 系）`20261204-ultra-new` 模型优化 & RE 引擎 / Vulkan 完善**：
  - 解锁 RX 7000 系 Silver 与 Small 全套优化档位并新增 **实验版超级性能（`Layers = 4`）**，默认开启 `NR_TCHAIN=1`，修复 `block62` / `block63` 偏置噪点；
  - 新增 `prebuilt/reframework/plugins/2radeonnr.dll` 支持 RE 引擎，内置 UI Gate v4 自动直通、`RenoDX` 默认处理与 `agx` 曲线同步。

---

## 致谢与项目起源 / Acknowledgments & Inspiration

- **核心神经渲染运行时参考**：[**mochizuki0323 / DLSSNR-AMD**](https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases)（MIT License）
  - 本项目副卡端神经网络推理核心基于 `mochizuki0323/DLSSNR-AMD` **0.1.0-hotfix**（提交 `c538883e79d0b13601f7ddd0d5e6e231bb619aa9`），通过 [`src/stage1_dlssnr_core/build_dlssnr_core_010.py`](src/stage1_dlssnr_core/build_dlssnr_core_010.py) 剥离单卡 Hook，生成专供跨卡调度的无头 `dlssnr_core.dll`。
- **最初架构思路启发**：[**maohgad-web / Neural-coprocessor**](https://github.com/maohgad-web/Neural-coprocessor)（MIT License；另社区分支如 [NO1950/Neural-coprocessor](https://github.com/NO1950/Neural-coprocessor)）
  - “渲染主卡负责常规光栅/超分、第二张 GPU 作为协处理器执行终端神经后处理与呈现”的双卡协作思想最初受其启发，并重构为面向 AMD 副卡、D3D12↔Vulkan 共享句柄零拷贝与 DComp 直出的原生实现。
- **副卡后置 XeFG 帧生成核心参考**：[**FakeMichau / dlssg-to-xefg**](https://github.com/FakeMichau/dlssg-to-xefg)（GNU General Public License v3.0，完整许可见 [`Licenses/dlssg-to-xefg-GPL3-LICENSE.txt`](Licenses/dlssg-to-xefg-GPL3-LICENSE.txt)）
  - 本项目 `src/xefg/` 移植自其 `XeFG` 底层直调、`WaveMatrix` AMD INT8 WMMA 加速、`NetworkPort` 光流与融合 U-Net 内核、`ShareFlows`、`HalfInputs` 与 GPU Timestamp 计时模块，运行时动态加载本地 `libxess_fg.dll`（不随仓分发专有运行库），并结合自研双线程 Ping-Pong 池与锁相步调器运行于 B 形态副卡管线。
- **RedOtter（原 TheAutomatic）**：[**TheAutomatic / OpenRR-ASI**](https://github.com/TheAutomatic/OpenRR-ASI) · [**TheAutomatic / DLSSNR-AMD**](https://github.com/TheAutomatic/DLSSNR-AMD) · [**TheAutomatic / dlss-5-amd-project**](https://github.com/TheAutomatic/dlss-5-amd-project)（PolyForm Noncommercial 1.0.0；安装器集成 `OptiScaler 10.0.0-dev`、DX12 `openrr-amd`、Vulkan FFX 库与 `modeltools`）。
- **OpenNR（RE 引擎包）与 REFramework**：[**zmodelerlover / OpenNR-Installer**](https://github.com/zmodelerlover/OpenNR-Installer) · [**MatheusFerreiraS / OpenNR-OptiScaler**](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler)（GPL-3.0）· [**OpenNeuralRendering / OpenRR**](https://github.com/OpenNeuralRendering/OpenRR)（MIT）· [**praydog / REFramework**](https://github.com/praydog/REFramework)（MIT）。

---

## 核心特性 / Features

- **DX12 + RE 引擎 + Vulkan 三路线原生支持**：
  - **DX12 路线**：OptiScaler ASI 插件 (`OptiScaler/plugins/2radeonnr.asi`)（旧版 FFX 独立代理已弃用）；
  - **RE 引擎 / REFramework 路线**：`reframework/plugins/2radeonnr.dll`（导出 `reframework_plugin_initialize`）+ `OpenNR`（`OptiScaler 0.7.1-opennr` + `OpenNrRrRuntime.dll`）或 `RedOtter`；
  - **Vulkan 路线**：OptiScaler Vulkan Provider (`OptiScaler/plugins/2radeonnr_vk.asi`) + 独立 Worker (`2radeonnr_vulkan_worker.dll`)，支持 DXCore / Vulkan LUID 双卡选卡，内置 Unity Vulkan 引擎的 `MV / Depth / Jitter` Y 轴垂直翻转修复与失焦覆盖层保留开关。
- **纯神经卡 DComp 直出架构**：
  - 超分钩子仅提取当前帧 `MV`、`Depth`、曝光与 HDR 信息给神经卡，游戏主卡原版超分与 UI 零干扰；
  - **双卡显示器摆放提示**：游戏窗口请放在**神经副卡直连显示器**上，避免 Windows DWM 跨卡回拷 4K 画面。
- **接入 `DLSSNR-AMD 0.1.0-hotfix` 双处理方式与原始 HDR 管线**：
  - 菜单可直接切换 **现行处理 / `wilsjo2` / `RenoDX`**，支持 `HDR10 PQ` 与 `scRGB FP16` 原始 HDR 输入输出及 Windows SDR 白点查询；
  - 支持 `CC_SILVER_AARDWOLD_OPTIMIZED`、`CC_SMALL_FP8_OPTIMIZED`、逐模型 `Layers` 优化档位、RDNA3 `实验版超级性能 (Layers = 4)`、`Style Grade` Acceleration、`Interleaved 预设 2 (低频稳定)`，以及 `Pre history / Post history / New noise every frame` 时域与引导控制。
- **P1–P6 防闪烁与画质稳定核心**：
  - 修正 `DepthInverted` 标志位、`+Inf → 65504.0` 高亮保护、NGX MV/Depth 子矩形与独立 X/Y 轴缩放、250 ms 陈旧历史清零、动态分辨率防抖、10%–90% 截尾直方图自动曝光、3×3 细节时域稳定与 SDR/HDR 低阈值黑位恢复。
- **副卡后置 XeFG 帧生成与高精度原帧锁帧 / 性能浮层**：
  - B 形态支持在副卡 NR 完成后接续执行 **XeFG 2x–6x 多倍帧生成**（双线程解耦 Ping-Pong 输出池 + 锁相步调器 `PhaseClock` / `MomentDelayPacer` + 自适应防丢帧背压 `Auto backpressure`），支持 `WaveMatrix`（WMMA）、`NetworkPort` 与 `ShareFlows`；
  - 内置 **Present 边界原帧锁帧器**（关闭 / 自动贴合副卡 / 手动固定 `20–120 FPS`）与 **角落帧率/延迟浮层 (HUD)**（DX12 / RE 引擎 / Vulkan 全端可用，展示原生帧率、NR+FG 帧率、`B+FG` 附加延迟与估算 `PCL`）。
- **全汉化可折叠独立菜单 & 全端统一热键**：
  - DX12 / RE 引擎 / Vulkan 共用全中文可折叠独立面板与统一热键：**`Del` 独立面板 / `End` 开关 NR / `Home` 一键开关 XeFG / `Page Up` 浮层开关 / `Page Down` 浮层精简详细**；全部热键支持单键重绑并持久化至 `xess_proxy.saved.ini`；
  - 默认启动关闭 NR（`xess_proxy.nrstart.txt = 0`）与关闭 XeFG（`1x`），进游戏后按 `End` 开启 NR、按 `Home` 开启 XeFG；
  - 关闭菜单时自动恢复游戏原有 `ClipCursor` 鼠标窗口锁定框（兼容 Unity 单点锁框）。

---

## 仓库目录结构 / Repository Layout

```text
2RadeonNR/
├── src/                         # 核心源码（C++/HLSL/NGX Feature18 适配/DX12、REFramework 与 Vulkan 双端）
│   ├── vulkan/                  # Vulkan Provider、Compute 打包桥与独立菜单界面
│   └── stage1_dlssnr_core/      # DLSSNR-AMD 0.1.0-hotfix 无头 dlssnr_core.dll 构建与资产脚本
├── installer/                   # C# WinForms 离线安装器源码与 Build-Installer.ps1 分包构建脚本
├── third_party/                 # Dear ImGui v1.90.9 (MIT)、MinHook、OptiScaler Plugin SDK、Vulkan 许可
├── scripts/                     # 一键编译脚本（DX12 ASI / Vulkan Provider & Worker / SPIR-V / RDNA3 同步）
├── configs/                     # xess_proxy.* 开关配置与 dlssnr-amd.ini
├── assets/                      # RDNA3 ultra-new 同步说明（二进制资产通过 Release 分包分发）
├── prebuilt/                    # 已编译成品（DX12 ASI / REFramework DLL / Vulkan / dlssnr_core.dll）
├── verification/                # SHA256 指纹清单 (fingerprints.tsv) 与双卡互操作探针
├── LICENSE                      # PolyForm Noncommercial 1.0.0 + 上游项目 MIT 协作回馈授权
└── THIRD_PARTY_NOTICES.md       # 第三方组件与上游致谢声明
```

---

## 部署方法 / Installation

前置准备：在 **Windows 图形设置** 中将游戏 `.exe` 设为**主渲染显卡**，**并将游戏窗口放在【神经副卡】直连的显示器上**；清理游戏目录中残留的旧版 ReShade `dxgi.dll` 或 `finalimg.addon64`。

> **重要提醒**：本仓库及 Release 压缩包**不包含任何 NVIDIA 专有 DLL（`nvngx_dlssnr.dll` / `nvngx_dlssd.dll`）与 `.bin` 模型权重**，请自行准备合法来源的本地文件。

### 方式 A：图形安装器（推荐，三分包合并解压）

从 [Releases](https://github.com/kagennotsuki/2RadeonNR/releases) 下载对应分包，**解压合并到同一个普通文件夹**后运行 `2RadeonNR-Installer.exe`：
- **Part 1 — 跨卡 NR 与安装器**（必需）：`2RadeonNR-1-Core-and-Installer-*.zip`
- **Part 2 — DX12 与 Vulkan（RedOtter）**（常规 DX12 / Vulkan 游戏需要）：`2RadeonNR-2-DX12-Vulkan-RedOtter-*.zip`
- **Part 3 — RE 引擎（OpenNR）**（RE 引擎游戏需要）：`2RadeonNR-3-RE-Engine-OpenNR-*.zip`

安装器使用要点：
1. 定位游戏主程序（支持扫描与手动选游戏），确认图形接口。
2. **OptiScaler**、**安装 OpenRR**、**安装 跨卡 NR** 三个开关相互独立：
   - 选 **OptiScaler 版本**：按界面提示，**RE 引擎选 OpenNR，其他游戏选 RedOtter**；
   - 勾选 **安装 OpenRR**：需提供本机 `nvngx_dlssd.dll (>= 310.9.1)`；RE 引擎替换前自动备份原版并在卸载或关闭时恢复；
   - 勾选 **安装 跨卡 NR**：必须提供本地权重——可选已有 `CC_*.bin` 目录，或直接选择 `nvngx_dlssnr.dll` 自动提取并量化生成（`310.8.0` 仅允许 **Silver**，`310.9.16` 支持 **Silver / Small**）；首次提取后 `CC_*.bin` 会自动留存在安装器同级目录 `dlssnr-amd\` 下，后续无需重复提取。
3. 支持一键接管清理旧版 `cogpu_*` 遗留，以及按清单完整卸载（一并彻底移除游戏目录内的模型权重与空目录、保留安装包自身 `dlssnr-amd\` 缓存区权重并恢复原文件）。

### 方式 B：手工部署（进阶用户）

#### 1. DX12 游戏（如《赛博朋克 2077》）

1. **准备 OptiScaler 与模型权重**：放入 OptiScaler Nightly（`dxgi.dll`）与本地提取的 `dlssnr-amd\`（含 `CC_*.bin` 与 `shaders/`）；若存在单卡版 `OptiScaler\plugins\dlssnr-amd.asi` **必须删除**以免冲突。
2. **复制 2RadeonNR 产物**：
   - `prebuilt/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`
   - `prebuilt/OptiScaler/plugins/2radeonnr.asi` → `<游戏.exe目录>\OptiScaler\plugins\2radeonnr.asi`
   - `configs/dlssnr-amd.ini`、`configs/xess_proxy.gpu.txt` → `<游戏.exe目录>\`（如需启动默认关闭 NR，同时放入 `xess_proxy.nrstart.txt` 写入 `0`）
3. **核对 `OptiScaler.ini`**：
   ```ini
   [Upscalers]
   Dx12Upscaler = ffx
   [Plugins]
   LoadAsiPlugins = true
   [Spoofing]
   Dxgi = false
   [FrameGen]
   Enabled = false
   ```
   *(注：旧版 FFX 独立代理 `amd_fidelityfx_upscaler_dx12.dll` 路线已弃用，DX12 请统一使用 OptiScaler + `2radeonnr.asi`。)*

#### 2. RE 引擎 / REFramework 游戏（如 RE9）

1. 在游戏目录准备好 **REFramework**（`dinput8.dll`）、**OpenNR**（`OptiScaler 0.7.1-opennr` + `OpenNrRrRuntime.dll`）与本地 `dlssnr-amd\` 权重。
2. 复制 `prebuilt/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`，复制 `prebuilt/reframework/plugins/2radeonnr.dll` → `<游戏.exe目录>\reframework\plugins\2radeonnr.dll`（切勿同时安装 `OptiScaler\plugins\2radeonnr.asi`）。
3. 搭配 OpenNR OpenRR 时在 `OptiScaler.ini` 保持 `Dx12Upscaler = opennr-rr`；否则使用 `ffx`。

#### 3. Vulkan 游戏（如《明日方舟：终末地》）

1. **准备宿主与权重**：在游戏 `.exe` 目录准备好支持 `2RadeonNR Vulkan` Present 扩展的 OptiScaler 宿主，以及配套 `dlssnr-amd\` 目录（含 `CC_*.bin` 与 `shaders/wilsjo2/`）。
2. **覆盖本仓库产物**（`2radeonnr_vk.asi` 与 `2radeonnr_vulkan_worker.dll` 必须成对替换）：
   - `prebuilt/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`
   - `prebuilt/vulkan/2radeonnr_vulkan_worker.dll` → `<游戏.exe目录>\2radeonnr_vulkan_worker.dll`
   - `prebuilt/vulkan/2radeonnr_vk.asi` → `<游戏.exe目录>\OptiScaler\plugins\2radeonnr_vk.asi`
   - `configs/dlssnr-amd.ini`、`configs/xess_proxy.gpu.txt` → `<游戏.exe目录>\`
3. **核对 `OptiScaler.ini`**：`[Plugins] LoadAsiPlugins = true`、`[Upscalers] VulkanUpscaler = 2RadeonNR Vulkan`。

---

## 快捷键与菜单 / Hotkeys

| 适用路线 | 默认按键 | 功能 | 说明 |
|---|---|---|---|
| **通用** | `Insert` | OptiScaler 菜单 | 切换超分后端与查看基础信息 |
| **通用** | `Ctrl + F11` | 循环切换 NR 模型 | 在 `dlssnr-amd.ini` `[Network] Hotkey` 可改 |
| **DX12 / RE 引擎 / Vulkan** | `Del` | 2RadeonNR 独立菜单 | 调节模型 / 处理方式 / 强度 / XeFG / HDR / 快捷键（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `End` | 开启 / 关闭 NR | 启动默认关闭，进游戏后手动开启（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `Home` | 开启 / 关闭 XeFG 帧生成 | 默认关闭，在 `1x` 与上次倍率（默认 `2x`）间一键切换（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `Page Up` | 角落帧率与延迟浮层 | 开启 / 关闭左上角性能浮层（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `Page Down` | 浮层精简 / 详细模式 | 切换角落浮层信息量（可单键改绑） |

> **⚠️ 调优提示：XeFG 补帧倍率与原帧锁帧设置需要玩家自行调试**
> - **XeFG 补帧倍率（`2x–6x`，默认关闭 `1x`）**：倍率和副卡 NR + 补帧算力、分辨率密切相关。若倍帧过高导致副卡 GPU 占用打满，可能出现掉实帧或步调抖动，建议开启角落浮层（`Page Up`）边观察真实输入帧率与 `B+FG` 延迟边按实际余量选择 `2x / 3x / 4x` 等档位。
> - **原帧锁帧（`关闭 / 自动贴合副卡 / 手动固定 20–120 FPS`，默认关闭）**：当主卡原生帧率高于副卡 NR + XeFG 的稳定吞吐上限时，建议尝试 **「自动贴合副卡」** 或 **「手动固定」** 到副卡可稳定承接的基准帧率，以获得均匀平滑的输出节拍。
> - **防冲突要求**：使用 `2RadeonNR` 内置原帧锁帧时，**请勿同时开启 OptiScaler、RTSS、显卡驱动或游戏内置锁帧（多处锁帧叠加会导致节拍抖动或帧率对半跌落，请保持二选一）**。
> - 以上快捷键与 XeFG / 锁帧设置均在 `Del` 独立面板中调整，点击 **「保存设置 (saved.ini)」** 即可持久化写入 `xess_proxy.saved.ini`（另可使用 `Home` 在 `1x` 与上次使用过的开启倍率间快速切换）。

---

## 本地从源码编译 / Building from Source

前置要求：**Windows + Visual Studio 2022 (Build Tools / Community C++ x64) + Windows SDK**（Vulkan 路线还需传递 `-VulkanInclude` 指向 Vulkan Headers `include\`）。

```powershell
# DX12 OptiScaler ASI / REFramework DLL
powershell -ExecutionPolicy Bypass -File .\scripts\build_2radeonnr_asi.ps1

# Vulkan SPIR-V 着色器 + Provider + Worker
python .\scripts\build_vk_shaders.py
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_provider.ps1 -VulkanInclude <VulkanHeadersInclude>
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_worker.ps1 -VulkanInclude <VulkanHeadersInclude>
```

0.1.0-hotfix 无头核心 `dlssnr_core.dll` 构建请参考 [`src/stage1_dlssnr_core/build_dlssnr_core_010.py`](src/stage1_dlssnr_core/build_dlssnr_core_010.py) 与 [`prepare_assets_010.ps1`](src/stage1_dlssnr_core/prepare_assets_010.ps1)；安装器打包构建请参考 [`installer/Build-Installer.ps1`](installer/Build-Installer.ps1)。

---

## 已验证产物指纹 / Verified Fingerprints

详见 [`verification/fingerprints.tsv`](verification/fingerprints.tsv)：

| 文件 | 大小 (Bytes) | SHA256 |
|---|---:|---|
| `prebuilt/OptiScaler/plugins/2radeonnr.asi` | `5,628,928` | `D419C79B9A44D298DC02AEB00521499387FCDF9BF8E8CA8918E394AA2D99FC98` |
| `prebuilt/reframework/plugins/2radeonnr.dll` | `5,628,928` | `D419C79B9A44D298DC02AEB00521499387FCDF9BF8E8CA8918E394AA2D99FC98` |
| `prebuilt/dlssnr_core.dll` | `6,514,582` | `46D8DCA6A667725FBA5E7F1E7A426944FEE645E84C51DFAE497DDDB1847088B8` |
| `prebuilt/vulkan/2radeonnr_vk.asi` | `282,624` | `01E728CD8E389389CE4405E23B9D329FC60FCFA53336288483E2E8CF8DD19870` |
| `prebuilt/vulkan/2radeonnr_vulkan_worker.dll` | `5,554,688` | `A6610F82C4626AF1826F69997889E3EF7F965C20B8607E2E27059E3417A111F1` |

---

## 开源协议与协作授权 / License & Upstream Collaboration Grant

- 本仓库原创源码、适配层与配置默认采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 发布：**允许个人学习、研究、修改与非商业使用；禁止任何形式的商业倒卖、付费整合包或收费代装。**
- **上游双向协作特别授权**：为便于技术交流与上游回馈，作者 `kagennotsuki` 在 [`LICENSE`](LICENSE) 中明确向 **[mochizuki0323 / DLSSNR-AMD](https://gitlab.com/mochizuki0323/DLSSNR-AMD)** 与 **[TheAutomatic / dlss-5-amd-project](https://github.com/TheAutomatic/dlss-5-amd-project)** 的维护者与官方仓库额外授予 **MIT License** 权限，可直接复用、适配或向上游合入本仓库中的原创代码与补丁。
- 仓库内包含的第三方代码（`Dear ImGui`、`MinHook`、`OptiScaler Plugin SDK`、`dlssg-to-xefg` GPL-3.0 移植模块）及外部运行依赖（`OptiScaler`、`RedOtter / OpenRR-ASI`、`OpenNR`、`REFramework`、`DLSSNR-AMD`、`Neural-coprocessor`）均遵循其原有协议，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
