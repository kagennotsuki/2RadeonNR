// Display controls shared by UE LUT profiles. No game name or renderer state.
#pragma once
#include <algorithm>
#include <string>
#include "filter.h"

namespace cfx::uehdr {
// Shared by LUT replay, presentation and both menus. Manual targets are
// limited by the panel, but 1000 is a valid manual target like any other.
inline float ResolvePeak(float target, bool automatic, float panel)
{
    if (!(target >= 100 && target <= 4000)) target = 1000;
    if (!(panel >= 100 && panel <= 10000)) return target;
    return std::min(panel, automatic ? 4000.f : target);
}

inline bool ValidVersion(const std::string& version)
{
    if (version.empty() || (version[0] != '4' && version[0] != '5')) return false;
    unsigned components = 1;
    for (size_t i=1; i<version.size(); ++i) {
        if (version[i] == '.') {
            if (++components > 3 || i+1 == version.size() || version[i-1] == '.') return false;
        } else if (components == 1 || version[i] < '0' || version[i] > '9') return false;
    }
    return true;
}

inline bool MatchesVersion(const std::string& version, const std::string& rule)
{
    if (!ValidVersion(version)) return false;
    return rule.empty() || (ValidVersion(rule) && (version == rule || version.rfind(rule + ".",0)==0));
}

template<class Read>
void ApplyDisplay(Settings& s, const Read& val)
{
    if (s.enabled) {
        s.ueDisplay = true;
        s.ueAutoPeak = val("ueAutoPeak",0.0)>=.5;
        s.ueUiWhite = static_cast<float>(val("toneMapUINits",203.0));
        s.ueColorSpace = static_cast<int>(val("colorGradeColorSpace",0.0)+0.5);
        const float amount = static_cast<float>(val("colorGradeStrength", 1.0));
        s.exposure *= amount;
        s.shadows *= amount;
        s.highlights *= amount;
        s.contrast = 1.0f + amount * (s.contrast - 1.0f);
        s.saturation = 1.0f + amount * (s.saturation - 1.0f);
        s.ueHighlightSat = 1.0f + amount * (static_cast<float>(val("colorGradeHighlightSaturation", 1.0)) - 1.0f);
        s.renoDrtDechroma = amount * static_cast<float>(val("colorGradeBlowout", 0.0));
        s.renoDrtFlare = amount * static_cast<float>(val("colorGradeFlare", 0.0));
        s.renoDrtWhiteClip = static_cast<float>(val("renoDrtWhiteClip", 0.0));
        s.ueHudGain = static_cast<float>(val("hudGain", 1.0));
        s.ueSubtitleOffset = static_cast<float>(val("subtitleOffset",0.0));
        s.ueTextGain = static_cast<float>(val("subtitleGain", 1.0));
    }
    if (s.hdrPeakNits >= 100) s.hdrPaperWhite = std::min(s.hdrPaperWhite, s.hdrPeakNits);
    s.saturation = std::min(s.saturation, 1.0f + 0.5f * std::max(0.0f, s.saturation - 1.0f));
    // The profile's tone-map settings above drive the present
    // pass (the UE Extended swap-chain pass role). Neutralize the
    // generic CameraFilters SDR->HDR extras so they do not stack
    // on top of RenoDRT: stacking them made the image look
    // over-contrasted/oversaturated and shimmer at high values.
    if (s.ueToneMapped) {
        // UE already executed the full RenoDX pass on this volume.
        s.toneCurve=0;
        s.exposure=s.shadows=s.highlights=0;
        s.contrast=s.saturation=s.ueHighlightSat=1;
    }
    s.hdrLocal = 0.0f;
    s.hdrBlack = 0.0f;
    s.hdrBoost = 1.0f;
    s.gamutExpand = 0.0f;
    s.autoHdrStrength = 0.0f;
}
} // namespace cfx::uehdr
