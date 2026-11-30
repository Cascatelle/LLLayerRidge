#pragma once

#include "horizon/lod_core/types.hpp"

#include <filesystem>
#include <memory>

namespace horizon::lod_storage {

struct DatabaseStats {
    std::uint64_t tileCount{};
    std::array<std::uint64_t, lod::kMaxLod + 1> tilesPerLod{};
    std::uint64_t compressedBytes{};
    std::uint64_t uncompressedBytes{};
};

struct TileBounds {
    std::uint64_t worldHash{};
    std::uint8_t lod{};
    std::int32_t minX{}, minZ{}, maxX{}, maxZ{};
    std::uint64_t tileCount{};
};

enum class DatabaseMode { ReadWrite, ReadOnly };

class TileDatabase {
public:
    explicit TileDatabase(const std::filesystem::path& path, DatabaseMode mode = DatabaseMode::ReadWrite);
    ~TileDatabase();
    TileDatabase(const TileDatabase&) = delete;
    TileDatabase& operator=(const TileDatabase&) = delete;

    std::vector<lod::TileKey> pendingBiomeBackfill(std::uint64_t worldHash, std::int32_t dimension) const;
    std::vector<lod::TileKey> pendingTerrainBackfill(std::uint64_t worldHash, std::int32_t dimension) const;
    void finishBiomeBackfill(std::span<const lod::TileKey> keys, std::span<const lod::TileKey> missingTerrain = {});
    struct GeneratedCoverage { lod::TileKey key; unsigned mask; };
    std::vector<GeneratedCoverage> generatedCoverage(std::uint64_t world, std::int32_t dimension) const;
    std::vector<GeneratedCoverage> backfillGeneratedSky(std::uint64_t world, unsigned limit);
    std::vector<lod::TileKey> surfaceDetails(std::uint64_t world, std::int32_t dimension) const;
    std::vector<lod::TileKey> beaconTiles(std::uint64_t world,std::int32_t dimension) const;
    std::vector<lod::TileKey> bambooTiles(std::uint64_t world,std::int32_t dimension) const;
    struct SurfaceDetail { lod::TileKey key; bool detail; bool beacon; bool needsShapeImport; bool bamboo; };
    std::vector<SurfaceDetail> backfillSurfaceDetails(std::uint64_t world, std::int32_t dimension, unsigned limit,
                                                                     const lod::ColorLut* resources = nullptr);
    void putBatch(std::span<const lod::LodTile> tiles, std::span<const GeneratedCoverage> generated = {},
                  const lod::ColorLut* resources = nullptr);
    std::optional<lod::LodTile> readRecoverableTile(lod::TileKey key, bool& damaged, bool keepForRepair = false);
    [[nodiscard]] std::optional<lod::LodTile> getTile(lod::TileKey key) const;
    [[nodiscard]] std::vector<lod::LodTile> queryRect(
        std::uint64_t worldHash, std::int32_t dimension, std::uint8_t lod,
        std::int32_t minTileX, std::int32_t minTileZ, std::int32_t maxTileX, std::int32_t maxTileZ) const;
    [[nodiscard]] DatabaseStats stats(std::optional<std::int32_t> dimension = std::nullopt) const;
    [[nodiscard]] std::vector<lod::TileKey> keys(
        std::uint64_t worldHash, std::int32_t dimension, std::uint8_t lod) const;
    // Bounds of tiles with geometry, grouped by world and LOD.
    [[nodiscard]] std::vector<TileBounds> terrainBounds(std::int32_t dimension) const;
    [[nodiscard]] std::optional<lod::TileKey> nearestTerrainTile(
        std::uint64_t worldHash, std::int32_t dimension, std::uint8_t lod,
        std::int32_t tileX, std::int32_t tileZ) const;
    // Publish a complete offline import atomically for this world and dimension.
    void replaceWorldFrom(const std::filesystem::path& stagingPath, std::uint64_t worldHash, std::int32_t dimension);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class AsyncTileStore {
public:
    explicit AsyncTileStore(std::filesystem::path path, std::size_t capacity = 64);
    ~AsyncTileStore();
    AsyncTileStore(const AsyncTileStore&) = delete;
    AsyncTileStore& operator=(const AsyncTileStore&) = delete;

    // Returns false on contention, a full queue or a writer failure. The tile is moved only on success.
    [[nodiscard]] bool tryEnqueue(lod::LodTile&& tile);
    // Waits for pending writes and surfaces any writer failure. Use outside the render thread.
    void flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace horizon::lod_storage
