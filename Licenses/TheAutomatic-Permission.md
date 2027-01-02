# TheAutomatic 代码特别使用许可留档与执行说明

本文件记录 2RadeonNR 使用 TheAutomatic 部分代码的特别许可依据、原始聊天截图凭证与合规执行方式。本文件不改动 `LICENSE`（`LICENSE` 为未改动的 GPL-3.0 全文）；仅适用于下文明确说明的范围。未列入范围的第三方代码与独立分发的 PolyForm Noncommercial 组件仍受各自原许可证约束。

## 1. 凭证与身份对应

- 聊天对象：即时通讯私聊中的「政宗」，由 2RadeonNR 维护者 `kagennotsuki`（<https://github.com/kagennotsuki>）确认为 **TheAutomatic**（GitHub：<https://github.com/TheAutomatic>）。
- 聊天平台：QQ 私聊；截图中可见时间 `13:39`，截图提供与归档日期为 **2027-01-01**。
- **原始截图存放方式**：两张原始会话截图（未经编辑、逐字节保留）由维护者**离线私密存档**，不随公开仓库与发布包分发；如版权方或相关核验方提出质询，再由维护者按需单独出示原件与原始会话记录。下表记录离线存档原件的字节数与 SHA-256（SHA-256 指纹公开便于日后核对原件未被篡改）：

| 离线存档编号 | 字节数 | SHA-256（原件未随公开包分发） |
| --- | --- | --- |
| `TheAutomatic-Chat-20270101-1.png`（私密离线存档） | 630933 | `6922b166995b11198f6677695501ee5e9f0ae5cbd0009a621a8dd9bcde054a13` |
| `TheAutomatic-Chat-20270101-2.png`（私密离线存档） | 403675 | `d311907bf26a7c3a4faf6f6bb82b28085a5d37315bebedcdcf0345cffedc4d44` |

维护者本机同时保留原始聊天会话。后续如需核验，可通过原始会话中的账号资料页核对「政宗」与 GitHub `TheAutomatic` 的账号对应关系，并现场核对上述 SHA-256。

## 2. 对话原文逐字摘录

维护者前序说明与请求（第一张截图内容）：

- 「刚注意到我现在项目的一些上游是GPL，我也得改许可了」
- 「我项目里用到的你的项目部分 能不能找你要个特殊授权」

TheAutomatic（聊天昵称「政宗」）的回复（第一张截图底部及第二张截图顶部）：

- 「行，标注一下我代码的部分不允许贩卖就行」
- 「申请啥」
- 「别折腾了」
- 「留依据截图还不够吗」

## 3. 特别许可范围与“防倒卖标注”执行方式

1. **许可依据**：在上述前序上下文（维护者明确说明因项目上游包含 GPL 而需更改许可，并请求项目中所用对方项目部分的特殊授权）下，TheAutomatic 回复「行……」，同意维护者在其项目中特殊使用其所授权的项目代码部分；并确认留聊天记录截图作为依据（原图由维护者私密离线留存，必要时提供核验）。
2. **“不允许贩卖”按防倒卖标注执行**：维护者将「标注一下我代码的部分不允许贩卖就行」落实为 **GPLv3 第 7(b)(c) 条允许的来源归属、合理法律声明与防止来源歪曲的标注**——即标明 TheAutomatic 来源、官方版本完全免费、作者反对收费倒卖、收费购买请退款——而**不解释为对 GPL-3.0 下游接收者施加非商业许可证限制**。GPL-3.0 组合二进制的接收者依据 GPLv3 享有的运行、修改、再分发等权利不受该标注限制。
3. **组合部分的许可适用**：对下文列入本项目 GPL-3.0 组合范围的代码部分，TheAutomatic 原 fork 仓库的 PolyForm Noncommercial 1.0.0（非商业许可 1.0.0）之非商业用途限制、`No Other Rights` 中禁止转授权（sublicense）的限制，以及 `Required Notice:` 中的非商业声明、Anthropic 排除/TDM 条款和「禁止改动二进制元数据/版本号」限制，不作为这些部分在本 GPL-3.0 组合项目中约束接收者的许可条件。项目中保留 `Copyright (c) 2026 TheAutomatic` 与官方仓库来源标注以及第 6 节的标准防倒卖标注。
4. **已授予旧版本的权利**：本次许可变更不影响更早版本或历史副本此前已经合法授予接收者的许可与权利。

## 4. 纳入本项目 GPL-3.0 组合使用的代码范围

依据「我项目里用到的你的项目部分」这一对话范围，维护者将以下部分纳入特别许可组合使用范围：

