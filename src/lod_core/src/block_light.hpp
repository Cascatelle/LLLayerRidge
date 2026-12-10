#pragma once

#include "horizon/lod_core/mesher.hpp"

namespace horizon::lod::detail {

std::uint8_t vanillaEmission(std::string_view name) noexcept;

LodTile withBlockLight(const LodTile& tile, const TileNeighbors& neighbors);

}
