#pragma once

// Included by the DX12 and Vulkan worker builds after the common INI helpers.
struct NrNetworkMenuState {
    int model = 0;
    int silverLayers = 3;
    int smallLayers = 0;
    bool qualityWriteFailed[2]{};
    int residency = 0;
    int precision = 0;
    bool styleGrade = true;
    bool styleAcceleration = true;
    bool motionWithoutDepth = true;
    bool memoryGuard = false;
};

static constexpr const char* kNrModels010[] = {
    "CC_SMALL_FP8_OPTIMIZED", "CC_SMALL_FP8",
    "CC_SILVER_AARDWOLD_OPTIMIZED", "CC_SILVER_AARDWOLD",
};
static constexpr const char* kNrModelLabels010[] = {
    "FP8 轻量优化版 (CC_SMALL_FP8_OPTIMIZED)",
    "FP8 标准轻量版 (CC_SMALL_FP8)",
    "Silver 精细优化版 (CC_SILVER_AARDWOLD_OPTIMIZED)",
    "Silver 精细完全版 (CC_SILVER_AARDWOLD)",
};
static constexpr const char* kNrResidency[] = {"auto", "resident", "offload", "minimal"};
static constexpr const char* kNrResidencyLabels[] = {
    "自动按需置换 (auto)",
    "常驻显存 (resident)",
    "卸载至内存 (offload)",
    "最小显存占用 (minimal)",
};

static NrNetworkMenuState ReadNrNetworkMenu() {
    NrNetworkMenuState s;
    std::string ini, value;
    if (!IniReadAll(ModuleDir() + "dlssnr-amd.ini", ini)) return s;
    const auto layers = [&](const char* section, const char* key, int fallback) {
        if (!IniGetValue(ini, section, key, value)) return fallback;
        static constexpr const char* words[] = {"quality", "balanced", "performance", "ultra performance", "experimental ultra performance"};
        for (int i = 0; i < 5; ++i)
            if (_stricmp(value.c_str(), words[i]) == 0 || value == std::to_string(i)) return i;
        if (_stricmp(value.c_str(), "experimental") == 0 || _stricmp(value.c_str(), "experimental ultra") == 0 ||
            _stricmp(value.c_str(), "ultra-new") == 0) return 4;
        return fallback;
    };
    const auto flag = [&](const char* key, bool fallback) {
        if (!IniGetValue(ini, "Network", key, value)) return fallback;
        return value != "0" && _stricmp(value.c_str(), "false") != 0 &&
               _stricmp(value.c_str(), "off") != 0 && _stricmp(value.c_str(), "no") != 0;
    };
    if (IniGetValue(ini, "Network", "Model", value)) {
        const auto models = kNrModels010;
        for (int i = 0; i < 4; ++i) if (_stricmp(value.c_str(), models[i]) == 0) s.model = i;
    }
    s.silverLayers = layers(kNrModels010[2], "Layers", layers("Network", "OptimizedLayers", s.silverLayers));
    s.smallLayers = layers(kNrModels010[0], "Layers", s.smallLayers);
    if (IniGetValue(ini, "Network", "Residency", value)) {
        for (int i = 0; i < 4; ++i) if (_stricmp(value.c_str(), kNrResidency[i]) == 0) s.residency = i;
    }
    if (IniGetValue(ini, "Network", "History Precision", value)) {
        s.precision = value == "32" || _stricmp(value.c_str(), "fp32") == 0 ||
                      _stricmp(value.c_str(), "rgba32f") == 0 ? 1 : 0;
    }
    s.styleGrade = flag("Style Grade", true);
    s.styleAcceleration = flag("Style Grade Acceleration", true);
    s.motionWithoutDepth = flag("Motion Without Depth", true);
    s.memoryGuard = flag("Memory Guard", false);
    return s;
}

// Model families use the core's network IDs, not the order of the global combo.
static int NrMenuFamily(int id) {
    switch (id) {
    case 4: case 5: case 6: return 2;
    case 7: case 8: return 3;
    default: return id;
    }
}

