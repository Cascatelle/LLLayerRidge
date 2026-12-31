#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_engine/voxel_stream.hpp"
#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_storage/tile_database.hpp"
#include "../fixtures/bedrock_world.hpp"
#include "../../src/lod_engine/src/stream_mesh_workers.hpp"
#include <semaphore>
#include "horizon/lod_engine/auto_column_repair.hpp"

#include <sqlite3.h>
#include <lmdb.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace horizon::lod_engine {

struct VoxelStreamTestAccess {
    static void testPrioritizedQueue(const std::filesystem::path& path) {
        using namespace std::chrono_literals;
        using namespace lod::v2;
        using horizon::tests::check;
        WorldSessionConfig config;
        config.dbPath = path;
        config.worldHash = 91;
        config.worldEpoch = 1;
        config.lodRadiusChunks = 32;
        config.meshWorkers = 1;
        config.cacheCoarseMeshes = true;
        config.prefetchCachedChildren = false;
        config.nodeOutput = [](auto&&...) { return true; };
        config.sharedMeshOutput = [](auto&&...) { return true; };
        auto store = lod_storage::NodeStore::openShared(path);
        lod::SubChunkSnapshot section;
        section.chunkX = 128;
        section.materialPalette.emplace_back("minecraft:stone");
        section.mainLayer.fill(1);
        store->ingest(config.worldHash, 0, std::array<const lod::SubChunkSnapshot*, 1>{&section});
        const auto center = parentKey(parentKey(leafKey(config.worldHash, 0, section)));

        const lod::ColorLut colors;
        Camera scoped;
        scoped.epoch = 1;
        scoped.y = 16;
        scoped.forwardX = 1;
        scoped.verticalProjectionScale = 6;
        std::binary_semaphore started(0), resume(0);
        std::atomic_bool parked{};
        VoxelStream stream(store, config);
        stream.publish(scoped, colors);
        struct Resume {
            std::binary_semaphore& gate;
            ~Resume() { gate.release(); }
        } release{resume};
        stream.startMeshWorkers(colors, [&] {
            if (!parked.exchange(true)) {
                started.release();
                resume.acquire();
            }
        });
        auto& workers = *stream.meshWorkers_;
        const auto now = VoxelStream::MeshWorkers::Clock::now();
        const auto before = store->readStats();
        check(workers.submit(center, now) && started.try_acquire_for(5s), "Worker did not produce its cold sidecar miss");
        const auto after = store->readStats();
        check(after.batchReads == before.batchReads + 1 && after.batchLookups == before.batchLookups + 7,
              "A cold disk-cache miss must read the center and six halo keys in one LMDB transaction");

        const auto staged = [&](NodeKey key, bool speculative = false) {
            stream.prioritize(key);
            if (speculative) stream.scopedDescended_.insert(key);
            stream.unranked_.erase(key);
            check(workers.submit(key, now), "Unable to stage queued work behind the parked worker");
        };
        const auto firstJob = [&]() -> std::optional<NodeKey> {
            std::lock_guard lock(workers.mutex_);
            if (workers.jobs_.empty()) return {};
            check(workers.jobs_.size() <= 2, "Posting crossed the two-per-worker cap");
            return workers.jobs_.front().key;
        };
        const NodeKey spy{config.worldHash,0,0,1,0,1};
        staged(spy, true);
        auto east = scoped;
        east.verticalProjectionScale = 1;
        stream.publish(east, colors);
        check(!workers.inFlight.contains(spy) && !stream.hasFlag(spy, VoxelStream::Pending) &&
              !stream.unranked_.contains(spy) && firstJob() != spy,
              "Exiting spyglass requeued a speculative job that was never opened");

        const NodeKey old{config.worldHash,0,0,8,0,0}, incoming{config.worldHash,0,0,-8,0,0};
        staged(old);
        stream.prioritize(incoming);
        auto west = east;
        west.forwardX = -1;
        stream.publish(west, colors);
        check(firstJob() == incoming, "A turn in normal view did not preempt old unstarted FIFO work");

        const NodeKey commit{config.worldHash,0,0,-7,0,0};
        const auto requestedChunk = commit.x * 2;
        const std::array<std::array<int, 2>, 1> requestedColumns{{{requestedChunk, 0}}};
        stream.changed(std::array{commit}, &west, requestedColumns);
        stream.publish(west, colors);
        check(firstJob() == commit, "A committed column did not preempt old unstarted FIFO work");
        std::cout << "PASS queued spyglass cancellation, normal-view turn and committed-demand preemption; cold mesh miss one read transaction\n";
    }

    static void testSavedMissReplay() {
        using namespace lod::v2;
        using horizon::tests::check;
        WorldSessionConfig config;
        VoxelStream stream(nullptr, config);
        std::array<NodeKey, 1024> distant, nearby;
        for (int i = 0; i < 1024; ++i) {
            distant[i] = {0,0,0,10000+i,0,0};
            nearby[i] = {0,0,0,i % 32,0,i / 32};
        }
        Camera camera;
        camera.y = 16;
        stream.restoreSavedSourceMisses(camera, distant);
        const auto now = std::chrono::steady_clock::now();
        stream.restoreSavedSourceMisses(camera, nearby);
        const auto elapsed = std::chrono::steady_clock::now() - now;
        const auto restored = stream.takeSavedSourceMisses(camera);
        check(restored.size() == 1024 && std::ranges::all_of(restored, [](auto key) { return key.x < 32; }),
              "Bounded saved-source heap lost nearer keys or exceeded its capacity");
        const auto ms = std::chrono::duration<double, std::milli>(elapsed).count();
        check(ms < 5, "Restoring 1024 saved misses exceeded the 5 ms budget");
        std::cout << "PASS replayed 1024 saved-source misses into a full queue in " << ms << " ms\n";
    }

    static void testAbsenceOverflow() {
        using lod::v2::NodeKey;
        using horizon::tests::check;
        WorldSessionConfig config;
        config.dbPath = ":memory:";
        config.lodRadiusChunks = 16;
        VoxelStream stream(nullptr, config);
        const NodeKey near{0, 0, 0, 0, 0, 0};
        const NodeKey far{0, 0, 0, 255, 0, 255};
        const auto fill = [&] {
            for (int z = 0; z < 256; ++z)
                for (int x = 0; x < 256; ++x) {
                    const NodeKey key{0, 0, 0, x, 0, z};
                    stream.absent_.insert(key);
                    stream.directLeafRequests_.insert(key);
                }
            stream.absent_.insert({0, 0, 0, 256, 0, 0});
            stream.absenceOverflow_ = true;
        };
        fill();
        stream.mark(far, VoxelStream::Requested);
        stream.trimMisses({});
        check(!stream.absenceOverflow_ && stream.absent_.size() < 49152 &&
                  stream.absent_.contains(near) && !stream.absent_.contains(far),
              "Clearing overflow keeps near misses and removes out-of-radius misses");
        check(stream.directLeafRequests_.contains(near) && !stream.directLeafRequests_.contains(far) &&
                  !stream.hasFlag(far, VoxelStream::Requested), "Distance pruning also bounds direct misses and request flags");
        stream.roots_.insert({0, 0, lod::v2::kMaxNodeLod, 0, 0, 0});
        const std::array changed{near, far};
        stream.changed(changed);
        check(stream.hasFlag(near, VoxelStream::Pending) && !stream.hasFlag(far, VoxelStream::Pending),
              "After overflow recovery only the tracked near miss is requeued on commit");

        config.lodRadiusChunks = 4096;
        fill();
        stream.trimMisses({});
        check(!stream.absenceOverflow_ && stream.absent_.size() < 49152 &&
                  stream.absent_.contains(near) && !stream.absent_.contains(far) &&
                  stream.directLeafRequests_.size() < 49152,
              "In-radius fallback evicts the farthest misses and clears overflow");
        stream.absenceOverflow_ = true;
        stream.reset();
        check(!stream.absenceOverflow_ && stream.absent_.empty() && stream.directLeafRequests_.empty(),
              "Reset clears negative caches and overflow");
        stream.absenceOverflow_ = true;
        stream.invalidateDimension(true);
        check(!stream.absenceOverflow_, "Dimension invalidation clears absence overflow");
    }
};

} // namespace horizon::lod_engine

namespace {

using namespace horizon::lod;
using namespace horizon::lod_engine;
using namespace horizon::lod_storage;
using horizon::tests::check;
using horizon::tests::Scratch;
using horizon::tests::writeWorld;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

constexpr std::uint64_t kWorld = 0xa234567892abcdefULL;

template <class Fn>
void until(Fn&& predicate, const char* message) {
    const auto end = std::chrono::steady_clock::now() + 8s;
    while (!predicate()) {
        check(std::chrono::steady_clock::now() < end, message);
        std::this_thread::sleep_for(5ms);
    }
}

SubChunkSnapshot section(int x, int z, short y, std::string_view name) {
    SubChunkSnapshot snapshot;
    snapshot.chunkX = x;
    snapshot.chunkZ = z;
    snapshot.sectionY = y;
    snapshot.mainLayer.fill(kAirMaterialId);
    snapshot.skyLight.fill(15);
    if (name != "minecraft:air") {
        snapshot.materialPalette.emplace_back(name);
        for (std::size_t row = 0; row < kSectionSize; ++row) {
            for (std::size_t col = 0; col < kSectionSize; ++col) {
                snapshot.mainLayer[SubChunkSnapshot::blockIndex(col, 0, row)] = 1;
            }
        }
    }
    return snapshot;
}

void submit(LodEngine& engine, std::int64_t epoch, std::uint64_t revision, SubChunkSnapshot snapshot) {
    until([&] { return engine.submitSubChunk(epoch, 0, revision, std::move(snapshot)); }, "Snapshot was not accepted");
}

void testNearestRootFirst(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto west = section(-1, 0, 0, "minecraft:stone");
    auto east = section(0, 0, 0, "minecraft:stone");
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 2>{&west, &east});
    std::vector<NodeKey> delivered;
    WorldSessionConfig config;
    config.worldHash = kWorld;
    config.worldEpoch = 1;
    config.dbPath = path;
    config.sectionRange = SectionRange{0, 0};
    config.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
        if (node) delivered.push_back(key);
        return true;
    };
    VoxelStream stream(store, config);
    stream.publish({.epoch = 1, .x = 128, .y = 8, .z = 128}, ColorLut{});
    check(delivered.size() == 2 && delivered.front().x == 0 && delivered.back().x == -1,
          "Nearby coarse coverage should publish before the farther root without moving the camera");
    std::cout << "PASS nearest coarse root publishes before farther cached coverage\n";
}

void testProactiveFinePages(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto nearby = section(-4, 0, 0, "minecraft:stone");
    auto farther = section(16, 0, 0, "minecraft:stone");
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 2>{&nearby, &farther});
    const auto nearLeaf = leafKey(kWorld, 0, nearby);
    const auto farLeaf = leafKey(kWorld, 0, farther);
    for (bool enabled : {false, true}) {
        WorldSessionConfig config;
        config.worldHash = kWorld;
        config.worldEpoch = 1;
        config.lodRadiusChunks = 32;
        config.sectionRange = SectionRange{0, 0};
        config.prefetchCachedChildren = enabled;
        std::set<NodeKey> delivered;
        config.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
            if (node) delivered.insert(key);
            return true;
        };
        VoxelStream stream(store, config);
        const Camera camera{.epoch = 1, .x = 0, .y = 8, .z = 0};
        const ColorLut colors;
        for (unsigned i = 0; i < 64 && stream.publish(camera, colors); ++i) {}
        check(delivered.contains(nearLeaf) == enabled, "Cached nearby leaf must not require a GPU request");
        check(!delivered.contains(farLeaf), "Speculative prefetch must not load distant LOD0 pages");
        check(!stream.hasPendingWork(), "Proactive requests must drain at a stationary camera");
    }
    std::cout << "PASS stationary proactive fine pages without GPU feedback\n";
}

void testGeneratedCommitPreparesNearbyPages(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto near = section(2, 0, 0, "minecraft:stone");
    auto far = section(20, 0, 0, "minecraft:stone");
    WorldSessionConfig config;
    config.worldHash = kWorld;
    config.worldEpoch = 1;
    config.lodRadiusChunks = 32;
    config.sectionRange = SectionRange{0, 0};
    const Camera camera{.epoch = 1, .y = 8};
    const ColorLut colors;
    std::set<NodeKey> delivered;
    config.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
        if (node) delivered.insert(key);
        return true;
    };
    VoxelStream stream(store, config);
    const auto drain = [&] {
        for (unsigned i = 0; i < 64 && stream.publish(camera, colors); ++i) {}
        check(!stream.hasPendingWork(), "Generated stream must drain");
    };
    drain();
    const auto changed = store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 2>{&near, &far});
    stream.changed(changed, &camera);
    drain();
    check(delivered.contains(leafKey(kWorld, 0, near)), "Nearby generated leaf must reach the consumer without GPU feedback");
    check(!delivered.contains(leafKey(kWorld, 0, far)), "Generated commit must not request distant LOD0 indiscriminately");
    auto competing = section(12, 0, 0, "minecraft:stone");
    const auto competingKey = leafKey(kWorld, 0, competing);
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&competing});
    std::vector<NodeKey> order;
    config.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
        if (node) { delivered.insert(key); order.push_back(key); }
        return true;
    };
    config.nodeRequests = [&](auto) { return std::vector<NodeKey>{competingKey}; };
    const std::array<std::array<int, 2>, 1> requested{{{20, 0}}};
    stream.changed(changed, &camera, requested);
    stream.publish(camera, colors);
    config.nodeRequests = {};
    drain();
    const auto farKey = leafKey(kWorld, 0, far);
    check(delivered.contains(farKey) && delivered.contains(competingKey),
          "Explicit and ordinary demand must both reach the consumer");
    check(std::ranges::find(order, farKey) < std::ranges::find(order, competingKey),
          "Committed explicit demand must be dispatched ahead of closer ordinary demand");
    auto lamp = section(24, 0, 0, "minecraft:lantern");
    auto plain = section(28, 0, 0, "minecraft:stone");
    const std::array<const SubChunkSnapshot*, 2> saved{&lamp, &plain};
    stream.changed(store->ingest(kWorld, 0, saved, {}, {}, true));
    stream.prepareSavedLights(saved, camera, colors);
    drain();
    check(delivered.contains(leafKey(kWorld, 0, lamp)) && !delivered.contains(leafKey(kWorld, 0, plain)),
          "A distant saved lantern must request its fine page without a camera move or GPU feedback");
    std::cout << "PASS generated commits prepare nearby detail and explicitly requested distant detail\n";
}

void testCommittedColumnBeforeRootRefresh(const fs::path& path, bool asyncMesh) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto initial = section(0, 0, 0, "minecraft:stone");
    auto remote = section(20, 0, 0, "minecraft:stone");
    const NodeKey root{kWorld, 0, kMaxNodeLod, 0, 0, 0};
    const auto leaf = leafKey(kWorld, 0, remote);
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&initial});
    WorldSessionConfig config;
    config.worldHash = kWorld;
    config.worldEpoch = 1;
    config.lodRadiusChunks = 32;
    config.sectionRange = SectionRange{0, 0};
    const Camera camera{.epoch = 1, .y = 8};
    const ColorLut colors;
    bool refresh = false, sawLeaf = false, sawRefresh = false;
    config.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
        if (!node) return true;
        if (key == leaf) sawLeaf = true;
        if (refresh && key == root) {
            if (!sawLeaf) return false;
            sawRefresh = true;
        }
        return true;
    };
    bool rootBlocked = false;
    if (asyncMesh) {
        config.cacheCoarseMeshes = false;
        config.meshOutput = [&](auto epoch, NodeKey key, const NodeQuadMesh* mesh, auto, const auto& lut) {
            VoxelNode marker{};
            const bool accepted = config.nodeOutput(epoch, key, mesh ? &marker : nullptr, {}, lut);
            rootBlocked |= !accepted && key == root;
            return accepted;
        };
    }
    VoxelStream stream(store, config);
    if (asyncMesh) stream.startMeshWorkers(colors, [] {});
    const auto drain = [&] {
        if (asyncMesh) until([&] {
            stream.publish(camera, colors);
            return !stream.hasPendingWork();
        }, "Asynchronous root and explicit column preparation must drain");
        else for (unsigned i = 0; i < 64 && stream.publish(camera, colors); ++i) {}
    };
    drain();
    check(!stream.hasPendingWork(), "Initial root preparation must drain");
    refresh = true;
    // Let the survey refresh reach the rejected delivery stage before committing the column.
    stream.changed(std::array{root});
    if (asyncMesh) until([&] {
        stream.publish(camera, colors);
        return rootBlocked;
    }, "Root refresh must reach backpressure before column commit");
    const auto changed = store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&remote});
    const std::array<std::array<int, 2>, 1> requested{{{20, 0}}};
    stream.changed(changed, &camera, requested);
    drain();
    check(sawLeaf && sawRefresh && !stream.hasPendingWork(),
          "Committed column must pass a refreshed root without starving its refresh");
    std::cout << "PASS committed column precedes root refresh and both drain\n";
}

void testRetirementBackpressureAllowsMeshPreparation(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto store = NodeStore::openShared(path);
    auto first = section(0, 0, 0, "minecraft:stone");
    auto second = section(1088, 0, 0, "minecraft:stone");
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 2>{&first, &second});
    const NodeKey oldRoot{kWorld, 0, kMaxNodeLod, 0, 0, 0};
    const NodeKey newRoot{kWorld, 0, kMaxNodeLod, 1, 0, 0};
    WorldSessionConfig cfg;
    cfg.worldHash = kWorld;
    cfg.worldEpoch = 1;
    cfg.lodRadiusChunks = 16;
    cfg.sectionRange = SectionRange{0, 0};
    cfg.cacheCoarseMeshes = false;
    cfg.traceLodStreaming = true;
    cfg.watchedLodNode = std::array<std::int32_t, 5>{0, kMaxNodeLod, 1, 0, 0};
    bool blocked = false, attempted = false, prepared = false;
    bool oldDelivered = false, oldRetired = false, newDelivered = false;
    cfg.log = [&](std::string_view line) {
        if (line.starts_with("watched page ") && line.ends_with("stage=build-complete")) prepared = true;
    };
    cfg.meshOutput = [&](auto, NodeKey key, const NodeQuadMesh* mesh, auto, const auto&) {
        if (key == oldRoot && mesh) oldDelivered = true;
        if (key == oldRoot && !mesh) {
            attempted = true;
            if (blocked) return false;
            oldRetired = true;
        }
        if (key == newRoot && mesh) newDelivered = true;
        return true;
    };
    const ColorLut colors;
    VoxelStream stream(store, cfg);
    stream.startMeshWorkers(colors, [] {});
    Camera camera{.epoch = 1, .x = 1024, .y = 8, .z = 1024};
    until([&] { stream.publish(camera, colors); return oldDelivered; }, "Initial root must be resident");
    blocked = true;
    camera.x = 17408;
    until([&] { stream.publish(camera, colors); return attempted && prepared; },
          "Retirement backpressure must not prevent preparing the new root");
    check(!oldRetired && !newDelivered, "Do not bypass the renderer while retirement is blocked");
    blocked = false;
    until([&] { stream.publish(camera, colors); return oldRetired && newDelivered && !stream.hasPendingWork(); },
          "Retirement and prepared delivery must drain after backpressure clears");
    std::cout << "PASS blocked retirement leaves mesh preparation running\n";
}

