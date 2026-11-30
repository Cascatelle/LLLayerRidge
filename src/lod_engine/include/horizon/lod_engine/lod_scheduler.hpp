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
    float verticalProjectionScale{}; // cot(vertical FOV / 2) from the active projection.
    bool continuousSurface{}; // Classic transparent water may leave native depth clear.
    float forwardX{}, forwardZ{};
    float aspectRatio{1.78F};
    float forwardY{};
    int minY{-64}, maxY{320}; // Half-open dimension build range.
};

class LodScheduler {
public:
    // Coarse placeholders outside native view whose complete footprint belongs to the selected cut.
    [[nodiscard]] std::vector<lod::TileKey> initialCover(const Camera& camera,
        std::span<const lod::TileKey> selected, const TileKeys& available) const;
    // Returns a non-overlapping cut ordered from near to far.
    [[nodiscard]] std::vector<lod::TileKey> select(const Camera& camera, std::uint64_t worldHash,
        unsigned radiusChunks, std::size_t limit, const LoadedChunks& loaded, const TileKeys& available,
        const TileKeys& detailedParents = {}) const;
};

} // namespace horizon::lod_engine
