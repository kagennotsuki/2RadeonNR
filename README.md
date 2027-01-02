# 2RadeonNR（原 CoGPU-For-FSRtoAMD）

> **本软件完全免费，如付费购买请立即退款！**
> 作者 / 维护者：[`kagennotsuki`](https://github.com/kagennotsuki) · 协作者：[`NO1950`](https://github.com/NO1950)（[`NO1950/Neural-coprocessor`](https://github.com/NO1950/Neural-coprocessor)） · 仓库：<https://github.com/kagennotsuki/2RadeonNR>
> 许可：**GNU GPL-3.0**（`GPL-3.0-only`，见 [`LICENSE`](LICENSE)；第三方与独立聚合组件遵循各自原许可，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）。
> 来源与防倒卖标注：部分代码与构建成果使用了 TheAutomatic（<https://github.com/TheAutomatic>）的贡献（特殊许可说明见 [`Licenses/TheAutomatic-Permission.md`](Licenses/TheAutomatic-Permission.md)）。官方版本完全免费，作者反对收费倒卖；如付费购买请立即退款。本标注仅说明来源与作者立场，不限制接收者依据 GPL-3.0 享有的权利。

**主卡渲染游戏，副卡运行 NR（神经渲染）和可选的 XeFG（帧生成）。** `1.2.3` 正式版全面升级至 `DLSSNR-AMD 0.1.2m6`、`XeFG V13 WaveMatrix + 原生 ACO`、`OptiScaler 17fca3b9`（内置 OpenSR Vulkan→D3D12 桥接）、`OtterRR 2.1.3`、`CameraFilters 5.1.1`，补齐 RDNA4 双优化权重生成与防误选保护，优化 A/N 双卡占用率自动锁帧，并新增 N 卡 F5 引擎游戏内热切换与安装器单包文件级增量热更新协议。

**可选显卡组合**
- **双 A 卡**（AMD 主卡 + AMD 副卡）
- **双 N 卡**（NVIDIA 主卡 + NVIDIA 副卡，实验性 N 卡副卡后端，需自备对应 `nvngx_dlssnr.dll`）
- **主 A 副 N**（AMD 主卡 + NVIDIA 副卡，实验性 N 卡副卡后端，需自备对应 `nvngx_dlssnr.dll`）
- **主 N 副 A**（NVIDIA 主卡 + AMD 副卡）

[下载 1.2.3 正式版（Latest）](https://github.com/kagennotsuki/2RadeonNR/releases/tag/1.2.3) · [查看 1.2.3 完整更新日志与升级说明](CHANGELOG-1.2.3.md)

[前往下载最新 Release](https://github.com/kagennotsuki/2RadeonNR/releases) · [下弦月kagennotsuki B 站个人主页（视频教程与使用方法）](https://space.bilibili.com/22532341)

---

## 核心能力与架构定位

1. **副卡运行 NR，按游戏提供的数据选择输入**
   - 游戏提供超分接口时，优先采集颜色、运动矢量、深度、抖动和曝光等数据，通过跨卡队列传给副卡。缺少引导数据时，兼容的 DX12 和 DX11 游戏可以仅采集颜色图。
   - 使用 **`DLSSNR-AMD 0.1.2m6`** 单核心无头管线，**AMD 副卡 D3D12 直通模式默认开启**（支持 RDNA4 硬件分块纹理 `Tiled SRD` 直读直写），并支持 **1–4 层真多层 NR 叠层**与模型暖机进度 HUD。P1–P6 防闪烁校正涵盖子矩形 MV/Depth 裁剪与独立 X/Y 缩放、`DepthInverted`、高亮 `+Inf` 保护、历史重设与黑位恢复。支持 **RDNA4 双优化权重（菜单自动锁定质量档防误选）** 及 **RDNA3 全优化档位**。
2. **核心二：副卡后置官方 XeFG 多倍帧生成（`2x–6x`）+ 副卡纯帧生成模式（`nr_bypass`）**
   - 紧接副卡 NR 推理之后（或勾选 **「NR 环节直通」** 跳过 NR 计算、零 NR 算力开销只跑帧生成），复用同一份已对齐的彩色帧 + **MV + Depth** 引导数据在副卡上直接运行完整官方 **`xefgSwapChain`** 模块实现 **2x–6x** 多倍补帧，唤醒 Intel 官方独立发牌器（独立均匀发牌调度，参考 [`Coldwood1026/OptiScalerDp4aUnlock`](https://github.com/Coldwood1026/OptiScalerDp4aUnlock)，GPL-3.0），支持 **`Hardware: Independent Flip`** 与 **VRR（FreeSync）1:1 咬合**。
   - 接入上游 XeFG V13 **`WaveMatrix`（WMMA 硬件矩阵指令加速，适用 AMD RX 7000 全系与 RX 9000 全系）** 与 **原生 ACO（PAL ELF 预编译管线极限加速，适用 AMD RX 7900 系列与 RX 9000 全系）**，其他显卡或未通过驱动自检时自动安全回退标准路径；通过独立临时目录隔离加载 `libxess_fg.dll` 与 `libxell.dll`，避免与宿主挂钩冲突。
   - **内置相机滤镜（`D-PhoebeFOX / CameraFilters v5.1.1`）**：直连副卡已有真实深度纹理，支持深度雾效、真实景深、3D LUT 烘焙、多级泛光、中位数自动曝光、HDR 直方图与风格预设，可与 NR 或纯帧生成自由叠加（默认关闭零开销）。
   - **双卡占用率感知自动锁帧**：通过 `NVML` / `ADL2` / `PDH` 后台低开销采样 A 卡与 N 卡双卡占用率，副卡 `>= 92%` 掉帧自动判定过载并按实测帧率下压，双卡任意一卡 `>= 99%` 自动跳过上抬试探；宿主限帧无效时自动切入插件高精度兜底限帧（`PluginFallback`）。

---

## 1.2.3 正式版支持哪些游戏？

| 游戏路线 | 可用范围与实测示例 | 下载分包 |
| --- | --- | --- |
| 普通 DX12 | 支持有超分及部分无超分游戏。《赛博朋克 2077》《控制》《影之刃零》已验证 | 0、1、2 |
| RE 引擎（DX12） | 《生化危机 2》《生化危机 9》（独立版 `OtterRR 2.1.3` + `RX 7900 XT` XeFG 3×）已验证 | 0、1、3 |
| Vulkan | 《明日方舟：终末地》已验证 OpenSR K/L/M 桥接、界面保护与 XeFG 3× | 0、1、2 |
| DX11（仅 64 位） | 《博德之门 3》选择 `bg3_dx11.exe`，已验证有超分和无超分两种情况 | 0、1、2 |

**只运行 NR 和开启多倍帧生成对输入的要求不同。** 缺少运动矢量和深度时，DX12 无引导模式保持 1×，依赖深度的滤镜也可能不可用。NVIDIA 副卡后端仍为实验功能，现已新增 **F5 推理引擎（`nr_engine.dll`）与游戏内菜单热切换**（默认保持原有 NGX 转发；内核权重包需按需自行从上游 `wilsjo2` 获取）。

**界面保护**覆盖四条路线。若小地图附近有一圈画面没有得到增强，可按 `Del` 展开「游戏 HUD 保护」，开启掩码视图，从默认值 `0.008` 开始逐步调高颜色差异阈值（上限 `0.300`）。留意准星和浅色文字是否变模糊。独立透明度掩码不受此项影响。

[本版完整说明 1.2.3](CHANGELOG-1.2.3.md) · [1.2.0 历史说明](CHANGELOG-1.2.0.md) · [1.1.1 历史说明](CHANGELOG-1.1.1.md)

---

## 致谢与项目起源 / Acknowledgments & Inspiration

- **核心神经渲染运行时参考**：[**mochizuki0323 / DLSSNR-AMD**](https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases)（MIT License）
  - 本项目副卡端神经网络推理核心基于 `mochizuki0323/DLSSNR-AMD` **0.1.1-alpha-hotfix**（提交 `94190508`）并合入 `TheAutomatic/DLSSNR-AMD` `v0.1.1m4` 补丁，通过 [`src/stage1_dlssnr_core/build_dlssnr_core_011.py`](src/stage1_dlssnr_core/build_dlssnr_core_011.py) 剥离单卡 Hook，生成专供跨卡调度的无头 `dlssnr_core.dll`（支持副卡 D3D12 直通与 RDNA4 硬件分块纹理 `Tiled SRD`）。
- **内置相机滤镜上游**：[**D-PhoebeFOX / CameraFilters**](https://github.com/D-PhoebeFOX/CameraFilters)（`v4.1.2`，提交 `dce3d54`，完整许可见 [`Licenses/CameraFilters_LICENSE.txt`](Licenses/CameraFilters_LICENSE.txt)）
  - 本项目 `src/camera_filters/` 原样移植自其 `v4.1.2` 核心算法、HLSL 着色器变体、3D LUT 烘焙、自动曝光、HDR 直方图与预设系统，并通过 `d3d12_worker_filter.cpp` 直连副卡真实深度缓冲 `g_bTexD`。
- **最初架构思路启发**：[**maohgad-web / Neural-coprocessor**](https://github.com/maohgad-web/Neural-coprocessor)（MIT License；另社区分支如 [NO1950/Neural-coprocessor](https://github.com/NO1950/Neural-coprocessor)）
  - “渲染主卡负责常规光栅/超分、第二张 GPU 作为协处理器执行终端神经后处理与呈现”的双卡协作思想最初受其启发，并重构为面向 AMD 副卡、D3D12↔Vulkan 共享句柄零拷贝与 DComp 直出的原生实现。
- **副卡后置 XeFG 帧生成加速核心参考**：[**FakeMichau / dlssg-to-xefg**](https://github.com/FakeMichau/dlssg-to-xefg)（GNU General Public License v3.0，完整许可见 [`Licenses/dlssg-to-xefg-GPL3-LICENSE.txt`](Licenses/dlssg-to-xefg-GPL3-LICENSE.txt)）
  - 本项目 `src/xefg/` 移植自其 `WaveMatrix` AMD INT8 WMMA 加速、`NetworkPort` 光流与融合 U-Net 内核与相关加载/探测机制。运行时动态加载 `libxess_fg.dll` 与 `libxell.dll`，安装包内的 RedOtter 组件随附 Intel XeSS FG 1.3.1.78（许可见安装包内的 `Licenses/RedOtter/XeSS_LICENSE.txt`）。
- **官方 XeFG 独立发牌器唤醒参考**：[**Coldwood1026 / OptiScalerDp4aUnlock**](https://github.com/Coldwood1026/OptiScalerDp4aUnlock)（GNU General Public License v3.0，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）
  - 本项目 `src/xefg/XeFGPacing.h` 参考其实现，用于在完整官方 `xefgSwapChain` 模块中唤醒 Intel 官方均匀发牌调度器，消除补帧成团抖动。
- **NVIDIA 副卡后端转发器参考**：[**janblade / OptiScaler-F5-DLSSNR-Multipass**](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass)（GNU General Public License v3.0，基于提交 [`bc31f277`](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass/tree/bc31f277de4921cf35a2c31759742e249d65b384/OptiScaler/dlssnr/forwarder) 的 `OptiScaler/dlssnr/forwarder`；详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）
  - 本项目实验性 NVIDIA 副卡后端所使用的开源转发器 `nvngx.dll_dlssnr.dll` 参考/构建自其 `dlssnr_forwarder` 实现，配合 `src/ngx_nvidia_backend.cpp` 在 NVIDIA 副卡上完成 NGX / DLSS 5（`nvngx_dlssnr.dll`）隔离初始化与逐帧参数转发；RTX 20 / 30 / 40 系跨代兼容版 `nvngx_dlssnr.dll` 的本地重建方法则源自 [**clshortfuse / openNR**](https://github.com/clshortfuse/openNR)（安装器与离线包本身不包含任何 NVIDIA 专有 DLL）。
- **RedOtter / TheAutomatic**：[**TheAutomatic / OtterRR**](https://github.com/TheAutomatic/OtterRR)（原 `OpenRR-ASI`）· [**TheAutomatic / DLSSNR-AMD**](https://github.com/TheAutomatic/DLSSNR-AMD) · [**TheAutomatic / dlss-5-amd-project**](https://github.com/TheAutomatic/dlss-5-amd-project)（其 fork 自身修改、独立 `OtterRR.asi`、参数包与打包/模型工具声明为 PolyForm Noncommercial 1.0.0；本项目已获聊天特别许可的指定代码部分按特别许可纳入 GPL-3.0 组合，未修改独立 PolyForm 组件保持原许可并附完整声明。安装器集成 RedOtter 2.3.3 `OptiScaler 10.0.0-dev`、DX12 `OtterRR 2.0.1` 含 RDNA3 全 7 档适配、Vulkan FFX 库与 `modeltools`）。
- **OpenNR（历史版本）与 REFramework**：[**zmodelerlover / OpenNR-Installer**](https://github.com/zmodelerlover/OpenNR-Installer) · [**MatheusFerreiraS / OpenNR-OptiScaler**](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler)（`0.7.2-opennr`，GPL-3.0）· [**OpenNeuralRendering / OpenRR**](https://github.com/OpenNeuralRendering/OpenRR)（0.1.0–0.1.7 为 MIT；上游 0.1.7 之后公开发布版本为 `GPL-3.0-or-later`，见上游 `README.md`）· [**praydog / REFramework**](https://github.com/praydog/REFramework)（MIT）。
- **其他随附 GPL-3.0 运行库**：`dlssg_to_fsr3_amd_is_better.dll` 源自 [Nukem9/dlssg-to-fsr3](https://github.com/Nukem9/dlssg-to-fsr3)（GPL-3.0），作为独立运行库按 GPL-3.0 原样提供。

---

## 配套支撑特性 / Supporting Features

- **四条游戏接入路线**
  - **DX12 路线**：OptiScaler ASI 插件 (`OptiScaler/plugins/2radeonnr.asi`)；
  - **RE 引擎**：RedOtter + REFramework + `reframework/plugins/2radeonnr.dll`，光线重建使用独立版 OtterRR；
  - **Vulkan 路线**：OptiScaler Vulkan Provider (`OptiScaler/plugins/2radeonnr_vk.asi`) + Worker (`2radeonnr_vulkan_worker.dll`)，含 DXCore / Vulkan LUID 双卡选卡与 Unity Vulkan `MV / Depth / Jitter` Y 轴翻转修正。
  - **64 位 DX11**：`OptiScaler/plugins/2radeonnr_dx11.asi`，与 Vulkan 共用副卡模块。
- **DComp 独立覆盖层直出与 UI 自动直通**：
  - 副卡推理与补帧完成后通过 DComp 透明覆盖层直接显示（游戏窗口请放在**神经副卡直连显示器**上避免跨卡回拷）；打开游戏内 UI/菜单时自动退回原生直通，关闭 UI 后自动恢复。
- **围绕核心的稳态辅助：原帧锁帧、角落性能浮层与统一热键**：
  - 通过宿主执行 **原帧锁帧**（关闭 / 自动贴合副卡 / 手动 `20–120 FPS`）与 **角落性能浮层 (HUD)**（DX12 / RE / Vulkan 全端可用，展示原生 FPS、NR+FG FPS、`B+FG` 延迟与估算 `PCL`）；
  - 全汉化独立面板与统一热键：**`Del` 独立面板 / `End` 开关 NR / `Home` 一键开关 XeFG / `Page Up` 浮层开关 / `Page Down` 浮层精简详细**（默认启动关闭 NR 与 XeFG，热键均可单键重绑并写入 `xess_proxy.saved.ini`），关闭菜单自动恢复 `ClipCursor` 鼠标框。

---

## 仓库目录结构 / Repository Layout

```text
2RadeonNR/
├── src/                         # 核心源码（C++/HLSL/NGX Feature18 适配/DX12、REFramework 与 Vulkan）
│   ├── camera_filters/          # D-PhoebeFOX / CameraFilters v4.1.2 副卡相机滤镜移植
│   ├── vulkan/                  # Vulkan Provider、Compute 打包桥与独立菜单界面
│   ├── dx11/                    # 64 位 DX11 采集及界面保护
│   ├── optiscaler_host/         # 跨卡 Present 与引导数据的 OptiScaler 宿主补丁
│   └── stage1_dlssnr_core/      # 无头 dlssnr_core.dll（0.1.1 + m4）构建与着色器脚本
├── installer/                   # C# WinForms 离线安装器源码、payload-lock.json 与构建脚本
├── Licenses/                    # 第三方开源许可文本（含 CameraFilters、dlssg-to-xefg 等）
├── third_party/                 # Dear ImGui v1.90.9 (MIT)、MinHook、OptiScaler Plugin SDK、Vulkan 许可
├── scripts/                     # 一键编译脚本（DX12 ASI / Vulkan Provider & Worker / SPIR-V / RDNA3 同步）
├── configs/                     # xess_proxy.* 开关配置与 dlssnr-amd.ini
├── assets/                      # RDNA3 ultra-new 同步说明（二进制资产通过 Release 安装包分发）
├── prebuilt/                    # 已编译成品（DX12 ASI / REFramework DLL / Vulkan / dlssnr_core.dll）
├── verification/                # SHA256 指纹清单 (fingerprints.tsv) 与双卡互操作探针
├── LICENSE                      # GNU General Public License v3.0 (GPL-3.0) 全文
└── THIRD_PARTY_NOTICES.md       # 第三方组件与上游致谢声明
```

---

## 使用方法与部署 / Usage & Installation

> **📺 视频教程与详细使用演示优先看这里：**
> 👉 **[下弦月kagennotsuki 哔哩哔哩个人主页（点击前往观看完整视频教程）](https://space.bilibili.com/22532341)**

### ⚠️ 使用前必看注意事项（非常重要！）
1. **游戏内的“帧生成”不要开**（只使用 2RadeonNR 在副卡运行的 XeFG 帧生成，避免与游戏自带帧生成冲突或掉帧）。
2. **建议优先开启游戏超分，以取得运动矢量和深度。** 如果游戏没有超分或希望使用原生分辨率，DX12 与 64 位 DX11 可尝试关闭超分运行 NR。Vulkan 不承诺无超分可用。
3. **如果要开启 2RadeonNR 的帧生成，在开启之前非常建议先打开「自动锁帧」**：
   - **2RadeonNR 帧生成开启方式**：按 `Del` 打开 2RadeonNR 独立菜单，在里面修改 **「帧生成倍数」**（`2x–6x`，改完后也可用 `Home` 键快捷开关）；
   - **开启前先开自动锁帧**：在 `Del` 菜单里 **「帧生成倍数」下面** 的锁帧选项（`原帧锁帧 (XeFG FPS cap)`）中先选择 **「自动锁帧 (按喂帧连续性)」**，再调高帧生成倍数；同时请关闭 RTSS / 显卡驱动 / 游戏内其他锁帧，避免互相干扰。
4. **显示器与显卡设置**：在 **Windows 图形设置** 中将游戏 `.exe` 设为**主渲染显卡**，**并将游戏窗口放在【副卡】直连的显示器上**；清理游戏目录中残留的旧版 ReShade `dxgi.dll` 或 `finalimg.addon64`。

### 常用默认快捷键（可在 `Del` 菜单内自行改绑）
- **`Del`**：打开 / 关闭 2RadeonNR 独立设置面板（修改 NR 模型、强弱、**2RadeonNR 帧生成倍数**、**自动锁帧**等）
- **`End`**：一键开启 / 关闭 NR（启动默认关闭，进游戏画面后再按 `End` 开启）
- **`Home`**：一键开启 / 关闭 **2RadeonNR 的 XeFG 多倍帧生成**（最高支持 6 倍；在 `1x` 与你设定过的倍数之间切换，开启前请先开好“自动锁帧”）
- **`Page Up` / `Page Down`**：开启角落性能浮层 / 切换浮层精简与详细模式
- **`Insert`**：打开 OptiScaler 宿主菜单

> **重要提醒**：本仓库及 Release 压缩包**不包含任何 NVIDIA 专有 DLL（`nvngx_dlssnr.dll` / `nvngx_dlssd.dll`）与 `.bin` 模型权重**，请自行准备合法来源的本地文件。

### 方式 A：图形安装器 + 完整单包 / 四分包一键整合（推荐）

**从 1.2.1 或更早版本升级建议下载完整包。** 推荐下载 [1.2.3 完整包（377.86 MiB）](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.3/2RadeonNR-1.2.3-Full.zip)，只解压外层 ZIP。也可以按上表选择编号分包及 `2RadeonNR-OneClick-Extract.cmd`（详见 [CHANGELOG-1.2.3.md](CHANGELOG-1.2.3.md)）。

关闭游戏和旧安装器，将所需编号 ZIP 和 `2RadeonNR-OneClick-Extract.cmd` 放到同一空文件夹，双击脚本。确认版本和路线后按回车打开安装器。

后续升级可点击「热更新」选择**单个文件级增量热更新包（自 `1.2.3 → 1.2.4+` 原生支持）**、完整 ZIP，或按住 Ctrl 多选匹配的分包。脚本和安装器都先写临时文件，校验后再改名。**热更新只替换安装器目录中的组件，重启后还需对每个游戏执行「预览并安装」。**

#### 安装步骤

1. 定位游戏主程序（支持扫描与手动选游戏），确认图形接口。
2. 按所选图形接口选择 **OptiScaler**、**安装 OpenRR** 和 **安装跨卡 NR**。
   - 四条路线统一使用 RedOtter 宿主。RE 引擎选择 REFramework 路线，DX11 和 Vulkan 不勾选 OpenRR；
   - 安装器为普通 DX12 和 RE 引擎提供 **安装 OpenRR** 选项，需提供本机 `nvngx_dlssd.dll (>= 310.9.1)`。RE 引擎替换前自动备份原文件，卸载或关闭 OpenRR 时恢复。
   - 勾选 **安装 跨卡 NR**：必须提供本地权重——可选已有 `CC_*.bin` 目录，或直接选择 `nvngx_dlssnr.dll` 自动提取并量化生成（`310.8.0` 仅允许 **Silver**，`310.9.16` 支持 **Silver / Small**）；首次提取后 `CC_*.bin` 会自动留存在安装器同级目录 `dlssnr-amd\` 下，后续无需重复提取。
   - 如勾选 **「同时安装 N 卡副卡后端（实验）」**：安装器会自动检测本机 NVIDIA 显卡代数与 DLL 数字签名——**RTX 50 系（Blackwell）可用官方原版，RTX 20/30/40 系将自动禁止安装或静默复用官方原版**，请点击「选 N卡 DLL…」选择 ShortFuse OpenNR 跨代重建版 `nvngx_dlssnr.dll`。
3. 支持一键接管清理旧版 `cogpu_*` 遗留，以及按清单完整卸载（一并彻底移除游戏目录内的模型权重与空目录、保留安装包自身 `dlssnr-amd\` 缓存区权重并恢复原文件）。

### 方式 B：手工部署（进阶用户）

使用同一发行包中的宿主、插件、核心和 `dlssnr-amd/` 着色器资产。将本地模型权重放入该版本的 `dlssnr-amd/`，覆盖升级时一并更新着色器。

#### 1. DX12 游戏（如《赛博朋克 2077》）

1. **准备 OptiScaler 与模型权重**：从安装包取 `payload/redotter/host/OptiScaler.dll`，按游戏代理入口放置（2077 常用 `dxgi.dll`）。准备该版本的 `dlssnr-amd/` 资产和本地权重。如已安装单卡版 `OptiScaler/plugins/dlssnr-amd.asi`，先移除该插件以免冲突。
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
    [FrameGen]
    Enabled = true
    FGInput = dlssg
    FGOutput = nofg
   ```
   *(注：旧版 FFX 独立代理 `amd_fidelityfx_upscaler_dx12.dll` 路线已弃用，DX12 请统一使用 OptiScaler + `2radeonnr.asi`。)*

#### 2. RE 引擎 / REFramework 游戏（如 RE9）

1. 使用本版 RedOtter 宿主和 REFramework（`dinput8.dll`）。不要混用旧版 OpenNR 底包。
2. 复制 `prebuilt/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`，复制 `prebuilt/reframework/plugins/2radeonnr.dll` → `<游戏.exe目录>\reframework\plugins\2radeonnr.dll`（切勿同时安装 `OptiScaler\plugins\2radeonnr.asi`）。
3. 默认设置 `LoadAsiPlugins = false`。需要光线重建时，独立版 OtterRR 位于 `OptiScaler/custom/OtterRR/dlssd/nvngx_dlssd.dll`。

#### 3. Vulkan 游戏（如《明日方舟：终末地》）

1. **准备宿主与权重**：从安装包取 `payload/2radeonnr/vkhost/OptiScaler.dll`，按游戏代理入口放置在 `.exe` 目录（终末地用 `d3d12.dll`）。同时准备该版本的 `dlssnr-amd/` 资产和本地权重。
2. **覆盖本仓库产物**（`2radeonnr_vk.asi` 与 `2radeonnr_vulkan_worker.dll` 必须成对替换）：
   - `prebuilt/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`
   - `prebuilt/vulkan/2radeonnr_vulkan_worker.dll` → `<游戏.exe目录>\2radeonnr_vulkan_worker.dll`
   - `prebuilt/vulkan/2radeonnr_vk.asi` → `<游戏.exe目录>\OptiScaler\plugins\2radeonnr_vk.asi`
   - `configs/dlssnr-amd.ini`、`configs/xess_proxy.gpu.txt` → `<游戏.exe目录>\`
3. **核对 `OptiScaler.ini`**：`[Plugins] LoadAsiPlugins = true`、`[Upscalers] VulkanUpscaler = 2RadeonNR Vulkan`。

#### 4. 64 位 DX11 游戏

使用本版 RedOtter 宿主、`prebuilt/dx11/2radeonnr_dx11.asi` 和 `prebuilt/vulkan/2radeonnr_vulkan_worker.dll`。将插件放入 `OptiScaler/plugins/`，共享副卡模块放在游戏主程序旁。启用 ASI 插件，关闭游戏帧生成。不要混装 DX12 和 Vulkan 插件。

---

## 快捷键与菜单 / Hotkeys

| 适用路线 | 默认按键 | 功能 | 说明 |
|---|---|---|---|
| **通用** | `Insert` | OptiScaler 菜单 | 切换超分后端与查看基础信息 |
| **通用** | `Ctrl + F11` | 循环切换 NR 模型 | 在 `dlssnr-amd.ini` `[Network] Hotkey` 可改 |
| **DX12 / RE 引擎 / Vulkan** | `Del` | 2RadeonNR 独立菜单 | 调节模型 / 真多层 NR 叠层 / **NR 环节直通（副卡纯帧生成）** / XeFG / **CameraFilters 相机滤镜** / HDR / 快捷键（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `End` | 开启 / 关闭 NR | 启动默认关闭，进游戏后手动开启（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `Home` | 开启 / 关闭 XeFG 帧生成 | 默认关闭，在 `1x` 与上次倍率（默认 `2x`）间一键切换（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `Page Up` | 角落帧率与延迟浮层 | 开启 / 关闭左上角性能浮层（可单键改绑） |
| **DX12 / RE 引擎 / Vulkan** | `Page Down` | 浮层精简 / 详细模式 | 切换角落浮层信息量（可单键改绑） |

> **⚠️ 调优提示：XeFG 补帧倍率与原帧锁帧设置需要玩家自行调试**
> - **XeFG 补帧倍率（`2x–6x`，默认关闭 `1x`）**：倍率和副卡 NR + 补帧算力、分辨率密切相关。若倍帧过高导致副卡 GPU 占用打满，可能出现掉实帧或步调抖动，建议开启角落浮层（`Page Up`）边观察真实输入帧率与 `B+FG` 延迟边按实际余量选择 `2x / 3x / 4x` 等档位。
> - **原帧锁帧（`关闭 / 自动贴合副卡 / 手动固定 20–120 FPS`，默认关闭）**：当主卡原生帧率高于副卡 NR + XeFG 的稳定吞吐上限时，建议尝试 **「自动贴合副卡」** 或 **「手动固定」** 到副卡可稳定承接的基准帧率，以获得均匀平滑的输出节拍。
> - NR 菜单临时覆盖宿主的帧率上限，关闭后恢复原值。启用时请关闭 RTSS、驱动和游戏内的额外限帧，避免重复限速。
> - 以上快捷键与 XeFG / 锁帧设置均在 `Del` 独立面板中调整，点击 **「保存设置 (saved.ini)」** 即可持久化写入 `xess_proxy.saved.ini`（另可使用 `Home` 在 `1x` 与上次使用过的开启倍率间快速切换）。

---

## 本地从源码编译 / Building from Source

前置要求：**Windows + Visual Studio 2022 (Build Tools / Community C++ x64) + Windows SDK**（Vulkan 路线还需传递 `-VulkanInclude` 指向 Vulkan Headers `include\`）。

```powershell
# DX12 OptiScaler ASI / REFramework DLL
powershell -ExecutionPolicy Bypass -File .\scripts\build_2radeonnr_asi.ps1

# Vulkan SPIR-V 着色器 + Provider + Worker
python .\scripts\build_vk_shaders.py
$vkInclude = 'C:\Vulkan-Headers\include' # 替换为本机的 Vulkan Headers 路径
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_provider.ps1 -VulkanInclude $vkInclude
powershell -ExecutionPolicy Bypass -File .\scripts\build_dx11_provider.ps1
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_worker.ps1 -VulkanInclude $vkInclude
```

无头核心 `dlssnr_core.dll` 以 `0.1.1-alpha-hotfix`（`94190508`）+ `v0.1.1m4` 为基线，构建入口见 [`build_dlssnr_core_011.py`](src/stage1_dlssnr_core/build_dlssnr_core_011.py)（传 `--m4` 启用 RDNA4 硬件分块纹理）。资产通过 [`prepare_assets_011.ps1`](src/stage1_dlssnr_core/prepare_assets_011.ps1) 准备。Vulkan 宿主与实验性 DX11 入口分别由 [`build_cross_gpu_optiscaler.ps1`](scripts/build_cross_gpu_optiscaler.ps1) 和 [`build_dx11_provider.ps1`](scripts/build_dx11_provider.ps1) 构建。安装器源码和基础打包脚本见 [`installer/`](installer/)，完整安装包见 [Releases](https://github.com/kagennotsuki/2RadeonNR/releases)。

### 四条路线的宿主补丁

参见 [统一宿主构建脚本](scripts/build_cross_gpu_optiscaler.ps1) 和 [补丁目录](src/optiscaler_host/)。RE 路线的独立版 OtterRR 使用 [专用构建脚本](scripts/build_otterrr_re_dll.ps1)。[四分包打包工具](scripts/package_ota.py) 从已验证的双后端安装器目录生成清单、分包、解压脚本、完整包和校验值。

---

## 已验证产物指纹 / Verified Fingerprints

详见 [`verification/fingerprints.tsv`](verification/fingerprints.tsv)：

| 文件 | 大小 (Bytes) | SHA256 |
|---|---:|---|
| `prebuilt/dlssnr_core.dll` | `9,130,848` | `08829CE23C5BEC653092096680BEDF91C16BD7ADCCA4B761575EEEB4A6FD7C22` |
| `prebuilt/dx11/2radeonnr_dx11.asi` | `419,328` | `1CDC1BED4E08987D9BFF687D9C0BB88AA912AA51679CDBEC3DB59897F81D9F46` |
| `prebuilt/OptiScaler/plugins/2radeonnr.asi` | `11,436,032` | `9FEB2BF6405E49AE87B2E468FE1EB4118F9B42A3F487635CA62C8BEC9F0DB5F9` |
| `prebuilt/re-otterrr/nvngx_dlssd.dll` | `3,084,869` | `43CC83241776190FFC7905A60DE8DB85B633EB2D42A39069F7B98072363C6EE2` |
| `prebuilt/reframework/plugins/2radeonnr.dll` | `11,436,032` | `9FEB2BF6405E49AE87B2E468FE1EB4118F9B42A3F487635CA62C8BEC9F0DB5F9` |
| `prebuilt/vulkan/2radeonnr_vk.asi` | `584,192` | `7B9B0C893E7FD2C81144E4B23112565239E04E131CB093229F2E5F177D354E11` |
| `prebuilt/vulkan/2radeonnr_vulkan_worker.dll` | `11,189,760` | `8C4333D8BD25F2868F1376B648F63F876458172A26243EC6CCD543582AB62899` |
| `prebuilt/nvidia/nr_engine.dll` | `812,032` | `B3DEB24D169DA4639485F2A2A97DFA869B399A27A00D2DEE86FFEC6EDCB622A4` |
| `prebuilt/nvidia/nr_kernels_kit.exe` | `788,992` | `0A00DD43428A67C637494666877CB8DBA17FA020CD93031A21310AB71F782B0D` |

---

## 项目许可与对应源码 / License & Corresponding Source

- **主作品许可（GPL-3.0）**：由于本项目主插件、副卡工作进程及修改版宿主包含或基于 GPL-3.0 组件（包括 `FakeMichau/dlssg-to-xefg`、`Coldwood1026/OptiScalerDp4aUnlock`、`OptiScaler` 宿主补丁、`janblade` 转发器等），本项目的 GPL 组合作品——包括主插件（`2radeonnr.asi`、`2radeonnr.dll`）、Vulkan 副卡工作进程（`2radeonnr_vulkan_worker.dll`）、`src/optiscaler_host/` 宿主补丁及由其编译的修改版 `OptiScaler.dll`、安装器源码与打包脚本——统一按 **[GNU GPL-3.0](LICENSE)**（`GPL-3.0-only`）授权。按 GPL 第 4、10 条，任何接收者均享有 GPL 赋予的使用、修改与再分发权利；本项目不再对 GPL 组合作品附加非商业限制或特定 AI 服务排除条款。
- **官方免费与防倒卖标注**：本软件官方发布版本完全免费，收费买到请立即退款。部分代码与构建成果使用了 TheAutomatic 的贡献；上述免费与反倒卖内容属于来源和作者立场标注，不构成对 GPL-3.0 权利的限制。
- **TheAutomatic 特别许可与第三方许可边界**：
  - `TheAutomatic/DLSSNR-AMD` 分支的 m9/m4 指定修改及 RE 版 OtterRR 修改版 `nvngx_dlssd.dll` 中属于 TheAutomatic 的部分，依据特别许可纳入 GPL-3.0 组合使用；对话原话摘录、执行解释与离线凭证指纹见 [`Licenses/TheAutomatic-Permission.md`](Licenses/TheAutomatic-Permission.md)。（在研 `012m6` 核心及第三方作者 `sbliuyongxin` 提交 `b214bfc3` 的发布前边界见该文件说明。）
  - 未修改、作为独立组件原样分发的第三方 PolyForm 内容（如未修改的独立 `OtterRR.asi`、参数预设包、上游列为 PolyForm 的预编译记录等）仍按 **PolyForm Noncommercial 1.0.0** 提供，完整附原许可与全部 `Required Notice:`；按 GPL 第 5 条属于独立聚合作品时，本包整体许可不会限制其中 GPL-3.0 组件的接收者权利。
  - MIT、BSD、Apache-2.0 组件（`Dear ImGui`、`MinHook`、`OptiScaler Plugin SDK`、mochizuki 原版 `DLSSNR-AMD`、CameraFilters 等）保留各自版权声明与许可文本；Intel XeSS 头文件与运行库、AMD 二进制库等遵循其各自许可证。逐项说明见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
- **对应源码（Corresponding Source，GPL 第 1、6 条）**：在通过网络提供 GPL-3.0 二进制下载的同一发布页面（或紧随其后的明确指引位置），同步提供等价获取方式的机器可读对应源码包（含编译脚本、宿主补丁与固定版本的子模块信息；仅链接上游仓库首页不足以替代修改版宿主或本组合作品的对应源码）。详细源码对应关系与第三方声明见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
- **历史版本与既往授权**：原 `LICENSE` 中的 PolyForm Noncommercial 与 No Claude 附加条款不再适用于后续按 GPLv3 发布的版本；历史版本已合法授予接收者的许可及此前向特定上游作出的 MIT 合作回馈授权，按各自原有约定继续有效，不因本次换证而追溯撤销。