void testVoxelStream(const fs::path& path) {
    using namespace horizon::lod::v2;
    const NodeKey leaf{kWorld,0,0,1800,-1,0};
    const NodeKey farRoot{kWorld,0,9,3,-1,0};
    WorldSessionConfig cfg;
    cfg.worldHash=kWorld;
    cfg.dbPath=path;
    cfg.worldEpoch=17;
    cfg.lodRadiusChunks=4096;
    std::atomic<unsigned> roots{}, leaves{}, removals{};
    std::atomic_bool wantLeaf{};
    cfg.nodeOutput=[&](auto,NodeKey key,const VoxelNode* node,const auto&,const auto&) {
        if (key==farRoot) {
            if (node) { ++roots; wantLeaf=true; }
            else ++removals;
        }
        if (key==leaf && node) ++leaves;
        return true;
    };
    cfg.nodeRequests=[&](auto) {
        return wantLeaf.exchange(false) ? std::vector{leaf} : std::vector<NodeKey>{};
    };
    for (int pass=0;pass<2;++pass) {
        LodEngine engine([](auto,auto)->bool { throw std::runtime_error("v2 entered legacy tile output"); });
        until([&]{return engine.openWorld(cfg);},"v2 open");
        if (!pass) {
            std::vector<SubChunkSnapshot> data{section(3600,0,-1,"minecraft:stone")};
            auto done=std::make_shared<std::atomic_uint>();
            until([&]{return engine.submitGeneratedColumn(17,0,23,data,done);},"v2 pre-generation enqueue");
            until([&]{return done->load()==1;},"v2 pre-generation commit");
        }
        until([&]{return engine.wasGenerated(17,0,{3600,0});},"v2 receipt reopen");
        const auto previousLeaves = leaves.load();
        Camera camera{.epoch=17,.dimension=0};
        until([&]{return engine.updateCamera(camera);},"v2 camera");
        until([&]{return leaves.load() > previousLeaves;},"GPU-requested leaf beyond 256 chunks");
        const auto previousRemovals = removals.load();
        engine.refreshNearby(17, 16);
        until([&]{return removals.load() > previousRemovals;},"Far v2 root remained visible after radius refresh");
        const auto previousRoots = roots.load();
        engine.refreshNearby(17, 4096);
        until([&]{return roots.load() > previousRoots;},"Expanding the radius must re-admit cached roots without moving");
        engine.closeWorld();
    }
    std::cout << "PASS v2 cold/warm stream at 4096 chunks, page requests, 16-chunk eviction and pre-generation receipt\n";
}

void testAbsentStreamWake(const fs::path& path, bool meshOutput) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto empty = section(-1, 0, 0, "minecraft:air");
    auto stone = section(1024, 0, 0, "minecraft:stone");
    const auto leaf = leafKey(kWorld, 0, empty);
    const auto distantLeaf = leafKey(kWorld, 0, stone);
    const NodeKey distantRoot{kWorld, 0, kMaxNodeLod, 1, 0, 0};
    WorldSessionConfig cfg;
    cfg.worldEpoch = 21;
    cfg.worldHash = kWorld;
    cfg.lodRadiusChunks = 8;
    cfg.sectionRange = SectionRange{0, 0};
    cfg.cacheCoarseMeshes = false;
    cfg.meshWorkers = 1; // 初始请求超过提交槽位，必须在完成后继续排队。
    std::set<NodeKey> delivered, retired;
    const auto record = [&](auto epoch, NodeKey key, bool present) {
        check(epoch == cfg.worldEpoch, "Delivery used the wrong world epoch");
        (present ? delivered : retired).insert(key);
        return true;
    };
    if (meshOutput) {
        cfg.meshOutput = [&](auto epoch, NodeKey key, const NodeQuadMesh* mesh, auto, const auto&) {
            return record(epoch, key, mesh != nullptr);
        };
    } else {
        cfg.nodeOutput = [&](auto epoch, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
            return record(epoch, key, node != nullptr);
        };
    }
    cfg.nodeRequests = [&](auto) { return std::vector{leaf}; };
    const Camera camera{.epoch = 21, .dimension = 0, .z = 256};
    const ColorLut colors;
    VoxelStream stream(store, cfg);
    stream.startMeshWorkers(colors, [] {});
    const auto drain = [&] {
        until([&] {
            stream.publish(camera, colors);
            return !stream.hasPendingWork();
        }, "Stream did not drain its pending requests");
    };
    drain();
    const auto before = store->readStats();
    check((meshOutput ? before.batchReads : before.pointReads) > 0 && delivered.empty() && retired.empty(),
          "An unknown key must be looked up but not published as air or retirement");
    for (int i = 0; i < 8; ++i) {
        stream.publish(camera, colors);
        check(!stream.hasPendingWork(), "Repeated GPU miss queued a known-absent key");
    }
    const auto after = store->readStats();
    check(before.pointReads == after.pointReads && before.batchReads == after.batchReads,
          "Known-absent requests repeated LMDB reads");
    cfg.nodeRequests = {};
    stream.changed(store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&empty}));
    drain();
    check(delivered.contains(leaf), "Late committed data did not wake the one-time request without GPU feedback");

    cfg.lodRadiusChunks = 1025;
    drain(); // Distinct root is now in range but absent.
    cfg.lodRadiusChunks = 8;
    drain();
    stream.changed(store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&stone}));
    drain();
    check(!delivered.contains(distantRoot), "Out-of-range commit queued a distant root");
    cfg.lodRadiusChunks = 1025;
    cfg.nodeRequests = [&](auto) { return std::vector{distantLeaf}; };
    drain();
    check(delivered.contains(distantRoot) && delivered.contains(distantLeaf),
          "Expanding the radius did not re-admit the previously absent root and its requested leaf");
    std::cout << "PASS v2 absence cache: no repeat reads, wake after commit, radius re-entry ("
              << (meshOutput ? "mesh" : "node") << ")\n";
}

void testUnchangedImportRepairsMissingAncestor(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto stone = section(-2, 0, -4, "minecraft:stone");
    const std::array<const SubChunkSnapshot*, 1> input{&stone};
    const auto missing = parentKey(parentKey(leafKey(kWorld, 0, stone)));
    VoxelNode original;
    {
        NodeStore store(path);
        store.ingest(kWorld, 0, input);
        original = *store.get(missing);
    }
    // 在独立测试库中移走中间层，保留上下层原样。
    MDB_env* env{};
    MDB_txn* txn{};
    MDB_dbi nodes{};
    const auto checked = [](int status) { check(status == MDB_SUCCESS, mdb_strerror(status)); };
    checked(mdb_env_create(&env));
    checked(mdb_env_set_maxdbs(env, 4));
    const auto name = path.u8string();
    checked(mdb_env_open(env, reinterpret_cast<const char*>(name.c_str()), MDB_NOSUBDIR, 0664));
    checked(mdb_txn_begin(env, nullptr, 0, &txn));
    checked(mdb_dbi_open(txn, "nodes", 0, &nodes));
    std::array<unsigned char, 25> bytes{};
    const auto encode = [&](unsigned off, std::uint64_t value, unsigned size) {
        for (unsigned i = 0; i < size; ++i) bytes[off+i] = static_cast<unsigned char>(value >> (8*i));
    };
    encode(0, missing.worldHash, 8); encode(4+4, missing.dimension, 4);
    bytes[12] = missing.lod;
    encode(13, missing.x, 4); encode(17, missing.y, 4); encode(21, missing.z, 4);
    MDB_val key{bytes.size(), bytes.data()};
    checked(mdb_del(txn, nodes, &key, nullptr));
    checked(mdb_txn_commit(txn));
    mdb_env_close(env);
    NodeStore store(path);
    const auto leaf = leafKey(kWorld, 0, stone);
    const auto oldRevision = store.get(leaf)->revision;
    check(!store.contains(missing), "Test ancestor must be missing");
    const auto repaired = store.ingest(kWorld, 0, input, {}, {}, true);
    const auto rebuilt = store.get(missing);
    check(rebuilt && rebuilt->childMask == original.childMask && rebuilt->words == original.words &&
          std::ranges::find(repaired, missing) != repaired.end(), "Unchanged source import must rebuild and publish a missing ancestor");
    check(store.get(leaf)->revision == oldRevision && store.ingest(kWorld, 0, input, {}, {}, true).empty(),
          "Ancestor repair must not rewrite unchanged leaf data or repeat");
    std::cout << "PASS unchanged source data repairs a missing intermediate node\n";
}

void testCorruptNodeIsolation(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto bad = section(0, 0, 0, "minecraft:stone");
    auto good = section(2, 0, 0, "minecraft:stone");
    const auto badKey = leafKey(kWorld, 0, bad), goodKey = leafKey(kWorld, 0, good);
    {
        NodeStore store(path);
        store.ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 2>{&bad, &good});
    }
    MDB_env* env{};
    MDB_txn* txn{};
    MDB_dbi db{};
    const auto checked = [](int rc) { check(rc == MDB_SUCCESS, mdb_strerror(rc)); };
    checked(mdb_env_create(&env));
    checked(mdb_env_set_maxdbs(env, 4));
    const auto name = path.u8string();
    checked(mdb_env_open(env, reinterpret_cast<const char*>(name.c_str()), MDB_NOSUBDIR, 0664));
    checked(mdb_txn_begin(env, nullptr, 0, &txn));
    checked(mdb_dbi_open(txn, "nodes", 0, &db));
    std::array<unsigned char, 25> bytes{};
    for (unsigned i = 0; i < 8; ++i) bytes[i] = static_cast<unsigned char>(kWorld >> (8*i));
    std::array<unsigned char, 3> invalid{0xde, 0xad, 0xbe};
    MDB_val key{bytes.size(), bytes.data()}, value{invalid.size(), invalid.data()};
    checked(mdb_put(txn, db, &key, &value, 0));
    checked(mdb_txn_commit(txn));
    mdb_env_close(env);

    auto store = NodeStore::openShared(path);
    const std::array keys{badKey, goodKey};
    auto batch = store->readBatch(keys);
    const auto before = batch.stamp(badKey);
    check(before && !batch.decode(badKey) && batch.decode(goodKey), "Corrupt page must not poison a healthy batch entry");
    good = section(2, 0, 0, "minecraft:dirt");
    const auto changed = store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 2>{&bad, &good});
    check(std::ranges::find(changed, goodKey) != changed.end() && store->readBatch(keys).stamp(badKey) == before,
          "A healthy edit must commit without replacing the corrupt record");

    std::atomic_bool goodDelivered{}, isolated{};
    WorldSessionConfig config;
    config.dbPath = path;
    config.worldHash = kWorld;
    config.worldEpoch = 1;
    config.sectionRange = SectionRange{0, 0};
    config.nodeRequests = [&](auto) { return std::vector{badKey, goodKey}; };
    config.sharedMeshOutput = [&](auto, auto candidate, auto mesh, auto, const auto&) {
        if (candidate == goodKey && mesh) goodDelivered = true;
        return true;
    };
    config.log = [&](std::string_view line) { if (line.starts_with("LOD cache record unreadable:")) isolated = true; };
    LodEngine engine([](auto, auto) { return true; });
    until([&] { return engine.openWorld(config); }, "Open corrupt cache fixture");
    until([&] { return engine.updateCamera({1, 0, 32, 8, 0, 0}); }, "Activate corrupt fixture pages");
    until([&] { return goodDelivered && isolated; }, "Corrupt page prevented healthy neighbour delivery");
    check(engine.stats().failedWorldEpoch == 0 && store->readBatch(keys).stamp(badKey) == before,
          "Isolating a bad page must not close the session or change the record");
}

void testSavedMissPriority(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto far = section(20, 0, 0, "minecraft:stone");
    auto near = section(0, 0, 0, "minecraft:stone");
    const auto farLeaf = leafKey(kWorld, 0, far);
    const auto nearLeaf = leafKey(kWorld, 0, near);
    WorldSessionConfig cfg;
    cfg.worldEpoch = 1;
    cfg.worldHash = kWorld;
    cfg.lodRadiusChunks = 32;
    cfg.sectionRange = SectionRange{0, 0};
    std::vector<NodeKey> requests;
    for (int x = 1; x <= 16; ++x) for (int z = 1; z <= 8; ++z)
        requests.push_back({kWorld, 0, 0, x, 0, z});
    requests.push_back(farLeaf);
    cfg.nodeRequests = [&](auto) { return requests; };
    cfg.nodeOutput = [](auto, auto, const auto*, const auto&, const auto&) { return true; };
    VoxelStream stream(store, cfg);
    stream.enableSavedSourceDemand();
    const ColorLut colors;
    const Camera camera{.epoch = 1, .y = 8};
    for (unsigned n = 0; n < 64 && stream.publish(camera, colors); ++n) {}
    check(!stream.hasPendingWork(), "Fixture must fill the saved-source queue before the camera requests the nearer leaf");
    requests = {nearLeaf};
    for (unsigned n = 0; n < 64 && stream.publish(camera, colors); ++n) {}
    const auto keys = stream.takeSavedSourceMisses(camera);
    const auto nearestLeaf = std::ranges::find_if(keys, [](NodeKey k) { return k.lod == 0; });
    check(keys.size() > 64 && nearestLeaf != keys.end() && *nearestLeaf == nearLeaf &&
          std::ranges::find(keys, farLeaf) != keys.end(),
          "A burst must retain requests beyond one batch while preserving near-first priority");
    std::cout << "PASS full saved source demand retains the later nearest requested leaf\n";

    // An automatic root lookup misses before the GPU asks for its branch.
    requests.clear();
    VoxelStream late(store, cfg);
    late.enableSavedSourceDemand();
    for (unsigned n = 0; n < 64 && late.publish(camera, colors); ++n) {}
    const auto initial = late.takeSavedSourceMisses(camera);
    auto root = nearLeaf;
    while (root.lod < kMaxNodeLod) root = parentKey(root);
    check(std::ranges::find(initial, root) != initial.end(), "Automatic root lookup must miss before GPU feedback");
    const auto before = store->readStats();
    requests = {root};
    late.publish(camera, colors);
    check(late.takeSavedSourceMisses(camera) == std::vector{root}, "First explicit demand must promote a cached miss");
    late.publish(camera, colors);
    check(late.takeSavedSourceMisses(camera).empty() && before.pointReads == store->readStats().pointReads,
          "Repeated GPU feedback must not repeat either lookup");
    std::cout << "PASS first GPU demand promotes an already cached miss without repeated reads\n";
}

void testLateDemandKeepsPriority(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto near = section(0, 0, 0, "minecraft:stone");
    auto far = section(20, 0, 0, "minecraft:stone");
    const auto nearLeaf = leafKey(kWorld, 0, near);
    const auto farLeaf = leafKey(kWorld, 0, far);
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&near});
    WorldSessionConfig cfg;
    cfg.worldEpoch = 1;
    cfg.worldHash = kWorld;
    cfg.lodRadiusChunks = 32;
    cfg.sectionRange = SectionRange{0, 0};
    cfg.prefetchCachedChildren = true;
    bool requested = false, blockedNear = false, releaseNear = false;
    std::vector<NodeKey> leaves;
    cfg.nodeRequests = [&](auto) {
        if (std::exchange(requested, true)) return std::vector<NodeKey>{};
        return std::vector{farLeaf};
    };
    cfg.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
        if (!node || key.lod != 0) return true;
        if (key == nearLeaf && !releaseNear) { blockedNear = true; return false; }
        leaves.push_back(key);
        return true;
    };
    const Camera camera{.epoch = 1, .y = 8};
    const ColorLut colors;
    VoxelStream stream(store, cfg);
    for (unsigned n = 0; n < 64 && !blockedNear; ++n) stream.publish(camera, colors);
    check(blockedNear && leaves.empty(), "Fixture must leave a speculative leaf waiting after the demand misses");
    stream.changed(store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&far}));
    releaseNear = true;
    for (unsigned n = 0; n < 64 && stream.publish(camera, colors); ++n) {}
    check(leaves == std::vector{farLeaf, nearLeaf},
          "One-time GPU demand must retain its priority after the saved data arrives");
    std::cout << "PASS late source commit retains GPU priority over speculative detail\n";
}

void testMeshBudgetAdmission(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto terrain=section(0,0,0,"minecraft:stone");
    store->ingest(kWorld,0,std::array<const SubChunkSnapshot*,1>{&terrain});
    const auto leaf=leafKey(kWorld,0,terrain);
    ColorLut colors;
    Camera camera{.epoch=1};
    WorldSessionConfig cfg;
    cfg.worldEpoch=1; cfg.worldHash=kWorld; cfg.dbPath=path;
    cfg.sectionRange=SectionRange{0,0}; cfg.cacheCoarseMeshes=false;
    cfg.nodeStreamBudgetBytes=1; // Roots must remain as fallback even over budget.
    cfg.prefetchCachedChildren=false;
    bool demand=false, received=false;
    cfg.meshOutput=[&](auto,NodeKey k,const NodeQuadMesh* mesh,auto,const auto&) {
        if (k==leaf && mesh) received=true;
        return true;
    };
    cfg.nodeRequests=[&](auto) {return demand ? std::vector{leaf} : std::vector<NodeKey>{};};
    VoxelStream stream(store,cfg);
    stream.startMeshWorkers(colors,[]{});
    const auto drain=[&] {until([&]{stream.publish(camera,colors);return !stream.hasPendingWork();},"Mesh budget fixture");};
    drain();
    const auto before=store->readStats().batchReads;
    demand=true;
    drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    drain();
    check(!received && store->readStats().batchReads==before,"Full budget dispatched a known losing mesh");
    cfg.nodeStreamBudgetBytes=64u<<20;
    stream.retryDeferred();
    drain();
    check(received,"Budget increase must admit previously deferred mesh");
}

