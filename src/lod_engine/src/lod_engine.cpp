#include "horizon/lod_core/thread_priority.hpp"
#include "horizon/lod_engine/lod_engine.hpp"

#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_engine/voxel_stream.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <list>
#include <format>
#include <future>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <ranges>
#include <thread>
#include <unordered_map>
#include <utility>

namespace horizon::lod_engine {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using lod_storage::TileDatabase;
namespace fs = std::filesystem;

constexpr std::size_t kQueueCapacity = 8192;
constexpr std::size_t kChunkCapacity = 2048;
constexpr std::size_t kSectionCapacity = 4096;
constexpr auto kDebounce = 100ms;
constexpr auto kCoarseIdle = 500ms;
constexpr auto kCoarseMaxAge = 2s;
constexpr std::size_t kCoarseParentsLimit = 64;

using PackFiles = std::map<fs::path, std::pair<fs::file_time_type,std::uintmax_t>>;

void indexPackFiles(PackFiles& files, const std::vector<fs::path>& layers) {
    for (const auto& layer : layers) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(layer,fs::directory_options::skip_permission_denied,ec),end;
             !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const auto stamp = it->last_write_time(ec);
            if (ec) continue;
            const auto bytes = it->file_size(ec);
            if (!ec) files.emplace(it->path(),std::pair{stamp,bytes});
        }
    }
}

struct SectionKey {
    std::int64_t epoch{};
    std::int32_t dimension{};
    ChunkCoord chunk;
    std::int16_t y{};
    bool operator==(const SectionKey&) const = default;
};

struct SectionKeyHash {
    std::size_t operator()(const SectionKey& key) const noexcept {
        auto hash = lod::TileKeyHash{}({static_cast<std::uint64_t>(key.epoch), key.dimension, 0, key.chunk.x, key.chunk.z});
        hash ^= static_cast<std::uint16_t>(key.y) + 0x9e3779b9U + (hash << 6U) + (hash >> 2U);
        return hash;
    }
};

struct Sample {
    std::int64_t epoch{};
    std::int32_t dimension{};
    std::uint64_t revision{};
    LodEngine::SnapshotPtr snapshot;
};

struct Column {
    std::list<ChunkCoord>::iterator age;
    std::map<std::int16_t, Sample> sections;
};

struct GeneratedColumn {
    std::int64_t epoch;
    int dimension;
    std::uint64_t revision;
    std::vector<lod::SubChunkSnapshot> sections;
    std::shared_ptr<std::atomic_uint> committed;
    bool estimateSky;
    bool prepareRequestedColumn;
};

// A decorated server column can precede the native lighting pass. Propagate its
// sampled native emission through adjacent transparent voxels, including section seams.
void lightGeneratedColumn(std::vector<lod::SubChunkSnapshot>& sections, const lod::ColorLut& colors) {
    constexpr int sectionSize = lod::kSectionBlockCount;
    std::array<std::vector<int>,16> levels;
    std::vector<std::vector<bool>> solid;
    for (int i = 0; i < static_cast<int>(sections.size()); ++i) {
        const auto& section = sections[i];
        auto& blocked = solid.emplace_back();
        for (const auto& name : section.materialPalette)
            blocked.push_back(name != "minecraft:wheat" && name != "minecraft:air" && colors.blocksLight(name));
        for (int j = 0; j < sectionSize; ++j) {
            const unsigned value = std::min<unsigned>(section.blockLight[j],15);
            if (value > 1) levels[value].push_back(i*sectionSize+j);
        }
    }
    const int limit = static_cast<int>(sections.size()) * sectionSize;
    for (int level = 15; level > 1; --level) {
        for (int pos : levels[level]) {
            auto spread = [&](int next) {
                auto& section = sections[next/sectionSize];
                const int j = next%sectionSize;
                auto& value = section.blockLight[j];
                if (value >= level-1) return;
                value = static_cast<std::uint8_t>(level-1);
                const auto id = section.mainLayer[j];
                if (id < solid[next/sectionSize].size() && !solid[next/sectionSize][id]) levels[level-1].push_back(next);
            };
            if ((pos&15) != 0) spread(pos-1);
            if ((pos&15) != 15) spread(pos+1);
            if ((pos&240) != 0) spread(pos-16);
            if ((pos&240) != 240) spread(pos+16);
            if (pos >= 256) spread(pos-256);
            if (pos+256 < limit) spread(pos+256);
        }
    }
}

// Repair only missing outdoor light on an observed path from the ceiling.
void repairMissingSurfaceSky(std::span<lod::SubChunkSnapshot> sections, int ceiling) {
    std::array<std::uint8_t,lod::kSectionColumnCount> daylight;
    daylight.fill(15);
    std::size_t remaining = daylight.size();
    for (auto& section : sections | std::views::reverse) {
        if (section.sectionY != ceiling-- || section.isPlaceholder || !remaining) break;
        if (!section.extraLayer && section.materialPalette.size() == 1 &&
            std::ranges::all_of(section.mainLayer, [](auto id) { return id == lod::kAirMaterialId; })) continue;
        std::vector<unsigned> absorption;
        for (std::size_t id = 0; id < section.materialPalette.size(); ++id) {
            const auto& name = section.materialPalette[id];
            const auto shape = id < section.materialShapes.size() ? section.materialShapes[id] : 0;
            const bool thinSnow = name == "minecraft:snow_layer" && shape > 0 && shape < 8;
            const bool openShape = lod::isSingleSlab(name) || name.ends_with("_stairs") ||
                lod::fenceShape(name) || lod::isFenceGate(name) || lod::isPaneShape(lod::staticModelShape(name)) ||
                lod::isTorch(name) || lod::isChain(name) || lod::isLantern(name);
            const bool passes = thinSnow || openShape || name == "minecraft:air" || name == "minecraft:glass" ||
                name.ends_with("_stained_glass") || name == "minecraft:stained_glass" ||
                lod::isSingleFlower(name) || lod::isGrassPlant(name) || name == "minecraft:bamboo" ||
                name == "minecraft:reeds" || name == "minecraft:seagrass" || name == "minecraft:kelp";
            const bool filters = lod::isWaterBlock(name) || name.ends_with("_leaves") || name == "minecraft:leaves" ||
                name == "minecraft:leaves2" || name == "minecraft:ice" || name == "minecraft:frosted_ice";
            absorption.push_back(passes ? 0U : filters ? 1U : 15U);
        }
        for (int y = 15; y >= 0 && remaining; --y) {
            for (std::size_t c = 0; c < daylight.size(); ++c) {
                if (!daylight[c]) continue;
                const auto i = y * lod::kSectionColumnCount + c;
                const auto main = section.mainLayer[i];
                const auto overlay = section.extraLayer ? (*section.extraLayer)[i] : lod::kAirMaterialId;
                if (main == lod::kAirMaterialId && overlay == lod::kAirMaterialId) continue;
                unsigned loss = 15;
                if (main < absorption.size() && overlay < absorption.size()) {
                    if (!section.skyLight[i]) section.skyLight[i] = daylight[c];
                    else daylight[c] = std::min(daylight[c], section.skyLight[i]);
                    loss = std::max(absorption[main], absorption[overlay]);
                }
                daylight[c] -= static_cast<std::uint8_t>(std::min<unsigned>(daylight[c], loss));
                if (!daylight[c]) --remaining;
            }
        }
    }
}

lod::TileKey parentOf(lod::TileKey key) {
    const auto floorHalf = [](int v) { return v / 2 - (v % 2 < 0 ? 1 : 0); };
    return {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod + 1),
        floorHalf(key.tileX), floorHalf(key.tileZ)};
}

bool containsTile(const lod::TileKey& parent, lod::TileKey child) {
    while (child.lod < parent.lod) child = parentOf(child);
    return parent == child;
}

bool backfillColumns(lod::LodTile& cached, const lod::LodTile& source) {
    std::vector<lod::HeightSpan> spans;
    decltype(cached.columnSpanOffset) offsets{};
    bool changed = false;
    const auto mapNames = [](auto& cachedNames, const auto& sourceNames) {
        std::vector<std::uint16_t> mapping;
        for (const auto& name : sourceNames) {
            const auto it = std::ranges::find(cachedNames, name);
            if (it == cachedNames.end() && cachedNames.size() == UINT16_MAX)
                throw std::length_error("Tile palette exhausted during coverage import");
            mapping.push_back(static_cast<std::uint16_t>(it - cachedNames.begin()));
            if (it == cachedNames.end()) cachedNames.push_back(name);
        }
        return mapping;
    };
    std::vector<std::uint16_t> materials, biomes;
    for (std::size_t c = 0; c < cached.coverage.size(); ++c) {
        if (cached.missingColumn(c) && (!source.columnSpans(c).empty() ||
            (source.coverage[c] == lod::ColumnCoverage::KnownAir && source.sampledSections == cached.sampledSections))) {
            if (!changed) {
                materials = mapNames(cached.materialPalette, source.materialPalette);
                biomes = mapNames(cached.biomePalette, source.biomePalette);
                spans.reserve(cached.spans.size());
                spans.insert(spans.end(), cached.spans.begin(), cached.spans.begin() + cached.columnSpanOffset[c]);
            }
            changed = true;
            for (auto span : source.columnSpans(c)) {
                span.materialId = materials.at(span.materialId);
                span.biomeId = biomes.at(span.biomeId);
                spans.push_back(span);
            }
            if (source.sampledSections == cached.sampledSections) cached.coverage[c] = source.coverage[c];
        } else if (changed) {
            const auto existing = cached.columnSpans(c);
            spans.insert(spans.end(), existing.begin(), existing.end());
        }
        offsets[c + 1] = changed ? static_cast<std::uint32_t>(spans.size()) : cached.columnSpanOffset[c + 1];
    }
    if (changed) {
        cached.spans = std::move(spans);
        cached.columnSpanOffset = offsets;
    }
    return changed;
}

bool backfillShapes(lod::LodTile& cached, const lod::LodTile& imported) {
    if (std::ranges::none_of(imported.spans, [](const auto& span) { return span.shape != 0; })) return false;
    std::vector<lod::HeightSpan> spans;
    spans.reserve(cached.spans.size());
    decltype(cached.columnSpanOffset) offsets{};
    const auto previouslyOmitted = [](std::string_view name) {
        return name == "minecraft:portal" || name == "minecraft:end_rod" || lod::isGrassPlant(name) || lod::staticModelShape(name);
    };
    const bool hasNewSurfaces = std::ranges::any_of(imported.materialPalette, previouslyOmitted);
    bool changed = false;
    for (std::size_t col = 0; col < lod::kTileColumnCount; ++col) {
        for (auto span : cached.columnSpans(col)) {
            const auto& name = cached.materialPalette[span.materialId];
            const bool oldConnections = (name=="minecraft:oak_fence" && !lod::hasFenceConnections(span.shape)) ||
                (name=="minecraft:oak_stairs" && !lod::hasStairCorner(span.shape));
            if (oldConnections || (!span.shape && (lod::isSingleFlower(name) || lod::staticModelShape(name) || lod::isWaterBlock(name) || lod::isPillar(name) || lod::isSingleSlab(name) || lod::isTrapdoor(name) || name.ends_with("_wall") || name.ends_with("_stairs") || name == "minecraft:snow_layer" || name == "minecraft:seagrass"))) {
                for (const auto& source : imported.columnSpans(col)) {
                    if (source.y0 >= span.y1) break;
                    if (oldConnections && !lod::hasFenceConnections(source.shape) && !lod::hasStairCorner(source.shape)) continue;
                    if (!source.shape || source.y1 <= span.y0 || imported.materialPalette[source.materialId] != name) continue;
                    auto piece = span;
                    if (span.y0 < source.y0) {
                        piece.y1 = source.y0;
                        spans.push_back(piece);
                    }
                    piece.y0 = std::max(span.y0, source.y0);
                    piece.y1 = std::min(span.y1, source.y1);
                    piece.shape = source.shape;
                    spans.push_back(piece);
                    span.y0 = piece.y1;
                    changed = true;
                    if (span.y0 == span.y1) break;
                }
            }
            if (span.y0 < span.y1) spans.push_back(span);
        }
        // Earlier caches skipped thin surfaces and vegetation. Only restore missing intervals
        // backed by the current save; an existing live block takes precedence.
        if (hasNewSurfaces) {
            for (auto source : imported.columnSpans(col)) {
                const auto& name = imported.materialPalette[source.materialId];
                if (!previouslyOmitted(name) || std::ranges::any_of(cached.columnSpans(col),
                    [&](const auto& existing) { return existing.y1 > source.y0 && existing.y0 < source.y1; })) continue;
                auto index = std::ranges::find(cached.materialPalette, name);
                source.materialId = static_cast<std::uint16_t>(index - cached.materialPalette.begin());
                if (index == cached.materialPalette.end()) {
                    if (cached.materialPalette.size() >= UINT16_MAX) continue;
                    cached.materialPalette.push_back(name);
                }
                source.biomeId = 0;
                spans.push_back(source);
                if (cached.coverage[col] == lod::ColumnCoverage::KnownAir) cached.coverage[col] = lod::ColumnCoverage::Occupied;
                changed = true;
            }
        }
        const auto start = offsets[col];
        std::stable_sort(spans.begin() + start, spans.end(), [](const auto& a, const auto& b) { return a.y0 < b.y0; });
        offsets[col + 1] = static_cast<std::uint32_t>(spans.size());
    }
    if (changed) {
        cached.spans = std::move(spans);
        cached.columnSpanOffset = offsets;
    }
    return changed;
}

