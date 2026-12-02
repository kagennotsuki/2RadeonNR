# 2RadeonNR（原 CoGPU-For-FSRtoAMD）

> 项目已更名为 **2RadeonNR**；仓库内部分内部文件名与标识符（如 `cogpu_nr.asi`、`cogpu_nr_vk.asi`、`CoGPU Vulkan` 等）将在下一轮代码整理中逐步迁移，当前版本使用说明仍按现有文件名标注。

**基于 OptiScaler / FSR 注入采集游戏渲染帧数据，由 AMD 副卡独立执行 Neural Radiance（NR）推理、上采样与合成，并通过 DComp 透明覆盖层直接呈现在副卡显示器上的双卡协同方案。**

本版（`v2026.12.02`）已全面升级至 `DLSSNR-AMD 0.1.0-hotfix` 无头核心，同时支持 **DX12（如《赛博朋克 2077》）** 与 **Vulkan（如《明日方舟：终末地》）** 双图形 API，并已全线收敛为**神经卡 DComp 直接出画架构**（零 UI 穿帮、不篡改游戏原版超分输入输出）。

---

## 致谢与项目起源 / Acknowledgments & Inspiration

- **核心神经渲染运行时参考**：[**mochizuki0323 / DLSSNR-AMD**](https://gitlab.com/mochizuki0323/DLSSNR-AMD/-/releases)（MIT License）
  - 本项目副卡端神经网络推理核心基于 `mochizuki0323/DLSSNR-AMD` **0.1.0-hotfix**（提交 `c538883e79d0b13601f7ddd0d5e6e231bb619aa9`），通过 `src/stage1_dlssnr_core/build_dlssnr_core_010.py` 剥离单卡 Hook，生成专供跨卡调度的无头 `dlssnr_core.dll`（同时保留 `build_dlssnr_core_009.py` 供历史回溯）。
- **最初架构思路启发**：[**maohgad-web / Neural-coprocessor**](https://github.com/maohgad-web/Neural-coprocessor)（MIT License）
  - “渲染主卡负责常规光栅/超分、第二张 GPU 作为协处理器执行终端神经后处理与呈现”的双卡协作思想最初受其启发，并重构为面向 AMD 副卡、D3D12↔Vulkan 共享句柄零拷贝与 DComp 直出的原生实现。
- **社区协议与协作参考**：[**TheAutomatic / dlss-5-amd-project**](https://github.com/TheAutomatic/dlss-5-amd-project)
  - 参见下方“开源协议与上游回馈授权”。

---

## 核心特性 / Features

- **DX12 + Vulkan 双图形 API 原生支持**：
  - **DX12 路线**：OptiScaler ASI 插件 (`OptiScaler/plugins/cogpu_nr.asi`) + 备选独立 FFX 代理 (`amd_fidelityfx_upscaler_dx12.dll`)；
  - **Vulkan 路线**：OptiScaler Vulkan Provider (`OptiScaler/plugins/cogpu_nr_vk.asi`) + 独立 Worker (`cogpu_vulkan_worker.dll`)，支持 DXCore / Vulkan LUID 双卡选卡，并已内置 Unity Vulkan 引擎的 `MV / Depth / Jitter` Y 轴垂直翻转修复与失焦覆盖层保留开关。
- **纯神经卡 DComp 直出架构（移除旧回传形态）**：
  - 彻底移除旧回传超分与重投影实验分支，超分钩子仅提取当前帧 `MV`、`Depth`、曝光与 HDR 信息给神经卡，游戏主卡原版超分与 UI 零干扰；
  - **双卡显示器摆放提示**：游戏窗口请放在**神经副卡直连显示器**上，避免 Windows DWM 跨卡回拷 4K 画面。
- **接入 `DLSSNR-AMD 0.1.0-hotfix` 双处理方式与原始 HDR 管线**：
  - 菜单可直接切换 **CoGPU 现行处理 / `wilsjo2` / `RenoDX`**，支持 `HDR10 PQ` 与 `scRGB FP16` 原始 HDR 输入输出及 Windows SDR 白点查询；
  - 新增 `CC_SMALL_FP8_OPTIMIZED`、逐模型 `Layers` 优化档位、`Style Grade` Acceleration、`Interleaved 预设 2 (低频稳定)`，以及 `Pre history / Post history / New noise every frame` 时域与引导控制。
- **P1–P6 防闪烁与画质稳定核心**：
  - 修正 `DepthInverted` 标志位、`+Inf → 65504.0` 高亮保护、NGX MV/Depth 子矩形与独立 X/Y 轴缩放、250 ms 陈旧历史清零、动态分辨率防抖、10%–90% 截尾直方图自动曝光、3×3 细节时域稳定与 SDR/HDR 低阈值黑位恢复。
- **全汉化可折叠独立菜单 & 安全交互**：
  - DX12（默认 `Del`）与 Vulkan（默认 `End`）共用全中文可折叠独立面板；支持单键重绑热键并持久化至 `xess_proxy.saved.ini`；
  - 默认启动关闭 NR（`xess_proxy.nrstart.txt = 0`），进游戏后按 `F10`（DX12）/ `Page Down`（Vulkan）开启；
  - 关闭菜单时自动恢复游戏原有 `ClipCursor` 鼠标窗口锁定框（兼容 Unity 单点锁框）。

---

## 仓库目录结构 / Repository Layout

```text
CoGPU-For-FSRtoAMD/
├── src/                         # 核心源码（C++/HLSL/NGX Feature18 适配/DX12 & Vulkan 双端）
│   ├── vulkan/                  # Vulkan Provider、Compute 打包桥与独立菜单界面
│   └── stage1_dlssnr_core/      # DLSSNR-AMD 0.0.9 / 0.1.0-hotfix 无头 dlssnr_core.dll 构建与资产脚本
├── third_party/                 # Dear ImGui v1.90.9 (MIT)、MinHook、OptiScaler Plugin SDK、DLSSNR-AMD Vulkan 许可
├── scripts/                     # 一键编译脚本（DX12 ASI / FFX 代理 / Vulkan Provider & Worker / SPIR-V）
├── configs/                     # xess_proxy.* 开关配置与 dlssnr-amd.ini
├── prebuilt/                    # 自研编译成品（DX12 ASI / FFX 代理 / Vulkan Provider & Worker / dlssnr_core.dll）
├── verification/                # SHA256 指纹清单 (fingerprints.tsv) 与双卡互操作探针
├── LICENSE                      # PolyForm Noncommercial 1.0.0 + 上游项目 MIT 协作回馈授权
└── THIRD_PARTY_NOTICES.md       # 第三方组件与上游致谢声明
```

---

## 部署方法 / Installation

前置准备：在 **Windows 图形设置** 中将游戏 `.exe` 设为**主渲染显卡**，**并将游戏窗口放在【神经副卡】直连的显示器上**；清理游戏目录中残留的旧版 ReShade `dxgi.dll` 或 `finalimg.addon64`。

### 一、DX12 游戏（如《赛博朋克 2077》）

1. **准备 OptiScaler 与模型权重**：
   - 使用 `mochizuki0323/DLSSNR-AMD 0.1.0-hotfix` 安装器（选择 OptiScaler 路线并导入自备 `nvngx_dlssnr.dll`）或手工放入 OptiScaler Nightly（`dxgi.dll`）与配套 `dlssnr-amd\` 目录；
   - 进入 `<游戏.exe目录>\OptiScaler\plugins\`，**删除单卡版 `dlssnr-amd.asi`**（必须删除避免冲突）。
2. **覆盖本仓库 Release 产物**：
   - `core/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`
   - `dx12/cogpu_nr.asi` → `<游戏.exe目录>\OptiScaler\plugins\cogpu_nr.asi`
   - `configs/dlssnr-amd.ini`、`configs/xess_proxy.gpu.txt`、`configs/xess_proxy.nrstart.txt` → `<游戏.exe目录>\`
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
   *(若未使用 OptiScaler，可仅用 `ffx/amd_fidelityfx_upscaler_dx12.dll` 配合 `core/dlssnr_core.dll` 替换支持 FSR 3.1+ 的外置 DLL，勿与 ASI 混用。)*

### 二、Vulkan 游戏（如《明日方舟：终末地》）

1. **准备宿主与权重**：在游戏 `.exe` 目录准备好支持 CoGPU Vulkan Present 扩展的 OptiScaler 宿主，以及配套 `dlssnr-amd\` 目录（含 `CC_*.bin` 与 `shaders/wilsjo2/`）。
2. **覆盖本仓库 Release 产物**（`cogpu_nr_vk.asi` 与 `cogpu_vulkan_worker.dll` 必须成对替换）：
   - `core/dlssnr_core.dll` → `<游戏.exe目录>\dlssnr_core.dll`
   - `vulkan/cogpu_vulkan_worker.dll` → `<游戏.exe目录>\cogpu_vulkan_worker.dll`
   - `vulkan/cogpu_nr_vk.asi` → `<游戏.exe目录>\OptiScaler\plugins\cogpu_nr_vk.asi`
   - `configs/dlssnr-amd.ini`、`configs/xess_proxy.gpu.txt`、`configs/xess_proxy.nrstart.txt` → `<游戏.exe目录>\`
3. **核对 `OptiScaler.ini`**：`[Plugins] LoadAsiPlugins=true`、`[Upscalers] VulkanUpscaler=CoGPU Vulkan`。

---

## 快捷键与菜单 / Hotkeys

| 适用路线 | 默认按键 | 功能 | 说明 |
|---|---|---|---|
| **通用** | `Insert` | OptiScaler 菜单 | 切换超分后端与查看基础信息 |
| **通用** | `Ctrl + F11` | 循环切换 NR 模型 | 在 `dlssnr-amd.ini` `[Network] Hotkey` 可改 |
| **DX12** | `Del` | CoGPU NR 独立菜单 | 调节模型 / 处理方式 / 强度 / 多遍叠层 / HDR / 预处理（可单键改绑） |
| **DX12** | `F10` | 开启 / 关闭 NR | 启动默认关闭，进游戏后手动开启（可单键改绑） |
| **Vulkan** | `End` | CoGPU NR 独立菜单 | 同上（可单键改绑） |
| **Vulkan** | `Page Down` | 开启 / 关闭 NR | 启动默认关闭，进游戏后手动开启（可单键改绑） |

---

## 本地从源码编译 / Building from Source

前置要求：**Windows + Visual Studio 2022 (Build Tools / Community C++ x64) + Windows SDK**（Vulkan 路线还需传递 `-VulkanInclude` 指向 Vulkan Headers `include\`）。

```powershell
# DX12 OptiScaler ASI 插件
powershell -ExecutionPolicy Bypass -File .\scripts\build_cogpu_asi.ps1

# DX12 独立 FFX 代理 DLL
powershell -ExecutionPolicy Bypass -File .\scripts\build_ffx_proxy.ps1

# Vulkan SPIR-V 着色器 + Provider + Worker
python .\scripts\build_vk_shaders.py
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_provider.ps1 -VulkanInclude <VulkanHeadersInclude>
powershell -ExecutionPolicy Bypass -File .\scripts\build_vulkan_worker.ps1 -VulkanInclude <VulkanHeadersInclude>
```

0.1.0-hotfix 无头核心 `dlssnr_core.dll` 构建请参考 `src/stage1_dlssnr_core/build_dlssnr_core_010.py` 与 `prepare_assets_010.ps1`。

---

## 已验证产物指纹 / Verified Fingerprints

详见 [`verification/fingerprints.tsv`](verification/fingerprints.tsv)：

| 文件 | 大小 (Bytes) | SHA256 |
|---|---:|---|
| `prebuilt/OptiScaler/plugins/cogpu_nr.asi` | `1,135,616` | `F5CAD14A5CB19FD5A89DDFF6ECF448A72EACE05E1048CCD825A9A02781D20991` |
| `prebuilt/dlssnr_core.dll` | `6,477,154` | `CBAA4C1D00A0202167F3155A087DDD00836859E0518B4174B30619972C246462` |
| `prebuilt/standalone_ffx_proxy/amd_fidelityfx_upscaler_dx12.dll` | `1,090,048` | `3A62D53095ECFCC5340AE2C5BB8193F9B9F9BEC2A286C272E6882768D0479739` |
| `prebuilt/vulkan/cogpu_nr_vk.asi` | `280,576` | `547D62C89AD7943CB58490F6FE7F11986FC8FE7E22CC3B0E4E344B855C9D325D` |
| `prebuilt/vulkan/cogpu_vulkan_worker.dll` | `1,139,200` | `6571571CEC3FAB8BAFD14040B812BEE3C967B0379910984307FD8FED890F2455` |

---

## 开源协议与协作授权 / License & Upstream Collaboration Grant

- 本仓库原创源码、适配层与配置默认采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 发布：**允许个人学习、研究、修改与非商业使用；禁止任何形式的商业倒卖、付费整合包或收费代装。**
- **上游双向协作特别授权**：为便于技术交流与上游回馈，作者 `kagennotsuki` 在 [`LICENSE`](LICENSE) 中明确向 **[mochizuki0323 / DLSSNR-AMD](https://gitlab.com/mochizuki0323/DLSSNR-AMD)** 与 **[TheAutomatic / dlss-5-amd-project](https://github.com/TheAutomatic/dlss-5-amd-project)** 的维护者与官方仓库额外授予 **MIT License** 权限，可直接复用、适配或向上游合入本仓库中的原创代码与补丁。
- 仓库内包含的第三方代码（`Dear ImGui`、`MinHook`、`OptiScaler Plugin SDK`）及外部运行依赖（`OptiScaler`、`DLSSNR-AMD`、`Neural-coprocessor`）均遵循其原有协议，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