void testPendingMeshEdit(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto stone = section(0, 0, 0, "minecraft:stone");
    const NodeKey root{kWorld, 0, kMaxNodeLod, 0, 0, 0};
    store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&stone});
    const auto initial = store->get(root)->revision;
    std::uint64_t attempted{}, accepted{};
    bool accept = false;
    WorldSessionConfig config;
    config.worldEpoch = 1;
    config.worldHash = kWorld;
    config.dbPath = path;
    config.sectionRange = SectionRange{0, 0};
    config.traceLodStreaming = true;
    config.watchedLodNode = std::array<std::int32_t, 5>{0, kMaxNodeLod, 0, 0, 0};
    std::vector<std::string> stages;
    config.log = [&](std::string_view line) {
        if (const auto pos = line.find(" stage="); line.starts_with("watched page ") && pos != line.npos) {
            check(line.starts_with("watched page epoch=1 lod=9 x=0 y=0 z=0 "), "Unrelated page leaked into trace");
            stages.emplace_back(line.substr(pos + 7));
        }
    };
    config.meshOutput = [&](auto, auto key, const NodeQuadMesh* mesh, auto, const auto&) {
        check(key == root && mesh != nullptr, "Unexpected edited root delivery");
        attempted = mesh->revision;
        if (!accept) return false;
        accepted = mesh->revision;
        return true;
    };
    ColorLut colors;
    VoxelStream stream(store, config);
    stream.startMeshWorkers(colors, [] {});
    const Camera camera{.epoch = 1, .dimension = 0};
    until([&] {
        stream.publish(camera, colors);
        return attempted != 0;
    }, "Initial mesh did not reach the blocked consumer");
    check(attempted == initial && stream.active() == 0, "Rejected mesh counted as delivered");

    auto grass = section(0, 0, 0, "minecraft:grass_block");
    const auto changed = store->ingest(kWorld, 0, std::array<const SubChunkSnapshot*, 1>{&grass});
    const auto edited = store->get(root)->revision;
    check(edited > initial, "Fixture did not change the coarse root");
    stream.changed(changed);
    accept = true;
    until([&] {
        stream.publish(camera, colors);
        return accepted != 0;
    }, "Edited mesh did not reach the consumer");
    check(accepted == edited && stream.active() == 1, "A completed stale mesh survived edit invalidation");
    auto stage = stages.begin();
    for (const auto expected : {"queued", "build-dispatched", "build-complete", "delivery-backpressure",
                                "build-dispatched", "build-complete"}) {
        stage = std::find(stage, stages.end(), expected);
        check(stage != stages.end(), "Missing or out-of-order watched page stage");
        ++stage;
    }
    check(std::find_if(stage, stages.end(), [](const auto& value) {
        return value == "delivered" || value == "delivered-meshless";
    }) != stages.end(), "Watched page trace must record accepted delivery");
    std::cout << "PASS watched page trace distinguishes dispatch, build, backpressure and delivery\n";
    std::cout << "PASS blocked mesh is rebuilt after an edit before delivery\n";
}

void testCpuMeshStream(const fs::path& path, unsigned repeats = 1, bool wide = false,
                       const fs::path& source = {}) {
    using namespace horizon::lod::v2;
    using Clock = std::chrono::steady_clock;
    struct Page {
        NodeQuadMesh mesh;
        std::vector<GpuQuadStyle> styles;
    };
    constexpr unsigned defaultRadius = 128;
    const SectionRange sectionRange = source.empty() ? SectionRange{0, 0} : SectionRange{-4, 19};
    auto worldHash = kWorld;
    if (!source.empty()) {
        horizon::leveldb_importer::ImportOptions options;
        options.worldDir = source;
        options.outDb = path;
        options.maxRadiusChunks = defaultRadius;
        options.sectionRange = sectionRange;
        const auto imported = horizon::leveldb_importer::importVoxelWorld(options);
        check(imported.decodedSubChunks > 0, "No terrain in offline fixture");
        worldHash = imported.worldHash;
    }
    const auto store = NodeStore::openShared(path);
    const auto chunksPerRoot = static_cast<int>(nodeBlockSize(kMaxNodeLod) / 16);
    const auto chunksPerCell = 1 << kMaxNodeLod >> 4;
    std::set<NodeKey> expected;
    if (!source.empty()) {
        for (int y : {-1, 0}) for (int z : {-1, 0}) for (int x : {-1, 0}) {
            const NodeKey key{worldHash, 0, kMaxNodeLod, x, y, z};
            if (store->contains(key)) expected.insert(key);
        }
        check(!expected.empty(), "No coarse roots near offline fixture origin");
    } else {
        std::vector<SubChunkSnapshot> sections;
        const int extent = wide ? 2 : 1;
        for (int z = -extent; z < extent; ++z) for (int x = -extent; x < extent; ++x) {
            expected.insert({kWorld, 0, kMaxNodeLod, x, 0, z});
            sections.push_back(section(x * chunksPerRoot, z * chunksPerRoot, 0, "minecraft:grass_block"));
            sections.push_back(section(x * chunksPerRoot + chunksPerCell, z * chunksPerRoot, 0, "minecraft:water"));
            sections.push_back(section(x * chunksPerRoot + 2 * chunksPerCell, z * chunksPerRoot, 0, "minecraft:glass"));
        }
        std::vector<const SubChunkSnapshot*> refs;
        for (const auto& s : sections) refs.push_back(&s);
        store->ingest(kWorld, 0, refs);
    }
    auto derived = path;
    derived += ".meshes";
    std::array<std::vector<double>, 2> elapsed;
    for (unsigned run = 0; run < repeats; ++run) {
        fs::remove_all(derived);
        std::map<NodeKey, Page> cold;
        for (int pass = 0; pass < 2; ++pass) {
            const auto epoch = static_cast<std::int64_t>(1 + 2 * run + pass);
            std::mutex mutex;
            std::string error;
            std::map<NodeKey, Page> pages;
            Clock::time_point complete;
            WorldSessionConfig cfg;
            cfg.worldEpoch = epoch;
            cfg.worldHash = worldHash;
            cfg.dbPath = path;
            cfg.lodRadiusChunks = wide ? static_cast<unsigned>(chunksPerRoot + 1) : defaultRadius;
            cfg.sectionRange = sectionRange;
            cfg.meshWorkers = 2;
            cfg.meshOutput = [&](std::int64_t outputEpoch, NodeKey key, const NodeQuadMesh* mesh,
                                 std::span<const GpuQuadStyle> styles, const ColorLut&) {
                if (!mesh) return true;
                std::lock_guard lock(mutex);
                check(outputEpoch == epoch && expected.contains(key) && mesh->key == key,
                    "CPU stream delivered an unexpected key or epoch");
                check(mesh->childMask && (!mesh->hasGeometry() || !styles.empty()),
                    "CPU stream root lacks child coverage or required styles");
                if (source.empty()) check(!mesh->knownEmpty && mesh->hasGeometry(), "Synthetic root lacks geometry");
                for (const auto& channel : mesh->channels) for (auto quad : channel)
                    check(unpackQuad(quad).styleId < styles.size(), "CPU stream quad has an invalid local style ID");
                check(pages.emplace(key, Page{*mesh, {styles.begin(), styles.end()}}).second,
                    "CPU stream delivered a duplicate root");
                if (pages.size() == expected.size()) complete = Clock::now();
                return true;
            };
            LodEngine engine([](auto, auto) -> bool { throw std::runtime_error("CPU stream entered legacy tile output"); },
                [&](std::string_view message) { std::lock_guard lock(mutex); error = message; });
            until([&] { return engine.openWorld(cfg); }, "Open CPU mesh session");
            until([&] { return engine.stats().worldEpoch == epoch; }, "CPU mesh session did not open");
            const auto before = store->readStats();
            const auto start = Clock::now();
            Camera camera{.epoch = epoch, .dimension = 0};
            until([&] { return engine.updateCamera(camera); }, "CPU mesh camera rejected");
            until([&] {
                std::lock_guard lock(mutex);
                if (!error.empty()) throw std::runtime_error(error);
                return pages.size() == expected.size() && engine.stats().activeTiles == expected.size();
            }, "CPU mesh stream did not deliver the complete root set");
            const auto after = store->readStats();
            elapsed[pass].push_back(std::chrono::duration<double, std::milli>(complete - start).count());
            check(after.batchReads >= before.batchReads + expected.size() && after.pointReads == before.pointReads,
                "CPU stream did not batch terrain lookups");
            if (pass == 0) {
                check(run || after.batchDecodes >= before.batchDecodes + expected.size(), "Cold roots did not decode from terrain");
            } else {
                check(after.batchDecodes == before.batchDecodes && after.compressedBytes == before.compressedBytes,
                      "Warm roots copied or decoded terrain/halo payloads");
            }
            engine.closeWorld();
            until([&] { return engine.stats().worldEpoch == 0; }, "CPU mesh session did not close");
            check(error.empty(), "Unexpected CPU mesh stream error");
            if (pass == 0) {
                cold = std::move(pages);
            } else {
                for (const auto& [key, page] : pages) {
                    const auto& baseline = cold.at(key);
                    const auto& a = baseline.mesh;
                    const auto& b = page.mesh;
                    check(a.key == b.key && a.revision == b.revision && a.childMask == b.childMask &&
                        a.knownEmpty == b.knownEmpty && a.minCell == b.minCell && a.maxCell == b.maxCell &&
                        a.channels == b.channels && baseline.styles == page.styles,
                        "Warm root differs from cold geometry or styles");
                }
            }
        }
    }
    std::cout << "PASS v2 CPU mesh stream: " << expected.size() << " complete roots, identical cold/warm meshes and styles, zero warm decodes\n";
    if (repeats > 1) {
        const auto p95 = [](auto& samples) {
            std::ranges::sort(samples);
            return samples[(samples.size() * 95 + 99) / 100 - 1];
        };
        std::cout << "stream-bench camera-to-complete (ms), samples=" << repeats
                  << ": cold-derived p95=" << p95(elapsed[0]) << ", warm-derived p95=" << p95(elapsed[1]) << '\n';
    }
}

void testWideViewRefinement(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto store = NodeStore::openShared(path);
    auto near = section(0, 25, 3, "minecraft:stone");
    auto ridge = section(0, 60, 3, "minecraft:stone");
    const std::array<const SubChunkSnapshot*, 2> snapshots{&near, &ridge};
    store->ingest(kWorld, 0, snapshots);
    const auto nearLeaf = leafKey(kWorld, 0, near);
    const auto ridgeChild = parentKey(parentKey(leafKey(kWorld, 0, ridge)));
    WorldSessionConfig config;
    config.worldHash = kWorld;
    config.worldEpoch = 1;
    config.lodRadiusChunks = 128;
    config.nodeRequests = [&](auto) { return std::vector{nearLeaf, ridgeChild}; };
    std::vector<NodeKey> delivered;
    config.nodeOutput = [&](auto, NodeKey key, const auto* node, const auto&, const auto&) {
        if (node && (key == nearLeaf || key == ridgeChild)) delivered.push_back(key);
        return true;
    };
    VoxelStream stream(store, config);
    const Camera camera{.epoch=1, .dimension=0, .x=8, .y=55, .z=0, .verticalProjectionScale=1.4F, .forwardZ=1};
    ColorLut colors;
    for (int i = 0; i < 16; ++i) stream.publish(camera, colors);
    check(delivered == std::vector{ridgeChild, nearLeaf},
          "An unzoomed ridge must refine before a nearer leaf with smaller screen-space error");
}

void testZoomPrioritizesVisibleSibling(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto store = NodeStore::openShared(path);
    auto offAxis = section(0, 4, 3, "minecraft:stone");
    auto aimed = section(2, 4, 3, "minecraft:stone");
    const std::array<const SubChunkSnapshot*, 2> samples{&offAxis, &aimed};
    store->ingest(kWorld, 0, samples);
    const auto outside = leafKey(kWorld, 0, offAxis), target = leafKey(kWorld, 0, aimed);
    check(parentKey(outside) == parentKey(target), "Zoom fixture must share a parent");
    WorldSessionConfig config;
    config.worldHash = kWorld;
    config.worldEpoch = 1;
    config.nodeRequests = [&](auto) { return std::vector{outside, target}; };
    std::vector<NodeKey> delivered;
    config.nodeOutput = [&](auto, NodeKey key, const auto* node, const auto&, const auto&) {
        if (node && (key == outside || key == target)) delivered.push_back(key);
        return true;
    };
    VoxelStream stream(store, config);
    const Camera camera{.epoch=1, .dimension=0, .x=48, .y=48, .z=0, .verticalProjectionScale=64, .forwardZ=1};
    ColorLut colors;
    for (int i = 0; i < 16; ++i) stream.publish(camera, colors);
    check(delivered == std::vector{target, outside}, "Zoom target must not wait behind an off-axis sibling");
}

void testScopedResidency(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto store = NodeStore::openShared(path);
    auto near = section(32,24,3,"minecraft:stone"), far = section(32,52,3,"minecraft:stone");
    const std::array<const SubChunkSnapshot*,2> snapshots{&near,&far};
    store->ingest(kWorld,0,snapshots);
    const auto nearLeaf = leafKey(kWorld,0,near), farLeaf = leafKey(kWorld,0,far);
    Camera camera{.epoch=1,.dimension=0,.x=520,.y=55,.z=520,.verticalProjectionScale=19,.forwardZ=1};
    WorldSessionConfig cfg;
    cfg.worldHash=kWorld; cfg.worldEpoch=1; cfg.lodRadiusChunks=64;
    std::map<NodeKey,std::size_t> live;
    int mutations{};
    cfg.nodeOutput = [&](auto,NodeKey key,const VoxelNode* n,const auto&,const auto&) {
        ++mutations;
        if (!n) { live.erase(key); return true; }
        auto bytes = sizeof(*n) + n->words.size()*8 + n->palette.size()*sizeof(Voxel);
        for (const auto* names : {&n->materialPalette,&n->biomePalette})
            for (const auto& name : *names) bytes += sizeof(name)+name.size();
        live[key]=bytes;
        return true;
    };
    cfg.nodeRequests = [&](auto) { return std::vector{nearLeaf,farLeaf}; };
    VoxelStream stream(store,cfg);
    ColorLut colors;
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(live.contains(nearLeaf) && live.contains(farLeaf),"Scoped fixture must load both leaves");
    std::size_t total{};
    for(const auto& [key,bytes] : live) total+=bytes;
    cfg.nodeStreamBudgetBytes=total-live.at(nearLeaf);
    // Even a stationary view with no new builds trims pages after a live budget cut.
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(live.contains(farLeaf) && !live.contains(nearLeaf),"Scoped village must displace detail behind camera");
    const auto settled=mutations;
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(mutations==settled,"Repeated GPU requests must not upload and immediately evict a missing leaf");
    camera.forwardZ=-1;
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(!live.contains(farLeaf) && live.contains(nearLeaf),"Retargeting the scope must allow detail to migrate");

    camera.verticalProjectionScale = 1.4F;
    camera.forwardZ = 1;
    for (int i = 0; i < 8; ++i) stream.publish(camera, colors);
    check(live.contains(farLeaf) && !live.contains(nearLeaf), "Normal FOV must prioritize visible terrain under pressure");
    camera.forwardZ = -1;
    for (int i = 0; i < 8; ++i) stream.publish(camera, colors);
    check(live.contains(nearLeaf) && !live.contains(farLeaf), "Turning without zoom must reprioritize pending detail");
    camera.verticalProjectionScale = 19;

    auto behind = section(32,-24,3,"minecraft:stone");
    const std::array<const SubChunkSnapshot*,1> behindSnapshot{&behind};
    store->ingest(kWorld,0,behindSnapshot);
    const auto behindCoarse = parentKey(leafKey(kWorld,0,behind));
    auto behindRequest = parentKey(behindCoarse);
    cfg.nodeRequests = [&](auto) { return std::vector{farLeaf,behindRequest}; };
    cfg.nodeStreamBudgetBytes = 256u << 20;
    live.clear();
    VoxelStream scoped(store,cfg);
    camera.forwardZ=1;
    for(int i=0;i<8;++i) scoped.publish(camera,colors);
    check(live.contains(farLeaf) && live.contains(behindRequest) && !live.contains(behindCoarse),
          "Scoped pressure fixture must seed the aimed leaf and only coarse coverage behind it");
    cfg.nodeStreamBudgetBytes=0;
    for(const auto& [key,bytes] : live) cfg.nodeStreamBudgetBytes+=bytes;
    behindRequest=behindCoarse;
    for(int i=0;i<8;++i) scoped.publish(camera,colors);
    check(live.contains(farLeaf) && !live.contains(behindCoarse),
          "A coarser off-cone request must not evict the finer, aimed leaf");

    // WO-P9B: Voxy-style direct descent from coarse LOD2 -> LOD0 in 1 GPU request without extra round-trips.
    {
        WorldSessionConfig descentCfg;
        descentCfg.worldHash = kWorld;
        descentCfg.worldEpoch = 1;
        descentCfg.lodRadiusChunks = 64;
        descentCfg.prefetchCachedChildren = true;
        std::set<NodeKey> descendedLive;
        descentCfg.nodeOutput = [&](auto, NodeKey key, const VoxelNode* n, const auto&, const auto&) {
            if (n) descendedLive.insert(key);
            else descendedLive.erase(key);
            return true;
        };
        const auto coarseSeed = parentKey(parentKey(farLeaf));
        bool sentOnce = false;
        descentCfg.nodeRequests = [&](auto) {
            if (sentOnce) return std::vector<NodeKey>{};
            sentOnce = true;
            return std::vector{coarseSeed};
        };
        VoxelStream descentStream(store, descentCfg);
        for (int i = 0; i < 8; ++i) descentStream.publish(camera, colors);
        check(descendedLive.contains(farLeaf),
              "Scoped direct descent must queue and deliver aimed LOD0 leaf from a single coarse LOD2 GPU miss");
    }
}

void testSavedSourceMisses(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    const NodeKey empty{kWorld, 0, 0, 0, 0, 0}, missing{kWorld, 0, 0, -1, 0, 0};
    const auto air = section(0, 0, 0, "minecraft:air");
    const auto* ref = &air;
    store->ingest(kWorld, 0, std::span{&ref, 1});
    WorldSessionConfig cfg;
    cfg.worldHash = kWorld;
    cfg.lodRadiusChunks = 1024;
    cfg.nodeRequests = [&](auto) { return std::vector{empty, missing}; };
    cfg.savedColumnsWithoutRecords = [](auto, auto, auto) {};
    cfg.nodeOutput = [&](auto, auto key, auto*, const auto&, const auto&) { return key != empty; };
    VoxelStream stream(store, cfg);
    stream.enableSavedSourceDemand();
    const Camera camera{1, 0, 0, 16, 0, 0};
    ColorLut colors;
    for (int i = 0; i < 20; ++i) stream.publish(camera, colors);
    std::vector<NodeKey> direct;
    const auto misses = stream.takeSavedSourceMisses(camera, &direct);
    check(direct == std::vector{missing}, "Only a direct missing fine page may qualify for host repair");
    check(!misses.empty() && misses.front().lod != kMaxNodeLod && misses.size() <= 64 &&
              std::ranges::find(misses, missing) != misses.end() && std::ranges::find(misses, empty) == misses.end(),
          "Saved demand ignored a real miss or included data rejected by the sink");
    for (int i = 0; i < 4; ++i) stream.publish(camera, colors);
    check(stream.takeSavedSourceMisses(camera).empty(), "Repeated negative-cache requests re-enqueued saved demand");
    // 一次未能开始的补读必须能归还请求，否则读空就永久漏页。
    stream.restoreSavedSourceMisses(camera, misses);
    const auto retried = stream.takeSavedSourceMisses(camera);
    check(retried == misses, "Failed demand must be retryable without losing the original misses");
    stream.restoreSavedSourceMisses(camera, std::span{misses}.first(std::min<std::size_t>(misses.size(), 2)));
    stream.restoreSavedSourceMisses(camera, misses);
    const auto deduped = stream.takeSavedSourceMisses(camera);
    check(deduped.size() == retried.size(), "Restored demand must stay deduplicated and bounded");

    cfg.nodeOutput = [](auto, auto, auto*, const auto&, const auto&) { return true; };
    stream.publish(camera, colors);
    stream.publish(camera, colors);
    const auto residentMisses = stream.takeSavedSourceMisses(camera, &direct);
    check(std::ranges::find(residentMisses, empty) != residentMisses.end() &&
          std::ranges::find(direct, empty) != direct.end(), "Unresolved resident leaf must reach the saved source");
    stream.publish(camera, colors);
    check(stream.takeSavedSourceMisses(camera).empty(), "Resident source checks must be deduplicated");
}

