#pragma once

#include "horizon/lod_storage/node_store.hpp"
#include "../../src/lod_storage/src/node_store_index.hpp"
#include "../fixtures/bedrock_world.hpp"
#include <future>
#include <iostream>

namespace horizon::lod_storage {
struct NodeStoreTestAccess {
    static void underRemap(const NodeStore& store, const std::function<void()>& work) {
        store.withRemapLockForTest(work);
    }
};
}

inline void testLmdbReopen(const std::filesystem::path& file) {
    using namespace horizon::lod_storage;
    using horizon::tests::check;
    namespace fs = std::filesystem;
    const CacheIdentity identity{"Initial", "save/reopen", 77, 1};
    {
        NodeStore store(file);
        store.identify(identity, 31);
        horizon::lod::SubChunkSnapshot snapshot;
        snapshot.mainLayer.fill(horizon::lod::kAirMaterialId);
        store.ingest(31, -2, std::array<const horizon::lod::SubChunkSnapshot*, 1>{&snapshot});
        check(store.summary(31, -2).leaves == 1, "Could not seed summary fixture");
        const auto scans = store.readStats().summaryScans;
        auto changed = identity;
        changed.label = "Renamed";
        NodeStore second(file);
        check(second.identify(changed, 999) == 31 && store.summary(31, -2).leaves == 1 &&
              store.readStats().summaryScans == scans, "identify invalidated the already cached summary");
        check(second.readStats().summaryScans == scans, "Two wrappers did not share the same environment");
        store.identify(changed, 31);
        check(store.summary(31, -2).leaves == 1 && store.readStats().summaryScans == scans,
              "No-op identify advertised a transaction that never committed");
    }
    const auto before = fs::file_size(file);
    for (unsigned i = 0; i < 10; ++i) {
        std::uint64_t world{};
        check(NodeStore::probeIdentity(file, world).has_value() && world == 31, "Readonly cache identity changed");
        check(NodeStore::probeSummary(file, world, -2).leaves == 1, "Readonly cache summary changed");
        {
            NodeStore store(file);
            check(store.count() == 10, "Read/write reopen lost existing DBIs");
        }
        check(fs::file_size(file) == before, "Reopening an LMDB file grew it");
    }
    std::cout << "PASS 10 LMDB reopens plus readonly probes, file growth 0 B and identify summary cache hit\n";
}

inline void testLmdbReceiptAndStamps(const std::filesystem::path& file) {
    using namespace horizon::lod_storage;
    using horizon::tests::check;
    using namespace std::chrono_literals;
    detail::LiveSectionRevisions stamps;
    constexpr int count = 310000;
    for (int i = 0; i < count; ++i) {
        stamps.prepare(1);
        stamps.publish(*detail::LiveSectionRevisions::pack(i - 200000, -32768, -128), i);
    }
    const auto newest = detail::LiveSectionRevisions::pack(count - 1 - 200000, -32768, -128);
    std::size_t retained{};
    for (int i = 0; i < count; ++i) {
        const auto revision = stamps.find(*detail::LiveSectionRevisions::pack(i - 200000, -32768, -128));
        if (!revision) continue;
        check(*revision == static_cast<std::uint64_t>(i), "Eviction aliased another live revision");
        ++retained;
    }
    check(stamps.size() == stamps.capacity && retained == stamps.capacity && stamps.find(*newest) == count - 1,
          "Live revision cache did not evict cold entries while retaining recent signed keys");
    check(!detail::LiveSectionRevisions::pack(1 << 25, -32768, -128),
          "Out-of-range section keys must not alias valid signed coordinates");

    NodeStore store(file);
    std::vector<std::array<int, 2>> columns;
    columns.reserve(count);
    for (int i = 0; i < count; ++i) columns.push_back({i % 1024 - 512, i / 1024 - 320});
    store.ingest(17, -1, {}, columns);
    for (const auto [x, z] : columns) {
        check(store.tryGenerated(17, -1, x, z) == true, "Missing stored generated receipt");
        check(store.tryGenerated(17, -1, x + 1024, z) == false, "Unexpected generated receipt");
    }
    const auto lookups = store.readStats().generatedLookups;
    for (const auto [x, z] : columns) {
        check(store.tryGenerated(17, -1, x, z) == true, "Positive bitmap lost a receipt at capacity");
        check(store.tryGenerated(17, -1, x + 1024, z) == false, "Negative bitmap lost a receipt at capacity");
    }
    check(lookups == 2 * count && store.readStats().generatedLookups == lookups,
          "A warm positive or negative bitmap cell accessed LMDB");
    const auto [x, z] = columns.front();
    const std::array<std::array<int, 2>, 1> replacement{{{x + 1024, z}}};
    store.ingest(17, -1, {}, replacement);
    check(store.tryGenerated(17, -1, x + 1024, z) == true, "A cached miss survived a receipt commit");

    std::future<std::optional<bool>> read;
    bool completedDuringRemap{};
    NodeStoreTestAccess::underRemap(store, [&] {
        read = std::async(std::launch::async, [&] { return store.tryGenerated(17, -1, -40000, -40000); });
        completedDuringRemap = read.wait_for(500ms) == std::future_status::ready;
    });
    check(completedDuringRemap && !read.get().has_value(), "tryGenerated waited for an active remap");
    std::cout << "PASS bounded revisions and receipts, 310000 positive + 310000 negative warm hits, nonblocking remap\n";
}

inline void testBoundedCoarseBatches(const std::filesystem::path& file) {
    using namespace horizon::lod;
    using namespace horizon::lod::v2;
    using namespace horizon::lod_storage;
    using horizon::tests::check;
    NodeStore store(file);
    std::vector<SubChunkSnapshot> snapshots(300);
    std::vector<const SubChunkSnapshot*> sections;
    for (unsigned i = 0; i < snapshots.size(); ++i) {
        auto& snapshot = snapshots[i];
        snapshot.chunkX = static_cast<int>(i) * 8 - 1200;
        snapshot.materialPalette.push_back("minecraft:stone");
        snapshot.mainLayer.fill(1);
        sections.push_back(&snapshot);
    }
    store.ingest(81, 0, sections, {}, {}, false, nullptr, true);
    const auto first = parentKey(parentKey(leafKey(81, 0, snapshots.front())));
    const auto last = parentKey(parentKey(leafKey(81, 0, snapshots.back())));
    check(store.deferredCoarseCount(81, 0) == 300 && !store.contains(first) && !store.contains(last),
          "Fixture must have more than one pending coarse batch");
    const auto flushed = store.flushDeferredCoarse(81, 0);
    const auto a = store.get(first), b = store.get(last);
    check(a && b && a->revision < b->revision && flushed.size() > 300 &&
          !store.hasDeferredCoarse(81, 0), "Deferred coarse writes did not span ordered batches");
    const auto before = store.count();
    store.rebuildCoarseLevels(81, 0);
    const auto aa = store.get(first), bb = store.get(last);
    check(aa && bb && a->revision < aa->revision && aa->revision < bb->revision && store.count() == before,
          "Batched rebuild changed coverage or did not publish increasing revisions");
    std::cout << "PASS 300 deferred parents flushed and rebuilt across ordered transactions\n";
}
