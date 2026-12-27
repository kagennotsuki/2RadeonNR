# 2RadeonNR 1.1.1

## 从 1.1.0 fix1 升级

**如果上次下载的底包 ZIP 和一键解压脚本都还在，只需下载[新版 0 号核心包（14.51 MiB）](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip)。** 不用先卸载旧版。合并分包后，还要用安装器逐个更新游戏。

### 第一步　找到上次下载的文件

- **还留着分包**　找到放着 `2RadeonNR-OneClick-Extract.cmd` 和各个编号 ZIP 的文件夹，把新版 0 号包放进去。旧 0 号包可以保留，脚本会自动选择新版。
- **只留着 fix1 完整包**　先将旧的 `2RadeonNR-1.1.0-Full.zip` 解压到空文件夹，就能找到编号 ZIP 和脚本。再把新版 0 号包放到脚本旁边。
- **只剩 `2RadeonNR-安装包` 文件夹或游戏里的插件**　建议下载[1.1.1 完整包（530.72 MiB）](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1.1.1-Full.zip)，解压到空文件夹，直接按第三步操作。也可以按下表重新下载所需分包和[一键解压脚本](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-OneClick-Extract.cmd)。

### 第二步　按游戏路线核对分包

下表中的文件和脚本要放在**同一个文件夹**。只解压完整包的外层 ZIP，**不要解压编号分包**，也不要把 0 号包直接放进游戏目录。

| 要更新的游戏 | 必备分包（点击下载缺少的包） |
| --- | --- |
| 普通 DX12 或 Vulkan，如《赛博朋克 2077》《终末地》 | [0 号核心包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip) + [1 号公共底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1-Base-Shared-base20261222.1.zip) + [2 号 DX12 / Vulkan 底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-2-Base-DX12-Vulkan-base20261222.1.zip) |
| RE 引擎，如《生化危机 9》 | [0 号核心包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-0-App-Core-1.1.1.zip) + [1 号公共底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-1-Base-Shared-base20261222.1.zip) + [3 号 RE 引擎底包](https://github.com/kagennotsuki/2RadeonNR/releases/download/1.1.1/2RadeonNR-3-Base-RE-Engine-base20261222.zip) |
| 两类都要更新 | 0、1、2、3 号全部放齐 |

### 第三步　合并并安装到游戏

1. 退出游戏和旧安装器，双击 `2RadeonNR-OneClick-Extract.cmd`。
2. 查看「扫描结果」。0 号应显示 `1.1.1`，1、2 号最低版本为 `20261222.1`，3 号最低版本为 `20261222`。看到「底包未变化，无需重复解压」属于正常情况。
3. 等待「整合解压全部完成」，确认「程序版本」为 `1.1.1`，并核对「已就绪路线」。按回车打开安装器，或手动运行 `2RadeonNR-安装包` 里的 `2RadeonNR-Installer.exe`。
4. 选择之前安装插件的游戏主程序，核对图形接口和原有组件，确认勾选「安装 跨卡 NR」，点击「预览并安装」。核对目标目录并确认安装。**每个要更新的游戏都要单独执行这一步。**

**不确定装的是原版 1.1.0 还是 fix1？** 两版曾使用相同的下载文件名，请以脚本读出的版本为准。若提示「底包过旧」，按上表补下提示的包，再重新扫描。只玩 RE 引擎游戏且已有合格的 3 号包时，原版用户只需更新 0、1 号。若目录里还放着过旧且用不到的 2 号包，先将它移到别处，避免触发检查。

## 本版变化

- **《生化危机 9》菜单兼容性**。针对按 `Del` 打开菜单可能闪退的问题，REFramework 路线改用导入表处理输入，避免重复挂钩系统键鼠函数。其他路线遇到已被接管的输入函数时会跳过该函数。
- **自动锁帧**区分游戏上游卡顿与副卡或呈现队列过载。上游短时卡顿会暂停稳定计时，避免误降帧率。调整预热、连续掉帧降档、恢复提档与失败后的重试间隔。
- **双卡性能记录**在独立线程采集主副卡利用率、功耗和复制引擎负载，与帧率及降噪耗时一起写入 `2radeonnr_perf.csv`。可用指标取决于显卡和驱动。可在菜单中关闭主诊断日志以停止记录。
- **《鸣潮》独立菜单**改善菜单打开后游戏仍接收键鼠输入、光标异常和热键重新绑定问题。增加与 OptiScaler 菜单的联动，减少相互遮挡。
- **《影之刃零》与虚幻引擎 5**修复纹理池复用时误判颜色纹理尺寸变化引起的画面冻结。
- **界面自动直通**使用快慢两种判断。默认空档达到 150 毫秒、期间游戏至少提交 4 帧且仍在刷新时可快速切换。其余情况默认等到 800 毫秒，减少短时卡顿或超分重建导致的误触发。
- **画面与兼容性**针对《燕云十六声》的性能浮层增加命令列表类型检查。Vulkan 路线在重新获得焦点或长时间停顿后重置帧序列。
- **诊断日志**减少双缓冲纹理交替产生的重复记录。`xess_proxy.log` 和性能记录文件各自限制为 100 MiB。后端日志单独管理。

## 范围与限制

本版保留 fix1 的多层降噪修复和共享核心。在线游戏、不同显卡组合与倍率的表现仍需在对应环境验证。安装包不含 NVIDIA 专有模型权重。项目许可及第三方声明见安装包内的 `Licenses` 目录，1.1.1 的项目许可见 `2RadeonNR-1.1.1-LICENSE.txt`。
