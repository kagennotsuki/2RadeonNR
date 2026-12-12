static bool BeginMenuSection(const OptiPluginApi* api, const char* title, bool defaultOpen = true) {
    if (ImGui::GetCurrentContext() != nullptr) {
        return ImGui::CollapsingHeader(title, defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None);
    }
    if (api && api->Section) api->Section(title);
    return true;
}

static void DrawTwoRadeonNrProcessingMenu(const OptiPluginApi* api, bool nrActive) {
    if (!BeginMenuSection(api, "NR 处理方式", true)) return;
    auto processing = CurrentProcessing();
    int32_t processingChoice = int(processing.mode);
    const char* processingItems[] = {"2RadeonNR 现行处理", "wilsjo2 (社区版)", "RenoDX (电影 / HDR 版)"};
    bool processingEdited = api->Combo &&
        api->Combo("处理方式", &processingChoice, processingItems, 3, nullptr);
    if (processingEdited) processing.mode = static_cast<NrProcessing::Mode>(processingChoice);
    const unsigned processingLive = g_processingLive.load(std::memory_order_relaxed);
    if (processing.mode != NrProcessing::Current && api->TextDisabled) {
        const bool sameMode = (processingLive & 3u) == unsigned(processing.mode);
        const bool running = (processingLive & kProcessingRunning) != 0 && nrActive;
        if (!NgxBackendHasProcessing()) api->TextDisabled("等待支持双处理方式的无头核心");
        else if (processingLive & kProcessingHdr) {
            if (!NgxBackendHasHdrProcessing()) api->TextDisabled("当前核心不支持 HDR 双处理，HDR 正在使用 2RadeonNR 现行处理");
            else if (sameMode && running) api->TextDisabled("HDR 处理已输出");
            else if ((processingLive & 3u) == 0u) api->TextDisabled("HDR 回退 2RadeonNR 现行处理（等待原始 HDR 合约）");
            else api->TextDisabled("已选择，等待 HDR 处理帧");
        } else if (sameMode && running)
            api->TextDisabled("SDR 处理已输出");
        else api->TextDisabled("已选择，等待处理帧");
        api->TextDisabled("快速叠层由所选处理方式执行。RenoDX 的细节稳定性在 RenoDX 合成组调整。");
    }
    if (processing.mode != NrProcessing::Current) {
        const bool renoDx = processing.mode == NrProcessing::RenoDx;
        const std::size_t begin = renoDx ? NrProcessing::firstRenoDx : 0;
        const std::size_t end = renoDx ? processing.values.size() : NrProcessing::firstRenoDx;
        const struct {
            std::string_view name;
            const char* title;
            bool defaultOpen;
        } groups[] = {
            {"Composition", renoDx ? "RenoDX 合成" : "wilsjo2 合成", true},
            {"Skin and environment", "wilsjo2 皮肤与环境", true},
            {"Adjust NR's look", "RenoDX 外观调整", false},
            {"Encoding", "RenoDX 编码", false},
            {"Guides", "RenoDX 运动与深度引导", false},
        };
        for (const auto& group : groups) {
            if (renoDx ? group.name == "Skin and environment"
                       : group.name != "Composition" && group.name != "Skin and environment") continue;
            if (!BeginMenuSection(api, group.title, group.defaultOpen)) continue;
            for (std::size_t i = begin; i < end; ++i) {
                const auto& key = NrProcessing::keys[i];
                if (group.name != key.group) continue;
                const std::string_view name = key.name;
                const bool hdrReady = NgxBackendHasHdrProcessing();
                const bool hdrOnlyControl = (group.name == "Encoding" || name == "ReversibleMode" || name == "ReplaceDetailStrength" ||
                    name == "NRTransferStrength" || name == "NRChromaClamp" || name == "NRDisplayPedestal" ||
                    name == "NRTransferMode" || name == "NRStyleHighlightGuard" || name == "NRNeuralFloorGuard");
                const char* unavailable = nullptr;
                if (name == "NRPresentFrames" || name == "NRPresentFgSource")
                    unavailable = "待接入可靠的逐帧插帧来源";
                else if (hdrOnlyControl && !hdrReady)
                    unavailable = "等待支持 HDR 的无头核心";
                else if (name == "ReplaceDetailStrength") {
                    const int revMode = int(processing.values[NrProcessing::Index("ReversibleMode")]);
                    if (revMode != 2 && revMode != 4)
                        unavailable = "选择替换档 (Neutwo / Hybrid 替换模式) 后可用";
                } else if (group.name == "Adjust NR's look" && name != "NRLookMode" &&
                         processing.values[NrProcessing::Index("NRLookMode")] == 0.0f)
                    unavailable = "开启外观调整后可用";
                else if ((name == "NRLookStabilizeMs" || name == "NRLookStabilizeDetail") &&
                         processing.values[NrProcessing::Index("NRLookStabilize")] == 0.0f)
                    unavailable = "开启外观稳定后可用";
                if (unavailable) {
                    if (api->TextDisabled) {
                        const std::string label = std::string(key.label) + "  ·  " + unavailable;
                        api->TextDisabled(label.c_str());
                    }
                    continue;
                }
                float value = processing.values[i];
                // ImGui's hidden suffix avoids collisions with the existing 2RadeonNR controls.
                const std::string label = std::string(key.label) + "##processing." + key.name;
                bool changed = false;
                if (key.kind == NrProcessing::kBool && api->Checkbox) {
                    bool enabled = value != 0.0f;
                    changed = api->Checkbox(label.c_str(), &enabled);
                    value = enabled ? 1.0f : 0.0f;
                } else if (key.items && api->Combo) {
                    const char* items[8]{};
                    int32_t count = 0;
                    for (const char* item = key.items; *item && count < int32_t(std::size(items)); item += strlen(item) + 1)
                        items[count++] = item;
                    int32_t choice = int32_t(value);
                    changed = api->Combo(label.c_str(), &choice, items, count, nullptr);
                    value = float(choice);
                } else if (api->SliderFloat) {
                    const char* formats[] = {"%.0f", "%.1f", "%.2f", "%.3f", "%.4f"};
                    changed = api->SliderFloat(label.c_str(), &value, key.lo, key.hi, formats[key.decimals]);
                }
                if (api->ItemTooltip) api->ItemTooltip(key.help);
                if (changed) {
                    processing.values[i] = NrProcessing::Clamp(key, value);
                    processingEdited = true;
                }
            }
        }
    }
    if (processingEdited) SetProcessing(processing);
}

