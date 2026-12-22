#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <string_view>

namespace NrProcessing {
enum Mode : std::uint32_t { Current, Wilsjo2, RenoDx };
enum Kind { kBool, kUint, kFloat };
struct Key {
    const char* name;
    Kind kind;
    unsigned decimals;
    float lo, hi, def;
    const char* group;
    const char* label;
    const char* help;
    const char* items;
};

// Menu metadata from DLSSNR-AMD 0.1.0-hotfix (MIT, Copyright (c) 2026 mochizuki0323).
// windows/src/ui/nr_wilsjo2_keys.hpp and windows/src/core/nr_renodx_keys.hpp
inline constexpr Key keys[] = {
    {"TransferStrength", kFloat, 2, 0.0f, 2.0f, 1.0f, "Composition", "细节强度", "TransferStrength：保留多少神经网络生成的细节变化。", nullptr},
    {"ColourStrength", kFloat, 2, 0.0f, 2.0f, 1.0f, "Composition", "色彩强度", "ColourStrength：保留多少神经网络生成的色彩变化。", nullptr},
    {"MaxRatio", kFloat, 2, 1.0f, 8.0f, 2.0f, "Composition", "高光保护上限", "MaxRatio：单像素亮度向亮或向暗允许变化的最大倍率。", nullptr},
    {"ReversibleMode", kUint, 0, 0.0f, 4.0f, 0.0f, "Composition", "HDR 映射与合成方式", "ReversibleMode：网络读取 HDR 时使用的色调映射曲线，以及输出是叠加回原图还是直接替换原图。", "柔和膝部 (Soft knee)\0Neutwo (全段平滑)\0Neutwo 替换模式\0混合曲线 (Hybrid)\0Hybrid 替换模式\0"},
    {"ReplaceDetailStrength", kFloat, 2, 0.0f, 2.0f, 0.0f, "Composition", "替换模式锐度恢复", "ReplaceDetailStrength：在 Neutwo / Hybrid 替换模式下恢复的细节强度。", nullptr},
    {"SkinProtection", kBool, 0, 0.0f, 0.0f, 0.0f, "Skin and environment", "肤色保护", "SkinProtection：在人物肤色区域减弱网络修改强度。", nullptr},
    {"SkinDetail", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "肤色细节", "SkinDetail：启用肤色保护时保留的皮肤细节修改强度。", nullptr},
    {"SkinColour", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "肤色色彩", "SkinColour：启用肤色保护时保留的皮肤色彩修改强度。", nullptr},
    {"EnvironmentDetail", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "环境细节", "EnvironmentDetail：启用肤色保护时非皮肤区域的细节修改强度。", nullptr},
    {"EnvironmentColour", kFloat, 2, 0.0f, 1.0f, 1.0f, "Skin and environment", "环境色彩", "EnvironmentColour：启用肤色保护时非皮肤区域的色彩修改强度。", nullptr},
    {"NRColorStrength", kFloat, 2, 0.0f, 1.0f, 1.0f, "Composition", "色彩强度", "NRColorStrength：HDR 下控制 NR 总改变量，SDR 下控制 NR 色彩改变量。", nullptr},
    {"NRTransferStrength", kFloat, 2, 0.0f, 1.0f, 1.0f, "Composition", "传递强度", "NRTransferStrength：控制 HDR10 帧以及 HDR 黑位恢复的传递强度。", nullptr},
    {"NRChromaClamp", kFloat, 2, 0.25f, 2.0f, 1.0f, "Composition", "色度钳位 (档位)", "NRChromaClamp：限制 NR 在 HDR 帧中可移动色彩的最大幅度（档位）。", nullptr},
    {"NRTransferMode", kUint, 0, 0.0f, 1.0f, 0.0f, "Composition", "传递模式", "NRTransferMode：选择有界比率或一致亮度残差传递方式。", "有界比率 (Bounded ratio)\0一致传递 (Consistent)\0"},
    {"NRStyleHighlightGuard", kFloat, 2, 0.0f, 2.0f, 0.0f, "Composition", "高光保护 (档位)", "NRStyleHighlightGuard：限制高光区修改幅度；0 = 关闭。", nullptr},
    {"NRDetailStability", kUint, 0, 0.0f, 2.0f, 1.0f, "Composition", "细节稳定性", "NRDetailStability：在连续帧之间平滑 NR 的细节变化，缓解闪烁。", "自动\0关闭\0始终开启\0"},
    {"NRLookMode", kBool, 0, 0.0f, 0.0f, 0.0f, "Adjust NR's look", "开启外观调整", "NRLookMode：实时重塑 NR 输出观感；关闭则保持原样。", nullptr},
    {"NRLookStrength", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "编辑强度", "NRLookStrength：整体缩放观感调整的修改强度。", nullptr},
    {"NRLookBrighten", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "提亮", "NRLookBrighten：增强 NR 带来的画面提亮变化。", nullptr},
    {"NRLookDarken", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "压暗", "NRLookDarken：增强 NR 带来的画面压暗变化。", nullptr},
    {"NRLookColour", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "色彩", "NRLookColour：调整观感处理中的色彩鲜艳度。", nullptr},
    {"NRLookHue", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "色相偏移", "NRLookHue：控制观感处理中的色相变化保留比例。", nullptr},
    {"NRLookShadows", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "阴影权重", "NRLookShadows：观感调整在暗部阴影区域的权重。", nullptr},
    {"NRLookMidtones", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "中间调权重", "NRLookMidtones：观感调整在中间调区域的权重。", nullptr},
    {"NRLookHighlights", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "高光权重", "NRLookHighlights：观感调整在高光区域的权重。", nullptr},
    {"NRLookMaxBrighten", kFloat, 2, 0.0f, 4.0f, 0.0f, "Adjust NR's look", "最大提亮 (档位)", "NRLookMaxBrighten：允许像素提亮的最大档位上限；0 = 不限制。", nullptr},
    {"NRLookMaxDarken", kFloat, 2, 0.0f, 4.0f, 0.0f, "Adjust NR's look", "最大压暗 (档位)", "NRLookMaxDarken：允许像素压暗的最大档位上限；0 = 不限制。", nullptr},
    {"NRLookMaxColour", kFloat, 2, 0.0f, 2.0f, 0.0f, "Adjust NR's look", "最大色彩变化", "NRLookMaxColour：限制观感调整可改变色彩的最大幅度；0 = 不限制。", nullptr},
    {"NRLookTone", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "大尺度影调", "NRLookTone：控制大范围光影反差的改动强度。", nullptr},
    {"NRLookDetail", kFloat, 2, 0.0f, 2.0f, 1.0f, "Adjust NR's look", "精细细节", "NRLookDetail：控制高频纹理与微细节的改动强度。", nullptr},
    {"NRLookDetailRadius", kFloat, 2, 0.25f, 4.0f, 1.0f, "Adjust NR's look", "细节半径 (%)", "NRLookDetailRadius：高频细节分离的空间半径百分比。", nullptr},
    {"NRLookHalo", kFloat, 2, 0.0f, 1.0f, 0.0f, "Adjust NR's look", "光晕抑制", "NRLookHalo：抑制物体边缘周围产生的亮/暗光晕伪影。", nullptr},
    {"NRLookHaloBrightSide", kFloat, 2, 0.0f, 1.0f, 0.0f, "Adjust NR's look", "暗物边缘光晕抑制", "NRLookHaloBrightSide：抑制暗色物体紧邻亮背景处的亮边光晕。", nullptr},
    {"NRLookStabilize", kUint, 0, 0.0f, 2.0f, 0.0f, "Adjust NR's look", "观感时域稳定", "NRLookStabilize：启用后会替代合成组的「细节稳定性」。", "关闭\0静态平滑\0运动感知\0"},
    {"NRLookStabilizeMs", kFloat, 0, 10.0f, 250.0f, 60.0f, "Adjust NR's look", "稳定时间窗口 (ms)", "NRLookStabilizeMs：时域平滑的响应时间常数（毫秒）。", nullptr},
    {"NRLookStabilizeDetail", kBool, 0, 0.0f, 0.0f, 0.0f, "Adjust NR's look", "稳定高频细节", "NRLookStabilizeDetail：同时对高频细节分量进行时域稳定。", nullptr},
    {"NRSdrBlackRestore", kUint, 0, 0.0f, 3.0f, 0.0f, "Composition", "SDR 黑位恢复", "NRSdrBlackRestore：默认关闭（保持 NR 自身黑位；0.0.8.3 之前 0 为自动）。", "关闭\0逐块恢复\0平滑恢复\0自动\0"},
    {"NRDisplayPedestal", kUint, 0, 0.0f, 3.0f, 0.0f, "Composition", "HDR 暗部基底恢复", "NRDisplayPedestal：默认关闭（任何编码下均不移除暗部基底；0.0.8.3 之前 0 为自动）。", "关闭\0始终开启\0平滑恢复\0自动\0"},
    {"NRCodecMode", kUint, 0, 0.0f, 3.0f, 2.0f, "Composition", "编解码模式", "NRCodecMode：选择 HDR/SDR 残差编码方式。", "经典 (Classic)\0锚定 (Anchored)\0自动\0显示域 (Display)\0"},
    {"NRNeuralFloorGuard", kBool, 0, 0.0f, 0.0f, 1.0f, "Composition", "神经网底噪保护", "NRNeuralFloorGuard：抑制神经网络在极暗部的底噪抬升。", nullptr},
    {"NRSourceEncoding", kUint, 0, 0.0f, 3.0f, 0.0f, "Encoding", "输入源编码", "NRSourceEncoding：在当前格式与 HDR 标志所选的编解码器内重新解释像素单位，不改变编解码器本身。", "按格式判定\0SDR\0线性 HDR\0PQ (HDR10)\0"},
    {"NRLinearUnitNits", kFloat, 1, 0.0f, 10000.0f, 0.0f, "Encoding", "线性亮度基准 (nits)", "NRLinearUnitNits：大于 0 时按绝对尼特单位解释浮点 HDR。", nullptr},
    {"NRProxyAnchor", kFloat, 2, 0.5f, 32.0f, 4.0f, "Encoding", "代理锚点亮度 (nits)", "NRProxyAnchor：内部编码对齐使用的参考锚点亮度（nits）。", nullptr},
    {"NRPaperWhiteScale", kFloat, 4, 0.005f, 16.0f, 2.5375f, "Encoding", "纸白倍率", "NRPaperWhiteScale：线性场景纸白亮度缩放倍数。", nullptr},
    {"NRDiffuseWhiteNits", kFloat, 1, 80.0f, 1000.0f, 203.0f, "Encoding", "漫反射白亮度 (nits)", "NRDiffuseWhiteNits：参考漫反射白点亮度（nits）。", nullptr},
    {"NRPQCalibration", kFloat, 3, 0.005f, 16.0f, 1.0f, "Encoding", "PQ 校准系数", "NRPQCalibration：HDR10 PQ 曲线亮度校准缩放系数。", nullptr},
    {"NRFeedMode", kUint, 0, 0.0f, 2.0f, 0.0f, "Encoding", "输入归一化来源", "NRFeedMode：决定浮点 HDR 帧除以何种亮度基准送入网络。", "自动\0画面内容测光\0游戏曝光\0"},
    {"NRPresentEncoding", kUint, 0, 0.0f, 3.0f, 0.0f, "Encoding", "Present 编码解释", "NRPresentEncoding：RenoDX 在 Present 阶段生效：「自动」跟随交换链色彩空间；SDR / HDR10 / scRGB 可强制指定解释方式。", "自动\0SDR\0HDR10\0scRGB\0"},
    {"NRPresentWhiteNits", kFloat, 1, 0.0f, 10000.0f, 0.0f, "Encoding", "HDR 参考白亮度 (nits)", "NRPresentWhiteNits：Present 阶段 HDR 漫反射白亮度（nits）；设为 0 时依次读取 RenoDX 游戏亮度、Windows SDR 内容亮度与漫反射白亮度。", nullptr},
    {"NRPresentWhiteSource", kUint, 0, 0.0f, 1.0f, 0.0f, "Encoding", "HDR 白点来源", "NRPresentWhiteSource：Present 阶段白点来源：「自动」可读取 RenoDX 游戏亮度；「Windows 设定」跳过它并使用 Windows SDR 内容亮度。", "自动\0Windows 设定\0"},
    {"NRNormGovernor", kUint, 0, 0.0f, 2.0f, 2.0f, "Encoding", "归一化除数稳压器", "NRNormGovernor：平滑输入亮度除数的帧间变化以防闪烁。", "关闭\0限速平滑 (Slew)\0稳态锁定 (Stable)\0"},
    {"NRNormCutAware", kBool, 0, 0.0f, 0.0f, 1.0f, "Encoding", "切镜重置感知", "NRNormCutAware：检测到镜头切换时立即重置归一化历史。", nullptr},
    {"NRNormAttackStops", kFloat, 2, 0.1f, 64.0f, 4.0f, "Encoding", "上升跟踪速率 (档/秒)", "NRNormAttackStops：画面突然变亮时除数的追赶速度。", nullptr},
    {"NRNormReleaseStops", kFloat, 2, 0.05f, 16.0f, 0.5f, "Encoding", "回落释放速率 (档/秒)", "NRNormReleaseStops：画面变暗后除数的回落速度。", nullptr},
    {"NRNormSlewStops", kFloat, 3, 0.0f, 0.5f, 0.02f, "Encoding", "单帧最大步进 (档/帧)", "NRNormSlewStops：单帧内允许除数变化的最大幅度。", nullptr},
    {"NRPresentGuides", kUint, 0, 0.0f, 2.0f, 0.0f, "Guides", "Present 引导输入", "NRPresentGuides：Present 阶段策略：「可选」在有运动矢量与深度时使用；「必需」缺运动矢量时跳过 NR；「禁用」使用零运动矢量且不用深度。", "可选\0必需\0禁用\0"},
    {"NRDepthMode", kUint, 0, 0.0f, 2.0f, 0.0f, "Guides", "深度图方向", "NRDepthMode：覆盖游戏提供的深度缓冲方向标志。", "跟随游戏标志\0正向深度\0反向深度\0"},
    {"NRMVecScaleX", kFloat, 3, -2.0f, 2.0f, 1.0f, "Guides", "运动矢量 X 倍率", "NRMVecScaleX：微调水平方向运动矢量的缩放系数。", nullptr},
    {"NRMVecScaleY", kFloat, 3, -2.0f, 2.0f, 1.0f, "Guides", "运动矢量 Y 倍率", "NRMVecScaleY：微调垂直方向运动矢量的缩放系数。", nullptr},
    {"NRPresentFrames", kUint, 0, 0.0f, 1.0f, 0.0f, "Guides", "Present 执行时机", "NRPresentFrames：OptiScaler 路线在 Present 阶段按插帧倍率缩放 MV 每帧运行，或仅在每个游戏帧后的首次 Present 运行。", "每次 Present\0每游戏帧首次 Present\0"},
    {"NRPresentFgSource", kUint, 0, 0.0f, 2.0f, 0.0f, "Guides", "帧生成倍率来源", "NRPresentFgSource：OptiScaler 路线判断帧生成倍率的方式：「自动」优先读取 DLSSG 多帧计数并回退稳定计时。", "自动\0稳定计时\0旧版计时\0"},
    {"NRSpatialCompression", kBool, 0, 0.0f, 0.0f, 0.0f, "Peripheral compression", "周边压缩", "中心区域保留完整采样密度，压缩外围以减少推理开销。", nullptr},
    {"NRSpatialCenterX", kFloat, 1, 1.0f, 99.0f, 80.0f, "Peripheral compression", "中心宽度 (%)", "保留完整采样密度的中心区域宽度。", nullptr},
    {"NRSpatialCenterY", kFloat, 1, 1.0f, 99.0f, 80.0f, "Peripheral compression", "中心高度 (%)", "保留完整采样密度的中心区域高度。", nullptr},
    {"NRSpatialWorkX", kFloat, 1, 25.0f, 100.0f, 90.0f, "Peripheral compression", "工作宽度 (%)", "压缩后处理宽度占原图的百分比。", nullptr},
    {"NRSpatialWorkY", kFloat, 1, 25.0f, 100.0f, 90.0f, "Peripheral compression", "工作高度 (%)", "压缩后处理高度占原图的百分比。", nullptr},
    {"NRSpatialOffsetX", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "中心水平偏移 (%)", "左右移动中心区域。", nullptr},
    {"NRSpatialOffsetY", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "中心垂直偏移 (%)", "上下移动中心区域。", nullptr},
    {"NRSpatialShiftX", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "边缘水平分配 (%)", "调整左右两侧的压缩分配。", nullptr},
    {"NRSpatialShiftY", kFloat, 1, -50.0f, 50.0f, 0.0f, "Peripheral compression", "边缘垂直分配 (%)", "调整上下两侧的压缩分配。", nullptr},
    {"NRSpatialUpsample", kUint, 0, 0.0f, 1.0f, 0.0f, "Peripheral compression", "放大方式", "边缘感知可减少跨边缘混合。双线性会平滑过渡。启用周边压缩后，此项取代常规放大选项。", "边缘感知\0双线性\0"},
};

inline constexpr std::size_t firstRenoDx = 10;
constexpr std::size_t Index(std::string_view name) {
    for (std::size_t i = 0; i < std::size(keys); ++i)
        if (name == keys[i].name) return i;
    return std::size(keys);
}
inline constexpr auto presentGuides = Index("NRPresentGuides");
inline constexpr auto depthMode = Index("NRDepthMode");
inline constexpr auto motionScaleX = Index("NRMVecScaleX");
inline constexpr auto motionScaleY = Index("NRMVecScaleY");

inline float Clamp(const Key& key, float value) {
    if (!std::isfinite(value)) return key.def;
    if (key.kind == kBool) return value != 0.0f ? 1.0f : 0.0f;
    value = std::clamp(value, key.lo, key.hi);
    return key.kind == kUint ? std::round(value) : value;
}

struct Profile {
    Mode mode = RenoDx;
    std::array<float, std::size(keys)> values{};
    constexpr Profile() {
        for (std::size_t i = 0; i < values.size(); ++i) values[i] = keys[i].def;
    }
};

// Shared ABI between the MSVC worker and the MinGW headless core. Flags describe the accepted frame.
struct Fast {
    int32_t method = -1;
    uint32_t ilPasses = 3, ilPreset = 1, ilDepthDisocclusion = 1, haloLimit = 0;
    float passes = 3.0f, fine = 1.0f, editStrength = 2.0f;
};

struct Frame {
    std::uint32_t size;
    std::uint32_t mode;
    std::uint32_t flags;
    Fast fast;
    std::array<float, std::size(keys)> values;
};

inline constexpr std::uint32_t kFormB = 1u;

// Optional HDR frame contract passed alongside Frame via TwoRadeonNrSetHdrV1.
inline constexpr std::uint32_t kHdrVersion = 1u;
inline constexpr std::uint32_t kHdrIsHdr = 1u << 0;
inline constexpr std::uint32_t kHdrAutoExposure = 1u << 1;
inline constexpr std::uint32_t kHdrCreateFlagsKnown = 1u << 2;
inline constexpr std::uint32_t kHdrColorSpaceKnown = 1u << 3;
inline constexpr std::uint32_t kHdrPqConvert = 1u << 4;

struct HdrPayload {
    std::uint32_t size = sizeof(HdrPayload);
    std::uint32_t version = kHdrVersion;
    std::uint32_t flags = 0;
    std::uint32_t dxgiFormat = 0;
    std::int32_t  colorSpace = 0;
    std::uint32_t presentEncoding = 0;  // 0=Form A, 1=SDR, 2=HDR10, 3=scRGB
    float         presentWhiteNits = 203.0f;
    float         windowsWhiteNits = 0.0f;
    float         preExposure = 1.0f;
    float         exposureScale = 1.0f;
    void*         exposureResource = nullptr;
    std::uint32_t exposureState = 0;
};

inline constexpr std::uint32_t kLayerExtraVersion = 1u;
struct LayerExtra {
    std::uint32_t size = sizeof(LayerExtra);
    std::uint32_t version = kLayerExtraVersion;
    std::int32_t  layerNumber = 0;      // 1..4 (upstream CallLayer), 0 = outside chain
    std::int32_t  network = -1;         // -1 = [Global], 0..3 = nr::NetworkChoice (upstream CallNetwork)
    std::uint32_t passesMode = 1u;      // 0 = Legacy (传统真实多趟), 1 = Fast (快速叠层)
    std::uint32_t legacyPasses = 1u;    // 1..30 (clamped to 4 unless unlockPasses != 0)
    std::uint32_t unlockPasses = 0u;    // NRUnlockPasses / UnlockPasses
    std::uint32_t passFollow[3] = {1u, 1u, 1u};
    float         passIntensity[3] = {1.0f, 1.0f, 1.0f};
    std::uint32_t passStyle[3] = {0u, 0u, 0u};
    float         passLocalTone[3] = {1.0f, 1.0f, 1.0f};
    float         passLocalStruct[3] = {1.0f, 1.0f, 1.0f};
    float         passSkinStruct[3] = {-1.0f, -1.0f, -1.0f};
    std::uint32_t passAutoMask[3] = {0u, 0u, 0u};
    std::uint32_t debugView = 0u;       // 0=off, 1=network input, 2=network output, 3=delta x20
    std::uint32_t showSkinMask = 0u;    // wilsjo2 show_skin_mask
};
} // namespace NrProcessing
