# 2RadeonNR 1.2.3 更新说明（相对 1.2.1）

> 本次跳过 `1.2.2` 公开版，直接汇总 `1.2.2` 全部稳定性修复、五线核心升级、自动锁帧优化与安装器单包增量热更新能力，作为正式 **Latest** 版本发布。

---

## 一、性能与渲染核心升级

1. **XeFG（Intel XeSS 帧生成）副卡管线大提速**
   - 接入上游 XeFG V13 `WaveMatrix`（矩阵指令加速）与原生 **ACO（AMD 开源着色器编译器）** 管线及双卡优化，并修复 `ResizeBuffers`（窗口/分辨率重建）导致 ACO 意外回退的问题。
   - **适用硬件（执行帧生成的副卡）**：
     - **`WaveMatrix` 矩阵加速**：AMD **RX 7000 全系（RDNA3）** 与 **RX 9000 全系（RDNA4）**；
     - **原生 ACO 极限加速**：AMD **RX 7900 系列（Navi 31，如 7900 XTX / 7900 XT / 7900 GRE）** 与 **RX 9000 全系（Navi 48 / Navi 44，如 9070 / 9070 XT / 9060 系列）**；
     - RX 6000 及更早显卡、NVIDIA 显卡自动走原有标准路径，兼容不受影响（驱动未通过 ACO 自检时也会自动安全回退）。
   - **4K 实机参考**：《赛博朋克 2077》（RX 9070 XT 副卡 4×）帧生成耗时由 `14.8 ms` 降至 **`5.8–7.6 ms`**；《生化危机 9》（RX 7900 XT 副卡 3×）稳定 **`4.72–4.81 ms`**；《终末地》Vulkan 3× 稳定 **`4.23 ms`**。
2. **DLSSNR-AMD 升级至 `0.1.2m6` & 补齐 RDNA4 双优化权重**
   - 统一为单核心 `dlssnr_core.dll`，更新全套 `dlssnr-amd/` 着色器资产。
   - 以零专有权重合规方式新增两份 **RDNA4 优化权重差分表**（`CC_SILVER_AARDWOLD_OPTIMIZED_RDNA4` / `CC_SMALL_FP8_OPTIMIZED_RDNA4`），安装器在保留 RDNA3 优化权重与 INT4 权重的同时自动生成并强校验两份 RDNA4 权重（使用 `310.9.16` 源文件时共部署全部 9 份权重）。
3. **RDNA4 菜单档位防误选保护**
   - 按实际运行 NR（神经渲染）的副卡架构自动限制 RDNA4 的 Silver / Small FP8 优化版仅走质量档并隐藏不兼容档位，自动纠正旧存档档位（RDNA3 多档位完整保留），避免 RX 9070 XT 等 RDNA4 显卡误选非质量档导致构建失败。
4. **OptiScaler 宿主升级至 `17fca3b9` 六补丁版**
   - 原生内置 **OpenSR Vulkan → D3D12 自定义 DLSS Provider 桥接补丁**，《终末地》等 Vulkan 游戏可直接支持 OpenSR K/L/M 模型实时切换。
5. **OtterRR（光线重建）升级至 `2.1.3`**
   - 同步更新 DX12 / Vulkan / DX11 的 `OtterRR.asi` 与共享资产，以及 RE 引擎独立版 `nvngx_dlssd.dll`。
6. **CameraFilters（相机滤镜引擎）升级至 `5.1.1`**。

---

## 二、自动锁帧与双卡遥测优化

1. **A 卡 + N 卡双卡占用率实时感知**
   - 通过 `NVML`、`ADL2` 及 Windows `PDH` 兜底，支持 A+A、N+N、A+N、N+A 全双卡组合低开销后台采样（未开诊断日志时不写 CSV 与日志）。
2. **修复副卡满载“压不下去”的问题**
   - 发生真实掉帧时，副卡占用率 **`>= 92%`** 直接判定为副卡过载触发降档（并校准时间兜底阈值为 `NR >= 70%` / `NR+FG >= 78%`）；
   - 降档基准同步参考实测输入帧率，避免突发帧把目标帧率抬高到实测帧率之上。
3. **双卡满载跳过上抬试探**
   - 检测到两张显卡中任意一张占用率 **`>= 99%`** 时自动跳过上抬试探，避免在满载边缘反复顶撞掉帧。

---

## 三、N 卡副卡后端增强（实验）

