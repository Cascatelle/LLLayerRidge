#pragma once

#include "horizon/lod_storage/mesh_page_cache.hpp"
#include "../../src/lod_storage/src/lmdb_sync.hpp"
#include "../fixtures/bedrock_world.hpp"

#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>

inline void testMeshPageCache(const std::filesystem::path& root) {
    using namespace horizon::lod::v2;
    using namespace horizon::lod_storage;
    using horizon::tests::check;
    namespace fs = std::filesystem;

    const auto dir = root / "mesh-pages";
    const MeshPageKey key{{31, -1, 2, -19, 3, -7}, 111, 222, 333};
    const std::array sources{MeshSource{childOf(key.node, 1), 25}, MeshSource{childOf(key.node, 6), 0}};
    NodeQuadMesh mesh;
    mesh.key = key.node;
    mesh.revision = 17;
    mesh.childMask = 0xa1;
    mesh.hasUnobservedBoundary = true;
    mesh.uncertainOctants = 0x21;
    // A resource-pack model can overhang both edges of the owning page.
    mesh.minCell = {-1, 2, 3};
    mesh.maxCell = {34, 10, 12};
    std::array<GpuQuadStyle, 2> styles{};
    styles[1].faceTextures = {3, 19, 2, 79, 43, 11};
    styles[1].channelAndFlags = 1U | (kStyleFlagCutout << 8U);
    styles[1].boxMinMax = packBoxSixteenths(1, 2, 3, 14, 15, 16);
    styles[1].topColor = {0.2f, 0.1f, 0.4f, 0.9f};
    styles[1].sideColor = {0.3f, 0.4f, 0.1f};
    styles[1].textureTintRgb = 0x112233U;
    mesh.channels[0].push_back(packQuad({1, 2, 3, 4, 1, FaceDir::PosY, 15, 6, 0, {1, 2, 3, 0}, 2}));
    mesh.channels[1].push_back(packQuad({4, 5, 6, 2, 1, FaceDir::NegZ, 1, 5, 1, {0, 2, 3, 1}, 1}));

    // Force several map resizes with a single batch while another handle stays open.
    const auto growing = root / "growing-pages";
    std::vector<MeshPageCache::Write> writes;
    std::vector<NodeQuadMesh> batch(32,mesh);
    for (unsigned i=0;i<batch.size();++i) {
        auto k=key;
        k.node.lod = 0;
        k.node.x += i;
        auto& page=batch[i];
        page.key=k.node;
        for (int n=0;n<8000;++n) page.channels[0].push_back(packQuad({
            static_cast<std::uint8_t>(n%32),static_cast<std::uint8_t>(n/32%32),static_cast<std::uint8_t>(n/1024),
            1,1,FaceDir::PosY,15,0,0,{},0}));
        writes.push_back({k,page,styles,{}});
    }
    {
        MeshPageCache cache(growing,64u << 10);
        check(cache.put(key, mesh, styles, sources), "Could not seed the reader before resize");
        MeshPageCache reader(growing);
        check(reader.get(key).has_value(), "Reader could not open the old mapping");
        const auto start = std::chrono::steady_clock::now();
        check(cache.putBatch(writes), "Atomic mesh batch failed while growing the map");
        cache.flush();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(reader.get(writes.back().key).has_value(), "Open reader did not see the grown mapping");
        std::cout << "Mesh cache 32 pages + resize + forced sync (us): "
                  << std::chrono::duration<double, std::micro>(elapsed).count() << '\n';
        check(fs::file_size(growing/"data.mdb") > (64u << 10), "Fixture did not force map growth");
    }
    {
        MeshPageCache reopened(growing);
        for (const auto& w:writes) check(reopened.get(w.key).has_value(),"Batch lost a page on reopen");
    }
    {
        MeshPageCache cache(dir);
        check(!cache.get(key) && !fs::exists(dir), "A cold mesh lookup should not create a cache");
        check(cache.put(key, mesh, styles, sources), "Could not store mesh page");
        MeshPageCache shared(dir);
        check(shared.get(key).has_value(), "A second cache handle should see a committed mesh page");
    }
    {
        MeshPageCache cache(dir);
        const auto hit = cache.get(key);
        check(hit && hit->mesh.key == mesh.key && hit->mesh.revision == mesh.revision &&
              hit->mesh.childMask == mesh.childMask && !hit->mesh.knownEmpty &&
              hit->mesh.hasUnobservedBoundary == mesh.hasUnobservedBoundary &&
              hit->mesh.uncertainOctants == mesh.uncertainOctants &&
              hit->mesh.minCell == mesh.minCell && hit->mesh.maxCell == mesh.maxCell &&
              hit->mesh.channels == mesh.channels &&
              hit->styles == std::vector<GpuQuadStyle>(styles.begin(), styles.end()),
              "Reopening the mesh cache should preserve geometry and local IDs");
        check(hit->waterSources.size() == sources.size() && hit->waterSources[0].key == sources[0].key &&
              hit->waterSources[0].stamp == 25 && hit->waterSources[1].stamp == 0,
              "Water surface cache must retain present and missing finer dependencies");
        check(!cache.put(key, mesh, styles, std::array{MeshSource{key.node, 0}}) && cache.get(key),
              "A non-descendant source must not poison the existing mesh cache");
        auto wrong = key;
        ++wrong.node.x;
        check(!cache.get(wrong) && !cache.put(wrong, mesh, styles), "Mesh page accepted a mismatched node");
        wrong = key;
        ++wrong.contentRevision;
        check(!cache.get(wrong), "Mesh page ignored content revision");
        wrong = key;
        ++wrong.haloRevision;
        check(!cache.get(wrong), "Mesh page ignored halo revision");
        wrong = key;
        ++wrong.fingerprint;
        check(!cache.get(wrong), "Mesh page ignored resource or mesher fingerprint");
        check(!cache.put(key, mesh, std::span(styles).first(1)) && cache.get(key).has_value(),
              "Malformed style IDs should not replace a valid mesh page");

        NodeQuadMesh empty;
        empty.key = key.node;
        empty.revision = 18;
        empty.knownEmpty = true;
        check(cache.put(wrong, empty, {}) && !cache.get(key), "A replacement mesh left the old page reachable");
        const auto emptyHit = cache.get(wrong);
        check(emptyHit && emptyHit->mesh.knownEmpty && !emptyHit->mesh.hasGeometry() &&
              emptyHit->mesh.revision == 18, "Known-empty mesh pages should be cached");
    }
    {
        MeshPageCache cache(dir);
        const auto makePage = [&](MeshPageKey k) {
            NodeQuadMesh page;
            page.key = k.node;
            page.knownEmpty = true;
            check(cache.put(k, page, {}), "Could not seed dimension mesh");
            return k;
        };
        auto leaf = key;
        leaf.node.lod = 0;
        auto other = key;
        ++other.node.dimension;
        makePage(key); makePage(leaf); makePage(other);
        cache.invalidateDimension(key.node.worldHash, key.node.dimension, true);
        check(!cache.get(key) && cache.get(leaf) && cache.get(other), "Coarse invalidation scope");
        cache.invalidateDimension(key.node.worldHash, key.node.dimension, false);
        check(!cache.get(leaf) && cache.get(other), "Dimension invalidation scope");
    }
    // Compact twice into fresh fixtures. The second copy has no free pages and
    // inherits a map sized to exactly its committed page count.
    const auto compactOnce = root / "mesh-compact";
    const auto tight = root / "mesh-tight";
    const auto compact = [&](const fs::path& source, const fs::path& target) {
        fs::create_directories(target);
        MDB_env* raw{};
        const auto ok = [](int rc) { check(rc == MDB_SUCCESS, mdb_strerror(rc)); };
        ok(mdb_env_create(&raw));
        const std::unique_ptr<MDB_env, decltype(&mdb_env_close)> env(raw, mdb_env_close);
        const auto src = source.u8string(), dst = target.u8string();
        ok(mdb_env_open(raw, reinterpret_cast<const char*>(src.c_str()), MDB_RDONLY | MDB_NOTLS, 0664));
        MDB_envinfo info{};
        MDB_stat stat{};
        ok(mdb_env_info(raw, &info));
        ok(mdb_env_stat(raw, &stat));
        ok(mdb_env_set_mapsize(raw, (info.me_last_pgno + 1) * stat.ms_psize));
        ok(mdb_env_copy2(raw, reinterpret_cast<const char*>(dst.c_str()), MDB_CP_COMPACT));
    };
    compact(growing, compactOnce);
    compact(compactOnce, tight);
    {
        const auto before = fs::file_size(tight / "data.mdb");
        MeshPageCache cache(tight);
        check(cache.get(key) && cache.get(writes.back().key), "Tight copy lost Morton records");
        cache.invalidateDimension(key.node.worldHash, key.node.dimension, true);
        check(!cache.get(key) && cache.get(writes.back().key), "Expanded invalidation lost its dimension scope");
        cache.flush();
        const auto after = fs::file_size(tight / "data.mdb");
        check(after > before, "Tight map did not exercise MDB_MAP_FULL during invalidation");
        std::cout << "PASS tight mesh invalidation remapped " << before << " -> " << after << " B\n";
    }
    const auto corrupt = root / "corrupt-mesh-pages";
    fs::create_directories(corrupt);
    std::ofstream(corrupt / "data.mdb", std::ios::binary) << "not an LMDB file";
    MeshPageCache unavailable(corrupt);
    check(!unavailable.get(key) && !unavailable.put(key, mesh, styles), "Broken cache should fail soft");

    // Verify rewritten DeferredSync + LmdbMappingLock: clean read-only start, idle debounce,
    // byte-threshold trigger, and non-blocking yield when a remap waiter is active.
    {
        const auto syncDir = root / "lmdb-sync-test";
        fs::create_directories(syncDir);
        MDB_env* rawEnv{};
        check(mdb_env_create(&rawEnv) == MDB_SUCCESS, "mdb_env_create for sync test");
        std::unique_ptr<MDB_env, decltype(&mdb_env_close)> env(rawEnv, mdb_env_close);
        check(mdb_env_set_mapsize(env.get(), 1u << 20) == MDB_SUCCESS, "mdb_env_set_mapsize for sync test");
        const auto utf8 = syncDir.u8string();
        check(mdb_env_open(env.get(), reinterpret_cast<const char*>(utf8.c_str()),
                           MDB_NOTLS | MDB_NOSYNC | MDB_NOMETASYNC, 0664) == MDB_SUCCESS,
              "mdb_env_open for sync test");
        detail::LmdbMappingLock mapping;
        detail::SyncPolicy policy{};
        policy.idleDelay = std::chrono::milliseconds(80);
        policy.maxDirtyAge = std::chrono::milliseconds(400);
        policy.maxDirtyBytes = 1024;
        policy.retryBackoff = std::chrono::milliseconds(20);
        detail::DeferredSync sync(env.get(), mapping, policy);
        // Clean initial state must NOT run spurious fsyncs.
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        check(!sync.isDirty() && sync.syncCount() == 0, "Read-only LMDB session must not trigger spurious syncs");
        // While an exclusive remap guard is held, trySharedLock must yield immediately.
        {
            auto remap = mapping.exclusiveRemapLock();
            check(mapping.remapPending() && !mapping.trySharedLock().owns_lock(),
                  "Background sync must yield while remap is active");
        }
        // Dirty below byte threshold flushes after idleDelay.
        sync.dirty(128);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (sync.syncCount() < 1 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(sync.syncCount() >= 1 && !sync.isDirty(), "DeferredSync must flush after idleDelay");
        // Crossing maxDirtyBytes flushes promptly without waiting for maxDirtyAge.
        const auto beforeCount = sync.syncCount();
        sync.dirty(2048);
        const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (sync.syncCount() <= beforeCount && std::chrono::steady_clock::now() < deadline2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(sync.syncCount() > beforeCount && !sync.isDirty(), "DeferredSync must flush on maxDirtyBytes");
    }
}
