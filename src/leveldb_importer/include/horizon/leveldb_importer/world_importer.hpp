#pragma once

#include "horizon/leveldb_importer/bedrock_leveldb.hpp"
#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_storage/tile_database.hpp"

namespace horizon::leveldb_importer {

void applyOfflineSky(std::span<lod::SubChunkSnapshot> snapshots, int dimension, const lod::ColorLut& colors);

struct ImportOptions {
    std::filesystem::path worldDir;
    std::filesystem::path outDb;
    std::int32_t dimension{};
    std::int32_t centerChunkX{}, centerChunkZ{};
    std::uint32_t maxRadiusChunks{64};
    std::uint8_t maxLod{4};
    std::optional<std::uint64_t> worldHash;
    std::function<bool(const lod::TileKey&)> skipTile{};

    std::function<void(lod::LodTile&&, std::stop_token)> streamTile{};
    const lod::ColorLut* resources{};
    std::optional<lod::SectionRange> sectionRange{};

    std::function<void(std::vector<lod::SubChunkSnapshot>&&, std::stop_token)> streamSections{};

    std::vector<std::pair<std::int32_t, std::int32_t>> exactColumns{};
};

struct ImportStats {
    LevelDbStats levelDb;
    lod_storage::DatabaseStats generated;
    std::uint64_t worldHash{};
    std::uint64_t decodedSubChunks{}, skippedSubChunks{}, failedSubChunks{};
    std::uint64_t negativeYSubChunks{}, waterLayerSubChunks{};
    std::uint64_t elapsedMs{};
    bool offlineLight{true};

    std::vector<std::pair<std::int32_t, std::int32_t>> exactColumnsWithoutRecords;
};

void validateWorldOutputPath(const std::filesystem::path& worldDir, const std::filesystem::path& output);
[[nodiscard]] ImportStats importBedrockWorld(const ImportOptions& opts, std::stop_token stop = {});

[[nodiscard]] ImportStats importVoxelWorld(ImportOptions opts, std::stop_token stop = {});

}
