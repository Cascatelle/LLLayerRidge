#pragma once

#include "horizon/lod_core/types.hpp"

namespace horizon::lod {

struct DownsampleOptions {
    // Zero retains all intervals. A budget always leaves room for each surface class's top.
    std::size_t maxSpansPerColumn{};
};

// Children are ordered x + 2*z within the parent. Null children carry unknown coverage.
[[nodiscard]] LodTile downsampleTile(
    TileKey parentKey, const std::array<const LodTile*, 4>& children,
    std::int64_t worldEpoch, std::uint64_t revision, DownsampleOptions options = {});

} // namespace horizon::lod
