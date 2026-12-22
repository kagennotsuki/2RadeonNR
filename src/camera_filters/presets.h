// Shared preset table for the standalone menu and the OptiScaler tab.
// Keeping one copy here prevents the two menus from drifting apart.
#pragma once

#include "i18n.h"

namespace cfx {

struct Preset {
    i18n::Key name;
    float exposure, temperature, tint, brightness, contrast, saturation, gamma;
    float sharpen, vignette, grain;
    // RenoDX-inspired grade extensions. Neutral values keep every built-in
    // look identical to the previous release; Custom stores its own values.
    float highlights, shadows, midtoneContrast, hueShift;
};

// Looks tuned against the current slider mapping. These are ordinary UI
// values: what the sliders show is what the preset applies. The targets below
// are chosen to stay harmonious after the CPU-side easing (exposure 0.5x,
// brightness 0.15x, contrast 0.40x, saturation 0.75x above 1.0).
inline constexpr Preset kPresets[] = {
    // Default: exactly neutral; picking it removes the previous look.
    { i18n::Key::PresetPick, 0.00f, 0.00f, 0.00f, 0.00f, 1.00f, 1.00f, 1.00f, 0.00f, 0.00f, 0.00f,
      0.00f, 0.00f, 1.00f, 0.00f },
    // Natural / 自然: a little more vivid and crisp, neutral white balance.
    // Effective: +0.03 EV, contrast 1.08, saturation 1.21, light sharpening.
    { i18n::Key::PresetNatural, 0.05f, 0.02f, 0.00f, 0.00f, 1.20f, 1.28f, 1.00f, 0.20f, 0.00f, 0.00f,
      0.00f, 0.00f, 1.00f, 0.00f },
    // Realistic / 写实: slightly desaturated and clean. Effective: contrast
    // 1.04, saturation 0.87, light sharpening.
    { i18n::Key::PresetRealistic, 0.00f, 0.00f, 0.00f, 0.00f, 1.10f, 0.82f, 1.00f, 0.15f, 0.00f, 0.00f,
      0.00f, 0.00f, 1.00f, 0.00f },
    // Warm / 暖阳: golden hour, gentle lift, soft vignette. Effective:
    // +0.10 EV, contrast 1.06, saturation 1.11.
    { i18n::Key::PresetWarm, 0.20f, 0.20f, 0.01f, 0.00f, 1.15f, 1.15f, 1.00f, 0.15f, 0.22f, 0.00f,
      0.06f, -0.02f, 1.00f, 0.02f },
    // Cool / 冷调: blue hour, neutral exposure, a touch of teal. Effective:
    // contrast 1.07, saturation 1.08.
    { i18n::Key::PresetCool, 0.00f, -0.20f, -0.02f, 0.00f, 1.18f, 1.10f, 1.00f, 0.12f, 0.18f, 0.00f,
      0.02f, 0.04f, 1.00f, -0.03f },
    // Vivid / 鲜艳: stronger color and contrast, clean and slightly warm.
    // Effective: contrast 1.15, saturation 1.35.
    { i18n::Key::PresetVivid, 0.08f, 0.03f, 0.00f, 0.00f, 1.38f, 1.47f, 1.00f, 0.20f, 0.08f, 0.00f,
      0.10f, 0.00f, 1.03f, 0.00f },
    // Vintage / 复古: faded film look, lower contrast and saturation, warm
    // shadows, gentle grain. Effective: contrast 0.94, saturation 0.78.
    { i18n::Key::PresetVintage, -0.04f, 0.10f, 0.02f, -0.10f, 0.85f, 0.78f, 1.04f, 0.05f, 0.35f, 0.12f,
      -0.06f, 0.12f, 0.98f, -0.04f },
    // Black & White / 黑白: grayscale with a contrast lift and light grain.
    { i18n::Key::PresetBW, 0.04f, 0.00f, 0.00f, 0.00f, 1.35f, 0.00f, 1.00f, 0.25f, 0.25f, 0.08f,
      0.08f, 0.00f, 1.04f, 0.00f },
    // Custom / 自定义: placeholder. ApplyPreset loads the saved Custom* keys.
    { i18n::Key::PresetCustom, 0.00f, 0.00f, 0.00f, 0.00f, 1.00f, 1.00f, 1.00f, 0.00f, 0.00f, 0.00f,
      0.00f, 0.00f, 1.00f, 0.00f },
};

inline constexpr int kPresetCount = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));

} // namespace cfx