unsigned columnBit(ChunkCoord pos) {
    return 1u << ((static_cast<unsigned>(pos.x) & 1u) + 2 * (static_cast<unsigned>(pos.z) & 1u));
}

struct GenerationCoverage {
    std::mutex mutex;
    std::int64_t epoch{};
    std::uint64_t world{};
    std::unordered_map<lod::TileKey,unsigned,lod::TileKeyHash> masks;
    std::weak_ptr<lod_storage::NodeStore> nodeStore;
};

struct Session {
    Session(WorldSessionConfig configValue, GenerationCoverage& coverage) : config(std::move(configValue)), generatedCoverage(coverage) {
        if (config.singleplayerWorldDir) {
            auto save = *config.singleplayerWorldDir;
            if (!fs::is_directory(save / "db") && save.filename() == "db") save = save.parent_path();
            config.singleplayerWorldDir = save;
            if (fs::is_directory(save)) {
                leveldb_importer::validateWorldOutputPath(save, config.dbPath);
                for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
                    auto sidecar = config.dbPath;
                    sidecar += suffix;
                    leveldb_importer::validateWorldOutputPath(save, sidecar);
                }
            }
        }
        fs::create_directories(config.dbPath.parent_path().empty() ? fs::path(".") : config.dbPath.parent_path());
        if (config.cacheIdentity) lease = std::make_unique<lod_storage::CacheLease>(config.dbPath);
        importEligible = config.enableSingleplayerPreImport && config.singleplayerWorldDir &&
            fs::is_regular_file(*config.singleplayerWorldDir / "db" / "CURRENT");
        if (config.nodeOutput || config.hasMeshOutput()) {
            if (config.singleplayerWorldDir && fs::is_directory(*config.singleplayerWorldDir)) {
                auto lockFile=config.dbPath;
                lockFile += "-lock";
                leveldb_importer::validateWorldOutputPath(*config.singleplayerWorldDir,lockFile);
            }
            nodes=lod_storage::NodeStore::openShared(config.dbPath);
            if (config.cacheIdentity) config.worldHash=nodes->identify(*config.cacheIdentity,config.worldHash);
            stream.emplace(nodes,config);
            if (importEligible) {
                const auto persisted = nodes->surveyedTiles(config.worldHash, config.dimension);
                surveyedTiles.insert(persisted.begin(), persisted.end());
                if (config.enableSavedDemandImport) stream->enableSavedSourceDemand();
            }
            sampleNodeCount();
            if (config.log) config.log(std::format("v2 LMDB opened: nodes={} radiusChunks={} world={} dimension={}",
                nodeCount,config.lodRadiusChunks,config.worldHash,config.dimension));
            // v2 数据源门禁原来没有日志：缺这条就判断不出远景为什么只剩实时摄取的区块。
            if (config.log) config.log(std::format("v2 sources: preimport={} demandImport={} save={}",
                importEligible, config.enableSavedDemandImport,
                config.singleplayerWorldDir ? config.singleplayerWorldDir->string() : std::string("<none>")));
            std::lock_guard lock(coverage.mutex);
            coverage.epoch=config.worldEpoch;
            coverage.world=config.worldHash;
            coverage.nodeStore=nodes;
            coverage.masks.clear();
            return;
        }
        db = std::make_unique<TileDatabase>(config.dbPath);
        if (config.cacheIdentity) config.worldHash = lod_storage::identifyCache(config.dbPath,*config.cacheIdentity,config.worldHash);
        decltype(coverage.masks) masks;
        for (const auto& [key,mask] : db->generatedCoverage(config.worldHash,config.dimension)) masks.emplace(key,mask);
        {
            std::lock_guard lock(coverage.mutex);
            coverage.epoch = config.worldEpoch;
            coverage.world = config.worldHash;
            coverage.nodeStore.reset();
            masks.swap(coverage.masks);
        }
        for (std::uint8_t level = 0; level <= 4; ++level) {
            for (const auto& key : db->keys(config.worldHash, config.dimension, level)) available.insert(key);
        }
        for (const auto& key : db->surfaceDetails(config.worldHash,config.dimension)) updateDetailAncestors(key,true);
        for (const auto& key : db->beaconTiles(config.worldHash,config.dimension)) updateOverlayAncestors(key,true);
        for (const auto& key : db->bambooTiles(config.worldHash,config.dimension)) updateOverlayAncestors(key,true);
        for (const auto& key : db->pendingBiomeBackfill(config.worldHash,config.dimension)) legacyBiomes.insert(key);
        for (const auto& key : db->pendingTerrainBackfill(config.worldHash,config.dimension)) legacyBiomes.insert(key);
        if (config.log) {
            const auto path = config.singleplayerWorldDir.value_or(fs::path{}).u8string();
            config.log(std::format("singleplayer={} save={} preimport={}", config.singleplayerWorldDir.has_value(),
                std::string(path.begin(),path.end()), importEligible));
        }
    }

    ~Session() {
        {
            std::lock_guard lock(generatedCoverage.mutex);
            if (generatedCoverage.epoch == config.worldEpoch) {
                generatedCoverage.epoch = 0;
                generatedCoverage.nodeStore.reset();
            }
        }
        if (importThread.joinable()) {
            importThread.request_stop();
            importThread.join();
        }
        if (nodes) nodes->flush();
    }

    bool sampleNodeCount() {
        const auto now = Clock::now();
        if (now < nextNodeCount) return false;
        // 诊断数值不参与流送；低频采样，避免每批开启 LMDB 读事务。
        nodeCount = nodes->count();
        dimensionSummary = nodes->summary(config.worldHash, config.dimension);
        nextNodeCount = now + 1s;
        return true;
    }

    void remember(Sample sample) {
        auto& snapshot = *sample.snapshot;
        const ChunkCoord coord{snapshot.chunkX, snapshot.chunkZ};
        auto found = columns.find(coord);
        if (found == columns.end()) {
            age.push_back(coord);
            found = columns.emplace(coord, Column{std::prev(age.end()), {}}).first;
        }
        auto& column = found->second;
        auto& section = column.sections[snapshot.sectionY];
        if (section.snapshot && section.revision > sample.revision) return;
        sectionCount += !section.snapshot;
        section = std::move(sample);
        age.splice(age.end(), age, column.age);
        const auto key = lod::lod0KeyForChunk(config.worldHash, config.dimension, coord.x, coord.z);
        dirty.try_emplace(key, Clock::now() + kDebounce);
    }

    void trimColumns() {
        for (auto it = age.begin(); it != age.end() &&
            (columns.size() > kChunkCapacity || sectionCount > kSectionCapacity);) {
            const auto coord = *it;
            const auto key = lod::lod0KeyForChunk(config.worldHash, config.dimension, coord.x, coord.z);
            if (dirty.contains(key)) {
                ++it;
                continue;
            }
            sectionCount -= columns.at(coord).sections.size();
            columns.erase(coord);
            it = age.erase(it);
        }
    }

    void updateDetailAncestors(lod::TileKey key, bool present) {
        const bool changed = present ? detailLeaves.insert(key).second : detailLeaves.erase(key) != 0;
        if (!changed) return;
        while (key.lod < 4) {
            key = parentOf(key);
            if (present) {
                if (++detailDescendants[key] == 1) detailedParents.insert(key);
            } else if (--detailDescendants.at(key) == 0) {
                detailDescendants.erase(key);
                detailedParents.erase(key);
            }
        }
        recompute = true;
    }

    void noteDetail(const lod::LodTile& tile) {
        if (tile.key.lod) return;
        const bool detail = tile.hasSurfaceDetail(&colors);
        updateDetailAncestors(tile.key, detail);
        updateOverlayAncestors(tile.key,tile.hasBeacon() || tile.hasBamboo());
    }

    void updateOverlayAncestors(lod::TileKey leaf,bool present) {
        if (present ? !overlayLeaves.insert(leaf).second : overlayLeaves.erase(leaf) == 0) return;
        auto parent = leaf;
        while (parent.lod < 4) {
            parent = parentOf(parent);
            if (present) {
                overlaysUnder[parent].insert(leaf);
            } else {
                auto it = overlaysUnder.find(parent);
                it->second.erase(leaf);
                if (it->second.empty()) overlaysUnder.erase(it);
            }
            if (active.contains(parent)) refresh.insert(parent);
        }
        scheduleDirty = true;
    }

    std::optional<lod::LodTile> readCachedTile(lod::TileKey key) {
        bool damaged{};
        auto tile = db->readRecoverableTile(key,damaged,key.lod > 0);
        if (!tile && damaged && key.lod > 0 && key.lod <= 4) {
            tile = buildParent(key,{});
            if (tile) {
                db->putBatch(std::span{&*tile,1});
                refresh.insert(key);
                if (config.log) config.log(std::format("Rebuilt damaged cached tile L{} ({}, {}) from children",
                    key.lod,key.tileX,key.tileZ));
            } else {
                tile = db->readRecoverableTile(key,damaged,false);
            }
        }
        if (!tile && available.erase(key)) {
            scheduleDirty = recompute = true;
            if (!key.lod) {
                updateDetailAncestors(key,false);
                updateOverlayAncestors(key,false);
                std::lock_guard lock(generatedCoverage.mutex);
                generatedCoverage.masks.erase(key);
            }
            if (damaged && config.log) config.log(std::format("Skipped damaged cached tile L{} ({}, {})",
                key.lod,key.tileX,key.tileZ));
            if (importEligible) { scanned.clear(); surveyed.clear(); }
        }
        return tile;
    }

    using UpdatedChildren = std::unordered_map<lod::TileKey, const lod::LodTile*>;

    std::optional<lod::LodTile> buildParent(lod::TileKey parent,const UpdatedChildren& updated) {
        std::array<std::optional<lod::LodTile>,4> stored;
        std::array<const lod::LodTile*,4> children{};
        std::uint64_t revision{};
        for (int i=0;i<4;++i) {
            const auto x = std::int64_t(parent.tileX)*2 + i%2, z = std::int64_t(parent.tileZ)*2 + i/2;
            if (!std::in_range<std::int32_t>(x) || !std::in_range<std::int32_t>(z)) continue;
            const lod::TileKey key{parent.worldHash,parent.dimension,std::uint8_t(parent.lod-1),int(x),int(z)};
            if (const auto live = updated.find(key); live != updated.end()) {
                children[i] = live->second;
            } else if (available.contains(key)) {
                stored[i] = readCachedTile(key);
                if (stored[i]) {
                    stored[i]->worldEpoch = config.worldEpoch;
                    children[i] = &*stored[i];
                }
            }
            if (children[i]) revision = std::max(revision,children[i]->revision);
        }
        if (std::ranges::none_of(children, [](const auto* child) { return child != nullptr; })) return {};
        return lod::downsampleTile(parent,children,config.worldEpoch,revision,{.maxSpansPerColumn = 8});
    }

    void flush(std::vector<lod::LodTile> tiles) {
        std::vector<lod::LodTile> pyramid;
        for (std::uint8_t level = 0; level <= 4 && !tiles.empty(); ++level) {
            TileKeys parents;
            UpdatedChildren updated;
            for (const auto& tile : tiles) {
                updated.emplace(tile.key, &tile);
                if (level < 4) parents.insert(parentOf(tile.key));
            }
            std::vector<lod::LodTile> next;
            for (const auto& parent : parents) {
                if (auto tile = buildParent(parent,updated)) next.push_back(std::move(*tile));
            }
            std::move(tiles.begin(), tiles.end(), std::back_inserter(pyramid));
            tiles = std::move(next);
        }
        std::vector<TileDatabase::GeneratedCoverage> generated;
        for (const auto& tile : pyramid) {
            if (tile.key.lod || dirty.contains(tile.key)) continue;
            if (const auto it = pendingCommits.find(tile.key); it != pendingCommits.end())
                generated.push_back({tile.key,it->second.mask});
        }
        db->putBatch(pyramid,generated,&colors);
        if (!generated.empty()) {
            std::lock_guard lock(generatedCoverage.mutex);
            for (const auto& [key,mask] : generated) generatedCoverage.masks[key] |= mask;
        }
        for (const auto& tile : pyramid) {
            // A live rebuild or import can commit this column. A disk-only
            // backfill leaves its dirty key set until the live data is written.
            if (!tile.key.lod && !dirty.contains(tile.key)) {
                if (auto entry = pendingCommits.extract(tile.key); entry)
                    for (const auto& receipt : entry.mapped().receipts) ++*receipt;
            }
            noteDetail(tile);
            available.insert(tile.key);
            refresh.insert(tile.key);
            for (unsigned d = 0; d < lod::TileNeighbors{}.size(); ++d) {
                const auto neighbor = lod::horizontalNeighbor(tile.key,d);
                if (neighbor && active.contains(*neighbor)) refresh.insert(*neighbor);
            }
        }
        scheduleDirty = true;
    }

    lod::LodTile sampleLiveTile(const lod::TileKey& key, const lod::LodTile* previous) const {
        std::vector<lod::SubChunkSnapshot> snapshots;
        std::uint64_t revision = previous ? previous->revision + 1 : 0;
        for (int z = 0; z < 2; ++z) {
            for (int x = 0; x < 2; ++x) {
                const auto chunk = columns.find({key.tileX * 2 + x, key.tileZ * 2 + z});
                if (chunk == columns.end()) continue;
                const auto start = snapshots.size();
                for (const auto& [_, sample] : chunk->second.sections) {
                    snapshots.push_back(*sample.snapshot);
                    revision = std::max(revision, sample.revision);
                }
                if (key.dimension == 0 && config.sectionRange)
                    repairMissingSurfaceSky(std::span{snapshots}.subspan(start), config.sectionRange->last);
            }
        }
        return lod::ingestTile(key, snapshots, config.worldEpoch, revision, colors, config.sectionRange, previous);
    }

    void updateCoarseDeadline(bool deferred) {
        if (!deferred) {
            deferredCoarseIdleDue = deferredCoarseMaxDue = {};
        } else if (nodes->deferredCoarseCount(config.worldHash, config.dimension) != 0) {
            const auto now = Clock::now();
            deferredCoarseIdleDue = now + kCoarseIdle;
            if (deferredCoarseMaxDue == Clock::time_point{}) deferredCoarseMaxDue = now + kCoarseMaxAge;
        }
    }

    bool coarseDue() const {
        if (deferredCoarseMaxDue == Clock::time_point{}) return false;
        const auto now = Clock::now();
        return now >= deferredCoarseIdleDue || now >= deferredCoarseMaxDue ||
            nodes->deferredCoarseCount(config.worldHash, config.dimension) >= kCoarseParentsLimit;
    }

    bool liveDue() const {
        const auto now = Clock::now();
        return !dirty.empty() && (sectionCount >= kSectionCapacity ||
            std::ranges::any_of(dirty, [&](const auto& entry) { return entry.second <= now; }));
    }

    bool flushCoarse(bool force = false) {
        if (!nodes || (!force && !coarseDue())) return false;
        lod_storage::NodeStore::BoundaryMasks boundaries;
        const auto changed = nodes->flushDeferredCoarse(config.worldHash, config.dimension, &boundaries,
                                                        force ? SIZE_MAX : 1);
        const bool remaining = nodes->hasDeferredCoarse(config.worldHash, config.dimension);
        if (remaining) deferredCoarseIdleDue = Clock::time_point::min();
        else updateCoarseDeadline(false);
        if (!changed.empty()) stream->changed(changed, nullptr, {}, boundaries);
        return remaining;
    }

    bool generateNodes(bool force) {
        std::vector<const lod::SubChunkSnapshot*> snapshots;
        std::vector<std::uint64_t> revisions;
        std::vector<std::array<int,2>> generated, requestedColumns;
        std::vector<lod::TileKey> processed;
        const auto now=Clock::now();
        constexpr std::size_t sectionLimit = 192;
        constexpr std::size_t tileLimit = 32;
        const auto full = [&] { return snapshots.size() >= sectionLimit || processed.size() >= tileLimit; };
        const auto collect = [&](bool prioritizeReceipts) {
            for (const auto& [key, due] : dirty) {
                const auto pending = pendingCommits.find(key);
                if ((pending != pendingCommits.end()) != prioritizeReceipts) continue;
                if (!force && due > now && sectionCount < kSectionCapacity) continue;
                if (full()) return true;
                for (int i = 0; i < 4; ++i) {
                    const ChunkCoord c{2 * key.tileX + (i & 1), 2 * key.tileZ + (i >> 1)};
                    const auto it = columns.find(c);
                    if (it != columns.end()) for (const auto& [_, section] : it->second.sections) {
                        snapshots.push_back(section.snapshot.get());
                        revisions.push_back(section.revision);
                    }
                    if (prioritizeReceipts && (pending->second.mask & (1u << i))) generated.push_back({c.x, c.z});
                    if (prioritizeReceipts && (pending->second.requestedMask & (1u << i))) requestedColumns.push_back({c.x, c.z});
                }
                processed.push_back(key);
            }
            return false;
        };
        // 提交回执释放预生成的在途名额，不能排在普通编辑之后。
        const bool more = collect(true) || collect(false);
        if (processed.empty()) return false;
        // The first publish needs the complete leaf-to-root pyramid.
        const bool deferCoarse = !force && stream->active() > 0;
        lod_storage::NodeStore::BoundaryMasks boundaries;
        const auto changed = nodes->ingest(config.worldHash, config.dimension, snapshots, generated, revisions,
                                           false, &boundaries, deferCoarse);
        updateCoarseDeadline(deferCoarse);
        stream->changed(changed, !generated.empty() && camera ? &*camera : nullptr, requestedColumns,boundaries);
        for (auto key : processed) {
            if (auto pending=pendingCommits.extract(key); pending)
                for (const auto& receipt : pending.mapped().receipts) ++*receipt;
            for (int i=0;i<4;++i) {
                const auto it=columns.find({2*key.tileX+(i&1),2*key.tileZ+(i>>1)});
                if (it==columns.end()) continue;
                sectionCount-=it->second.sections.size();
                age.erase(it->second.age);
                columns.erase(it);
            }
            dirty.erase(key);
        }
        return more;
    }

    bool generate(bool force = false) {
        if (nodes) return generateNodes(force);
        const auto now = Clock::now();
        std::vector<lod::LodTile> tiles;
        for (auto it = dirty.begin(); it != dirty.end() && tiles.size() < 32;) {
            if (!force && it->second > now && sectionCount < kSectionCapacity) {
                ++it;
                continue;
            }
            const auto key = it->first;
            auto previous = readCachedTile(key);
            tiles.push_back(sampleLiveTile(key, previous ? &*previous : nullptr));
            if (tiles.back().hasMissingColumns()) legacyBiomes.insert(key);
            it = dirty.erase(it);
        }
        if (!tiles.empty()) flush(std::move(tiles));
        trimColumns();
        return false;
    }

    struct PendingCommit {
        unsigned mask{}, requestedMask{};
        std::vector<decltype(GeneratedColumn::committed)> receipts;
    };
    std::unordered_map<lod::TileKey, PendingCommit, lod::TileKeyHash> pendingCommits;

    void rememberGenerated(GeneratedColumn& column) {
        const auto& first = column.sections.front();
        const auto key = lod::lod0KeyForChunk(config.worldHash, config.dimension, first.chunkX, first.chunkZ);
        const auto bit = columnBit({first.chunkX,first.chunkZ});
        if (column.estimateSky) {
            lightGeneratedColumn(column.sections,colors);
            std::ranges::reverse(column.sections);
            leveldb_importer::applyOfflineSky(column.sections, config.dimension, colors);
        }
        for (auto& section : column.sections)
            remember({column.epoch, column.dimension, column.revision, LodEngine::SnapshotPtr(new lod::SubChunkSnapshot(std::move(section)))});
        auto& pending = pendingCommits[key];
        pending.receipts.push_back(std::move(column.committed));
        pending.mask |= bit;
        if (column.prepareRequestedColumn) pending.requestedMask |= bit;
        // Even if newer live revisions superseded every section, its receipt needs a transaction.
        dirty[key] = Clock::now();
    }

    void resetSurvey() {
        if (importThread.joinable()) {
            importThread.request_stop();
            importThread.join();
        }
        // The producer has exited. Any completed tiles remain queued for merging.
        scanned.clear();
        surveyed.clear();
        sectorIncompleteRetries.clear();
        retryAfter = {};
        demandBootstrap.reset();
        nextDemandImport = {};
        demandColumnsWithoutRecords.clear();
        demandImport = false;
        scheduleDirty = recompute = true;
    }

    void refreshNearby() {
        resetSurvey();
        if (nodes) {
            // Any queued results predate this refresh. Keep their data, but let the
            // fresh survey replace coverage for forced tiles.
            std::vector<lod::TileKey> invalidated;
            if (camera && importEligible) {
                const int cx = static_cast<int>(std::floor(camera->x / 32.0));
                const int cz = static_cast<int>(std::floor(camera->z / 32.0));
                for (int z = cz - 8; z <= cz + 8; ++z)
                    for (int x = cx - 8; x <= cx + 8; ++x) {
                        const lod::TileKey key{config.worldHash, config.dimension, 0, x, z};
                        forceRead.insert(key);
                        if (surveyedTiles.erase(key)) invalidated.push_back(key);
                    }
                for (auto& batch : incomingSections)
                    if (batch.surveyed && forceRead.contains(*batch.surveyed)) batch.surveyed.reset();
            }
            nodes->forgetSurveyedTiles(config.worldHash, config.dimension, invalidated);
            stream->reset();
            return;
        }
        while (!incoming.empty()) mergeImport();
        if (!camera) return;
        const int cx = static_cast<int>(std::floor(camera->x / 32.0));
        const int cz = static_cast<int>(std::floor(camera->z / 32.0));
        for (int z = cz - 8; z <= cz + 8; ++z)
            for (int x = cx - 8; x <= cx + 8; ++x) {
                lod::TileKey key{config.worldHash, config.dimension, 0, x, z};
                if (importEligible && available.contains(key)) forceRead.insert(key);
            }
        refresh.insert(active.begin(), active.end());
    }

    bool startDemandImport(const LodEngine::ImportThreadSetup& setup) {
        if (!config.enableSavedDemandImport || !stream || !importEligible || !camera) return false;
        const auto now = Clock::now();
        if (demandImport) {
            if (!importFinished.load()) return true;
            importThread.join();
            demandImport = false;
            auto missing = std::exchange(demandColumnsWithoutRecords, {});
            if (!demandRetryAfterFailure.empty()) {
                stream->restoreSavedSourceMisses(*camera, demandRetryAfterFailure);
                demandRetryAfterFailure.clear();
            }
            // 存档快照可能早于当前宿主加载状态；已加载或已排队采样的列不再申请补列。
            std::erase_if(missing, [&](const auto& column) {
                const ChunkCoord chunk{column.first, column.second};
                return loaded.contains(chunk) || columns.contains(chunk);
            });
            if (!missing.empty() && config.savedColumnsWithoutRecords)
                config.savedColumnsWithoutRecords(config.worldEpoch, config.dimension, missing);
            nextDemandImport = now + 2s;
            return false;
        }
        if (!demandBootstrap) demandBootstrap = now + 50ms;
        if (!importThread.joinable() && now < *demandBootstrap && stream->hasPendingWork() &&
            !stream->hasSavedSourceDetailMiss()) {
            // Mesh worker 首批查询异步完成；冷启动先给真实缺页一个短窗口。
            return true;
        }
        if (now < nextDemandImport) return false;
        // Keep demand queued while the active reader finishes its survey.
        if (importThread.joinable()) return false;
        std::vector<lod::v2::NodeKey> directLeaves;
        auto keys = stream->takeSavedSourceMisses(*camera, config.savedColumnsWithoutRecords ? &directLeaves : nullptr);
        if (keys.empty()) return false;

        constexpr std::size_t maxColumns = 64;
        const auto cx = static_cast<std::int64_t>(std::floor(camera->x / 16));
        const auto cz = static_cast<std::int64_t>(std::floor(camera->z / 16));
        const auto radius = static_cast<std::int64_t>(config.lodRadiusChunks);
        const auto minX = std::max<std::int64_t>(INT32_MIN, cx - radius), maxX = std::min<std::int64_t>(INT32_MAX, cx + radius);
        const auto minZ = std::max<std::int64_t>(INT32_MIN, cz - radius), maxZ = std::min<std::int64_t>(INT32_MAX, cz + radius);
        leveldb_importer::ImportOptions options;
        options.worldDir = *config.singleplayerWorldDir;
        options.outDb = config.dbPath;
        options.dimension = config.dimension;
        options.worldHash = config.worldHash;
        options.resources = &colors;
        options.sectionRange = config.sectionRange;
        options.centerChunkX = static_cast<int>(cx);
        options.centerChunkZ = static_cast<int>(cz);
        // 直接细页先入队。每页的列集合要么完整进入本批，要么留到下一批，
        // 不能把已经取出的页当成全部读过，也不能反复读同一页的首列。
        std::set<lod::v2::NodeKey> direct(directLeaves.begin(), directLeaves.end());
        std::stable_partition(keys.begin(), keys.end(), [&](const auto key) { return direct.contains(key); });
        std::vector<lod::v2::NodeKey> admitted, waiting;
        std::unordered_set<std::uint64_t> seenColumns;
        seenColumns.reserve(maxColumns * 2);
        const auto packColumn = [](int x, int z) noexcept -> std::uint64_t {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32U) |
                   static_cast<std::uint32_t>(z);
        };
        for (std::size_t idx = 0; idx < keys.size(); ++idx) {
            const auto key = keys[idx];
            if (options.exactColumns.size() >= maxColumns) {
                waiting.insert(waiting.end(), keys.begin() + static_cast<std::ptrdiff_t>(idx), keys.end());
                break;
            }
            const auto width = std::int64_t{2} << key.lod;
            const auto x0 = std::max(minX, key.x * width), x1 = std::min(maxX, (std::int64_t{key.x} + 1) * width - 1);
            const auto z0 = std::max(minZ, key.z * width), z1 = std::min(maxZ, (std::int64_t{key.z} + 1) * width - 1);
            if (x0 > x1 || z0 > z1) { waiting.push_back(key); continue; }
            const auto x = std::clamp(cx, x0, x1), z = std::clamp(cz, z0, z1);
            // 粗页仅补相机附近的代表列，其余仍由普通扫描负责。
            const int reach = key.lod == 0 ? 1 : 2;
            std::vector<std::pair<int, int>> fresh;
            for (auto px = std::max(x0, x - reach); px <= std::min(x1, x + reach); ++px) {
                for (auto pz = std::max(z0, z - reach); pz <= std::min(z1, z + reach); ++pz) {
                    const auto packed = packColumn(static_cast<int>(px), static_cast<int>(pz));
                    if (!seenColumns.contains(packed)) fresh.emplace_back(static_cast<int>(px), static_cast<int>(pz));
                }
            }
            if (fresh.size() > maxColumns - options.exactColumns.size()) { waiting.push_back(key); continue; }
            for (const auto& col : fresh) seenColumns.insert(packColumn(col.first, col.second));
            options.exactColumns.insert(options.exactColumns.end(), fresh.begin(), fresh.end());
            admitted.push_back(key);
        }
        stream->restoreSavedSourceMisses(*camera, waiting);
        if (options.exactColumns.empty()) return false;
        std::erase_if(directLeaves, [&](auto key) { return std::ranges::find(admitted, key) == admitted.end(); });
        options.streamSections = [this](std::vector<lod::SubChunkSnapshot>&& sections, std::stop_token stop) {
            queueImportedSections(std::move(sections), stop, {});
        };
        if (config.log) config.log(std::format("saved demand columns={}", options.exactColumns.size()));
        demandImport = true;
        importFinished = false;
        importThread = std::jthread([this, options = std::move(options), setup, leaves = std::move(directLeaves), retry = std::move(keys)](std::stop_token stop) {
            try {
                if (setup) setup();
                auto stats = leveldb_importer::importBedrockWorld(options, stop);
                if (!stop.stop_requested() && stats.levelDb.incompleteWalTails) {
                    demandRetryAfterFailure = std::move(retry);
                } else if (!stop.stop_requested() && !leaves.empty()) {
                    // 代表列的补读结果不等于直接细页请求的缺列证据。
                    std::erase_if(stats.exactColumnsWithoutRecords, [&](const auto& column) {
                        const auto floorHalf = [](std::int64_t v) { return (v - (v < 0)) / 2; };
                        return std::ranges::none_of(leaves, [&](const auto& leaf) {
                            return leaf.x == floorHalf(column.first) && leaf.z == floorHalf(column.second);
                        });
                    });
                    demandColumnsWithoutRecords = std::move(stats.exactColumnsWithoutRecords);
                }
            } catch (const std::exception& e) {
                // 活跃存档轮换时交给普通扫描重试；失败不记录成缺列，也不吞掉请求。
                if (!stop.stop_requested()) {
                    demandRetryAfterFailure = std::move(retry);
                    if (config.log) config.log(std::format("saved demand read deferred: {}", e.what()));
                }
            }
            importFinished.store(true);
        });
        return true;
    }

    void queueImportedSections(std::vector<lod::SubChunkSnapshot>&& sections, std::stop_token stop,
                               std::optional<lod::TileKey> surveyedTile) {
        std::unique_lock lock(importMutex);
        if (importSpace.wait(lock, stop, [&] { return incomingSections.size() < 4; }) && !stop.stop_requested())
            incomingSections.push_back({std::move(sections), surveyedTile});
    }

    void startImport(const LodEngine::ErrorCallback& error, const LodEngine::ImportThreadSetup& setup) {
        if (!importEligible || !camera) return;
        // Even cell widths keep every LOD0 tile wholly inside one survey cell.
        const int stride = std::max(2, static_cast<int>(config.lodRadiusChunks / 2) & ~1);
        const int reach = (static_cast<int>(config.lodRadiusChunks) + stride - 1) / stride;
        const ChunkCoord sector{static_cast<int>(std::floor(camera->x / (16 * stride))),
                                static_cast<int>(std::floor(camera->z / (16 * stride)))};
        if (importThread.joinable()) {
            if (!importFinished.load()) {
                const auto limit = nodes ? 2 : 1;
                if (std::abs(std::int64_t{sector.x} - importSector.x) > limit ||
                    std::abs(std::int64_t{sector.z} - importSector.z) > limit)
                    importThread.request_stop();
                return;
            }
            importThread.join();
            if (importSuccess) {
                sectorIncompleteRetries.erase(importSector);
                scanned.insert(importSector);
                for (int z = -reach; z <= reach; ++z)
                    for (int x = -reach; x <= reach; ++x)
                        surveyed.insert({importSector.x + x, importSector.z + z});
            } else if (sector == importSector) {
                const auto failures = ++sectorIncompleteRetries[importSector];
                const auto backoff = failures == 1 ? 2s : failures == 2 ? 30s : failures == 3 ? 120s : 300s;
                retryAfter = Clock::now() + backoff;
            }
        }
        if (scanned.contains(sector) || Clock::now() < retryAfter) return;
        importSector = sector;
        importFinished = importSuccess = false;
        leveldb_importer::ImportOptions options{*config.singleplayerWorldDir,
                                                config.dbPath,
                                                config.dimension,
                                                static_cast<int>(std::floor(camera->x / 16)),
                                                static_cast<int>(std::floor(camera->z / 16)),
                                                static_cast<unsigned>((reach + 1) * stride),
                                                0,
                                                config.worldHash};
        options.resources = &colors;
        options.sectionRange = config.sectionRange;
        LoadedChunks unscanned;
        for (int z = -reach; z <= reach; ++z)
            for (int x = -reach; x <= reach; ++x) {
                const ChunkCoord cell{sector.x + x, sector.z + z};
                if (!surveyed.contains(cell)) unscanned.insert(cell);
            }
        if (unscanned.empty()) {
            scanned.insert(sector);
            return;
        }
        // Only a cold camera footprint needs a small first pass. Already cached scenes
        // can publish immediately while their regular survey runs in the background.
        bool prioritizeCenter = !nodes && available.empty();
        if (!nodes && !prioritizeCenter && scanned.empty()) {
            const auto nearKey = lod::lod0KeyForChunk(config.worldHash,config.dimension,options.centerChunkX,options.centerChunkZ);
            prioritizeCenter = !available.contains(nearKey);
        }
        if (nodes && !surveyed.contains(sector)) {
            // A first survey at an ultra-long radius can take much longer than the nearby terrain.
            const lod::v2::NodeKey eyeLeaf{config.worldHash, config.dimension, 0,
                static_cast<int>(std::floor(camera->x / 32)), static_cast<int>(std::floor(camera->y / 32)),
                static_cast<int>(std::floor(camera->z / 32))};
            prioritizeCenter = !nodes->contains(eyeLeaf);
        }
        auto known = nodes ? surveyedTiles : available;
        for (const auto& key : legacyBiomes) known.erase(key);
        for (const auto& key : forceRead) known.erase(key);
        options.skipTile = [known = std::move(known), cells = std::move(unscanned), stride](const lod::TileKey& key) {
            const auto cell = [stride](int tile) {
                const auto width = stride / 2;
                return tile / width - (tile % width < 0);
            };
            return !cells.contains({cell(key.tileX), cell(key.tileZ)}) || known.contains(key);
        };
        if (nodes) options.streamSurveySections = [this](std::vector<lod::SubChunkSnapshot>&& sections, std::stop_token stop,
                                                   std::optional<lod::TileKey> surveyedTile) {
            queueImportedSections(std::move(sections), stop, surveyedTile);
        };
        else options.streamTile = [this](lod::LodTile&& tile, std::stop_token stop) {
            std::unique_lock lock(importMutex);
            if (importSpace.wait(lock, stop, [&] { return incoming.size() < 64; })) incoming.push_back(std::move(tile));
        };
        if (config.log)
            config.log(std::format("scan sector=({},{}) center=({},{}) radiusChunks={}", sector.x, sector.z,
                                   options.centerChunkX, options.centerChunkZ, options.maxRadiusChunks));
        importThread = std::jthread([this, options = std::move(options), error, setup, prioritizeCenter](std::stop_token stop) mutable {
            if (setup) setup();
            for (unsigned attempt = 0; attempt < 3 && !stop.stop_requested(); ++attempt) {
                try {
                    const auto started = Clock::now();
                    std::uint64_t nearbyDecoded{}, nearbyFailed{};
                    if (prioritizeCenter && options.maxRadiusChunks > 16) {
                        auto nearby = options;
                        nearby.maxRadiusChunks = 12;
                        const auto skip = std::move(nearby.skipTile);
                        nearby.skipTile = [&](const lod::TileKey& key) {
                            const auto dx = 2*key.tileX - nearby.centerChunkX, dz = 2*key.tileZ - nearby.centerChunkZ;
                            return dx < -12 || dx+1 > 12 || dz < -12 || dz+1 > 12 || skip(key);
                        };
                        TileKeys delivered;
                        if (options.streamSurveySections) {
                            nearby.streamSurveySections = [&](std::vector<lod::SubChunkSnapshot>&& sections, std::stop_token token,
                                                        std::optional<lod::TileKey> surveyedTile) {
                                if (surveyedTile) delivered.insert(*surveyedTile);
                                options.streamSurveySections(std::move(sections), token, surveyedTile);
                            };
                        } else {
                            nearby.streamTile = [&](lod::LodTile&& tile, std::stop_token token) {
                                delivered.insert(tile.key);
                                options.streamTile(std::move(tile), token);
                            };
                        }
                        const auto first = leveldb_importer::importBedrockWorld(nearby,stop);
                        nearbyDecoded = first.decodedSubChunks;
                        nearbyFailed = first.failedSubChunks;
                        if (config.log) config.log(std::format("nearby ready tiles={} elapsedMs={}", delivered.size(),
                            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-started).count()));
                        // 批次存在不完整记录时，已交付某个 section 不代表整块 tile 都读完了。
                        if (options.streamSurveySections ||
                            (!first.failedSubChunks && !first.skippedSubChunks && !first.levelDb.incompleteWalTails)) {
                            options.skipTile = [prior=std::move(options.skipTile), delivered=std::move(delivered)](const lod::TileKey& key) {
                                return delivered.contains(key) || prior(key);
                            };
                        }
                        prioritizeCenter = false;
                    }
                    const auto result = leveldb_importer::importBedrockWorld(options, stop);
                    const auto totalDecoded = result.decodedSubChunks + nearbyDecoded;
                    const auto totalFailed = result.failedSubChunks + nearbyFailed;
                    if (config.log)
                        config.log(std::format(
                            "scan {} decoded={} failed={} skipped={} walTails={} elapsedMs={}",
                            stop.stop_requested() ? "cancelled" : "finished", totalDecoded,
                            totalFailed, result.skippedSubChunks, result.levelDb.incompleteWalTails,
                            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()));
                    importSuccess = !stop.stop_requested() && totalFailed == 0 && result.skippedSubChunks == 0 &&
                                    !result.levelDb.incompleteWalTails;
                    break;
                } catch (const std::exception& e) {
                    if (attempt == 2 && !stop.stop_requested() && error) error(e.what());
                }
                // An active save can rotate a MANIFEST or WAL underneath the read-only scanner.
                std::condition_variable_any timer;
                std::mutex mutex;
                std::unique_lock lock(mutex);
                timer.wait_for(lock, stop, 500ms, [] { return false; });
            }
            importFinished.store(true);
        });
    }

    void mergeImport() {
        if (nodes) {
            std::deque<ImportedSections> batches;
            std::size_t count = 0;
            bool moreIncoming = false;
            {
                std::lock_guard lock(importMutex);
                while (!incomingSections.empty()) {
                    const auto size = incomingSections.front().sections.size();
                    if (count && count + size > 192) break;
                    count += size;
                    batches.push_back(std::move(incomingSections.front()));
                    incomingSections.pop_front();
                }
                moreIncoming = !incomingSections.empty();
            }
            if (batches.empty()) return;
            importSpace.notify_one();
            std::vector<const lod::SubChunkSnapshot*> refs;
            refs.reserve(count);
            std::vector<lod::TileKey> surveyed, committed;
            for (const auto& batch : batches) {
                for (const auto& section : batch.sections) refs.push_back(&section);
                if (batch.surveyed) surveyed.push_back(*batch.surveyed);
            }
            lod_storage::NodeStore::BoundaryMasks boundaries;
            const bool producing = importThread.joinable() && !importFinished.load();
            const bool deferCoarse = stream->active() > 0 && (moreIncoming || producing);
            auto changed = nodes->ingest(config.worldHash, config.dimension, refs, {}, {}, true, &boundaries,
                                         deferCoarse, surveyed, &committed);
            updateCoarseDeadline(deferCoarse);
            for (const auto& tile : committed) {
                surveyedTiles.insert(tile);
                forceRead.erase(tile);
            }
            imported+=std::ranges::count_if(changed,[](const auto& k){ return k.lod==0; });
            stream->changed(changed,nullptr,{},boundaries);
            if (camera) stream->prepareSavedLights(refs, *camera, colors);
            return;
        }
        std::vector<lod::LodTile> staged, batch;
        std::vector<lod::TileKey> migrated, missingTerrain;
        {
            std::lock_guard lock(importMutex);
            while (!incoming.empty() && staged.size() < 48) {
                staged.push_back(std::move(incoming.front()));
                incoming.pop_front();
            }
        }
        importSpace.notify_one();
        for (auto& tile : staged) {
            if (forceRead.erase(tile.key)) {
                if (auto cached = readCachedTile(tile.key)) {
                    tile.revision = cached->revision;
                    if (tile.hasMissingColumns()) backfillColumns(tile, *cached);
                }
                batch.push_back(sampleLiveTile(tile.key, &tile));
                dirty.erase(tile.key);
                migrated.push_back(tile.key);
                if (batch.back().hasMissingColumns()) missingTerrain.push_back(tile.key);
            } else if (available.contains(tile.key)) {
                auto previous = readCachedTile(tile.key);
                if (!previous || (!legacyBiomes.contains(tile.key) && !previous->hasMissingColumns())) continue;
                // Preserve live geometry and any already sampled biome. Old spans
                // that cross vertically changing biomes pick the exposed top's tint.
                bool changed = backfillColumns(*previous, tile);
                changed |= backfillShapes(*previous, tile);
                for (std::size_t col=0; col<lod::kTileColumnCount; ++col) {
                    const auto source = tile.columnSpans(col);
                    for (auto i=previous->columnSpanOffset[col]; i<previous->columnSpanOffset[col+1]; ++i) {
                        auto& span = previous->spans[i];
                        if (span.biomeId != 0) continue;
                        auto match = std::ranges::find_if(source,[&](const auto& candidate) {
                            return candidate.biomeId && candidate.y0 < span.y1 && candidate.y1 >= span.y1;
                        });
                        if (match == source.end()) continue;
                        const auto& name = tile.biomePalette.at(match->biomeId);
                        auto& palette = previous->biomePalette;
                        const auto it = std::ranges::find(palette,name);
                        if (it == palette.end() && palette.size() >= UINT16_MAX) continue;
                        span.biomeId = static_cast<std::uint16_t>(it-palette.begin());
                        if (it == palette.end()) palette.push_back(name);
                        changed = true;
                    }
                }
                if (previous->hasMissingColumns()) missingTerrain.push_back(tile.key);
                if (changed) {
                    ++previous->revision;
                    previous->worldEpoch = config.worldEpoch;
                    batch.push_back(std::move(*previous));
                }
                migrated.push_back(tile.key);
            } else if (dirty.contains(tile.key)) {
                // The live queue and offline scanner meet before either has published
                // this tile. Keep every loaded edit and fill untouched sections from disk.
                batch.push_back(sampleLiveTile(tile.key, &tile));
                dirty.erase(tile.key);
            } else {
                tile.worldEpoch = config.worldEpoch;
                batch.push_back(std::move(tile));
                ++imported;
            }
        }
        if (!batch.empty()) flush(std::move(batch));
        db->finishBiomeBackfill(migrated, missingTerrain);
        for (const auto& key : migrated) legacyBiomes.erase(key);
    }

    void publish(const LodEngine::TileOutputCallback& output, const std::atomic<std::int64_t>& desiredEpoch) {
        if (!camera || !scheduleDirty) return;
        if (recompute) {
            ordered = scheduler.select(*camera, config.worldHash, config.lodRadiusChunks,
                config.maxActiveGpuTiles, loaded, available, detailedParents);
            wanted = TileKeys(ordered.begin(), ordered.end());
            TileKeys finer;
            for (auto key : ordered) {
                while (key.lod < 4) {
                    key = parentOf(key);
                    if (!finer.insert(key).second) break;
                }
            }
            std::unordered_map<lod::TileKey,std::uint8_t> edges;
            for (const auto& key : ordered) {
                std::uint8_t mask{};
                for (unsigned d=0; d<4; ++d) {
                    auto neighbor = lod::horizontalNeighbor(key,d);
                    if (!neighbor || wanted.contains(*neighbor)) continue;
                    bool different = finer.contains(*neighbor);
                    while (!different && neighbor->lod < 4) {
                        *neighbor = parentOf(*neighbor);
                        different = wanted.contains(*neighbor);
                    }
                    if (different) mask |= std::uint8_t(1u << d);
                }
                if (mask) edges.emplace(key,mask);
                const auto previous = transitionEdges.find(key);
                if (active.contains(key) && mask != (previous != transitionEdges.end() ? previous->second : 0))
                    refresh.insert(key);
            }
            transitionEdges.swap(edges);
            previews = scheduler.initialCover(*camera, ordered, available);
            std::ranges::reverse(previews);
        }
        recompute = false;
        // Adjacent uploads in this batch share their decoded tile and border samples.
        std::unordered_map<lod::TileKey,lod::LodTile> decoded;
        const auto readTile = [&](const lod::TileKey& key) -> const lod::LodTile* {
            if (!available.contains(key)) return nullptr;
            if (const auto it = decoded.find(key); it != decoded.end()) return &it->second;
            if (auto tile = readCachedTile(key)) {
                return &decoded.emplace(key,std::move(*tile)).first->second;
            }
            return nullptr;
        };
        auto send = [&](const std::vector<lod::TileKey>& remove, const std::vector<lod::TileKey>& upload) {
            if (desiredEpoch != config.worldEpoch) return false;
            std::vector<lod::TileUpdate> changes;
            changes.reserve(remove.size() + upload.size());
            for (const auto& key : remove) changes.push_back({key, std::nullopt});
            // Database reads stay on the owner thread. A bounded group shares
            // immutable border tiles until all of its mesh jobs have joined.
            for (std::size_t offset = 0; offset < upload.size();) {
                if (decoded.size() > 40) decoded.clear();
                const auto count = std::min<std::size_t>(4, upload.size() - offset);
                std::vector<std::future<lod::TileMesh>> jobs;
                for (const auto& key : std::span{upload}.subspan(offset, count)) {
                    const auto* tile = readTile(key);
                    if (!tile) return false;
                    lod::TileNeighbors neighbors{};
                    for (unsigned d = 0; d < neighbors.size(); ++d) {
                        if (const auto neighbor = lod::horizontalNeighbor(key,d)) neighbors[d] = readTile(*neighbor);
                    }
                    const auto edge = transitionEdges.find(key);
                    const std::uint8_t mask = edge == transitionEdges.end() ? 0 : edge->second;
                    if (count == 1) changes.push_back({key, lod::buildTileMesh(*tile, colors, neighbors, true,mask)});
                    else jobs.push_back(std::async(std::launch::async, [this, tile, neighbors,mask] {
                        return lod::buildTileMesh(*tile, colors, neighbors, true,mask);
                    }));
                }
                for (std::size_t i = 0; i < jobs.size(); ++i)
                    changes.push_back({upload[offset+i], jobs[i].get()});
                offset += count;
            }
            for (auto& change : changes) {
                if (!change.mesh || !change.key.lod) continue;
                const auto found = overlaysUnder.find(change.key);
                if (found == overlaysUnder.end()) continue;
                // Reading a damaged leaf can remove it from the spatial index.
                const auto leaves = found->second;
                for (const auto& leaf : leaves) {
                    if (decoded.size() > 40) decoded.clear();
                    const auto* source = readTile(leaf);
                    if (!source) continue;
                    lod::appendDistantBamboo(*change.mesh,*source,colors);
                    if (!source->hasBeacon()) continue;
                    lod::TileNeighbors neighbors{};
                    for (unsigned d=0;d<neighbors.size();++d) {
                        if (const auto key = lod::horizontalNeighbor(leaf,d)) neighbors[d] = readTile(*key);
                    }
                    lod::appendDistantBeaconBeams(*change.mesh,*source,colors,neighbors);
                }
            }
            if (!output(config.worldEpoch, std::move(changes))) return false;
            for (const auto& key : remove) active.erase(key);
            for (const auto& key : upload) {
                active.insert(key);
                refresh.erase(key);
            }
            return true;
        };

        TileKeys wantedAncestors;
        for (auto key : ordered) {
            while (key.lod < 4) {
                key = parentOf(key);
                if (!wantedAncestors.insert(key).second) break;
            }
        }
        std::vector<lod::TileKey> outOfRange;
        for (const auto& key : active) {
            if (wanted.contains(key)) continue;
            bool replaced = wantedAncestors.contains(key);
            for (auto parent = key; !replaced && parent.lod < 4;) {
                parent = parentOf(parent);
                replaced = wanted.contains(parent);
            }
            if (!replaced) outOfRange.push_back(key);
            if (outOfRange.size() == 128) break;
        }
        if (!outOfRange.empty() && !send(outOfRange, {})) return;

        unsigned uploaded{};
        if (!previews.empty()) {
            TileKeys occupied;
            for (auto key : active) {
                occupied.insert(key);
                while (key.lod < 4) {
                    key = parentOf(key);
                    occupied.insert(key);
                }
            }
            while (!previews.empty() && uploaded < 8 && active.size() < config.maxActiveGpuTiles) {
                const auto key = previews.back();
                bool intersects = occupied.contains(key);
                for (auto p = key; !intersects && p.lod < 4;) {
                    p = parentOf(p);
                    intersects = active.contains(p);
                }
                if (!intersects) {
                    if (!send({}, {key})) return;
                    ++uploaded;
                }
                previews.pop_back();
            }
        }
        // Mesh independent additions together. Parent/child substitutions below
        // remain atomic, including when a saturated renderer asks us to retry.
        if (active.size() < config.maxActiveGpuTiles && uploaded < 32) {
            TileKeys occupied;
            for (auto key : active) {
                occupied.insert(key);
                while (key.lod < 4) {
                    key = parentOf(key);
                    occupied.insert(key);
                }
            }
            std::vector<lod::TileKey> additions;
            for (const auto& key : ordered) {
                if (occupied.contains(key)) continue;
                bool covered = false;
                for (auto parent = key; !covered && parent.lod < 4;) {
                    parent = parentOf(parent);
                    covered = active.contains(parent);
                }
                if (!covered) additions.push_back(key);
                if (additions.size() >= 32 - uploaded || active.size() + additions.size() >= config.maxActiveGpuTiles) break;
            }
            if (!additions.empty() && !send({}, additions)) return;
            uploaded += static_cast<unsigned>(additions.size());
        }
        bool intermediate = outOfRange.size() == 128;
        bool capDeferred = false;
        for (const auto& key : ordered) {
            if (uploaded >= 32) return;
            if (active.contains(key)) {
                if (refresh.contains(key)) {
                    if (!send({}, {key})) return;
                    ++uploaded;
                }
                continue;
            }
            std::optional<lod::TileKey> previousParent;
            for (auto ancestor = key; ancestor.lod < 4;) {
                ancestor = parentOf(ancestor);
                if (active.contains(ancestor)) {
                    previousParent = ancestor;
                    break;
                }
            }
            if (previousParent) {
                // An intermediate coarse child is safe only when its entire area belongs
                // to the new cut. Partial islands and vanilla-suppressed holes go straight
                // to the selected descendants in the same remove/upload transaction.
                std::array<std::vector<lod::TileKey>,4> groups;
                for (const auto& target : ordered) {
                    if (!containsTile(*previousParent, target)) continue;
                    auto child = target;
                    while (child.lod + 1 < previousParent->lod) child = parentOf(child);
                    groups[(child.tileZ - previousParent->tileZ * 2) * 2 + child.tileX - previousParent->tileX * 2].push_back(target);
                }
                std::vector<lod::TileKey> children;
                for (const auto& group : groups) {
                    if (group.empty()) continue;
                    auto child = group.front();
                    while (child.lod + 1 < previousParent->lod) child = parentOf(child);
                    unsigned area{};
                    for (const auto& target : group) area += 1U << (2 * target.lod);
                    if (area == (1U << (2 * child.lod)) && available.contains(child)) children.push_back(child);
                    else children.insert(children.end(),group.begin(),group.end());
                }
                if (active.size() - 1 + children.size() > config.maxActiveGpuTiles) {
                    capDeferred = true;
                    continue;
                }
                if (!send({*previousParent}, children)) return;
                intermediate = true;
                uploaded += static_cast<unsigned>(children.size());
                continue;
            }
            std::vector<lod::TileKey> descendants;
            for (const auto& old : active) {
                if (containsTile(key, old)) descendants.push_back(old);
            }
            if (active.size() - descendants.size() >= config.maxActiveGpuTiles) {
                capDeferred = true;
                continue;
            }
            if (!send(descendants, {key})) return;
            ++uploaded;
        }
        if (intermediate || (capDeferred && uploaded)) return;
        refresh.clear();
        scheduleDirty = recompute;
    }

    WorldSessionConfig config;
    GenerationCoverage& generatedCoverage;
    std::unique_ptr<lod_storage::CacheLease> lease;
    std::shared_ptr<lod_storage::NodeStore> nodes;
    std::optional<VoxelStream> stream;
    std::unique_ptr<TileDatabase> db;
    bool skyIndexReady{};
    TileKeys legacyBiomes, surveyedTiles;
    TileKeys available, active, wanted, refresh, forceRead, detailedParents, detailLeaves;
    bool detailIndexReady{}, resurveyAfterIndex{};
    std::unordered_map<lod::TileKey,unsigned> detailDescendants;
    TileKeys overlayLeaves;
    std::unordered_map<lod::TileKey,TileKeys> overlaysUnder;
    std::unordered_map<lod::TileKey,std::uint8_t> transitionEdges;
    std::vector<lod::TileKey> ordered, previews;
    std::list<ChunkCoord> age;
    std::unordered_map<ChunkCoord, Column, ChunkCoordHash> columns;
    std::unordered_map<lod::TileKey, Clock::time_point> dirty;
    std::size_t sectionCount{};
    std::optional<Camera> camera;
    LoadedChunks loaded;
    LodScheduler scheduler;
    lod::ColorLut colors;
    LoadedChunks scanned, surveyed;
    std::unordered_map<ChunkCoord, unsigned, ChunkCoordHash> sectorIncompleteRetries;
    ChunkCoord importSector;
    Clock::time_point retryAfter{}, nextDemandImport{}, deferredCoarseIdleDue{}, deferredCoarseMaxDue{};
    std::optional<Clock::time_point> demandBootstrap;
    bool demandImport{};
    // 补读线程写入；引擎线程只在 join 后读取或清理。
    decltype(leveldb_importer::ImportStats::exactColumnsWithoutRecords) demandColumnsWithoutRecords;
    // 补读线程写入，只在 join 后由引擎线程归还；避免一次失败永久吞掉缺页请求。
    std::vector<lod::v2::NodeKey> demandRetryAfterFailure;
    std::mutex importMutex;
    std::condition_variable_any importSpace;
    std::deque<lod::LodTile> incoming;
    struct ImportedSections {
        std::vector<lod::SubChunkSnapshot> sections;
        std::optional<lod::TileKey> surveyed;
    };
    std::deque<ImportedSections> incomingSections;
    std::atomic_bool importFinished{};
    bool importSuccess{};
    std::jthread importThread;
    bool importEligible{}, scheduleDirty{true}, recompute{true};
    bool finishingClear{};
    lod_storage::NodeStore::DimensionSummary dimensionSummary;
    std::uint64_t imported{}, nodeCount{};
    Clock::time_point nextNodeCount = Clock::time_point::min();
};

} // namespace