static bool NrMenuStatus(TwoRadeonNrStatus& status) {
    if (!NgxBackendGetCoreStatus(status)) return false;
    // Before session creation the export succeeds with an empty status.
    return (status.flags & (kTwoRadeonNrRdn3 | kTwoRadeonNrRdn4)) != 0;
}

struct NrMenuChoices {
    // Five layer entries at most, plus a non-selectable saved-value placeholder.
    const char* labels[6]{};
    int values[6]{};
    int count = 0;

    void add(const char* label, int value) {
        labels[count] = label;
        values[count++] = value;
    }

    template<class Combo>
    bool select(Combo combo, const char* label, int current, int& result) const {
        if (!count) return false;
        int index = 0;
        while (index < count && values[index] != current) ++index;
        const char* items[6]{};
        for (int i = 0; i < count; ++i) items[i] = labels[i];
        const bool missing = index == count;
        if (missing) items[count] = "原设置不可用，请重新选择";
        if (!combo(label, index, items, count + int(missing)) || index < 0 || index >= count)
            return false;
        result = values[index];
        return result != current;
    }
};

static NrMenuChoices NrMenuLevels(const TwoRadeonNrStatus& status, int family) {
    static constexpr const char* labels[] = {
        "质量 (Quality)", "均衡 (Balanced)", "性能 (Performance)", "超级性能 (Ultra Performance)"};
    static constexpr int silver[] = {4, 2, 5, 6};
    static constexpr int fp8Ids[] = {3, -1, 7, 8};
    NrMenuChoices choices;
    // Mixed installs can advertise RDNA3 packs even on an RDNA4 worker.
    const int limit = (status.flags & kTwoRadeonNrRdn4) ? 1 : 4;
    for (int level = 0; level < limit; ++level) {
        const int id = family == 2 ? silver[level] : fp8Ids[level];
        if (id >= 0 && !(status.unavailableModels & (1u << id))) choices.add(labels[level], level);
    }
    return choices;
}

static NrMenuChoices NrMenuModels(const TwoRadeonNrStatus& status, bool layer) {
    static constexpr int globalOrder[] = {3, 0, 2, 1};
    static constexpr int labelIndex[] = {1, 3, 2, 0};
    NrMenuChoices choices;
    if (layer) choices.add("[跟随全局模型]", -1);
    for (int i = 0; i < 4; ++i) {
        const int family = layer ? i : globalOrder[i];
        const bool available = family >= 2 ? NrMenuLevels(status, family).count != 0
                                           : !(status.unavailableModels & (1u << family));
        if (available) choices.add(kNrModelLabels010[labelIndex[family]], layer ? family : i);
    }
    return choices;
}

