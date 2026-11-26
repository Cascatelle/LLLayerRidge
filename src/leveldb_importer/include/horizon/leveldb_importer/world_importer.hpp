#pragma once

#include "horizon/leveldb_importer/bedrock_leveldb.hpp"
#include "horizon/lod_storage/tile_database.hpp"

namespace horizon::leveldb_importer {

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

} // namespace horizon::leveldb_importer
