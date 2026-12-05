#pragma once

#include "horizon/lod_core/mesher.hpp"

namespace horizon::lod::detail {

std::uint8_t vanillaEmission(std::string_view name) noexcept;

// Modern Bedrock subchunks on disk omit block light. Reconstruct the local field
// for meshing, with a 15-block halo so lamps illuminate across tile borders.
LodTile withBlockLight(const LodTile& tile, const TileNeighbors& neighbors);

} // namespace horizon::lod::detail
