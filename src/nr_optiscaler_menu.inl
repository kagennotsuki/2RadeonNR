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

    const int menuVk = g_hotkeys.menuVk.load(std::memory_order_relaxed);
    const int nrVk = g_hotkeys.nrVk.load(std::memory_order_relaxed);
    const bool dup = (menuVk > 0 && menuVk == nrVk);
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
                TwoRadeonNrKeyName(g_hotkeys.nrVk.load(std::memory_order_relaxed)) + " 开关 NR，" +
                TwoRadeonNrKeyName(g_hotkeys.menuVk.load(std::memory_order_relaxed)) + " 开关独立面板";
            api->TextDisabled(hkSummary.c_str());
        }

        if (api->TextColored) {
            api->TextColored(0.45f, 0.85f, 1.0f, 1.0f,
                             "运行架构: 神经卡 NR 推理并经 DComp 覆盖层直接出画");
        }

        bool nrCheck = nrActive;
        if (api->Checkbox && api->Checkbox("启用 Neural Radiance (NR 总开关)", &nrCheck)) {
            if (ioNrOn) *ioNrOn = nrCheck ? 1 : 0;
#ifndef TWO_RADEON_NR_VULKAN_WORKER
            if (nrCheck != g_nrOn) UiGateHotkeyToggle();
#endif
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