struct LodEngine::Impl {
    using Queue = std::list<std::pair<SectionKey, Sample>>;

    struct Shard {
        std::mutex mutex;
        Queue queue;
        std::unordered_map<SectionKey, Queue::iterator, SectionKeyHash> index;
    };
    Impl(TileOutputCallback outputValue, ErrorCallback errorValue, ImportThreadSetup setupValue)
        : output(std::move(outputValue)), error(std::move(errorValue)), importSetup(std::move(setupValue)),
          worker([this](std::stop_token stop) { run(stop); }) {}

    void drain(Queue& work, std::size_t limit, bool oneShard = false) {
        if (!queued.load()) return;
        for (std::size_t scanned = 0; scanned < shards.size() && limit; ++scanned) {
            const auto i = drainCursor;
            drainCursor = (drainCursor + 1) % shards.size();
            auto& shard = shards[i];
            std::lock_guard lock(shard.mutex);
            const auto count = std::min(limit, shard.queue.size());
            if (!count) continue;
            if (count == shard.queue.size()) {
                shard.index.clear(); // Keep the hash buckets for subsequent producers.
                work.splice(work.end(), shard.queue);
            } else {
                auto last = shard.queue.begin();
                for (std::size_t n = 0; n < count; ++n, ++last) shard.index.erase(last->first);
                work.splice(work.end(), shard.queue, shard.queue.begin(), last);
            }
            queued.fetch_sub(count);
            limit -= count;
            if (oneShard) break;
        }
    }