void testAutoColumnRepairPolicy() {
    using Repair = horizon::lod_engine::AutoColumnRepair;
    using namespace std::chrono_literals;
    Repair repair;
    const Repair::Time t{100s};
    const Repair::Column center{0, 0}, first{16, -16}, second{12, 0};
    const auto offer = [&](Repair::Column col, Repair::Time now) { repair.offer(std::array{col}, now, center, 16); };
    const auto ready = [&](Repair::Time now) { return repair.ready(now, true, center, 16); };
    offer({17, 0}, t);
    check(!ready(t), "Off-radius evidence must not start repair");
    offer(first, t);
    offer(second, t+1s);
    check(ready(t+1s) == first, "Pending repair must not be overwritten or consumed by a busy host");
    repair.accepted(t+1s);
    offer(first, t+2s);
    check(!ready(t+12s), "An attempted column must not be retried in its session");
    offer(second, t+2s);
    check(!ready(t+10s) && ready(t+11s) == second, "Repair cooldown must start on acceptance");
    check(!repair.ready(t+11s, true, {-16, 0}, 16) && !ready(t+11s), "Moving out of range must discard the candidate");
    offer(second, t+12s);
    check(!ready(t+32s), "Evidence must expire even if no server job could accept it");
    offer(second, t+33s);
    check(!repair.ready(t+33s, false, center, 16) && !ready(t+33s), "Disable must discard pending work");
    repair.stop(t+34s);
    offer(second, t+35s);
    check(!ready(t+53s) && ready(t+54s) == second, "Stop must suppress starts for 20 seconds");
    repair.reset();
    for (int i = 0; i < 16; ++i) {
        const Repair::Column column{i, 0};
        const auto now = t + i * 10s;
        offer(column, now);
        check(ready(now) == column, "Fresh session must accept candidates up to its cap");
        repair.accepted(now);
    }
    offer(first, t+160s);
    check(!ready(t+160s), "Session repair cap must not expand");
    repair.reset();
    offer(first, t+161s);
    check(ready(t+161s) == first, "World switch must reset cooldown, pending work and attempted columns");
    std::cout << "PASS auto column repair range, expiry, stop, deduplication, session reset and cap\n";
}

void testExactSavedColumns(const fs::path& path) {
    const auto world = path / "source";
    writeWorld(world, false);
    horizon::leveldb_importer::ImportOptions options;
    options.worldDir = world;
    options.outDb = path / "cache.mdb";
    options.maxRadiusChunks = 1;
    options.centerChunkX = options.centerChunkZ = 100;
    options.sectionRange = SectionRange{-4, 1};
    options.exactColumns = {{-1, 1}, {-1, 1}, {0, 1}};
    std::vector<int> heights;
    options.streamSections = [&](auto&& sections, std::stop_token) {
        for (const auto& s : sections) {
            check(s.chunkX == -1 && s.chunkZ == 1, "Exact import emitted an unrelated or unsaved column");
            heights.push_back(s.sectionY);
        }
    };
    const auto result = horizon::leveldb_importer::importBedrockWorld(options);
    check(result.decodedSubChunks == 3 && heights == std::vector{1, 0, -1, -2, -3, -4},
          "Exact import did not reuse section completion or respect exact signed coordinates");
    check(result.exactColumnsWithoutRecords == decltype(result.exactColumnsWithoutRecords){{0, 1}},
          "Only the absent exact column should be reported");
    options.streamSections = [](auto&&, std::stop_token) {};
    options.exactColumns = {{1, 0}, {0, 1}};
    const auto damaged = horizon::leveldb_importer::importBedrockWorld(options);
    check(damaged.decodedSubChunks == 0 && damaged.failedSubChunks + damaged.skippedSubChunks == 1 &&
              damaged.exactColumnsWithoutRecords ==
              decltype(damaged.exactColumnsWithoutRecords){{0, 1}},
          "A recorded but undecodable column must not be classified as absent");
    options.worldDir = path / "incomplete";
    writeWorld(options.worldDir);
    options.exactColumns = {{0, 1}};
    const auto incomplete = horizon::leveldb_importer::importBedrockWorld(options);
    check(incomplete.levelDb.incompleteWalTails && incomplete.exactColumnsWithoutRecords.empty(),
          "Incomplete WAL must not produce negative evidence");
    std::stop_source cancelled;
    cancelled.request_stop();
    check(horizon::leveldb_importer::importBedrockWorld(options, cancelled.get_token()).exactColumnsWithoutRecords.empty(),
          "Cancelled import must not produce negative evidence");
    std::cout << "PASS exact column evidence separates absent, corrupt, incomplete and cancelled input\n";
}

void testDeferredSmallWrites(const fs::path& path) {
    using namespace horizon::lod::v2;
    auto store = NodeStore::openShared(path);
    WorldSessionConfig cfg;
    cfg.dbPath = path;
    cfg.worldEpoch = 61;
    cfg.worldHash = kWorld;
    cfg.sectionRange = SectionRange{0, 0};
    std::atomic_uint roots{};
    cfg.nodeOutput = [&](auto, NodeKey key, const VoxelNode* node, const auto&, const auto&) {
        if (key.lod == kMaxNodeLod && node) ++roots;
        return true;
    };
    LodEngine engine([](auto, auto) { return true; });
    until([&] { return engine.openWorld(cfg); }, "Open deferred coarse fixture");
    until([&] { return engine.updateCamera({.epoch = 61, .y = 8}); }, "Activate deferred coarse camera");
    const NodeKey leaf{kWorld, 0, 0, 0, 0, 0}, root{kWorld, 0, kMaxNodeLod, 0, 0, 0};
    const auto keys = std::array{leaf, root};
    const auto paint = [&](int revision, std::string_view material) {
        auto sample = section(0, 0, 0, material);
        sample.mainLayer.fill(1);
        submit(engine, 61, static_cast<std::uint64_t>(revision), std::move(sample));
    };
    paint(1, "minecraft:stone");
    until([&] { return roots.load() && engine.stats().activeTiles; }, "First live batch must publish LOD9");
    auto stamps = store->readStamps(keys);
    check(stamps[1] && store->deferredCoarseCount(kWorld, 0) == 0, "Cold startup deferred the root");
    const auto oldRoot = stamps[1];
    const std::array materials{"minecraft:dirt", "minecraft:sand", "minecraft:glass"};
    for (std::size_t i = 0; i < materials.size(); ++i) {
        const auto oldLeaf = stamps[0];
        paint(static_cast<int>(i) + 2, materials[i]);
        until([&] { stamps = store->readStamps(keys); return stamps[0] != oldLeaf; }, "Small batch did not commit its leaf");
        check(stamps[1] == oldRoot && store->deferredCoarseCount(kWorld, 0) == 1,
              "Small active batches must merge into the same deferred parent");
    }
    until([&] {
        stamps = store->readStamps(keys);
        return stamps[1] != oldRoot && store->deferredCoarseCount(kWorld, 0) == 0;
    }, "Idle timer did not publish the full pyramid without another sample");
    // Keep accepting another small write well within each idle interval.
    const auto idleRoot = stamps[1];
    const auto start = std::chrono::steady_clock::now();
    int revision = 5;
    auto previousWrite = start;
    for (; stamps[1] == idleRoot && std::chrono::steady_clock::now() - start < 3s; ++revision) {
        const auto oldLeaf = stamps[0];
        paint(revision, revision % 2 ? "minecraft:gold_block" : "minecraft:iron_block");
        until([&] {
            stamps = store->readStamps(keys);
            return stamps[0] != oldLeaf;
        }, "Continuous small write did not update leaf");
        const auto now = std::chrono::steady_clock::now();
        check(now - previousWrite < 500ms, "Continuous deadline test lost its input cadence");
        previousWrite = now;
    }
    check(stamps[1] != idleRoot && std::chrono::steady_clock::now() - start >= 1900ms,
          "Maximum age must force a commit during continuous writes");
    until([&] { return store->deferredCoarseCount(kWorld, 0) == 0; },
          "Expected the continuous-write group to settle");
    // Read after observing the commit: the two queries use separate read transactions.
    const auto settledRoot = store->readStamps(keys)[1];
    paint(revision, "minecraft:emerald_block");
    until([&] { return store->deferredCoarseCount(kWorld, 0) == 1; }, "Close fixture did not leave a deferred parent");
    check(store->readStamps(keys)[1] == settledRoot, "Close fixture flushed before the close");
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "Closing did not drain deferred coarse work");
    check(store->readStamps(keys)[1] != settledRoot && store->deferredCoarseCount(kWorld, 0) == 0,
          "Close lost LOD9 after the dirty input queue was empty");
    std::cout << "PASS deferred small writes coalesce and publish LOD9 on cold start, idle, maximum age and close\n";
}

void writeSurveyFixture(const fs::path& world, std::vector<horizon::tests::Entry> records,
                        bool incompleteWal = false) {
    using namespace horizon::tests;
    const auto db = world / "db";
    fs::create_directories(db);
    Bytes current;
    append(current, "MANIFEST-000001\n");
    save(db / "CURRENT", current);
    std::ranges::sort(records, {}, &Entry::key);
    Bytes file;
    std::vector<Entry> blocks;
    constexpr std::size_t blockSize = 73; // Intentionally splits tiles across compressed blocks.
    for (std::size_t i = 0; i < records.size(); i += blockSize) {
        const auto count = std::min(blockSize, records.size() - i);
        std::vector<Entry> part(records.begin() + i, records.begin() + i + count);
        const auto handle = addBlock(file, restartBlock(part), blocks.size() % 2 == 0 ? 2 : 4);
        blocks.push_back({part.back().key, handle});
    }
    const auto meta = addBlock(file, restartBlock({}), 0);
    const auto index = addBlock(file, restartBlock(std::move(blocks)), 0);
    const auto footer = file.size();
    append(file, meta);
    append(file, index);
    file.resize(footer + 40);
    little(file, 0xdb4775248b80fb57ULL);
    save(db / "000003.ldb", file);
    Bytes manifest, edit{2, 10};
    newFile(edit, 3, file.size());
    logRecord(manifest, edit);
    save(db / "MANIFEST-000001", manifest);
    if (incompleteWal) save(db / "000010.log", {0xff});
}

void testStreamingSurveySlices(const fs::path& path) {
    using namespace horizon::tests;
    using namespace horizon::leveldb_importer;
    std::vector<Entry> records;
    for (int x = -20; x < 20; ++x)
        for (int z = -10; z < 10; ++z)
            for (int lane = 0; lane < 4; ++lane)
                records.push_back(internal(chunkKey(2 * x + (lane & 1), 2 * z + (lane >> 1), 0), 1,
                                           uniform(9, 0, "minecraft:stone")));
    const auto world = path / "source";
    writeSurveyFixture(world, records);
    const auto noStaging = [&] {
        for (const auto& entry : fs::directory_iterator(path))
            check(!entry.path().filename().string().starts_with(".horizon-import-"),
                  "Streaming survey staged SQLite on disk");
    };
    ImportOptions opts;
    opts.worldDir = world;
    opts.outDb = path / "survey.mdb";
    opts.worldHash = kWorld;
    opts.maxRadiusChunks = 64;
    const TileKey excluded{kWorld, 0, 0, -2, 3};
    opts.skipTile = [&](TileKey key) { return key == excluded; };
    std::unordered_set<TileKey, TileKeyHash> delivered;
    opts.streamSurveySections = [&](auto&& sections, std::stop_token, std::optional<TileKey> surveyed) {
        noStaging();
        check(surveyed && *surveyed != excluded && delivered.insert(*surveyed).second && sections.size() == 4,
              "Slice split, duplicated or skipped a selected 2x2 tile");
        for (const auto& section : sections)
            check(lod0KeyForChunk(kWorld, 0, section.chunkX, section.chunkZ) == *surveyed,
                  "Tile contained a section from a different coordinate or parity lane");
    };
    const auto result = importBedrockWorld(opts);
    const auto plain = BedrockLevelDb(world / "db").forEachSubChunk([](const auto&) { return true; });
    check(delivered.size() == 799 && result.decodedSubChunks == 3196 && result.streamedSlices == 2 &&
              result.peakSliceColumns == 3072 && result.levelDb.zlibBlocks == plain.zlibBlocks &&
              result.levelDb.zlibRawBlocks == plain.zlibRawBlocks,
          "Streaming slices must reuse compressed blocks across parity lanes and window boundaries");
    noStaging();

    const auto unhealthy = path / "unhealthy";
    records.resize(4);
    // All remaining records belong to a single tile. A failed record must prevent
    // a healthy marker even though the other columns are still usable.
    auto broken = records.back().key;
    broken.resize(broken.size() - 8);
    records.back() = internal(std::move(broken), 2, {0xff});
    writeSurveyFixture(unhealthy, records);
    opts.worldDir = unhealthy;
    bool deliveredPartial = false;
    opts.streamSurveySections = [&](auto&& sections, std::stop_token, std::optional<TileKey> surveyed) {
        check(sections.size() == 3 && !surveyed, "Bad subchunk was marked as a complete survey");
        deliveredPartial = true;
    };
    const auto partial = importBedrockWorld(opts);
    check(deliveredPartial && partial.skippedSubChunks + partial.failedSubChunks == 1, "Bad tile was not tested");
    records.back().value = uniform(9, 0, "minecraft:stone");
    writeSurveyFixture(unhealthy, records, true);
    deliveredPartial = false;
    opts.streamSurveySections = [&](auto&& sections, std::stop_token, std::optional<TileKey> surveyed) {
        check(sections.size() == 4 && !surveyed, "Incomplete WAL allowed a healthy survey marker");
        deliveredPartial = true;
    };
    const auto tail = importBedrockWorld(opts);
    check(deliveredPartial && tail.levelDb.incompleteWalTails == 1, "WAL tail fixture failed");
    std::cout << "PASS streaming survey: 799 signed tiles in two slices, each compressed block read once, no staging SQLite\n";
}

void testPersistentSurveySkip(const fs::path& path) {
    using namespace horizon::tests;
    using namespace horizon::lod::v2;
    const auto world = path / "source";
    const auto recordsAt = [](int x, std::string_view material) {
        std::vector<Entry> records;
        for (int lane = 0; lane < 4; ++lane)
            records.push_back(internal(chunkKey(x + (lane & 1), lane >> 1, 0), 1, uniform(9, 0, material)));
        return records;
    };
    writeSurveyFixture(world, recordsAt(0, "minecraft:stone"));
    WorldSessionConfig cfg;
    cfg.dbPath = path / "cache.mdb";
    cfg.worldHash = kWorld;
    cfg.worldEpoch = 62;
    cfg.lodRadiusChunks = 16;
    cfg.sectionRange = SectionRange{0, 0};
    cfg.singleplayerWorldDir = world;
    cfg.enableSavedDemandImport = false;
    cfg.nodeOutput = [](auto, auto, auto*, const auto&, const auto&) { return true; };
    LodEngine engine([](auto, auto) { return true; });
    const auto open = [&] {
        until([&] { return engine.openWorld(cfg); }, "Open persisted survey fixture");
        until([&] { return engine.updateCamera({.epoch = cfg.worldEpoch, .y = 8}); }, "Start persisted survey");
    };
    auto store = NodeStore::openShared(cfg.dbPath);
    const TileKey first{kWorld, 0, 0, 0, 0}, second{kWorld, 0, 0, 4, 0};
    const auto leaf = [](TileKey tile) { return NodeKey{tile.worldHash, tile.dimension, 0, tile.tileX, 0, tile.tileZ}; };
    const auto material = [&](TileKey tile) {
        const auto node = store->get(leaf(tile));
        return node ? node->materialPalette.at(node->at(0, 0, 0).materialId) : std::string{};
    };
    open();
    until([&] { return engine.stats().scannedSectors && store->surveyedTiles(kWorld, 0) == std::vector{first}; },
          "Cold survey did not persist healthy tile");
    check(material(first) == "minecraft:stone", "Initial survey did not store its terrain");
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "Close initial survey");
    store.reset();

    auto updated = recordsAt(0, "minecraft:sand");
    auto fresh = recordsAt(8, "minecraft:dirt");
    std::move(fresh.begin(), fresh.end(), std::back_inserter(updated));
    writeSurveyFixture(world, std::move(updated));
    ++cfg.worldEpoch;
    store = NodeStore::openShared(cfg.dbPath);
    open();
    until([&] { return engine.stats().scannedSectors && store->surveyedTiles(kWorld, 0).size() == 2; },
          "Reopened survey did not add the new tile");
    check(material(first) == "minecraft:stone" && material(second) == "minecraft:dirt",
          "Reopened survey reread a marked tile or skipped a new tile");
    engine.refreshNearby(cfg.worldEpoch);
    until([&] { return material(first) == "minecraft:sand" && store->surveyedTiles(kWorld, 0).size() == 2; },
          "Explicit refresh did not bypass the surveyed tile marker");
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "Close refreshed world");
    std::cout << "PASS persisted healthy survey skipped on reopen, new tile loaded, refresh bypassed marker\n";
}

void testSurveyAndSavedDemandBudget(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto world = path / "source";
    writeWorld(world, false);
    WorldSessionConfig cfg;
    cfg.dbPath = path / "cache.mdb";
    cfg.singleplayerWorldDir = world;
    cfg.worldEpoch = 7;
    cfg.worldHash = kWorld;
    cfg.lodRadiusChunks = 32;
    cfg.sectionRange = SectionRange{-4, 1};
    cfg.nodeOutput = [](auto, auto, auto*, const auto&, const auto&) { return true; };
    std::vector<NodeKey> requests;
    for (int x = 3; x < 8; ++x) for (int z = 2; z < 6; ++z)
        requests.push_back({kWorld, 0, 0, x, 0, z});
    // 连续反馈不能代替队列重排；只发送一次，超过 64 列仍须交付后续批次。
    cfg.nodeRequests = [&](auto) { return std::exchange(requests, {}); };
    std::atomic_uint reported{}, scans{};
    cfg.savedColumnsWithoutRecords = [&](auto, auto, auto columns) {
        reported += static_cast<unsigned>(columns.size());
    };
    cfg.log = [&](std::string_view line) {
        if (line.starts_with("scan finished")) ++scans;
    };
    LodEngine engine([](auto, auto) { return true; });
    until([&] { return engine.openWorld(cfg); }, "Open survey retry fixture");
    until([&] { return engine.updateCamera({7, 0, 0, 8, 0, 0}); }, "Activate survey retry fixture");
    until([&] { return reported.load() == 80 && scans.load() >= 2; }, "Budget remainder or incomplete survey retry was lost");
    check(engine.stats().scannedSectors == 0, "Survey with unsupported or corrupt records must remain incomplete");
}

