static bool BeginMenuSection(const OptiPluginApi* api, const char* title, bool defaultOpen = true) {
    if (ImGui::GetCurrentContext() != nullptr) {
        if (title && std::strstr(title, "##") == nullptr) {
            std::string unique = std::string(title) + "##sec_hdr";
            return ImGui::CollapsingHeader(unique.c_str(), defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None);
        }
        return ImGui::CollapsingHeader(title, defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None);
    }
    if (api && api->Section) api->Section(title);
    return true;
}

static bool DrawTabButton(const OptiPluginApi* api, const char* label, bool active) {
    if (!api || !api->Button) return false;
    if (ImGui::GetCurrentContext() != nullptr) {
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.45f, 0.78f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.54f, 0.88f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.15f, 0.39f, 0.68f, 1.0f));
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.18f, 0.22f, 0.85f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.28f, 0.35f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.20f, 0.24f, 0.30f, 1.0f));
        }
        const bool clicked = ImGui::Button(label);
        ImGui::PopStyleColor(3);
        return clicked;
    }
    std::string text = active ? (std::string("[*] ") + label) : std::string(label);
    return api->Button(text.c_str());
}

// Per-layer processing settings editor (RenoDX / wilsjo2 / Current), works for any layer 0..3.
static bool DrawLayerProcessingEditor(const OptiPluginApi* api, NrProcessing::Profile& processing,
                                      int layerIdx, bool nrActive) {
    char idSuffix[24];
    snprintf(idSuffix, sizeof(idSuffix), "L%d", layerIdx + 1);
    std::string modeLabel = std::string("处理方式##procMode_") + idSuffix;
    int32_t processingChoice = int(processing.mode);
    const char* processingItems[] = {"2RadeonNR 现行处理", "wilsjo2 (社区版)", "RenoDX (电影 / HDR 版)"};
    bool processingEdited = api->Combo &&
        api->Combo(modeLabel.c_str(), &processingChoice, processingItems, 3, nullptr);
    if (processingEdited) processing.mode = static_cast<NrProcessing::Mode>(processingChoice);

    if (layerIdx == 0) {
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
        }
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
            {"Composition", renoDx ? "RenoDX 合成" : "wilsjo2 合成", false},
            {"Skin and environment", "wilsjo2 皮肤与环境", false},
            {"Adjust NR's look", "RenoDX 外观调整 (Look)", false},
            {"Encoding", "RenoDX 编码", false},
            {"Peripheral compression", "RenoDX 周边压缩", false},
            {"Guides", "RenoDX 运动与深度引导", false},
        };
        for (const auto& group : groups) {
            if (renoDx ? group.name == "Skin and environment"
                       : group.name != "Composition" && group.name != "Skin and environment") continue;
            std::string secTitle = std::string(group.title) + "##procGrp_" + idSuffix + "_" + std::string(group.name);
            if (!BeginMenuSection(api, secTitle.c_str(), group.defaultOpen)) continue;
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
                const std::string label = std::string(key.label) + "##proc_" + idSuffix + "." + key.name;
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
    return processingEdited;
}

