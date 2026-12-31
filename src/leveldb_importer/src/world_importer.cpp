#include "horizon/lod_core/thread_priority.hpp"
#include "horizon/leveldb_importer/world_importer.hpp"

#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"
#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "offline_io/sqlite.hpp"
#include "biomes.hpp"

#include <algorithm>
#include <chrono>
#include <bit>
#include <cstdlib>
#include <future>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <limits>
#include <map>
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
    explicit TileBatch(TileDatabase& database, const ColorLut* resources = nullptr)
        : database_(database), resources_(resources) { tiles_.reserve(kTileBatch); }

    void add(LodTile tile) {
        tiles_.push_back(std::move(tile));
        if (tiles_.size() == kTileBatch) {
            flush();
        }
    }

    void flush() {
        database_.putBatch(tiles_,{},resources_);
        tiles_.clear();
    }

private:
    TileDatabase& database_;
    const ColorLut* resources_;
    std::vector<LodTile> tiles_;
};

} // namespace

void applyOfflineSky(std::span<SubChunkSnapshot> snapshots, std::int32_t dimension, const ColorLut& colors) {
    // Bedrock's saved block palette is sufficient to recover source light before
    // the first client visit. Store it before coarser nodes take their light maximum.
    for (auto& section : snapshots) {
        std::vector<std::uint8_t> levels;
        for (std::size_t i = 0; i < section.materialPalette.size(); ++i)
            levels.push_back(colors.emission(section.materialPalette[i], i < section.materialShapes.size() ? section.materialShapes[i] : 0));
        if (std::ranges::none_of(levels, [](auto n) { return n != 0; })) continue;
        for (std::size_t i = 0; i < section.mainLayer.size(); ++i) {
            const auto id = section.mainLayer[i];
            if (id < levels.size()) section.blockLight[i] = std::max(section.blockLight[i], levels[id]);
        }
    }
    if (dimension != 0) {
        return;
    }
    std::array<bool, kSectionColumnCount> open{};
    std::size_t openColumns{};
    std::optional<std::pair<std::int32_t, std::int32_t>> previousChunk;
    // The SQLite scan orders the sections of each chunk from top to bottom.
    for (auto& snapshot : snapshots) {
        const auto chunk = std::pair{snapshot.chunkX, snapshot.chunkZ};
        if (previousChunk != chunk) {
            open.fill(true);
            openColumns = open.size();
            previousChunk = chunk;
        }
        snapshot.skyLight.fill(4);
        if (openColumns == 0) continue;
        std::vector<bool> opaque;
        opaque.reserve(snapshot.materialPalette.size());
        for (const auto& material : snapshot.materialPalette) {
            opaque.push_back(!decorBoxShape(material) && !isTorch(material) && !isFenceGate(material) &&
                !material.ends_with("_wall") && material != "minecraft:wheat" && colors.blocksLight(material));
        }
        for (std::size_t x = 0; x < kSectionSize; ++x) {
            for (std::size_t z = 0; z < kSectionSize; ++z) {
                auto& columnOpen = open[z * kSectionSize + x];
                if (!columnOpen) continue;
                for (std::size_t y = kSectionSize; y-- > 0;) {
                    const auto index = SubChunkSnapshot::blockIndex(x, y, z);
                    snapshot.skyLight[index] = 15;
                    if (opaque[snapshot.mainLayer[index]]) {
                        columnOpen = false;
                        --openColumns;
                        break;
                    }
                }
            }
        }
    }
}

