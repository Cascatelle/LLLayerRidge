#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_engine/voxel_stream.hpp"
#include "horizon/lod_storage/node_store.hpp"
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
        Camera camera{.epoch=17,.dimension=0};
        until([&]{return engine.updateCamera(camera);},"v2 camera");
        until([&]{return leaves.load()>static_cast<unsigned>(pass);},"GPU-requested leaf beyond 256 chunks");
        until([&]{return engine.setRadius(17,16);},"v2 radius shrink");
        until([&]{return removals.load()>static_cast<unsigned>(pass);},"Far v2 root remained visible after radius shrink");
        engine.closeWorld();
    }
    std::cout << "PASS v2 cold/warm stream at 4096 chunks, page requests, 16-chunk eviction and pre-generation receipt\n";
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
    const std::array refresh{farLeaf};
    stream.changed(refresh);
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(live.contains(farLeaf) && !live.contains(nearLeaf),"Scoped village must displace detail behind camera");
    const auto settled=mutations;
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(mutations==settled,"Repeated GPU requests must not upload and immediately evict a missing leaf");
    camera.forwardZ=-1;
    for(int i=0;i<8;++i) stream.publish(camera,colors);
    check(!live.contains(farLeaf) && live.contains(nearLeaf),"Retargeting the scope must allow detail to migrate");
}

void testV2NearbyImport(const fs::path& path) {
    using namespace horizon::lod::v2;
    const auto world = path / "source";
    writeWorld(world);
    WorldSessionConfig cfg;
    cfg.worldEpoch = 5;
    cfg.worldHash = kWorld;
    cfg.dbPath = path / "cache.mdb";
    cfg.singleplayerWorldDir = world;
    cfg.lodRadiusChunks = 32;
    cfg.nodeOutput = [](auto, auto, auto*, const auto&, const auto&) { return true; };
    std::atomic_bool nearPass{};
    cfg.log = [&](std::string_view line) {
        if (line.starts_with("nearby ready tiles=1 ")) nearPass = true;
    };
    const auto store = NodeStore::openShared(cfg.dbPath);
    LodEngine engine([](auto, auto) { return true; });
    until([&]{ return engine.openWorld(cfg); }, "Opening two-pass v2 survey");
    // The 12-chunk pass includes x=-1. The adjacent tile at x=0..1 straddles its boundary.
    until([&]{ return engine.updateCamera({5, 0, -192, 64, 0, 0}); }, "Starting two-pass v2 survey");
    const NodeKey near{kWorld, 0, 0, -1, -2, 0}, far{kWorld, 0, 0, 0, -1, 0};
    until([&]{ return nearPass && store->contains(near) && store->contains(far); },
          "Two-pass v2 survey lost the nearby tile or the tile across the first-pass boundary");
    std::cout << "PASS v2 nearby-first LevelDB import and wider survey boundary\n";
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
    const auto waterOverlap = scheduler.select({1, 0, 8, 70, 16, 81, 1.36F, true},
        kWorld, 16, 1536, expanded, available);
    check(std::ranges::find(waterOverlap, TileKey{kWorld, 0, 0, 1, 0}) != waterOverlap.end(),
        "Classic MSAA lost the surface in front of distant underwater terrain");
    check(seam.size() + 1 == expected.size() &&
        std::ranges::find(seam, TileKey{kWorld, 0, 0, 1, 0}) == seam.end(),
        "A fully loaded tile 56 blocks from the camera escaped RD5 safe-zone suppression");
    const auto diagonal = scheduler.select({1, 0, 8, 70, 0, 80}, kWorld, 16, 1536, expanded, available);
    check(std::ranges::find(diagonal, TileKey{kWorld, 0, 0, 1, 0}) != diagonal.end(),
        "Circular safe zone incorrectly removed a diagonal edge tile");
    const TileKey outside{kWorld,0,0,12,0};
    check(scheduler.select({1,0,0,64,0,0},kWorld,16,1536,{},TileKeys{outside}).empty(),
        "A short menu radius selected terrain outside the requested distance");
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
    check(fallback.size() + 1 == cut.size() &&
        std::ranges::find(fallback, TileKey{kWorld, 0, 1, -1, 1}) == fallback.end(),
        "One missing child displaced its available siblings");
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
        testVoxelStream(scratch.path/"v2"/"stream.mdb");
        testScopedResidency(scratch.path/"v2"/"scoped.mdb");
        testV2NearbyImport(scratch.path/"v2-nearby");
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