- **新增 F5 推理引擎与游戏内菜单热切换**：
  - 安装包自带开源运行库 `nr_engine.dll` 与工具 `nr_kernels_kit.exe`（勾选「同时安装 N 卡副卡后端」时自动部署，默认保持原有 NGX 转发）。
  - 覆盖菜单「模型与显存」页新增 **「F5 N 卡推理引擎热切换（实验）」**（仅副卡为 N 卡时显示）：
    - 自动扫描 `2radeonnr-nvidia\`、`2radeonnr-nvidia\nr_kernels\` 及 `OptiScaler\nvfp4`（含嵌套 `nvfp4\int8`、`nvfp4\fp8`）下的内核包；
    - 支持免重启 GPU 围栏安全热切换与同局跨类型互切（`默认 NGX 转发 ↔ NVFP4 ↔ FP8 ↔ INT8`），自动保存至 `2radeonnr.backend.ini`，异常自动回退默认 NGX 转发。
  - *说明：因约 1.1 GB 体积与专有权重合规红线，安装包不自带量化权重内核包，有需要的 N 卡用户可自行从上游 `wilsjo2` 获取 `nvfp4` 文件夹放入 `2radeonnr-nvidia\` 或 `OptiScaler\` 后在菜单重扫。*

---

## 四、稳定性修复（含未公开发布的 `1.2.2` 全部修复）

1. **插件兜底锁帧修复（`PluginFallback`）**：解决《影之刃零》等场景下宿主限帧未生效时插件自适应兜底未触发的问题。
2. **XeFG 跨卡同步与资源寿命加固**：修复多倍帧生成竞态与环形槽位（`ringSlot`）释放冲突导致的偶发闪退。
3. **覆盖窗口（`HwndOverlay`）与无菜单模式修复**：新增隐藏属主窗口并修正 `SWP_NOOWNERZORDER`，修复关闭覆盖菜单（`OverlayMenu=false`）时的描述符堆泄漏及多倍帧生成窗口层级异常。

---

## 五、安装器、热更新架构与合规升级

1. **新增单包文件级增量热更新协议（`hotupdate_patch.json`）**：自 `1.2.3` 起原生支持单 ZIP 文件级增量补丁（仅打包变动文件与删除清单，自动校验本地未改动文件基线并支持原子回退），后续 `1.2.3 → 1.2.4+` 可直接分发极小的单包增量热更新。
2. **本地热更新最低版本门槛检测（`MinAppVersionCode`）**：低于最低要求版本时精准拦截并给出友好中文提示。
3. **A+N（AMD 渲染 + NVIDIA 输出）分级兼容提示**：区分一般游戏与《巫师 3》特例。
4. **许可证切换为 `GPL-3.0`**，补齐第三方声明与授权记录，发布包严格零专有权重、零多余截图。

---

## 六、下载与校验值（SHA-256）

- **`1.2.1` 老用户升级**：打开现有安装器点击「本地热更新」，单选 `2RadeonNR-1.2.3-Full.zip` 即可免解压一步升级至 `1.2.3`；升级到 `1.2.3` 后，后续版本即可使用单包文件级增量热更新。
- **新用户 / 分包按需下载**：下载完整包，或按游戏路线下载 `Part 0 + Part 1 + Part 2`（DX12/Vulkan/DX11）或 `Part 0 + Part 1 + Part 3`（RE 引擎）配合 `2RadeonNR-OneClick-Extract.cmd` 一键解压。

```text
6C826DE1CE9E83AE6196C7141A03E38F671B8BFABF1AC4DD3DE5565DA51B0C26  2RadeonNR-0-App-Core-1.2.3.zip
63ECBF247A084FFE6E7383AB428EDF52892C1CDA0E76BF2D00F2021C021D9AB8  2RadeonNR-1-Base-Shared-base20270102.1.zip
4DE0115CA9C701B8C3BDFDF9A0F0E648B7330940B7A0B8FC86C0ADD89F5CE83C  2RadeonNR-2-Base-DX12-Vulkan-DX11-base20270102.1.zip
FFEE2FCE0EBFC2D7C7118B5014BBAD324C689DF0D694AA4F7C6F0882AD935135  2RadeonNR-3-Base-RE-Engine-base20261230.1.zip
48DFF0D07CD7967C07984AE70180362CC50706B62AF88321733FDE76D609CE8F  2RadeonNR-OneClick-Extract.cmd
B61FD26162D41F8F80C5BEC74D07386451E037FA41565906BDCD38D7C5D05EDA  2RadeonNR-1.2.3-Full.zip
```
