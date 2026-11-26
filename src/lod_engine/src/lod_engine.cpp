#include "horizon/lod_engine/lod_engine.hpp"

#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_core/ingest.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <list>
#include <format>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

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
    std::unique_ptr<lod::SubChunkSnapshot> snapshot;
};

struct Column {
    std::list<ChunkCoord>::iterator age;
    std::map<std::int16_t, Sample> sections;
};

lod::TileKey parentOf(lod::TileKey key) {
    const auto floorHalf = [](int v) { return v / 2 - (v % 2 < 0 ? 1 : 0); };
    return {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod + 1),
        floorHalf(key.tileX), floorHalf(key.tileZ)};
}

bool containsTile(const lod::TileKey& parent, lod::TileKey child) {
    while (child.lod < parent.lod) child = parentOf(child);
    return parent == child;
}

struct Session {
    explicit Session(WorldSessionConfig configValue) : config(std::move(configValue)) {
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
        db = std::make_unique<TileDatabase>(config.dbPath);
        for (std::uint8_t level = 0; level <= 4; ++level) {
            for (const auto& key : db->keys(config.worldHash, config.dimension, level)) available.insert(key);
        }
        for (const auto& key : db->pendingBiomeBackfill(config.worldHash,config.dimension)) legacyBiomes.insert(key);
        importEligible = config.enableSingleplayerPreImport && config.singleplayerWorldDir &&
            fs::is_regular_file(*config.singleplayerWorldDir / "db" / "CURRENT");
        if (config.log) {
            const auto path = config.singleplayerWorldDir.value_or(fs::path{}).u8string();
            config.log(std::format("singleplayer={} save={} preimport={}", config.singleplayerWorldDir.has_value(),
                std::string(path.begin(),path.end()), importEligible));
        }
    }

