#pragma once
#include "horizon/lod_core/color_lut.hpp"
#include <functional>

namespace horizon::lod::detail {
using ModelTexture = std::function<std::uint32_t(const std::string&, const std::array<float, 4>&)>;
struct PackBlock {
    MaterialStyle style;
    std::shared_ptr<const BlockModel> geometry;
};
std::map<std::string, PackBlock> bakePackBlocks(std::span<const std::filesystem::path> resources,
                                                std::span<const std::filesystem::path> behaviors,
                                                const ModelTexture& resolve, ColorLut::Emissions& emissions);
} // namespace horizon::lod::detail
