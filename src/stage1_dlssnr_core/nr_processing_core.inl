// Included inside nr::dlssnr by the headless build. The call is synchronous on the NGX worker.
static thread_local const NrProcessing::Frame* two_radeon_nr_processing = nullptr;
static thread_local const NrProcessing::HdrPayload* two_radeon_nr_hdr = nullptr;
static thread_local const NrProcessing::LayerExtra* two_radeon_nr_layer_extra = nullptr;
static thread_local int two_radeon_nr_last_running_net = -1;
extern "C" __declspec(dllexport) void TwoRadeonNrSetLayerExtraV1(const NrProcessing::LayerExtra* extra) noexcept {
    two_radeon_nr_layer_extra = (extra && extra->size == sizeof(*extra) && extra->version == NrProcessing::kLayerExtraVersion)
        ? extra : nullptr;
}
extern "C" __declspec(dllexport) int TwoRadeonNrGetLastLayerNetV1(char* out, uint32_t cap) noexcept {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (two_radeon_nr_last_running_net >= 0 && two_radeon_nr_last_running_net < nr::kNetworkChoices) {
        std::snprintf(out, cap, "%s", nr::network_label(two_radeon_nr_last_running_net));
        return 1;
    }
    return 0;
}
extern "C" __declspec(dllexport) void TwoRadeonNrSetProcessingV1(const NrProcessing::Frame* frame) noexcept {
    if (frame && frame->size != sizeof(*frame)) {
        static thread_local uint32_t seen = UINT32_MAX;
        if (seen != frame->size) {
            nr::pe::log("[2RadeonNR] processing V1/011 size mismatch: got=%u expected=%u; ignoring frame parameters",
                        frame->size, unsigned(sizeof(*frame)));
            seen = frame->size;
        }
    }
    two_radeon_nr_processing = frame && frame->size == sizeof(*frame) &&
        (frame->mode == NrProcessing::Wilsjo2 || frame->mode == NrProcessing::RenoDx) ? frame : nullptr;
}
extern "C" __declspec(dllexport) void TwoRadeonNrSetHdrV1(const NrProcessing::HdrPayload* hdr) noexcept {
    if (hdr && (hdr->size != sizeof(*hdr) || hdr->version != NrProcessing::kHdrVersion)) {
        static thread_local bool warned = false;
        if (!warned) nr::pe::log("[2RadeonNR] HDR V%u size=%u expected V%u size=%u; ignoring payload",
            hdr->size >= 8 ? hdr->version : 0u, hdr->size, NrProcessing::kHdrVersion, unsigned(sizeof(*hdr)));
        warned = true;
    }
    two_radeon_nr_hdr = hdr && hdr->size == sizeof(*hdr) && hdr->version == NrProcessing::kHdrVersion ? hdr : nullptr;
}

extern "C" __declspec(dllexport) uint32_t TwoRadeonNrProcessingSize011() noexcept {
    return sizeof(NrProcessing::Frame);
}
extern "C" __declspec(dllexport) uint32_t TwoRadeonNrHdrSize011() noexcept {
    return sizeof(NrProcessing::HdrPayload);
}

// Verbatim Present encoding & white-point rules from DLSSNR-AMD 0.1.0-hotfix (MIT, Copyright (c) 2026 mochizuki0323)
// windows/src/pe/nr_asi_main.cpp:1957-2029, 7752-7763
static float two_radeon_nr_renodx_mod_white() {
    static ULONGLONG polled = 0;
    static float white = 0.f;
    static bool mod = false;
    static bool walked = false;
    static std::wstring reshade_dir;
    const ULONGLONG now = GetTickCount64();
    if (polled && now - polled < 1000) return white;
    polled = now;
    white = 0.f;
    if (!walked) {
        walked = true;
        mod = false;
        reshade_dir.clear();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
        if (snap == INVALID_HANDLE_VALUE) { walked = false; return white; }
        MODULEENTRY32W me{};
        me.dwSize = sizeof me;
        for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
            std::wstring n = me.szModule;
            for (wchar_t& c : n) c = wchar_t(std::towlower(c));
            mod |= n.rfind(L"renodx-", 0) == 0 && n.find(L".addon") != std::wstring::npos;
            if (n == L"reshade64.dll" || n == L"reshade32.dll" || GetProcAddress(me.hModule, "ReShadeRegisterAddon")) {
                std::wstring path = me.szExePath;
                reshade_dir = path.substr(0, path.find_last_of(L"\\/"));
            }
        }
        CloseHandle(snap);
    }
    if (!mod) return white;
    std::wstring dir = reshade_dir;
    if (dir.empty()) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
    }
    const std::wstring ini = dir + L"\\ReShade.ini";
    wchar_t type[32] = {}, nits[32] = {};
    GetPrivateProfileStringW(L"renodx-preset1", L"ToneMapType", L"0", type, 32, ini.c_str());
    GetPrivateProfileStringW(L"renodx-preset1", L"ToneMapGameNits", L"0", nits, 32, ini.c_str());
    const float t = std::wcstof(type, nullptr), g = std::wcstof(nits, nullptr);
    if (t != 0.f && g >= 48.f && g <= 10000.f) white = g;
    return white;
}

