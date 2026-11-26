#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_storage/tile_database.hpp"
#include "../fixtures/bedrock_world.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <unordered_map>
#include <set>
#include <thread>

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
            // Each successive camera distance selects the next coarser mesh at the origin.
            const Camera camera{epoch, 0, -192.0 * (1 << (level - 1)), 64, 0, 0};
            until([&] { return engine.updateCamera(camera); }, "Camera update rejected");
            until([&] {
                std::lock_guard lock(mutex);
                if (!error.empty()) throw std::runtime_error(error);
                return engine.stats().storedTiles == 8 && rendered[level] == std::pair{epoch, topY};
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
    LodEngine restarted(output, onError);
    runSession(restarted, 1, 2, 2);
    std::lock_guard lock(mutex);
    check(error.empty(), "Unexpected engine error during cross-epoch reopen");
}

using Box = std::array<std::int64_t, 4>;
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
    for (const auto distance : {80.0F, 256.0F}) {
        const Camera camera{1, 0, 8, 70, 8, distance};
        const LodScheduler scheduler;
        const auto cut = scheduler.select(camera, kWorld, 16, 1536, loaded, available);
        check(TileKeys(cut.begin(), cut.end()) == expected && cut.size() == expected.size(),
            "Partial exploration hid fine tiles or drew coarse terrain over the player");
        const auto limited = scheduler.select(camera, kWorld, 16, 8, loaded, available);
        check(limited.size() == 8 && std::ranges::all_of(limited, [&](auto key) { return expected.contains(key); }),
            "GPU budget reintroduced a coarse tile into the vanilla safety region");
    }
    auto expanded = loaded;
    for (int z = 0; z < 2; ++z) {
        for (int x = 2; x < 4; ++x) expanded.insert({x, z});
    }
    const LodScheduler scheduler;
    const auto seam = scheduler.select({1, 0, 8, 70, 16, 81}, kWorld, 16, 1536, expanded, available);
    check(seam.size() + 1 == expected.size() &&
        std::ranges::find(seam, TileKey{kWorld, 0, 0, 1, 0}) == seam.end(),
        "A fully loaded tile 56 blocks from the camera escaped RD5 safe-zone suppression");
    const auto diagonal = scheduler.select({1, 0, 8, 70, 0, 80}, kWorld, 16, 1536, expanded, available);
    check(std::ranges::find(diagonal, TileKey{kWorld, 0, 0, 1, 0}) != diagonal.end(),
        "Circular safe zone incorrectly removed a diagonal edge tile");
    const TileKey edge{kWorld, 0, 0, 7, 0};
    const TileKeys distantPatch{edge, {kWorld, 0, 1, 3, 0}, {kWorld, 0, 2, 1, 0}, {kWorld, 0, 3, 0, 0}};
    check(scheduler.select({1, 0, 0, 70, 0, 256}, kWorld, 16, 1536, {}, distantPatch) == std::vector{edge},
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
    check(fallback.size() + 1 == cut.size() &&
        std::ranges::find(fallback, TileKey{kWorld, 0, 1, -1, 1}) == fallback.end(),
        "One missing child displaced its available siblings");
    const TileKey onlyParent{kWorld, 0, 4, -1, 0};
    check(scheduler.select(camera, kWorld, 64, 10, {}, {onlyParent}) == std::vector{onlyParent},
        "A coarse-only cache lost its fallback");
    check(scheduler.select(camera, kWorld, 64, 10, {}, available).size() == 10, "Active limit was ignored");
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

void testImport(const fs::path& path) {
    const auto world = path / "source";
    writeWorld(world);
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
    engine.closeWorld();
    until([&] { return engine.stats().worldEpoch == 0; }, "Background import session did not close");
    config.worldEpoch = 32;
    until([&] { return engine.openWorld(config); }, "Import cache reopen contention");
    until([&] { return engine.updateCamera({32, 0, 0, 64, 0, 0}); }, "Import cache camera contention");
    until([&] { return engine.stats().storedTiles == 10 && engine.stats().activeTiles > 0; }, "Import cache did not reopen");
    check(!engine.stats().importedTiles, "Warm cache imported the same dimension again");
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
    until([&] { return engine.stats().scannedSectors == 2 && engine.stats().importedTiles == 1; },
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
    const auto style = colors.lookup("minecraft:fixture");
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
              colors.lookup("minecraft:spruce_fence").surface == SpanFlags::None,
          "Fallback families or geometry classification failed");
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
        testLive(scratch.path / "live.sqlite");
        std::cout << "PASS 2x2 live aggregation, persisted LOD0-4, reopen, dirty edit and camera eviction\n";
        testEpochReopen(scratch.path / "epochs.sqlite");
        std::cout << "PASS SQLite reopen 1 -> 2 -> 1: four LOD0 siblings, edited LOD1-4 persisted and uploaded, zero engine errors\n";
        testExploredIsland();
        std::cout << "PASS partial 12x12 island at RD5/RD16, loaded center and GPU budget\n";
        testScheduler();
        std::cout << "PASS aligned non-overlapping rings, fallback, vanilla boundary and active limit\n";
        testCutReplacement(scratch.path / "cut.sqlite");
        std::cout << "PASS parent removal and child uploads in one cut update\n";
        testImport(scratch.path);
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
