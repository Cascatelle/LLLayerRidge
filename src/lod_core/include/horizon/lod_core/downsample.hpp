#pragma once

#include "horizon/lod_core/types.hpp"

namespace horizon::lod {

struct DownsampleOptions {

    std::size_t maxSpansPerColumn{};
};

[[nodiscard]] LodTile downsampleTile(
    TileKey parentKey, const std::array<const LodTile*, 4>& children,
    std::int64_t worldEpoch, std::uint64_t revision, DownsampleOptions options = {});

}