    ~Session() {
        if (importThread.joinable()) {
            importThread.request_stop();
            importThread.join();
        }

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

    void flush(std::vector<lod::LodTile> tiles) {
        std::vector<lod::LodTile> pyramid;
        for (std::uint8_t level = 0; level <= 4 && !tiles.empty(); ++level) {
            TileKeys parents;
            std::unordered_map<lod::TileKey, const lod::LodTile*> updated;
            for (const auto& tile : tiles) {
                updated.emplace(tile.key, &tile);
                if (level < 4) parents.insert(parentOf(tile.key));
            }
            std::vector<lod::LodTile> next;
            for (const auto& parent : parents) {
                const auto x = parent.tileX * 2;
                const auto z = parent.tileZ * 2;
                auto children = db->queryRect(config.worldHash, config.dimension, level, x, z, x + 1, z + 1);
                std::array<const lod::LodTile*, 4> refs{};
                for (auto& child : children) {
                    // The cache is shared across sessions. Adopt each sibling into this rebuild.
                    child.worldEpoch = config.worldEpoch;
                    refs[static_cast<std::size_t>(child.key.tileX - x + (child.key.tileZ - z) * 2)] = &child;
                }
                std::uint64_t revision{};
                for (int dz = 0; dz < 2; ++dz) {
                    for (int dx = 0; dx < 2; ++dx) {
                        auto& child = refs[static_cast<std::size_t>(dz * 2 + dx)];
                        const auto found = updated.find({parent.worldHash, parent.dimension, level, x + dx, z + dz});
                        if (found != updated.end()) child = found->second;
                        if (child) revision = std::max(revision, child->revision);
                    }
                }
                next.push_back(lod::downsampleTile(parent, refs, config.worldEpoch, revision,
                    {.maxSpansPerColumn = 8}));
            }
            std::move(tiles.begin(), tiles.end(), std::back_inserter(pyramid));
            tiles = std::move(next);
        }
        db->putBatch(pyramid);
        for (const auto& tile : pyramid) {
            available.insert(tile.key);
            refresh.insert(tile.key);
        }
        scheduleDirty = true;
    }

    void generate(bool force = false) {
        const auto now = Clock::now();
        std::vector<lod::LodTile> tiles;
        for (auto it = dirty.begin(); it != dirty.end() && tiles.size() < 32;) {
            if (!force && it->second > now && sectionCount <= kSectionCapacity) {
                ++it;
                continue;
            }
            const auto key = it->first;
            std::vector<lod::SubChunkSnapshot> snapshots;
            std::uint64_t revision{};
            for (int z = 0; z < 2; ++z) {
                for (int x = 0; x < 2; ++x) {
                    const auto chunk = columns.find({key.tileX * 2 + x, key.tileZ * 2 + z});
                    if (chunk == columns.end()) continue;
                    for (const auto& [_, sample] : chunk->second.sections) {
                        snapshots.push_back(*sample.snapshot);
                        revision = std::max(revision, sample.revision);
                    }
                }
            }
            auto previous = db->getTile(key);
            if (previous) revision = std::max(revision, previous->revision + 1);
            tiles.push_back(lod::ingestTile(key, snapshots, config.worldEpoch, revision, colors,
                config.sectionRange, previous ? &*previous : nullptr));
            it = dirty.erase(it);
        }
        if (!tiles.empty()) flush(std::move(tiles));
        trimColumns();
    }

    void startImport(const LodEngine::ErrorCallback& error, const LodEngine::ImportThreadSetup& setup) {
        if (!importEligible || !camera) return;
        // Even cell widths keep every LOD0 tile wholly inside one survey cell.
        const int stride = static_cast<int>(config.lodRadiusChunks / 2) & ~1;
        const int reach = (static_cast<int>(config.lodRadiusChunks) + stride - 1) / stride;
        const ChunkCoord sector{static_cast<int>(std::floor(camera->x / (16 * stride))),
                                static_cast<int>(std::floor(camera->z / (16 * stride)))};
        if (importThread.joinable()) {
            if (!importFinished.load()) {
                if (std::abs(sector.x - importSector.x) > 1 || std::abs(sector.z - importSector.z) > 1)
                    importThread.request_stop();
                return;
            }
            importThread.join();
            if (importSuccess) {
                scanned.insert(importSector);
                for (int z = -reach; z <= reach; ++z)
                    for (int x = -reach; x <= reach; ++x)
                        surveyed.insert({importSector.x + x, importSector.z + z});
            } else if (sector == importSector)
                retryAfter = Clock::now() + 2s;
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
        auto known = available;
        for (const auto& key : legacyBiomes) known.erase(key);
        options.skipTile = [known = std::move(known), cells = std::move(unscanned), stride](const lod::TileKey& key) {
            const auto cell = [stride](int tile) {
                const auto width = stride / 2;
                return tile / width - (tile % width < 0);
            };
            return !cells.contains({cell(key.tileX), cell(key.tileZ)}) || known.contains(key);
        };
        options.streamTile = [this](lod::LodTile&& tile, std::stop_token stop) {
            std::unique_lock lock(importMutex);
            if (importSpace.wait(lock, stop, [&] { return incoming.size() < 64; })) incoming.push_back(std::move(tile));
        };
        if (config.log)
            config.log(std::format("scan sector=({},{}) center=({},{}) radiusChunks={}", sector.x, sector.z,
                                   options.centerChunkX, options.centerChunkZ, options.maxRadiusChunks));
        importThread = std::jthread([this, options = std::move(options), error, setup](std::stop_token stop) {
            if (setup) setup();
            for (unsigned attempt = 0; attempt < 3 && !stop.stop_requested(); ++attempt) {
                try {
                    const auto started = Clock::now();
                    const auto result = leveldb_importer::importBedrockWorld(options, stop);
                    if (config.log)
                        config.log(std::format(
                            "scan {} decoded={} failed={} elapsedMs={}",
                            stop.stop_requested() ? "cancelled" : "finished", result.decodedSubChunks,
                            result.failedSubChunks,
                            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()));
                    importSuccess = !stop.stop_requested();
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
        std::vector<lod::LodTile> staged, batch;
        std::vector<lod::TileKey> migrated;
        {
            std::lock_guard lock(importMutex);
            while (!incoming.empty() && staged.size() < 24) {
                staged.push_back(std::move(incoming.front()));
                incoming.pop_front();
            }
        }
        importSpace.notify_one();
        for (auto& tile : staged) {
            if (legacyBiomes.contains(tile.key)) {
                auto previous = db->getTile(tile.key);
                if (!previous) continue;
                // Preserve live geometry and any already sampled biome. Old spans
                // that cross vertically changing biomes pick the exposed top's tint.
                bool changed = false;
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
                if (changed) {
                    ++previous->revision;
                    previous->worldEpoch = config.worldEpoch;
                    batch.push_back(std::move(*previous));
                }
                migrated.push_back(tile.key);
            } else if (!available.contains(tile.key) && !dirty.contains(tile.key)) {
                tile.worldEpoch = config.worldEpoch;
                batch.push_back(std::move(tile));
                ++imported;
            }
        }
        if (!batch.empty()) flush(std::move(batch));
        db->finishBiomeBackfill(migrated);
        for (const auto& key : migrated) legacyBiomes.erase(key);
    }

    void publish(const LodEngine::TileOutputCallback& output, const std::atomic<std::int64_t>& desiredEpoch) {
        if (!camera || !scheduleDirty) return;
        if (recompute) {
            ordered = scheduler.select(*camera, config.worldHash, config.lodRadiusChunks,
                config.maxActiveGpuTiles, loaded, available);
            wanted = TileKeys(ordered.begin(), ordered.end());
        }
        recompute = false;
        auto send = [&](const std::vector<lod::TileKey>& remove, const std::vector<lod::TileKey>& upload) {
            if (desiredEpoch != config.worldEpoch) return false;
            std::vector<lod::TileUpdate> changes;
            changes.reserve(remove.size() + upload.size());
            for (const auto& key : remove) changes.push_back({key, std::nullopt});
            for (const auto& key : upload) {
                if (const auto tile = db->getTile(key)) changes.push_back({key, lod::buildTileMesh(*tile, colors)});
                else return false;
            }
            if (!output(config.worldEpoch, std::move(changes))) return false;
            for (const auto& key : remove) active.erase(key);
            for (const auto& key : upload) {
                active.insert(key);
                refresh.erase(key);
            }
            return true;
        };

        std::vector<lod::TileKey> outOfRange;
        for (const auto& key : active) {
            if (wanted.contains(key)) continue;
            const bool replaced = std::ranges::any_of(ordered, [&](const auto& target) {
                return containsTile(key, target) || containsTile(target, key);
            });
            if (!replaced) outOfRange.push_back(key);
            if (outOfRange.size() == 128) break;
        }
        if (!outOfRange.empty() && !send(outOfRange, {})) return;

        unsigned uploaded{};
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
        scheduleDirty = false;
    }

    WorldSessionConfig config;
    std::unique_ptr<TileDatabase> db;
    TileKeys legacyBiomes;
    TileKeys available, active, wanted, refresh;
    std::vector<lod::TileKey> ordered;
    std::list<ChunkCoord> age;
    std::unordered_map<ChunkCoord, Column, ChunkCoordHash> columns;
    std::unordered_map<lod::TileKey, Clock::time_point> dirty;
    std::size_t sectionCount{};
    std::optional<Camera> camera;
    LoadedChunks loaded;
    LodScheduler scheduler;
    lod::ColorLut colors;
    LoadedChunks scanned, surveyed;
    ChunkCoord importSector;
    Clock::time_point retryAfter{};
    std::mutex importMutex;
    std::condition_variable_any importSpace;
    std::deque<lod::LodTile> incoming;
    std::atomic_bool importFinished{};
    bool importSuccess{};
    std::jthread importThread;
    bool importEligible{}, scheduleDirty{true}, recompute{true};
    std::uint64_t imported{};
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

    void drain(Queue& work) {
        for (auto& shard : shards) {
            decltype(shard.index) retired;
            std::lock_guard lock(shard.mutex);
            queued.fetch_sub(shard.queue.size());
            retired.swap(shard.index);
            work.splice(work.end(), shard.queue);
        }
    }

    void run(std::stop_token stop) {
        std::unique_ptr<Session> session;
        do {
            std::optional<WorldSessionConfig> config;
            std::optional<Camera> camera;
            std::optional<std::pair<std::int64_t, LoadedChunks>> loaded;
            Queue work;
            std::int64_t targetEpoch{};
            auto deadline = Clock::now() + 16ms;
            if (session) for (const auto& [_, due] : session->dirty) deadline = std::min(deadline, due);
            {
                std::unique_lock lock(mutex);
                wake.wait_until(lock, deadline, [&] {
                    return stop.stop_requested() || queued.load() || open || nextCamera || nextLoaded ||
                           (session && session->config.worldEpoch != desiredEpoch);
                });
                config.swap(open);
                camera.swap(nextCamera);
                loaded.swap(nextLoaded);
                targetEpoch = desiredEpoch.load();
                drain(work);
            }
            try {
                if (session && session->config.worldEpoch != targetEpoch) {
                    for (auto& [_, sample] : work) {
                        if (sample.snapshot && sample.epoch == session->config.worldEpoch && sample.dimension == session->config.dimension)
                            session->remember(std::move(sample));
                    }
                    session->importThread.request_stop();
                    // Keep snapshots accepted before leaving, then finish writes on this thread.
                    while (!session->dirty.empty()) session->generate(true);
                    session.reset();
                    stored = imported = active = loadedCount = scanned = 0;
                    epoch = 0;
                }
                // An accepted open owns all subsequent snapshots, including a leave
                // between the producer's enqueue and this worker's first wake.
                if (config) {
                    session = std::make_unique<Session>(std::move(*config));
                    const auto& pack = session->config.vanillaPackDir;
                    if (!pack.empty()) {
                        if (pack != loadedPack) {
                            resourceColors = lod::ColorLut{};
                            resourceColors.loadResourcePack(pack);
                            loadedPack = pack;
                        }
                        session->colors = resourceColors;
                    }
                    epoch = session->config.worldEpoch;
                }
                if (!session) continue;
                const auto& cfg = session->config;
                if (camera && camera->epoch == cfg.worldEpoch && camera->dimension == cfg.dimension) {
                    const auto& old = session->camera;
                    if (!old || std::floor(old->x) != std::floor(camera->x) ||
                        std::floor(old->z) != std::floor(camera->z) ||
                        old->vanillaRenderDistanceBlocks != camera->vanillaRenderDistanceBlocks) {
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
                const auto before = session->available.size();
                session->startImport(error, importSetup);
                session->generate();
                session->mergeImport();
                session->recompute |= before != session->available.size();
                stored = session->available.size();
                imported = session->imported;
                scanned = session->scanned.size();
                session->publish(output, desiredEpoch);
                active = session->active.size();
            } catch (const std::exception& e) {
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
                drain(remaining);
                for (auto& [_, sample] : remaining) {
                    if (sample.epoch == session->config.worldEpoch && sample.dimension == session->config.dimension)
                        session->remember(std::move(sample));
                }
                while (!session->dirty.empty()) session->generate(true);
            } catch (const std::exception& e) {
                if (error) error(e.what());
            }
        }
    }

    fs::path loadedPack;
    lod::ColorLut resourceColors;
    TileOutputCallback output;
    ErrorCallback error;
    ImportThreadSetup importSetup;
    std::mutex mutex;
    std::condition_variable wake;
    std::array<Shard, 32> shards;
    std::optional<WorldSessionConfig> open;
    std::optional<Camera> nextCamera;
    std::optional<std::pair<std::int64_t, LoadedChunks>> nextLoaded;
    std::atomic<std::int64_t> desiredEpoch{}, epoch{};
    std::atomic<std::uint64_t> stored{}, imported{}, dropped{};
    std::atomic<std::size_t> queued{}, active{}, loadedCount{}, scanned{};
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
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || (impl_->open && impl_->open->worldEpoch != config.worldEpoch)) return false;
    impl_->open = config;
    impl_->open->lodRadiusChunks = std::clamp(config.lodRadiusChunks, 16U, 256U);
    impl_->desiredEpoch = config.worldEpoch;
    impl_->wake.notify_one();
    return true;
}

void LodEngine::closeWorld() noexcept {
    impl_->desiredEpoch = 0;
    impl_->wake.notify_one();
}

bool LodEngine::submitSubChunk(std::int64_t epoch, std::int32_t dimension, std::uint64_t revision,
    lod::SubChunkSnapshot&& snapshot) {
    if (snapshot.isPlaceholder || epoch <= 0 || impl_->desiredEpoch != epoch) return false;
    const SectionKey key{epoch, dimension, {snapshot.chunkX, snapshot.chunkZ}, snapshot.sectionY};
    const auto start = SectionKeyHash{}(key);
    for (std::size_t i = 0; i < impl_->shards.size(); ++i) {
        auto& shard = impl_->shards[(start + i) % impl_->shards.size()];
        std::unique_lock lock(shard.mutex, std::try_to_lock);
        if (!lock) continue;
        if (impl_->desiredEpoch != epoch) return false;
        if (const auto found = shard.index.find(key); found != shard.index.end()) {
            auto& previous = found->second->second;
            if (revision >= previous.revision)
                previous = {epoch, dimension, revision, std::make_unique<lod::SubChunkSnapshot>(std::move(snapshot))};
            return true;
        }
        if (shard.queue.size() >= kQueueCapacity / impl_->shards.size()) continue;
        shard.queue.emplace_back(key, Sample{epoch, dimension, revision,
            std::make_unique<lod::SubChunkSnapshot>(std::move(snapshot))});
        shard.index.emplace(key, std::prev(shard.queue.end()));
        ++impl_->queued;
        impl_->wake.notify_one();
        return true;
    }
    ++impl_->dropped;
    return false;
}

bool LodEngine::updateCamera(Camera camera) {
    if (!std::isfinite(camera.x) || !std::isfinite(camera.z) || std::abs(camera.x) >= 1.0e9 ||
        std::abs(camera.z) >= 1.0e9 || impl_->desiredEpoch != camera.epoch) return false;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->desiredEpoch != camera.epoch) return false;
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
    return {impl_->epoch, impl_->stored, impl_->imported, impl_->dropped, impl_->queued, impl_->active, impl_->loadedCount, impl_->scanned};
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