    template <class TakeSnapshot>
    bool enqueueSnapshot(std::int64_t sampleEpoch, std::int32_t dimension, std::uint64_t revision,
                         const lod::SubChunkSnapshot& snapshot, TakeSnapshot&& takeSnapshot) {
        if (snapshot.isPlaceholder || sampleEpoch <= 0 || desiredEpoch != sampleEpoch) return false;
        const SectionKey key{sampleEpoch, dimension, {snapshot.chunkX, snapshot.chunkZ}, snapshot.sectionY};
        const auto start = SectionKeyHash{}(key);
        for (std::size_t i = 0; i < shards.size(); ++i) {
            auto& shard = shards[(start + i) % shards.size()];
            std::unique_lock lock(shard.mutex, std::try_to_lock);
            if (!lock) continue;
            if (desiredEpoch != sampleEpoch) return false;
            if (const auto found = shard.index.find(key); found != shard.index.end()) {
                auto& previous = found->second->second;
                if (revision >= previous.revision)
                    previous = {sampleEpoch, dimension, revision, takeSnapshot()};
                return true;
            }
            if (shard.queue.size() >= kQueueCapacity / shards.size()) continue;
            auto index = shard.index.try_emplace(key).first;
            try {
                shard.queue.emplace_back(key, Sample{sampleEpoch, dimension, revision, takeSnapshot()});
            } catch (...) {
                shard.index.erase(index);
                throw;
            }
            index->second = std::prev(shard.queue.end());
            ++queued;
            wake.notify_one();
            return true;
        }
        ++dropped;
        return false;
    }

