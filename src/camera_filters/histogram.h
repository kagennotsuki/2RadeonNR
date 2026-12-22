// CameraFilters - HDR luminance histogram (thread-safe ring).
#pragma once

namespace cfx {
namespace histogram {

constexpr int kBins = 64;
constexpr float kMinLog2 = -10.0f; // paper-white-relative
constexpr float kMaxLog2 = 6.0f;

// Submit a small set of linear, paper-white-relative luminance samples.
void SubmitLuma(const float* luma, int count, bool exposureInput = false);

// Copy the latest bins (raw counts). Returns false until the first frame.
bool Get(float* out, int count);
// Average log2 luminance from the current bins (paper-white-relative).
bool AverageLog2(float* out);
// Percentile (0..1) of the log2 luminance distribution. A median is more
// robust than the mean when a bright sky/HUD occupies part of the frame.
bool PercentileLog2(float percentile, float* out);
// Auto exposure consumes the source/input histogram separately from the
// optional output histogram shown in the UI.
bool PercentileLog2Input(float percentile, float* out);
// Compact one-line sparkline for the OptiScaler tab.
void BuildAscii(char* out, int width, const float* bins, int count);

void Reset();

} // namespace histogram
} // namespace cfx
