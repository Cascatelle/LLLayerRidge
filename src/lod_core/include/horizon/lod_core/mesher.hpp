#pragma once

#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/types.hpp"

namespace horizon::lod {

struct LodVertex {
    std::int16_t x{}; // Tile-local cell coordinate. Scale x/z by 2^LOD.
    std::int16_t y{}; // World block height. The tile has a Y origin of zero.
    std::int16_t z{};
    std::int16_t packedLight{}; // Sky 0–3, block 4–7, water 8, Y eighths 9–11 and extra sixteenth 12.
    std::array<std::int8_t, 4> normal{};
    std::array<std::uint8_t, 4> rgba{}; // Linear RGB and straight alpha.
    std::uint32_t faceTexture{}; // Index / flags 0–19, X/Z sixteenths 20–27, animation 28, UV orientation 29–30.
};

static_assert(sizeof(LodVertex) == 20);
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
    std::shared_ptr<const FaceTextureAtlas> atlas;
};

struct TileUpdate {
    TileKey key;
    std::optional<TileMesh> mesh; // A disengaged mesh removes the tile.
};

[[nodiscard]] std::array<float, 3> computeTileOriginRelative(
    std::int64_t tileBlockX, std::int64_t tileBlockZ, double camX, double camY, double camZ) noexcept;

using TileNeighbors = std::array<const LodTile*, 8>; // W, E, N, S, NW, NE, SW, SE at the same LOD.
void appendDistantBeaconBeams(TileMesh& mesh, const LodTile& leaf, const ColorLut& colors, const TileNeighbors& neighbors);
void appendDistantBamboo(TileMesh& mesh, const LodTile& leaf, const ColorLut& colors);
[[nodiscard]] std::optional<TileKey> horizontalNeighbor(TileKey tile, unsigned direction);
[[nodiscard]] TileMesh buildTileMesh(const LodTile& tile, const ColorLut& colors,
                                     const TileNeighbors& neighbors = {}, bool hideUnobservedEdges = false,
                                     std::uint8_t transitionEdges = 0); // Bits W/E/N/S for mixed-resolution boundaries.

} // namespace horizon::lod