void testV2NearbyImport(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto world = path / "source";
    writeWorld(world, false);
    WorldSessionConfig cfg;
    cfg.worldEpoch = 5;
    cfg.worldHash = kWorld;
    cfg.dbPath = path / "cache.mdb";
    cfg.singleplayerWorldDir = world;
    cfg.lodRadiusChunks = 32;
    cfg.nodeOutput = [](auto, auto, auto*, const auto&, const auto&) { return true; };
    const NodeKey near{kWorld, 0, 0, -1, -2, 0}, far{kWorld, 0, 0, 0, -1, 0};
    const NodeKey absentLeaf{kWorld, 0, 0, 0, -1, 1};
    cfg.nodeRequests = [&](auto) { return std::vector{far, absentLeaf}; };
    std::atomic_bool nearPass{}, prioritized{}, missingReported{}, invalidMissing{};
    cfg.savedColumnsWithoutRecords = [&](auto epoch, auto dim, auto columns) {
        if (epoch != 5 || dim != 0 || columns.size() > 16 ||
            std::ranges::find(columns, std::pair{1, 1}) != columns.end() ||
            std::ranges::find(columns, std::pair{1, 2}) != columns.end()) invalidMissing = true;
        if (std::ranges::find(columns, std::pair{0, 2}) != columns.end()) missingReported = true;
    };
    cfg.log = [&](std::string_view line) {
        if (line.starts_with("nearby ready tiles=1 ")) nearPass = true;
        if (line.starts_with("saved demand columns=")) prioritized = !nearPass;
    };
    const auto store = NodeStore::openShared(cfg.dbPath);
    LodEngine engine([](auto, auto) { return true; });
    until([&]{ return engine.openWorld(cfg); }, "Opening saved-demand v2 survey");
    until([&]{ return engine.updateLoadedChunks(5, LoadedChunks{{1, 2}}); }, "Mark unsaved column already loaded by host");
    until([&]{ return engine.stats().loadedChunks == 1; }, "Observe host loaded-column update before demand");
    // The wider requested leaf straddles the existing nearby survey's first-pass boundary.
    until([&]{ return engine.updateCamera({5, 0, -192, 64, 0, 0}); }, "Starting saved-demand v2 survey");
    until([&]{ return prioritized && nearPass && store->contains(near) && store->contains(far); },
          "Saved demand did not run ahead of the nearby and wider v2 survey");
    until([&]{ return missingReported.load(); }, "Exact saved miss was not reported to the session consumer");
    check(!invalidMissing, "Saved miss evidence included a present column or wrong session");
    check(!engine.wasGenerated(5, 0, {1,1}) && !engine.wasGenerated(5, 0, {0,1}),
          "Saved or absent columns changed generation provenance");
    const auto oldLeafRevision = store->get(near)->revision;
    until([&]{ return engine.requestCacheMaintenance(5, CacheAction::ClearDimension); }, "Queue saved-world clear");
    until([&]{
        const auto node = store->get(near);
        return engine.cacheStatus(5).state == CacheState::Cleared && node && node->revision > oldLeafRevision &&
               store->contains(far);
    }, "Saved-data survey did not restart after clearing the dimension");
    std::cout << "PASS v2 demand-first LevelDB import and wider survey boundary\n";
}

void testDimensionMaintenance(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto store = NodeStore::openShared(path);
    auto sample = section(0, 0, 0, "minecraft:stone");
    const std::array<const SubChunkSnapshot*, 1> sections{&sample};
    const std::array<std::array<int, 2>, 1> columns{{{0, 0}}};
    for (int dim : {0, 1}) store->ingest(kWorld, dim, sections, columns);
    std::atomic_uint deliveries{}, retired{}, recaptures{};
    std::atomic_bool allowRetirement{};
    WorldSessionConfig cfg;
    cfg.dbPath = path;
    cfg.worldEpoch = 42;
    cfg.worldHash = kWorld;
    cfg.sectionRange = SectionRange{0, 0};
    cfg.meshOutput = [&](auto, NodeKey key, const NodeQuadMesh* mesh, auto, const auto&) {
        if (key.lod == kMaxNodeLod) {
            if (mesh) ++deliveries;
            else if (!allowRetirement) return false;
            else ++retired;
        }
        return true;
    };
    cfg.dimensionCleared = [&](auto) { ++recaptures; };
    LodEngine engine([](auto, auto) { return false; });
    check(!engine.requestCacheMaintenance(42, CacheAction::ClearDimension), "Accepted clear without session");
    until([&] { return engine.openWorld(cfg); }, "Open maintenance test");
    until([&] { return engine.cacheStatus(42).state == CacheState::Idle; }, "World summary unavailable");
    until([&] { return engine.updateCamera({.epoch=42}); }, "Maintenance camera");
    until([&] { return deliveries.load() > 0; }, "Initial root missing");
    check(!engine.requestCacheMaintenance(41, CacheAction::ClearDimension), "Accepted stale epoch");
    const auto before = deliveries.load();
    until([&] { return engine.requestCacheMaintenance(42, CacheAction::RebuildCoarse); }, "Queue rebuild");
    until([&] { return engine.cacheStatus(42).state == CacheState::Rebuilt && deliveries > before; },
          "Rebuilt root not delivered");
    check(engine.cacheStatus(42).leaves == 1 && engine.wasGenerated(42, 0, {0, 0}), "Rebuild lost leaf or receipt");
    until([&] { return engine.requestCacheMaintenance(42, CacheAction::ClearDimension); }, "Queue clear");
    until([&] { return recaptures.load() && engine.cacheStatus(42).nodes == 0; }, "Clear did not commit");
    check(engine.cacheStatus(42).busy() && !engine.requestCacheMaintenance(42, CacheAction::RebuildCoarse),
          "Clear must stay busy while GPU removals are backpressured");
    std::vector pendingColumn{sample};
    check(!engine.submitGeneratedColumn(42, 0, 10, pendingColumn, std::make_shared<std::atomic_uint>()),
          "Generation overlapped dimension maintenance");
    check(engine.cacheStatus(42).nodes == 0 && !engine.wasGenerated(42, 0, {0, 0}) &&
          recaptures == 1 && store->generated(kWorld, 1, 0, 0), "Clear scope, callback or snapshot is wrong");
    allowRetirement = true;
    until([&] { return retired.load() && !engine.stats().activeTiles && engine.cacheStatus(42).state == CacheState::Cleared; },
          "GPU removal was lost under backpressure");
    const auto cleared = deliveries.load();
    submit(engine, 42, 1, section(0, 0, 0, "minecraft:sand"));
    until([&] { return deliveries > cleared && engine.cacheStatus(42).leaves == 1; }, "Live recapture after clear");
    engine.closeWorld();
    check(engine.cacheStatus(42).state == CacheState::NoSession, "Leaked closed session into the menu");
    std::cout << "PASS background cache rebuild, reupload, clear, GPU retirement and live recapture\n";
}

void testBoundedV2Open(const fs::path& path) {
    std::uint64_t expectedReads{},expectedBytes{};
    for (int pass=0;pass<2;++pass) {
        {
            NodeStore seed(path);
            std::vector<SubChunkSnapshot> sections;
            if (!pass) sections.push_back(section(0,0,0,"minecraft:stone"));
            else for (int i=0;i<64;++i) sections.push_back(section((i+10)*1024,0,0,"minecraft:stone"));
            std::vector<const SubChunkSnapshot*> refs;
            for (const auto& s : sections) refs.push_back(&s);
            seed.ingest(kWorld,0,refs);
        }
        auto store=NodeStore::openShared(path);
        WorldSessionConfig cfg;
        cfg.worldHash=kWorld; cfg.worldEpoch=1; cfg.dbPath=path; cfg.lodRadiusChunks=16;
        cfg.nodeOutput=[](auto,auto,auto*,const auto&,const auto&){return true;};
        {
            LodEngine engine([](auto,auto){return false;});
            until([&]{return engine.openWorld(cfg);},"v2 cold open");
            until([&]{return engine.stats().worldEpoch==1;},"v2 cold open completion");
            check(store->readStats().pointReads==0,"Cold open read terrain before first camera");
            until([&]{return engine.updateCamera({.epoch=1,.dimension=0});},"Cold camera");
            until([&]{return engine.stats().activeTiles==1;},"Expected one cached root");
        }
        const auto io=store->readStats();
        if (!pass) {expectedReads=io.pointReads; expectedBytes=io.compressedBytes;}
        check(io.pointReads==expectedReads && io.compressedBytes==expectedBytes,"Cold first view scaled with distant archive size");
        std::cout<<"PASS v2 cold open nodes="<<store->count()<<" payloadReads="<<io.pointReads
                 <<" compressedBytes="<<io.compressedBytes<<"\n";
    }
}

void testReuseOpenWorld(const fs::path& root) {
    fs::create_directories(root);
    const std::string source = "a234567892abcdef-1111111111111111.sqlite";
    const std::string target = "1234567890abcdef-2222222222222222.sqlite";
    LodEngine engine([](auto,auto){ return true; });
    WorldSessionConfig cfg;
    cfg.dbPath = root / source;
    cfg.cacheIdentity = CacheIdentity{"Original","save/first",4242,1};
    cfg.worldHash = kWorld;
    cfg.worldEpoch = 1;
    cfg.sectionRange = SectionRange{0,0};
    until([&]{return engine.openWorld(cfg);},"Could not open source");
    auto receipt = std::make_shared<std::atomic_uint>(0);
    std::vector<SubChunkSnapshot> col{section(5,-3,0,"minecraft:stone")};
    until([&]{return engine.submitGeneratedColumn(1,0,1,col,receipt);},"Column not accepted");
    until([&]{return receipt->load()==1;},"Source was not committed");
    engine.closeWorld();
    cfg.dbPath = root / target;
    cfg.cacheIdentity = CacheIdentity{"Copy","save/copy",4242,1};
    cfg.worldHash = 0x1234567890abcdefULL;
    cfg.worldEpoch = 2;
    until([&]{return engine.openWorld(cfg);},"Could not open destination");
    until([&]{return engine.stats().worldEpoch==2;},"Destination not ready");
    auto operation = engine.manageCache(cfg.dbPath,true,[&]{copyCache(root,source,target);});
    check(engine.cacheReopenEpoch()==2,"Host did not receive the reopen request");
    ++cfg.worldEpoch;
    until([&]{return engine.openWorld(cfg);},"Reopen was rejected");
    operation.get();
    until([&]{return engine.wasGenerated(3,0,{5,-3});},"Copied coverage unavailable in the running save");
    check(engine.currentCache()==cfg.dbPath && !engine.wasGenerated(2,0,{5,-3}),"Stale epoch or source path after cache switch");
}

void testGeneratedColumn(const fs::path& path) {
    LodEngine engine([](auto, auto) { return true; });
    WorldSessionConfig config;
    config.dbPath = path;
    config.worldHash = kWorld;
    config.worldEpoch = 17;
    config.sectionRange = SectionRange{0, 0};
    until([&] { return engine.openWorld(config); }, "Generation open contention");
    auto committed = std::make_shared<std::atomic_uint>(0);
    for (int x = -2; x < 0; ++x) {
        std::vector<SubChunkSnapshot> column{section(x, -1, 0, "minecraft:grass_block")};
        column[0].skyLight.fill(0);
        column[0].mainLayer[SubChunkSnapshot::blockIndex(1,3,0)] = 1;
        column[0].skyLight[SubChunkSnapshot::blockIndex(2,0,0)] = 9;
        column[0].materialPalette.emplace_back("minecraft:glass");
        column[0].mainLayer[SubChunkSnapshot::blockIndex(3,2,0)] = 2;
        column[0].materialPalette.emplace_back("minecraft:water");
        column[0].mainLayer[SubChunkSnapshot::blockIndex(4,1,0)] = 3;
        column[0].materialShapes.resize(4);
        for (const auto& [name,shape] : std::array<std::pair<const char*,std::uint8_t>,6>{{
            {"minecraft:snow_layer",1},{"minecraft:snow_layer",8},{"minecraft:oak_slab",4},
            {"minecraft:oak_stairs",0x80},{"minecraft:oak_fence",0x90},{"minecraft:glass_pane",0xd0}}}) {
            const auto id = static_cast<std::uint16_t>(column[0].materialPalette.size());
            column[0].materialPalette.emplace_back(name);
            column[0].materialShapes.push_back(shape);
            column[0].mainLayer[SubChunkSnapshot::blockIndex(id+1,2,0)] = id;
        }
        check(!engine.submitGeneratedColumn(16,0,1,column,committed) && column.size() == 1,
            "Old generation crossed a session boundary");
        until([&] { return engine.submitGeneratedColumn(17,0,1,column,committed); }, "Generated column rejected");
    }
    until([&] { return committed->load() == 2; }, "Two generated chunks sharing one tile were not committed");
    const TileDatabase disk(path, DatabaseMode::ReadOnly);
    auto tile = disk.getTile({kWorld,0,0,-1,-1});
    check(tile && !tile->columnSpans(512).empty() && !tile->columnSpans(528).empty(),
        "Generation progress advanced ahead of stored terrain");
    check(tile->columnSpans(512).front().skyLight == 15 && tile->columnSpans(513).front().skyLight == 0 &&
          tile->columnSpans(513).back().skyLight == 15 && tile->columnSpans(514).front().skyLight == 9,
          "Repair missing outdoor sky without lighting roofs from below or replacing native light");
    check(tile->columnSpans(515).front().skyLight == 15 && tile->columnSpans(516).front().skyLight == 14,
          "Missing sky under glass or shallow water was not recovered");
    for (unsigned x=5; x<=10; ++x)
        check(tile->columnSpans(512+x).front().skyLight == (x==6 ? 0 : 15),
            "Partial surfaces must transmit missing sky, a complete snow block must stop it");
    submit(engine, 17, 10, section(-2, -1, 0, "minecraft:diamond_block"));
    auto hasNewerMaterial = [&] {
        const auto latest = disk.getTile({kWorld,0,0,-1,-1});
        if (!latest || latest->columnSpans(512).empty()) return false;
        return latest->materialPalette[latest->columnSpans(512).front().materialId] == "minecraft:diamond_block";
    };
    until(hasNewerMaterial, "Newer live data did not reach disk");
    std::vector<SubChunkSnapshot> stale{section(-2, -1, 0, "minecraft:stone")};
    until([&] { return engine.submitGeneratedColumn(17,0,2,stale,committed); }, "Superseded column rejected");
    until([&] { return committed->load() == 3; }, "Superseded column lost its generation receipt");
    check(hasNewerMaterial(), "Superseded generation rolled back live terrain");
    check(engine.wasGenerated(17,0,{-1,-1}) && !engine.wasGenerated(17,0,{-1,-2}) &&
        !engine.wasGenerated(17,1,{-1,-1}), "Generation coverage leaked over a tile edge or dimension");
    engine.closeWorld();
    config.worldEpoch = 18;
    until([&] { return engine.openWorld(config); }, "Coverage reopen contention");
    until([&] { return engine.wasGenerated(18,0,{-2,-1}); }, "Generation coverage lost after reopening");
    check(!engine.wasGenerated(17,0,{-2,-1}), "Coverage from retired epoch was reused");
    for (int dimension : {1,2}) {
        engine.closeWorld();
        config.dimension = dimension;
        ++config.worldEpoch;
        config.sectionRange = SectionRange{0,1};
        until([&] { return engine.openWorld(config); }, "Dimension open contention");
        std::vector<SubChunkSnapshot> column{section(0,0,0,"minecraft:air"),section(0,0,1,"minecraft:stone")};
        column[0].materialPalette.emplace_back("minecraft:lava");
        const auto lamp = SubChunkSnapshot::blockIndex(7,15,7);
        column[0].mainLayer[lamp] = 1;
        column[0].blockLight[lamp] = 15;
        for (auto& sample : column) sample.skyLight.fill(0);
        auto receipt = std::make_shared<std::atomic_uint>(0);
        until([&] { return engine.submitGeneratedColumn(config.worldEpoch,dimension,3,column,receipt,true); }, "Unlit column rejected");
        until([&] { return receipt->load() == 1; }, "Dimension column did not commit");
        const auto lit = disk.getTile({kWorld,dimension,0,0,0});
        check(lit && std::ranges::any_of(lit->columnSpans(7*32+7), [](const auto& s) {
            return s.y0 == 16 && s.blockLight == 14 && s.skyLight == 0;
        }), "Local block light did not cross the section boundary in a skyless dimension");
    }
}

void testLive(const fs::path& path) {
    std::mutex mutex;
    TileKeys rendered;
    std::size_t removals{};
    std::int64_t outputEpoch{};
    LodEngine engine([&](std::int64_t epoch, auto changes) {
        std::lock_guard lock(mutex);
        outputEpoch = epoch;
        for (const auto& change : changes) {
            if (change.mesh) rendered.insert(change.key);
            else {
                rendered.erase(change.key);
                ++removals;
            }
        }
        return true;
    });
    WorldSessionConfig config;
    config.dbPath = path;
    config.worldEpoch = 1;
    config.worldHash = kWorld;
    config.sectionRange = SectionRange{-1, 0};
    auto camera = Camera{1, 0, 4, 70, 4, 0};
    until([&] { return engine.openWorld(config); }, "Open contention");
    until([&] { return engine.updateCamera(camera); }, "Camera contention");
    until([&] { return engine.updateLoadedChunks(1, {{0, 0}, {1, 1}}); }, "Loaded set contention");
    until([&] { return engine.stats().loadedChunks == 2; }, "Missing diagnostic loaded-chunk count");
    for (int z = 0; z < 2; ++z) {
        for (int x = 0; x < 2; ++x) {
            submit(engine, 1, 1, section(x, z, -1, "minecraft:deepslate"));
            submit(engine, 1, 2, section(x, z, 0, "minecraft:grass_block"));
        }
    }
    until([&] {
        std::lock_guard lock(mutex);
        return engine.stats().storedTiles == 5 && !rendered.empty();
    }, "Runtime tiles or the upload did not reach the worker");
    {
        const TileDatabase db(path, DatabaseMode::ReadOnly);
        for (std::uint8_t level = 0; level <= 4; ++level) {
            const auto tile = db.getTile({kWorld, 0, level, 0, 0});
            check(tile && !tile->spans.empty(), "Missing LOD in the live pyramid");
        }
        const auto tile = db.getTile({kWorld, 0, 0, 0, 0});
        for (const auto col : {0U, 16U, 512U, 528U}) {
            const auto spans = tile->columnSpans(col);
            check(spans.size() == 2 && spans.front().y0 == -16 && spans.back().y0 == 0 &&
                tile->coverage[col] == ColumnCoverage::Occupied, "2x2 or negative-Y assembly failed");
        }
    }
    camera.x = -12000;
    until([&] { return engine.updateCamera(camera); }, "Camera move contention");
    until([&] {
        std::lock_guard lock(mutex);
        return rendered.empty() && removals > 0;
    }, "Camera move did not evict GPU tiles");
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "World did not close");
    check(engine.stats().loadedChunks == 0, "Stale loaded-chunk count after close");
    config.worldEpoch = 2;
    camera = {2, 0, 4, 70, 4, 0};
    until([&] { return engine.openWorld(config); }, "Reopen contention");
    until([&] { return engine.updateCamera(camera); }, "Reopen camera contention");
    until([&] {
        std::lock_guard lock(mutex);
        return outputEpoch == 2 && !rendered.empty();
    }, "Stored world did not render after reopen");
    submit(engine, 2, 3, section(0, 0, 0, "minecraft:air"));
    until([&] {
        const TileDatabase db(path, DatabaseMode::ReadOnly);
        const auto tile = db.getTile({kWorld, 0, 0, 0, 0});
        return tile && tile->worldEpoch == 2 && tile->columnSpans(0).size() == 1;
    }, "Live edit did not remove old terrain");
    const TileDatabase db(path, DatabaseMode::ReadOnly);
    const auto tile = db.getTile({kWorld, 0, 0, 0, 0});
    check(tile->columnSpans(0).front().y0 == -16 && tile->columnSpans(16).size() == 2 &&
        db.getTile({kWorld, 0, 4, 0, 0})->worldEpoch == 2,
        "Dirty regeneration lost unobserved columns or failed to refresh ancestors");
}

