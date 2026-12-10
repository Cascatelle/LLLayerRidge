#pragma once

#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/types.hpp"

namespace horizon::lod {

[[nodiscard]] TileKey lod0KeyForChunk(
    std::uint64_t worldHash, std::int32_t dimension, std::int32_t chunkX, std::int32_t chunkZ) noexcept;

[[nodiscard]] LodTile ingestTile(
    TileKey key, std::span<const SubChunkSnapshot> snapshots,
    std::int64_t worldEpoch, std::uint64_t revision, const ColorLut& colors,
    std::optional<SectionRange> sectionRange = std::nullopt,
    const LodTile* previous = nullptr, std::uint8_t fullyReadStoredChunks = 0);

}