static void DrawTwoRadeonNrHotkeyMenu(const OptiPluginApi* api) {
    if (BeginMenuSection(api, "全局快捷键设置 (单键绑定)", true)) {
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
        const bool isVk =
#ifdef TWO_RADEON_NR_VULKAN_WORKER
            true;
#else
            false;
#endif
        HotkeySlot slots[] = {
            { 1, "开关独立参数面板",   "menu",       &g_hotkeys.menuVk,      TwoRadeonNrDefaultMenuHotkey(isVk) },
            { 2, "开关 NR 总开关",     "nr",         &g_hotkeys.nrVk,        TwoRadeonNrDefaultNrHotkey(isVk) },
            { 3, "开关角落帧率浮层",   "hud",        &g_hotkeys.hudVk,       TwoRadeonNrDefaultHudHotkey(isVk) },
            { 4, "切换浮层精简/详细",  "hud_detail", &g_hotkeys.hudDetailVk, TwoRadeonNrDefaultHudDetailHotkey(isVk) },
            { 5, "开关 XeFG 补帧",     "xefg",       &g_hotkeys.xefgVk,      TwoRadeonNrDefaultXefgHotkey(isVk) },
            { 101, "翻转 第 1 层 NR (ToggleKey)", "layer1", &NrMultiLayer::g_chain.toggleVk[0], 0 },
            { 102, "翻转 第 2 层 NR (ToggleKey)", "layer2", &NrMultiLayer::g_chain.toggleVk[1], 0 },
            { 103, "翻转 第 3 层 NR (ToggleKey)", "layer3", &NrMultiLayer::g_chain.toggleVk[2], 0 },
            { 104, "翻转 第 4 层 NR (ToggleKey)", "layer4", &NrMultiLayer::g_chain.toggleVk[3], 0 },
        };

        if (g_hotkeys.capturingSlot != 0) {
            int vk = 0;
            const int waitingSlot = g_hotkeys.capturingSlot;
            if (g_hotkeys.PollCapture(vk, &NrMenuInputHook::RawGetAsyncKeyState) && vk != VK_ESCAPE) {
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

        const int curLayers = std::clamp(g_nrStackCount.load(std::memory_order_relaxed), 1, kMaxNrStackLayers);
        for (const auto& s : slots) {
            if (s.id == 101 && api->TextDisabled) {
                api->TextDisabled("--- 多层链单层独立热键（运行时临时翻转层开关，不覆盖保存的勾选状态）---");
            }
            if (s.id >= 101 && (s.id - 100) > curLayers) continue;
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
                else g_hotkeys.BeginCapture(s.id, &NrMenuInputHook::RawGetAsyncKeyState);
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
}

static void DrawTwoRadeonNrChainTab(const OptiPluginApi* api, bool amd, bool nv, bool nrActive) {
    auto tip = [&](const char* s) {
        if (s && api->ItemTooltip) api->ItemTooltip(s);
    };

    // Snapshot chain state + live telemetry
    SyncGlobalsToLayer0();
    int count = 1;
    int selected = 0;
    std::array<NrMultiLayer::LayerConfig, kMaxNrStackLayers> layers{};
    std::array<NrMultiLayer::LayerLiveStatus, kMaxNrStackLayers> live{};
    {
        std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
        count = std::clamp(NrMultiLayer::g_chain.count, 1, kMaxNrStackLayers);
        selected = std::clamp(NrMultiLayer::g_chain.selectedLayer, 0, count - 1);
        layers = NrMultiLayer::g_chain.layers;
    }
    {
        std::lock_guard<std::mutex> slk(NrMultiLayer::g_chain.statusMu);
        live = NrMultiLayer::g_chain.live;
    }

    bool chainDirty = false;
    bool layer0Dirty = false;

    static const char* kAmdLayerNetItems[] = {
        "[跟随全局模型]",
        "FP8 标准轻量版 (CC_SMALL_FP8)",
        "Silver 精细完全版 (CC_SILVER_AARDWOLD)",
        "Silver 精细优化版 (CC_SILVER_AARDWOLD_OPTIMIZED)",
        "FP8 轻量优化版 (CC_SMALL_FP8_OPTIMIZED)"
    };
    static const char* kNvLayerNetItems[] = {
        "[跟随全局预设]",
        "预设 A · 旧模型",
        "预设 B · 新模型"
    };
    static const char* kProcShort[] = { "现行", "wilsjo2", "RenoDX" };

    auto netComboIdxFromValue = [&](int netVal) -> int32_t {
        if (nv) {
            if (netVal == 1) return 1;
            if (netVal == 2) return 2;
            return 0;
        }
        netVal = NrMenuFamily(netVal);
        if (netVal >= 0 && netVal <= 3) return netVal + 1;
        return 0;
    };
    auto netValueFromComboIdx = [&](int32_t idx) -> int {
        if (nv) {
            if (idx == 1) return 1;
            if (idx == 2) return 2;
            return -1;
        }
        return (idx >= 1 && idx <= 4) ? (idx - 1) : -1;
    };

    // --- Top section: Upstream-style NR Chain overview table ---
    if (BeginMenuSection(api, "NR 多层链总览 (NR Chain · 1-4 层真实串行)", true)) {
        if (api->TextDisabled) {
            api->TextDisabled("每层独立实例、独立模型与时序历史；勾选可开关该层，点击层按钮在下方编辑该层专属参数。");
        }
        int swapA = -1, swapB = -1, removeIdx = -1;
        for (int i = 0; i < count; ++i) {
            const bool flipped = NrMultiLayer::IsLayerFlipped(i);
            const bool effOn = layers[i].enabled != flipped;

            char cbId[32];
            snprintf(cbId, sizeof(cbId), "##chainEn_%d", i + 1);
            if (api->Checkbox && api->Checkbox(cbId, &layers[i].enabled)) {
                chainDirty = true;
            }
            tip("勾选启用该层；运行时快捷键翻转不会修改此保存勾选。");
            if (api->SameLine) api->SameLine();

            char pickLabel[64];
            if (flipped)
                snprintf(pickLabel, sizeof(pickLabel), "第 %d 层 (%s)##pickL%d", i + 1, effOn ? "热键开" : "热键关", i + 1);
            else
                snprintf(pickLabel, sizeof(pickLabel), "第 %d 层##pickL%d", i + 1, i + 1);
            if (DrawTabButton(api, pickLabel, selected == i)) {
                selected = i;
                chainDirty = true;
            }

            if (api->SameLine) api->SameLine();
            char moveUpId[32], moveDnId[32], rmId[32];
            snprintf(moveUpId, sizeof(moveUpId), "上移##upL%d", i + 1);
            snprintf(moveDnId, sizeof(moveDnId), "下移##dnL%d", i + 1);
            snprintf(rmId, sizeof(rmId), "删除##rmL%d", i + 1);
            if (i > 0 && api->Button && api->Button(moveUpId)) { swapA = i; swapB = i - 1; }
            if (i > 0 && api->SameLine) api->SameLine();
            if (i + 1 < count && api->Button && api->Button(moveDnId)) { swapA = i; swapB = i + 1; }
            if (i + 1 < count && api->SameLine) api->SameLine();
            if (count > 1 && api->Button && api->Button(rmId)) { removeIdx = i; }

            // Per-layer live telemetry line (Item 8)
            if (api->TextDisabled) {
                const auto& st = live[i];
                const char* procStr = kProcShort[std::clamp(int(layers[i].processing.mode), 0, 2)];
                const char* netStr = st.runningNet[0] ? st.runningNet
                    : (layers[i].network < 0 ? "[跟随全局]" : (nv ? kNvLayerNetItems[netComboIdxFromValue(layers[i].network)]
                                                                  : kAmdLayerNetItems[netComboIdxFromValue(layers[i].network)]));
                char infoBuf[256];
                if (!effOn) {
                    snprintf(infoBuf, sizeof(infoBuf), "    状态: 已关闭 | 流程: %s | 模型: %s", procStr, netStr);
                } else if (st.ran) {
                    snprintf(infoBuf, sizeof(infoBuf), "    耗时: %.2f ms | 流程: %s | 趟数: %s | 模型: %s%s",
                             double(st.gpuMs), procStr,
                             layers[i].passesMode == 0u ? "传统多趟" : "快速",
                             netStr, st.produced ? "" : " (预热/等待中)");
                } else {
                    snprintf(infoBuf, sizeof(infoBuf), "    状态: 等待推理 | 流程: %s | 模型: %s", procStr, netStr);
                }
                api->TextDisabled(infoBuf);
            }
        }

        if (swapA >= 0 && swapB >= 0) {
            std::swap(layers[swapA], layers[swapB]);
            const int vkA = NrMultiLayer::g_chain.toggleVk[swapA].load(std::memory_order_relaxed);
            const int vkB = NrMultiLayer::g_chain.toggleVk[swapB].load(std::memory_order_relaxed);
            NrMultiLayer::g_chain.toggleVk[swapA].store(vkB, std::memory_order_relaxed);
            NrMultiLayer::g_chain.toggleVk[swapB].store(vkA, std::memory_order_relaxed);
            const bool flA = NrMultiLayer::g_chain.flipped[swapA].load(std::memory_order_relaxed);
            const bool flB = NrMultiLayer::g_chain.flipped[swapB].load(std::memory_order_relaxed);
            NrMultiLayer::g_chain.flipped[swapA].store(flB, std::memory_order_relaxed);
            NrMultiLayer::g_chain.flipped[swapB].store(flA, std::memory_order_relaxed);
            selected = swapB;
            chainDirty = true;
            if (swapA == 0 || swapB == 0) layer0Dirty = true;
            Log("菜单(多层链): 交换第 %d 层 <-> 第 %d 层", swapA + 1, swapB + 1);
        } else if (removeIdx >= 0 && count > 1) {
            for (int j = removeIdx; j + 1 < count; ++j) {
                layers[j] = layers[j + 1];
                NrMultiLayer::g_chain.toggleVk[j].store(
                    NrMultiLayer::g_chain.toggleVk[j + 1].load(std::memory_order_relaxed), std::memory_order_relaxed);
                NrMultiLayer::g_chain.flipped[j].store(
                    NrMultiLayer::g_chain.flipped[j + 1].load(std::memory_order_relaxed), std::memory_order_relaxed);
            }
            --count;
            selected = std::clamp(selected, 0, count - 1);
            chainDirty = true;
            if (removeIdx == 0) layer0Dirty = true;
            Log("菜单(多层链): 删除第 %d 层，剩余 %d 层", removeIdx + 1, count);
        }

        if (count < kMaxNrStackLayers && api->Button && api->Button("+ 添加一层 NR (Add a layer)")) {
            layers[count].enabled = true;
            layers[count].network = -1;
            layers[count].ctrl = {1.0f, 0u, 0.0f, 1.0f, -1.0f, 0u};
            layers[count].processing.mode = NrProcessing::RenoDx;
            layers[count].passesMode = 0u;
            layers[count].legacyPasses = 1u;
            NrMultiLayer::g_chain.flipped[count].store(false, std::memory_order_relaxed);
            selected = count;
            ++count;
            chainDirty = true;
            Log("菜单(多层链): 添加第 %d 层", count);
        }
        tip("最多支持 4 层真实串行叠层，每层拥有独立模型、参数、时序历史与独立耗时统计。");
    }

    // --- Selected layer detailed editor ---
    auto& L = layers[selected];
    char editHeader[96];
    snprintf(editHeader, sizeof(editHeader), "正在编辑：第 %d 层专属参数（共 %d 层）", selected + 1, count);
    if (BeginMenuSection(api, editHeader, true)) {
        // 1. Per-layer Network Model (Item 1)
        int32_t netIdx = netComboIdxFromValue(L.network);
        char idNet[64];
        snprintf(idNet, sizeof(idNet), "本层神经网络模型##netL%d", selected + 1);
        if (nv) {
            if (api->Combo && api->Combo(idNet, &netIdx, kNvLayerNetItems, 3, nullptr)) {
                L.network = netValueFromComboIdx(netIdx);
                chainDirty = true;
            }
            tip("N 卡后端可为每一层单独选 Model A / Model B，或跟随「模型与显存」页的全局预设。");
        } else {
            TwoRadeonNrStatus status{};
            if (NrMenuStatus(status)) {
                const auto models = NrMenuModels(status, true);
                const auto combo = [api](const char* label, int& value, const char* const* items, int count) {
                    return api->Combo && api->Combo(label, &value, items, count, nullptr);
                };
                int network = -1;
                if (models.select(combo, idNet, NrMenuFamily(L.network), network)) {
                    L.network = network;
                    chainDirty = true;
                }
            } else if (api->TextDisabled) {
                api->TextDisabled("等待核心返回可用模型，暂不能切换本层模型。");
            }
            tip("对应上游 [LayerN] Network：可为本层单独指定模型（底层多模型显存缓存自动并存，不互相顶掉）。");
        }

        // 2. Style & AutoMask controls (Item 3)
        if (selected == 0) {
            bool ctrlOn = g_nrCtrlOn;
            if (api->Checkbox && api->Checkbox("启用网络参数控制 (第 1 层)", &ctrlOn)) {
                g_nrCtrlOn = ctrlOn;
                layer0Dirty = true;
            }
        }
        static const char* kStyleItems[] = { "0 默认风格", "1 自然风格", "2 电影风格" };
        char idInt[32], idSty[32], idTone[32], idStr[32], idSkin[32], idMask[32];
        snprintf(idInt, sizeof(idInt), "NR 网络强度##intL%d", selected + 1);
        snprintf(idSty, sizeof(idSty), "风格预设##styL%d", selected + 1);
        snprintf(idTone, sizeof(idTone), "局部影调##toneL%d", selected + 1);
        snprintf(idStr, sizeof(idStr), "局部结构##strL%d", selected + 1);
        snprintf(idSkin, sizeof(idSkin), "皮肤结构##skinL%d", selected + 1);
        snprintf(idMask, sizeof(idMask), "自动人物与皮肤掩码 (AutoMask)##maskL%d", selected + 1);
        bool ctrlChanged = false;
        if (api->SliderFloat) {
            if (api->SliderFloat(idInt, &L.ctrl.intensity, 0.0f, 2.0f, "%.2f")) ctrlChanged = true;
            tip("0.00 = 无增强，1.00 = 默认，2.00 = 双倍强度");
        }
        int32_t sty = std::clamp(int32_t(L.ctrl.style), 0, 2);
        if (api->Combo && api->Combo(idSty, &sty, kStyleItems, 3, nullptr)) { L.ctrl.style = unsigned(sty); ctrlChanged = true; }
        if (api->SliderFloat) {
            if (api->SliderFloat(idTone, &L.ctrl.localTone, 0.0f, 2.0f, "%.2f")) ctrlChanged = true;
            if (api->SliderFloat(idStr, &L.ctrl.localStruct, 0.0f, 2.0f, "%.2f")) ctrlChanged = true;
            if (api->SliderFloat(idSkin, &L.ctrl.skinStruct, -1.0f, 1.0f, "%.2f")) ctrlChanged = true;
        }
        bool am = L.ctrl.useAutoMask != 0u;
        if (api->Checkbox && api->Checkbox(idMask, &am)) { L.ctrl.useAutoMask = am ? 1u : 0u; ctrlChanged = true; }
        if (ctrlChanged) {
            chainDirty = true;
            if (selected == 0) layer0Dirty = true;
        }

        // 3. Per-layer Temporal Controls (Item 4)
        if (amd) {
            char tmpSec[48];
            snprintf(tmpSec, sizeof(tmpSec), "本层时序历史参数 (Temporal)##tmpL%d", selected + 1);
            if (BeginMenuSection(api, tmpSec, false)) {
                char idPre[32], idPost[32], idNoise[32];
                snprintf(idPre, sizeof(idPre), "前置历史 (PreHistory)##preL%d", selected + 1);
                snprintf(idPost, sizeof(idPost), "后置历史权重 (PostHistory)##postL%d", selected + 1);
                snprintf(idNoise, sizeof(idNoise), "每帧新噪点 (NewNoise)##noiseL%d", selected + 1);
                bool tCh = false;
                if (api->Checkbox && api->Checkbox(idPre, &L.preHistory)) tCh = true;
                if (api->SliderFloat && api->SliderFloat(idPost, &L.postHistory, 0.0f, 1.0f, "%.2f")) tCh = true;
                if (api->Checkbox && api->Checkbox(idNoise, &L.newNoise)) tCh = true;
                if (tCh) { chainDirty = true; if (selected == 0) layer0Dirty = true; }
            }
        }

        // 4. Per-layer Passes: Legacy (real multi-pass 1..4 / 1..30) vs Fast (Item 5)
        char passSec[64];
        snprintf(passSec, sizeof(passSec), "本层内部多趟叠层 (Passes · 传统 / 快速)##passL%d", selected + 1);
        if (BeginMenuSection(api, passSec, false)) {
            static const char* kPassesModeItems[] = {
                "传统真实多趟 (Legacy Passes · 同实例内连跑多遍)",
                "快速多遍近似 (Fast Passes · 单遍强化/交错)"
            };
            char idPm[32];
            snprintf(idPm, sizeof(idPm), "多趟模式##pmL%d", selected + 1);
            int32_t pm = (L.passesMode == 0u) ? 0 : 1;
            if (api->Combo && api->Combo(idPm, &pm, kPassesModeItems, 2, nullptr)) {
                L.passesMode = unsigned(pm);
                chainDirty = true;
                if (selected == 0) layer0Dirty = true;
            }
            if (L.passesMode == 0u) {
                if (api->TextDisabled)
                    api->TextDisabled(nv ? "N 卡原生按趟独占独立实例槽位乒乓串行（支持 1-4 趟，解锁至 30 趟；开销随趟数线性增长）。"
                                         : "AMD 需本层处理方式为 RenoDX 或 wilsjo2（真实调用网络多次；性能开销按趟数线性增长）。");
                char idUnl[40], idCnt[40];
                snprintf(idUnl, sizeof(idUnl), "解锁上限至 30 趟 (UnlockPasses)##unlL%d", selected + 1);
                snprintf(idCnt, sizeof(idCnt), "单层真实趟数 (NRPasses)##cntL%d", selected + 1);
                if (api->Checkbox && api->Checkbox(idUnl, &L.unlockPasses)) {
                    if (!L.unlockPasses && L.legacyPasses > 4u) L.legacyPasses = 4u;
                    chainDirty = true;
                }
                int32_t lp = int32_t(std::clamp(L.legacyPasses, 1u, L.unlockPasses ? 30u : 4u));
                if (api->SliderInt && api->SliderInt(idCnt, &lp, 1, L.unlockPasses ? 30 : 4, "%d 趟")) {
                    L.legacyPasses = unsigned(lp);
                    chainDirty = true;
                }
                const int subCount = std::min(int(L.legacyPasses), 4);
                for (int pk = 1; pk < subCount; ++pk) {
                    char idFol[48];
                    snprintf(idFol, sizeof(idFol), "第 %d 趟跟随第 1 趟参数 (Same as pass 1)##folL%dP%d",
                             pk + 1, selected + 1, pk + 1);
                    if (api->Checkbox && api->Checkbox(idFol, &L.passFollow[pk - 1])) chainDirty = true;
                    if (!L.passFollow[pk - 1]) {
                        auto& pc = L.passCtrl[pk - 1];
                        char pI[32], pS[32], pT[32], pSt[32], pSk[32], pM[32];
                        snprintf(pI, sizeof(pI), "  第%d趟 强度##pI%d_%d", pk + 1, selected + 1, pk + 1);
                        snprintf(pS, sizeof(pS), "  第%d趟 风格##pS%d_%d", pk + 1, selected + 1, pk + 1);
                        snprintf(pT, sizeof(pT), "  第%d趟 局部影调##pT%d_%d", pk + 1, selected + 1, pk + 1);
                        snprintf(pSt, sizeof(pSt), "  第%d趟 局部结构##pSt%d_%d", pk + 1, selected + 1, pk + 1);
                        snprintf(pSk, sizeof(pSk), "  第%d趟 皮肤结构##pSk%d_%d", pk + 1, selected + 1, pk + 1);
                        snprintf(pM, sizeof(pM), "  第%d趟 自动掩码##pM%d_%d", pk + 1, selected + 1, pk + 1);
                        if (api->SliderFloat) {
                            if (api->SliderFloat(pI, &pc.intensity, 0.0f, 2.0f, "%.2f")) chainDirty = true;
                            int32_t ps = std::clamp(int32_t(pc.style), 0, 2);
                            if (api->Combo && api->Combo(pS, &ps, kStyleItems, 3, nullptr)) { pc.style = unsigned(ps); chainDirty = true; }
                            if (api->SliderFloat(pT, &pc.localTone, 0.0f, 2.0f, "%.2f")) chainDirty = true;
                            if (api->SliderFloat(pSt, &pc.localStruct, 0.0f, 2.0f, "%.2f")) chainDirty = true;
                            if (api->SliderFloat(pSk, &pc.skinStruct, -1.0f, 1.0f, "%.2f")) chainDirty = true;
                            bool pm2 = pc.useAutoMask != 0u;
                            if (api->Checkbox && api->Checkbox(pM, &pm2)) { pc.useAutoMask = pm2 ? 1u : 0u; chainDirty = true; }
                        }
                    }
                }
            } else {
                // Fast passes controls for this layer
                char idFOn[36], idFM[36];
                snprintf(idFOn, sizeof(idFOn), "启用本层快速叠层##fOnL%d", selected + 1);
                snprintf(idFM, sizeof(idFM), "快速叠层方法##fML%d", selected + 1);
                bool fCh = false;
                if (api->Checkbox && api->Checkbox(idFOn, &L.fastEnabled)) fCh = true;
                if (L.fastEnabled) {
                    static const char* kFastItems[] = {
                        "0 时间交错积累 (Interleaved)",
                        "1 零延迟空间外推 (Extrapolation)",
                        "2 低频导向反馈 (Feedback)",
                        "3 混合模式 (Feedback + Extrapolation)",
                        "4 编辑倍率直调 (Edit strength)"
                    };
                    int32_t fm = std::clamp(L.fastMethod, 0, 4);
                    if (api->Combo && api->Combo(idFM, &fm, kFastItems, 5, nullptr)) { L.fastMethod = fm; fCh = true; }
                    if (L.fastMethod == 0) {
                        char idIl[32], idPr[32], idDd[32];
                        snprintf(idIl, sizeof(idIl), "交错槽位数##ilL%d", selected + 1);
                        snprintf(idPr, sizeof(idPr), "交错预设##ipL%d", selected + 1);
                        snprintf(idDd, sizeof(idDd), "深度遮挡检查##ddL%d", selected + 1);
                        int32_t il = std::clamp(L.fastIlPasses, 2, 8);
                        if (api->SliderInt && api->SliderInt(idIl, &il, 2, 8, "%d")) { L.fastIlPasses = il; fCh = true; }
                        const char* ilPresets[] = {"预设 1 (标准)", "预设 2 (低频稳定)"};
                        int32_t pr = std::clamp(L.fastIlPreset - 1, 0, 1);
                        if (api->Combo && api->Combo(idPr, &pr, ilPresets, 2, nullptr)) { L.fastIlPreset = pr + 1; fCh = true; }
                        if (api->Checkbox && api->Checkbox(idDd, &L.fastIlDepthDisocclusion)) fCh = true;
                    } else if (L.fastMethod == 4) {
                        char idEs[32];
                        snprintf(idEs, sizeof(idEs), "编辑倍率##esL%d", selected + 1);
                        if (api->SliderFloat && api->SliderFloat(idEs, &L.fastEditStrength, 0.0f, 4.0f, "%.2fx")) fCh = true;
                    } else {
                        const int ti = L.fastMethod - 1;
                        char idFp[32], idFh[32], idFf[32];
                        snprintf(idFp, sizeof(idFp), "等效遍数##fpL%d", selected + 1);
                        snprintf(idFh, sizeof(idFh), "光晕抑制##fhL%d", selected + 1);
                        snprintf(idFf, sizeof(idFf), "高频保护##ffL%d", selected + 1);
                        if (api->SliderFloat && api->SliderFloat(idFp, &L.fastPasses[ti], 0.5f, 8.0f, "%.1f")) fCh = true;
                        if (api->Checkbox && api->Checkbox(idFh, &L.fastHaloLimit[ti])) fCh = true;
                        if (api->SameLine) api->SameLine();
                        if (api->SliderFloat && api->SliderFloat(idFf, &L.fastFine[ti], 0.0f, 3.0f, "%.2f")) fCh = true;
                    }
                }
                if (fCh) { chainDirty = true; if (selected == 0) layer0Dirty = true; }
            }
        }

        // 5. Per-layer Processing & Look (Item 4)
        if (amd) {
            char procSec[64];
            snprintf(procSec, sizeof(procSec), "本层处理方式与外观 (Processing / Look)##pSecL%d", selected + 1);
            if (BeginMenuSection(api, procSec, false)) {
                if (DrawLayerProcessingEditor(api, L.processing, selected, nrActive)) {
                    chainDirty = true;
                    if (selected == 0) layer0Dirty = true;
                }
            }
        }
    }

    if (chainDirty) {
        {
            std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
            NrMultiLayer::g_chain.count = count;
            NrMultiLayer::g_chain.selectedLayer = selected;
            NrMultiLayer::g_chain.layers = layers;
        }
        g_nrStackCount.store(count, std::memory_order_relaxed);
        if (layer0Dirty) SyncLayer0ToGlobals();
    }
}

static void DrawTwoRadeonNrInspectTab(const OptiPluginApi* api, bool amd) {
    auto tip = [&](const char* s) {
        if (s && api->ItemTooltip) api->ItemTooltip(s);
    };

    NrMultiLayer::InspectConfig ic{};
    int count = 1;
    {
        std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
        ic = NrMultiLayer::g_chain.inspect;
        count = std::clamp(NrMultiLayer::g_chain.count, 1, kMaxNrStackLayers);
    }
    bool dirty = false;

    if (BeginMenuSection(api, "画面对比与单层检查 (上游 [Inspect] 移植)", true)) {
        const char* targetItems[5] = {
            "0 最终成品（整条多层链前后对比）",
            "1 仅检查第 1 层",
            "2 仅检查第 2 层",
            "3 仅检查第 3 层",
            "4 仅检查第 4 层"
        };
        int32_t layerChoice = std::clamp(ic.layer, 0, count);
        if (api->Combo && api->Combo("检查目标层 (Layer)", &layerChoice, targetItems, count + 1, nullptr)) {
            ic.layer = layerChoice;
            dirty = true;
        }
        tip("选择对比/冻结/调试视图作用在整条链的最终画面，还是单独隔离检查某一个图层。");

        const char* compareItems[] = {
            "关闭 (Off)",
            "左右并排对比 (Side by side)",
            "滑动拉帘对比 (Wipe)"
        };
        int32_t cmp = int32_t(std::min(ic.compare, 2u));
        if (api->Combo && api->Combo("分屏对比模式 (Compare)", &cmp, compareItems, 3, nullptr)) {
            ic.compare = unsigned(cmp);
            dirty = true;
        }
        if (ic.compare == 2u && api->SliderFloat) {
            if (api->SliderFloat("拉帘分割位置 (Split)", &ic.split, 0.0f, 1.0f, "%.2f")) dirty = true;
        }
        if (ic.compare == 1u && api->SliderFloat) {
            if (api->SliderFloat("并排画面缩放 (Zoom)", &ic.zoom, 1.0f, 2.0f, "%.2fx")) dirty = true;
            tip("1.0x 完整显示整帧（上下留黑边），2.0x 撑满半屏（裁切左右边缘）。");
        }
        if (ic.compare != 0u && api->Checkbox) {
            if (api->Checkbox("左右互换 (Swap · 左侧显示 NR 开)", &ic.swap)) dirty = true;
        }

        if (api->Checkbox) {
            if (api->Checkbox("应用模型输出到画面 (ApplyModel)", &ic.applyModel)) dirty = true;
            tip("取消勾选后，神经网络仍然照常推理计算（便于准确测试帧率/耗时），但最终输出还原为未处理前的原画。");
            if (api->Checkbox("冻结输入帧 (HoldFrame · 不保存)", &ic.hold)) dirty = true;
            tip("锁定目标层当前的输入画面，方便静止对比调节各层画风/模型参数的效果；取消勾选后自动重置历史并恢复实时画面。");
        }

        if (amd) {
            const char* dbgItems[] = {
                "关闭 (Off)",
                "1 网络输入代理图 (Network input)",
                "2 网络原始输出图 (Network answer)",
                "3 修改差异放大 ×20 (Delta x20)"
            };
            int32_t dv = int32_t(std::min(ic.debugView, 3u));
            if (api->Combo && api->Combo("核心调试视图 (DebugView)", &dv, dbgItems, 4, nullptr)) {
                ic.debugView = unsigned(dv);
                dirty = true;
            }
            tip("由 dlssnr_core.dll 的 RenoDX / wilsjo2 核心直接输出调试图（需目标层采用 RenoDX 或 wilsjo2 处理方式）。");

            if (api->Checkbox && api->Checkbox("显示 wilsjo2 肤色遮罩 (SkinMask)", &ic.skinMask)) dirty = true;
            tip("目标层使用 wilsjo2 处理方式且开启肤色保护时，直观显示肤色权重遮罩。");
        }

        if (ic.active() && api->Button && api->Button("一键重置全部检查工具")) {
            ic = NrMultiLayer::InspectConfig{};
            dirty = true;
        }
    }

    if (dirty) {
        std::lock_guard<std::mutex> lk(NrMultiLayer::g_chain.mu);
        NrMultiLayer::g_chain.inspect = ic;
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
        SyncGlobalsToLayer0();
    };

    const bool nv = NrBackend::nvidia();
    const bool amd = NrBackend::current() == NrBackend::Choice::Amd || NrBackend::current() == NrBackend::Choice::LegacyAmd;
    const bool nrActive = ioNrOn ? (*ioNrOn != 0) : g_nrOn;

    // --- Top navigation tab bar (6 clean tabs across DX12 / RE9 / Vulkan) ---
    static int s_activeTab = 0;
    const char* tabNames[] = {
        "总览与补帧##tab0",
        "模型与显存##tab1",
        "多层链与参数##tab2",
        "对比与检查##tab3",
        "HDR 与快捷键##tab4",
        "相机滤镜##tab5"
    };
    for (int t = 0; t < 6; ++t) {
        if (t > 0 && api->SameLine) api->SameLine();
        if (DrawTabButton(api, tabNames[t], s_activeTab == t)) s_activeTab = t;
    }

    // Quick save/revert bar always visible at top
    if (api->Button && api->Button("保存设置 (saved.ini)")) {
        auto snapshot = CaptureParams();
        if (nv && (nrActive || NrNvModel::busy.load())) snapshot.nvModelPreset = NrNvModel::forSave();
        SaveParamsToFile(snapshot);
    }
    tip("将当前全部参数（含多层链、模型、快捷键、对比设置）写入 xess_proxy.saved.ini。");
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
    if (api->Button && api->Button("恢复默认")) {
        ApplyParams(FactoryParams());
        if (ioNrOn) *ioNrOn = g_nrOn ? 1 : 0;
        syncNgxControls();
        Log("菜单: 已恢复默认设置（出厂值；存档保留）");
    }

    // =========================================================================
    // TAB 0: 总览与补帧
    // =========================================================================
    if (s_activeTab == 0) {
        if (BeginMenuSection(api, "运行状态 (2RadeonNR)", true)) {
            if (api->Text) {
                std::string render, worker, why;
                {
                    std::lock_guard guard(g_wiringLock);
                    render = g_renderLabel; worker = g_workerLabel; why = g_pickError;
                }
                if (!render.empty()) api->Text(("渲染卡  " + render).c_str());
                if (!worker.empty()) api->Text(("NR 副卡  " + worker).c_str());
                if (!why.empty()) api->Text(("选卡失败  " + why).c_str());
                const char* backend = nv ? "NVIDIA" : amd ? "AMD" :
                    NrBackend::requested() == NrBackend::Choice::Auto ? "等待选卡" : "配置无效";
                api->Text((std::string(NrBackend::requested() == NrBackend::Choice::Auto ? "后端（自动）  " : "后端  ") + backend).c_str());
            }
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
            const LONG failure = nrStartupError;
            if (failure || g_hardFail) {
                if (ioNrOn) *ioNrOn = 0;
                const char* reason = failure == 1 ? (NrBackend::requested() == NrBackend::Choice::Auto ? "没有匹配的独立副卡，请检查显卡绑定" : NrBackend::nvidia() ? "找不到可用的 NVIDIA 副卡，请检查 Backend" : "找不到可用的 AMD 副卡，请检查 Backend") :
                    failure == 2 ? "副卡队列或 NR 后端加载失败，检查运行库和 ngx_backend.log" :
                    failure == 3 ? "初始化失败，检查 xess_proxy.log" :
                    failure == 4 ? "NVIDIA 模型创建或推理失败，检查 ngx_backend.log" : "运行中断，检查 xess_proxy.log";
                if (api->TextColored) api->TextColored(1.f, 0.45f, 0.25f, 1.f, (std::string("NR 已关闭 | ") + reason + " | 请重启游戏").c_str());
                else if (api->TextDisabled) api->TextDisabled(reason);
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

            bool keepOverlay = g_keepBOverlayUnfocused.load(std::memory_order_relaxed);
            if (api->Checkbox && api->Checkbox("失焦时保留覆盖层", &keepOverlay)) {
                g_keepBOverlayUnfocused.store(keepOverlay, std::memory_order_relaxed);
                BformPresentRetarget();
            }
            tip("开启后，切到其他窗口时继续保留独立覆盖层显示（自动退让到游戏窗口正上方，不遮挡前台窗口）；游戏最小化时自动隐藏。");

            bool diagOn = (g_diagLogOn != 0);
            if (api->Checkbox && api->Checkbox("启用主诊断日志（默认开启 · 上限 100MB）", &diagOn)) {
                SetDiagLogEnabled(diagOn, true, "菜单开关");
            }
            tip("此开关控制 xess_proxy.log、ngx_backend.log 的诊断写入及 2radeonnr_perf.csv 遥测；仅 xess_proxy.log 严守 100MB，遥测另有独立 100MB 上限，ngx_backend.log 的体积由后端自行管理。");
        }

        if (BeginMenuSection(api, "游戏 HUD 保护（HUD FIX · 防文字涂抹与插帧撕裂）", false)) {
            static const char* kHudProtectModes[] = {
                "关闭 (Off · 单图零额外带宽)",
                "仅启用启发式捕获",
                "原生HUDless通道"
            };
            const int32_t hudMode = std::clamp(g_hudProtectMode.load(std::memory_order_relaxed), 0, 2);
            int32_t comboIdx = (hudMode == 2) ? 1 : (hudMode == 1 ? 2 : 0);
            if (api->Combo && api->Combo("HUD 保护模式", &comboIdx, kHudProtectModes, 3, nullptr)) {
                const int newMode = (comboIdx == 1) ? 2 : (comboIdx == 2 ? 1 : 0);
                SetHudProtectModeFromMenu(newMode);
            }
            tip("开启后主卡额外单向传输无游戏 HUD 底图，副卡仅对纯场景跑 NR 后经 hudfix.comp 残差还原锐利 UI，并同步供 XeFG 插帧保护文字。切换到“原生HUDless通道”会自动将 OptiScaler.ini 的 FGInput 设为 dlssg，切回其他选项会自动还原为 nofg。");

            const int32_t curHudMode = std::clamp(g_hudProtectMode.load(std::memory_order_relaxed), 0, 2);
            if (curHudMode == 2) {
                if (api->TextDisabled) api->TextDisabled("说明：无需重启游戏");
            } else if (curHudMode == 1) {
                const char* nativeNote = "说明：仅支持 DLSSg Via Streamline 的游戏可用，\n启用该选项后需至少重启一次游戏，\n并使游戏自带的 DLSS 帧生成处于工作状态";
                if (ImGui::GetCurrentContext() != nullptr) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.35f, 1.0f), "%s",
                        "说明：仅支持 DLSSg Via Streamline 的游戏可用，启用该选项后需至少重启一次游戏，并使游戏自带的 DLSS 帧生成处于工作状态");
                    ImGui::PopTextWrapPos();
                } else if (api->TextColored) {
                    api->TextColored(1.0f, 0.82f, 0.35f, 1.0f, nativeNote);
                } else if (api->Text) {
                    api->Text(nativeNote);
                }
            }

            bool syncErr = false;
            const std::string syncNotice = GetHudOptiSyncNotice(&syncErr);
            if (!syncNotice.empty()) {
                const float r = syncErr ? 1.0f : 0.45f;
                const float g = syncErr ? 0.45f : 0.88f;
                const float b = syncErr ? 0.30f : 0.65f;
                if (ImGui::GetCurrentContext() != nullptr) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(ImVec4(r, g, b, 1.0f), "%s", syncNotice.c_str());
                    ImGui::PopTextWrapPos();
                } else if (api->TextColored) {
                    api->TextColored(r, g, b, 1.0f, syncNotice.c_str());
                } else if (api->Text) {
                    api->Text(syncNotice.c_str());
                }
            }

            bool showMask = g_hudProtectShowMask.load(std::memory_order_relaxed);
            if (api->Checkbox && api->Checkbox("显示 HUD 掩码调试视图 (ShowMask)", &showMask)) {
                g_hudProtectShowMask.store(showMask, std::memory_order_relaxed);
            }
            tip("白色区域为识别出的游戏 HUD/文字（原样保留），黑色区域为执行 NR 的 3D 场景。");

            float epsilon = g_hudProtectEpsilon.load(std::memory_order_relaxed);
            if (api->SliderFloat && api->SliderFloat("HUD 颜色差异阈值", &epsilon, 0.0f, 0.300f, "%.3f")) {
                g_hudProtectEpsilon.store(std::clamp(epsilon, 0.0f, 0.300f), std::memory_order_relaxed);
            }
            tip("默认 0.008。仅影响颜色差分，独立透明度掩码不受影响。调高可缩小保护范围，过高可能漏掉文字和半透明界面。");
            if (api->Button && api->Button("恢复颜色差异阈值 (0.008)")) {
                g_hudProtectEpsilon.store(0.008f, std::memory_order_relaxed);
            }

            float limitPct = g_hudProtectLimitPct.load(std::memory_order_relaxed);
            if (api->SliderFloat && api->SliderFloat("全屏菜单保护阈值 (HudLimit %)", &limitPct, 5.0f, 60.0f, "%.0f%%")) {
                g_hudProtectLimitPct.store(std::clamp(limitPct, 5.0f, 60.0f), std::memory_order_relaxed);
            }
            tip("当差异像素占比超过此阈值（如打开全屏暂停菜单/地图）时自动安全回退原图，防止菜单消失。");

            if (api->TextDisabled) {
                static const char* kHudSrcNames[] = {
                    "关闭 (Off)", "原生无界面资源 (Native)", "启发式捕获 (Captured)",
                    "链式捕获 (Chain)", "已回退单图 (Fallback)", "同帧配对 (Paired)"
                };
                const int srcIdx = std::clamp(g_hudProtectSource.load(std::memory_order_relaxed), 0, 5);
                char hudBuf[128];
                snprintf(hudBuf, sizeof(hudBuf), "当前状态: %s", kHudSrcNames[srcIdx]);
                api->TextDisabled(hudBuf);
            }
        }

        if (BeginMenuSection(api, "XeFG 帧生成（官方完整交换链 · 2x-6x）", true)) {
            Timing::TabDrawn();
            bool nrBypass = g_nrBypass.load(std::memory_order_relaxed);
            if (api->Checkbox && api->Checkbox("NR 环节直通（跳过网络计算，可开 XeFG）", &nrBypass)) {
                g_nrBypass.store(nrBypass, std::memory_order_relaxed);
                Log("菜单(NR): NR 环节直通 -> %s", nrBypass ? "开" : "关");
            }
            tip("开启后副卡不再执行神经渲染网络推理（零 NR 性能开销），直接将原画与运动矢量/深度交给 XeFG 帧生成；关闭后平滑恢复 NR。");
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
            tip("在副卡 NR 合成后由官方 libxess_fg.dll + libxell.dll 托管交换链并唤醒官方发牌器生成 2x-6x 中间帧；scRGB FP16 自动保持 1x 直出。");

            if (api->TextDisabled) {
                char xefgBuf[256];
                BformXeFgStatusText(xefgBuf, sizeof(xefgBuf));
                api->TextDisabled(xefgBuf);
            }

            static const char* kFpsCapLabels[] = {
                "关闭 (Off)",
                "自动锁帧 (按喂帧连续性)",
                "手动固定 (Manual)"
            };
            int32_t capMode = std::clamp(g_xefgFpsCapMode.load(std::memory_order_relaxed), 0, 2);
            if (api->Combo && api->Combo("原帧锁帧 (XeFG FPS cap)", &capMode, kFpsCapLabels, 3, nullptr)) {
                g_xefgFpsCapMode.store(capMode, std::memory_order_relaxed);
                g_gameFpsLimiter.Reset();
                Log("菜单(XeFG): FpsCapMode -> %d", capMode);
            }
            tip("自动锁帧只检测喂给 XeFG 的真帧是否连续：发现真掉帧才降一档，长时间连续后轻微上抬试探（任意一张显卡占用 >= 99% 时自动跳过上抬），过滤切屏/开关菜单等假不连续。");
            if (capMode == 1 && api->Text) {
                const double autoFps = g_gameFpsLimiter.AutoTargetFps();
                const double autoMs  = g_gameFpsLimiter.AutoTargetMs();
                uint32_t drops = 0, probes = 0;
                bool inProbe = false;
                g_gameFpsLimiter.GetDiag(drops, probes, inProbe);
                char autoBuf[160];
                if (autoFps > 1.0) {
                    snprintf(autoBuf, sizeof(autoBuf), "  自动锁帧当前目标: %.0f FPS (%.1f ms)%s [降档:%u 试探上抬:%u]",
                             autoFps, autoMs, inProbe ? " · 试探上抬中" : "", drops, probes);
                } else {
                    snprintf(autoBuf, sizeof(autoBuf), "  自动锁帧当前状态: 喂帧连续，暂无需限速 [降档:%u]", drops);
                }
                api->Text(autoBuf);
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

            {
                const bool noAmd = !amd || (Plugin::amdIntrinsics == Plugin::Xmx::Unsupported);
                const bool noLinAlg = (Plugin::linAlg == Plugin::Xmx::Unsupported);
                const char* wmItems[] = {
                    "关闭 (XeFG 原版着色器)",
                    amd ? "自动 (矩阵 / 点积)" : "自动 (矩阵 / 点积 / 原版)",
                    "AMD 驱动扩展 (RDNA4/3 int8 WMMA)",
                    "LinAlg (SM 6.10 矩阵)"
                };
                const bool wmDisabled[] = { false, false, noAmd, noLinAlg };
                const auto curWm = Plugin::ForApi(Plugin::options.waveMatrices.load(std::memory_order_relaxed), false);
                int32_t wmIdx = std::clamp((int32_t)curWm, 0, 3);
                if (api->Combo && api->Combo("波矩阵加速 (Wave matrices)", &wmIdx, wmItems, 4, wmDisabled)) {
                    Plugin::options.waveMatrices.store((Plugin::WaveMatrices)wmIdx, std::memory_order_relaxed);
                    Log("菜单(XeFG): WaveMatrices -> %d", wmIdx);
                }
                tip(amd ? "自动选择波矩阵或整数点积，切换路径时重建插帧上下文。"
                        : "自动模式优先使用通过自检的 16×32×8 矩阵，其次为整数点积，均不可用时使用原版。");

                bool netPort = Plugin::options.networkPort.load(std::memory_order_relaxed);
                if (api->Checkbox && api->Checkbox("网络核心移植 (Network port)", &netPort)) {
                    Plugin::options.networkPort.store(netPort, std::memory_order_relaxed);
                    Log("菜单(XeFG): NetworkPort -> %d", (int)netPort);
                }
                tip(amd ? "使用加速内核处理光流和融合网络。"
                        : "可在插帧运行中切换。关闭后使用官方网络，保留插帧调度和计时。");

                if (amd) {
                    bool nativeAco = Plugin::options.nativeAco.load(std::memory_order_relaxed);
                    if (api->Checkbox && api->Checkbox("V13 ACO 仅网络加速 (9070 XT / 7900 XT，默认关闭)", &nativeAco)) {
                        Plugin::options.nativeAco.store(nativeAco, std::memory_order_relaxed);
                        Log("菜单(XeFG): NativeAco -> %d", (int)nativeAco);
                    }
                    tip("仅替换光流与融合网络计算内核（保留官方交换链、界面保护与最终混合）；按真实副卡架构严格匹配机器码，失败自动回退原路径。");
                }
            }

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
            if (api->TextDisabled && hudOn)
                api->TextDisabled("NR GPU 为副卡推理耗时，预热 8 帧后统计最近 120 个有效样本。详细模式显示分位数（毫秒）。");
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
    }

    // =========================================================================
    // TAB 1: 模型与显存
    // =========================================================================
    else if (s_activeTab == 1) {
        if (amd && g_backendNgx && BeginMenuSection(api, "全局网络模型与显存", true)) {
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

        if (nv && BeginMenuSection(api, "NVIDIA 全局网络模型（实验）", true)) {
            const char* choices[] = {"默认（沿用原行为）", "预设 A · 旧模型", "预设 B · 新模型"};
            const int capability = NrNvModel::supported.load();
            const int requested = NrNvModel::wanted();
            const int applied = NrNvModel::applied.load();
            static int lastRequest = -1;
            static int32_t selection = 0;
            if (lastRequest != requested) { selection = requested; lastRequest = requested; }
            if (capability == 1) {
                if (api->Combo) api->Combo("全局模型预设", &selection, choices, 3, nullptr);
                if (api->Button && api->Button("应用模型")) NrNvModel::request(selection);
                if (api->TextDisabled) api->TextDisabled("切换时可能短暂停顿。各层也可以在「多层链与参数」页独立指定预设。");
            } else if (api->TextDisabled) {
                api->TextDisabled(capability < 0 ? "等待 NVIDIA 运行库初始化" : "未识别双模型资源，仅使用默认预设");
            }
            if (api->Text) {
                const int wanted = NrNvModel::wanted();
                const std::string status = std::string("已应用预设  ") + (applied >= 0 ? choices[applied] : "尚未确认");
                api->Text(status.c_str());
                if (NrNvModel::busy.load() || wanted != applied)
                    api->Text((std::string(nrActive ? "等待推理确认  " : "启用 NR 后应用  ") + choices[wanted]).c_str());
                if (NrNvModel::failed.load() >= 0)
                    api->Text("上次预设请求未成功，请检查 ngx_backend.log 和 xess_proxy.log。");
            }
        }

        if (nv && BeginMenuSection(api, "F5 N 卡推理引擎热切换（实验）", true)) {
            static NvidiaNR::F5Engine::StatusSnapshot s_f5Snap{};
            static ULONGLONG s_f5LastPoll = 0;
            static bool s_f5InitializedUi = false;
            static int32_t s_f5PackSel = 0;
            static int32_t s_f5WeightSel = 0;
            static bool s_f5SelectionSynced = false;

            const ULONGLONG nowTick = GetTickCount64();
            const ULONGLONG pollInterval = s_f5Snap.switching ? 120ULL : 600ULL;
            if (!s_f5InitializedUi || (nowTick - s_f5LastPoll) >= pollInterval) {
                s_f5Snap = NgxF5GetStatus();
                s_f5LastPoll = nowTick;
                s_f5InitializedUi = true;
                if (!s_f5SelectionSynced) {
                    s_f5PackSel = 0;
                    s_f5WeightSel = 0;
                    if (s_f5Snap.enabled) {
                        for (size_t i = 0; i < s_f5Snap.packs.size(); ++i) {
                            const auto& pk = s_f5Snap.packs[i];
                            if (_stricmp(pk.kindName.c_str(), s_f5Snap.kindName.c_str()) == 0) {
                                s_f5PackSel = static_cast<int32_t>(i + 1);
                                for (size_t wi = 0; wi < pk.weights.size(); ++wi) {
                                    if (pk.weights[wi].second == s_f5Snap.weights) {
                                        s_f5WeightSel = static_cast<int32_t>(wi);
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                    }
                    s_f5SelectionSynced = true;
                }
            }

            std::vector<std::string> packLabels;
            packLabels.reserve(s_f5Snap.packs.size() + 1);
            packLabels.push_back("默认 NGX 转发（兼容稳定）");
            for (const auto& pk : s_f5Snap.packs) {
                std::string lbl = pk.label;
                if (!pk.gpuRefusal.empty()) lbl += " [当前显卡不支持]";
                packLabels.push_back(std::move(lbl));
            }
            std::vector<const char*> packPtrs;
            packPtrs.reserve(packLabels.size());
            for (const auto& s : packLabels) packPtrs.push_back(s.c_str());

            if (s_f5PackSel < 0 || s_f5PackSel >= static_cast<int32_t>(packPtrs.size())) {
                s_f5PackSel = 0;
                s_f5WeightSel = 0;
            }
            if (api->Combo && api->Combo("引擎路由##f5_engine_route", &s_f5PackSel, packPtrs.data(),
                                         static_cast<int>(packPtrs.size()), nullptr)) {
                s_f5WeightSel = 0;
            }

            if (s_f5PackSel > 0) {
                const auto& pk = s_f5Snap.packs[static_cast<size_t>(s_f5PackSel - 1)];
                std::vector<const char*> weightPtrs;
                weightPtrs.reserve(pk.weights.size());
                for (const auto& w : pk.weights) weightPtrs.push_back(w.first.c_str());
                if (s_f5WeightSel < 0 || s_f5WeightSel >= static_cast<int32_t>(weightPtrs.size())) {
                    s_f5WeightSel = 0;
                }
                if (!weightPtrs.empty() && api->Combo) {
                    api->Combo("权重档位##f5_engine_weights", &s_f5WeightSel, weightPtrs.data(),
                               static_cast<int>(weightPtrs.size()), nullptr);
                }
            }

            if (api->Button && api->Button("应用引擎热切换##f5_apply")) {
                NvidiaNR::F5Engine::SwitchRequest req{};
                if (s_f5PackSel > 0 && static_cast<size_t>(s_f5PackSel - 1) < s_f5Snap.packs.size()) {
                    const auto& pk = s_f5Snap.packs[static_cast<size_t>(s_f5PackSel - 1)];
                    req.enabled = true;
                    req.kindName = pk.kindName;
                    req.packDir = pk.packDir;
                    req.configPackValue = pk.configPackValue;
                    req.weights = (!pk.weights.empty() && s_f5WeightSel >= 0 &&
                                   static_cast<size_t>(s_f5WeightSel) < pk.weights.size())
                                      ? pk.weights[static_cast<size_t>(s_f5WeightSel)].second
                                      : 0;
                    if (pk.hasModelB) {
                        req.modelBDir = pk.modelBDir;
                        req.configModelBValue = pk.configModelBValue;
                        req.modelBWeights = pk.modelBWeights;
                    }
                } else {
                    req.enabled = false;
                }
                NgxF5RequestSwitch(req);
                s_f5Snap = NgxF5GetStatus();
                s_f5LastPoll = GetTickCount64();
            }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("重新扫描内核包##f5_rescan")) {
                NgxF5RescanPacks();
                s_f5SelectionSynced = false;
                s_f5Snap = NgxF5GetStatus();
                s_f5LastPoll = GetTickCount64();
            }

            if (api->TextColored) {
                if (s_f5Snap.active) {
                    api->TextColored(0.35f, 0.92f, 0.45f, 1.0f,
                                     (std::string("当前状态：") + s_f5Snap.statusText).c_str());
                } else if (s_f5Snap.failed || (s_f5Snap.enabled && !s_f5Snap.ready && s_f5Snap.initialized)) {
                    api->TextColored(1.0f, 0.65f, 0.25f, 1.0f,
                                     (std::string("当前状态：") + s_f5Snap.statusText).c_str());
                } else {
                    api->TextColored(0.72f, 0.84f, 1.0f, 1.0f,
                                     (std::string("当前状态：") + s_f5Snap.statusText).c_str());
                }
            } else if (api->Text) {
                api->Text((std::string("当前状态：") + s_f5Snap.statusText).c_str());
            }

            if (api->TextDisabled) {
                if (!s_f5Snap.engineDllPresent) {
                    api->TextDisabled("提示：未检测到 2radeonnr-nvidia\\nr_engine.dll，请使用 1.2.3 安装器重新部署 N 卡副卡后端。");
                } else if (s_f5Snap.packs.empty()) {
                    api->TextDisabled("未扫描到内核包：将上游 nvfp4 / fp8 / int8 内核包解压到 2radeonnr-nvidia\\ 后点击「重新扫描内核包」即可免重启热切。");
                } else {
                    api->TextDisabled("热切换会自动等待当前帧 GPU 围栏完成后安全替换并保存至 2radeonnr.backend.ini；若显卡或包不兼容会自动回退默认 NGX 转发。");
                }
            }
        }

        if (BeginMenuSection(api, "NR 推理分辨率", true)) {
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
            if (api->Combo && api->Combo("推理分辨率档位##nr_scale_mode", &sm, scaleItems, 9, nullptr)) {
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

        if (amd && BeginMenuSection(api, "图像预处理 (dlssnr-amd.ini [Preprocess])", false)) {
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
    }

    // =========================================================================
    // TAB 2: 多层链与参数 (上游 NR Chain + 每层独立模型/开关/排序/AutoMask/处理/时序/Passes/耗时)
    // =========================================================================
    else if (s_activeTab == 2) {
        DrawTwoRadeonNrChainTab(api, amd, nv, nrActive);
    }

    // =========================================================================
    // TAB 3: 对比与检查 (上游 [Inspect])
    // =========================================================================
    else if (s_activeTab == 3) {
        DrawTwoRadeonNrInspectTab(api, amd);
    }

    // =========================================================================
    // TAB 4: HDR 与快捷键
    // =========================================================================
    else if (s_activeTab == 4) {
        if (BeginMenuSection(api, "HDR 适配与曝光归一化", true)) {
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

        DrawTwoRadeonNrHotkeyMenu(api);
    }

    // =========================================================================
    // TAB 5: 相机滤镜 (上游 CameraFilters v4.1.2 副卡后处理移植)
    // =========================================================================
    else if (s_activeTab == 5) {
        cfx::filter::EnsureInitialized();
        cfx::filter::TickPresetTransition();

        auto cfTip = [&](const char* s) {
            if (s && api->ItemTooltip) api->ItemTooltip(s);
        };
        auto cfSlider = [&](const char* label, float* val, float lo, float hi, const char* fmt,
                            const char* iniKey, float defVal, const char* help) {
            if (api->SliderFloat) {
                if (api->SliderFloat(label, val, lo, hi, fmt)) {
                    cfx::filter::CancelPresetTransition();
                }
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) {
                    cfx::settings::SetFloat(iniKey, *val);
                }
                cfTip(help);
            }
            if (api->SameLine) api->SameLine();
            char rbtn[96];
            snprintf(rbtn, sizeof(rbtn), "重置##cf_%s", iniKey);
            if (api->Button && api->Button(rbtn)) {
                cfx::filter::CancelPresetTransition();
                *val = defVal;
                cfx::settings::SetFloat(iniKey, defVal);
            }
        };
        auto cfSliderInt = [&](const char* label, int* val, int lo, int hi, const char* fmt,
                               const char* iniKey, int defVal, const char* help) {
            if (api->SliderInt) {
                int32_t tmp = *val;
                if (api->SliderInt(label, &tmp, lo, hi, fmt)) {
                    *val = tmp;
                    cfx::filter::CancelPresetTransition();
                }
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) {
                    cfx::settings::SetInt(iniKey, *val);
                }
                cfTip(help);
            }
            if (api->SameLine) api->SameLine();
            char rbtn[96];
            snprintf(rbtn, sizeof(rbtn), "重置##cf_%s", iniKey);
            if (api->Button && api->Button(rbtn)) {
                *val = defVal;
                cfx::settings::SetInt(iniKey, defVal);
            }
        };
        auto cfCheck = [&](const char* label, bool* val, const char* iniKey, bool defVal, const char* help) {
            if (api->Checkbox) {
                if (api->Checkbox(label, val)) {
                    cfx::settings::SetBool(iniKey, *val);
                }
                cfTip(help);
            }
            if (api->SameLine) api->SameLine();
            char rbtn[96];
            snprintf(rbtn, sizeof(rbtn), "重置##cf_%s", iniKey);
            if (api->Button && api->Button(rbtn)) {
                *val = defVal;
                cfx::settings::SetBool(iniKey, defVal);
            }
        };
        auto cfColor = [&](const char* label, float* rgba, const char* keyR, const char* keyG, const char* keyB,
                           float defR, float defG, float defB, const char* help) {
            if (OPTI_API_HAS(api, ColorEdit)) {
                api->ColorEdit(label, rgba, false);
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) {
                    cfx::settings::SetFloat(keyR, rgba[0]);
                    cfx::settings::SetFloat(keyG, rgba[1]);
                    cfx::settings::SetFloat(keyB, rgba[2]);
                }
                cfTip(help);
            } else if (api->SliderFloat) {
                char lR[96], lG[96], lB[96];
                snprintf(lR, sizeof(lR), "%s R##cf_%s", label, keyR);
                snprintf(lG, sizeof(lG), "%s G##cf_%s", label, keyG);
                snprintf(lB, sizeof(lB), "%s B##cf_%s", label, keyB);
                api->SliderFloat(lR, &rgba[0], -0.5f, 2.0f, "%.2f");
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) cfx::settings::SetFloat(keyR, rgba[0]);
                api->SliderFloat(lG, &rgba[1], -0.5f, 2.0f, "%.2f");
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) cfx::settings::SetFloat(keyG, rgba[1]);
                api->SliderFloat(lB, &rgba[2], -0.5f, 2.0f, "%.2f");
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) cfx::settings::SetFloat(keyB, rgba[2]);
            }
            if (api->SameLine) api->SameLine();
            char rbtn[96];
            snprintf(rbtn, sizeof(rbtn), "重置##cf_%s", keyR);
            if (api->Button && api->Button(rbtn)) {
                rgba[0] = defR; rgba[1] = defG; rgba[2] = defB;
                cfx::settings::SetFloat(keyR, defR);
                cfx::settings::SetFloat(keyG, defG);
                cfx::settings::SetFloat(keyB, defB);
            }
        };

        auto reloadLut = [&]() {
            cfx::settings::SetString("LutPath", cfx::g_settings.lutPath);
            if (!cfx::g_settings.lutPath[0]) {
                cfx::filter::ClearLut();
                cfx::menu::SetStatus("已清空 3D LUT");
                return;
            }
            char err[512] = {};
            if (cfx::filter::LoadLutFromFile(cfx::g_settings.lutPath, err, sizeof(err))) {
                cfx::menu::SetStatus("3D LUT 已加载并将在下一帧生效");
            } else {
                char msg[640];
                snprintf(msg, sizeof(msg), "3D LUT 加载失败：%s", err);
                cfx::menu::SetStatus(msg);
            }
        };

        auto& s = cfx::g_settings;

        // 1. 总开关与运行状态
        if (BeginMenuSection(api, "相机滤镜总开关与状态 (CameraFilters v4.1.2 副卡后处理)", true)) {
            if (api->Checkbox && api->Checkbox("启用相机滤镜 (CameraFilters)##cf_enable", &s.enabled)) {
                cfx::settings::SetBool("Enable", s.enabled);
                if (s.enabled) cfx::filter::ClearGuardTripped();
            }
            cfTip("在副卡残差合成/上采样之后、XeFG 补帧/DComp 出画之前运行。关闭或全部参数中性时零开销旁路。");

            const auto st = cfx::filter::RuntimeStatus();
            const char* stText = "滤镜已关闭";
            float cr = 0.65f, cg = 0.65f, cb = 0.65f;
            switch (st) {
                case cfx::filter::RuntimeState::Running:
                    cr = 0.35f; cg = 0.85f; cb = 0.45f; stText = "状态：滤镜运行中（副卡 D3D12 v4.1.2）"; break;
                case cfx::filter::RuntimeState::Passthrough:
                    cr = 0.55f; cg = 0.80f; cb = 1.0f; stText = "状态：中性直通（当前无有效改动，零开销）"; break;
                case cfx::filter::RuntimeState::Comparing:
                    cr = 0.35f; cg = 0.65f; cb = 1.0f; stText = "状态：对比中（按住 F10 已临时旁路）"; break;
                case cfx::filter::RuntimeState::WaitingForFirstFrame:
                    cr = 1.0f; cg = 0.65f; cb = 0.10f; stText = "状态：等待副卡出画首帧"; break;
                case cfx::filter::RuntimeState::PipelineFailed:
                    cr = 1.0f; cg = 0.30f; cb = 0.30f; stText = "状态：滤镜管线初始化失败，请查看日志"; break;
                default: break;
            }
            if (api->SameLine) api->SameLine();
            if (api->TextColored) api->TextColored(cr, cg, cb, 1.0f, stText);
            else if (api->TextDisabled) api->TextDisabled(stText);

            if (api->TextDisabled) {
                const auto snap = cfx::perf::Get();
                if (snap.filterActive && snap.renderPath[0]) {
                    char pbuf[256];
                    if (snap.timingEnabled && snap.gpuTotalMs > 0.0f) {
                        snprintf(pbuf, sizeof(pbuf),
                                 "路径：%s · 变体：%s · %d Pass · 显存 %.1f MB · GPU %.2f ms (调色 %.2f / 泛光 %.2f / 合成 %.2f)",
                                 snap.renderPath, snap.shaderVariant, snap.shaderPasses,
                                 snap.vramBytes / (1024.0 * 1024.0),
                                 snap.gpuTotalMs, snap.gpuGradeMs, snap.gpuBloomMs, snap.gpuCompositeMs);
                    } else {
                        snprintf(pbuf, sizeof(pbuf), "路径：%s · 变体：%s · %d Pass · 显存 %.1f MB",
                                 snap.renderPath, snap.shaderVariant, snap.shaderPasses,
                                 snap.vramBytes / (1024.0 * 1024.0));
                    }
                    api->TextDisabled(pbuf);
                }
                api->TextDisabled("按住 F10 实时对比前后；直连副卡真实深度缓冲，NR 叠层/直通/XeFG 全路径生效。");
            }
        }

        // 2. 一键风格、画质挡位与预设库
        if (BeginMenuSection(api, "一键风格、画质挡位与预设库 (Quick Start & Presets)", true)) {
            if (api->TextDisabled) api->TextDisabled("一键风格预设（立即套用全套 HDR / 色调曲线 / 泛光 / 镜头参数）：");
            if (api->Button && api->Button("原画 (关闭)##cf_st0")) { cfx::filter::ApplyStylePreset(cfx::filter::StylePreset::Original); cfx::menu::SetStatus("已切换：原画直通"); }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("增强##cf_st1")) { cfx::filter::ApplyStylePreset(cfx::filter::StylePreset::Enhanced); cfx::menu::SetStatus("已应用风格：增强 (Enhanced)"); }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("HDR 风格##cf_st2")) { cfx::filter::ApplyStylePreset(cfx::filter::StylePreset::HdrStyle); cfx::menu::SetStatus("已应用风格：HDR 风格 (AutoHDR + RenoDRT)"); }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("电影感##cf_st3")) { cfx::filter::ApplyStylePreset(cfx::filter::StylePreset::Cinematic); cfx::menu::SetStatus("已应用风格：电影感 (Cinematic)"); }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("动漫##cf_st4")) { cfx::filter::ApplyStylePreset(cfx::filter::StylePreset::Anime); cfx::menu::SetStatus("已应用风格：动漫 (Anime)"); }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("极速性能##cf_st5")) { cfx::filter::ApplyStylePreset(cfx::filter::StylePreset::Performance); cfx::menu::SetStatus("已应用风格：极速性能 (单通道轻锐化)"); }

            const char* iqNames[] = { "关闭 (手动控制)", "性能档 (轻锐化)", "均衡档 (锐化 + 清晰度)", "画质档 (锐化 + 清晰度 + 轻泛光)" };
            int32_t iq = std::clamp(s.imageQuality, 0, 3);
            if (api->Combo && api->Combo("一键画质增强挡位 (ImageQuality)##cf_iq", &iq, iqNames, 4, nullptr)) {
                s.imageQuality = iq;
                cfx::settings::SetInt("ImageQuality", iq);
            }
            cfTip("在不覆盖你手动滑块的前提下，为画质效果提供保底增强。");
            cfCheck("自适应画质降档 (超耗时自动降一档)##cf_aq", &s.adaptiveQuality, "AdaptiveQuality", false,
                    "开启 GPU 计时后，若滤镜耗时超过 4ms 自动降档，低于 1.5ms 恢复。");

            static int32_t s_presetSel = 0;
            const char* presetNames[cfx::kPresetCount] = {
                "默认 (Default)",
                "自然 (Natural)",
                "写实 (Realistic)",
                "暖阳 (Warm)",
                "冷调 (Cool)",
                "鲜艳 (Vivid)",
                "复古 (Vintage)",
                "黑白 (B&W)",
                "自定义 (Custom)"
            };
            if (api->Combo && api->Combo("外观调色预设 (220ms 渐变)##cf_preset", &s_presetSel, presetNames, cfx::kPresetCount, nullptr)) {
                if (s_presetSel >= 0 && s_presetSel < cfx::kPresetCount) {
                    cfx::filter::ApplyPresetSmooth(cfx::kPresets[s_presetSel]);
                }
            }
            if (api->Button && api->Button("保存为自定义预设##cf_save_custom")) {
                cfx::filter::SaveCustomPreset();
                cfx::menu::SetStatus("当前调色已保存为「自定义预设」");
            }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("保存滤镜配置##cf_save_ini")) {
                cfx::filter::SaveSettingsToIni();
                cfx::menu::SetStatus("已保存到 CameraFilters.ini");
            }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("全部重置##cf_reset_all")) {
                cfx::filter::ResetToDefaults();
                s_presetSel = 0;
                cfx::menu::SetStatus("已重置全部滤镜参数为默认值");
            }

            // 跨游戏共享预设库 (preset_store)
            static char s_newPresetName[64] = "";
            static int32_t s_userPresetSel = 0;
            const int uCount = cfx::preset_store::Count();
            if (uCount > 0) {
                std::vector<const char*> uNames;
                uNames.reserve(uCount);
                for (int i = 0; i < uCount; ++i) uNames.push_back(cfx::preset_store::Get(i)->name.c_str());
                if (s_userPresetSel >= uCount) s_userPresetSel = uCount - 1;
                if (api->Combo && api->Combo("全局用户预设库##cf_upick", &s_userPresetSel, uNames.data(), uCount, nullptr)) {
                    if (const auto* ent = cfx::preset_store::Get(s_userPresetSel)) {
                        cfx::filter::ApplyPresetValues(ent->values, true);
                        cfx::settings::SetGameString("Preset", ent->name.c_str());
                        cfx::menu::SetStatus("已套用全局用户预设");
                    }
                }
                if (api->SameLine) api->SameLine();
                if (api->Button && api->Button("删除##cf_udel")) {
                    if (cfx::preset_store::Delete(s_userPresetSel)) {
                        cfx::menu::SetStatus("已删除该全局预设");
                    }
                }
            }
            if (OPTI_API_HAS(api, InputText)) {
                api->InputText("新全局预设名称##cf_uname", s_newPresetName, sizeof(s_newPresetName));
                if (api->SameLine) api->SameLine();
                if (api->Button && api->Button("存入全局库##cf_usave")) {
                    if (s_newPresetName[0]) {
                        cfx::Preset cap{};
                        cfx::filter::CapturePreset(cap);
                        if (cfx::preset_store::Save(s_newPresetName, cap)) {
                            cfx::settings::SetGameString("Preset", s_newPresetName);
                            cfx::menu::SetStatus("已存入跨游戏全局预设库");
                        }
                    }
                }
            }
            cfCheck("本游戏启动自动套用上次全局预设##cf_uauto", &s.autoApplyPreset, "AutoApplyPreset", false,
                    "允许不同游戏共享同一个全局预设库并各自记住上次选中的外观。");

            char cfStat[512] = {};
            cfx::menu::GetStatus(cfStat, sizeof(cfStat));
            if (cfStat[0] && api->TextDisabled) api->TextDisabled(cfStat);
        }

        // 3. 基础调色、自动曝光与 RenoDX 扩展
        if (BeginMenuSection(api, "基础调色与自动曝光 (Color & Auto Exposure)", true)) {
            const char* amtModes[] = { "饱和度 (Saturation · 均匀)", "鲜艳度 (Vibrance · 保护肤色)" };
            int32_t amtMode = s.vibranceMode ? 1 : 0;
            if (api->Combo && api->Combo("色彩强度模式##cf_vib", &amtMode, amtModes, 2, nullptr)) {
                s.vibranceMode = (amtMode == 1);
                cfx::settings::SetBool("VibranceMode", s.vibranceMode);
            }
            cfSlider("曝光 (Exposure EV)##cf_exp", &s.exposure, -3.0f, 3.0f, "%.2f", "Exposure", 0.0f,
                     "手动曝光补偿（EV 档位）。0 为中性。");
            cfCheck("中位数自动曝光 (Auto Exposure · 64x64 GPU 测光)##cf_ae", &s.autoExposure, "AutoExposure", false,
                    "通过副卡 64x64 GPU 亮度规约与中位数直方图模拟人眼明暗适应，自动平滑调节曝光。");
            if (s.autoExposure) {
                cfSlider("自动曝光力度##cf_aes", &s.autoExposureStrength, 0.0f, 1.0f, "%.2f", "AutoExposureStrength", 0.5f, "自动曝光调节幅度。");
                cfSlider("自动曝光目标中灰##cf_aet", &s.autoExposureTarget, 0.05f, 0.50f, "%.2f", "AutoExposureTarget", 0.18f, "纸白相对目标中灰，默认 0.18。");
            }
            cfSlider("色温 (Temperature)##cf_temp", &s.temperature, -1.0f, 1.0f, "%.2f", "Temperature", 0.0f, "冷暖色温平衡（当下方开尔文为 0 时生效）。");
            cfSliderInt("物理色温 (Kelvin, 0=关闭, 6500=中性)##cf_kelvin", &s.colorTempK, 0, 15000, "%d K", "ColorTempK", 0,
                        "设为非 0 时改用物理开尔文白平衡（例如 5500K 偏暖，7500K 偏冷）。");
            cfSlider("色调 (Tint)##cf_tint", &s.tint, -1.0f, 1.0f, "%.2f", "Tint", 0.0f, "绿/品红色偏平衡。");
            cfSlider("亮度 (Brightness)##cf_bri", &s.brightness, -1.0f, 1.0f, "%.2f", "Brightness", 0.0f, "中间调提亮/压暗。");
            cfSlider("对比度 (Contrast)##cf_con", &s.contrast, 0.0f, 2.0f, "%.2f", "Contrast", 1.0f, "以中灰为中心的对比度。");
            cfSlider("饱和度 / 鲜艳度##cf_sat", &s.saturation, 0.0f, 2.0f, "%.2f", "Saturation", 1.0f, "0 为完全灰度，1.0 为中性。");
            cfSlider("伽马 (Gamma)##cf_gam", &s.gamma, 0.5f, 2.0f, "%.2f", "Gamma", 1.0f, "中间调伽马曲线。");
            cfSlider("高光 (Highlights)##cf_hl", &s.highlights, -1.0f, 1.0f, "%.2f", "Highlights", 0.0f, "RenoDX 风格高光提亮/压暗。");
            cfSlider("阴影 (Shadows)##cf_sh", &s.shadows, -1.0f, 1.0f, "%.2f", "Shadows", 0.0f, "RenoDX 风格阴影提亮/压黑。");
            cfSlider("中间调对比度 (MidtoneContrast)##cf_mc", &s.midtoneContrast, 0.5f, 1.5f, "%.2f", "MidtoneContrast", 1.0f, "局部中间调反差，1.0 中性。");
            cfSlider("全局色相偏移 (HueShift)##cf_hs", &s.hueShift, -1.0f, 1.0f, "%.2f", "HueShift", 0.0f, "绕灰轴旋转 ±60 度色相。");
        }

        // 4. 高级调色与 RenoDRT 色调曲线 (v4.1.2)
        if (BeginMenuSection(api, "高级调色与 RenoDRT 曲线 (LGG / Levels / ToneCurve)", false)) {
            cfCheck("启用 提升/伽马/增益 + 色阶 (LGG + Levels)##cf_adv", &s.advancedColor, "AdvancedColor", false,
                    "在基础调色之上叠加专业三向调色与色阶。");
            if (s.advancedColor) {
                cfColor("暗部提升 (Lift)##cf_lift", s.lggLift, "LggLiftR", "LggLiftG", "LggLiftB", 0.0f, 0.0f, 0.0f, "逐通道阴影提升。");
                cfColor("高光增益 (Gain)##cf_gain", s.lggGain, "LggGainR", "LggGainG", "LggGainB", 1.0f, 1.0f, 1.0f, "逐通道高光增益。");
                cfSlider("伽马 R##cf_lggr", &s.lggGamma[0], 0.2f, 3.0f, "%.2f", "LggGammaR", 1.0f, "红通道伽马。");
                cfSlider("伽马 G##cf_lggg", &s.lggGamma[1], 0.2f, 3.0f, "%.2f", "LggGammaG", 1.0f, "绿通道伽马。");
                cfSlider("伽马 B##cf_lggb", &s.lggGamma[2], 0.2f, 3.0f, "%.2f", "LggGammaB", 1.0f, "蓝通道伽马。");
                cfSlider("色阶 黑场##cf_lb", &s.levelBlack, 0.0f, 0.5f, "%.3f", "LevelBlack", 0.0f, "压黑阴影。");
                cfSlider("色阶 白场##cf_lw", &s.levelWhite, 0.5f, 2.0f, "%.2f", "LevelWhite", 1.0f, "提亮高光。");
                cfSlider("色阶 中间调##cf_lm", &s.levelMid, 0.2f, 3.0f, "%.2f", "LevelMid", 1.0f, "色阶中间调伽马。");
            }
            const char* curveNames[] = {
                "0 关闭 (Off)", "1 ACES", "2 Reinhard", "3 Filmic",
                "4 RenoDRT (Hermite)", "5 DICE", "6 Frostbite", "7 Neutral", "8 RenoDRT Full (推荐)"
            };
            int32_t cv = std::clamp(s.toneCurve, 0, 8);
            if (api->Combo && api->Combo("色调映射曲线 (ToneCurve)##cf_tc", &cv, curveNames, 9, nullptr)) {
                s.toneCurve = cv;
                cfx::settings::SetInt("ToneCurve", cv);
            }
            cfSlider("曲线混合强度##cf_tcs", &s.curveStrength, 0.0f, 1.0f, "%.2f", "CurveStrength", 1.0f, "调色图与色调曲线的混合权重。");
            if (s.toneCurve == 8) {
                const char* rtmNames[] = { "Hermite (柔和肩部)", "Daniele (电影高光)", "Neutwo (全段平滑)" };
                int32_t rtm = std::clamp(s.renoDrtToneMap, 0, 2);
                if (api->Combo && api->Combo("RenoDRT 映射算子##cf_rtm", &rtm, rtmNames, 3, nullptr)) {
                    s.renoDrtToneMap = rtm;
                    cfx::settings::SetInt("RenoDrtToneMap", rtm);
                }
                const char* rscNames[] = { "保亮度缩放 (默认更快)", "逐通道缩放 (启用色相校正)" };
                int32_t rsc = std::clamp(s.renoDrtScaling, 0, 1);
                if (api->Combo && api->Combo("RenoDRT 缩放模式##cf_rsc", &rsc, rscNames, 2, nullptr)) {
                    s.renoDrtScaling = rsc;
                    cfx::settings::SetInt("RenoDrtScaling", rsc);
                }
                const char* rhmNames[] = { "OkLab (推荐)", "ICtCp" };
                int32_t rhm = std::clamp(s.renoDrtHueMethod, 0, 1);
                if (api->Combo && api->Combo("RenoDRT 色相空间##cf_rhm", &rhm, rhmNames, 2, nullptr)) {
                    s.renoDrtHueMethod = rhm;
                    cfx::settings::SetInt("RenoDrtHueMethod", rhm);
                }
                cfSlider("RenoDRT 中灰 (MidGray)##cf_rmg", &s.renoDrtMidGray, 0.05f, 0.35f, "%.2f", "RenoDrtMidGray", 0.18f, "参考中灰，默认 0.18。");
                cfSlider("RenoDRT 高光去彩度 (Dechroma)##cf_rdc", &s.renoDrtDechroma, 0.0f, 1.0f, "%.2f", "RenoDrtDechroma", 0.0f, "强高光自然褪白。");
                cfSlider("RenoDRT 炫光压暗 (Flare)##cf_rfl", &s.renoDrtFlare, 0.0f, 0.3f, "%.3f", "RenoDrtFlare", 0.0f, "胶片暗部对比增强。");
                cfSlider("RenoDRT 色相校正力度##cf_rhc", &s.renoDrtHueCorrection, 0.0f, 1.0f, "%.2f", "RenoDrtHueCorrection", 1.0f, "逐通道模式下保持原色相不偏黄/偏紫。");
                cfSlider("RenoDRT 白点裁切 (0=自动)##cf_rwc", &s.renoDrtWhiteClip, 0.0f, 16.0f, "%.2f", "RenoDrtWhiteClip", 0.0f, "0 跟随显示峰值自动计算。");
            }
        }

        // 5. 锐化、清晰度、去色带与输出抖动
        if (BeginMenuSection(api, "锐化、清晰度、去色带与抖动 (Sharpen / Clarity / Deband)", false)) {
            const char* sharpModes[] = { "非锐化掩膜 (Unsharp Mask)", "CAS (对比度自适应锐化，推荐)" };
            int32_t sm = s.casEnabled ? 1 : 0;
            if (api->Combo && api->Combo("锐化算法##cf_sm", &sm, sharpModes, 2, nullptr)) {
                s.casEnabled = (sm == 1);
                cfx::settings::SetBool("CasEnable", s.casEnabled);
            }
            cfSlider("锐化强度##cf_sa", &s.sharpenAmount, 0.0f, 5.0f, "%.2f", "SharpenAmount", 0.0f, "0 关闭；0.2~1.0 适合日常增强。");
            cfSlider("锐化半径##cf_sr", &s.sharpenRadius, 0.5f, 3.0f, "%.2f", "SharpenRadius", 1.0f, "采样半径。");
            cfSlider("清晰度 (Clarity 局部对比度)##cf_cl", &s.clarity, 0.0f, 1.0f, "%.2f", "Clarity", 0.0f, "增加画面层次立体感。");
            cfSlider("清晰度半径##cf_clr", &s.clarityRadius, 1.0f, 8.0f, "%.1f", "ClarityRadius", 2.0f, "局部对比度采样半径。");
            cfCheck("启用去色带 (Deband)##cf_db", &s.debandEnabled, "DebandEnable", false, "保边平滑，减轻渐变色带。");
            if (s.debandEnabled) {
                cfSlider("去色带阈值##cf_dbt", &s.debandThreshold, 0.0f, 0.2f, "%.3f", "DebandThreshold", 0.02f, "判定为色带的最大邻域差。");
                cfSlider("去色带半径##cf_dbr", &s.debandRadius, 1.0f, 4.0f, "%.1f", "DebandRadius", 1.0f, "采样半径。");
            }
            cfSlider("输出抖动 (Output Dither · 减轻 HDR 断层)##cf_dith", &s.ditherAmount, 0.0f, 0.004f, "%.4f", "DitherAmount", 0.0f,
                     "0 关闭；0.0005 约等于 10-bit 半格，可消除 HDR10 天空渐变断层。");
        }

        // 6. 泛光 (Bloom) 与电影镜头特效 (v4.1.2)
        if (BeginMenuSection(api, "泛光 (Bloom) 与电影镜头特效 (Cinematic Lens)", false)) {
            cfCheck("启用泛光 (Bloom)##cf_bl", &s.bloomEnabled, "BloomEnable", false, "惰性分配显存，空闲 8 秒自动释放。");
            if (s.bloomEnabled) {
                cfSlider("泛光阈值##cf_blt", &s.bloomThreshold, 0.5f, 3.0f, "%.2f", "BloomThreshold", 1.0f, "高于此亮度产生泛光。");
                cfSlider("泛光强度##cf_bli", &s.bloomIntensity, 0.0f, 1.5f, "%.2f", "BloomIntensity", 0.5f, "叠加到画面的泛光亮度。");
                cfSlider("泛光半径##cf_blr", &s.bloomRadius, 0.5f, 3.0f, "%.2f", "BloomRadius", 1.0f, "泛光扩散半径。");
                cfCheck("多尺度泛光 (Multi-scale Bloom)##cf_blm", &s.multiScaleBloom, "MultiScaleBloom", true, "更柔和的电影光晕。");
                const char* bdNames[] = { "1/2 分辨率 (最高画质)", "1/4 分辨率 (省 4 倍带宽)", "1/8 分辨率 (省 16 倍带宽)" };
                int32_t bdi = (s.bloomDownscale == 8) ? 2 : (s.bloomDownscale == 4 ? 1 : 0);
                if (api->Combo && api->Combo("泛光分辨率倍率##cf_bds", &bdi, bdNames, 3, nullptr)) {
                    s.bloomDownscale = (bdi == 2) ? 8 : (bdi == 1 ? 4 : 2);
                    cfx::settings::SetInt("BloomDownscale", s.bloomDownscale);
                }
                cfCheck("紧凑 R11G11B10F 泛光格式 (省一半显存带宽)##cf_bcmp", &s.bloomCompact, "BloomCompact", true,
                        "泛光无需 Alpha 通道，使用 R11G11B10_FLOAT 可省一半带宽。");
            }
            cfSlider("径向色差 (Chromatic Aberration)##cf_ca", &s.chromaAmount, 0.0f, 1.0f, "%.2f", "ChromaAmount", 0.0f, "画面边缘红蓝轻微分离，模拟电影镜头。");
            cfSlider("镜头畸变 (Lens Distortion)##cf_ld", &s.lensDistortion, -1.0f, 1.0f, "%.2f", "LensDistortion", 0.0f, "正值桶形、负值枕形畸变。");
            cfSlider("HDR 太阳高光辉光 (HDR Sun Glow)##cf_hsun", &s.hdrSun, 0.0f, 1.0f, "%.2f", "HdrSun", 0.0f, "屏幕空间强高光柔和散射。");
            if (s.hdrSun > 0.001f) {
                cfSlider("高光辉光半径 (px)##cf_hsr", &s.hdrSunRadius, 1.0f, 32.0f, "%.1f", "HdrSunRadius", 12.0f, "辉光采样半径。");
                cfSlider("高光辉光阈值##cf_hst", &s.hdrSunThreshold, 0.05f, 1.0f, "%.2f", "HdrSunThreshold", 0.75f, "触发辉光的编码亮度阈值。");
            }
            cfSlider("变形宽银幕拉丝 (Anamorphic Flare)##cf_ana", &s.anamorphic, 0.0f, 1.0f, "%.2f", "Anamorphic", 0.0f, "水平电影蓝光拉丝。");
            cfSlider("胶片红晕 (Halation)##cf_hal", &s.halation, 0.0f, 1.0f, "%.2f", "Halation", 0.0f, "高光边缘温暖红橙光晕。");
            cfSlider("暗角强度 (Vignette)##cf_vs", &s.vignetteStrength, 0.0f, 1.0f, "%.2f", "VignetteStrength", 0.0f, "画面四角压暗。");
            cfSlider("暗角半径##cf_vr", &s.vignetteRadius, 0.2f, 1.5f, "%.2f", "VignetteRadius", 1.0f, "暗角收紧范围。");
            cfColor("暗角色调##cf_vc", s.vignetteColor, "VignetteR", "VignetteG", "VignetteB", 0.0f, 0.0f, 0.0f, "默认纯黑中性压暗。");
            cfSlider("胶片颗粒 (Grain)##cf_gr", &s.grainAmount, 0.0f, 0.5f, "%.3f", "GrainAmount", 0.0f, "动态电影颗粒。");
            cfCheck("RenoDX 密度加权电影颗粒 (高光更柔)##cf_grf", &s.grainFilm, "GrainFilm", false,
                    "彩色密度加权胶片颗粒，比普通单色颗粒更接近真胶片质感。");
        }

        // 7. 真实深度缓冲特效与景深 (v4.1.2 · 直连副卡 g_bTexD)
        if (BeginMenuSection(api, "真实深度雾效与景深 (Scene Depth Fog & DoF)", false)) {
            if (api->TextDisabled) {
                api->TextDisabled("直接复用 2RadeonNR 副卡每帧真实游戏深度缓冲，无需挂钩游戏 DSV。");
            }
            cfCheck("启用真实深度特效 (DepthEnable)##cf_de", &s.depthEnabled, "DepthEnable", false,
                    "开启后可叠加基于真实物理距离（米）的大气雾、远景天空色调和真实景深。");
            if (s.depthEnabled) {
                cfCheck("反转深度 (Reversed-Z · 现代游戏默认开启)##cf_drev", &s.depthReversed, "DepthReversed", true,
                        "若在「调试视图 -> 3 真实深度图」里发现远近反了，切换此项即可。");
                cfSlider("近裁面距离 (米 Near)##cf_dnear", &s.depthNear, 0.001f, 10.0f, "%.3f", "DepthNear", 0.10f, "相机近裁面，常见为 0.10m。");
                cfSlider("远裁面距离 (米 Far, 0=无限远)##cf_dfar", &s.depthFar, 0.0f, 10000.0f, "%.0f", "DepthFar", 0.0f, "UE5 / 反转 Z 默认 0（无限远）。");
                cfSlider("深度雾强度 (DepthFog)##cf_dfog", &s.depthFog, 0.0f, 1.0f, "%.2f", "DepthFog", 0.0f, "远景空气透视雾效。");
                cfSlider("雾起始距离 (米)##cf_dfs", &s.depthFogStart, 0.0f, 500.0f, "%.1f", "DepthFogStart", 25.0f, "开始起雾的距离。");
                cfSlider("雾终止距离 (米)##cf_dfe", &s.depthFogEnd, 0.1f, 2000.0f, "%.1f", "DepthFogEnd", 120.0f, "达到最大雾浓度的距离。");
                cfSlider("远景天空色调 (SkyTint)##cf_dsky", &s.depthSkyTint, 0.0f, 1.0f, "%.2f", "DepthSkyTint", 0.0f, "给远处大气染入轻微天空冷色调。");
                cfCheck("启用真实深度景深 (Depth DoF)##cf_ddof", &s.depthDofEnabled, "DepthDof", false,
                        "根据像素真实距离虚化远景背景，人物前景保持清晰。");
                if (s.depthDofEnabled) {
                    cfSlider("对焦距离 (米 Focus)##cf_dfoc", &s.depthFocus, 0.05f, 200.0f, "%.2f", "DepthFocus", 8.0f, "清晰对焦平面距离。");
                    cfSlider("清晰景深范围 (米 Range)##cf_drng", &s.depthRange, 0.01f, 100.0f, "%.2f", "DepthRange", 3.0f, "对焦点前后保持清晰的半宽。");
                    cfSlider("最大虚化半径 (像素 Blur)##cf_dblr", &s.depthBlur, 0.0f, 16.0f, "%.1f", "DepthBlur", 6.0f, "远景散景最大模糊半径。");
                }
            }
            cfCheck("屏幕空间近似景深 (不依赖深度缓冲)##cf_dof", &s.dofEnabled, "DofEnable", false,
                    "无深度缓冲时的备选方案：仅保持焦点圆内清晰。");
            if (s.dofEnabled) {
                cfSlider("屏幕空间虚化强度##cf_dofs", &s.dofStrength, 0.0f, 1.0f, "%.2f", "DofStrength", 0.0f, "焦点圆外虚化程度。");
                cfSlider("焦点 X (0左~1右)##cf_dofx", &s.dofFocusX, 0.0f, 1.0f, "%.2f", "DofFocusX", 0.5f, "焦点水平位置。");
                cfSlider("焦点 Y (0上~1下)##cf_dofy", &s.dofFocusY, 0.0f, 1.0f, "%.2f", "DofFocusY", 0.5f, "焦点垂直位置。");
                cfSlider("清晰区域半径##cf_dofr", &s.dofFocusRadius, 0.02f, 0.8f, "%.2f", "DofFocusRadius", 0.25f, "中心清晰半径。");
                cfSlider("模糊倍率##cf_dofb", &s.dofBlurScale, 0.2f, 4.0f, "%.2f", "DofBlurScale", 1.0f, "散景半径倍率。");
            }
        }

        // 8. 3D .cube LUT 与烘焙 LUT 加速
        if (BeginMenuSection(api, "3D LUT 调色表 (.cube) 与烘焙加速", false)) {
            static std::vector<std::string> s_lutNames;
            static std::vector<std::string> s_lutPaths;
            static bool s_lutScanned = false;
            static int32_t s_lutSel = 0;

            auto scanLuts = [&]() {
                s_lutNames.clear();
                s_lutPaths.clear();
                s_lutNames.push_back("(未使用 / 手动路径)");
                s_lutPaths.push_back("");
                wchar_t exePath[MAX_PATH] = {};
                if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
                    std::filesystem::path baseDir = std::filesystem::path(exePath).parent_path();
                    const std::filesystem::path dirs[] = {
                        baseDir / L"luts",
                        baseDir / L"CameraFilters" / L"luts",
                        baseDir / L"OptiScaler" / L"plugins" / L"luts"
                    };
                    for (const auto& d : dirs) {
                        std::error_code ec;
                        if (!std::filesystem::exists(d, ec) || !std::filesystem::is_directory(d, ec)) continue;
                        for (const auto& ent : std::filesystem::directory_iterator(d, ec)) {
                            if (!ent.is_regular_file(ec)) continue;
                            auto ext = ent.path().extension().wstring();
                            for (auto& ch : ext) ch = (wchar_t)towlower(ch);
                            if (ext == L".cube") {
                                auto u8name = ent.path().filename().u8string();
                                auto u8path = ent.path().u8string();
                                s_lutNames.emplace_back(reinterpret_cast<const char*>(u8name.c_str()));
                                s_lutPaths.emplace_back(reinterpret_cast<const char*>(u8path.c_str()));
                            }
                        }
                    }
                }
                s_lutSel = 0;
                for (size_t i = 1; i < s_lutPaths.size(); ++i) {
                    if (_stricmp(s_lutPaths[i].c_str(), s.lutPath) == 0) {
                        s_lutSel = (int32_t)i;
                        break;
                    }
                }
                s_lutScanned = true;
            };
            if (!s_lutScanned) scanLuts();

            std::vector<const char*> lutPtrs;
            lutPtrs.reserve(s_lutNames.size());
            for (const auto& n : s_lutNames) lutPtrs.push_back(n.c_str());
            if (api->Combo && api->Combo("快速选择 LUT (luts/*.cube)##cf_lut_pick", &s_lutSel,
                                         lutPtrs.data(), (int32_t)lutPtrs.size(), nullptr)) {
                if (s_lutSel >= 0 && (size_t)s_lutSel < s_lutPaths.size()) {
                    snprintf(s.lutPath, sizeof(s.lutPath), "%s", s_lutPaths[s_lutSel].c_str());
                    reloadLut();
                }
            }
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("刷新列表##cf_lut_scan")) scanLuts();

            if (OPTI_API_HAS(api, InputText)) {
                api->InputText("LUT 文件路径 (.cube)##cf_lut_path", s.lutPath, sizeof(s.lutPath));
                if (api->ItemDeactivatedAfterEdit && api->ItemDeactivatedAfterEdit()) reloadLut();
            }
            if (api->Button && api->Button("重新加载 LUT##cf_lut_reload")) reloadLut();
            if (api->SameLine) api->SameLine();
            if (api->Button && api->Button("清空 LUT##cf_lut_clear")) {
                s.lutPath[0] = '\0';
                s_lutSel = 0;
                reloadLut();
            }
            const char* interpNames[] = { "三线性 (Trilinear)", "四面体 (Tetrahedral · 推荐更准)" };
            int32_t li = std::clamp(s.lutInterp, 0, 1);
            if (api->Combo && api->Combo("LUT 插值算法##cf_luti", &li, interpNames, 2, nullptr)) {
                s.lutInterp = li;
                cfx::settings::SetInt("LutInterp", li);
            }
            const char* spaceNames[] = { "0 容器原生", "1 sRGB 编码", "2 显示线性 (RenoDX 推荐)" };
            int32_t ls = std::clamp(s.lutSpace, 0, 2);
            if (api->Combo && api->Combo("LUT 采样空间##cf_luts", &ls, spaceNames, 3, nullptr)) {
                s.lutSpace = ls;
                cfx::settings::SetInt("LutSpace", ls);
            }
            cfSlider("LUT 混合强度##cf_lutstr", &s.lutStrength, 0.0f, 1.0f, "%.2f", "LutStrength", 1.0f, "原画与 LUT 之间的混合权重。");
            cfSlider("LUT 亮度倍率##cf_lutbri", &s.lutBrightness, 0.0f, 2.0f, "%.2f", "LutBrightness", 1.0f, "采样 LUT 后的整体亮度缩放。");

            const char* bakeNames[] = { "关闭 (实时逐像素数学计算)", "烘焙 33³ 内部 LUT (提速)", "烘焙 65³ 内部 LUT (高精度提速)" };
            int32_t bm = std::clamp(s.internalLutMode, 0, 2);
            if (api->Combo && api->Combo("静态调色烘焙内部 3D LUT##cf_bake", &bm, bakeNames, 3, nullptr)) {
                s.internalLutMode = bm;
                cfx::settings::SetInt("InternalLutMode", bm);
            }
            cfTip("v4.1.0 优化：将曝光/色温/对比度/饱和度/LGG/色阶/色相链一次性烘焙进 3D LUT，合并为单次贴图采样。");
        }

        // 9. HDR 管线、直方图与 HUD 保护
        if (BeginMenuSection(api, "HDR 管线、直方图与 HUD 保护 (HDR / Histogram / HUD)", false)) {
            const char* hdrModes[] = {
                "自动（跟随跨卡通道，推荐）",
                "HDR10 PQ",
                "AutoHDR（局部自适应扩展）",
                "SDR"
            };
            int32_t hm = std::clamp(s.hdrMode, 0, 3);
            if (api->Combo && api->Combo("滤镜 HDR 模式##cf_hm", &hm, hdrModes, 4, nullptr)) {
                s.hdrMode = hm;
                cfx::settings::SetInt("HdrMode", hm);
                cfx::settings::SetBool("AutoHdr", hm == 2);
            }
            cfSlider("纸张白 (Paper White nits)##cf_hpw", &s.hdrPaperWhite, 100.0f, 500.0f, "%.0f", "HdrPaperWhite", 203.0f, "HDR 参考白亮度，203 为标准值。");
            cfSlider("峰值亮度 (Peak nits, 0=自动)##cf_hpk", &s.hdrPeakNits, 0.0f, 4000.0f, "%.0f", "HdrPeakNits", 1000.0f, "色调映射峰值亮度。");
            cfSlider("SDR→HDR 提亮倍率 (HdrBoost)##cf_hbst", &s.hdrBoost, 1.0f, 4.0f, "%.2f", "HdrBoost", 1.5f, "SDR 内容升维到 HDR10 PQ 时的逆色调映射提亮倍率。");
            cfSlider("HDR 黑场提升##cf_hbk", &s.hdrBlack, 0.0f, 0.1f, "%.3f", "HdrBlack", 0.0f, "细微 HDR 暗部黑位提升。");
            cfSlider("局部色调映射 (Local ToneMap)##cf_hlc", &s.hdrLocal, 0.0f, 1.0f, "%.2f", "HdrLocal", 0.0f, "局部高光压缩强度。");
            cfSlider("局部半径 (px)##cf_hlr", &s.hdrLocalRadius, 1.0f, 16.0f, "%.0f", "HdrLocalRadius", 4.0f, "局部色调映射与 AutoHDR 分析半径。");
            cfSlider("AutoHDR 强度##cf_ahs", &s.autoHdrStrength, 0.0f, 1.0f, "%.2f", "AutoHdrStrength", 0.5f, "AutoHDR 扩展力度。");
            cfSlider("AutoHDR 目标中灰##cf_aht", &s.autoHdrTarget, 0.10f, 0.30f, "%.2f", "AutoHdrTarget", 0.18f, "纸白相对目标中灰。");
            cfSlider("色域映射 (Gamut Map)##cf_gm", &s.gamutMap, 0.0f, 1.0f, "%.2f", "GamutMap", 1.0f, "超出色域的颜色保色相/保亮度压缩。");
            cfSlider("HDR 色域扩展 (Gamut Expand)##cf_gex", &s.gamutExpand, 0.0f, 1.0f, "%.2f", "GamutExpand", 0.0f, "在 AP1 空间温和扩展 HDR 色彩鲜艳度。");

            cfCheck("显示 HDR 亮度直方图 (64x64 GPU 采样)##cf_hist", &s.hdrHistogram, "HdrHistogram", false,
                    "每 250ms 异步读取 64x64 亮度分布（不阻塞帧率）。");
            if (s.hdrHistogram && api->TextDisabled) {
                float bins[cfx::histogram::kBins] = {};
                if (cfx::histogram::Get(bins, cfx::histogram::kBins)) {
                    char ascii[64] = {};
                    cfx::histogram::BuildAscii(ascii, 40, bins, cfx::histogram::kBins);
                    float med = 0.0f;
                    cfx::histogram::PercentileLog2(0.50f, &med);
                    char hline[128];
                    snprintf(hline, sizeof(hline), "亮度直方图: [%s] 中位 %+.2f EV", ascii, med);
                    api->TextDisabled(hline);
                } else {
                    api->TextDisabled("亮度直方图：等待首帧采样...");
                }
            }

            cfCheck("保护 HUD / 界面 (防文字图标变色糊边)##cf_hud", &s.hudProtectEnabled, "HudProtectEnable", true,
                    "纯屏幕空间识别文字、图标与边缘 HUD，使其跳过调色、锐化、泛光、颗粒与景深。");
            if (s.hudProtectEnabled) {
                cfSlider("HUD 保护强度##cf_huds", &s.hudProtect, 0.0f, 1.0f, "%.2f", "HudProtect", 0.85f, "1.0 = 受保护像素完全保留原画。");
                cfSlider("HUD 边缘带宽度##cf_hudm", &s.hudMargin, 0.0f, 0.25f, "%.2f", "HudMargin", 0.05f, "屏幕四周血条/小地图柔和保护带。");
                cfCheck("边缘 HUD 也跳过调色##cf_hude", &s.hudGradeEdges, "HudGradeEdges", false, "保护大块边缘 HUD 面板。");
            }
            cfCheck("半分辨率 HUD 遮罩 (默认更快更柔)##cf_hudh", &s.hudHalfRes, "HudHalfRes", true, "以 2x 像素网格采样遮罩。");

            const char* dbgNames[] = { "0 关闭 (正常画面)", "1 HUD 保护遮罩 (红文字/绿空间/蓝边缘)", "2 伪彩色曝光图 (False Color)", "3 真实深度图 (Scene Depth)" };
            int32_t dv = std::clamp(s.debugView, 0, 3);
            if (api->Combo && api->Combo("调试视图 (DebugView)##cf_dv", &dv, dbgNames, 4, nullptr)) {
                s.debugView = dv;
                s.hudDebug = (dv == 1);
                cfx::settings::SetInt("DebugView", dv);
                cfx::settings::SetBool("HudDebug", s.hudDebug);
            }
        }

        // 10. 性能引擎与高级诊断 (v4.1.0–v4.1.2)
        if (BeginMenuSection(api, "性能引擎与诊断 (v4.1.2 Performance & Diagnostics)", false)) {
            cfCheck("轻量特化着色器变体 (LightweightShaders · 推荐)##cf_lws", &s.lightweightShaders, "LightweightShaders", true,
                    "单通道模式下自动选用裁掉未启用特效的精简着色器（Color / ColorLUT / Detail / HDR）。");
            cfCheck("内部 FP16 高精度中间缓冲 (InternalFp16 · 推荐)##cf_fp16", &s.internalFp16, "InternalFp16", true,
                    "双通道/泛光路径使用 R16G16B16A16_FLOAT 中间纹理，减少色带与 HDR 精度损失。");
            const char* budgetNames[] = {
                "0 关闭", "1 0.2 ms (电竞)", "2 0.5 ms (性能)", "3 1.0 ms (均衡)", "4 2.0 ms (画质)", "5 不限"
            };
            int32_t gb = std::clamp(s.gpuBudgetMode, 0, 5);
            if (api->Combo && api->Combo("GPU 毫秒预算自动降级 (GpuBudget)##cf_gb", &gb, budgetNames, 6, nullptr)) {
                s.gpuBudgetMode = gb;
                cfx::settings::SetInt("GpuBudgetMode", gb);
            }
            cfTip("持续超出耗时预算时按步骤自动精简次要特效，优先保住基础调色与帧率。");
            cfCheck("sRGB 输入 (UNORM 通道)##cf_srgb", &s.srgbInput, "SrgbInput", false,
                    "仅用于输出为 sRGB 编码的 8-bit UNORM 游戏。");
            cfCheck("启用分阶段 GPU 时间戳计时##cf_gput", &s.gpuTiming, "GpuTiming", false,
                    "精确测量调色/泛光/合成各阶段毫秒耗时。");
            cfCheck("强制运行滤镜 (即使参数全中性)##cf_ff", &s.forceFilter, "ForceFilter", false,
                    "调试用途：关闭自动中性零开销旁路，强制执行滤镜管线。");
            if (api->TextDisabled) {
                char info[512];
                snprintf(info, sizeof(info), "上游版本：CameraFilters %s (D-PhoebeFOX)  |  配置文件：%s",
                         CFX_VERSION, cfx::settings::IniPath());
                api->TextDisabled(info);
            }
        }
    }
}