void testEpochReopen(const fs::path& path) {
    std::mutex mutex;
    std::string error;
    std::array<std::pair<std::int64_t, int>, 5> rendered{};
    const auto output = [&](std::int64_t epoch, const std::vector<TileUpdate>& changes) {
        std::lock_guard lock(mutex);
        for (const auto& [key, mesh] : changes) {
            if (key.tileX == 0 && key.tileZ == 0 && mesh && !mesh->opaqueVertices.empty()) {
                const auto top = std::ranges::max_element(mesh->opaqueVertices, {}, &LodVertex::y);
                rendered.at(key.lod) = {epoch, top->y};
            }
        }
        return true;
    };
    const auto onError = [&](std::string_view message) {
        std::lock_guard lock(mutex);
        error = message;
    };
    const auto runSession = [&](LodEngine& engine, std::int64_t epoch, short editSection, int editChunkX) {
        WorldSessionConfig config;
        config.worldHash = kWorld;
        config.worldEpoch = epoch;
        config.dbPath = path;
        config.sectionRange = SectionRange{0, 2};
        until([&] { return engine.openWorld(config); }, "Could not open cross-epoch fixture");
        if (editSection == 0) {
            for (int z : {0, 2}) for (int x : {0, 2})
                submit(engine, epoch, 1, section(x, z, 0, "minecraft:stone"));
        } else {
            submit(engine, epoch, 1, section(editChunkX, 0, editSection, "minecraft:stone"));
        }
        const int topY = 16 * editSection + 1;
        for (std::uint8_t level = 1; level <= 4; ++level) {
            // 稀疏测试世界可能保留更粗的父页来覆盖缺失象限。
            const Camera camera{epoch, 0, -192.0 * (1 << (level - 1)), 64, 0, 0};
            until([&] { return engine.updateCamera(camera); }, "Camera update rejected");
            until([&] {
                std::lock_guard lock(mutex);
                if (!error.empty()) throw std::runtime_error(error);
                return engine.stats().storedTiles == 8 && std::ranges::any_of(rendered,
                    [&](const auto& tile) { return tile == std::pair{epoch, topY}; });
            }, "Edited parent geometry was not uploaded in the current epoch");
        }
        TileDatabase db(path, DatabaseMode::ReadOnly);
        for (std::uint8_t level = 1; level <= 4; ++level) {
            const auto parent = db.getTile({kWorld, 0, level, 0, 0});
            check(parent && parent->worldEpoch == epoch && !parent->spans.empty() &&
                std::ranges::max_element(parent->spans, {}, &HeightSpan::y1)->y1 == topY,
                "Refreshed parent epoch or geometry was not persisted");
        }
        for (int z : {0, 1}) for (int x : {0, 1}) {
            const auto child = db.getTile({kWorld, 0, 0, x, z});
            // Only the first edit's leaf is written in epoch 2. It remains so after restart.
            const auto storedEpoch = editSection > 0 && x == 0 && z == 0 ? 2 : 1;
            check(child && child->worldEpoch == storedEpoch, "Unexpected persisted sibling epoch");
        }
        check(engine.stats().worldEpoch == epoch, "Cross-epoch edit closed the active session");
        engine.closeWorld();
        until([&] { return engine.stats().worldEpoch == 0; }, "Cross-epoch session failed to close");
    };
    {
        LodEngine engine(output, onError);
        runSession(engine, 1, 0, 0);
        runSession(engine, 2, 1, 0);
    }
    {
        sqlite3* raw{};
        check(sqlite3_open(path.string().c_str(),&raw) == SQLITE_OK,"Opening coarse cache fixture");
        const std::unique_ptr<sqlite3,decltype(&sqlite3_close)> db(raw,sqlite3_close);
        check(sqlite3_exec(raw,"UPDATE tiles SET payload=x'00' WHERE lod>0",nullptr,nullptr,nullptr) == SQLITE_OK,
              "Invalidating coarse cache fixture");
    }
    {
        LodEngine engine(output,onError);
        WorldSessionConfig config;
        config.dbPath = path;
        config.worldHash = kWorld;
        config.worldEpoch = 3;
        until([&] { return engine.openWorld(config); }, "Opening coarse repair fixture");
        until([&] { return engine.updateCamera({3,0,-1536,64,0,0}); }, "Coarse repair camera");
        until([&] {
            std::lock_guard lock(mutex);
            return rendered[4] == std::pair<std::int64_t,int>{3,17};
        }, "Damaged coarse pyramid did not render from its existing leaves");
        const TileDatabase db(path,DatabaseMode::ReadOnly);
        for (std::uint8_t level=1;level<=4;++level)
            check(db.getTile({kWorld,0,level,0,0}).has_value(),"Coarse cache repair did not persist");
    }
    LodEngine restarted(output, onError);
    runSession(restarted, 1, 2, 2);
    std::lock_guard lock(mutex);
    check(error.empty(), "Unexpected engine error during cross-epoch reopen");
}

using Box = std::array<std::int64_t, 4>;

void testOrphanedCoarseTile(const fs::path& path) {
    LodTile tile;
    tile.key = {kWorld,0,4,0,0};
    tile.materialPalette.emplace_back("minecraft:stone");
    tile.coverage[0] = ColumnCoverage::Occupied;
    tile.spans.push_back({0,1,1,0,15,0,static_cast<std::uint8_t>(SpanFlags::Opaque),0});
    std::fill(tile.columnSpanOffset.begin()+1,tile.columnSpanOffset.end(),1);
    { TileDatabase db(path); db.putBatch(std::span{&tile,1}); }
    sqlite3* raw{};
    check(sqlite3_open(path.string().c_str(),&raw)==SQLITE_OK,"Open orphaned coarse fixture");
    const std::unique_ptr<sqlite3,decltype(&sqlite3_close)> handle(raw,sqlite3_close);
    check(sqlite3_exec(raw,"UPDATE tiles SET payload=x'00'",nullptr,nullptr,nullptr)==SQLITE_OK,"Damage orphan");
    {
        LodEngine engine([](auto,auto) { return true; });
        WorldSessionConfig cfg;
        cfg.dbPath = path;
        cfg.worldHash = kWorld;
        cfg.worldEpoch = 1;
        until([&] { return engine.openWorld(cfg); },"Open orphan fixture");
        until([&] { return engine.updateCamera({1,0,-1536,64,0,0}); },"Set orphan fixture camera");
        const TileDatabase observer(path,DatabaseMode::ReadOnly);
        until([&] { return observer.keys(kWorld,0,4).empty(); },"Unrecoverable parent still persisted without children");
    }
    check(TileDatabase(path,DatabaseMode::ReadOnly).stats().tileCount==0,"Orphan returned on reopen");
}

void testDistantBeacon(const fs::path& path) {
    std::atomic<int> beamQuads{-1};
    std::atomic<bool> correctPosition{false};
    LodEngine engine([&](std::int64_t,const std::vector<TileUpdate>& changes) {
        for (const auto& [key,mesh] : changes) {
            if (!mesh || key.lod != 4) continue;
            int count = 0;
            bool inBounds = true;
            for (const auto& v : mesh->waterVertices) {
                if (v.normal[3] >= 0) continue;
                ++count;
                inBounds &= v.x == 39 && v.z == 7;
            }
            correctPosition = inBounds;
            beamQuads = count / 4;
        }
        return true;
    });
    WorldSessionConfig config;
    config.dbPath = path;
    config.worldHash = kWorld;
    config.sectionRange = SectionRange{0,0};
    auto snap = section(2,0,0,"minecraft:gold_block");
    snap.materialPalette.insert(snap.materialPalette.end(),{"minecraft:beacon","minecraft:pink_stained_glass"});
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,1,7)] = 2;
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,3,7)] = 3;
    snap.materialPalette.emplace_back("minecraft:copper_grate");
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,4,7)] = 4;
    for (int epoch : {1,2}) {
        config.worldEpoch = epoch;
        beamQuads = -1;
        until([&] { return engine.openWorld(config); }, "Opening beacon fixture");
        until([&] { return engine.updateCamera({epoch,0,-1536,64,0,0}); }, "Distant beacon camera");
        if (epoch == 1) submit(engine,epoch,1,snap);
        until([&] { return beamQuads >= 16 && correctPosition; }, "Missing dyed LOD4 beam at its block position");
        beamQuads = -1;
        engine.reuploadVisibleTiles(epoch);
        until([&] { return beamQuads >= 16 && correctPosition; }, "Renderer reset did not re-upload resident tiles");
        if (epoch == 2) {
            snap.mainLayer[SubChunkSnapshot::blockIndex(7,0,7)] = kAirMaterialId;
            submit(engine,epoch,2,snap);
            until([&] { return beamQuads == 0; }, "Invalid pyramid left a distant beam behind");
        }
        engine.closeWorld();
        until([&] { return engine.stats().worldEpoch == 0; }, "Closing beacon fixture");
    }
}

void testDistantBamboo(const fs::path& path) {
    std::atomic<int> stalk{-1};
    LodEngine engine([&](auto,const std::vector<TileUpdate>& changes) {
        for (const auto& [key,mesh] : changes) {
            if (!mesh || key.lod != 4) continue;
            stalk = static_cast<int>(std::ranges::count_if(mesh->opaqueVertices,[](const auto& v) {
                return v.x == 39 && v.z == 7 && v.normal[3] == -64;
            }));
        }
        return true;
    });
    WorldSessionConfig config;
    config.dbPath = path;
    config.worldHash = kWorld;
    config.sectionRange = SectionRange{0,0};
    auto snap = section(2,0,0,"minecraft:stone");
    snap.materialPalette.emplace_back("minecraft:bamboo");
    snap.materialShapes = {0,0,bambooShape(true,"no_leaves")};
    const auto voxel = SubChunkSnapshot::blockIndex(7,1,7);
    snap.mainLayer[voxel] = 2;
    for (int epoch : {1,2,3}) {
        if (epoch == 2) {
            sqlite3* db{};
            check(sqlite3_open(path.string().c_str(),&db) == SQLITE_OK,"Open old bamboo index fixture");
            const auto result = sqlite3_exec(db,"DROP TABLE bamboo_tiles; PRAGMA user_version=16",nullptr,nullptr,nullptr);
            sqlite3_close(db);
            check(result == SQLITE_OK,"Prepare pre-bamboo cache");
        }
        config.worldEpoch = epoch;
        stalk = -1;
        until([&] { return engine.openWorld(config); }, "Open bamboo fixture");
        until([&] { return engine.updateCamera({epoch,0,-1536,64,0,0}); }, "Distant bamboo camera");
        if (epoch == 1) submit(engine,epoch,1,snap);
        until([&] { return stalk == 24; }, "Missing real block-size stalk after load or cache upgrade");
        if (epoch == 3) {
            snap.mainLayer[voxel] = kAirMaterialId;
            submit(engine,epoch,2,snap);
            until([&] { return stalk == 0; }, "Removed bamboo persisted on the distant mesh");
        }
        engine.closeWorld();
        until([&] { return engine.stats().worldEpoch == 0; }, "Close bamboo fixture");
    }
}

Box bounds(const TileKey& tile) {
    const auto size = tileBlockSize(tile.lod);
    return {tile.tileX * size, tile.tileZ * size, (tile.tileX + 1) * size, (tile.tileZ + 1) * size};
}