    void startWorkers(Session& session) {
        session.stream->startMeshWorkers(session.colors, [this] {
            std::lock_guard lock{mutex};
            wake.notify_one();
        });
    }

    void publishSummary(const Session& session, std::optional<CacheState> state = {}) {
        std::lock_guard lock(cacheStatusMutex);
        const auto& summary = session.dimensionSummary;
        cacheEpoch = session.config.worldEpoch;
        cache = {state.value_or(cache.state), summary.fileBytes, summary.leaves, summary.nodes};
    }

    void run(std::stop_token stop) {
        horizon::setCurrentThreadBelowNormal();
        std::unique_ptr<Session> session;
        bool streamReady = false;
        bool preferImport = false;
        do {
            std::optional<WorldSessionConfig> config;
            std::optional<std::pair<std::int64_t, CacheAction>> dimensionWork;
            std::optional<Camera> camera;
            std::optional<std::pair<std::int64_t, LoadedChunks>> loaded;
            Queue work;
            std::optional<std::packaged_task<void()>> cacheWork;
            std::deque<GeneratedColumn> columns;
            std::optional<std::pair<std::int64_t, unsigned>> radius;
            std::optional<StreamBudgetUpdate> streamBudget;
            std::int64_t refreshEpoch{}, uploadEpoch{}, targetEpoch{};
            auto deadline = Clock::now() + (std::exchange(streamReady, false) ? 0ms : 16ms);
            // At capacity, generate dirty columns before pulling more live snapshots.
            const bool atSectionCapacity = session && session->sectionCount >= kSectionCapacity;
            if (session) {
                for (const auto& [_, due] : session->dirty) deadline = std::min(deadline, due);
                if (session->deferredCoarseMaxDue != Clock::time_point{})
                    deadline = std::min({deadline, session->deferredCoarseIdleDue, session->deferredCoarseMaxDue});
            }
            {
                std::unique_lock lock(mutex);
                wake.wait_until(lock, deadline, [&] {
                    return stop.stop_requested() || (!atSectionCapacity && queued.load()) || !generated.empty() || open || nextCamera || nextLoaded || nextRadius || nextStreamBudget || nextRefresh || nextUpload ||
                           maintenance || nextDimensionWork || (session && (session->config.worldEpoch != desiredEpoch ||
                               (session->stream && session->stream->meshResultsReady())));
                });
                config.swap(open);
                cacheWork.swap(maintenance);
                dimensionWork.swap(nextDimensionWork);
                camera.swap(nextCamera);
                loaded.swap(nextLoaded);
                radius.swap(nextRadius);
                streamBudget.swap(nextStreamBudget);
                refreshEpoch = std::exchange(nextRefresh, 0);
                uploadEpoch = std::exchange(nextUpload, 0);
                targetEpoch = desiredEpoch.load();
                const bool fullDrain = stop.stop_requested() || dimensionWork ||
                    (session && session->config.worldEpoch != targetEpoch);
                const bool throttled = atSectionCapacity && !fullDrain;
                // Legacy sessions can retain a full clean cache. Let one shard through so they
                // can replace or evict cached columns. World changes and shutdown bypass this limit.
                if (!throttled || session->dirty.empty())
                    drain(work, fullDrain ? SIZE_MAX : 384, throttled);
                columns.swap(generated);
            }
            try {
                if (session && session->config.worldEpoch != targetEpoch) {
                    for (auto& col : columns)
                        if (col.epoch == session->config.worldEpoch && col.dimension == session->config.dimension)
                            session->rememberGenerated(col);
                    for (auto& [_, sample] : work) {
                        if (sample.snapshot && sample.epoch == session->config.worldEpoch && sample.dimension == session->config.dimension)
                            session->remember(std::move(sample));
                    }
                    session->importThread.request_stop();
                    // Keep snapshots accepted before leaving, then finish writes on this thread.
                    while (!session->dirty.empty()) session->generate(true);
                    session->flushCoarse(true);
                    session.reset();
                    stored = imported = active = loadedCount = scanned = 0;
                    epoch = 0;
                }
                if (cacheWork) (*cacheWork)();
                // An accepted open owns all subsequent snapshots, including a leave
                // between the producer's enqueue and this worker's first wake.
                const bool hasAcceptedSamples = config && (std::ranges::any_of(work, [&](const auto& entry) {
                    return entry.second.epoch == config->worldEpoch;
                }) || std::ranges::any_of(columns, [&](const auto& col) { return col.epoch == config->worldEpoch; }));
                if (config && (config->worldEpoch == targetEpoch || hasAcceptedSamples)) {
                    session = std::make_unique<Session>(std::move(*config),coverage);
                    const auto& pack = session->config.vanillaPackDir;
                    if (!pack.empty()) {
                        const auto& world = session->config.singleplayerWorldDir;
                        auto overlays = world ? lod::activeWorldResourcePacks(*world) : lod::activeGlobalResourcePacks(session->config.clientDataDir);
                        auto behaviors = world ? lod::activeWorldBehaviorPacks(*world) : std::vector<fs::path>{};
                        PackFiles files;
                        indexPackFiles(files,overlays);
                        indexPackFiles(files,behaviors);
                        const bool rebake = pack != loadedPack || overlays != loadedOverlays ||
                            behaviors != loadedBehaviors || files != loadedFiles || loadedTransparentLeaves != session->config.transparentLeaves ||
                            loadedTesseraRevision != session->config.tesseraRevision;
                        if (session->config.log && (!overlays.empty() || !behaviors.empty())) {
                            session->config.log(std::format("resource atlas {} ({} resource layers, {} behavior layers)",
                                rebake ? "rebuild" : "reuse", overlays.size(), behaviors.size()));
                        }
                        if (rebake) {
                            resourceColors = lod::ColorLut{};
                            resourceColors.loadResourcePack(pack, overlays, behaviors, session->config.transparentLeaves,
                                                            session->config.tesseraVisuals);
                            loadedTransparentLeaves = session->config.transparentLeaves;
                            loadedTesseraRevision = session->config.tesseraRevision;
                            loadedPack = pack;
                            loadedOverlays = std::move(overlays);
                            loadedBehaviors = std::move(behaviors);
                            loadedFiles = std::move(files);
                        }
                        session->colors = resourceColors;
                    }
                    session->colors.nativeModels = session->config.nativeModels;
                    if (session->stream) {
                        startWorkers(*session);
                        publishSummary(*session, CacheState::Idle);
                    }
                    epoch = session->config.worldEpoch;
                }
                if (!session) continue;
                const auto& cfg = session->config;
                for (auto& col : columns)
                    if (col.epoch == cfg.worldEpoch && col.dimension == cfg.dimension && col.committed)
                        session->rememberGenerated(col);
                if (camera && camera->epoch == cfg.worldEpoch && camera->dimension == cfg.dimension) {
                    const auto& old = session->camera;
                    if (!old || std::floor(old->x) != std::floor(camera->x) ||
                        (camera->verticalProjectionScale > 3 && std::floor(old->y) != std::floor(camera->y)) ||
                        std::floor(old->z) != std::floor(camera->z) ||
                        old->vanillaRenderDistanceBlocks != camera->vanillaRenderDistanceBlocks ||
                        old->verticalProjectionScale != camera->verticalProjectionScale || old->continuousSurface != camera->continuousSurface ||
                        (camera->verticalProjectionScale > 3 &&
                         (old->forwardX != camera->forwardX || old->forwardZ != camera->forwardZ ||
                          old->forwardY != camera->forwardY || old->aspectRatio != camera->aspectRatio ||
                          old->minY != camera->minY || old->maxY != camera->maxY))) {
                        session->scheduleDirty = session->recompute = true;
                    }
                    session->camera = camera;
                }
                if (loaded && loaded->first == cfg.worldEpoch && session->loaded != loaded->second) {
                    session->loaded = std::move(loaded->second);
                    loadedCount = session->loaded.size();
                    session->scheduleDirty = session->recompute = true;
                }
                for (auto& [_, sample] : work) {
                    if (sample.snapshot && sample.epoch == cfg.worldEpoch && sample.dimension == cfg.dimension) {
                        session->remember(std::move(sample));
                    }
                }
                if (stop.stop_requested() || cfg.worldEpoch != desiredEpoch) continue;
                if (dimensionWork && dimensionWork->first == cfg.worldEpoch && session->nodes) {
                    const bool clear = dimensionWork->second == CacheAction::ClearDimension;
                    auto result = CacheState::Failed;
                    try {
                        // Settle accepted column receipts before the transaction. No old import batch may
                        // recreate a cleared marker or override a newer live sample afterwards.
                        while (!session->dirty.empty()) session->generate(true);
                        session->flushCoarse(true);
                        if (clear) {
                            session->resetSurvey();
                            session->incomingSections.clear(); // producer joined by resetSurvey
                            session->demandRetryAfterFailure.clear();
                        }
                        session->stream->invalidateDimension(clear);
                        if (clear) {
                            session->nodes->clearDimension(cfg.worldHash, cfg.dimension);
                            session->surveyedTiles.clear();
                            session->forceRead.clear();
                            if (cfg.dimensionCleared) cfg.dimensionCleared(cfg.worldEpoch);
                        } else {
                            session->nodes->rebuildCoarseLevels(cfg.worldHash, cfg.dimension);
                        }
                        result = clear ? CacheState::Cleared : CacheState::Rebuilt;
                    } catch (const std::exception& e) {
                        if (error) error(e.what());
                    }
                    startWorkers(*session);
                    session->nextNodeCount = {};
                    session->sampleNodeCount();
                    session->finishingClear = result == CacheState::Cleared && session->stream->awaitingClearRemovals();
                    publishSummary(*session, session->finishingClear ? CacheState::Clearing : result);
                }
                if (streamBudget && streamBudget->epoch == cfg.worldEpoch) {
                    session->config.nodeStreamBudgetBytes = streamBudget->bytes;
                    if (streamBudget->maxNodes) session->config.nodeStreamMaxNodes = *streamBudget->maxNodes;
                    if (session->stream) session->stream->retryDeferred();
                }
                if (radius && radius->first == cfg.worldEpoch && radius->second != cfg.lodRadiusChunks) {
                    const auto oldRadius = cfg.lodRadiusChunks;
                    session->config.lodRadiusChunks = radius->second;
                    if (refreshEpoch != cfg.worldEpoch) {
                        if (radius->second > oldRadius) {
                            if (session->importThread.joinable()) {
                                session->importThread.request_stop();
                                session->importThread.join();
                            }
                            session->scanned.clear();
                            session->sectorIncompleteRetries.clear();
                            session->retryAfter = {};
                            session->demandImport = false;
                            session->scheduleDirty = session->recompute = true;
                        } else {
                            session->scheduleDirty = session->recompute = true;
                        }
                        if (session->stream) session->stream->retryDeferred();
                    }
                }
                if (refreshEpoch == cfg.worldEpoch) session->refreshNearby();
                if (uploadEpoch == cfg.worldEpoch) {
                    if (session->stream) session->stream->reset();
                    session->refresh.insert(session->active.begin(),session->active.end());
                    session->scheduleDirty = true;
                }
                const auto before = session->available.size();
                if (session->stream) {
                    const bool currentCamera = session->camera && desiredEpoch == cfg.worldEpoch;
                    if (currentCamera) streamReady = session->stream->publish(*session->camera, session->colors);
                    bool importing;
                    {
                        std::lock_guard lock(session->importMutex);
                        importing = !session->incomingSections.empty();
                    }
                    const bool live = session->liveDue();
                    // Reserve one storage batch after giving prepared GPU pages a delivery turn.
                    // A live receipt and a queued importer alternate when both are ready.
                    if (session->coarseDue()) {
                        streamReady = session->flushCoarse() || streamReady;
                    } else if (live && (!importing || !preferImport)) {
                        streamReady = session->generate() || streamReady;
                        preferImport = importing;
                    } else if (importing) {
                        session->mergeImport();
                        preferImport = false;
                    }
                    {
                        std::lock_guard lock(session->importMutex);
                        streamReady |= session->liveDue() || !session->incomingSections.empty();
                    }
                    if (currentCamera && !session->startDemandImport(importSetup)) session->startImport(error, importSetup);
                    const bool sampled = session->sampleNodeCount();
                    if (session->finishingClear && !session->stream->awaitingClearRemovals()) {
                        session->finishingClear = false;
                        publishSummary(*session, CacheState::Cleared);
                    } else if (sampled) publishSummary(*session);
                    stored=session->nodeCount;
                    imported=session->imported;
                    active=session->stream->active();
                    scanned=session->scanned.size();
                    continue;
                }
                session->startImport(error, importSetup);
                session->generate();
                session->mergeImport();
                if (!session->skyIndexReady && cfg.dimension == 0) {
                    constexpr unsigned batch = 16;
                    const auto checked = session->db->backfillGeneratedSky(cfg.worldHash,batch);
                    auto& coverage = session->generatedCoverage;
                    std::lock_guard lock(coverage.mutex);
                    if (coverage.epoch == cfg.worldEpoch) {
                        for (const auto& [key,mask] : checked)
                            if (mask) coverage.masks[key] |= mask;
                    }
                    session->skyIndexReady = checked.size() < batch;
                }
                if (!session->detailIndexReady) {
                    const unsigned batch = work.empty() && columns.empty() && session->refresh.empty() ? 32 : 4;
                    const auto indexed = session->db->backfillSurfaceDetails(cfg.worldHash,cfg.dimension,batch,&session->colors);
                    for (const auto& [key,present,beacon,needsShapeImport,bamboo] : indexed) {
                        session->updateDetailAncestors(key,present);
                        session->updateOverlayAncestors(key,beacon || bamboo);
                        if (needsShapeImport) {
                            session->legacyBiomes.insert(key);
                            session->resurveyAfterIndex = true;
                        }
                    }
                    session->detailIndexReady = indexed.size() < batch;
                    if (session->detailIndexReady && session->resurveyAfterIndex) session->resetSurvey();
                }
                session->recompute |= before != session->available.size();
                stored = session->available.size();
                imported = session->imported;
                scanned = session->scanned.size();
                session->publish(output, desiredEpoch);
                active = session->active.size();
            } catch (const std::exception& e) {
                const auto faultEpoch = session ? session->config.worldEpoch : targetEpoch;
                auto expected = faultEpoch;
                if (desiredEpoch.compare_exchange_strong(expected,0)) failedEpoch = faultEpoch;
                if (error) error(e.what());
                session.reset();
                stored = imported = active = loadedCount = scanned = 0;
                epoch = 0;
            }
        } while (!stop.stop_requested() || queued.load() != 0);
        if (session) {
            session->importThread.request_stop();
            try {
                Queue remaining;
                std::deque<GeneratedColumn> remainingColumns;
                {
                    std::lock_guard lock(mutex);
                    remainingColumns.swap(generated);
                }
                for (auto& column : remainingColumns)
                    if (column.epoch == session->config.worldEpoch && column.dimension == session->config.dimension)
                        session->rememberGenerated(column);
                drain(remaining, SIZE_MAX);
                for (auto& [_, sample] : remaining) {
                    if (sample.epoch == session->config.worldEpoch && sample.dimension == session->config.dimension)
                        session->remember(std::move(sample));
                }
                while (!session->dirty.empty()) session->generate(true);
                session->flushCoarse(true);
            } catch (const std::exception& e) {
                if (error) error(e.what());
            }
        }
    }