1. **`TheAutomatic/DLSSNR-AMD` m9 精选修改**（fork 发布标签 `v0.1.0m9`，提交 `13309fd`）：经本仓库 `src/stage1_dlssnr_core/build_dlssnr_core_010.py` 及 `build_dlssnr_core_011.py` 移植并编译进无头 `dlssnr_core.dll` 的片段（涉及 `nr_pe_bridge.cpp/.hpp`、`nr_pe_d3d12split.cpp`、`nr_pe_session.cpp` 等文件中对应修改；当前发布核心构建戳含 `m9-selected-stage2`）。
2. **`TheAutomatic/DLSSNR-AMD` m4 修改**（本仓库 `src/stage1_dlssnr_core/m4_011.patch`）中属于 **TheAutomatic 本人创作**的部分，对应提交 `aa90568c`、`18e078a7`，涉及 `nr_d3d12_outer_elf.hpp`、`nr_d3d12_passthrough_backend.hpp`、`nr_d3d12_passthrough_net.cpp`、`nr_renodx_d3d12.cpp`。
3. **`TheAutomatic/OtterRR`（原 `OpenRR-ASI`）RE 引擎非 ASI 独立版修改**：以 OtterRR 源码基线提交 `5680c6a` 中 `asi/src/rr_asi_main.cpp`、`asi/src/rr_pe_log.cpp` 内属于 TheAutomatic 的代码为基础，应用本仓库 `src/optiscaler_host/re_otterrr_dlssd.patch` 编译出的 RE 独立 `nvngx_dlssd.dll`（如 `prebuilt/re-otterrr/nvngx_dlssd.dll` 及部署为 `OptiScaler\custom\OtterRR\dlssd\nvngx_dlssd.dll` 的文件）；包含 `re_otterrr_dlssd.patch` 作为对应源码（Corresponding Source，构建二进制所需的源码、补丁与脚本）随项目公开，以及与 `2radeonnr.asi`、`2radeonnr.dll`、`2radeonnr_vulkan_worker.dll` 通过对等导出函数（peer exports）协作分发。
4. **TheAutomatic `011-dev` 分支 `hudfix.comp` 的局部逻辑增量**：相对 mochizuki MIT 原版（`94190508`）增加的 `s_hud`/`s_coarse` 预载、`HudMode == 5` 与 `ShowMask` 相关逻辑中，编入本仓库 `src/nr_hudfix_d3d12.h` 的部分（该文件其余基础逻辑来自 mochizuki MIT `94190508`）。

### 尚未由本留档单独解决、发布前需注意的边界

- **`b214bfc3`（作者 `sbliuyongxin`）**：`m4_011.patch` 中的「每 arena 独立描述符表」修改在 GitHub 上记录的提交作者为 `sbliuyongxin`。当前聊天截图是 TheAutomatic 作出的许可承诺，未直接展示 `sbliuyongxin` 本人的许可或其授予 TheAutomatic 再许可（sublicense）权的书面证明。本节不宣称已单独取得 `sbliuyongxin` 的版权许可；包含该提交的发布版需补充取得该作者同意/确认 TheAutomatic 的再许可权限，或将该段替换为独立实现。
- **在研 `0.1.2m6` 核心（提交 `04b0d973e711b1150b49615d1858b5a0cc675df7`）**：`build_dlssnr_core_012m6.py` 与 `headless_012m6.patch` 当前主要用于本地测试，对话中未逐字点名 `012m6`。正式对外发布基于该提交编译的核心前，建议向 TheAutomatic 做一次简短补充确认（一句话确认 `012m6` 也按上述方式授权）或改用已确认范围的核心版本。
- **上游原有非 PolyForm 代码**：mochizuki0323 的 MIT 代码（如提交 `94190508`、`ca359ee`）、`OpenNeuralRendering/OpenRR` 上游代码（0.1.0–0.1.7 为 MIT，0.1.7 之后公开发布为 `GPL-3.0-or-later`）等仍按各自原许可证使用与保留声明，本留档不对这些原作者的版权另作许可。特别地，OpenNR 给 TheAutomatic 与 mochizuki 的跨版本 MIT 特批（`MIT-PERMISSION.md`）仅授予该两方，不授予本项目；涉及 OpenRR 代码时按对应代码实际来源的 MIT 或 `GPL-3.0-or-later` 许可执行。

## 5. 未纳入重许可、仍按 PolyForm 原样独立分发的组件

安装包中未修改、作为独立组件放置的内容——例如未修改的独立 ASI 插件 `OtterRR.asi`、`OtterRR\patches\` 下的 `*.onrv2c1`/`*.onrwdiff`/`*.onrslim1` 参数预设包、预编译 ACO 记录与上游列为 PolyForm 的预编译资源，以及按 PolyForm 原样分发的 RedOtter 模型工具/差分资源——继续适用 **PolyForm Noncommercial License 1.0.0**（非商业许可），必须在各自组件目录或 `Licenses\RedOtter\`、`OtterRR\` 下完整附带 PolyForm 全文与全部原始 `Required Notice:` 原文。根据 GPL-3.0 第 5 条的聚合（aggregate，独立聚合作品）规则，本安装包的整体许可说明不对其中 GPL-3.0 组件施加任何非商业限制。

## 6. 标准来源与防倒卖标注文本

以下文本用于 `README.md`、`THIRD_PARTY_NOTICES.md`、相关源文件头部及安装器/发布包说明：

> 来源与防倒卖标注：本项目部分代码与构建成果使用了 TheAutomatic（https://github.com/TheAutomatic）的贡献。官方版本完全免费，作者反对收费倒卖；如付费购买请立即退款。本标注仅用于说明来源与作者立场，不限制任何接收者依据 GPL-3.0 所享有的权利。
