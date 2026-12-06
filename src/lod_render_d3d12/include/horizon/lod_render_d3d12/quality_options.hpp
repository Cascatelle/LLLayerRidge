#pragma once

namespace horizon::render::v2 {

enum class SunShadowQuality { Off, Low, High };
enum class VramBudgetMode { Low, Auto, High };
enum class UploadBudgetMode { Smooth, Balanced, Fast };

inline constexpr float kStandardAoStrength = 0.58F;

struct QualityOptions {
    float aoStrength{kStandardAoStrength};
    bool twoTapTerrainFilter{true};
    bool detailSharpen{true};
    bool fancyWater{true};
    VramBudgetMode vramBudgetMode{VramBudgetMode::Auto};
    UploadBudgetMode uploadBudgetMode{UploadBudgetMode::Balanced};
    SunShadowQuality sunShadows{SunShadowQuality::Low};
    bool operator==(const QualityOptions&) const = default;
};

} // namespace horizon::render::v2