    fs::path loadedPack;
    bool loadedTransparentLeaves{true};
    std::uint64_t loadedTesseraRevision{};
    std::vector<fs::path> loadedOverlays, loadedBehaviors;
    PackFiles loadedFiles;
    lod::ColorLut resourceColors;
    TileOutputCallback output;
    ErrorCallback error;
    ImportThreadSetup importSetup;
    std::mutex mutex;
    std::condition_variable wake;
    std::array<Shard, 32> shards;
    std::size_t drainCursor{};
    std::deque<GeneratedColumn> generated;
    std::optional<WorldSessionConfig> open;
    std::optional<std::packaged_task<void()>> maintenance;
    std::optional<std::pair<std::int64_t, CacheAction>> nextDimensionWork;
    std::mutex cacheStatusMutex; // only protects this small published snapshot
    CacheStatus cache;
    std::int64_t cacheEpoch{};
    fs::path desiredPath;
    std::atomic<std::int64_t> reopenEpoch{};
    std::optional<Camera> nextCamera, lastCamera;
    std::optional<std::pair<std::int64_t, unsigned>> nextRadius;
    struct StreamBudgetUpdate {
        std::int64_t epoch{};
        std::size_t bytes{};
        std::optional<std::size_t> maxNodes;
    };
    std::optional<StreamBudgetUpdate> nextStreamBudget;
    std::int64_t nextRefresh{};
    std::int64_t nextUpload{};
    std::optional<std::pair<std::int64_t, LoadedChunks>> nextLoaded;
    std::atomic<std::int64_t> desiredEpoch{}, epoch{}, failedEpoch{};
    std::atomic<std::uint64_t> stored{}, imported{}, dropped{};
    std::atomic<std::size_t> queued{}, active{}, loadedCount{}, scanned{};
    GenerationCoverage coverage;
    std::jthread worker;
};

