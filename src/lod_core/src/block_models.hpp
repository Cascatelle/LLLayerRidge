#pragma once
#include "horizon/lod_core/color_lut.hpp"
#include "model_bakery.hpp"
#include <functional>

namespace horizon::lod::detail {
struct ModelRegion {
    std::string texture;
    std::array<float, 4> rect;
    std::uint32_t flags;
};
using ResolveModel = std::function<std::vector<std::uint32_t>(std::span<const ModelRegion>)>;
using ModelSource = std::function<ImageView(const std::string&)>;
using StoreBaked = std::function<std::uint32_t(const BakedFace&)>;
struct PackBlock {
    MaterialStyle style;
    std::shared_ptr<const BlockModel> geometry;
};
std::map<std::string, PackBlock> bakePackBlocks(std::span<const std::filesystem::path> resources,
                                                std::span<const std::filesystem::path> behaviors,
                                                const ModelSource& source, const StoreBaked& store,
                                                const ResolveModel& resolve, ColorLut::Emissions& emissions);
} // namespace horizon::lod::detail