static float two_radeon_nr_present_white_of(const nr::renodx::Settings& rs, float windows) {
    const float mod = rs.present_white_source == 0 ? two_radeon_nr_renodx_mod_white() : 0.f;
    return rs.present_white_nits > 0.f ? rs.present_white_nits : mod > 0.f ? mod : windows > 0.f ? windows : rs.diffuse_white_nits;
}

static uint32_t two_radeon_nr_present_encoding(const nr::renodx::Settings& s, int space, bool space_set, DXGI_FORMAT format) {
    const bool float_format = format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!space_set) space = float_format ? int(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) : int(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    const uint32_t automatic = space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? 1u
                               : space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? 2u
                               : space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? 3u : 0u;
    uint32_t e = s.present_encoding;
    if (e != 0 && automatic != 0 &&
        ((e == 2 && format != DXGI_FORMAT_R10G10B10A2_UNORM && !float_format) || (e == 3 && !float_format))) {
        if (s.frame_reuse) return 0;
        e = automatic;
    }
    if (e == 0) e = automatic;
    if (e == 2) return format == DXGI_FORMAT_R10G10B10A2_UNORM || float_format ? 2u : 0u;
    if (e == 3) return float_format ? 3u : 0u;
    return e == 1 ? 1u : 0u;
}

static uint32_t two_radeon_nr_w2_present_encoding(int space, bool space_set, DXGI_FORMAT format, bool extended_sdr = false) {
    const int s = space_set ? space
                            : int(format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                          : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    const bool b8or10 = format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                        format == DXGI_FORMAT_R10G10B10A2_UNORM;
    if (extended_sdr && s == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        (format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R16G16B16A16_UNORM || format == DXGI_FORMAT_R11G11B10_FLOAT)) return 1u;
    return s == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? (format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 3u : 0u)
           : s == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? (b8or10 ? 2u : 0u)
           : s == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? ((b8or10 || format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R11G11B10_FLOAT) ? 1u : 0u) : 0u;
}

// The two upstream stages share the Fast method identifiers and parameter layout.
template <class Settings>
static void two_radeon_nr_processing_fast(Settings& s, const NrProcessing::Fast& fast) {
    if (fast.method < 0 || fast.method > 4) return;
    s.passes_mode = 1;
    s.fast_method = uint32_t(fast.method);
    s.fast_interleaved_passes = fast.ilPasses;
    s.fast_interleaved_preset = fast.ilPreset;
    s.fast_interleaved_depth_disocclusion = fast.ilDepthDisocclusion != 0;
    s.fast_edit_strength = fast.editStrength;
    if (fast.method >= 1 && fast.method <= 3) {
        const int i = fast.method - 1;
        s.fast_passes[i] = fast.passes;
        s.fast_halo_limit[i] = fast.haloLimit != 0;
        s.fast_fine[i] = fast.fine;
    }
}

static void two_radeon_nr_apply_renodx_extra(nr::renodx::Settings& s) {
    const auto* e = two_radeon_nr_layer_extra;
    if (!e) return;
    s.unlock_passes = e->unlockPasses != 0u;
    const uint32_t maxP = s.unlock_passes ? nr::renodx::kMaxUnlockedPasses : 4u;
    s.passes = std::clamp(e->legacyPasses, 1u, maxP);
    if (e->passesMode == 0u) s.passes_mode = 0u;
    for (int k = 0; k < 3; ++k) {
        s.pass_follow[k] = e->passFollow[k] != 0u;
        s.pass_intensity[k] = std::clamp(e->passIntensity[k], 0.0f, 2.0f);
        s.pass_style[k] = e->passStyle[k] <= 2u ? e->passStyle[k] : 0u;
        s.pass_local_tone[k] = std::clamp(e->passLocalTone[k], 0.0f, 2.0f);
        s.pass_local_structure[k] = std::clamp(e->passLocalStruct[k], 0.0f, 2.0f);
        s.pass_skin_structure[k] = std::clamp(e->passSkinStruct[k], -1.0f, 1.0f);
        s.pass_auto_mask[k] = e->passAutoMask[k] != 0u;
    }
    s.debug_view = std::min(e->debugView, 3u);
}

static void two_radeon_nr_apply_wilsjo2_extra(nr::wilsjo2::Settings& s) {
    const auto* e = two_radeon_nr_layer_extra;
    if (!e) return;
    s.unlock_passes = e->unlockPasses != 0u;
    const uint32_t maxP = s.unlock_passes ? nr::wilsjo2::kMaxPasses : 4u;
    s.passes = std::clamp(e->legacyPasses, 1u, maxP);
    if (e->passesMode == 0u) s.passes_mode = 0u;
    for (uint32_t k = 1; k < nr::wilsjo2::kMaxPasses; ++k) s.pass[k] = {};
    for (int k = 0; k < 3; ++k) {
        if (e->passFollow[k] != 0u) continue;
        nr::wilsjo2::PassOverride po{};
        po.has_intensity = po.has_style = po.has_local_tone = po.has_local_structure = po.has_skin_structure = po.has_auto_mask = true;
        po.intensity = std::clamp(e->passIntensity[k], 0.0f, 2.0f);
        po.style = e->passStyle[k] <= 2u ? e->passStyle[k] : 0u;
        po.local_tone = std::clamp(e->passLocalTone[k], 0.0f, 2.0f);
        po.local_structure = std::clamp(e->passLocalStruct[k], 0.0f, 2.0f);
        po.skin_structure = std::clamp(e->passSkinStruct[k], -1.0f, 1.0f);
        po.auto_mask = e->passAutoMask[k] != 0u;
        s.pass[k + 1] = po;
        if (k == 2) {
            for (uint32_t j = 4; j < maxP; ++j) s.pass[j] = po;
        }
    }
    s.debug_view = std::min(e->debugView, 3u);
    s.show_skin_mask = e->showSkinMask != 0u;
}

struct TwoRadeonNrProcessingSettings {
    nr::wilsjo2::Settings wilsjo2;
    nr::pe::RenoDXConfig renodx;
};

static const TwoRadeonNrProcessingSettings& two_radeon_nr_processing_settings() {
    static thread_local NrProcessing::Frame last{};
    static thread_local TwoRadeonNrProcessingSettings settings{};
    const auto& frame = *two_radeon_nr_processing;
    if (last.mode == frame.mode && last.values == frame.values) return settings;
    last = frame;
    settings = {};
    const bool wilsjo2 = frame.mode == NrProcessing::Wilsjo2;
    const std::size_t begin = wilsjo2 ? 0 : NrProcessing::firstRenoDx;
    const std::size_t end = wilsjo2 ? NrProcessing::firstRenoDx : frame.values.size();
    for (std::size_t i = begin; i < end; ++i) {
        const auto& key = NrProcessing::keys[i];
        const float value = NrProcessing::Clamp(key, frame.values[i]);
        std::string text = key.kind == NrProcessing::kFloat ? std::to_string(value) : std::to_string(int(value));
        if (wilsjo2) {
            nr::wilsjo2::parse_key(settings.wilsjo2, key.name, text);
        } else {
            std::string name = key.name;
            for (char& c : name) if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
            nr::pe::parse_renodx_key(settings.renodx, name, text);
        }
    }
    return settings;
}
