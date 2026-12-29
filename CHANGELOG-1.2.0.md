# 2RadeonNR 1.2.0 预发布版｜新增 64 位 DX11、DX12 无超分支持、游戏界面保护与安装器热更新

**现在，部分没有超分选项或关闭了超分的 DX12 和 64 位 DX11 游戏，也可以用副卡运行 NR（神经渲染）。** 本版还为四条安装路线加入了 HUD（游戏界面）保护，减少文字、准星和弹药数字被涂抹或在插帧时出现拖影的情况。

> **从 1.1.1 或更早版本升级，请重新下载本版底包和解压脚本。** 本次更换了宿主并重新划分组件，只换 0 号包无法升级。推荐下载 [1.2.0 完整包（398.52 MiB）](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-1.2.0-Full.zip)，其中已包含四个分包和一键解压脚本。

## 解压与热更新修复

- 修复一键解压脚本在部分环境解压 1 号包时，创建 `D3D12Core.dll` 遇到“拒绝访问”（错误 5）就中断的问题。脚本先写入临时文件，校验通过后再改名。
- 安装器内的「热更新」也改为先暂存并校验全部所选文件，再替换正式文件。遇到短暂占用或访问受阻，最多尝试 5 次。替换失败时会尝试恢复原文件。
- **已经下载过早期 1.2.0 测试包的用户**，如果已有本版匹配的 1、2、3 号底包，可保留所需底包，重新下载下方的 0 号核心包和一键解压脚本，替换同名旧文件后重新整合。也可直接下载本次完整包。

## 本版变化

### 无超分也能用跨卡 NR

- **DX12** 支持直接从游戏最终画面获取颜色图，游戏未调用超分接口时也能启动 NR。《生化危机 2》已通过无超分实机验证。
- **DX11** 新增 64 位游戏支持。《博德之门 3》选择 `bg3_dx11.exe`，已验证开启和关闭超分两种情况。安装器会拦截 32 位游戏程序。
- **NR 和帧生成对输入的要求不同。** 只有颜色图时可以尝试运行 NR。缺少运动矢量、深度等信息时，不能保证 XeFG（帧生成）可用。DX12 无引导模式会保持 1×，即不插帧。

### 保护游戏界面，减少文字涂抹和插帧拖影

普通 DX12、RE 引擎、Vulkan 和 DX11 均已接入界面保护。优先使用游戏提供的无界面画面，拿不到时再尝试自动捕获。《终末地》在游戏内帧生成开启和关闭时均已验证。

如果小地图、技能栏周围有一圈画面看起来没有经过 NR 处理，可以这样调：

1. 按 `Del` 打开 2RadeonNR 菜单，展开「游戏 HUD 保护」，开启「显示 HUD 掩码调试视图」。白色代表受保护的区域。
2. 从默认值 `0.008` 开始，逐步调高「HUD 颜色差异阈值」，观察白色区域是否缩小。可调范围为 `0.000～0.300`。
3. 关闭调试视图，移动镜头检查文字和准星。如果细字开始模糊，就把阈值调低，或点击恢复默认值。

这项调节只影响按颜色差异识别界面的路径。游戏能提供独立界面透明度时，滑条不会改变该掩码。

### 安装与快捷键

- 四条路线统一使用定制的 RedOtter 宿主，移除旧版 OpenNR、OpenRR 底座。RE 引擎路线改用 REFramework 配合独立版 OtterRR。升级时安装器会识别并清理已知旧组件。
- 新装默认用 `Del` 打开 2RadeonNR 菜单，`Insert` 打开 OptiScaler 菜单。为减少按键冲突，新建 OptiScaler 配置时会取消帧率浮层、浮层样式切换和帧生成三个快捷键的绑定。升级会保留已有配置，仍有冲突时可在 OptiScaler 菜单中手动清空这三项。
- 安装器新增「热更新」，以后可以直接选择下载好的 ZIP 更新当前安装器目录。

## 下载与安装

**已下载完整包**：将外层 ZIP 解压到空文件夹，保留里面的编号 ZIP 原样，直接执行下方第 1 步。

**按需下载**：把 [一键解压脚本](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-OneClick-Extract.cmd) 和同一行中的所有分包放进同一个文件夹。

| 游戏路线 | 必需分包 |
| --- | --- |
| 普通 DX12、Vulkan、64 位 DX11，如《赛博朋克 2077》《终末地》《博德之门 3》 | [0 号核心](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-0-App-Core-1.2.0.zip) + [1 号公共](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-1-Base-Shared-base20261230.1.zip) + [2 号普通路线](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-2-Base-DX12-Vulkan-DX11-base20261230.1.zip) |
| RE 引擎，如《生化危机 2》《生化危机 9》 | [0 号核心](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-0-App-Core-1.2.0.zip) + [1 号公共](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-1-Base-Shared-base20261230.1.zip) + [3 号 RE 引擎](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-3-Base-RE-Engine-base20261230.1.zip) |
| 全部路线 | 0、1、2、3 号，或直接下载 [完整包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/2RadeonNR-1.2.0-Full.zip) |

1. 退出游戏和旧安装器，双击 `2RadeonNR-OneClick-Extract.cmd`。不要单独解压编号 ZIP，也不要把分包直接放进游戏目录。
2. 确认程序版本为 `1.2.0`、底包版本为 `20261230.1`，检查「已就绪路线」。按回车打开安装器，或手动运行 `2RadeonNR-安装包` 文件夹里的 `2RadeonNR-Installer.exe`。
3. 选择游戏主程序，核对图形接口和组件，勾选「安装 跨卡 NR」，点击「预览并安装」。确认目标目录后再安装。**每个需要更新的游戏都要单独执行这一步。**

## 以后如何热更新

从 1.2.0 开始，下载后续版本的更新包，核对发布页的 [SHA-256 校验值](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.2.0/SHA256SUMS.txt)，然后在安装器中点击「热更新」。

- **只更新核心**：如果后续发布说明标明可沿用底包，直接选择新版 0 号 ZIP。若底包也有变化，按住 `Ctrl` 同时选中新版核心和所需底包。安装器会检查版本和文件是否匹配。
- **补装路线**：例如已有 0、1、2 号，想新增 RE 引擎支持，可以单独选择与当前核心匹配的 3 号包。
- **完整更新**：直接选择新版完整 ZIP，不用解压外层，也不限制本地版本。请先确认目标版本，避免误选旧包。

确认覆盖目录后，安装器会把被替换的文件放进安装器目录下的「热更新备份」文件夹，并提示重启。**热更新只更新安装器及其组件，不会自动修改游戏目录。** 重启后请按上面的第 3 步更新游戏。

## 兼容性说明

- 无超分支持仍取决于游戏的呈现方式和画面格式。Vulkan 路线的界面保护改进不代表所有关闭超分的 Vulkan 游戏都能运行 NR。
- NVIDIA 副卡后端仍为实验功能。**DX12、DX11 无超分游戏使用 NVIDIA 副卡运行 NR 尚未完成实机验证。**
- 安装包不含 NVIDIA 专有模型权重，所需模型文件请按安装器提示自行提供。项目许可和第三方声明见包内 `Licenses` 目录。
