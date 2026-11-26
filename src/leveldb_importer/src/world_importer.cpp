#include "horizon/leveldb_importer/world_importer.hpp"

#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"
#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "offline_io/sqlite.hpp"
#include "biomes.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <random>
#include <set>
#include <utility>

namespace horizon::leveldb_importer {
namespace {

using namespace lod;
using namespace lod_storage;
using namespace offline_io;
namespace fs = std::filesystem;

constexpr std::size_t kTileBatch = 16;

std::uint64_t hashWorld(const fs::path& canonicalPath) {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto byte : canonicalPath.generic_u8string()) {
        value = (value ^ static_cast<std::uint8_t>(byte)) * 1099511628211ULL;
    }
    return value;
}

class StagingDirectory {
public:
    explicit StagingDirectory(const fs::path& outputParent) {
        std::random_device random;
        for (int attempt = 0; attempt < 16; ++attempt) {
            const auto name = ".horizon-import-" + std::to_string(random()) + "-" + std::to_string(random());
            auto candidate = outputParent / name;
            if (fs::create_directory(candidate)) {
                path = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("Unable to create an import staging directory");
    }
    ~StagingDirectory() {
        std::error_code ignored;
        for (const auto& entry : fs::directory_iterator(path, ignored)) {
            fs::remove(entry.path(), ignored);
        }
        fs::remove(path, ignored);
    }
    StagingDirectory(const StagingDirectory&) = delete;
    StagingDirectory& operator=(const StagingDirectory&) = delete;

    fs::path path;
};

class TileBatch {
public:
    explicit TileBatch(TileDatabase& database) : database_(database) { tiles_.reserve(kTileBatch); }

    void add(LodTile tile) {
        tiles_.push_back(std::move(tile));
        if (tiles_.size() == kTileBatch) {
            flush();
        }
    }

    void flush() {
        database_.putBatch(tiles_);
        tiles_.clear();
    }

private:
    TileDatabase& database_;
    std::vector<LodTile> tiles_;
};

void applyOfflineSky(std::span<SubChunkSnapshot> snapshots, std::int32_t dimension, const ColorLut& colors) {
    if (dimension != 0) {
        return;
    }
    std::array<bool, kSectionColumnCount> open{};
    std::optional<std::pair<std::int32_t, std::int32_t>> previousChunk;
    // The SQLite scan orders the sections of each chunk from top to bottom.
    for (auto& snapshot : snapshots) {
        const auto chunk = std::pair{snapshot.chunkX, snapshot.chunkZ};
        if (previousChunk != chunk) {
            open.fill(true);
            previousChunk = chunk;
        }
        std::vector<bool> opaque;
        opaque.reserve(snapshot.materialPalette.size());
        for (const auto& material : snapshot.materialPalette) {
            opaque.push_back(colors.lookup(material).surface == SpanFlags::Opaque);
        }
        for (std::size_t x = 0; x < kSectionSize; ++x) {
            for (std::size_t z = 0; z < kSectionSize; ++z) {
                auto& columnOpen = open[z * kSectionSize + x];
                for (std::size_t y = kSectionSize; y-- > 0;) {
                    const auto index = SubChunkSnapshot::blockIndex(x, y, z);
                    snapshot.skyLight[index] = columnOpen ? std::uint8_t{15} : std::uint8_t{4};
                    columnOpen = columnOpen && !opaque[snapshot.mainLayer[index]];
                }
            }
        }
    }
}

void ingestStagedSubChunks(sqlite3* raw, TileDatabase& tiles, const ImportOptions& opts,
    std::int64_t epoch, ImportStats& stats, std::stop_token stop) {
    const ColorLut colors;
    TileBatch batch(tiles);
    Statement keys(raw, "SELECT tile_x,tile_z FROM subchunks GROUP BY tile_x,tile_z "
        "ORDER BY (tile_x*2-?1)*(tile_x*2-?1)+(tile_z*2-?2)*(tile_z*2-?2)");
    keys.integer(1,opts.centerChunkX);
    keys.integer(2,opts.centerChunkZ);
    Statement read(raw, "SELECT chunk_x,chunk_z,section_y,sequence,payload FROM subchunks "
        "WHERE tile_x=? AND tile_z=? ORDER BY chunk_x,chunk_z,section_y DESC");
    Statement biome(raw,"SELECT tag,data FROM biomes WHERE x=? AND z=? ORDER BY tag");
    while (keys.step() && !stop.stop_requested()) {
        const TileKey current{stats.worldHash,opts.dimension,0,
            static_cast<std::int32_t>(keys.integer(0)),static_cast<std::int32_t>(keys.integer(1))};
        std::uint64_t revision{};
        std::vector<SubChunkSnapshot> snapshots;
        read.integer(1,current.tileX);
        read.integer(2,current.tileZ);
        std::optional<std::pair<int,int>> lastChunk;
        ChunkBiomes biomeGrid;
        while (read.step()) {
            if (stop.stop_requested()) return;
            const SubChunkKey key{static_cast<std::int32_t>(read.integer(0)), static_cast<std::int32_t>(read.integer(1)),
                opts.dimension, static_cast<std::int8_t>(read.integer(2))};
            const auto sequence = static_cast<std::uint64_t>(read.integer(3));
            try {
                auto decoded = decodeSubChunk({key, sequence, read.blob(4)});
                if (!decoded) {
                    ++stats.skippedSubChunks;
                    continue;
                }
                const std::pair chunk{key.chunkX,key.chunkZ};
                if (lastChunk != chunk) {
                    lastChunk = chunk;
                    biomeGrid = {};
                    biome.integer(1,key.chunkX);
                    biome.integer(2,key.chunkZ);
                    while (biomeGrid.sections.empty() && biome.step())
                        biomeGrid = decodeBiomes(static_cast<unsigned>(biome.integer(0)),biome.blob(1));
                    biome.reset();
                }
                biomeGrid.apply(decoded->snapshot,opts.dimension);
                ++stats.decodedSubChunks;
                stats.negativeYSubChunks += key.subChunkY < 0 ? 1U : 0U;
                stats.waterLayerSubChunks += decoded->hasWaterOverlay ? 1U : 0U;
                revision = std::max(revision, sequence);
                snapshots.push_back(std::move(decoded->snapshot));
            } catch (const SubChunkDecodeError&) {
                ++stats.failedSubChunks;
            }
        }
        read.reset();
        if (snapshots.empty()) continue;
        applyOfflineSky(snapshots,opts.dimension,colors);
        auto tile = ingestTile(current,snapshots,epoch,revision,colors);
        if (opts.streamTile) opts.streamTile(std::move(tile),stop);
        else batch.add(std::move(tile));
    }
    batch.flush();
}

std::int32_t parentCoordinate(std::int32_t value) {
    return value / 2 - (value % 2 < 0 ? 1 : 0);
}

void buildParents(TileDatabase& tiles, std::uint64_t worldHash, std::int32_t dimension, std::uint8_t maxLod,
    std::int64_t epoch, std::stop_token stop) {
    for (std::uint8_t level = 1; level <= maxLod; ++level) {
        const auto childLevel = static_cast<std::uint8_t>(level - 1);
        std::set<std::pair<std::int32_t, std::int32_t>> parents;
        for (const auto& key : tiles.keys(worldHash, dimension, childLevel)) {
            parents.emplace(parentCoordinate(key.tileX), parentCoordinate(key.tileZ));
        }
        TileBatch batch(tiles);
        for (const auto& [x, z] : parents) {
            if (stop.stop_requested()) return;
            const auto baseX = x * 2;
            const auto baseZ = z * 2;
            auto found = tiles.queryRect(worldHash, dimension, childLevel, baseX, baseZ, baseX + 1, baseZ + 1);
            std::array<const LodTile*, 4> children{};
            std::uint64_t revision{};
            for (const auto& tile : found) {
                const auto child = static_cast<std::size_t>(tile.key.tileX - baseX + 2 * (tile.key.tileZ - baseZ));
                children[child] = &tile;
                revision = std::max(revision, tile.revision);
            }
            batch.add(downsampleTile({worldHash, dimension, level, x, z}, children, epoch, revision));
        }
        batch.flush();
    }
}

} // namespace

void validateWorldOutputPath(const fs::path& worldDir, const fs::path& output) {
    if (worldDir.empty() || output.empty()) {
        throw std::invalid_argument("Both the source world and output path are required");
    }
    const auto world = fs::canonical(worldDir);
    if (!fs::is_directory(world)) {
        throw std::invalid_argument("The source world must be a directory");
    }
    if (fs::is_symlink(fs::symlink_status(output)) && !fs::exists(output)) {
        throw std::invalid_argument("An import output cannot be a dangling symbolic link");
    }
    const auto validate = [&](const fs::path& protectedRoot) {
        auto candidate = fs::weakly_canonical(fs::absolute(output));
        for (;;) {
            if (fs::exists(candidate) && fs::equivalent(candidate, protectedRoot)) {
                throw std::invalid_argument("The import output must be outside the source save and its LevelDB directory");
            }
            const auto parent = candidate.parent_path();
            if (parent.empty() || parent == candidate) {
                return;
            }
            candidate = parent;
        }
    };
    validate(world);
    const auto db = world / "db";
    if (fs::is_directory(db)) {
        validate(fs::canonical(db));
    }
    if (fs::is_regular_file(output) && fs::hard_link_count(output) > 1) {
        throw std::invalid_argument("An import output cannot be an existing hard-linked file");
    }
}

ImportStats importBedrockWorld(const ImportOptions& opts, std::stop_token stop) {
    const auto start = std::chrono::steady_clock::now();
    if (stop.stop_requested()) return {};
    if (opts.maxLod > kMaxLod) {
        throw std::invalid_argument("Requested import LOD exceeds the supported range");
    }
    validateWorldOutputPath(opts.worldDir, opts.outDb);
    const auto world = fs::canonical(opts.worldDir);
    const auto outDb = fs::weakly_canonical(fs::absolute(opts.outDb));
    for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
        auto sidecar = outDb;
        sidecar += suffix;
        validateWorldOutputPath(world, sidecar);
    }
    const BedrockLevelDb levelDb(world / "db");
    const auto epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    ImportStats stats;
    stats.worldHash = opts.worldHash.value_or(hashWorld(world));
    fs::create_directories(outDb.parent_path());
    const StagingDirectory staging(outDb.parent_path());
    const auto stagingTiles = staging.path / "tiles.sqlite";
    {
        const auto raw = openSql(staging.path / "subchunks.sqlite", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        sqlExec(raw.get(), "PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF;"
            "CREATE TABLE biomes (x INTEGER,z INTEGER,tag INTEGER,data BLOB,PRIMARY KEY(x,z,tag)) WITHOUT ROWID;"
            "CREATE TABLE subchunks (tile_x INTEGER, tile_z INTEGER, chunk_x INTEGER, chunk_z INTEGER,"
            "section_y INTEGER, sequence INTEGER NOT NULL, payload BLOB NOT NULL,"
            "PRIMARY KEY(tile_x,tile_z,chunk_x,chunk_z,section_y DESC)) WITHOUT ROWID");
        {
            Transaction transaction(raw.get());
            Statement putBiome(raw.get(),"INSERT INTO biomes VALUES(?,?,?,?)");
            Statement put(raw.get(), "INSERT INTO subchunks VALUES(?,?,?,?,?,?,?)");
            std::vector<std::uint64_t> prefixes;
            if (opts.maxRadiusChunks > 0 && opts.maxRadiusChunks <= 512) {
                const auto encoded = [](std::int64_t coord) {
                    const auto n = static_cast<std::uint32_t>(coord);
                    return (n>>24) | ((n>>8)&0xff00U) | ((n<<8)&0xff0000U) | (n<<24);
                };
                const auto radius = static_cast<int>(opts.maxRadiusChunks);
                for (int dx=-radius; dx<=radius; ++dx) {
                    const auto x = encoded(static_cast<std::int64_t>(opts.centerChunkX)+dx);
                    for (int dz=-radius; dz<=radius; ++dz)
                        prefixes.push_back((std::uint64_t{x}<<32) | encoded(static_cast<std::int64_t>(opts.centerChunkZ)+dz));
                }
                std::ranges::sort(prefixes);
            }
            stats.levelDb = levelDb.forEachSubChunk([&](const RawSubChunkRecord& record) {
                const auto& key = record.key;
                const auto tile = lod0KeyForChunk(stats.worldHash, opts.dimension, key.chunkX, key.chunkZ);
                put.integer(1, tile.tileX);
                put.integer(2, tile.tileZ);
                put.integer(3, key.chunkX);
                put.integer(4, key.chunkZ);
                put.integer(5, key.subChunkY);
                put.integer(6, static_cast<std::int64_t>(record.sequence));
                put.blob(7, record.payload);
                put.run();
                put.reset();
                return true;
            }, [&](const SubChunkKey& key) {
                return key.dimension == opts.dimension && (!opts.skipTile || !opts.skipTile(lod0KeyForChunk(
                    stats.worldHash, opts.dimension, key.chunkX, key.chunkZ))) && (opts.maxRadiusChunks == 0 ||
                    (std::abs(static_cast<std::int64_t>(key.chunkX) - opts.centerChunkX) <= opts.maxRadiusChunks &&
                     std::abs(static_cast<std::int64_t>(key.chunkZ) - opts.centerChunkZ) <= opts.maxRadiusChunks));
            }, stop, prefixes, [&](const RawSubChunkRecord& record) {
                if (record.payload.empty()) return true;
                putBiome.integer(1,record.key.chunkX);
                putBiome.integer(2,record.key.chunkZ);
                putBiome.integer(3,record.key.tag);
                putBiome.blob(4,record.payload);
                putBiome.run();
                putBiome.reset();
                return true;
            });
            if (stop.stop_requested()) return stats;
            transaction.commit();
        }
        TileDatabase tiles(stagingTiles);
        ingestStagedSubChunks(raw.get(), tiles, opts, epoch, stats, stop);
        if (stop.stop_requested()) return stats;
        buildParents(tiles, stats.worldHash, opts.dimension, opts.maxLod, epoch, stop);
        if (stop.stop_requested()) return stats;
        stats.generated = tiles.stats();
    }
    if (!stop.stop_requested() && stats.generated.tileCount != 0) {
        TileDatabase output(outDb);
        output.replaceWorldFrom(stagingTiles, stats.worldHash, opts.dimension);
    }
    stats.elapsedMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    return stats;
}

} // namespace horizon::leveldb_importer