template <typename Combo, typename Checkbox, typename Slider, typename Note, typename Button>
static void DrawNrNetworkMenu(Combo combo, Checkbox checkbox, Slider slider, Note note, Button button) {
    const bool updated = NgxBackendHas010();
    static NrNetworkMenuState s = ReadNrNetworkMenu();
    if (button("重读网络设置")) s = ReadNrNetworkMenu();
    TwoRadeonNrStatus status{};
    const bool ready = updated && NrMenuStatus(status);
    if (ready) {
        char line[256];
        snprintf(line, sizeof(line), "实际模型 %s　请求 %s%s",
                 status.running[0] ? status.running : "等待首帧",
                 status.requested[0] ? status.requested : "—",
                 (status.flags & kTwoRadeonNrBuilding) ? "（构建中）" : "");
        note(line);
        if (status.reason[0]) note(status.reason);
    }
    const auto put = [&](const char* section, const char* key, const std::string& value) {
        if (IniSetValue(section, key, value)) return true;
        note("保存 dlssnr-amd.ini 失败");
        return false;
    };
    if (!ready) {
        note("等待核心返回可用模型，暂不能切换模型和档位。");
    } else {
        const auto models = NrMenuModels(status, false);
        int model = s.model;
        if (!models.count) note("当前没有可用模型，请检查模型资源。");
        if (models.select(combo, "NR 网络模型", s.model, model) &&
            put("Network", "Model", kNrModels010[model])) s.model = model;

        if (s.model == 0 || s.model == 2) {
            const bool silver = s.model == 2;
            const auto levels = NrMenuLevels(status, silver ? 2 : 3);
            int& saved = silver ? s.silverLayers : s.smallLayers;
            if (levels.count && (status.flags & kTwoRadeonNrRdn4)) {
                note(silver ? "Silver 优化 · 固定质量档" : "FP8 优化 · 固定质量档");
                // Repair stale requests once. Reloading the settings allows a retry.
                bool& failed = s.qualityWriteFailed[silver ? 1 : 0];
                if (saved != 0 && !failed) {
                    if (put(kNrModels010[s.model], "Layers", "0")) saved = 0;
                    else failed = true;
                }
                if (failed) note("质量档未保存，请检查配置文件权限后重读网络设置。");
            } else if (levels.count == 1) {
                note(silver ? "Silver 优化 · 固定模型" : "FP8 优化 · 固定模型");
            } else if (levels.count > 1) {
                if (!silver && saved == 1) saved = 0; // RDNA3 FP8 has no balanced tier.
                int level = saved;
                if (levels.select(combo, silver ? "Silver 优化档位" : "FP8 优化档位", saved, level) &&
                    put(kNrModels010[s.model], "Layers", std::to_string(level))) saved = level;
            }
        }
    }
    int res = s.residency;
    if (combo("模型显存驻留", res, kNrResidencyLabels, 4) && res >= 0 && res < 4 &&
        put("Network", "Residency", kNrResidency[res])) s.residency = res;
    static constexpr const char* precisions[] = {"16 位浮点 (RGBA16F)", "32 位浮点 (RGBA32F)"};
    int precision = s.precision;
    if (combo("时域历史精度", precision, precisions, 2) &&
        put("Network", "History Precision", precision == 0 ? "16" : "32")) s.precision = precision;
    const auto flag = [&](const char* label, const char* key, bool& target) {
        bool checked = target;
        if (checkbox(label, checked) && put("Network", key, checked ? "1" : "0")) target = checked;
    };
    flag("风格后分级", "Style Grade", s.styleGrade);
    if (ready && s.styleGrade && (status.flags & kTwoRadeonNrRdn4))
        flag("风格后分级加速 (RDNA4)", "Style Grade Acceleration", s.styleAcceleration);
    flag("历史采样仅用当前像素动态矢量（重启生效）", "Motion Without Depth", s.motionWithoutDepth);
    if (NgxBackendHasOutputStatus()) flag("显存保护 (低显存防爆)", "Memory Guard", s.memoryGuard);
    if (updated) {
        bool pre = g_nrPreHistory.load(std::memory_order_relaxed);
        float post = g_nrPostHistory.load(std::memory_order_relaxed);
        bool noise = g_nrNewNoise.load(std::memory_order_relaxed);
        if (checkbox("网络输入读取前帧历史", pre)) g_nrPreHistory.store(pre, std::memory_order_relaxed);
        if (slider("网络输出历史混合", post, 0.0f, 1.0f)) g_nrPostHistory.store(post, std::memory_order_relaxed);
        if (checkbox("每帧更新网络噪声种子", noise)) g_nrNewNoise.store(noise, std::memory_order_relaxed);
    }
    float mvX = g_nrMvMultiplierX.load(std::memory_order_relaxed);
    float mvY = g_nrMvMultiplierY.load(std::memory_order_relaxed);
    if (slider("NR 动态矢量 X 倍率", mvX, -2.0f, 2.0f)) g_nrMvMultiplierX.store(mvX, std::memory_order_relaxed);
    if (slider("NR 动态矢量 Y 倍率", mvY, -2.0f, 2.0f)) g_nrMvMultiplierY.store(mvY, std::memory_order_relaxed);
    static constexpr const char* depthModes[] = {"跟随游戏", "正向 Z", "反向 Z"};
    int depthMode = g_nrDepthMode.load(std::memory_order_relaxed);
    if (combo("NR 深度方向", depthMode, depthModes, 3))
        g_nrDepthMode.store(depthMode, std::memory_order_relaxed);
    bool required = g_nrRequireBMotion.load(std::memory_order_relaxed);
    if (checkbox("B 形态缺少动态矢量时旁路 NR", required))
        g_nrRequireBMotion.store(required, std::memory_order_relaxed);
}
