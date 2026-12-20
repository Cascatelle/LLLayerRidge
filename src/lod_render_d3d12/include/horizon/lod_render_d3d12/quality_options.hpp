#pragma once

#include <cstddef>

namespace horizon::render::v2 {

enum class TerrainFilterMode { Fast, Standard, Aniso4x };
enum class WaterQuality { Simple, Standard, Ultra };

enum class SunShadowQuality { Off, Low, High, Ultra };
enum class VramBudgetMode { Low, Auto, High, Ultra };
enum class UploadBudgetMode { Smooth, Balanced, Fast };
enum class LodRenderScale { Native, Quality75, Performance50 };

constexpr float lodRenderScaleFactor(LodRenderScale scale) noexcept {
    switch (scale) {
    case LodRenderScale::Quality75: return 0.75F;
    case LodRenderScale::Performance50: return 0.50F;
    default: return 1.0F;
    }
}

inline constexpr float kStandardAoStrength = 0.58F;

constexpr std::size_t nodeStreamBudgetBytes(VramBudgetMode mode) {
    switch (mode) {
    case VramBudgetMode::Low: return 128u << 20;
    case VramBudgetMode::High: return 512u << 20;
    case VramBudgetMode::Ultra: return 1024u << 20;
    default: return 256u << 20;
    }
}

constexpr std::size_t nodeStreamMaxNodes(VramBudgetMode mode) {
    switch (mode) {
    case VramBudgetMode::Low: return 12000u;
    case VramBudgetMode::High: return 40000u;
    case VramBudgetMode::Ultra: return 60000u;
    default: return 24000u;
    }
}

struct QualityOptions {
    float aoStrength{kStandardAoStrength};
    TerrainFilterMode terrainFilter{TerrainFilterMode::Standard};
    bool detailSharpen{true};
    WaterQuality waterQuality{WaterQuality::Standard};
    VramBudgetMode vramBudgetMode{VramBudgetMode::Auto};
    UploadBudgetMode uploadBudgetMode{UploadBudgetMode::Balanced};
    SunShadowQuality sunShadows{SunShadowQuality::Low};
    bool microDetail{true};
    LodRenderScale lodRenderScale{LodRenderScale::Native};
    bool operator==(const QualityOptions&) const = default;
};

} // namespace horizon::render::v2
