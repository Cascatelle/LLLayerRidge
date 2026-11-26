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

constexpr std::size_t kQueueCapacity = 1024;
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
        importEligible = available.empty() && config.enableSingleplayerPreImport && config.singleplayerWorldDir &&
            fs::is_regular_file(*config.singleplayerWorldDir / "db" / "CURRENT");
    }

    ~Session() {
        if (importThread.joinable()) {
            importThread.request_stop();
            importThread.join();
        }
        stagingDb.reset();
        if (stagingDir.empty()) return;
        std::error_code error;
        for (const auto* name : {"tiles.sqlite", "tiles.sqlite-shm", "tiles.sqlite-wal", "tiles.sqlite-journal"}) {
            fs::remove(stagingDir / name, error);
        }
        fs::remove(stagingDir, error);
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
                for (const auto& child : children) {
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
        for (auto it = dirty.begin(); it != dirty.end() && tiles.size() < 8;) {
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
        importEligible = false;
        std::random_device random;
        const auto directory = config.dbPath.parent_path() / (".horizon-live-" + std::to_string(random()));
        if (!fs::create_directory(directory)) throw std::runtime_error("Could not create live import staging directory");
        stagingDir = directory;
        leveldb_importer::ImportOptions options{
            *config.singleplayerWorldDir, stagingDir / "tiles.sqlite", config.dimension,
            static_cast<int>(std::floor(camera->x / 16.0)), static_cast<int>(std::floor(camera->z / 16.0)),
            config.lodRadiusChunks, 0, config.worldHash};
        importThread = std::jthread([this, options = std::move(options), error, setup](std::stop_token stop) {
            if (setup) setup();
            for (unsigned attempt = 0; attempt < 3 && !stop.stop_requested(); ++attempt) {
                try {
                    const auto result = leveldb_importer::importBedrockWorld(options, stop);
                    importReady.store(!stop.stop_requested() && result.generated.tileCount != 0);
                    return;
                } catch (const std::exception& e) {
                    if (attempt == 2 && !stop.stop_requested() && error) error(e.what());
                }
                // An active save can rotate a MANIFEST or WAL underneath the read-only scanner.
                std::condition_variable_any timer;
                std::mutex mutex;
                std::unique_lock lock(mutex);
                timer.wait_for(lock, stop, 500ms, [] { return false; });
            }
        });
    }

    void mergeImport() {
        if (importReady.exchange(false)) {
            stagingDb = std::make_unique<TileDatabase>(stagingDir / "tiles.sqlite", lod_storage::DatabaseMode::ReadOnly);
            stagedKeys = stagingDb->keys(config.worldHash, config.dimension, 0);
        }
        std::vector<lod::LodTile> batch;
        for (int i = 0; i < 8 && !stagedKeys.empty(); ++i) {
            const auto key = stagedKeys.back();
            stagedKeys.pop_back();
            if (available.contains(key) || dirty.contains(key)) continue;
            if (auto tile = stagingDb->getTile(key)) {
                tile->worldEpoch = config.worldEpoch;
                batch.push_back(std::move(*tile));
            }
        }
        if (!batch.empty()) {
            imported += batch.size();
            flush(std::move(batch));
        }
        if (stagedKeys.empty()) stagingDb.reset();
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
            if (uploaded >= 12) return;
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
                std::vector<lod::TileKey> children;
                for (const auto& target : ordered) {
                    if (!containsTile(*previousParent, target)) continue;
                    auto child = target;
                    while (child.lod + 1 < previousParent->lod) child = parentOf(child);
                    if (std::ranges::find(children, child) == children.end()) children.push_back(child);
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
    std::unique_ptr<TileDatabase> db, stagingDb;
    TileKeys available, active, wanted, refresh;
    std::vector<lod::TileKey> ordered, stagedKeys;
    std::list<ChunkCoord> age;
    std::unordered_map<ChunkCoord, Column, ChunkCoordHash> columns;
    std::unordered_map<lod::TileKey, Clock::time_point> dirty;
    std::size_t sectionCount{};
    std::optional<Camera> camera;
    LoadedChunks loaded;
    LodScheduler scheduler;
    lod::ColorLut colors;
    fs::path stagingDir;
    std::atomic_bool importReady{};
    std::jthread importThread;
    bool importEligible{}, scheduleDirty{true}, recompute{true};
    std::uint64_t imported{};
};

} // namespace

struct LodEngine::Impl {
    using Queue = std::list<std::pair<SectionKey, Sample>>;

    Impl(TileOutputCallback outputValue, ErrorCallback errorValue, ImportThreadSetup setupValue)
        : output(std::move(outputValue)), error(std::move(errorValue)), importSetup(std::move(setupValue)),
          worker([this](std::stop_token stop) { run(stop); }) {}

    void run(std::stop_token stop) {
        std::unique_ptr<Session> session;
        while (!stop.stop_requested()) {
            std::optional<WorldSessionConfig> config;
            std::optional<Camera> camera;
            std::optional<std::pair<std::int64_t, LoadedChunks>> loaded;
            Queue work;
            {
                std::unique_lock lock(mutex);
                wake.wait_for(lock, 20ms);
                config.swap(open);
                camera.swap(nextCamera);
                loaded.swap(nextLoaded);
                for (int i = 0; i < 96 && !queue.empty(); ++i) {
                    pending.erase(queue.front().first);
                    work.splice(work.end(), queue, queue.begin());
                }
                queued = queue.size();
            }
            try {
                if (session && session->config.worldEpoch != desiredEpoch) {
                    session->importThread.request_stop();
                    // Keep snapshots accepted before leaving, then finish writes on this thread.
                    while (!session->dirty.empty() && !stop.stop_requested()) session->generate(true);
                    session.reset();
                    stored = imported = active = loadedCount = 0;
                    epoch = 0;
                }
                if (config && config->worldEpoch == desiredEpoch) {
                    session = std::make_unique<Session>(std::move(*config));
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
                    if (sample.epoch == cfg.worldEpoch && sample.dimension == cfg.dimension) {
                        session->remember(std::move(sample));
                    }
                }
                const auto before = session->available.size();
                session->startImport(error, importSetup);
                session->generate();
                session->mergeImport();
                session->recompute |= before != session->available.size();
                stored = session->available.size();
                imported = session->imported;
                session->publish(output, desiredEpoch);
                active = session->active.size();
            } catch (const std::exception& e) {
                if (error) error(e.what());
                session.reset();
                stored = imported = active = loadedCount = 0;
                epoch = 0;
            }
        }
        if (session) {
            session->importThread.request_stop();
            try {
                while (!session->dirty.empty()) session->generate(true);
            } catch (const std::exception& e) {
                if (error) error(e.what());
            }
        }
    }

    TileOutputCallback output;
    ErrorCallback error;
    ImportThreadSetup importSetup;
    std::mutex mutex;
    std::condition_variable wake;
    Queue queue;
    std::unordered_map<SectionKey, Queue::iterator, SectionKeyHash> pending;
    std::optional<WorldSessionConfig> open;
    std::optional<Camera> nextCamera;
    std::optional<std::pair<std::int64_t, LoadedChunks>> nextLoaded;
    std::atomic<std::int64_t> desiredEpoch{}, epoch{};
    std::atomic<std::uint64_t> stored{}, imported{}, dropped{};
    std::atomic<std::size_t> queued{}, active{}, loadedCount{};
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
    if (!lock) return false;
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
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock) {
        ++impl_->dropped;
        return false;
    }
    if (impl_->desiredEpoch != epoch) return false;
    const SectionKey key{epoch, dimension, {snapshot.chunkX, snapshot.chunkZ}, snapshot.sectionY};
    if (const auto found = impl_->pending.find(key); found != impl_->pending.end()) {
        auto& sample = found->second->second;
        if (sample.epoch == epoch && sample.dimension == dimension && sample.revision > revision) return true;
        sample = {epoch, dimension, revision, std::make_unique<lod::SubChunkSnapshot>(std::move(snapshot))};
        impl_->queue.splice(impl_->queue.end(), impl_->queue, found->second);
    } else {
        if (impl_->queue.size() == kQueueCapacity) {
            impl_->pending.erase(impl_->queue.front().first);
            impl_->queue.pop_front();
            ++impl_->dropped;
        }
        impl_->queue.emplace_back(key, Sample{epoch, dimension, revision,
            std::make_unique<lod::SubChunkSnapshot>(std::move(snapshot))});
        impl_->pending.emplace(key, std::prev(impl_->queue.end()));
    }
    impl_->queued = impl_->queue.size();
    impl_->wake.notify_one();
    return true;
}

bool LodEngine::updateCamera(Camera camera) {
    if (!std::isfinite(camera.x) || !std::isfinite(camera.z) || std::abs(camera.x) >= 1.0e9 ||
        std::abs(camera.z) >= 1.0e9 || impl_->desiredEpoch != camera.epoch) return false;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->desiredEpoch != camera.epoch) return false;
    impl_->nextCamera = camera;
    return true;
}

bool LodEngine::updateLoadedChunks(std::int64_t epoch, LoadedChunks&& loaded) {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->desiredEpoch != epoch) return false;
    impl_->nextLoaded.emplace(epoch, std::move(loaded));
    return true;
}

EngineStats LodEngine::stats() const noexcept {
    return {impl_->epoch, impl_->stored, impl_->imported, impl_->dropped, impl_->queued, impl_->active, impl_->loadedCount};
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