namespace {

void ingestStagedSubChunks(sqlite3* raw, TileDatabase* tiles, const ImportOptions& opts,
    std::int64_t epoch, ImportStats& stats, std::stop_token stop) {
    const ColorLut defaults;
    const auto& colors = opts.resources ? *opts.resources : defaults;
    std::optional<TileBatch> batch;
    if (tiles) batch.emplace(*tiles,&colors);
    Statement keys(raw, "SELECT tile_x,tile_z FROM subchunks GROUP BY tile_x,tile_z "
        "ORDER BY (tile_x*2-?1)*(tile_x*2-?1)+(tile_z*2-?2)*(tile_z*2-?2)");
    keys.integer(1,opts.centerChunkX);
    keys.integer(2,opts.centerChunkZ);
    struct DecodedTile {
        std::optional<LodTile> tile;
        ImportStats stats;
    };
    const auto stagingPath = fs::u8path(sqlite3_db_filename(raw, "main"));
    const auto decode = [&](const TileKey& current, Statement& read, Statement& biome) {
        DecodedTile result;
        std::uint64_t revision{};
        std::vector<SubChunkSnapshot> snapshots;
        read.integer(1,current.tileX);
        read.integer(2,current.tileZ);
        std::optional<std::pair<int,int>> lastChunk;
        unsigned decodedChunks{}, incompleteChunks{};
        ChunkBiomes biomeGrid;
        while (read.step()) {
            if (stop.stop_requested()) return result;
            const SubChunkKey key{static_cast<std::int32_t>(read.integer(0)), static_cast<std::int32_t>(read.integer(1)),
                opts.dimension, static_cast<std::int8_t>(read.integer(2))};
            const auto sequence = static_cast<std::uint64_t>(read.integer(3));
            const unsigned bit = 1U << (2 * (static_cast<unsigned>(key.chunkZ) & 1U) +
                                            (static_cast<unsigned>(key.chunkX) & 1U));
            try {
                auto decoded = decodeSubChunk({key, sequence, read.blob(4)});
                if (!decoded) {
                    incompleteChunks |= bit;
                    ++result.stats.skippedSubChunks;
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
                ++result.stats.decodedSubChunks;
                result.stats.negativeYSubChunks += key.subChunkY < 0 ? 1U : 0U;
                result.stats.waterLayerSubChunks += decoded->hasWaterOverlay ? 1U : 0U;
                revision = std::max(revision, sequence);
                snapshots.push_back(std::move(decoded->snapshot));
                decodedChunks |= bit;
            } catch (const SubChunkDecodeError&) {
                incompleteChunks |= bit;
                ++result.stats.failedSubChunks;
            }
        }
        read.reset();
        if (snapshots.empty()) return result;
        // A successfully read saved column omits all-air sections. Never infer
        // air for an unvisited column or one containing an unreadable record.
        const auto complete = opts.sectionRange ? static_cast<std::uint8_t>(decodedChunks & ~incompleteChunks) : 0;
        applyOfflineSky(snapshots,opts.dimension,colors);
        result.tile = ingestTile(current,snapshots,epoch,revision,colors,opts.sectionRange,nullptr,complete);
        return result;
    };
    // Decode ahead of the writer, in a bounded window. The front future always belongs
    // to the nearest remaining tile, independent of worker timing.
    struct Reader {
        decltype(openSql(stagingPath, SQLITE_OPEN_READONLY)) db;
        Statement blocks, biomes;
        explicit Reader(const fs::path& path) : db(openSql(path, SQLITE_OPEN_READONLY)),
            blocks(db.get(), "SELECT chunk_x,chunk_z,section_y,sequence,payload FROM subchunks "
                             "WHERE tile_x=? AND tile_z=? ORDER BY chunk_x,chunk_z,section_y DESC"),
            biomes(db.get(), "SELECT tag,data FROM biomes WHERE x=? AND z=? ORDER BY tag") {}
    };
    using Job = std::packaged_task<DecodedTile(Reader&)>;
    std::mutex gate;
    std::condition_variable_any wake;
    std::deque<Job> jobs;
    std::deque<std::future<DecodedTile>> results;
    std::vector<std::jthread> readers;
    const auto workers = std::clamp(std::thread::hardware_concurrency() / 3, 1u, 4u);
    bool more = true;
    while (!stop.stop_requested()) {
        while (more && results.size() < 2 * workers) {
            if (!(more = keys.step())) break;
            const TileKey key{stats.worldHash, opts.dimension, 0, static_cast<int>(keys.integer(0)),
                              static_cast<int>(keys.integer(1))};
            Job job([&, key](Reader& r) { return decode(key, r.blocks, r.biomes); });
            results.push_back(job.get_future());
            {
                std::lock_guard lock(gate);
                jobs.push_back(std::move(job));
            }
            if (readers.size() < workers) {
                readers.emplace_back([&, reader = std::make_unique<Reader>(stagingPath)](std::stop_token token) {
                    horizon::setCurrentThreadBelowNormal();
                    while (!token.stop_requested()) {
                        Job work;
                        {
                            std::unique_lock lock(gate);
                            if (!wake.wait(lock, token, [&] { return !jobs.empty(); })) return;
                            work = std::move(jobs.front());
                            jobs.pop_front();
                        }
                        work(*reader);
                    }
                });
            }
            wake.notify_one();
        }
        if (results.empty()) break;
        auto result = results.front().get();
        results.pop_front();
        if (stop.stop_requested()) break;
        stats.decodedSubChunks += result.stats.decodedSubChunks;
        stats.failedSubChunks += result.stats.failedSubChunks;
        stats.skippedSubChunks += result.stats.skippedSubChunks;
        stats.negativeYSubChunks += result.stats.negativeYSubChunks;
        stats.waterLayerSubChunks += result.stats.waterLayerSubChunks;
        if (result.tile) {
            if (opts.streamTile) opts.streamTile(std::move(*result.tile), stop);
            else batch->add(std::move(*result.tile));
        }
    }
    if (batch) batch->flush();
}

using Column = std::pair<std::int32_t, std::int32_t>;
using Columns = std::set<Column>;

bool inImportRadius(const ImportOptions& opts, std::int64_t x, std::int64_t z) {
    return opts.maxRadiusChunks == 0 ||
        (std::abs(x - opts.centerChunkX) <= opts.maxRadiusChunks && std::abs(z - opts.centerChunkZ) <= opts.maxRadiusChunks);
}

bool selectedColumn(const ImportOptions& opts, std::uint64_t world, const Columns& exact, const SubChunkKey& key) {
    if (key.dimension != opts.dimension) return false;
    if (!exact.empty()) return exact.contains({key.chunkX, key.chunkZ});
    return inImportRadius(opts, key.chunkX, key.chunkZ) &&
        (!opts.skipTile || !opts.skipTile(lod0KeyForChunk(world, opts.dimension, key.chunkX, key.chunkZ)));
}

std::vector<std::uint64_t> chunkPrefixes(const ImportOptions& opts, std::uint64_t world, const Columns& exact) {
    const auto encoded = [](std::int32_t coord) {
        const auto n = static_cast<std::uint32_t>(coord);
        return (n >> 24) | ((n >> 8) & 0xff00u) | ((n << 8) & 0xff0000u) | (n << 24);
    };
    const auto prefix = [&](std::int32_t x, std::int32_t z) {
        return (std::uint64_t{encoded(x)} << 32) | encoded(z);
    };
    std::vector<std::uint64_t> prefixes;
    if (!exact.empty()) {
        prefixes.reserve(exact.size());
        for (const auto& [x, z] : exact) prefixes.push_back(prefix(x, z));
    } else if (opts.maxRadiusChunks > 0 && opts.maxRadiusChunks <= 512) {
        const auto radius = static_cast<int>(opts.maxRadiusChunks);
        for (int dx = -radius; dx <= radius; ++dx) {
            const auto x = std::int64_t{opts.centerChunkX} + dx;
            if (!std::in_range<std::int32_t>(x)) continue;
            for (int dz = -radius; dz <= radius; ++dz) {
                const auto z = std::int64_t{opts.centerChunkZ} + dz;
                if (!std::in_range<std::int32_t>(z)) continue;
                const auto cx = static_cast<int>(x), cz = static_cast<int>(z);
                if (opts.skipTile && opts.skipTile(lod0KeyForChunk(world, opts.dimension, cx, cz))) continue;
                prefixes.push_back(prefix(cx, cz));
            }
        }
    }
    std::ranges::sort(prefixes);
    return prefixes;
}

struct RawTile {
    struct Section {
        SubChunkKey key;
        std::uint64_t sequence;
        std::vector<std::uint8_t> bytes;
    };
    TileKey key;
    std::vector<Section> sections;
    std::array<std::map<std::uint8_t, std::vector<std::uint8_t>>, 4> biomes;
    bool completeWal{true};
};

struct DecodedSurveyTile {
    std::vector<SubChunkSnapshot> sections;
    std::optional<LodTile> legacy;
    std::optional<TileKey> surveyed;
    ImportStats stats;
};

unsigned tileColumn(const SubChunkKey& key) {
    return (static_cast<unsigned>(key.chunkX) & 1u) | ((static_cast<unsigned>(key.chunkZ) & 1u) << 1);
}

void fillOmittedSections(const TileKey& tile, const ImportOptions& opts, std::uint8_t complete,
                         std::vector<SubChunkSnapshot>& snapshots) {
    std::size_t missing{};
    if (complete) {
        const auto [low, high] = *opts.sectionRange;
        missing = std::popcount(static_cast<unsigned>(complete)) * (high - low + 1);
        for (const auto& section : snapshots) {
            const auto bit = 1u << ((section.chunkX & 1) + 2 * (section.chunkZ & 1));
            if ((complete & bit) && section.sectionY >= low && section.sectionY <= high) --missing;
        }
    }
    if (missing) {
        auto next = snapshots.begin();
        std::vector<SubChunkSnapshot> ordered;
        const auto [low, high] = *opts.sectionRange;
        ordered.reserve(snapshots.size() + missing);
        for (int x = 0; x < 2; ++x) for (int z = 0; z < 2; ++z) {
            const auto cx = tile.tileX * 2 + x, cz = tile.tileZ * 2 + z;
            const auto inColumn = [&] { return next != snapshots.end() && next->chunkX == cx && next->chunkZ == cz; };
            if (complete & (1u << (x + 2 * z))) {
                while (inColumn() && next->sectionY > high) ordered.push_back(std::move(*next++));
                for (int y = high; y >= low; --y) {
                    if (inColumn() && next->sectionY == y) ordered.push_back(std::move(*next++));
                    else {
                        auto& air = ordered.emplace_back();
                        air.chunkX = cx; air.chunkZ = cz; air.sectionY = static_cast<std::int16_t>(y);
                        air.mainLayer.fill(kAirMaterialId);
                    }
                }
            }
            while (inColumn()) ordered.push_back(std::move(*next++));
        }
        snapshots = std::move(ordered);
    }
}

DecodedSurveyTile decodeSurveyTile(RawTile raw, const ImportOptions& opts, const ColorLut& colors,
                                   std::int64_t epoch, bool exact, std::stop_token stop) {
    DecodedSurveyTile result;
    auto& snapshots = result.sections;
    snapshots.reserve(raw.sections.size());
    std::ranges::sort(raw.sections, [](const RawTile::Section& a, const RawTile::Section& b) {
        if (a.key.chunkX != b.key.chunkX) return a.key.chunkX < b.key.chunkX;
        if (a.key.chunkZ != b.key.chunkZ) return a.key.chunkZ < b.key.chunkZ;
        return a.key.subChunkY > b.key.subChunkY;
    });
    std::array<ChunkBiomes, 4> biomeGrids;
    bool biomeHealthy = true;
    for (std::size_t i = 0; i < biomeGrids.size(); ++i) {
        for (const auto& [tag, data] : raw.biomes[i]) {
            biomeGrids[i] = decodeBiomes(tag, data);
            if (!biomeGrids[i].sections.empty()) break;
            biomeHealthy = false;
        }
    }
    unsigned decodedColumns{}, incompleteColumns{};
    std::uint64_t revision{};
    for (const auto& section : raw.sections) {
        if (stop.stop_requested()) return {};
        const auto column = tileColumn(section.key);
        const auto bit = 1u << column;
        try {
            auto decoded = decodeSubChunk({section.key, section.sequence, section.bytes});
            if (!decoded) {
                incompleteColumns |= bit;
                ++result.stats.skippedSubChunks;
                continue;
            }
            biomeGrids[column].apply(decoded->snapshot, opts.dimension);
            ++result.stats.decodedSubChunks;
            result.stats.negativeYSubChunks += section.key.subChunkY < 0 ? 1u : 0u;
            result.stats.waterLayerSubChunks += decoded->hasWaterOverlay ? 1u : 0u;
            revision = std::max(revision, section.sequence);
            decodedColumns |= bit;
            snapshots.push_back(std::move(decoded->snapshot));
        } catch (const SubChunkDecodeError&) {
            incompleteColumns |= bit;
            ++result.stats.failedSubChunks;
        }
    }
    if (snapshots.empty()) return result;

    const auto complete = opts.sectionRange ? static_cast<std::uint8_t>(decodedColumns & ~incompleteColumns) : std::uint8_t{};
    if (opts.streamsSections()) fillOmittedSections(raw.key, opts, complete, snapshots);
    applyOfflineSky(snapshots, opts.dimension, colors);
    if (!opts.streamsSections()) {
        result.legacy = ingestTile(raw.key, snapshots, epoch, revision, colors, opts.sectionRange, nullptr, complete);
        snapshots.clear();
    } else {
        const auto x = std::int64_t{raw.key.tileX} * 2, z = std::int64_t{raw.key.tileZ} * 2;
        if (!exact && raw.completeWal && !incompleteColumns && biomeHealthy &&
            inImportRadius(opts, x, z) && inImportRadius(opts, x + 1, z + 1)) {
            result.surveyed = raw.key;
        }
    }
    return result;
}

class SurveyDecoders {
    using Job = std::packaged_task<DecodedSurveyTile()>;
public:
    template<class Work>
    std::future<DecodedSurveyTile> submit(Work work) {
        Job job(std::move(work));
        auto result = job.get_future();
        if (workers_.size() < limit) {
            workers_.emplace_back([this](std::stop_token stop) {
                horizon::setCurrentThreadBelowNormal();
                while (!stop.stop_requested()) {
                    Job next;
                    {
                        std::unique_lock lock(mutex_);
                        if (!wake_.wait(lock, stop, [&] { return !jobs_.empty(); })) return;
                        next = std::move(jobs_.front());
                        jobs_.pop_front();
                    }
                    next();
                }
            });
        }
        {
            std::lock_guard lock(mutex_);
            jobs_.push_back(std::move(job));
        }
        wake_.notify_one();
        return result;
    }
    const unsigned limit = std::clamp(std::thread::hardware_concurrency() / 3, 1u, 4u);
private:
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::deque<Job> jobs_;
    std::vector<std::jthread> workers_;
};

void streamImport(const BedrockLevelDb& levelDb, const ImportOptions& opts, std::int64_t epoch,
                  const Columns& exact, Columns& unseenExact, std::span<const std::uint64_t> prefixes,
                  ImportStats& stats, std::stop_token stop) {
    // A slice covers an ordered, disjoint range of tile prefixes, with up to
    // four selected columns per tile. The byte limit also bounds dense slices.
    constexpr std::size_t kSliceColumns = 3072;
    constexpr std::size_t kSliceRawBytes = 32u << 20;
    const ColorLut defaults;
    const auto& colors = opts.resources ? *opts.resources : defaults;
    SurveyDecoders decoders;
    std::vector<RawTile> slice;
    slice.reserve(kSliceColumns / 4);
    std::size_t rawBytes{};
    const auto emitSlice = [&] {
        if (slice.empty() || stop.stop_requested()) return;
        ++stats.streamedSlices;
        stats.peakSliceColumns = std::max(stats.peakSliceColumns, 4 * slice.size());
        const auto distance = [&](const RawTile& tile) {
            const auto dx = 2.0 * tile.key.tileX - opts.centerChunkX;
            const auto dz = 2.0 * tile.key.tileZ - opts.centerChunkZ;
            return dx * dx + dz * dz;
        };
        std::stable_sort(slice.begin(), slice.end(), [&](const auto& a, const auto& b) { return distance(a) < distance(b); });
        std::deque<std::future<DecodedSurveyTile>> ready;
        auto next = slice.begin();
        while (!stop.stop_requested()) {
            while (next != slice.end() && ready.size() < 2 * decoders.limit) {
                ready.push_back(decoders.submit([&, raw = std::move(*next++)]() mutable {
                    return decodeSurveyTile(std::move(raw), opts, colors, epoch, !exact.empty(), stop);
                }));
            }
            if (ready.empty()) break;
            auto tile = ready.front().get();
            ready.pop_front();
            if (stop.stop_requested()) break;
            stats.decodedSubChunks += tile.stats.decodedSubChunks;
            stats.skippedSubChunks += tile.stats.skippedSubChunks;
            stats.failedSubChunks += tile.stats.failedSubChunks;
            stats.negativeYSubChunks += tile.stats.negativeYSubChunks;
            stats.waterLayerSubChunks += tile.stats.waterLayerSubChunks;
            if (tile.legacy) opts.streamTile(std::move(*tile.legacy), stop);
            else if (!tile.sections.empty()) {
                if (opts.streamSurveySections) opts.streamSurveySections(std::move(tile.sections), stop, tile.surveyed);
                else opts.streamSections(std::move(tile.sections), stop);
            }
        }
        slice.clear();
        rawBytes = 0;
    };

    const auto collect = [&](const RawSubChunkRecord& record) {
        if (stop.stop_requested()) return false;
        const auto& key = record.key;
        if (!unseenExact.empty()) unseenExact.erase({key.chunkX, key.chunkZ});
        const auto tile = lod0KeyForChunk(stats.worldHash, opts.dimension, key.chunkX, key.chunkZ);
        if (slice.empty() || slice.back().key != tile) {
            if (4 * slice.size() == kSliceColumns || rawBytes >= kSliceRawBytes) emitSlice();
            if (stop.stop_requested()) return false;
            slice.emplace_back().key = tile;
        }
        auto& entry = slice.back();
        entry.completeWal = record.completeWal;
        rawBytes += record.payload.size();
        if (key.tag == 47) {
            entry.sections.push_back({key, record.sequence, {record.payload.begin(), record.payload.end()}});
        } else {
            auto& data = entry.biomes[tileColumn(key)][key.tag];
            data.assign(record.payload.begin(), record.payload.end());
        }
        return true;
    };
    stats.levelDb = levelDb.forEachSubChunk(collect, [&](const SubChunkKey& key) {
        return selectedColumn(opts, stats.worldHash, exact, key);
    }, stop, prefixes, collect, BedrockLevelDb::ScanOrder::Tile);
    emitSlice();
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
    if (opts.outDb.extension()==".mdb" && !opts.streamsSections()) return importVoxelWorld(opts,stop);
    const auto start = std::chrono::steady_clock::now();
    if (stop.stop_requested()) return {};
    if (!opts.streamsSections() && opts.maxLod > kMaxLod) {
        throw std::invalid_argument("Requested import LOD exceeds the supported range");
    }
    if (opts.sectionRange && opts.sectionRange->last < opts.sectionRange->first)
        throw std::invalid_argument("Inverted subchunk range");
    if (!opts.exactColumns.empty() && !opts.streamsSections())
        throw std::invalid_argument("Exact column imports require a section stream");
    const std::set exact(opts.exactColumns.begin(), opts.exactColumns.end());
    auto unseenExact = exact;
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

    const auto prefixes = chunkPrefixes(opts, stats.worldHash, exact);
    if ((!exact.empty() || (opts.maxRadiusChunks > 0 && opts.maxRadiusChunks <= 512)) && prefixes.empty())
        return stats;
    if (opts.streamsSections() || opts.streamTile) {
        streamImport(levelDb, opts, epoch, exact, unseenExact, prefixes, stats, stop);
        stats.elapsedMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
        if (!stop.stop_requested() && stats.levelDb.incompleteWalTails == 0)
            stats.exactColumnsWithoutRecords.assign(unseenExact.begin(), unseenExact.end());
        return stats;
    }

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
                return selectedColumn(opts, stats.worldHash, exact, key);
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
        ingestStagedSubChunks(raw.get(), &tiles, opts, epoch, stats, stop);
        if (stop.stop_requested()) return stats;
        buildParents(tiles, stats.worldHash, opts.dimension, opts.maxLod, epoch, stop);
        if (stop.stop_requested()) return stats;
        stats.generated = tiles.stats();
    }
    const bool emptyFullImport = !opts.streamsSections() && !opts.streamTile && !opts.skipTile && opts.maxRadiusChunks == 0 &&
        stats.failedSubChunks == 0 && stats.skippedSubChunks == 0 && std::filesystem::exists(outDb);
    if (!stop.stop_requested() && (stats.generated.tileCount != 0 || emptyFullImport)) {
        TileDatabase output(outDb);
        output.replaceWorldFrom(stagingTiles, stats.worldHash, opts.dimension);
    }
    stats.elapsedMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    if (!stop.stop_requested() && stats.levelDb.incompleteWalTails == 0)
        stats.exactColumnsWithoutRecords.assign(unseenExact.begin(), unseenExact.end());
    return stats;
}

ImportStats importVoxelWorld(ImportOptions opts,std::stop_token stop) {
    if (stop.stop_requested()) return {};
    if (opts.outDb.extension()!=".mdb" || opts.streamTile || opts.streamsSections())
        throw std::invalid_argument("v2 import requires an .mdb output and owns its streaming sink");
    validateWorldOutputPath(opts.worldDir,opts.outDb);
    auto lock=opts.outDb;
    lock+="-lock";
    validateWorldOutputPath(opts.worldDir,lock);
    opts.worldHash=opts.worldHash.value_or(hashWorld(fs::canonical(opts.worldDir)));
    const auto store=NodeStore::openShared(opts.outDb);
    std::vector<SubChunkSnapshot> batch;
    const auto flush=[&](bool deferCoarse) {
        std::vector<const SubChunkSnapshot*> refs;
        refs.reserve(batch.size());
        for (const auto& s : batch) refs.push_back(&s);
        store->ingest(*opts.worldHash,opts.dimension,refs,{},{},true,nullptr,deferCoarse);
        batch.clear();
        if (deferCoarse && store->deferredCoarseCount(*opts.worldHash, opts.dimension) >= 768)
            store->flushDeferredCoarse(*opts.worldHash, opts.dimension);
    };
    opts.streamSections=[&](std::vector<SubChunkSnapshot>&& sections, std::stop_token) {
        std::move(sections.begin(),sections.end(),std::back_inserter(batch));
        if (batch.size()>=192) flush(true);
    };
    const auto start=std::chrono::steady_clock::now();
    struct DeferredCoarseGuard {
        const std::shared_ptr<horizon::lod_storage::NodeStore>& store;
        std::uint64_t world;
        int dim;
        bool active{true};
        ~DeferredCoarseGuard() {
            if (active && store) {
                try { store->flushDeferredCoarse(world, dim); } catch (...) {}
            }
        }
    } coarseGuard{store, *opts.worldHash, opts.dimension};
    auto stats=importBedrockWorld(opts,stop);
    if (!stop.stop_requested()) {
        flush(false);
        coarseGuard.active = false;
    } else {
        store->flushDeferredCoarse(*opts.worldHash, opts.dimension);
        coarseGuard.active = false;
    }
    stats.generated.tileCount=store->count();
    stats.elapsedMs=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
    return stats;
}
} // namespace horizon::leveldb_importer