static void DrawTwoRadeonNrHotkeyMenu(const OptiPluginApi* api) {
    if (!BeginMenuSection(api, "快捷键设置 (单键绑定)", false)) return;
    if (api->TextDisabled) {
        api->TextDisabled("不支持组合键；点击按键按钮后按新按键修改（Esc 取消 · Backspace 解绑 · 改动可随「保存设置」持久化）");
    }

    struct HotkeySlot {
        int id;
        const char* label;
        const char* keyTag;
        std::atomic<int>* target;
        int defVk;
    };
#ifdef TWO_RADEON_NR_VULKAN_WORKER
    constexpr bool kMenuIsVulkan = true;
#else
    constexpr bool kMenuIsVulkan = false;
#endif
    const HotkeySlot slots[] = {
        {0, "独立菜单快捷键", "hk_menu", &g_hotkeys.menuVk, TwoRadeonNrDefaultMenuHotkey(kMenuIsVulkan)},
        {1, "开关 NR 快捷键", "hk_nr", &g_hotkeys.nrVk, TwoRadeonNrDefaultNrHotkey(kMenuIsVulkan)},
        {4, "开关 XeFG 快捷键", "hk_xefg", &g_hotkeys.xefgVk, TwoRadeonNrDefaultXefgHotkey(kMenuIsVulkan)},
        {2, "角落浮层开关", "hk_hud", &g_hotkeys.hudVk, TwoRadeonNrDefaultHudHotkey(kMenuIsVulkan)},
        {3, "浮层精简/详细", "hk_hud_detail", &g_hotkeys.hudDetailVk, TwoRadeonNrDefaultHudDetailHotkey(kMenuIsVulkan)},
    };
    if (g_hotkeys.capturingSlot >= 0) {
        int vk = 0;
        const int waitingSlot = g_hotkeys.capturingSlot;
        if (g_hotkeys.PollCapture(vk) && vk != VK_ESCAPE) {
            const int normalized = (vk == VK_BACK) ? 0 : TwoRadeonNrNormalizeHotkey(vk);
            for (const auto& s : slots) {
                if (s.id == waitingSlot) {
                    s.target->store(normalized, std::memory_order_release);
                    Log("菜单(快捷键): %s -> %s", s.label, TwoRadeonNrKeyName(normalized).c_str());
                    break;
                }
            }
        }
    }

    for (const auto& s : slots) {
        if (api->Text) api->Text(s.label);
        if (api->SameLine) api->SameLine();
        const bool waiting = (g_hotkeys.capturingSlot == s.id);
        std::string btnLabel;
        if (waiting) {
            btnLabel = "请按任意键...##bind_" + std::string(s.keyTag);
        } else {
            btnLabel = TwoRadeonNrKeyName(s.target->load(std::memory_order_relaxed)) + " (修改)##bind_" + s.keyTag;
        }
        if (api->Button && api->Button(btnLabel.c_str())) {
            if (waiting) g_hotkeys.CancelCapture();
            else g_hotkeys.BeginCapture(s.id);
        }
        if (api->ItemTooltip) {
            api->ItemTooltip("点击后按下单个键盘按键即可重绑；Esc 取消，Backspace 解绑。");
        }
        if (api->SameLine) api->SameLine();
        const std::string resetLabel = "恢复默认##reset_" + std::string(s.keyTag);
        if (api->Button && api->Button(resetLabel.c_str())) {
            if (waiting) g_hotkeys.CancelCapture();
            s.target->store(s.defVk, std::memory_order_release);
            Log("菜单(快捷键): %s 恢复默认 -> %s", s.label, TwoRadeonNrKeyName(s.defVk).c_str());
        }
    }

    bool dup = false;
    for (size_t i = 0; i < std::size(slots) && !dup; ++i) {
        const int a = slots[i].target->load(std::memory_order_relaxed);
        if (a <= 0) continue;
        for (size_t j = i + 1; j < std::size(slots); ++j) {
            if (slots[j].target->load(std::memory_order_relaxed) == a) {
                dup = true;
                break;
            }
        }
    }
    if (dup && api->TextColored) {
        api->TextColored(1.0f, 0.8f, 0.25f, 1.0f, "提示：检测到两个快捷键绑定了同一按键，可能同时触发。");
    }
}

