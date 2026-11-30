#pragma once

#include "horizon/leveldb_importer/bedrock_leveldb.hpp"
#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_storage/tile_database.hpp"

namespace horizon::leveldb_importer {

// Supply each column in descending section order.
void applyOfflineSky(std::span<lod::SubChunkSnapshot> snapshots, int dimension, const lod::ColorLut& colors);

struct ImportOptions {
    std::filesystem::path worldDir;
    std::filesystem::path outDb;
    std::int32_t dimension{};
    std::int32_t centerChunkX{}, centerChunkZ{};
    std::uint32_t maxRadiusChunks{64}; // Inclusive square radius. Zero selects the entire dimension.
    std::uint8_t maxLod{4};
    std::optional<std::uint64_t> worldHash; // Default identity for offline callers is the canonical save path.
    std::function<bool(const lod::TileKey&)> skipTile{};
    // Streaming consumers own persistence and pyramid generation.
    std::function<void(lod::LodTile&&, std::stop_token)> streamTile{};
    const lod::ColorLut* resources{}; // Owned by the session until the import worker joins.
    std::optional<lod::SectionRange> sectionRange{};
    // Delivers decoded 16³ sections on the importing thread, before any column-span conversion.
    std::function<void(std::vector<lod::SubChunkSnapshot>&&, std::stop_token)> streamSections{};
};

struct ImportStats {
    LevelDbStats levelDb;
    lod_storage::DatabaseStats generated;
    std::uint64_t worldHash{};
    std::uint64_t decodedSubChunks{}, skippedSubChunks{}, failedSubChunks{};
    std::uint64_t negativeYSubChunks{}, waterLayerSubChunks{};
    std::uint64_t elapsedMs{};
    bool offlineLight{true};
};

// Reject outputs located in the source save, including aliases through directory links.
void validateWorldOutputPath(const std::filesystem::path& worldDir, const std::filesystem::path& output);
[[nodiscard]] ImportStats importBedrockWorld(const ImportOptions& opts, std::stop_token stop = {});
// Standalone v2 reimport. Each batch publishes complete, recoverable leaf-to-root transactions.
[[nodiscard]] ImportStats importVoxelWorld(ImportOptions opts, std::stop_token stop = {});

} // namespace horizon::leveldb_importer