LodEngine::LodEngine(TileOutputCallback output, ErrorCallback error, ImportThreadSetup setup)
    : impl_(std::make_unique<Impl>(std::move(output), std::move(error), std::move(setup))) {}

LodEngine::~LodEngine() {
    impl_->worker.request_stop();
    impl_->wake.notify_one();
}

bool LodEngine::openWorld(const WorldSessionConfig& config) {
    if (config.worldEpoch <= 0 || config.dbPath.empty()) return false;
    if (config.dbPath != ":memory:" && (config.dbPath.extension() == ".mdb") != bool(config.nodeOutput || config.hasMeshOutput())) return false;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || (impl_->open && impl_->open->worldEpoch != config.worldEpoch)) return false;
    impl_->open = config;
    impl_->desiredPath = config.dbPath;
    impl_->reopenEpoch = 0;
    impl_->open->lodRadiusChunks = std::clamp(config.lodRadiusChunks, 16U, 4096U);
    impl_->lastCamera.reset();
    impl_->desiredEpoch = config.worldEpoch;
    impl_->failedEpoch = 0;
    impl_->wake.notify_one();
    return true;
}

fs::path LodEngine::currentCache() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->desiredEpoch ? impl_->desiredPath : fs::path{};
}

std::int64_t LodEngine::cacheReopenEpoch() const noexcept { return impl_->reopenEpoch.load(); }

