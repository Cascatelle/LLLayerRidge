#pragma once

#include "horizon/lod_core/types.hpp"

#include <unordered_set>

namespace horizon::lod_engine {

struct ChunkCoord {
    std::int32_t x{}, z{};
    bool operator==(const ChunkCoord&) const = default;
};

struct ChunkCoordHash {
    std::size_t operator()(ChunkCoord coord) const noexcept {
        return lod::TileKeyHash{}({0, 0, 0, coord.x, coord.z});
    }
};

using LoadedChunks = std::unordered_set<ChunkCoord, ChunkCoordHash>;
using TileKeys = std::unordered_set<lod::TileKey>;

struct Camera {
    std::int64_t epoch{};
    std::int32_t dimension{};
    double x{}, y{}, z{};
    float vanillaRenderDistanceBlocks{};
};

class LodScheduler {
public:
    // Returns a non-overlapping cut ordered from near to far.
    [[nodiscard]] std::vector<lod::TileKey> select(const Camera& camera, std::uint64_t worldHash,
        unsigned radiusChunks, std::size_t limit, const LoadedChunks& loaded, const TileKeys& available) const;
};

} // namespace horizon::lod_engine