void testExploredIsland() {
    TileKeys available, expected;
    // The explored 12x12 chunks straddle four LOD4 roots.
    for (int z = -3; z < 3; ++z) {
        for (int x = -3; x < 3; ++x) {
            TileKey key{kWorld, 0, 0, x, z};
            expected.insert(key);
            for (;;) {
                available.insert(key);
                if (key.lod == 4) break;
                ++key.lod;
                key.tileX = key.tileX / 2 - (key.tileX % 2 < 0);
                key.tileZ = key.tileZ / 2 - (key.tileZ % 2 < 0);
            }
        }
    }
    expected.erase({kWorld, 0, 0, 0, 0});
    const LoadedChunks loaded{{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    const auto containsLeaf = [](const TileKey& tile, const TileKey& leaf) {
        const auto scale = 1 << tile.lod;
        return leaf.tileX >= tile.tileX * scale && leaf.tileX < (tile.tileX + 1) * scale &&
               leaf.tileZ >= tile.tileZ * scale && leaf.tileZ < (tile.tileZ + 1) * scale;
    };
    const auto coversLeaf = [&](const auto& tiles, const TileKey& leaf) {
        return std::ranges::any_of(tiles, [&](const auto& tile) { return containsLeaf(tile, leaf); });
    };
    for (const auto distance : {80.0F, 256.0F}) {
        const Camera camera{1, 0, 8, 70, 8, distance};
        const LodScheduler scheduler;
        const auto cut = scheduler.select(camera, kWorld, 16, 1536, loaded, available);
        const TileKey native{kWorld, 0, 0, 0, 0};
        check(std::ranges::all_of(expected, [&](const auto& leaf) {
            return std::ranges::count_if(cut, [&](const auto& tile) { return containsLeaf(tile, leaf); }) == 1;
        }) && std::ranges::none_of(cut, [&](const auto& tile) { return containsLeaf(tile, native); }),
            "Partial exploration lost terrain coverage or overlapped native terrain");
        const auto limited = scheduler.select(camera, kWorld, 16, 8, loaded, available);
        check(!limited.empty() && limited.size() <= 8 &&
            std::ranges::none_of(limited, [&](const auto& tile) { return containsLeaf(tile, native); }),
            "GPU budget reintroduced a tile into the vanilla safety region");
    }
    auto expanded = loaded;
    for (int z = 0; z < 2; ++z) {
        for (int x = 2; x < 4; ++x) expanded.insert({x, z});
    }
    const LodScheduler scheduler;
    const auto seam = scheduler.select({1, 0, 8, 70, 16, 81}, kWorld, 16, 1536, expanded, available);
    const auto waterOverlap = scheduler.select({1, 0, 8, 70, 16, 81, 1.36F, true},
        kWorld, 16, 1536, expanded, available);
    const TileKey edgeLeaf{kWorld, 0, 0, 1, 0};
    check(coversLeaf(waterOverlap, edgeLeaf),
        "Classic MSAA lost the surface in front of distant underwater terrain");
    check(!coversLeaf(seam, edgeLeaf),
        "A fully loaded tile 56 blocks from the camera escaped RD5 safe-zone suppression");
    const auto diagonal = scheduler.select({1, 0, 8, 70, 0, 80}, kWorld, 16, 1536, expanded, available);
    check(coversLeaf(diagonal, edgeLeaf),
        "Circular safe zone incorrectly removed a diagonal edge tile");
    const TileKey outside{kWorld,0,0,12,0};
    check(scheduler.select({1,0,0,64,0,0},kWorld,16,1536,{},TileKeys{outside}).empty(),
        "A short menu radius selected terrain outside the requested distance");
    const TileKey edge{kWorld, 0, 0, 7, 0};
    const TileKeys distantPatch{edge, {kWorld, 0, 1, 3, 0}, {kWorld, 0, 2, 1, 0}, {kWorld, 0, 3, 0, 0}};
    check(coversLeaf(scheduler.select({1, 0, 0, 70, 0, 256}, kWorld, 16, 1536, {}, distantPatch), edge),
        "The LOD radius cap prevented refinement within vanilla render distance plus 32");
}

void testScheduler() {
    TileKeys available;
    for (std::uint8_t level = 0; level <= 4; ++level) {
        const auto range = 128 >> level;
        for (int z = -range; z < range; ++z) {
            for (int x = -range; x < range; ++x) available.insert({kWorld, 0, level, x, z});
        }
    }
    const Camera camera{1, 0, -39, 70, 83, 128};
    const LodScheduler scheduler;
    const auto cut = scheduler.select(camera, kWorld, 64, 10000, {}, available);
    LoadedChunks highDistanceLoaded;
    for (int z = -72; z <= 72; ++z) for (int x = -72; x <= 72; ++x)
        if (x*x + z*z <= 72*72) highDistanceLoaded.insert({x,z});
    const auto highDistance = scheduler.select({1,0,0,70,0,1152}, kWorld, 128, 1536, highDistanceLoaded, available);
    for (int z : {-1800,0,1800}) for (int x : {-1800,0,1800}) {
        if (!x && !z) continue;
        check(std::ranges::any_of(highDistance, [&](const auto& key) {
            const auto span = tileBlockSize(key.lod);
            return x >= key.tileX*span && x < (key.tileX+1)*span &&
                   z >= key.tileZ*span && z < (key.tileZ+1)*span;
        }), "High native distance exhausted the tile budget before covering the horizon");
    }
    auto zoomed = camera;
    zoomed.verticalProjectionScale = 2;
    const auto zoomCut = scheduler.select(zoomed, kWorld, 64, 10000, {}, available);
    const TileKey building{kWorld, 0, 0, 11, 2};
    check(std::ranges::find(zoomCut, building) != zoomCut.end() && std::ranges::find(cut, building) == cut.end(),
          "Increasing the projected footprint must retain one-block detail at the building");
    zoomed.verticalProjectionScale = 14;
    zoomed.forwardX = 1;
    const TileKey scopeTarget{kWorld, 0, 0, 27, 2};
    const auto aimed = scheduler.select(zoomed, kWorld, 64, 1500, {}, available);
    zoomed.forwardX = -1;
    const auto turned = scheduler.select(zoomed, kWorld, 64, 1500, {}, available);
    check(std::ranges::find(aimed, scopeTarget) != aimed.end() &&
          std::ranges::find(turned, scopeTarget) == turned.end() && aimed.size() <= 1500,
          "A spyglass turn must move block detail to the aimed building within the same tile budget");
    zoomed.y = 400;
    zoomed.forwardY = -1;
    zoomed.forwardX = 0;
    const auto down = scheduler.select(zoomed,kWorld,64,1500,{},available);
    zoomed.forwardX = 0.035F;
    const auto almostDown = scheduler.select(zoomed,kWorld,64,1500,{},available);
    check(std::ranges::find(down,scopeTarget) == down.end() &&
          std::ranges::find(almostDown,scopeTarget) == almostDown.end() &&
          std::ranges::find(down,TileKey{kWorld,0,0,-2,2}) != down.end(),
          "Looking straight down must preserve the ground and exclude the distant horizontal spyglass target");
    const TileKey remote{kWorld,0,0,85,4};
    const auto detailed = scheduler.select(camera,kWorld,256,1536,{},available,available);
    check(std::ranges::find(detailed,remote) == detailed.end() &&
          std::ranges::find(detailed,TileKey{kWorld,0,0,-2,2}) != detailed.end(),
          "Remote detail markers must not displace the camera tile under a tight budget");
    std::array<bool, 5> levels{};
    std::int64_t area{};
    for (std::size_t i = 0; i < cut.size(); ++i) {
        const auto a = bounds(cut[i]);
        levels[cut[i].lod] = true;
        area += (a[2] - a[0]) * (a[3] - a[1]);
        for (std::size_t j = 0; j < i; ++j) {
            const auto b = bounds(cut[j]);
            check(a[0] >= b[2] || b[0] >= a[2] || a[1] >= b[3] || b[1] >= a[3], "LOD cut overlaps");
        }
    }
    check(std::ranges::all_of(levels, [](bool present) { return present; }) && area == 2560LL * 2560,
        "Aligned LOD rings have a gap or omit a level");
    const TileKey center{kWorld, 0, 0, -2, 2};
    check(std::ranges::find(cut, center) != cut.end(), "Expected nearby LOD0");
    const LoadedChunks loaded{{-4, 4}, {-3, 4}, {-4, 5}, {-3, 5}};
    const auto hostCut = scheduler.select(camera, kWorld, 64, 10000, loaded, available);
    check(hostCut.size() + 1 == cut.size() && std::ranges::find(hostCut, center) == hostCut.end(),
        "Vanilla safe zone did not suppress a fully loaded LOD0");
    available.erase(center);
    const auto fallback = scheduler.select(camera, kWorld, 64, 10000, {}, available);
    check(fallback.size() + 3 == cut.size() &&
        std::ranges::find(fallback, TileKey{kWorld, 0, 1, -1, 1}) != fallback.end(),
        "An available parent must replace an incomplete group without overlapping the siblings");
    const TileKey sparseParent{kWorld, 0, 1, 0, 0};
    const TileKey sparseChild{kWorld, 0, 0, 1, 1};
    const Camera sparseCamera{.x = 0, .z = 0, .vanillaRenderDistanceBlocks = 256};
    check(scheduler.select(sparseCamera, kWorld, 64, 100, {}, {sparseParent, sparseChild}) == std::vector{sparseParent},
          "Sparse cache must keep coarse fallback rather than punch holes");
    const LoadedChunks nativeSibling{{0,0}, {1,0}, {0,1}, {1,1}};
    check(scheduler.select(sparseCamera, kWorld, 64, 100, nativeSibling, {sparseParent, sparseChild}) == std::vector{sparseChild},
          "Fallback must not refill an intentionally suppressed native quadrant");
    const TileKey onlyParent{kWorld, 0, 4, -1, 0};
    check(scheduler.select(camera, kWorld, 64, 10, {}, {onlyParent}) == std::vector{onlyParent},
        "A coarse-only cache lost its fallback");
    check(scheduler.select(camera, kWorld, 64, 10, {}, available).size() == 10, "Active limit was ignored");
    const TileKey parent{kWorld,0,1,10,10};
    std::vector<TileKey> fine;
    for (int z=20; z<22; ++z) for (int x=20; x<22; ++x) fine.push_back({kWorld,0,0,x,z});
    check(scheduler.initialCover(camera,fine,{parent}) == std::vector{parent}, "Distant complete area needs a coarse preview");
    auto diagonalCamera = camera;
    diagonalCamera.x = diagonalCamera.z = 592.0;
    diagonalCamera.vanillaRenderDistanceBlocks = 64.0;
    check(scheduler.initialCover(diagonalCamera,fine,{parent}) == std::vector{parent},
        "An available coarse preview just outside the circular native view must cover its corner");
    fine.pop_back();
    check(scheduler.initialCover(camera,fine,{parent}).empty(), "Preview must preserve gaps in a partial cut");

}

void testCutReplacement(const fs::path& path) {
    const TileKey parent{kWorld, 0, 4, 0, 0};
    {
        const auto snapshot = section(0, 0, 0, "minecraft:grass_block");
        auto tile = ingestTile({kWorld, 0, 0, 0, 0}, std::span{&snapshot, 1}, 1, 1, ColorLut{});
        auto pyramid = std::array{tile, tile, tile, tile, tile};
        pyramid[0].key = parent;
        for (int i = 0; i < 4; ++i) pyramid[i + 1].key = {kWorld, 0, 3, i % 2, i / 2};
        TileDatabase(path).putBatch(pyramid);
    }
    std::atomic_bool parentVisible{}, split{};
    LodEngine engine([&](auto, auto changes) {
        for (const auto& change : changes) {
            if (change.key != parent) continue;
            if (change.mesh) parentVisible = true;
            else {
                split = changes.size() == 5 && std::ranges::count_if(changes, [](const auto& item) {
                    return item.mesh && item.key.lod == 3;
                }) == 4;
            }
        }
        return true;
    });
    WorldSessionConfig config;
    config.dbPath = path;
    config.worldEpoch = 1;
    config.worldHash = kWorld;
    until([&] { return engine.openWorld(config); }, "Cut world open contention");
    until([&] { return engine.updateCamera({1, 0, -1500, 80, 100, 0}); }, "Far camera contention");
    until([&] { return parentVisible.load(); }, "Coarse tile did not stream in");
    until([&] { return engine.updateCamera({1, 0, -10, 80, 100, 0}); }, "Near camera contention");
    until([&] { return split.load(); }, "Parent removal and four child uploads were not atomic");
}

void testColdPartialTile(const fs::path& path) {
    const auto world = path / "partial-source";
    writeWorld(world);
    std::atomic_bool proceed{};
    LodEngine engine([](auto, auto) { return true; }, {}, [&] {
        while (!proceed) std::this_thread::sleep_for(1ms);
    });
    struct Release { std::atomic_bool& flag; ~Release() { flag = true; } } release{proceed};
    WorldSessionConfig config;
    config.worldEpoch = 41;
    config.worldHash = kWorld;
    config.dbPath = path / "cold-partial.sqlite";
    config.singleplayerWorldDir = world;
    until([&] { return engine.openWorld(config); }, "Cold world open stalled");
    until([&] { return engine.updateCamera({41,0,0,64,0,0}); }, "Cold camera stalled");
    submit(engine, 41, 1, section(-2,1,-2,"minecraft:moss_block"));
    until([&] { return engine.stats().storedTiles == 5; }, "Partial live tile did not reach the cache");
    proceed = true;
    const TileDatabase cache(config.dbPath,DatabaseMode::ReadOnly);
    until([&] {
        const auto tile = cache.getTile({kWorld,0,0,-1,0});
        if (!tile) return false;
        const auto live = tile->columnSpans(16*32);
        const auto saved = tile->columnSpans(16*32+16);
        return std::ranges::any_of(live,[&](const auto& span){return tile->materialPalette[span.materialId]=="minecraft:moss_block";}) &&
               std::ranges::any_of(saved,[&](const auto& span){return tile->materialPalette[span.materialId]=="minecraft:deepslate";});
    }, "First import left a hole beside a live chunk until the next world entry");
    engine.closeWorld();
}

void testImport(const fs::path& path) {
    const auto world = path / "source";
    writeWorld(world, false);
    const auto mtime = fs::last_write_time(world / "db" / "CURRENT");
    std::atomic_bool proceed{};
    LodEngine engine([](auto, auto) { return true; }, {}, [&] {
        // Let the live edit win before the background scanner reads its fixture.
        while (!proceed) std::this_thread::sleep_for(1ms);
    });
    struct ReleaseWorker {
        std::atomic_bool& flag;
        ~ReleaseWorker() { flag = true; }
    } release{proceed};
    WorldSessionConfig config;
    config.worldEpoch = 31;
    config.worldHash = kWorld;
    config.dbPath = path / "cache" / "import.sqlite";
    config.singleplayerWorldDir = world;
    until([&] { return engine.openWorld(config); }, "Import world open contention");
    until([&] { return engine.updateCamera({31, 0, 0, 64, 0, 0}); }, "Import camera contention");
    submit(engine, 31, 1, section(-1, 1, -2, "minecraft:moss_block"));
    until([&] { return engine.stats().storedTiles == 5; }, "Live edit stalled during background import");
    proceed = true;
    until([&] { return engine.stats().importedTiles == 1; }, "Background import did not merge a missing tile");
    const TileDatabase db(config.dbPath, DatabaseMode::ReadOnly);
    const auto live = db.getTile({kWorld, 0, 0, -1, 0});
    const auto imported = db.getTile({kWorld, 0, 0, 0, 0});
    check(live && live->materialPalette.at(1) == "minecraft:moss_block" && imported && !imported->spans.empty() &&
        db.getTile({kWorld, 0, 4, 0, 0}) && db.stats().tileCount == 10 &&
        fs::last_write_time(world / "db" / "CURRENT") == mtime && !fs::exists(world / "db" / "LOCK"),
        "Staged import overwrote live terrain, touched source or failed to build the pyramid");
    engine.refreshNearby(31);
    until([&] {
        auto refreshed = db.getTile(live->key);
        if (!refreshed || refreshed->revision <= live->revision) return false;
        for (const auto& span : refreshed->spans)
            if (refreshed->materialPalette[span.materialId] == "minecraft:moss_block") return true;
        return false;
    }, "Refreshing disk terrain discarded the current live edit");
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "Background import session did not close");
    config.worldEpoch = 32;
    until([&] { return engine.openWorld(config); }, "Import cache reopen contention");
    until([&] { return engine.updateCamera({32, 0, 0, 64, 0, 0}); }, "Import cache camera contention");
    until([&] { return engine.stats().storedTiles == 10 && engine.stats().activeTiles > 0; }, "Import cache did not reopen");
    check(!engine.stats().importedTiles, "Warm cache imported the same dimension again");
    check(!engine.setNodeStreamBudget(31,128u << 20), "Stale session changed stream budget");
    until([&]{return engine.setNodeStreamBudget(32,1024u << 20);}, "Could not grow a live stream budget");
    check(!engine.setRadius(31,32), "A stale settings window changed a new session");
    until([&]{return engine.setRadius(32,32);}, "Could not resize a live session");
    const auto oldRevision = db.getTile(imported->key)->revision;
    engine.refreshNearby(32);
    until([&] {
        auto reread = db.getTile(imported->key);
        return reread && reread->revision > oldRevision;
    }, "Nearby refresh did not reread an already-cached tile");
    check(engine.stats().worldEpoch == 32, "Changing radius reopened the world");
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "Warm cache did not close");
    config.worldEpoch = 33;
    config.dbPath = path/"partial.sqlite";
    TileDatabase(config.dbPath).putBatch(std::span{&*live,1});
    // A pre-1.0 cache has terrain rows but no biome migration table.
    sqlite3* oldCache{};
    const auto filename = config.dbPath.u8string();
    check(sqlite3_open(reinterpret_cast<const char*>(filename.c_str()), &oldCache) == SQLITE_OK,
        "Could not open legacy cache fixture");
    const auto dropped = sqlite3_exec(oldCache, "DROP TABLE biome_backfill", nullptr, nullptr, nullptr);
    sqlite3_close(oldCache);
    check(dropped == SQLITE_OK, "Could not prepare legacy schema");
    until([&] { return engine.openWorld(config); }, "Partial cache reopen failed");
    until([&] { return engine.updateCamera({33,0,5000,64,5000,0}); }, "Distant camera failed");
    until([&] { return engine.stats().scannedSectors == 1; }, "Empty sector never completed");
    until([&] { return engine.updateCamera({33,0,0,64,0,0}); }, "Teleport failed");
    until([&] { return engine.stats().importedTiles == 1; },
        "Teleport did not import missing terrain alongside the existing live tile");
    TileDatabase migrated(config.dbPath, DatabaseMode::ReadOnly);
    until([&] { return migrated.pendingBiomeBackfill(kWorld, 0).empty(); }, "Old cache biome backfill stalled");
    const auto upgraded = migrated.getTile(live->key);
    check(upgraded && upgraded->materialPalette == live->materialPalette &&
        upgraded->spans.size() == live->spans.size() &&
        std::ranges::any_of(upgraded->spans, [](const auto& span) { return span.biomeId != 0; }),
        "Biome migration lost live material or left unknown tint");
    std::cout << "PASS pre-1.0 cache biome backfill preserves live geometry and material\n";
}

void testBurst(const fs::path& path) {
    LodEngine engine([](auto, auto) { return true; });
    WorldSessionConfig config;
    config.worldEpoch = 77;
    config.worldHash = kWorld;
    config.dbPath = path;
    until([&] { return engine.openWorld(config); }, "Burst open failed");
    std::atomic_uint rejected{};
    std::vector<std::jthread> writers;
    for (int producer = 0; producer < 8; ++producer) {
        writers.emplace_back([&, producer] {
            for (int z = 0; z < 32; ++z)
                for (int x = 0; x < 32; ++x) {
                    if (!engine.submitSubChunk(77, 0, 1,
                                               section(x, z, static_cast<short>(producer), "minecraft:stone")))
                        ++rejected;
                }
        });
    }
    writers.clear();
    check(!rejected && !engine.stats().droppedSnapshots, "Concurrent burst rejected a section");
    engine.closeWorld();
    until([&] { return !engine.stats().queuedSnapshots && !engine.stats().worldEpoch; }, "Burst did not drain");
    const TileDatabase db(path, DatabaseMode::ReadOnly);
    const auto keys = db.keys(kWorld, 0, 0);
    check(keys.size() == 256, "Burst lost columns");
    for (const auto& key : keys) {
        const auto tile = db.getTile(key);
        for (auto col : {0U, 16U, 512U, 528U})
            check(tile->columnSpans(col).size() == 8, "Burst lost a revision");
    }
    std::cout << "PASS 8 producers, 8192 unique sections, 256 persisted LOD0 tiles, 0 rejected/dropped\n";
}

void testPalette(const ColorLut& colors) {
    const auto fallback = colors.lookup("unknown:missing").topLinear;
    auto path = fs::path(__FILE__).parent_path().parent_path() / "fixtures" / "m1_world_materials.txt";
    std::ifstream in(path);
    unsigned count{}, missing{};
    for (std::string line; std::getline(in, line);) {
        if (line.ends_with('\r')) line.pop_back();
        ++count;
        if (colors.lookup(line).topLinear == fallback) {
            ++missing;
            std::cerr << "Missing material " << line << '\n';
        }
    }
    check(count == 428 && missing == 0, "Real cache palette coverage failed");
}

