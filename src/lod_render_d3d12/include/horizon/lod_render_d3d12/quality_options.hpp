#pragma once

namespace horizon::render::v2 {

enum class VramBudgetMode { Low, Auto, High };
enum class UploadBudgetMode { Smooth, Balanced, Fast };

struct QualityOptions {
    float aoStrength{0.45F};
    bool twoTapTerrainFilter{true};
    bool detailSharpen{true};
    bool fancyWater{true};
    VramBudgetMode vramBudgetMode{VramBudgetMode::Auto};
    UploadBudgetMode uploadBudgetMode{UploadBudgetMode::Balanced};
    bool operator==(const QualityOptions&) const = default;
};

} // namespace horizon::render::v2
