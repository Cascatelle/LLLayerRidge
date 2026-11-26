#pragma once

#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/types.hpp"

namespace horizon::lod {

struct LodVertex {
    std::int16_t x{}; // Tile-local cell coordinate. Scale x/z by 2^LOD.
    std::int16_t y{}; // World block height. The tile has a Y origin of zero.
    std::int16_t z{};
    std::int16_t packedLight{}; // Sky in low four bits, block light in the next four.
    std::array<std::int8_t, 4> normal{};
    std::array<std::uint8_t, 4> rgba{}; // Linear RGB and straight alpha.
};

static_assert(sizeof(LodVertex) == 16);
static_assert(offsetof(LodVertex, normal) == 8);
static_assert(offsetof(LodVertex, rgba) == 12);

struct FaceCounts {
    std::size_t top{};
    std::size_t bottom{};
    std::size_t side{};

    [[nodiscard]] std::size_t total() const noexcept { return top + bottom + side; }
};

struct MeshStatistics {
    FaceCounts rawOpaque;
    FaceCounts rawWater;
    FaceCounts opaque;
    FaceCounts water;
};

struct TileMesh {
    std::vector<LodVertex> opaqueVertices;
    std::vector<std::uint32_t> opaqueIndices;
    std::vector<LodVertex> waterVertices; // Water and other translucent surfaces.
    std::vector<std::uint32_t> waterIndices;
    std::int64_t originBlockX{};
    std::int64_t originBlockZ{};
    std::uint8_t lod{};
    MeshStatistics statistics;
};

struct TileUpdate {
    TileKey key;
    std::optional<TileMesh> mesh; // A disengaged mesh removes the tile.
};

[[nodiscard]] std::array<float, 3> computeTileOriginRelative(
    std::int64_t tileBlockX, std::int64_t tileBlockZ, double camX, double camY, double camZ) noexcept;

[[nodiscard]] TileMesh buildTileMesh(const LodTile& tile, const ColorLut& colors);

} // namespace horizon::lod
