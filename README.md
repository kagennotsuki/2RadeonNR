# 2RadeonNR（原 CoGPU-For-FSRtoAMD）

> **本软件完全免费，如付费购买请立即退款！**
> 作者 / 维护者：[`kagennotsuki`](https://github.com/kagennotsuki) · 协作者：[`NO1950`](https://github.com/NO1950)（[`NO1950/Neural-coprocessor`](https://github.com/NO1950/Neural-coprocessor)） · 仓库：<https://github.com/kagennotsuki/2RadeonNR>
> 许可：**PolyForm 非商业许可 1.0.0 + [No Claude 附加条款](LICENSE#2radeonnr-no-claude-addendum)**（仅限个人非商业使用；禁止任何形式的商业倒卖、付费分发、付费群/付费网盘打包或收费代装；上游协作特别 MIT 授权与第三方声明见下方及 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）。

**核心能力：由主卡负责游戏渲染与超分 / 光线重建，副卡独立运行带有完整运动矢量（MV）与深度（Depth）数据的 DLSS 5（Neural Radiance）画质推理（支持 1–4 层真多层叠层，亦可开启「NR 环节直通」仅做纯帧生成）、带有完整运动矢量（MV）与深度（Depth）数据的 XeFG 多倍帧生成（最高支持到 6 倍 / `2x–6x`），以及直连副卡真实深度的内置相机滤镜（`CameraFilters v4.1.2`），并通过独立覆盖层直接呈现在副卡显示器上。**

**现已全面支持以下四种显卡搭配：**
- **双 A 卡**（AMD 主卡 + AMD 副卡）
- **双 N 卡**（NVIDIA 主卡 + NVIDIA 副卡，实验性 N 卡副卡后端，需自备对应 `nvngx_dlssnr.dll`）
- **主 A 副 N**（AMD 主卡 + NVIDIA 副卡，实验性 N 卡副卡后端，需自备对应 `nvngx_dlssnr.dll`）
- **主 N 副 A**（NVIDIA 主卡 + AMD 副卡）

其余能力（DX12 / RE 引擎 / Vulkan 三路线跨卡采集、宿主原帧自动锁帧、角落性能浮层、UI 自动直通、统一热键及离线图形安装器）均围绕上述两大副卡核心展开，用于保障稳定接管、画面节奏与开箱即用。

[前往下载最新 Release](https://github.com/kagennotsuki/2RadeonNR/releases) · [下弦月kagennotsuki B 站个人主页（视频教程与使用方法）](https://space.bilibili.com/22532341)

---

## 核心能力与架构定位

1. **核心一：AMD 副卡独立执行带运动矢量与深度引导的 NR 推理（`dlssnr_core.dll`）**
   - 从游戏超分入口零阻塞采集当前渲染帧颜色、**运动矢量（MV）**、**深度（Depth）**、抖动（Jitter）、曝光及 HDR（`HDR10 PQ` / `scRGB FP16`）数据，通过 6 槽环形队列跨卡传给 AMD 副卡独立推理，主卡不承担 NR 算力开销。
   - 使用 `DLSSNR-AMD 0.1.1-alpha-hotfix`（`94190508`）+ `TheAutomatic v0.1.1m4` 处理管线，**AMD 副卡 D3D12 直通模式默认开启**（支持 RDNA4 硬件分块纹理 `Tiled SRD` 直读直写），并支持 **1–4 层真多层 NR 叠层**与模型暖机进度 HUD。P1–P6 防闪烁校正涵盖子矩形 MV/Depth 裁剪与独立 X/Y 缩放、`DepthInverted`、高亮 `+Inf` 保护、历史重设与黑位恢复。支持 RDNA4 及 RDNA3 全优化档位。
2. **核心二：副卡后置官方 XeFG 多倍帧生成（`2x–6x`）+ 副卡纯帧生成模式（`nr_bypass`）**
   - 紧接副卡 NR 推理之后（或勾选 **「NR 环节直通」** 跳过 NR 计算、零 NR 算力开销只跑帧生成），复用同一份已对齐的彩色帧 + **MV + Depth** 引导数据在副卡上直接运行完整官方 **`xefgSwapChain`** 模块实现 **2x–6x** 多倍补帧，唤醒 Intel 官方独立发牌器（独立均匀发牌调度，参考 [`Coldwood1026/OptiScalerDp4aUnlock`](https://github.com/Coldwood1026/OptiScalerDp4aUnlock)，GPL-3.0），支持 **`Hardware: Independent Flip`** 与 **VRR（FreeSync）1:1 咬合**。
   - 同步 [`FakeMichau/dlssg-to-xefg`](https://github.com/FakeMichau/dlssg-to-xefg)（`b17 / b18 / b20 / b22`，GPL-3.0）的 AMD INT8 `WaveMatrix`（WMMA）与 `NetworkPort` 光流/融合加速（无波矩阵设备回退 INT8 点积；NVIDIA 副卡自动跳过），并通过独立临时目录隔离加载 `libxess_fg.dll` 与 `libxell.dll`，避免与宿主挂钩冲突。
   - **内置相机滤镜（`D-PhoebeFOX / CameraFilters v4.1.2`）**：直连副卡已有真实深度纹理，支持深度雾效、真实景深、3D LUT 烘焙、多级泛光、中位数自动曝光、HDR 直方图与 6 组一键风格预设，可与 NR 或纯帧生成自由叠加（默认关闭零开销）。
   - **极简薄层管线与宿主原帧锁帧**：采用单层薄呈交线程 + 仅检测喂帧连续性的自动锁帧，全部原帧锁帧（手动 / 自动贴合副卡）直接委托给各路线 OptiScaler 宿主执行（无内置休眠锁帧，延迟更低）。

---

## 本版更新（1.1.1）

- **《生化危机 9》菜单兼容性**。针对按 `Del` 打开菜单可能闪退的问题，REFramework 路线改用导入表处理输入，避免重复挂钩系统键鼠函数。其他路线遇到已被接管的输入函数时会跳过该函数。
- **自动锁帧**区分游戏上游卡顿与副卡或呈现队列过载。上游短时卡顿会暂停稳定计时，避免误降帧率。调整预热、连续掉帧降档、恢复提档与失败后的重试间隔。
- **双卡性能记录**在独立线程采集主副卡利用率、功耗和复制引擎负载，与帧率及降噪耗时一起写入 `2radeonnr_perf.csv`。可用指标取决于显卡和驱动。可在菜单中关闭主诊断日志以停止记录。
- **《鸣潮》独立菜单**改善菜单打开后游戏仍接收键鼠输入、光标异常和热键重新绑定问题。增加与 OptiScaler 菜单的联动，减少相互遮挡。
- **《影之刃零》与虚幻引擎 5**修复纹理池复用时误判颜色纹理尺寸变化引起的画面冻结。
- **界面自动直通**使用快慢两种判断。默认空档达到 150 毫秒、期间游戏至少提交 4 帧且仍在刷新时可快速切换。其余情况默认等到 800 毫秒，减少短时卡顿或超分重建导致的误触发。
- **画面与兼容性**针对《燕云十六声》的性能浮层增加命令列表类型检查。Vulkan 路线在重新获得焦点或长时间停顿后重置帧序列。
- **诊断日志**减少双缓冲纹理交替产生的重复记录。`xess_proxy.log` 和性能记录文件各自限制为 100 MiB。后端日志单独管理。

[完整更新与升级说明](CHANGELOG-1.1.1.md) · [1.1.1 下载页面](https://github.com/kagennotsuki/2RadeonNR/releases/tag/1.1.1)

DX11 的原生 OptiScaler 与 ReShade 入口，以及 Vulkan OpenRR 共存均为**实验功能，游戏内未测试**，安装器暂未提供这两类安装选项。

[历史版本 1.1.0 功能说明与测试记录](https://github.com/kagennotsuki/2RadeonNR/releases/tag/1.1.0)

---

## 致谢与项目起源 / Acknowledgments & Inspiration

- **核心神经渲染运行时参考**：[**mochizuki0323 / DLSSNR-AMD**](https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases)（MIT License）
  - 本项目副卡端神经网络推理核心基于 `mochizuki0323/DLSSNR-AMD` **0.1.1-alpha-hotfix**（提交 `94190508`）并合入 `TheAutomatic/DLSSNR-AMD` `v0.1.1m4` 补丁，通过 [`src/stage1_dlssnr_core/build_dlssnr_core_011.py`](src/stage1_dlssnr_core/build_dlssnr_core_011.py) 剥离单卡 Hook，生成专供跨卡调度的无头 `dlssnr_core.dll`（支持副卡 D3D12 直通与 RDNA4 硬件分块纹理 `Tiled SRD`）。
- **内置相机滤镜上游**：[**D-PhoebeFOX / CameraFilters**](https://github.com/D-PhoebeFOX/CameraFilters)（`v4.1.2`，提交 `dce3d54`，完整许可见 [`Licenses/CameraFilters_LICENSE.txt`](Licenses/CameraFilters_LICENSE.txt)）
  - 本项目 `src/camera_filters/` 原样移植自其 `v4.1.2` 核心算法、HLSL 着色器变体、3D LUT 烘焙、自动曝光、HDR 直方图与预设系统，并通过 `d3d12_worker_filter.cpp` 直连副卡真实深度缓冲 `g_bTexD`。
- **最初架构思路启发**：[**maohgad-web / Neural-coprocessor**](https://github.com/maohgad-web/Neural-coprocessor)（MIT License；另社区分支如 [NO1950/Neural-coprocessor](https://github.com/NO1950/Neural-coprocessor)）
  - “渲染主卡负责常规光栅/超分、第二张 GPU 作为协处理器执行终端神经后处理与呈现”的双卡协作思想最初受其启发，并重构为面向 AMD 副卡、D3D12↔Vulkan 共享句柄零拷贝与 DComp 直出的原生实现。
- **副卡后置 XeFG 帧生成加速核心参考**：[**FakeMichau / dlssg-to-xefg**](https://github.com/FakeMichau/dlssg-to-xefg)（GNU General Public License v3.0，完整许可见 [`Licenses/dlssg-to-xefg-GPL3-LICENSE.txt`](Licenses/dlssg-to-xefg-GPL3-LICENSE.txt)）
  - 本项目 `src/xefg/` 移植自其 `WaveMatrix` AMD INT8 WMMA 加速、`NetworkPort` 光流与融合 U-Net 内核与相关加载/探测机制。运行时动态加载 `libxess_fg.dll` 与 `libxell.dll`，安装包内的 RedOtter 和 OpenNR 组件均随附 Intel XeSS FG 1.3.1.78（许可见安装包内的 `Licenses/RedOtter/XeSS_LICENSE.txt`）。
- **官方 XeFG 独立发牌器唤醒参考**：[**Coldwood1026 / OptiScalerDp4aUnlock**](https://github.com/Coldwood1026/OptiScalerDp4aUnlock)（GNU General Public License v3.0，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）
  - 本项目 `src/xefg/XeFGPacing.h` 参考其实现，用于在完整官方 `xefgSwapChain` 模块中唤醒 Intel 官方均匀发牌调度器，消除补帧成团抖动。
- **NVIDIA 副卡后端转发器参考**：[**janblade / OptiScaler-F5-DLSSNR-Multipass**](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass)（GNU General Public License v3.0，基于提交 [`bc31f277`](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass/tree/bc31f277de4921cf35a2c31759742e249d65b384/OptiScaler/dlssnr/forwarder) 的 `OptiScaler/dlssnr/forwarder`；详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)）
  - 本项目实验性 NVIDIA 副卡后端所使用的开源转发器 `nvngx.dll_dlssnr.dll` 参考/构建自其 `dlssnr_forwarder` 实现，配合 `src/ngx_nvidia_backend.cpp` 在 NVIDIA 副卡上完成 NGX / DLSS 5（`nvngx_dlssnr.dll`）隔离初始化与逐帧参数转发；RTX 20 / 30 / 40 系跨代兼容版 `nvngx_dlssnr.dll` 的本地重建方法则源自 [**clshortfuse / openNR**](https://github.com/clshortfuse/openNR)（安装器与离线包本身不包含任何 NVIDIA 专有 DLL）。
- **RedOtter（原 TheAutomatic）**：[**TheAutomatic / OpenRR-ASI**](https://github.com/TheAutomatic/OpenRR-ASI) · [**TheAutomatic / DLSSNR-AMD**](https://github.com/TheAutomatic/DLSSNR-AMD) · [**TheAutomatic / dlss-5-amd-project**](https://github.com/TheAutomatic/dlss-5-amd-project)（PolyForm Noncommercial 1.0.0；安装器集成 RedOtter 2.3.3 `OptiScaler 10.0.0-dev`、DX12 `OtterRR 2.0.1` 含 RDNA3 全 7 档适配、Vulkan FFX 库与 `modeltools`）。
- **OpenNR（RE 引擎包）与 REFramework**：[**zmodelerlover / OpenNR-Installer**](https://github.com/zmodelerlover/OpenNR-Installer) · [**MatheusFerreiraS / OpenNR-OptiScaler**](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler)（`0.7.2-opennr`，GPL-3.0）· [**OpenNeuralRendering / OpenRR**](https://github.com/OpenNeuralRendering/OpenRR)（`0.2.0`，MIT）· [**praydog / REFramework**](https://github.com/praydog/REFramework)（MIT）。

---

## 配套支撑特性 / Supporting Features

*(以下特性均围绕 **「副卡带 MV/Depth 数据的 NR 推理 + 副卡后置 XeFG 多倍帧生成」** 两大核心展开：)*

- **三图形路径引导数据采集（DX12 + RE 引擎 + Vulkan）**：
  - **DX12 路线**：OptiScaler ASI 插件 (`OptiScaler/plugins/2radeonnr.asi`)；
  - **RE 引擎 / REFramework 路线**：`reframework/plugins/2radeonnr.dll` + `OpenNR` 或 `RedOtter`；
  - **Vulkan 路线**：OptiScaler Vulkan Provider (`OptiScaler/plugins/2radeonnr_vk.asi`) + Worker (`2radeonnr_vulkan_worker.dll`)，含 DXCore / Vulkan LUID 双卡选卡与 Unity Vulkan `MV / Depth / Jitter` Y 轴翻转修正。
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
│   ├── dx11/                    # 实验性 DX11 原生 OptiScaler 与 ReShade 入口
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
├── LICENSE                      # PolyForm Noncommercial 1.0.0 + 上游项目 MIT 协作回馈授权
└── THIRD_PARTY_NOTICES.md       # 第三方组件与上游致谢声明
```

---

## 使用方法与部署 / Usage & Installation

> **📺 视频教程与详细使用演示优先看这里：**
> 👉 **[下弦月kagennotsuki 哔哩哔哩个人主页（点击前往观看完整视频教程）](https://space.bilibili.com/22532341)**

### ⚠️ 使用前必看注意事项（非常重要！）
1. **游戏内的“帧生成”不要开**（只使用 2RadeonNR 在副卡运行的 XeFG 帧生成，避免与游戏自带帧生成冲突或掉帧）。
2. **游戏内的“超分”（DLSS / FSR / XeSS / 光线重建等）需要开**（本工具必须从超分入口采集颜色、运动矢量和深度数据，不开超分将无法工作）。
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

**完整包**　[`2RadeonNR-1.1.1-Full.zip`](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1.1.1-Full.zip)（530.72 MiB）。先解压到空目录，再双击其中的 `2RadeonNR-OneClick-Extract.cmd`，按提示启动安装器。

#### 从 1.1.0 fix1 升级

**如果上次下载的底包 ZIP 和一键解压脚本都还在，只需下载[新版 0 号核心包（14.51 MiB）](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip)。** 不用先卸载旧版。合并分包后，还要用安装器逐个更新游戏。

##### 第一步　找到上次下载的文件

- **还留着分包**　找到放着 `2RadeonNR-OneClick-Extract.cmd` 和各个编号 ZIP 的文件夹，把新版 0 号包放进去。旧 0 号包可以保留，脚本会自动选择新版。
- **只留着 fix1 完整包**　先将旧的 `2RadeonNR-1.1.0-Full.zip` 解压到空文件夹，就能找到编号 ZIP 和脚本。再把新版 0 号包放到脚本旁边。
- **只剩 `2RadeonNR-安装包` 文件夹或游戏里的插件**　建议下载[1.1.1 完整包（530.72 MiB）](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1.1.1-Full.zip)，解压到空文件夹，直接按第三步操作。也可以按下表重新下载所需分包和[一键解压脚本](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-OneClick-Extract.cmd)。

##### 第二步　按游戏路线核对分包

下表中的文件和脚本要放在**同一个文件夹**。只解压完整包的外层 ZIP，**不要解压编号分包**，也不要把 0 号包直接放进游戏目录。

| 要更新的游戏 | 必备分包（点击下载缺少的包） |
| --- | --- |
| 普通 DX12 或 Vulkan，如《赛博朋克 2077》《终末地》 | [0 号核心包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip) + [1 号公共底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1-Base-Shared-base20261222.1.zip) + [2 号 DX12 / Vulkan 底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-2-Base-DX12-Vulkan-base20261222.1.zip) |
| RE 引擎，如《生化危机 9》 | [0 号核心包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip) + [1 号公共底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1-Base-Shared-base20261222.1.zip) + [3 号 RE 引擎底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-3-Base-RE-Engine-base20261222.zip) |
| 两类都要更新 | 0、1、2、3 号全部放齐 |

##### 第三步　合并并安装到游戏

1. 退出游戏和旧安装器，双击 `2RadeonNR-OneClick-Extract.cmd`。
2. 查看「扫描结果」。0 号应显示 `1.1.1`，1、2 号最低版本为 `20261222.1`，3 号最低版本为 `20261222`。看到「底包未变化，无需重复解压」属于正常情况。
3. 等待「整合解压全部完成」，确认「程序版本」为 `1.1.1`，并核对「已就绪路线」。按回车打开安装器，或手动运行 `2RadeonNR-安装包` 里的 `2RadeonNR-Installer.exe`。
4. 选择之前安装插件的游戏主程序，核对图形接口和原有组件，确认勾选「安装 跨卡 NR」，点击「预览并安装」。核对目标目录并确认安装。**每个要更新的游戏都要单独执行这一步。**

**不确定装的是原版 1.1.0 还是 fix1？** 两版曾使用相同的下载文件名，请以脚本读出的版本为准。若提示「底包过旧」，按上表补下提示的包，再重新扫描。只玩 RE 引擎游戏且已有合格的 3 号包时，原版用户只需更新 0、1 号。若目录里还放着过旧且用不到的 2 号包，先将它移到别处，避免触发检查。

#### 分包下载与校验

将所需压缩包与解压脚本放在同一目录，无需逐个解压。

- 0 号 · 程序核心　[`2RadeonNR-0-App-Core-1.1.1.zip`](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip)（14.51 MiB）
- 1 号 · 公共基础　[`2RadeonNR-1-Base-Shared-base20261222.1.zip`](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1-Base-Shared-base20261222.1.zip)（143.23 MiB）
- 2 号 · DX12 与 Vulkan　[`2RadeonNR-2-Base-DX12-Vulkan-base20261222.1.zip`](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-2-Base-DX12-Vulkan-base20261222.1.zip)（209.24 MiB）
- 3 号 · RE 引擎　[`2RadeonNR-3-Base-RE-Engine-base20261222.zip`](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-3-Base-RE-Engine-base20261222.zip)（163.72 MiB）
- [一键解压脚本](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-OneClick-Extract.cmd) · [SHA-256 文件校验值](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/SHA256SUMS.txt)

#### 安装步骤

1. 定位游戏主程序（支持扫描与手动选游戏），确认图形接口。
2. 按所选图形接口选择 **OptiScaler**、**安装 OpenRR** 和 **安装跨卡 NR**。
   - 选 **OptiScaler 版本**：按界面提示，**RE 引擎选 OpenNR，其他游戏选 RedOtter**；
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
   Dxgi = false
   [FrameGen]
   Enabled = false
   ```
   *(注：旧版 FFX 独立代理 `amd_fidelityfx_upscaler_dx12.dll` 路线已弃用，DX12 请统一使用 OptiScaler + `2radeonnr.asi`。)*

#### 2. RE 引擎 / REFramework 游戏（如 RE9）

1. 从安装包准备 **REFramework**（`dinput8.dll`）和 **OpenNR**（`payload/opennr/rehost/OptiScaler.dll`）。按需要部署 OpenNR OpenRR 组件，并准备该版本的 `dlssnr-amd/` 资产和本地权重。
2. 复制 `prebuilt/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`，复制 `prebuilt/reframework/plugins/2radeonnr.dll` → `<游戏.exe目录>\reframework\plugins\2radeonnr.dll`（切勿同时安装 `OptiScaler\plugins\2radeonnr.asi`）。
3. 搭配 OpenNR OpenRR 时在 `OptiScaler.ini` 保持 `Dx12Upscaler = opennr-rr`；否则使用 `ffx`。

#### 3. Vulkan 游戏（如《明日方舟：终末地》）

1. **准备宿主与权重**：从安装包取 `payload/2radeonnr/vkhost/OptiScaler.dll`，按游戏代理入口放置在 `.exe` 目录（终末地用 `d3d12.dll`）。同时准备该版本的 `dlssnr-amd/` 资产和本地权重。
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
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_worker.ps1 -VulkanInclude $vkInclude
```

无头核心 `dlssnr_core.dll` 以 `0.1.1-alpha-hotfix`（`94190508`）+ `v0.1.1m4` 为基线，构建入口见 [`build_dlssnr_core_011.py`](src/stage1_dlssnr_core/build_dlssnr_core_011.py)（传 `--m4` 启用 RDNA4 硬件分块纹理）。资产通过 [`prepare_assets_011.ps1`](src/stage1_dlssnr_core/prepare_assets_011.ps1) 准备。Vulkan 宿主与实验性 DX11 入口分别由 [`build_cross_gpu_optiscaler.ps1`](scripts/build_cross_gpu_optiscaler.ps1) 和 [`build_dx11_provider.ps1`](scripts/build_dx11_provider.ps1) 构建。安装器源码和基础打包脚本见 [`installer/`](installer/)，完整安装包见 [Releases](https://github.com/kagennotsuki/2RadeonNR/releases)。

### 三条路线的宿主补丁

补丁位于 [src/optiscaler_host/](src/optiscaler_host/)。Vulkan 构建脚本会自动应用两份补丁。

- 普通 DX12 RedOtter 使用 https://github.com/optiscaler/OptiScaler/tree/5685a918a1e404d4146d9492725db5500050af57 ，应用 dx12_nr_frame_limit.patch。
- Vulkan 使用 https://github.com/optiscaler/OptiScaler/tree/a1e0e19335c1da2366d12ee2fdb9276daec7d080 ，依次应用 cross_gpu_present.patch 和 vulkan_nr_frame_limit.patch。
- RE 引擎使用 https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/tree/9ece2b51a0f66d5276501daf49a4b7a58f6d147b ，应用 re_nr_frame_limit.patch。

在对应仓库检出上述提交，运行 git submodule update --init --recursive，然后使用 git apply 应用相应补丁。用 Visual Studio 2022 MSBuild 构建 OptiScaler.sln 的 Release x64 目标。OpenNR 指定 /t:OptiScaler，并提供含 dxc 与 spirv-dis 的 Vulkan SDK 工具目录。

---

## 已验证产物指纹 / Verified Fingerprints

详见 [`verification/fingerprints.tsv`](verification/fingerprints.tsv)：

| 文件 | 大小 (Bytes) | SHA256 |
|---|---:|---|
| `prebuilt/OptiScaler/plugins/2radeonnr.asi` | `9,449,472` | `A44CA4FF1AE27A5AB2A603310A1FC0CECA07BF48B61BFBBAE7167716A76B1569` |
| `prebuilt/reframework/plugins/2radeonnr.dll` | `9,449,472` | `A44CA4FF1AE27A5AB2A603310A1FC0CECA07BF48B61BFBBAE7167716A76B1569` |
| `prebuilt/dlssnr_core.dll` | `9,136,638` | `EFFFFD46B772675987566628B3A40964DE2EE40EB617B8AFEAC919E27CCFFF4B` |
| `prebuilt/vulkan/2radeonnr_vk.asi` | `370,688` | `A4B22A62C8AD2CF14EF39C48B88C6C98510F20654CC9E9FACD01E211C4AF0A49` |
| `prebuilt/vulkan/2radeonnr_vulkan_worker.dll` | `9,368,576` | `2594634A375B8555A5645E34A25271162A28C06B811FF7C317CC2A0F18FC92EB` |

---

## 项目许可与协作授权 / License & Upstream Collaboration Grant

- 本仓库原创源码、适配层与配置默认采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 发布：**允许个人学习、研究、修改与非商业使用；禁止任何形式的商业倒卖、付费整合包或收费代装。**
- **[No Claude 附加条款](LICENSE#2radeonnr-no-claude-addendum)**仅适用于项目有权按此条款授权的原创部分。按默认许可使用这些内容的开发者，不得将其交给 Claude、Claude Code 或其他 Anthropic 服务处理，包括工具自动发送的代码片段或上下文。
- **上游双向协作特别授权**：为便于技术交流与上游回馈，作者 `kagennotsuki` 在 [`LICENSE`](LICENSE) 中明确向 **[mochizuki0323 / DLSSNR-AMD](https://gitlab.com/mochizuki0323/DLSSNR-AMD)** 与 **[TheAutomatic / dlss-5-amd-project](https://github.com/TheAutomatic/dlss-5-amd-project)** 的维护者与官方仓库额外授予 **MIT License** 权限，可直接复用、适配或向上游合入本仓库中的原创代码与补丁。
- 仓库内包含的第三方代码（`Dear ImGui`、`MinHook`、`OptiScaler Plugin SDK`、`dlssg-to-xefg` GPL-3.0 移植模块、`D-PhoebeFOX / CameraFilters v4.1.2`）及外部运行依赖（`OptiScaler`、`RedOtter / OtterRR`、`OpenNR`、`REFramework`、`DLSSNR-AMD`、`Neural-coprocessor`、`janblade / OptiScaler-F5-DLSSNR-Multipass` 转发器）均遵循其原有协议，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
