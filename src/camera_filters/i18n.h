// CameraFilters - UI strings (English / Simplified Chinese / Japanese).
// Traditional Chinese is generated from the Simplified table with the Windows
// LCMapStringEx Traditional mapping, so every string stays in sync.
#pragma once

namespace cfx {
namespace i18n {

enum class Lang {
    Auto = 0,
    English = 1,
    Chinese = 2,
    Japanese = 3,
    Traditional = 4,
};

// All menu strings as enum keys. The tables live in i18n.cpp.
enum class Key {
    Title,
    EnableFilters,
    EnableTooltip,
    PresetSection,
    PresetPick,
    PresetNatural,
    PresetRealistic,
    PresetWarm,
    PresetCool,
    PresetVivid,
    PresetVintage,
    PresetBW,
    PresetCustom,
    PresetTooltip,
    ColorSection,
    Exposure,
    Temperature,
    Tint,
    Brightness,
    Contrast,
    Saturation,
    Gamma,
    SharpenSection,
    SharpenAmount,
    SharpenRadius,
    SharpenTooltip,
    VignetteSection,
    VignetteStrength,
    VignetteRadius,
    VignetteColor,
    GrainSection,
    GrainAmount,
    GrainTooltip,
    BloomSection,
    BloomEnable,
    BloomThreshold,
    BloomIntensity,
    BloomRadius,
    DofSection,
    DofEnable,
    DofStrength,
    DofFocusX,
    DofFocusY,
    DofFocusRadius,
    DofBlurScale,
    DofTooltip,
    LutSection,
    LutPath,
    LutReload,
    LutClear,
    LutTooltip,
    LutLoaded,
    LutLoadFailed,
    LutCleared,
    OtherSection,
    SaveSettings,
    SaveDone,
    ResetDefaults,
    ResetDone,
    StatusHooked,
    StatusNoSwapchain,
    StatusD3D11Only,
    ApiLabel,
    MenuHint,
    MenuHintPlugin,
    KeyCount,
};

// String for a key in the selected language (English if no CJK font is active).
const char* Tr(Key key);

// Inline localization for labels added after the original table.
const char* Tr3(const char* en, const char* zh, const char* ja);

Lang Language();
void SetLanguage(Lang lang);

// Set by the menu/tab: false keeps everything English so missing-glyph boxes
// never appear (e.g. OptiScaler's font is still Latin-only).
void SetCjkAvailable(bool available);
bool CjkAvailable();

Lang DetectSystemLanguage();

} // namespace i18n
} // namespace cfx