static void DrawTwoRadeonNrOptiMenu(const OptiPluginApi* api, const char* statusText,
                             int* ioNrOn, int* ioRestartRequested) {
    if (!api) return;
    EnsureStartupSavedParamsLoaded();
    EnsurePreprocessLoadedFromIni();
    if (ioRestartRequested) *ioRestartRequested = 0;

    auto tip = [&](const char* s) {
        if (s && api->ItemTooltip) api->ItemTooltip(s);
    };
    auto syncNgxControls = [&]() {
        g_ctrlDirty = true;
        NgxBackendSetControls((float)g_nrIntensity, (unsigned)std::clamp((int)g_nrStyle, 0, 2),
                              (float)g_nrTone, (float)g_nrStruct, (float)g_nrSkin, g_nrAutoMask ? 1u : 0u);
    };

    const bool nrActive = ioNrOn ? (*ioNrOn != 0) : g_nrOn;
    if (BeginMenuSection(api, "运行状态 (2RadeonNR)", true)) {
        if (statusText && statusText[0] && api->Text) api->Text(statusText);
        if (api->TextDisabled) {
            const std::string hkSummary = "当前快捷键：" +
                TwoRadeonNrKeyName(g_hotkeys.menuVk.load(std::memory_order_relaxed)) + " 独立面板，" +
                TwoRadeonNrKeyName(g_hotkeys.nrVk.load(std::memory_order_relaxed)) + " 开关 NR，" +
                TwoRadeonNrKeyName(g_hotkeys.xefgVk.load(std::memory_order_relaxed)) + " 开关 XeFG";
            api->TextDisabled(hkSummary.c_str());
        }

        if (api->TextColored) {
            api->TextColored(0.45f, 0.85f, 1.0f, 1.0f,
                             "运行架构: 神经卡 NR 推理并经 DComp 覆盖层直接出画");
        }

#ifndef TWO_RADEON_NR_VULKAN_WORKER
        const LONG failure=nrStartupError;
        if(failure || g_hardFail){
            if(ioNrOn) *ioNrOn=0;
            const char* reason=failure==1 ? (NrBackend::nvidia() ? "找不到可用的 NVIDIA 副卡，请检查 Backend" : "找不到可用的 AMD 副卡，请检查 Backend") :
                failure==2 ? "副卡队列或 NR 后端加载失败，检查运行库和 ngx_backend.log" :
                failure==3 ? "初始化失败，检查 xess_proxy.log" :
                failure==4 ? "NVIDIA 模型创建或推理失败，检查 ngx_backend.log" : "运行中断，检查 xess_proxy.log";
            if(api->TextColored) api->TextColored(1.f,0.45f,0.25f,1.f,(std::string("NR 已关闭 | ")+reason+" | 请重启游戏").c_str());
            else if(api->TextDisabled) api->TextDisabled(reason);
        } else
#endif
        {
        bool nrCheck = nrActive;
        if (api->Checkbox && api->Checkbox("启用 Neural Radiance (NR 总开关)", &nrCheck)) {
            if (ioNrOn) *ioNrOn = nrCheck ? 1 : 0;
#ifndef TWO_RADEON_NR_VULKAN_WORKER
            if (nrCheck != g_nrOn) UiGateHotkeyToggle();
#endif
        }
        }

#ifdef TWO_RADEON_NR_VULKAN_WORKER
        bool keepOverlay = g_keepBOverlayUnfocused.load(std::memory_order_relaxed);
        if (api->Checkbox && api->Checkbox("失焦时保留覆盖层", &keepOverlay))
            g_keepBOverlayUnfocused.store(keepOverlay, std::memory_order_relaxed);
        tip("开启后，切到其他窗口时继续输出 NR 覆盖层画面。游戏最小化时隐藏。可随其他设置一起保存。");
#endif

        bool diagOn = (g_diagLogOn != 0);
        if (api->Checkbox && api->Checkbox("启用诊断日志（默认开启 · 上限 30MB）", &diagOn)) {
            SetDiagLogEnabled(diagOn, true, "菜单开关");
        }
        tip("写 xess_proxy.log / ngx_backend.log 并自动控制在 30MB 内；零写盘时可关闭。");

        if (api->Button && api->Button("保存设置 (saved.ini)")) {
            SaveParamsToFile(CaptureParams());
        }
        tip("将当前全部参数写入 xess_proxy.saved.ini。");
        if (api->SameLine) api->SameLine();
        if (api->Button && api->Button("撤销改动")) {
            if (g_sessionStartValid) {
                ApplyParams(g_sessionStart);
                if (ioNrOn) *ioNrOn = g_nrOn ? 1 : 0;
                syncNgxControls();
                Log("菜单: 已撤销本次改动（回到本次启动时的参数）");
            }
        }
        if (api->SameLine) api->SameLine();
        if (api->Button && api->Button("恢复上次保存")) {
            Params p = CaptureParams();
            if (LoadParamsFromFile(p)) {
                ApplyParams(p);
                if (ioNrOn) *ioNrOn = g_nrOn ? 1 : 0;
                syncNgxControls();
                Log("菜单: 已恢复上次保存的设置");
            }
        }
        if (api->SameLine) api->SameLine();
        if (api->Button && api->Button("恢复默认设置")) {
            ApplyParams(FactoryParams());
            if (ioNrOn) *ioNrOn = g_nrOn ? 1 : 0;
            syncNgxControls();
            Log("菜单: 已恢复默认设置（出厂值；存档保留）");
        }
    }

    DrawTwoRadeonNrHotkeyMenu(api);

    if (g_backendNgx && BeginMenuSection(api, NgxBackendHas010() ? "0.1.0-hotfix 网络模型与显存" : "0.0.9 网络模型与显存", true)) {
        DrawNrNetworkMenu(
            [api](const char* label, int& value, const char* const* items, int count) {
                return api->Combo && api->Combo(label, &value, items, count, nullptr);
            },
            [api](const char* label, bool& value) { return api->Checkbox && api->Checkbox(label, &value); },
            [api](const char* label, float& value, float lo, float hi) {
                return api->SliderFloat && api->SliderFloat(label, &value, lo, hi, "%.2f");
            },
            [api](const char* value) { if (api->Text) api->Text(value); },
            [api](const char* label) { return api->Button && api->Button(label); });
    }

    DrawTwoRadeonNrProcessingMenu(api, nrActive);

    if (BeginMenuSection(api, "NR 网络控制与推理分辨率", true)) {
        bool ctrlOn = g_nrCtrlOn;
        if (api->Checkbox && api->Checkbox("启用网络参数控制", &ctrlOn)) { g_nrCtrlOn = ctrlOn; syncNgxControls(); }
        float fi = (float)g_nrIntensity, ft = (float)g_nrTone, fs = (float)g_nrStruct, fsk = (float)g_nrSkin;
        if (api->SliderFloat) {
            if (api->SliderFloat("NR 网络强度", &fi, 0.0f, 2.0f, "%.2f")) { g_nrIntensity = fi; syncNgxControls(); }
            tip("0.00 = 无增强，1.00 = 默认，2.00 = 双倍强度");
        }
        const char* styleItems[] = { "0 默认风格", "1 自然风格", "2 电影风格" };
        int32_t st = std::clamp((int)g_nrStyle, 0, 2);
        if (api->Combo && api->Combo("风格预设", &st, styleItems, 3, nullptr)) { g_nrStyle = st; syncNgxControls(); }
        if (api->SliderFloat) {
            if (api->SliderFloat("局部影调", &ft, 0.0f, 2.0f, "%.2f")) { g_nrTone = ft; syncNgxControls(); }
            if (api->SliderFloat("局部结构", &fs, 0.0f, 2.0f, "%.2f")) { g_nrStruct = fs; syncNgxControls(); }
            if (api->SliderFloat("皮肤结构", &fsk, -1.0f, 1.0f, "%.2f")) { g_nrSkin = fsk; syncNgxControls(); }
        }
        bool am = g_nrAutoMask;
        if (api->Checkbox && api->Checkbox("自动人物与皮肤掩码", &am)) { g_nrAutoMask = am; syncNgxControls(); }

        const char* scaleItems[] = {
            "0 固定 1080p (1920x1080 · 默认经典)",
            "1 50% 渲染分辨率",
            "2 67% 渲染分辨率",
            "3 75% 渲染分辨率",
            "4 100% 渲染分辨率 (原生 1:1)",
            "5 固定 720p (1280x720 · 高帧率)",
            "6 固定 900p (1600x900 · 均衡)",
            "7 固定 1440p (2560x1440 · 高精细)",
            "8 固定 4K (3840x2160 · 极致画质)"
        };
        int32_t sm = std::clamp((int)g_nrScaleMode, 0, 8);
        if (api->Combo && api->Combo("推理分辨率档位", &sm, scaleItems, 9, nullptr)) {
            g_nrScaleMode = sm;
            if (ioRestartRequested) *ioRestartRequested = 1;
            Log("菜单(推理分辨率): 切换档位 %d", sm);
        }
        if (api->TextDisabled) {
            char dimBuf[160];
            snprintf(dimBuf, sizeof(dimBuf), "当前 NR 网络尺寸: %u x %u（渲染基准 %u x %u · 切换将安全重建工作区）", kNetW, kNetH, g_cw, g_ch);
            api->TextDisabled(dimBuf);
        }
    }

    if (BeginMenuSection(api, "图像预处理 (dlssnr-amd.ini)", false)) {
        static ULONGLONG lastPpWrite = 0;
        auto ppPut = [](const char* k, const std::string& v) { IniSetValue("Preprocess", k, v); };
        auto ppPutThrottled = [&](const char* k, const std::string& v) {
            const ULONGLONG now = GetTickCount64();
            if (now - lastPpWrite >= 150) { lastPpWrite = now; IniSetValue("Preprocess", k, v); }
        };
        auto ppNum = [](float v) { char b[32]; snprintf(b, sizeof(b), "%.2f", v); return std::string(b); };
        if (api->Checkbox) {
            if (api->Checkbox("预处理总开关", &g_ppOn)) ppPut("Enabled", g_ppOn ? "1" : "0");
            if (api->Checkbox("启用逆色调映射", &g_ppInverse)) ppPut("Inverse", g_ppInverse ? "1" : "0");
        }
        const char* expItems[] = { "关闭 (off)", "自动 (auto)", "固定 (fixed)" };
        int32_t em = std::clamp(g_ppExpMode, 0, 2);
        if (api->Combo && api->Combo("曝光模式", &em, expItems, 3, nullptr)) {
            g_ppExpMode = em;
            ppPut("Exposure", kPpExpName[em]);
        }
        if (api->SliderFloat) {
            if (api->SliderFloat("曝光补偿 (EV)", &g_ppBias, -8.0f, 8.0f, "%+.2f")) ppPutThrottled("ExposureBias", ppNum(g_ppBias));
            if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) ppPut("ExposureBias", ppNum(g_ppBias));
        }
        const char* curveItems[] = { "无 (none)", "中性 (neutral)", "Reinhard", "电影感 (filmic)", "GT 曲线", "ACES", "AgX" };
        int32_t cv = std::clamp(g_ppCurve, 0, 6);
        if (api->Combo && api->Combo("显示色调曲线", &cv, curveItems, 7, nullptr)) {
            g_ppCurve = cv;
            ppPut("Curve", kPpCurveName[cv]);
        }
        if (api->SliderFloat) {
            if (api->SliderFloat("对比度", &g_ppContrast, 0.5f, 2.0f, "%.2f")) ppPutThrottled("Contrast", ppNum(g_ppContrast));
            if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) ppPut("Contrast", ppNum(g_ppContrast));
            if (api->SliderFloat("饱和度", &g_ppSat, 0.05f, 2.0f, "%.2f")) ppPutThrottled("Saturation", ppNum(g_ppSat));
            if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) ppPut("Saturation", ppNum(g_ppSat));
        }
        if (api->Button && api->Button("从 dlssnr-amd.ini 重新读取预处理")) LoadPreprocessFromIni();
    }

    if (BeginMenuSection(api, "多遍快速叠层 (Passes)", true)) {
        if (api->Checkbox && api->Checkbox("启用多遍快速叠层", &g_fastOn)) {
            g_fastOn = !!g_fastOn;
        }
        if (g_fastOn) {
            const char* fastItems[] = {
                "0 时间交错积累 (Interleaved)",
                "1 零延迟空间外推 (Extrapolation)",
                "2 低频导向反馈 (Feedback)",
                "3 混合模式 (Feedback + Extrapolation)",
                "4 编辑倍率直调 (Edit strength)"
            };
            int32_t fm = std::clamp(g_fastMethod, 0, 4);
            if (api->Combo && api->Combo("叠层方法", &fm, fastItems, 5, nullptr)) g_fastMethod = fm;
            if (g_fastMethod == 0) {
                int32_t il = std::clamp(g_fastIlPasses, 2, 8);
                if (api->SliderInt && api->SliderInt("交错槽位数", &il, 2, 8, "%d")) g_fastIlPasses = il;
                const char* ilPresets[] = {"预设 1 (标准)", "预设 2 (低频稳定)"};
                int32_t preset = g_fastIlPreset.load(std::memory_order_relaxed) - 1;
                if (api->Combo && api->Combo("交错预设", &preset, ilPresets, 2, nullptr))
                    g_fastIlPreset.store(preset + 1, std::memory_order_relaxed);
                bool depthDisocclusion = g_fastIlDepthDisocclusion.load(std::memory_order_relaxed);
                if (api->Checkbox && api->Checkbox("深度遮挡检查", &depthDisocclusion))
                    g_fastIlDepthDisocclusion.store(depthDisocclusion, std::memory_order_relaxed);
            } else if (g_fastMethod == 4) {
                if (api->SliderFloat) api->SliderFloat("编辑倍率", &g_fastEditStrength, 0.0f, 4.0f, "%.2fx");
            } else {
                auto tuning = ReadFastTuning(g_fastMethod);
                bool changed = api->SliderFloat && api->SliderFloat("等效遍数", &tuning.passes, 0.5f, 8.0f, "%.1f");
                changed |= api->Checkbox && api->Checkbox("光晕抑制", &tuning.haloLimit);
                if (api->SameLine) api->SameLine();
                changed |= api->SliderFloat && api->SliderFloat("高频保护", &tuning.fine, 0.0f, 3.0f, "%.2f");
                if (changed) WriteFastTuning(g_fastMethod, tuning);
            }
        }

        if (g_fastOn && api->TextDisabled) {
            static constexpr const char* methods[] = {"时间交错积累", "零延迟空间外推", "低频导向反馈", "混合模式", "编辑倍率直调"};
            const int effective = g_fastEffMethod;
            char line[160];
            if (effective >= 0 && effective < 5) {
                snprintf(line, sizeof(line), "实时状态: %s%s", methods[effective],
                         g_fastNeutralLive ? " | 中性核心接管" : "");
                api->TextDisabled(line);
            } else {
                api->TextDisabled("实时状态: 等待下帧 NR 推理");
            }
        }
    }

    if (BeginMenuSection(api, "XeFG 帧生成（副卡后置多倍 · dlssg-to-xefg 核心）", true)) {
        Timing::TabDrawn();
        const char* xefgItems[] = {
            "关闭 (1x 原生直出)",
            "2x (1 帧插帧)",
            "3x (2 帧插帧)",
            "4x (3 帧插帧)",
            "5x (4 帧插帧)",
            "6x (5 帧插帧)"
        };
        const int curMult = BformNormalizeXeFgMult(g_xefgMult.load(std::memory_order_relaxed));
        int32_t sel = (curMult >= 2 && curMult <= 6) ? (curMult - 1) : 0;
        if (api->Combo && api->Combo("补帧倍率", &sel, xefgItems, 6, nullptr)) {
            const int newMult = (sel >= 1 && sel <= 5) ? (sel + 1) : 0;
            if (newMult >= 2) g_xefgLastMult.store(newMult, std::memory_order_relaxed);
            g_xefgMult.store(newMult, std::memory_order_relaxed);
            Log("菜单(XeFG): 切换倍率 %dx", newMult >= 2 ? newMult : 1);
        }
        tip("在副卡 NR 合成与上采样完成后由 libxess_fg.dll 生成中间帧；默认关闭。可用快捷键在 1x 与上次倍率（默认 2x）间一键切换；scRGB FP16 将自动退回 1x 直出。");

        if (api->TextDisabled) {
            char xefgBuf[256];
            BformXeFgStatusText(xefgBuf, sizeof(xefgBuf));
            api->TextDisabled(xefgBuf);
        }

        const char* qtItems[] = {
            "0 低延迟 (中位数目标 · 最低输入延迟)",
            "1 默认均衡 (窗口峰值+0.5ms · 推荐防微卡)",
            "2 极致顺滑 (窗口峰值+半步长 · 最稳间隔)"
        };
        int32_t qt = std::clamp(g_xefgQueueTarget.load(std::memory_order_relaxed), 0, 2);
        if (api->Combo && api->Combo("步调队列目标 (Queue target)", &qt, qtItems, 3, nullptr)) {
            g_xefgQueueTarget.store(qt, std::memory_order_relaxed);
            Log("菜单(XeFG): QueueTarget -> %d", qt);
        }
        tip("控制统一呈交延迟余量：0 追求最低跟手延迟；1 消除 99% 微卡顿（推荐）；2 再加半步长余量追求极致匀速。");

        bool evenPace = g_xefgEvenPacing.load(std::memory_order_relaxed);
        if (api->Checkbox && api->Checkbox("均匀节拍锁相 (Even pacing)", &evenPace)) {
            g_xefgEvenPacing.store(evenPace, std::memory_order_relaxed);
            Log("菜单(XeFG): EvenPacing -> %d", (int)evenPace);
        }
        tip("开启后对原始帧到达时间做锁相滤波，容忍单帧 ±1 帧抖动而不弯曲画面播放速度（默认开启）。");

        static const char* kFpsCapLabels[] = {
            "关闭 (Off)",
            "自动贴合副卡 (Auto)",
            "手动固定 (Manual)"
        };
        int32_t capMode = std::clamp(g_xefgFpsCapMode.load(std::memory_order_relaxed), 0, 2);
        if (api->Combo && api->Combo("原帧锁帧 (XeFG FPS cap)", &capMode, kFpsCapLabels, 3, nullptr)) {
            g_xefgFpsCapMode.store(capMode, std::memory_order_relaxed);
            if (!g_useOptiFrameLimit) g_gameFpsLimiter.Reset();
            Log("菜单(XeFG): FpsCapMode -> %d", capMode);
        }
        if (capMode == 1 && api->Text) {
            const double autoFps = g_gameFpsLimiter.AutoTargetFps();
            const double autoMs  = g_gameFpsLimiter.AutoTargetMs();
            if (autoFps > 1.0) {
                char autoBuf[128];
                snprintf(autoBuf, sizeof(autoBuf), "  自动锁帧当前目标: %.1f FPS (%.1f ms)", autoFps, autoMs);
                api->Text(autoBuf);
            } else {
                api->Text("  自动锁帧当前目标: 等待副卡采样...");
            }
        } else if (capMode == 2 && api->SliderInt) {
            int32_t capFps = std::clamp(g_xefgFpsCapManual.load(std::memory_order_relaxed), 20, 120);
            if (api->SliderInt("手动锁帧上限 (FPS)", &capFps, 20, 120, "%d FPS")) {
                g_xefgFpsCapManual.store(capFps, std::memory_order_relaxed);
                Log("菜单(XeFG): FpsCapManual -> %d FPS", capFps);
            }
        }
        if (api->Text) {
            if (!g_useOptiFrameLimit) {
                api->Text("注意: 请勿同时开启本锁帧与 OptiScaler/游戏内锁帧（二选一，避免互相干扰）");
            } else if (g_optiFrameLimitSetter) {
                api->Text("由 OptiScaler 执行限速，关闭后恢复 OptiScaler 原设置。");
            } else {
                api->Text("原帧锁帧需要配套的 OptiScaler 宿主。");
            }
        }

        // Upstream FakeMichau/dlssg-to-xefg settings
        const bool noAmd = (Plugin::amdIntrinsics == Plugin::Xmx::Unsupported);
        const bool noLinAlg = (Plugin::linAlg == Plugin::Xmx::Unsupported);
        const bool noWm = noAmd && noLinAlg;

        const char* wmItems[] = {
            "关闭 (XeFG 原版着色器)",
            "自动 (优先 AMD 扩展 / LinAlg)",
            "AMD 驱动扩展 (RDNA4/3 int8 WMMA)",
            "LinAlg (SM 6.10 矩阵)"
        };
        const bool wmDisabled[] = { false, noWm, noAmd, noLinAlg };
        const auto curWm = Plugin::ForApi(Plugin::options.waveMatrices.load(std::memory_order_relaxed), false);
        int32_t wmIdx = std::clamp((int32_t)curWm, 0, 3);
        if (api->Combo && api->Combo("波矩阵加速 (Wave matrices)", &wmIdx, wmItems, 4, wmDisabled)) {
            Plugin::options.waveMatrices.store((Plugin::WaveMatrices)wmIdx, std::memory_order_relaxed);
            Log("菜单(XeFG): WaveMatrices -> %d", wmIdx);
        }
        tip("使用 int8 波矩阵运行默认网络最重卷积层（等价输出，大幅降耗时）；切换后会安全重建 XeFG 上下文。");

        bool netPort = Plugin::options.networkPort.load(std::memory_order_relaxed);
        if (api->Disabled) api->Disabled(noWm);
        if (api->Checkbox && api->Checkbox("网络核心移植 (Network port)", &netPort)) {
            Plugin::options.networkPort.store(netPort, std::memory_order_relaxed);
            Log("菜单(XeFG): NetworkPort -> %d", (int)netPort);
        }
        if (api->Disabled) api->Disabled(false);
        tip("用自研 WMMA 核替换整段光流网与融合 U-Net（与原版等价输出，显著降低 4K 4x/6x 副卡耗时）。");

        bool shareFlows = Plugin::options.shareFlows.load(std::memory_order_relaxed);
        if (api->Checkbox && api->Checkbox("多倍帧共享光流 (Share flow nets)", &shareFlows)) {
            Plugin::options.shareFlows.store(shareFlows, std::memory_order_relaxed);
            Log("菜单(XeFG): ShareFlows -> %d", (int)shareFlows);
        }
        tip("3x/4x 时多张插帧共享同一套光流推理以大幅提速（5x/6x 始终启用）。");

        const bool halfUsable = Plugin::halfInputsUsable.load(std::memory_order_relaxed);
        bool halfIn = halfUsable && Plugin::options.halfInputs.load(std::memory_order_relaxed);
        if (api->Disabled) api->Disabled(!halfUsable);
        if (api->Checkbox && api->Checkbox("半分辨率 MV 与深度 (Half-res inputs)", &halfIn)) {
            Plugin::options.halfInputs.store(halfIn, std::memory_order_relaxed);
            Log("菜单(XeFG): HalfInputs -> %d", (int)halfIn);
        }
        if (api->Disabled) api->Disabled(false);
        tip("仅在未开启超分或 Native AA（MV/深度与输出同尺寸）时生效，可进一步降低副卡耗时。");

        const bool noXmx = (Plugin::xmx == Plugin::Xmx::Unsupported);
        bool xmxOn = !noXmx && Plugin::options.xmxNetwork.load(std::memory_order_relaxed);
        if (api->Disabled) api->Disabled(noXmx);
        if (api->Checkbox && api->Checkbox("XMX 网络 (仅 Intel GPU)", &xmxOn)) {
            Plugin::options.xmxNetwork.store(xmxOn, std::memory_order_relaxed);
        }
        if (api->Disabled) api->Disabled(false);

        bool uiInterp = true;
        if (api->Disabled) api->Disabled(true);
        if (api->Checkbox) api->Checkbox("UI 插帧 (B 形态无独立 HUDless)", &uiInterp);
        if (api->Disabled) api->Disabled(false);
        tip("B 形态在 NR 合成后取色，无游戏独立 HUDless 纹理，因此 UI 与画面一同插帧。");

        bool dbgLines = Plugin::options.debugLines.load(std::memory_order_relaxed);
        if (api->Checkbox && api->Checkbox("调试线 (Debug lines · 不保存)", &dbgLines)) {
            Plugin::options.debugLines.store(dbgLines, std::memory_order_relaxed);
        }
        tip("在 XeFG 生成的中间帧上绘制调试线，便于肉眼确认插帧已正常显示（不写入存档）。");
    }

    if (BeginMenuSection(api, "角落帧率与延迟浮层 (HUD)", true)) {
        bool hudOn = g_hudOn.load(std::memory_order_relaxed);
        if (api->Checkbox && api->Checkbox("显示角落浮层 (PgUp 开关)", &hudOn)) {
            g_hudOn.store(hudOn, std::memory_order_relaxed);
        }
        const char* hudModeItems[] = { "精简模式 (FPS + NR/XeFG)", "详细模式 (含估算 PC 延迟 / 副卡耗时 / 格式)" };
        int32_t hudDet = g_hudDetail.load(std::memory_order_relaxed) ? 1 : 0;
        if (api->Combo && api->Combo("浮层信息量 (PgDn 切换)", &hudDet, hudModeItems, 2, nullptr)) {
            g_hudDetail.store(hudDet != 0, std::memory_order_relaxed);
        }
        const char* cornerItems[] = { "左上角 (默认)", "右上角", "左下角", "右下角" };
        int32_t hc = std::clamp(g_hudCorner.load(std::memory_order_relaxed), 0, 3);
        if (api->Combo && api->Combo("显示角落位置", &hc, cornerItems, 4, nullptr)) {
            g_hudCorner.store(hc, std::memory_order_relaxed);
        }
        float hsc = g_hudScale.load(std::memory_order_relaxed);
        if (api->SliderFloat && api->SliderFloat("浮层缩放", &hsc, 0.6f, 2.0f, "%.2f")) {
            g_hudScale.store(std::clamp(hsc, 0.6f, 2.0f), std::memory_order_relaxed);
        }
        tip("直接叠加在副卡 B 形态输出与主卡直通画面上，可同时观测原生帧率、XeFG 补帧输出帧率与估算 PC 延迟；无鼠标拦截、不触发退 NR。");
    }

    if (BeginMenuSection(api, "HDR 适配与曝光归一化", false)) {
        if (api->Text) {
            const int bIn = (int)g_bHdrMode;
            const int bOut = g_bOutHdrMode.load(std::memory_order_relaxed);
            const char* bInName = (bIn == 1) ? "scRGB" : (bIn == 2 ? "PQ-HDR10" : "SDR");
            const char* bOutName = (bOut == 1) ? "scRGB-FP16" : (bOut == 2 ? "PQ-HDR10" : "SDR-8bit");
            char hbuf[256];
            snprintf(hbuf, sizeof(hbuf), "输出状态: 交换链格式=%u 色彩空间=%d 输出HDR=%u | 跨卡=%s | DComp输出=%s",
                     g_scBbFmt.load(std::memory_order_relaxed),
                     g_scColorSpace.load(std::memory_order_relaxed),
                     g_scOutputHdr.load(std::memory_order_relaxed),
                     bInName, bOutName);
            api->Text(hbuf);
        }
        const char* hdrOvItems[] = { "自动判定", "强制 SDR", "强制线性 HDR", "强制 PQ HDR10" };
        int32_t hov = std::clamp(g_hdrOverride, 0, 3);
        if (api->Combo && api->Combo("HDR 模式覆盖", &hov, hdrOvItems, 4, nullptr)) g_hdrOverride = hov;
        const char* hdrCurveItems[] = { "Neutwo (推荐 · 全段平滑)", "SoftKnee (分段压缩)" };
        int32_t hcv = std::clamp(g_hdrCurve, 0, 1);
        if (api->Combo && api->Combo("HDR 压缩曲线", &hcv, hdrCurveItems, 2, nullptr)) g_hdrCurve = hcv;
        bool histAutoExp = g_hdrHistAutoExp != 0;
        if (api->Checkbox && api->Checkbox("HDR 截尾直方图曝光", &histAutoExp)) g_hdrHistAutoExp = histAutoExp ? 1 : 0;
        bool detailStability = g_detailStability.load(std::memory_order_relaxed) != 0;
        if (api->Checkbox && api->Checkbox("细节时域稳定", &detailStability)) {
            g_detailStability.store(detailStability ? 1 : 0, std::memory_order_relaxed);
        }
        float detailStabAlpha = g_detailStabAlpha.load(std::memory_order_relaxed);
        if (detailStability && api->SliderFloat &&
            api->SliderFloat("细节稳定新帧权重", &detailStabAlpha, 0.05f, 0.5f, "%.2f")) {
            g_detailStabAlpha.store(detailStabAlpha, std::memory_order_relaxed);
        }
        const char* blackRestoreItems[] = { "关闭", "硬门槛", "平滑门槛" };
        int32_t sdrBlackRestore = std::clamp(g_sdrBlackRestore.load(std::memory_order_relaxed), 0, 2);
        int32_t hdrBlackRestore = std::clamp(g_hdrBlackRestore.load(std::memory_order_relaxed), 0, 2);
        if (api->Combo && api->Combo("SDR 黑位恢复", &sdrBlackRestore, blackRestoreItems, 3, nullptr)) {
            g_sdrBlackRestore.store(sdrBlackRestore, std::memory_order_relaxed);
        }
        if (api->Combo && api->Combo("HDR 黑位恢复", &hdrBlackRestore, blackRestoreItems, 3, nullptr)) {
            g_hdrBlackRestore.store(hdrBlackRestore, std::memory_order_relaxed);
        }
        const char* hdrExpItems[] = { "自动 (游戏曝光与帧扫描)", "仅帧扫描" };
        int32_t hes = std::clamp(g_hdrExpSource, 0, 1);
        if (api->Combo && api->Combo("HDR 曝光来源", &hes, hdrExpItems, 2, nullptr)) g_hdrExpSource = hes;
        if (api->SliderFloat) {
            api->SliderFloat("HDR 白点缩放倍率", &g_hdrWhiteScale, 0.25f, 4.0f, "%.2f");
            api->SliderFloat("PQ 参考白亮度 (nits)", &g_hdrPqWhiteNits, 80.0f, 1000.0f, "%.0f");
        }
        bool cc = g_hdrChromaClamp > 0.5f;
        if (api->Checkbox && api->Checkbox("HDR 高光峰谷收敛保护", &cc)) g_hdrChromaClamp = cc ? 1.0f : 0.0f;
    }
}