void testResourceColors(const fs::path& root) {
    fs::create_directories(root / "textures" / "blocks");
    std::ofstream(root / "blocks.json") << R"({"fixture":{"textures":{"up":"red","side":"blue"}}})";
    std::ofstream(root / "textures" / "terrain_texture.json")
        << R"({"texture_data":{"red":{"textures":["textures/blocks/red"]},"blue":{"textures":{"path":"textures/blocks/blue"}}}})";
    // Two opaque pixels plus one transparent pixel. The arithmetic mean is in linear light.
    constexpr unsigned char png[] = {
        137, 80, 78, 71, 13,  10,  26,  10,  0,   0,  0,   13, 73, 72, 68, 82, 0,   0,   0,  3,   0,   0,   0,  1,  8,
        6,   0,  0,  0,  27,  224, 20,  180, 0,   0,  0,   16, 73, 68, 65, 84, 120, 156, 99, 248, 207, 192, 0,  68, 64,
        12,  36, 1,  28, 240, 3,   253, 81,  216, 89, 174, 0,  0,  0,  0,  73, 69,  78,  68, 174, 66,  96,  130};
    std::ofstream(root / "textures" / "blocks" / "red.png", std::ios::binary)
        .write(reinterpret_cast<const char*>(png), sizeof(png));
    unsigned char tga[22]{};
    tga[2] = 2;
    tga[12] = 1;
    tga[14] = 1;
    tga[16] = 32;
    tga[17] = 8;
    tga[18] = 255;
    tga[21] = 255;
    std::ofstream(root / "textures" / "blocks" / "blue.tga", std::ios::binary)
        .write(reinterpret_cast<const char*>(tga), sizeof(tga));
    std::ofstream(root / "biomes_client.json")
        << R"({/* fixture */"biomes":{"minecraft:ocean":{"water_surface_color":"#0000ff"}}})";
    ColorLut colors;
    check(colors.loadResourcePack(root) == 1, "Pack texture lookup failed");
    // Single-pixel climate swatches distinguish each biome's temperature/rainfall coordinates.
    constexpr unsigned char climatePng[] = {
        137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 1, 0,
        0, 0, 1, 0, 8, 0, 0, 0, 0, 121, 25, 247, 186, 0, 0, 0, 100, 73, 68, 65,
        84, 120, 218, 237, 208, 65, 1, 0, 48, 8, 196, 176, 51, 137, 133, 137, 195, 36, 252, 103,
        129, 196, 65, 155, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 220, 211, 22, 0, 0, 64, 202, 2,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 62, 115, 59, 255, 45, 162, 102, 2,
        101, 209, 44, 252, 8, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
    };
    const auto climate = root / "climate-overlay";
    fs::create_directories(climate / "textures/colormap");
    std::ofstream(climate / "textures/colormap/grass.png", std::ios::binary)
        .write(reinterpret_cast<const char*>(climatePng), sizeof(climatePng));
    ColorLut climateColors;
    climateColors.loadResourcePack(root, std::array{climate});
    check(climateColors.tinted("minecraft:grass_block","minecraft:savanna").textureTint[0] == 1.0F &&
          climateColors.tinted("minecraft:grass_block","minecraft:forest").textureTint[0] == 0.0F &&
          climateColors.meshFingerprint() != colors.meshFingerprint(), "Climate texture must recolor grass and invalidate derived meshes");
    auto grassRgb = [&](std::string_view biome) {
        const auto tint = climateColors.tinted("minecraft:short_grass", biome).textureTint;
        unsigned rgb = 0;
        for (const float c : tint) {
            const float srgb = c <= 0.0031308F ? 12.92F * c : 1.055F * std::pow(c, 1.0F / 2.4F) - 0.055F;
            rgb = (rgb << 8U) | static_cast<unsigned>(std::lround(srgb * 255.0F));
        }
        return rgb;
    };
    check(grassRgb("meadow") == 0xaaaaaa && grassRgb("taiga") == 0x555555 && grassRgb("snowy_plains") == 0x666666,
          "Meadow and taiga/snow grass must sample their own climate texels");
    check(grassRgb("dark_forest") == 0x141a05 && grassRgb("roofed_forest") == 0x141a05,
          "Dark forest grass must use the shaded forest climate texel");
    check(grassRgb("cherry_grove") == 0xb6db61, "A grass colormap must preserve the fixed cherry grove tint");
    const auto foliage = root / "leaf-variants";
    const auto textures = foliage / "textures" / "blocks";
    fs::create_directories(textures);
    fs::copy_file(root/"textures"/"blocks"/"red.png",textures/"leaves_birch.png");
    fs::copy_file(root/"textures"/"blocks"/"blue.tga",textures/"leaves_birch_opaque.tga");
    std::ofstream(foliage/"blocks.json") << R"({"birch_leaves":{"textures":"birch_leaves"}})";
    std::ofstream(foliage/"textures"/"terrain_texture.json")
        << R"({"texture_data":{"birch_leaves":{"textures":["textures/blocks/leaves_birch","textures/blocks/leaves_birch_opaque"]}}})";
    ColorLut fancy, fast;
    fancy.loadResourcePack(foliage, {}, {}, true);
    fast.loadResourcePack(foliage, {}, {}, false);
    const auto fancyFace = fancy.lookup("minecraft:birch_leaves").faces[3];
    const auto fastFace = fast.lookup("minecraft:birch_leaves").faces[3];
    check((fancyFace & kFaceCutout) && !(fastFace & kFaceCutout) && (fastFace & 65535U) &&
          (fast.atlas()->faces.at((fastFace & 65535U)-1).back() >> 24)==255,
        "Opaque and transparent leaf options selected the same texture");
    const auto crops=root/"crop-override";
    fs::create_directories(crops/"textures");
    std::ofstream(crops/"blocks.json") << R"({"wheat":{"textures":"custom_grain"}})";
    std::ofstream(crops/"textures"/"terrain_texture.json")
        << R"({"texture_data":{"custom_grain":{"textures":["textures/blocks/blue","textures/blocks/red"]}}})";
    ColorLut cropColors;
    cropColors.loadResourcePack(root,std::array{crops});
    check((cropColors.wheatFace(0)&kFaceCutout) && (cropColors.wheatFace(7)&kFaceCutout) &&
        cropColors.wheatFace(0)!=cropColors.wheatFace(7) && cropColors.wheatFace(1)==cropColors.wheatFace(7),
        "Wheat growth textures did not follow the active pack's block-to-atlas mapping");
    const auto style = colors.lookup("minecraft:fixture");
    check(colors.atlas() && colors.atlas()->faces.size() == 2 && style.faces[0] && style.faces[3] &&
        style.faces[0] != style.faces[3], "Distinct side and top face textures must reach the mesh");
    check((style.faces[3] & kFaceCutout) && !(style.faces[0] & kFaceCutout),
          "Only the face with transparent texels should cut holes in this resource-pack block");
    const auto& topPixels = colors.atlas()->faces.at((style.faces[3] & 0xffffu) - 1);
    check(topPixels.front() != topPixels[15] && (topPixels.back() >> 24) == 170,
        "Texture detail and alpha-weighted coverage must survive mip generation");
    check(std::abs(style.topLinear[0] - 0.5F) < 0.001F && style.topLinear[1] == 0 && style.sideLinear[2] == 1,
          "Texture face selection, alpha weighting or linear-light average failed");
    check(colors.tinted("minecraft:water", "minecraft:ocean").topLinear == std::array{0.F, 0.F, 1.F},
          "Pack water tint failed");
    auto snap = section(0, 0, 0, "minecraft:grass_block");
    snap.biomePalette = {"minecraft:jungle", "minecraft:swampland"};
    for (std::size_t i = 0; i < snap.biomeIds.size(); ++i)
        snap.biomeIds[i] = i % 2;
    const auto tile = ingestTile({kWorld, 0, 0, 0, 0}, std::span{&snap, 1}, 1, 1, colors);
    const auto mesh = buildTileMesh(tile, colors);
    std::set<std::array<std::uint8_t, 4>> tops;
    for (const auto& v : mesh.opaqueVertices)
        if (v.normal[1] > 0) tops.insert(v.rgba);
    check(tops.size() == 2, "Biome tints did not survive ingestion and meshing");
    check(colors.lookup("example:acacia_double_slab").topLinear == colors.lookup("minecraft:acacia_planks").topLinear &&
              colors.lookup("minecraft:blue_stained_glass").surface == SpanFlags::Translucent &&
              colors.lookup("minecraft:spruce_fence").surface == SpanFlags::Opaque,
          "Fallback families or geometry classification failed");
    // Two one-pixel TGA frames, blue then red, sampled in reverse authored order.
    unsigned char strip[26]{};
    strip[2]=2; strip[12]=1; strip[14]=2; strip[16]=32; strip[17]=0x28;
    strip[18]=255; strip[21]=255; strip[24]=255; strip[25]=255;
    std::ofstream(root/"textures"/"blocks"/"blue.tga",std::ios::binary).write(reinterpret_cast<const char*>(strip), sizeof(strip));
    std::ofstream(root/"textures"/"flipbook_textures.json") <<
        R"([{"atlas_tile":"blue","flipbook_texture":"textures/blocks/blue","frames":[1,0,1],"ticks_per_frame":3,"blend_frames":false}])";
    ColorLut animated;
    check(animated.loadResourcePack(root)==1, "Animated resource-pack load failed");
    const auto face = animated.lookup("minecraft:fixture").faces[0];
    const auto id = face & 65535u;
    const auto atlas = animated.atlas();
    check((face & kFaceAnimated) && atlas->animations.at(id) == (3u | (3u<<16)) &&
          atlas->faces[id-1].front() == 0xff0000ffu && atlas->faces[id].front() == 0xffff0000u &&
          atlas->faces[id+1] == atlas->faces[id-1], "Flipbook sequence, ticks, colors and repeated frames must survive baking");

    const auto common = root/"client"/"games"/"com.mojang", world = common/"minecraftWorlds"/"test";
    const auto global = common/"resource_packs"/"global", local = world/"resource_packs"/"selected";
    fs::create_directories(common/"minecraftpe");
    fs::create_directories(global);
    fs::create_directories(local/"subpacks"/"dark");
    std::ofstream(global/"manifest.json") << R"({"header":{"uuid":"global","version":[1,0,0]}})";
    std::ofstream(local/"manifest.json") << R"({"header":{"uuid":"local","version":[2,0,0]}})";
    std::ofstream(common/"minecraftpe"/"global_resource_packs.json") << R"([{"pack_id":"global","version":[1,0,0]}])";
    std::ofstream(world/"world_resource_packs.json") <<
        R"([{"pack_id":"local","version":[2,0,0],"subpack":"dark"},{"pack_id":"global","version":[9,0,0]}])";
    check(activeGlobalResourcePacks(common) == std::vector{global}, "Multiplayer must use this profile's global pack stack");
    const auto layers = activeWorldResourcePacks(world);
    check(layers == std::vector{global,local,local/"subpacks"/"dark"}, "Local pack priority, subpack or version selection failed");
    std::ofstream(global/"blocks.json") << R"({"fixture":{"textures":"blue"}})";
    std::ofstream(local/"subpacks"/"dark"/"blocks.json") << R"({"fixture":{"textures":"red"}})";
    check(animated.loadResourcePack(root,layers)==1 && (animated.lookup("minecraft:fixture").faces[0] & kFaceAnimated)==0 &&
          animated.lookup("minecraft:fixture").faces[0] == animated.lookup("minecraft:fixture").faces[3],
          "Active subpack must replace the global tile mapping using the underlying resource layers");
    fs::create_directories(global/"art");
    std::ofstream(global/"art"/"custom.TGA",std::ios::binary).write(reinterpret_cast<const char*>(tga),sizeof(tga));
    fs::create_directories(global/"textures");
    std::ofstream(global/"textures"/"terrain_texture.json")
        << R"({"texture_data":{"custom":{"textures":"art/custom.TGA"}}})";
    std::ofstream(global/"blocks.json") << R"({"fixture":{"textures":"custom"}})";
    ColorLut online;
    check(online.loadResourcePack(root,activeGlobalResourcePacks(common))==1 &&
          online.lookup("minecraft:fixture").faces[0] && online.lookup("minecraft:fixture").topLinear[2] > 0.9F,
          "Global pack external texture with explicit uppercase extension must reach the baked atlas");

}

void testInstalledWorld(const fs::path& cache, const fs::path& world, const fs::path& pack, int x, int z) {
    const auto start = std::chrono::steady_clock::now();
    std::atomic_bool horizon{};
    std::mutex visibleMutex;
    std::unordered_map<TileKey, double> distant;
    LodEngine engine(
        [&](auto, auto changes) {
            std::lock_guard lock(visibleMutex);
            for (const auto& change : changes) {
                if (!change.mesh || change.mesh->opaqueVertices.empty()) {
                    distant.erase(change.key);
                    continue;
                }
                const auto size = static_cast<int>(tileBlockSize(change.key.lod));
                const auto dx = std::max({change.key.tileX * size - x, x - (change.key.tileX + 1) * size, 0});
                const auto dz = std::max({change.key.tileZ * size - z, z - (change.key.tileZ + 1) * size, 0});
                const auto distance = std::hypot(dx, dz);
                if (distance >= 256) {
                    horizon = true;
                    distant[change.key] = distance;
                }
            }
            return true;
        },
        [](auto message) { std::cerr << message << std::endl; });
    WorldSessionConfig config;
    config.worldEpoch = 1;
    config.worldHash = kWorld;
    config.dbPath = cache;
    config.vanillaPackDir = pack;
    config.singleplayerWorldDir = world;
    config.log = [](auto message) { std::cout << message << std::endl; };
    until([&] { return engine.openWorld(config); }, "Installed world open failed");
    until([&] { return engine.updateCamera({1, 0, double(x), 84, double(z), 256}); }, "Installed camera failed");
    while (!horizon && std::chrono::steady_clock::now() - start < 90s)
        std::this_thread::sleep_for(10ms);
    check(horizon, "No nonempty terrain mesh beyond 256 blocks in the installed world");
    std::cout << "PASS installed world cold start: first nonempty mesh beyond RD16 in "
              << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()
              << " ms, importedLod0=" << engine.stats().importedTiles << std::endl;
    std::this_thread::sleep_until(start + 10s);
    {
        std::lock_guard lock(visibleMutex);
        auto farthest = std::ranges::max_element(distant, {}, [](const auto& entry) { return entry.second; });
        std::cout << "At 10 s: importedLod0=" << engine.stats().importedTiles
                  << " nonempty tiles beyond RD16=" << distant.size()
                  << " farthest nearest edge=" << (farthest == distant.end() ? 0 : int(farthest->second)) << " blocks"
                  << std::endl;
    }
    const TileDatabase realDb(cache, DatabaseMode::ReadOnly);
    std::set<std::string> biomes;
    std::size_t tinted{};
    ColorLut actualColors;
    actualColors.loadResourcePack(pack);
    for (const auto& key : realDb.keys(kWorld,0,0)) {
        const auto tile = realDb.getTile(key);
        for (const auto& span : tile->spans) {
            const auto& biome = tile->biomePalette.at(span.biomeId);
            if (biome == "minecraft:unknown") continue;
            biomes.insert(biome);
            const auto& name = tile->materialPalette.at(span.materialId);
            if (name == "minecraft:grass_block" || name.ends_with("_leaves") || name == "minecraft:water")
                tinted += actualColors.tinted(name,biome).topLinear != actualColors.tinted(name,"minecraft:unknown").topLinear;
        }
        if (biomes.size() >= 3 && tinted >= 500) break;
    }
    std::cout << "Real offline biome palette:";
    for (const auto& name : biomes) std::cout << " " << name;
    std::cout << "; biome-tinted spans=" << tinted << std::endl;
    check(!biomes.empty() && tinted,"Real save produced no biome-specific terrain tint");
    engine.closeWorld();
}

void testImmediateClose(const fs::path& path) {
    {
        LodEngine engine([](auto, auto) { return true; });
        WorldSessionConfig session;
        session.worldHash = kWorld;
        session.worldEpoch = 1;
        session.dbPath = path;
        until([&] { return engine.openWorld(session); }, "Open failed");
        submit(engine,1,1,section(0,0,0,"minecraft:stone"));
        engine.closeWorld();
    }
    check(TileDatabase(path,DatabaseMode::ReadOnly).getTile({kWorld,0,0,0,0}).has_value(),
        "Immediate leave discarded an accepted section");
}

void testColors() {
    const ColorLut colors;
    const auto fallback = colors.lookup("minecraft:horizon_missing");
    for (const auto name : {"cherry_leaves", "stripped_mangrove_wood", "pale_oak_planks", "mud",
        "calcite", "tuff", "blue_ice", "red_sand", "deepslate_diamond_ore", "bamboo_mosaic",
        "crimson_nylium", "blackstone", "soul_sand", "glowstone", "purpur_pillar", "end_stone"}) {
        check(colors.lookup(std::string("minecraft:") + name).topLinear != fallback.topLinear, "Missing terrain color");
    }
    check(colors.lookup("minecraft:kelp").surface == SpanFlags::Translucent &&
        colors.lookup("minecraft:water").surface == SpanFlags::Water &&
        hashWorldIdentity("world", 23) != hashWorldIdentity("world", 24), "Material classes or world identity are wrong");
}

} // namespace

int main(int argc, char** argv) {
    try {
        const Scratch scratch;
        const auto mode = argc == 2 ? std::string_view{argv[1]} : std::string_view{};
        if (argc == 3 && std::string_view{argv[1]} == "--stream-bench-world") {
            testCpuMeshStream(scratch.path / "v2" / "cpu-stream.mdb", 30, false, fs::path(argv[2]));
            return 0;
        }
        if (mode == "--stream-bench" || mode == "--stream-bench-wide") {
            testCpuMeshStream(scratch.path / "v2" / "cpu-stream.mdb", 30, mode == "--stream-bench-wide");
            return 0;
        }
        testNearestRootFirst(scratch.path / "v2" / "nearest-root.mdb");
        testProactiveFinePages(scratch.path / "v2" / "proactive.mdb");
        testGeneratedCommitPreparesNearbyPages(scratch.path / "v2" / "generated-near.mdb");
        testCommittedColumnBeforeRootRefresh(scratch.path / "v2" / "generated-root-refresh.mdb", false);
        testCommittedColumnBeforeRootRefresh(scratch.path / "v2" / "generated-root-refresh-async.mdb", true);
        testRetirementBackpressureAllowsMeshPreparation(scratch.path / "v2" / "retirement-backpressure.mdb");
        VoxelStreamTestAccess::testAbsenceOverflow();
        VoxelStreamTestAccess::testSavedMissReplay();
        VoxelStreamTestAccess::testPrioritizedQueue(scratch.path / "v2" / "queued-preemption.mdb");
        std::cout << "PASS voxel stream distance pruning, absence overflow recovery and reset\n";
        testVoxelStream(scratch.path/"v2"/"stream.mdb");
        testAbsentStreamWake(scratch.path/"v2"/"absent-node.mdb", false);
        testAbsentStreamWake(scratch.path/"v2"/"absent-mesh.mdb", true);
        testUnchangedImportRepairsMissingAncestor(scratch.path / "v2" / "missing-ancestor.mdb");
        testCorruptNodeIsolation(scratch.path / "v2" / "corrupt-node.mdb");
        testSavedMissPriority(scratch.path / "v2" / "saved-miss-priority.mdb");
        testLateDemandKeepsPriority(scratch.path / "v2" / "late-demand.mdb");
        testMeshBudgetAdmission(scratch.path / "v2" / "full-budget.mdb");
        testPendingMeshEdit(scratch.path / "v2" / "pending-edit.mdb");
        testCpuMeshStream(scratch.path/"v2"/"cpu-stream.mdb");
        testWideViewRefinement(scratch.path/"v2"/"wide-view.mdb");
        testZoomPrioritizesVisibleSibling(scratch.path/"v2"/"zoom-siblings.mdb");
        testScopedResidency(scratch.path/"v2"/"scoped.mdb");
        testSavedSourceMisses(scratch.path/"v2"/"saved-misses.mdb");
        testAutoColumnRepairPolicy();
        testExactSavedColumns(scratch.path/"exact-saved-columns");
        testSurveyAndSavedDemandBudget(scratch.path/"survey-demand-budget");
        testDeferredSmallWrites(scratch.path / "v2" / "deferred-small.mdb");
        testStreamingSurveySlices(scratch.path / "streaming-slices");
        testPersistentSurveySkip(scratch.path / "persistent-survey");
        testV2NearbyImport(scratch.path/"v2-nearby");
        testDimensionMaintenance(scratch.path / "v2" / "maintenance.mdb");
        testBoundedV2Open(scratch.path/"v2"/"cold.mdb");
        testGeneratedColumn(scratch.path / "generation.sqlite");
        testReuseOpenWorld(scratch.path / "library");
        std::cout << "PASS replace open world cache and reopen copied terrain under a new epoch\n";
        testLive(scratch.path / "live.sqlite");
        std::cout << "PASS 2x2 live aggregation, persisted LOD0-4, reopen, dirty edit and camera eviction\n";
        testEpochReopen(scratch.path / "epochs.sqlite");
        testOrphanedCoarseTile(scratch.path / "orphan.sqlite");
        testDistantBeacon(scratch.path / "beacons.sqlite");
        testDistantBamboo(scratch.path / "bamboo.sqlite");
        std::cout << "PASS dyed beacon at LOD4 after cold reopen and base removal\n";
        std::cout << "PASS SQLite reopen 1 -> 2 -> 1: four LOD0 siblings, edited LOD1-4 persisted and uploaded, zero engine errors\n";
        testExploredIsland();
        std::cout << "PASS partial 12x12 island at RD5/RD16, loaded center and GPU budget\n";
        testScheduler();
        std::cout << "PASS aligned non-overlapping rings, fallback, vanilla boundary and active limit\n";
        testCutReplacement(scratch.path / "cut.sqlite");
        std::cout << "PASS parent removal and child uploads in one cut update\n";
        testImport(scratch.path);
        testColdPartialTile(scratch.path);
        std::cout << "PASS background read-only LevelDB import, live tile precedence and warm cache\n";
        testImmediateClose(scratch.path / "immediate.sqlite");
        testBurst(scratch.path / "burst.sqlite");
        testResourceColors(scratch.path / "pack");
        testPalette(ColorLut{});
        std::cout << "PASS resource pack PNG/TGA face colors, 428 real material IDs, biome-colored mesh\n";
        if (argc >= 2) {
            ColorLut installed;
            const auto count = installed.loadResourcePack(fs::path(argv[1]));
            check(count > 0, "Installed pack yielded no textures");
            testPalette(installed);
            std::cout << "PASS installed resource pack: " << count << " textured blocks, all 428 material IDs covered\n";
        }
        if (argc == 5) testInstalledWorld(scratch.path/"installed.sqlite",argv[2],argv[1],std::stoi(argv[3]),std::stoi(argv[4]));
        testColors();
        std::cout << "PASS extended terrain colors, surface classes and world identity\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "lod_engine_tests: " << error.what() << '\n';
        return 1;
    }
}