std::future<void> LodEngine::manageCache(fs::path target, bool reuse, std::function<void()> operation) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->maintenance) throw std::runtime_error("Cache operation already queued");
    if (const auto epoch = impl_->desiredEpoch.load(); epoch && target == impl_->desiredPath) {
        if (!reuse) throw std::runtime_error("Leave the current world before deleting its cache");
        impl_->desiredEpoch = 0;
        impl_->reopenEpoch = epoch;
    }
    auto& task = impl_->maintenance.emplace(std::move(operation));
    auto result = task.get_future();
    impl_->wake.notify_one();
    return result;
}

CacheStatus LodEngine::cacheStatus(std::int64_t epoch) const {
    std::lock_guard lock(impl_->cacheStatusMutex);
    return epoch && impl_->desiredEpoch == epoch && impl_->cacheEpoch == epoch ? impl_->cache : CacheStatus{};
}

bool LodEngine::requestCacheMaintenance(std::int64_t epoch, CacheAction action) {
    std::unique_lock queue(impl_->mutex, std::try_to_lock);
    if (!queue || !epoch || impl_->desiredEpoch != epoch || impl_->nextDimensionWork || impl_->maintenance) return false;
    std::lock_guard status(impl_->cacheStatusMutex);
    if (impl_->cacheEpoch != epoch || impl_->cache.busy() || !impl_->generated.empty()) return false;
    impl_->cache.state = action == CacheAction::ClearDimension ? CacheState::Clearing : CacheState::Rebuilding;
    impl_->nextDimensionWork.emplace(epoch, action);
    impl_->wake.notify_one();
    return true;
}

void LodEngine::closeWorld() noexcept {
    impl_->desiredEpoch = 0;
    // A producer rechecks desiredEpoch while holding its shard. Once witnessed
    // empty after cancellation, that shard cannot receive a new sample for this open.
    std::unique_lock control(impl_->mutex, std::try_to_lock);
    if (control && impl_->desiredEpoch == 0 && impl_->open && impl_->generated.empty() &&
        std::ranges::all_of(impl_->shards, [](auto& shard) {
            std::unique_lock lock(shard.mutex, std::try_to_lock);
            return lock && shard.queue.empty();
        })) impl_->open.reset();
    impl_->wake.notify_one();
}

bool LodEngine::submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
    lod::SubChunkSnapshot&& snapshot) {
    return impl_->enqueueSnapshot(epoch, dimension, revision, snapshot,
        [&] { return SnapshotPtr(new lod::SubChunkSnapshot(std::move(snapshot))); });
}

bool LodEngine::submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
    std::unique_ptr<lod::SubChunkSnapshot>&& snapshot) {
    return snapshot && impl_->enqueueSnapshot(epoch, dimension, revision, *snapshot,
        [&] { return SnapshotPtr(snapshot.release()); });
}

bool LodEngine::submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
    SnapshotPtr&& snapshot) {
    return snapshot && impl_->enqueueSnapshot(epoch, dimension, revision, *snapshot,
        [&] { return std::move(snapshot); });
}

bool LodEngine::submitGeneratedColumn(std::int64_t epoch, int dim, std::uint64_t revision,
        std::vector<lod::SubChunkSnapshot>& sections, std::shared_ptr<std::atomic_uint> committed, bool estimateSky,
        bool prepareRequestedColumn) {
    if (epoch <= 0 || sections.empty() || !committed) return false;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || epoch != impl_->desiredEpoch || impl_->generated.size() >= 32 || cacheStatus(epoch).busy()) return false;
    impl_->generated.push_back({epoch, dim, revision, std::move(sections), std::move(committed), estimateSky, prepareRequestedColumn});
    impl_->wake.notify_one();
    return true;
}

bool LodEngine::setNodeStreamBudget(std::int64_t epoch, std::size_t bytes,
                                    std::optional<std::size_t> maxNodes) {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || epoch <= 0 || impl_->desiredEpoch != epoch) return false;
    impl_->nextStreamBudget.emplace(Impl::StreamBudgetUpdate{epoch, bytes, maxNodes});
    impl_->wake.notify_one();
    return true;
}

bool LodEngine::setRadius(std::int64_t epoch, unsigned chunks) {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || epoch <= 0 || impl_->desiredEpoch != epoch) return false;
    impl_->nextRadius.emplace(epoch, std::clamp(chunks, 16u, 4096u));
    impl_->wake.notify_one();
    return true;
}

bool LodEngine::wasGenerated(std::int64_t epoch, int dimension, ChunkCoord chunk) const {
    auto& coverage = impl_->coverage;
    std::unique_lock lock(coverage.mutex, std::try_to_lock);
    if (!lock || epoch != coverage.epoch || epoch != impl_->desiredEpoch) return false;
    if (auto store=coverage.nodeStore.lock()) {
        // Keep the session owner alive through this nonblocking lookup. Otherwise
        // the server tick could drop the last reference and run LMDB shutdown.
        try { return store->tryGenerated(coverage.world,dimension,chunk.x,chunk.z).value_or(false); }
        catch (const std::exception&) { return false; }
    }
    const auto key = lod::lod0KeyForChunk(coverage.world,dimension,chunk.x,chunk.z);
    const auto it = coverage.masks.find(key);
    return it != coverage.masks.end() && (it->second & columnBit(chunk));
}

void LodEngine::reuploadVisibleTiles(std::int64_t epoch) {
    std::lock_guard lock(impl_->mutex);
    if (epoch != impl_->desiredEpoch) return;
    impl_->nextUpload = epoch;
    impl_->wake.notify_one();
}

void LodEngine::refreshNearby(std::int64_t epoch, std::optional<unsigned> radius) {
    std::lock_guard lock(impl_->mutex);
    if (epoch <= 0 || impl_->desiredEpoch != epoch) return;
    impl_->nextRefresh = epoch;
    if (radius) impl_->nextRadius.emplace(epoch,std::clamp(*radius,16u,4096u));
    impl_->wake.notify_one();
}

bool LodEngine::updateCamera(Camera camera) {
    if (!std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z) ||
        std::abs(camera.x) >= 1.0e9 || std::abs(camera.y) >= 1.0e9 ||
        std::abs(camera.z) >= 1.0e9 || impl_->desiredEpoch != camera.epoch) return false;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->desiredEpoch != camera.epoch) return false;
    if (impl_->lastCamera) {
        const auto& prev = *impl_->lastCamera;
        if (prev.epoch == camera.epoch && prev.dimension == camera.dimension &&
            std::abs(camera.x-prev.x) < 0.01 && std::abs(camera.y-prev.y) < 0.01 &&
            std::abs(camera.z-prev.z) < 0.01 && prev.forwardX == camera.forwardX &&
            prev.forwardY == camera.forwardY && prev.forwardZ == camera.forwardZ &&
            prev.vanillaRenderDistanceBlocks == camera.vanillaRenderDistanceBlocks &&
            prev.verticalProjectionScale == camera.verticalProjectionScale && prev.aspectRatio == camera.aspectRatio &&
            prev.continuousSurface == camera.continuousSurface && prev.minY == camera.minY && prev.maxY == camera.maxY)
            return true;
    }
    impl_->lastCamera = camera;
    impl_->nextCamera = camera;
    impl_->wake.notify_one();
    return true;
}

bool LodEngine::updateLoadedChunks(std::int64_t epoch, LoadedChunks&& loaded) {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->desiredEpoch != epoch) return false;
    impl_->nextLoaded.emplace(epoch, std::move(loaded));
    impl_->wake.notify_one();
    return true;
}

EngineStats LodEngine::stats() const noexcept {
    return {impl_->epoch, impl_->stored, impl_->imported, impl_->dropped, impl_->queued, impl_->active, impl_->loadedCount, impl_->scanned, impl_->failedEpoch};
}

std::uint64_t hashWorldIdentity(std::string_view levelId, std::uint64_t seed) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned shift = 0; shift < 64; shift += 8) {
        hash = (hash ^ ((seed >> shift) & 0xffU)) * 1099511628211ULL;
    }
    for (const auto byte : levelId) hash = (hash ^ static_cast<unsigned char>(byte)) * 1099511628211ULL;
    return hash;
}

} // namespace horizon::lod_engine
