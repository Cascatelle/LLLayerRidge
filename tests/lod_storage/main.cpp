#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"
#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_storage/tile_codec.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"
#include <map>
#include "horizon/lod_storage/cache_library.hpp"

#include "../fixtures/bedrock_world.hpp"
#include "mesh_page_cache_test.hpp"
#include "lmdb_overhaul_test.hpp"
#include "leveldb_seek_test.hpp"
#include <sqlite3.h>
#include <lmdb.h>
#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <thread>

namespace {

using namespace horizon::lod;
using namespace horizon::lod_storage;
using namespace horizon::leveldb_importer;
namespace fs = std::filesystem;
using namespace horizon::tests;

template <class Error = std::runtime_error, class F>
void rejected(F&& action, const char* description) {
    try {
        action();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(description);
}

void compareTiles(const LodTile& a, const LodTile& b) {
    check(a.key == b.key && a.revision == b.revision && a.worldEpoch == b.worldEpoch && a.coverage == b.coverage &&
        a.columnSpanOffset == b.columnSpanOffset && a.spans == b.spans && a.materialPalette == b.materialPalette &&
        a.biomePalette == b.biomePalette && a.sampledSections == b.sampledSections, "Tile round-trip changed fields");
}

void testLegacySkyReceipts(const fs::path& path) {
    LodTile tile;
    tile.key = {31,0,0,0,0};
    tile.sampledSections = SectionRange{-4,19};
    tile.coverage.fill(ColumnCoverage::KnownAir);
    tile.coverage[0] = ColumnCoverage::Occupied;
    tile.materialPalette.emplace_back("minecraft:sand");
    tile.spans.push_back({63,64,1,0,0,0,static_cast<std::uint8_t>(SpanFlags::Opaque),0});
    std::fill(tile.columnSpanOffset.begin()+1,tile.columnSpanOffset.end(),1);
    {
        TileDatabase db(path);
        db.putBatch(std::span{&tile,1},std::array{TileDatabase::GeneratedCoverage{tile.key,15}});
    }
    sqlite3* raw{};
    check(sqlite3_open(path.string().c_str(),&raw)==SQLITE_OK,"Open old sky fixture");
    const std::unique_ptr<sqlite3,decltype(&sqlite3_close)> handle(raw,sqlite3_close);
    check(sqlite3_exec(raw,"PRAGMA user_version=15",nullptr,nullptr,nullptr)==SQLITE_OK,"Prepare old receipts");
    {
        TileDatabase db(path);
        check(db.generatedCoverage(31,0).empty(),"Unchecked legacy sky must not skip server validation");
    }
    {
        TileDatabase db(path);
        const auto restored = db.backfillGeneratedSky(31,1);
        check(restored.size()==1 && restored[0].mask==14 && db.generatedCoverage(31,0).at(0).mask==14,
              "Only the overworld chunk with a zero-sky surface should be resampled");
        check(db.getTile(tile.key).has_value() && db.backfillGeneratedSky(31,1).empty(),
              "Migration must keep existing terrain and finish across reopen");
    }
}

void testCacheLibrary(const fs::path& root) {
    fs::create_directories(root);
    const std::string source = "000000000000001f-0000000000000001.sqlite";
    const std::string target = "000000000000001e-0000000000000002.sqlite";
    const CacheIdentity original{"Origin", "save/a", 54321, 1}, clone{"Clone", "save/b", 54321, 1};
    LodTile tile;
    tile.key = {31, 1, 0, -2, 4};
    tile.coverage.fill(ColumnCoverage::KnownAir);
    TileDatabase live(root/source);
    live.putBatch(std::span{&tile,1}, std::array{TileDatabase::GeneratedCoverage{tile.key,7}});
    { TileDatabase dst(root/target); }
    identifyCache(root/source,original,31);
    identifyCache(root/target,clone,30);
    {
        CacheLease active(root/target);
        rejected([&]{copyCache(root,source,target);}, "Overwrote an active target");
        rejected([&]{deleteCache(root,target);}, "Deleted an active target");
    }
    copyCache(root,source,target);
    {
        TileDatabase dst(root/target,DatabaseMode::ReadOnly);
        check(dst.getTile(tile.key).has_value() && dst.generatedCoverage(31,1).size()==1, "Copied cache lost tiles or receipts");
    }
    auto entries=listCaches(root);
    auto entry=std::ranges::find(entries,target,&CacheEntry::file);
    check(entry!=entries.end() && entry->world==31 && entry->owner && entry->owner->location=="save/b","Copied cache lost its payload identity or target owner");
    identifyCache(root/target,{"Other","save/c",65432,1},30);
    rejected([&]{copyCache(root,source,target);}, "Unrelated seeds accepted");
    rejected([&]{deleteCache(root,"../"+source);}, "Delete accepted path traversal");
    deleteCache(root,target);
    check(!fs::exists(root/target) && live.getTile(tile.key).has_value(),"Deleting a copy damaged its source");
}

void testTileCache(const fs::path& root) {
    LodTile tile;
    tile.key = {0xf123456789abcdefULL, -1, 0, -9, 5};
    tile.worldEpoch = -99;
    tile.revision = 0xf000000000000002ULL;
    tile.sampledSections = SectionRange{-4, 7};
    tile.coverage[0] = ColumnCoverage::Occupied;
    tile.coverage[1] = ColumnCoverage::KnownAir;
    tile.materialPalette.emplace_back("minecraft:deepslate");
    tile.biomePalette.emplace_back("minecraft:plains");
    tile.spans.push_back({-64, -10, 1, 1, 4, 1, static_cast<std::uint8_t>(SpanFlags::Opaque), 33});
    std::fill(tile.columnSpanOffset.begin() + 1, tile.columnSpanOffset.end(), 1);
    auto encoded = TileCodec::encode(tile);
    compareTiles(tile, TileCodec::decode(encoded.payload, encoded.uncompressedBytes));
    rejected([&] { static_cast<void>(TileCodec::decode(encoded.payload, kMaxTileBytes + 1)); },
        "Codec accepted oversized tile");
    rejected([&] { static_cast<void>(TileCodec::decode(encoded.payload, encoded.uncompressedBytes + 1)); },
        "Codec accepted wrong decompressed size");
    encoded.payload.back() ^= 1;
    rejected([&] { static_cast<void>(TileCodec::decode(encoded.payload, encoded.uncompressedBytes)); },
        "Codec accepted bad frame checksum");
    encoded.payload.pop_back();
    rejected([&] { static_cast<void>(TileCodec::decode(encoded.payload, encoded.uncompressedBytes)); },
        "Codec accepted a truncated frame");

    const auto path = root / u8"瓦片缓存.sqlite";
    auto other = tile;
    other.key.tileX++;
    other.materialPalette.at(1) = "minecraft:glass_pane";
    {
        TileDatabase db(path);
        db.putBatch(std::array{tile, other});
        rejected<std::invalid_argument>([&] { db.replaceWorldFrom(path.parent_path() / "." / path.filename(),tile.key.worldHash,-1); },
                 "Replacing a world from the same cache must be rejected");
        const auto missing = root / "missing-input.sqlite";
        rejected<std::invalid_argument>([&] { db.replaceWorldFrom(missing,tile.key.worldHash,-1); },"Missing staging file was accepted");
        check(!fs::exists(missing) && db.stats().tileCount == 2,"A rejected import changed the cache or staging path");
        tile.revision++;
        db.putBatch(std::span{&tile, 1});
        const auto stats = db.stats();
        check(stats.tileCount == 2 && stats.tilesPerLod[0] == 2 && stats.compressedBytes < stats.uncompressedBytes,
            "Unexpected cache statistics");
        const auto rectangle = db.queryRect(tile.key.worldHash, -1, 0, -9, 4, -8, 5);
        check(rectangle.size() == 2 && db.queryRect(tile.key.worldHash, 0, 0, -9, 4, -8, 5).empty(),
            "Rectangle query used the wrong bounds, level or dimension");
        compareTiles(tile, rectangle[0]);
        compareTiles(other, rectangle[1]);
    }
    {
        const TileDatabase db(path, DatabaseMode::ReadOnly);
        const auto reopened = db.getTile(tile.key);
        check(reopened.has_value(), "Missing tile on reopen");
        compareTiles(tile, *reopened);
        check(db.surfaceDetails(tile.key.worldHash, -1) == std::vector{other.key},
            "A surface pane must retain its detail marker after reopening the cache");
    }
    {
        TileDatabase db(path);
        other.materialPalette.at(1) = "minecraft:stone";
        ++other.revision;
        db.putBatch(std::span{&other, 1});
        check(db.surfaceDetails(tile.key.worldHash, -1).empty(),
            "Replacing the last visible detail must remove its refinement marker");
    }
    sqlite3* raw = nullptr;
    const auto dbPath = path.u8string();
    const std::string sqlPath(dbPath.begin(), dbPath.end());
    const auto open = sqlite3_open(sqlPath.c_str(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> direct(raw, sqlite3_close);
    check(open == SQLITE_OK, "Unable to reopen SQLite fixture directly");
    {
        TileDatabase cache(path);
        other.materialPalette.at(1) = "minecraft:glass_pane";
        cache.putBatch(std::span{&other,1});
    }
    check(sqlite3_exec(raw,"PRAGMA user_version=12; DROP TABLE detail_backfill; DELETE FROM surface_details",
        nullptr,nullptr,nullptr) == SQLITE_OK,"Could not prepare a pre-index cache");
    {
        TileDatabase cache(path);
        check(cache.backfillSurfaceDetails(tile.key.worldHash,-1,1).size()==1,"Detail migration exceeded its budget");
    }
    {
        TileDatabase cache(path);
        check(cache.backfillSurfaceDetails(tile.key.worldHash,-1,4).size()==1 &&
              cache.surfaceDetails(tile.key.worldHash,-1)==std::vector{other.key} &&
              cache.backfillSurfaceDetails(tile.key.worldHash,-1,4).empty(),
              "Interrupted migration must index remote cached details without rendering those tiles");
    }
    sqlite3_stmt* statement = nullptr;
    const auto prepare = sqlite3_prepare_v2(raw, "PRAGMA journal_mode", -1, &statement, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> journal(statement, sqlite3_finalize);
    check(prepare == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW &&
        std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "wal",
        "Cache is not using SQLite WAL");
    check(sqlite3_reset(statement) == SQLITE_OK &&
        sqlite3_exec(raw, "UPDATE tiles SET payload=x'001122' WHERE tile_x=-9", nullptr, nullptr, nullptr) == SQLITE_OK,
        "Could not create damaged database fixture");
    const TileDatabase db(path, DatabaseMode::ReadOnly);
    rejected([&] { static_cast<void>(db.getTile(tile.key)); }, "Database accepted damaged tile blob");

    {
        TileDatabase cache(path);
        bool discarded{};
        check(!cache.readRecoverableTile(tile.key,discarded) && discarded,
            "A damaged cached tile must be recoverable without resetting the world");
        check(cache.readRecoverableTile(other.key,discarded).has_value() && !discarded && cache.stats().tileCount == 1,
            "Recovering a damaged tile lost a healthy neighbor");
        cache.putBatch(std::span{&tile,1});
        compareTiles(tile,*cache.readRecoverableTile(tile.key,discarded));
        check(sqlite3_exec(raw,"UPDATE tiles SET format_version='broken' WHERE tile_x=-9",nullptr,nullptr,nullptr)==SQLITE_OK,
            "Could not prepare malformed version column");
        check(!cache.readRecoverableTile(tile.key,discarded) && discarded && cache.stats().tileCount == 1,
            "A malformed version column disabled recovery for the surrounding world");
        cache.putBatch(std::span{&tile,1});
    }
    {
        TileDatabase first(":memory:"), second(":memory:");
        first.putBatch(std::span{&tile,1});
        check(!second.getTile(tile.key), "Two unidentified connections shared a session-local cache");
    }
    const auto asyncPath = root / "async.sqlite";
    {
        AsyncTileStore async(asyncPath, 1);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!async.tryEnqueue(std::move(other))) {
            check(std::chrono::steady_clock::now() < deadline, "Async writer could not accept a tile");
            std::this_thread::yield();
        }
        async.flush();
    }
    check(TileDatabase(asyncPath, DatabaseMode::ReadOnly).stats().tileCount == 1, "Async writer lost queued tile");
}

void testDecorationStates() {
    const auto verify = [](std::string_view name, auto writeStates, std::uint8_t shape, unsigned light) {
        Bytes data{9,1,0,0}; // v9, one uniform storage, section Y=0
        nbtTag(data,10,"");
        nbtTag(data,8,"name"); nbtString(data,name);
        nbtTag(data,10,"states");
        writeStates(data);
        data.push_back(0); data.push_back(0);
        auto decoded = decodeSubChunk({{0,0,0,0},0,data});
        check(decoded.has_value(),"Decoration subchunk must decode");
        auto& snapshot = decoded->snapshot;
        check(snapshot.materialShapes.at(snapshot.mainLayer[0]) == shape,"Bedrock palette lost a decoration state");
        applyOfflineSky(std::span{&snapshot,1},0,ColorLut{});
        check(snapshot.blockLight[0] == light,"Offline light must respect the decoration state");
        check(snapshot.skyLight[0] == 15,"A partial decoration must not close the offline sky column");
    };
    const auto noState = [](Bytes&){};
    const auto extinguished = [](Bytes& b){ nbtTag(b,1,"extinguished"); b.push_back(1); };
    for (const auto name : {"minecraft:campfire","minecraft:soul_campfire"}) {
        verify(name,noState,kCampfireShape,name==std::string_view{"minecraft:campfire"} ? 15 : 10);
        verify(name,extinguished,kExtinguishedCampfireShape,0);
    }
    for (int i=2; i<=5; ++i) {
        verify("minecraft:ladder",[&](Bytes& b){nbtTag(b,3,"facing_direction"); little(b,i);},kLadderShape+i-2,0);
    }
    verify("minecraft:ladder",[](Bytes& b){nbtTag(b,8,"minecraft:cardinal_direction"); nbtString(b,"east");},kLadderShape+3,0);
    verify("minecraft:ladder",noState,kLadderShape,0);
    const auto wallTorch = [](Bytes& b){nbtTag(b,8,"torch_facing_direction"); nbtString(b,"north");};
    verify("minecraft:redstone_torch",wallTorch,kTorchShape+3,7);
    verify("minecraft:unlit_redstone_torch",wallTorch,kTorchShape+3,0);
    verify("minecraft:oak_fence_gate",[](Bytes& b) {
        nbtTag(b,8,"minecraft:cardinal_direction"); nbtString(b,"west");
        nbtTag(b,1,"in_wall_bit"); b.push_back(1);
        nbtTag(b,1,"open_bit"); b.push_back(1);
    },gateShape("west",0,true,true),0);
    for (std::string_view name : {"minecraft:barrier", "minecraft:structure_void",
                                  "minecraft:invisible_bedrock", "minecraft:light_block_0"}) {
        Bytes data{9, 1, 0, 0};
        nbtTag(data, 10, "");
        nbtTag(data, 8, "name"); nbtString(data, name);
        nbtTag(data, 10, "states");
        data.push_back(0); data.push_back(0);
        auto decoded = decodeSubChunk({{0, 0, 0, 0}, 0, data});
        check(decoded.has_value(), "Invisible technical subchunk must decode");
        auto& snapshot = decoded->snapshot;
        check(snapshot.mainLayer[0] == kAirMaterialId, "Non-emitting invisible technical block must decode as air");
        applyOfflineSky(std::span{&snapshot, 1}, 0, ColorLut{});
        check(snapshot.skyLight[0] == 15 && snapshot.blockLight[0] == 0,
              "Non-emitting invisible technical block must not block sky or emit light");
    }
    verify("minecraft:light_block_12", noState, 0, 12);
}

void testReader(const fs::path& world) {
    const BedrockLevelDb reader(world / "db");
    std::size_t seen = 0;
    bool gotWater = false, gotPrevious = false, gotDimension = false, gotWal = false;
    const auto stats = reader.forEachSubChunk([&](const RawSubChunkRecord& record) {
        ++seen;
        check(record.key != SubChunkKey{-1, 1, 0, -1}, "WAL tombstone did not suppress SSTable value");
        if (record.key == SubChunkKey{-1, 1, 0, -3}) {
            const auto decoded = decodeSubChunk(record);
            check(record.sequence == 5 && decoded && decoded->hasWaterOverlay && decoded->snapshot.extraLayer,
                "SSTable merge or water overlay is incorrect");
            const auto& snapshot = decoded->snapshot;
            const auto cell = SubChunkSnapshot::blockIndex(1, 2, 3);
            check(snapshot.materialPalette.at(snapshot.mainLayer[cell]) == "minecraft:grass_block" &&
                snapshot.mainLayer[SubChunkSnapshot::blockIndex(2, 1, 3)] == kAirMaterialId &&
                snapshot.materialPalette.at((*snapshot.extraLayer)[cell]) == "minecraft:water",
                "Subchunk decoder transposed Bedrock block coordinates");
            gotWater = true;
        }
        if (record.key == SubChunkKey{-1, 1, 0, -2}) {
            const auto decoded = decodeSubChunk(record);
            check(record.sequence == 21 && decoded && decoded->snapshot.materialPalette.at(1) == "minecraft:sand",
                "Fragmented WAL data did not override the existing SSTable value");
            gotWal = true;
        }
        gotPrevious |= record.key == SubChunkKey{1, 1, 0, -2} && record.sequence == 14;
        gotDimension |= record.key == SubChunkKey{2, 2, 1, 1};
        return true;
    });
    check(seen == 8 && gotWater && gotPrevious && gotDimension && gotWal && stats.sstables == 2 &&
        stats.walFiles == 2 && stats.tombstones == 1 && stats.incompleteWalTails == 1 &&
        stats.rawBlocks == 1 && stats.snappyBlocks == 1 && stats.zlibBlocks == 1 && stats.zlibRawBlocks == 1,
        "Unexpected LevelDB scan statistics");
    seen = 0;
    static_cast<void>(reader.forEachSubChunk([&](const auto&) { ++seen; return false; }));
    check(seen == 1, "Reader did not stop on visitor request");
    bool appended = false;
    (void)reader.forEachSubChunk([&](const auto&) {
        if (!appended) {
            std::ofstream out(world/"db"/"000010.log",std::ios::app | std::ios::binary);
            out.put(0);
            check(static_cast<bool>(out), "Live WAL append was blocked");
            appended = true;
        }
        return true;
    });
    check(appended,"WAL prefix test did not run");
    auto mismatched = uniform(9, -4, "minecraft:stone");
    rejected([&] { static_cast<void>(decodeSubChunk({{0, 0, 0, -1}, 0, mismatched})); },
        "Subchunk decoder accepted a mismatch between key and payload Y");
}

void testImport(const fs::path& world, const fs::path& output) {
    ImportOptions opts;
    opts.worldDir = world;
    opts.outDb = output;
    opts.maxRadiusChunks = 0;
    const auto stats = importBedrockWorld(opts);
    check(stats.decodedSubChunks == 5 && stats.negativeYSubChunks == 5 && stats.waterLayerSubChunks == 1 &&
        stats.skippedSubChunks == 1 && stats.failedSubChunks == 1 && stats.offlineLight && stats.levelDb.filtered == 2,
        "Unexpected importer subchunk statistics");
    check(stats.generated.tileCount == 10 && stats.generated.tilesPerLod[0] == 2 && stats.generated.tilesPerLod[4] == 2,
        "Import did not produce all five LODs");
    {
        const TileDatabase db(output, DatabaseMode::ReadOnly);
        const auto tile = db.getTile({stats.worldHash, 0, 0, -1, 0});
        const auto parent = db.getTile({stats.worldHash, 0, 1, -1, 0});
        check(tile && parent && tile->sampledSections == SectionRange{-4, -2} &&
            parent->sampledSections == tile->sampledSections && tile->revision == 21 && parent->revision == tile->revision &&
            tile->worldEpoch == parent->worldEpoch, "Tile ingest or ancestry metadata is incorrect");
        const auto spans = tile->columnSpans(19 * kTileCols + 17);
        check(std::ranges::any_of(spans, [&](const HeightSpan& span) {
            return span.y0 == -46 && tile->materialPalette[span.materialId] == "minecraft:grass_block";
        }), "Decoded block did not reach its expected world column");
        const auto legacy = db.getTile({stats.worldHash,0,0,0,0});
        const auto modernSpans = tile->columnSpans(19*kTileCols+17);
        const auto oldSpans = legacy->columnSpans(19*kTileCols+17);
        check(!modernSpans.empty() && !oldSpans.empty() &&
            tile->biomePalette.at(modernSpans.back().biomeId) == "minecraft:cherry_grove" &&
            legacy->biomePalette.at(oldSpans.back().biomeId) == "minecraft:jungle",
            "3D/repeated biome storage or 2D corruption fallback transposed a column");
        std::cout << "PASS Data3D packed + repeated section, damaged Data3D -> Data2D, asymmetric X/Z column\n";
        for (const auto* level : {&*tile, &*parent}) {
            const auto mesh = buildTileMesh(*level, ColorLut{});
            check(!mesh.opaqueIndices.empty() && !mesh.waterIndices.empty(), "Stored tile lost solid or water geometry");
        }
        check(db.stats().compressedBytes == stats.generated.compressedBytes, "Published tile statistics differ");
    }
    opts.dimension = 1;
    check(importBedrockWorld(opts).decodedSubChunks == 1, "Non-overworld dimension was not selected correctly");
    {
        TileDatabase db(output, DatabaseMode::ReadOnly);
        const auto tile = db.getTile({stats.worldHash, 1, 0, 1, 1});
        check(tile && !tile->spans.empty() && tile->biomePalette == std::vector<std::string>{"minecraft:unknown"},
            "Corrupt optional biome record prevented otherwise valid Nether terrain from loading");
        std::cout << "PASS corrupt Data3D without Data2D preserves terrain with default biome\n";
    }
    opts.dimension = 0;
    opts.maxRadiusChunks = 1;
    opts.centerChunkX = -1;
    opts.centerChunkZ = 1;
    opts.maxLod = 1;
    const auto second = importBedrockWorld(opts);
    const TileDatabase db(output, DatabaseMode::ReadOnly);
    check(second.worldHash == stats.worldHash && second.generated.tileCount == 2 && db.stats().tileCount == 7 &&
        db.stats(0).tileCount == 2 && db.stats(1).tileCount == 5 &&
        !db.getTile({stats.worldHash, 0, 4, -1, 0}) && db.getTile({stats.worldHash, 1, 4, 0, 0}),
        "Reimport did not replace only its own world and dimension");
    opts.outDb = world / "db" / "forbidden.sqlite";
    try {
        static_cast<void>(importBedrockWorld(opts));
        throw std::runtime_error("Importer accepted an output inside the save");
    } catch (const std::invalid_argument&) {
        check(!fs::exists(opts.outDb), "Importer modified the source save");
    }
}

void testVoxelWorld(const fs::path& world,const fs::path& file) {
    using namespace horizon::lod::v2;
    const NodeKey leaf{19,0,0,-1,-2,0};
    const NodeKey root{19,0,9,-1,-1,0};
    {
        NodeStore store(file);
        ImportOptions opts;
        opts.worldDir=world; opts.outDb=file; opts.worldHash=19; opts.maxRadiusChunks=0;
        opts.sectionRange=SectionRange{-4,2};
        opts.streamSections=[&](std::vector<SubChunkSnapshot>&& sections, std::stop_token) {
            std::vector<const SubChunkSnapshot*> refs;
            for (const auto& s : sections) refs.push_back(&s);
            store.ingest(19,0,refs);
        };
        const auto result=importBedrockWorld(opts);
        check(result.decodedSubChunks==5 && result.generated.tileCount==0,"v2 decoder used column-span path");
        auto n=store.get(leaf);
        check(n.has_value() && n->at(17,18,19).coverage()==Coverage::Occupied,"Negative-Y fixture lost");
        const auto v=n->at(17,18,19);
        check(n->materialPalette.at(v.materialId)=="minecraft:grass_block" &&
              n->biomePalette.at(v.biomeId)=="minecraft:cherry_grove","Voxel palette coordinates disagree");
        check(store.get(root).has_value() && !store.get({19,1,9,-1,-1,0}),"3D root isolation");
        NodeNeighbors halo;
        halo.presentMask=1;
        check(readVoxel(*n,halo,-1,0,0).state==Coverage::NotResident &&
              readVoxel(*n,halo,32,0,0).state==Coverage::Unsampled,"Missing/residency distinction");
        SubChunkSnapshot s;
        s.chunkX=-1; s.sectionY=-3; s.chunkZ=1;
        s.materialPalette={"minecraft:air","minecraft:oak_leaves","minecraft:water"};
        s.materialShapes={0,7,3};
        s.extraLayer.emplace();
        auto i=SubChunkSnapshot::blockIndex(1,2,3);
        s.mainLayer[i]=1; (*s.extraLayer)[i]=2; s.skyLight[i]=11; s.blockLight[i]=6;
        const std::array<const SubChunkSnapshot*,1> one{&s};
        const std::array<std::array<int,2>,1> receipt{{{-1,1}}}, badReceipt{{{99,99}}};
        const auto changed=store.ingest(19,0,one,receipt);
        check(changed.size()==10 && changed.back()==root,"Changed more than the leaf and its nine ancestors");
        // One minority material changes the leaf while all coarser representatives stay stone.
        SubChunkSnapshot stone;
        stone.materialPalette = {"minecraft:air", "minecraft:stone", "minecraft:dirt"};
        stone.mainLayer.fill(1);
        const std::array<const SubChunkSnapshot*, 1> patch{&stone};
        store.ingest(22, 0, patch);
        const auto patchKey = leafKey(22, 0, stone);
        const auto parent = parentKey(patchKey);
        const auto oldParent = store.get(parent);
        stone.mainLayer[SubChunkSnapshot::blockIndex(1, 1, 1)] = 2;
        const auto edited = store.ingest(22, 0, patch);
        check(edited == std::vector{patchKey} && store.get(parent)->revision == oldParent->revision,
              "An unchanged LOD representative was rewritten or published");
        // Adding an octant must still publish the parent's new child mask.
        stone.chunkX = 2;
        const auto expanded = store.ingest(22, 0, patch);
        check(std::ranges::find(expanded, parent) != expanded.end() &&
              store.get(parent)->childMask != oldParent->childMask, "New octant missing after incremental ingest");
        // A lagging disk import fills holes while retaining this session's newer live block.
        SubChunkSnapshot live;
        live.chunkX=25; live.chunkZ=2; live.sectionY=1;
        live.materialPalette.push_back("minecraft:glass"); live.mainLayer[0]=1;
        store.ingest(19,0,std::array<const SubChunkSnapshot*,1>{&live},{},std::array<std::uint64_t,1>{100});
        auto disk=live;
        disk.materialPalette[1]="minecraft:stone"; disk.mainLayer.fill(1);
        store.ingest(19,0,std::array<const SubChunkSnapshot*,1>{&disk},{},{},true);
        auto late=live;
        late.materialPalette[1]="minecraft:dirt";
        store.ingest(19,0,std::array<const SubChunkSnapshot*,1>{&late},{},std::array<std::uint64_t,1>{99});
        auto combined=store.get(leafKey(19,0,live));
        check(combined->materialPalette.at(combined->at(16,16,0).materialId)=="minecraft:glass" &&
              combined->materialPalette.at(combined->at(17,16,0).materialId)=="minecraft:stone",
              "Late input overwrote live data or failed to fill an unobserved voxel");
        auto invalid=s;
        invalid.mainLayer[i]=1234;
        const std::array<const SubChunkSnapshot*,1> bad{&invalid};
        rejected<std::out_of_range>([&]{store.ingest(19,0,bad,badReceipt);},"Invalid update committed");
    }
    NodeStore reopened(file);
    const auto n=reopened.get(leaf);
    const auto v=n->at(17,18,19);
    check(v.shape==7 && v.extraShape==3 && v.skyLight==11 && v.blockLight==6 &&
          n->materialPalette.at(v.extraMaterialId)=="minecraft:water" && reopened.generated(19,0,-1,1) &&
          !reopened.generated(19,0,99,99),"Persistent voxel or atomic receipt lost");
    std::cout << "PASS v2 LevelDB -> 32^3 -> LMDB/Zstd LOD0-9, overlay, negative Y, halo, rollback and reopen\n";
}

void storageBenchmark(const fs::path& path) {
    using namespace horizon::lod::v2;
    using Clock = std::chrono::steady_clock;
    NodeStore store(path);
    std::vector<SubChunkSnapshot> sections(64);
    std::vector<const SubChunkSnapshot*> refs;
    std::vector<NodeKey> keys;
    for (int i=0;i<64;++i) {
        auto& s=sections[i];
        s.chunkX=2*(i%8); s.chunkZ=2*(i/8);
        s.materialPalette.emplace_back("minecraft:stone");
        for (unsigned k=0;k<s.mainLayer.size();++k) s.mainLayer[k]=(k*13u%59)<37;
        refs.push_back(&s);
        keys.push_back(leafKey(31,0,s));
    }
    const auto begin=Clock::now();
    store.ingest(31,0,refs);
    const auto committed=Clock::now();
    for (unsigned r=0;r<11;++r) {
        auto halo=store.readBatch(keys);
        for (auto k:keys) check(halo.decode(k)!=nullptr,"Benchmark leaf missing");
    }
    const auto done=Clock::now();
    std::cout << "ingest_us " << std::chrono::duration<double,std::micro>(committed-begin).count()
              << " read_decode_us " << std::chrono::duration<double,std::micro>(done-committed).count()
              << " decodes " << store.readStats().batchDecodes << std::endl;
}

void testEditHalo(const fs::path& file) {
    using namespace horizon::lod::v2;
    NodeStore store(file);
    SubChunkSnapshot section;
    section.materialPalette.push_back("minecraft:stone");
    section.mainLayer.fill(0);
    const auto key=leafKey(31,0,section);
    NodeStore::BoundaryMasks masks;
    const auto edit = [&](unsigned x,unsigned y,unsigned z) {
        section.mainLayer[SubChunkSnapshot::blockIndex(x,y,z)] = 1;
        store.ingest(31,0,std::array<const SubChunkSnapshot*,1>{&section},{},{},false,&masks);
        return masks.at(key);
    };
    edit(3,3,3);
    check(edit(4,4,4)==0,"An interior edit dirtied its neighbors");
    check(edit(0,5,8)==1,"West edge must dirty only the west neighbor");
    check(edit(0,5,0)==(1|16|64),"Northwest corner did not dirty the diagonal biome sample");
}

void testVoxelReadBatch(const fs::path& file) {
    using namespace horizon::lod::v2;
    SubChunkSnapshot center;
    center.materialPalette = {"minecraft:air", "minecraft:stone"};
    center.mainLayer.fill(1);
    auto east = center;
    east.chunkX = 2;
    auto nextEast = center;
    nextEast.chunkX = 4;
    const auto centerKey = leafKey(31, 0, center);
    const auto eastKey = leafKey(31, 0, east);
    const auto nextEastKey = leafKey(31, 0, nextEast);
    const std::array keys{centerKey, eastKey, eastKey, nextEastKey, nextEastKey, centerKey};
    std::optional<std::uint64_t> persistedStamp;
    {
        NodeStore store(file);
        const std::array<const SubChunkSnapshot*, 2> pair{&center, &east};
        store.ingest(31, 0, pair);
        const auto beforeProbe = store.readStats();
        const auto stamps = store.readStamps(keys);
        const auto before = store.readStats();
        check(stamps.size() == keys.size() && stamps[0] && stamps[1] && stamps[2] == stamps[1] &&
                  !stamps[3] && !stamps[4] && stamps[5] == stamps[0] && store.readStamps({}).empty() &&
                  before.batchReads == beforeProbe.batchReads + 1 &&
                  before.batchLookups == beforeProbe.batchLookups + keys.size() &&
                  before.compressedBytes == beforeProbe.compressedBytes && before.batchDecodes == beforeProbe.batchDecodes &&
                  store.readStats().batchReads == before.batchReads,
              "Stamp-only lookup must preserve key order and count reads without copying or decoding frames");
        auto snapshot = store.readBatch(keys);
        for (std::size_t i = 0; i < keys.size(); ++i)
            check(stamps[i] == snapshot.stamp(keys[i]), "Stamp-only hash differs from ReadBatch");
        const auto centerStamp = snapshot.stamp(centerKey);
        const auto eastStamp = snapshot.stamp(eastKey);
        const auto reads = store.readStats();
        check(centerStamp && eastStamp && !snapshot.stamp(nextEastKey) && !snapshot.decode(nextEastKey),
              "Batch stamps must distinguish missing nodes without a decode");
        check(reads.pointReads == before.pointReads && reads.batchReads == before.batchReads + 1 &&
                  reads.batchLookups == before.batchLookups + 3 && reads.compressedBytes > before.compressedBytes &&
                  store.readStats().batchDecodes == before.batchDecodes,
              "Batch must use one transaction, deduplicate keys and leave metadata reads compressed");
        check(!store.readBatch({}).stamp(centerKey) && store.readStats().batchReads == reads.batchReads,
              "Empty batch unexpectedly opened a transaction");

        center.materialPalette[1] = "minecraft:dirt";
        east.materialPalette[1] = "minecraft:grass_block";
        store.ingest(31, 0, std::array<const SubChunkSnapshot*, 3>{&center, &east, &nextEast});
        const auto* oldCenter = snapshot.decode(centerKey);
        const auto* oldEast = snapshot.decode(eastKey);
        check(oldCenter && oldEast && oldCenter->revision == oldEast->revision &&
                  oldCenter->materialPalette.at(oldCenter->at(0, 0, 0).materialId) == "minecraft:stone" &&
                  oldEast->materialPalette.at(oldEast->at(0, 0, 0).materialId) == "minecraft:stone" &&
                  !snapshot.decode(nextEastKey) && snapshot.stamp(eastKey) == eastStamp,
              "Owned batch mixed old and new center/halo data after a commit");
        check(snapshot.decode(eastKey) == oldEast && store.readStats().batchDecodes == before.batchDecodes + 2,
              "An overlapping halo was decoded more than once");

        auto updated = store.readBatch(keys);
        const auto* newCenter = updated.decode(centerKey);
        const auto* newEast = updated.decode(eastKey);
        const auto* newNeighbor = updated.decode(nextEastKey);
        const auto coldDecodes = store.readStats().batchDecodes;
        for (unsigned n=0;n<11;++n) {
            auto halo=store.readBatch(keys);
            check(halo.decode(centerKey)==newCenter && halo.decode(eastKey)==newEast,"Shared decoded halo not reused");
        }
        check(store.readStats().batchDecodes == coldDecodes,"Warm halo unexpectedly decompressed");
        persistedStamp = updated.stamp(centerKey);
        check(persistedStamp && persistedStamp != centerStamp && updated.stamp(eastKey) != eastStamp &&
                  updated.stamp(nextEastKey) && newCenter && newEast && newNeighbor &&
                  newCenter->revision > oldCenter->revision && newCenter->revision == newEast->revision &&
                  newCenter->revision == newNeighbor->revision,
              "New batch did not observe the atomic center/halo update and missing-to-present transition");
    }
    const NodeStore reopened(file);
    check(reopened.readBatch(keys).stamp(centerKey) == persistedStamp && reopened.readStats().batchDecodes == 0,
          "Persisted dependency stamp changed on reopen or required decoding");

    const auto fresh = [&](const SubChunkSnapshot& section) {
        NodeStore store(":memory:");
        store.ingest(31, 0, std::array{&section});
        return store.readBatch(keys);
    };
    auto dirt = fresh(center);
    center.materialPalette[1] = "minecraft:stone";
    auto stone = fresh(center);
    const auto* dirtNode = dirt.decode(centerKey);
    const auto* stoneNode = stone.decode(centerKey);
    check(dirtNode && stoneNode && dirtNode->revision == stoneNode->revision &&
              dirt.stamp(centerKey) != stone.stamp(centerKey),
          "A rebuilt database with reused transaction IDs cannot reuse stale mesh dependencies");
    std::cout << "PASS v2 batched center/halo snapshot, overlapping dependencies and lazy decode\n";
}

void testLegacyStamps(const fs::path& file) {
    using namespace horizon::lod::v2;
    {
        NodeStore create(file);
        SubChunkSnapshot section;
        section.chunkX = 4;
        section.materialPalette.push_back("minecraft:stone");
        section.mainLayer[0] = 1;
        create.ingest(0, 0, std::array<const SubChunkSnapshot*, 1>{&section});
    }
    MDB_env* envRaw{};
    const auto ok = [](int rc) { check(rc == MDB_SUCCESS, mdb_strerror(rc)); };
    ok(mdb_env_create(&envRaw));
    {
        const std::unique_ptr<MDB_env, decltype(&mdb_env_close)> env(envRaw, mdb_env_close);
        ok(mdb_env_set_maxdbs(envRaw, 2));
        const auto name = file.u8string();
        ok(mdb_env_open(envRaw, reinterpret_cast<const char*>(name.c_str()), MDB_NOSUBDIR, 0664));
        MDB_txn* txn{};
        ok(mdb_txn_begin(envRaw, nullptr, 0, &txn));
        MDB_dbi nodes{};
        ok(mdb_dbi_open(txn, "nodes", 0, &nodes));
        Bytes payload{'H','B','N','1'};
        little(payload, std::uint64_t{7});
        payload.insert(payload.end(), {0, 0}); // Child mask and empty flag.
        const auto names = [&](std::initializer_list<std::string_view> values) {
            little(payload, static_cast<std::uint16_t>(values.size()));
            for (const auto name : values) {
                little(payload, static_cast<std::uint16_t>(name.size()));
                payload.insert(payload.end(), name.begin(), name.end());
            }
        };
        names({"minecraft:air", "minecraft:stone"});
        names({"minecraft:plains"});
        little(payload, std::uint16_t{2});
        for (const auto material : {0, 1}) {
            little(payload, static_cast<std::uint16_t>(material));
            little(payload, std::uint16_t{0});
            little(payload, std::uint16_t{0});
            payload.insert(payload.end(), {0, 0, 0xc8, 0});
        }
        for (unsigned i = 0; i < kVoxelCount / 64; ++i) little(payload, i == 0 ? std::uint64_t{8} : 0);
        Bytes frame(ZSTD_compressBound(payload.size()));
        const auto size = ZSTD_compress(frame.data(), frame.size(), payload.data(), payload.size(), 1);
        check(!ZSTD_isError(size), "Cannot make a valid legacy Zstd frame");
        frame.resize(size);
        std::uint64_t hash = 14695981039346656037ULL;
        for (const auto byte : frame) hash = (hash ^ byte) * 1099511628211ULL;
        Bytes header{'H', 'B', 'N', '2'};
        little(header, hash);
        append(header, frame);
        std::array<std::uint8_t, 25> encoded{};
        for (const auto& bytes : {frame, header}) {
            MDB_val key{encoded.size(), encoded.data()}, value{bytes.size(), const_cast<std::uint8_t*>(bytes.data())};
            ok(mdb_put(txn, nodes, &key, &value, 0));
            ++encoded[13];
        }
        auto key = MDB_val{encoded.size(), encoded.data()};
        MDB_val value{};
        ok(mdb_get(txn, nodes, &key, &value));
        check(value.mv_size > 12 && std::memcmp(value.mv_data, "HBN3", 4) == 0, "New record did not retain HBN3");
        ok(mdb_txn_commit(txn));
    }
    const NodeStore store(file);
    const std::array keys{NodeKey{}, NodeKey{0, 0, 0, 1, 0, 0}, NodeKey{0, 0, 0, 2, 0, 0}, NodeKey{0, 0, 0, 3, 0, 0}};
    const auto stamps = store.readStamps(keys);
    const auto beforeFullRead = store.readStats();
    auto batch = store.readBatch(keys);
    check(stamps[0] == batch.stamp(keys[0]) && stamps[1] == batch.stamp(keys[1]) &&
              stamps[0] && stamps[0] == stamps[1] && stamps[2] && !stamps[3] &&
              beforeFullRead.compressedBytes == 0 && store.readStats().batchDecodes == 0,
          "HBN1 fallback and HBN2 header stamping must agree without decoding");
    for (unsigned i = 0; i < 2; ++i) {
        const auto* node = batch.decode(keys[i]);
        check(node && node->revision == 7 && node->at(3, 0, 0).materialId == 1 &&
              node->at(2, 0, 0).materialId == 0 && node->at(3, 0, 0).blockLight == 12,
              "Legacy node decode changed packed words or light");
    }
    const auto* modern = batch.decode(keys[2]);
    check(modern && modern->at(0,0,0).materialId == 1, "HBN3 dictionary decode lost the live block");
    std::cout << "PASS HBN1/HBN2/HBN3 stamp and full decode, including packed word and lighting parity\n";
}

void testLiveSequenceRollback(const fs::path& file) {
    using namespace horizon::lod::v2;
    SubChunkSnapshot section;
    section.materialPalette.emplace_back("minecraft:stone");
    section.mainLayer.fill(1);
    const auto leaf = leafKey(17, 0, section);
    const auto label = [&](const NodeStore& store) {
        const auto node = store.get(leaf);
        check(node.has_value(), "Live sequence fixture lost its leaf");
        return node->materialPalette.at(node->at(0, 0, 0).materialId);
    };
    const auto refs = std::array<const SubChunkSnapshot*, 1>{&section};
    const TileKey surveyed{17, 0, 0, 0, 0};
    {
        NodeStore store(file);
        store.ingest(17, 0, refs, {}, std::array<std::uint64_t, 1>{10});
        section.mainLayer[0] = 1000;
        std::vector<TileKey> committed;
        rejected<std::out_of_range>([&] {
            store.ingest(17, 0, refs, {}, std::array<std::uint64_t, 1>{999}, false, nullptr, true,
                         std::array{surveyed}, &committed);
        }, "Invalid transaction unexpectedly committed");
        check(label(store) == "minecraft:stone" && committed.empty() && store.surveyedTiles(17, 0).empty() &&
                  store.deferredCoarseCount(17, 0) == 0,
              "Failure leaked data or bookkeeping");
        section.mainLayer[0] = 1;
        section.materialPalette[1] = "minecraft:dirt";
        store.ingest(17, 0, refs, {}, std::array<std::uint64_t, 1>{11}, false, nullptr, false, std::array{surveyed});
        check(label(store) == "minecraft:dirt", "Failed revision poisoned the live section sequence");
        section.materialPalette[1] = "minecraft:sand";
        store.ingest(17, 0, refs, {}, {}, true);
        check(label(store) == "minecraft:dirt", "Saved import overwrote committed live data");
    }
    NodeStore reopened(file);
    check(reopened.surveyedTiles(17, 0) == std::vector{surveyed}, "Healthy marker was not persisted");
    reopened.ingest(17, 0, refs, {}, std::array<std::uint64_t, 1>{1});
    check(label(reopened) == "minecraft:sand", "Live revision escaped its session");
    reopened.clearDimension(17, 0);
    check(reopened.surveyedTiles(17, 0).empty(), "ClearDimension left a survey marker");
    section.materialPalette[1] = "minecraft:glass";
    reopened.ingest(17, 0, refs, {}, std::array<std::uint64_t, 1>{0});
    check(label(reopened) == "minecraft:glass", "ClearDimension left a live revision");
    std::cout << "PASS failed live revision rollback, saved priority, reopen and clear isolation\n";
}

void testOctants() {
    using namespace horizon::lod::v2;
    const NodeKey parent{1,0,1,-1,-1,-1};
    std::array<VoxelNode,8> owned;
    std::array<const VoxelNode*,8> children;
    for (int i=0;i<8;++i) {
        auto& n=owned[i];
        n.key={1,0,0,-2+(i&1),-2+((i>>1)&1),-2+(i>>2)};
        n.materialPalette.push_back("block_"+std::to_string(i));
        n.palette[0].materialId=1;
        children[i]=&n;
    }
    auto merged=downsample(parent,children,12);
    check(merged.bits==3 && merged.childMask==255 && !merged.knownEmpty,"Incorrect 8-octant palette");
    for (unsigned y=0;y<32;++y) for (unsigned z=0;z<32;++z) for (unsigned x=0;x<32;++x) {
        const auto& v=merged.at(x,y,z);
        check(merged.materialPalette.at(v.materialId)=="block_"+std::to_string(octant(x/16,y/16,z/16)),
              "Packed index or XYZ downsampling mismatch");
    }
    // Updating disjoint octants must match rebuilding every child, including palette order.
    auto amended = owned;
    auto all = children;
    std::array<const VoxelNode*, 8> patch{};
    for (unsigned i : {3u, 6u}) {
        amended[i].biomePalette.push_back("biome_" + std::to_string(i));
        amended[i].palette[0].biomeId = 1;
        amended[i].palette[0].skyLight = static_cast<std::uint8_t>(i);
        all[i] = patch[i] = &amended[i];
    }
    const auto incremental = downsample(parent, patch, 13, &merged);
    const auto full = downsample(parent, all, 13);
    check(incremental.childMask == full.childMask && incremental.knownEmpty == full.knownEmpty &&
          incremental.bits == full.bits && incremental.words == full.words && incremental.palette == full.palette &&
          incremental.biomePalette == full.biomePalette && incremental.materialPalette == full.materialPalette,
          "Incremental parent differs from full eight-child reduction");
    for (auto& n : owned) { n.palette[0].materialId=0; n.knownEmpty=true; }
    auto air=downsample(parent,children,13);
    check(air.knownEmpty && air.bits==0 && air.words.empty(),"Uniform empty parent retained dense data");
    children[4]=nullptr;
    auto sparse=downsample(parent,children,14);
    check(!sparse.knownEmpty && sparse.childMask==239 && sparse.at(0,0,16).coverage()==Coverage::Unsampled &&
          sparse.at(0,0,15).coverage()==Coverage::KnownAir,"Unknown octant reported as air");
    std::cout<<"PASS all eight negative-coordinate octants, voxel bit-word crossings and known-empty coverage\n";
}

void testJointGeometry(const fs::path& path) {
    using namespace horizon::lod::v2;
    ColorLut colors;
    const auto fixture=makeJointV2FixtureScene(colors);
    NodeStore db(path);
    for (const auto& source : fixture.nodes) {
        std::vector<SubChunkSnapshot> sections(8);
        for (int i=0;i<8;++i) {
            auto& s=sections[i];
            const int xHalf=i&1,yHalf=(i>>1)&1,zHalf=i>>2;
            s.chunkX=source.key.x*2+xHalf;
            s.sectionY=static_cast<std::int16_t>(source.key.y*2+yHalf);
            s.chunkZ=source.key.z*2+zHalf;
            s.biomePalette=source.biomePalette;
            s.extraLayer.emplace();
            std::map<std::pair<unsigned,unsigned>,std::uint16_t> ids{{{0,0},0}};
            const auto id=[&](unsigned material,unsigned shape) {
                auto [it,fresh]=ids.try_emplace({material,shape},static_cast<std::uint16_t>(s.materialPalette.size()));
                if (fresh) { s.materialPalette.push_back(source.materialPalette.at(material)); s.materialShapes.push_back(static_cast<std::uint8_t>(shape)); }
                return it->second;
            };
            for (int y=0;y<16;++y) for (int z=0;z<16;++z) for (int x=0;x<16;++x) {
                const auto& v=source.voxels.at(voxelIndex(xHalf*16+x,yHalf*16+y,zHalf*16+z));
                const auto index=SubChunkSnapshot::blockIndex(x,y,z);
                s.mainLayer[index]=id(v.materialId,v.shape); (*s.extraLayer)[index]=id(v.extraMaterialId,v.extraShape);
                s.skyLight[index]=v.skyLight; s.blockLight[index]=v.blockLight; s.biomeIds[z*16+x]=v.biomeId;
            }
        }
        std::array<const SubChunkSnapshot*,8> refs;
        for (int i=0;i<8;++i) refs[i]=&sections[i];
        db.ingest(source.key.worldHash,source.key.dimension,refs);
    }
    QuadStyleTable styles;
    VoxelNode empty;
    empty.knownEmpty=true;
    std::array<std::size_t,4> channelCounts{};
    for (std::size_t i=0;i<fixture.nodes.size();++i) {
        const auto n=db.get(fixture.nodes[i].key);
        NodeNeighbors halo;
        std::array<std::optional<VoxelNode>,6> adjacent;
        for (int face=0;face<6;++face) {
            auto k=n->key; const int step=(face&1)?1:-1;
            if (face<2) k.x+=step; else if (face<4) k.y+=step; else k.z+=step;
            adjacent[face]=db.get(k);
            halo.faces[face]=adjacent[face] ? &*adjacent[face] : &empty;
        }
        const auto mesh=buildNodeQuadMesh(*n,halo,colors,styles);
        check(mesh.channels==fixture.meshes[i].channels,"Persisted fixture produced different 8-byte quads");
        for (int ch=0;ch<4;++ch) channelCounts[ch]+=mesh.channels[ch].size();
    }
    check(std::ranges::all_of(channelCounts,[](auto n){return n>0;}),"Joint fixture lacks a material channel");
    std::cout<<"PASS persisted A1/B1 joint scene quad-for-quad across opaque/cutout/water/translucent: ";
    for (auto count : channelCounts) std::cout<<count<<' ';
    std::cout<<'\n';
}

void testDimensionMaintenance(const fs::path& path) {
    using namespace horizon::lod::v2;
    SubChunkSnapshot a;
    a.materialPalette.push_back("minecraft:stone");
    a.mainLayer.fill(1);
    auto b = a;
    b.chunkX = 2;
    const std::array<const SubChunkSnapshot*, 2> leaves{&a, &b};
    const std::array<std::array<int, 2>, 1> columns{{{2, 0}}};
    const auto leaf = leafKey(17, -1, a);
    const auto other = leafKey(17, 0, a);
    const auto otherWorld = leafKey(18, -1, b);
    {
        NodeStore db(path);
        db.identify({"Test", "world", 17, 1}, 17);
        check(db.summary(17, -1).nodes == 0, "New dimension summary not empty");
        for (auto key : {leaf, other, otherWorld})
            db.ingest(key.worldHash, key.dimension, leaves, columns);
        const auto before = db.summary(17, -1);
        check(before.leaves == 2 && before.nodes == 11 && before.fileBytes == fs::file_size(path),
              "Wrong dimension counts or shared file size");
        const auto old = db.readBatch(std::array{leaf, parentKey(other), parentKey(otherWorld)});
        const auto revision = db.get(parentKey(leaf))->revision;
        db.rebuildCoarseLevels(17, -1);
        check(db.generated(17, -1, 2, 0), "Rebuild dropped a generation receipt");
        auto fresh = db.readBatch(std::array{leaf, parentKey(other), parentKey(otherWorld)});
        for (auto key : {leaf, parentKey(other), parentKey(otherWorld)})
            check(old.stamp(key) == fresh.stamp(key), "Rebuild touched a leaf or another namespace");
        for (auto key = leaf; key.lod < kMaxNodeLod;) {
            key = parentKey(key);
            const auto node = db.get(key);
            check(node && node->revision > revision && node->childMask != 0, "Coarse level not rebuilt");
        }
        check(db.get(parentKey(leaf))->childMask == 3, "Lost a sibling during coarse rebuild");
        db.clearDimension(17, -1);
        const auto cleared = db.summary(17, -1);
        check(!cleared.nodes && !cleared.leaves && !db.generated(17, -1, 2, 0), "Dimension not cleared");
        for (auto key : {other, otherWorld})
            check(db.summary(key.worldHash, key.dimension).nodes == 11 && db.generated(key.worldHash, key.dimension, 2, 0),
                  "Clear affected a different namespace");
        std::uint64_t world{};
        check(db.identity(world) && world == 17, "Dimension clear removed world identity");
        db.rebuildCoarseLevels(17, -1);
        check(!db.firstLeaf(-1, 17) && db.count() == 22, "Empty rebuild created orphan parents");
    }
    NodeStore reopened(path);
    check(reopened.summary(17, -1).nodes == 0 && reopened.summary(17, 0).leaves == 2,
          "Cold summary disagrees with committed dimension");
    std::cout << "PASS atomic dimension rebuild, clear, scoped summaries and generation receipts\n";
}

void testRebuildRollback(const fs::path& path) {
    using namespace horizon::lod::v2;
    SubChunkSnapshot section;
    section.materialPalette.push_back("minecraft:stone");
    section.mainLayer.fill(1);
    const auto leaf = leafKey(0, 0, section);
    std::uint64_t originalRevision{};
    {
        NodeStore store(path);
        const std::array<std::array<int, 2>, 1> generated{{{0, 0}}};
        store.ingest(0, 0, std::array<const SubChunkSnapshot*, 1>{&section}, generated);
        originalRevision = store.get(parentKey(leaf))->revision;
    }

    // Damage the origin leaf in a closed fixture. Rebuild must fail the leaf
    // preflight without replacing the previously committed coarse pages.
    MDB_env* raw{};
    const auto ok = [](int rc) { check(rc == MDB_SUCCESS, mdb_strerror(rc)); };
    ok(mdb_env_create(&raw));
    {
        std::unique_ptr<MDB_env, decltype(&mdb_env_close)> env(raw, mdb_env_close);
        ok(mdb_env_set_maxdbs(raw, 2));
        const auto name = path.u8string();
        ok(mdb_env_open(raw, reinterpret_cast<const char*>(name.c_str()), MDB_NOSUBDIR, 0664));
        MDB_txn* txn{};
        ok(mdb_txn_begin(raw, nullptr, 0, &txn));
        MDB_dbi nodes{};
        ok(mdb_dbi_open(txn, "nodes", 0, &nodes));
        std::array<std::uint8_t, 25> origin{};
        MDB_val key{origin.size(), origin.data()}, corrupt{1, origin.data()};
        ok(mdb_put(txn, nodes, &key, &corrupt, 0));
        ok(mdb_txn_commit(txn));
    }
    NodeStore store(path);
    rejected([&] { store.rebuildCoarseLevels(0, 0); }, "Rebuild accepted a corrupt leaf");
    check(store.summary(0, 0).nodes == 10 && store.generated(0, 0, 0, 0) &&
          store.get(parentKey(leaf))->revision == originalRevision, "Failed rebuild exposed partial changes");
    store.clearDimension(0, 0);
    check(store.summary(0, 0).nodes == 0, "Could not clear corrupt dimension");
}

void testVoxelLibrary(const fs::path& root) {
    const std::string src="0000000000000013-0000000000000001.mdb", dst="0000000000000014-0000000000000002.mdb";
    const CacheIdentity origin{"Origin","save/a",777,1},target{"Copy","save/b",777,1};
    auto source=NodeStore::openShared(root/src);
    source->identify(origin,19);
    SubChunkSnapshot stone;
    stone.materialPalette.push_back("minecraft:stone");
    stone.mainLayer.fill(1);
    source->ingest(19,0,std::array<const SubChunkSnapshot*,1>{&stone});
    { NodeStore destination(root/dst); destination.identify(target,20); }
    { CacheLease active(root/dst);
      rejected([&]{copyCache(root,src,dst);},"Overwrote active v2 cache");
    }
    copyCache(root,src,dst);
    const auto copiedBytes = fs::file_size(root / dst);
    std::uint64_t payload{};
    const auto owner = NodeStore::probeIdentity(root / dst, payload);
    check(owner && owner->location == target.location && payload == 19 &&
          NodeStore::probeSummary(root / dst, payload, 0).nodes == 10, "Incomplete v2 snapshot copy");
    const auto compact = root / "parallel-compact.mdb";
    {
        MDB_env* raw{};
        const auto ok = [](int rc) { check(rc == MDB_SUCCESS, mdb_strerror(rc)); };
        ok(mdb_env_create(&raw));
        const std::unique_ptr<MDB_env, decltype(&mdb_env_close)> env(raw, mdb_env_close);
        const auto compactPath = compact.u8string();
        const auto targetPath = (root / dst).u8string();
        ok(mdb_env_open(raw, reinterpret_cast<const char*>(targetPath.c_str()), MDB_RDONLY | MDB_NOSUBDIR | MDB_NOTLS, 0664));
        ok(mdb_env_copy2(raw, reinterpret_cast<const char*>(compactPath.c_str()), MDB_CP_COMPACT));
    }
    check(copiedBytes == fs::file_size(compact) && copiedBytes == fs::file_size(root / dst),
          "copyCache did not keep the destination compact after re-identifying and probing");
    check(fs::remove(compact), "Remove compact-size comparison fixture");
    std::cout << "PASS compact LMDB copy size=" << copiedBytes << " B after identity and readonly probes\n";
    check(listCaches(root).size()==2,"v2 cache panel cannot list caches");
    deleteCache(root,dst);
    check(source->count()==10 && !fs::exists(root/dst),"v2 deletion affected source");
    std::cout << "PASS v2 cache panel list, snapshot copy, identity, lease and deletion\n";
}

} // namespace

int main(int argc,char** argv) {
    try {
        const Scratch scratch;
        if (argc == 2 && std::string_view(argv[1]) == "--storage-bench") {
            storageBenchmark(scratch.path / "bench.mdb");
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--mesh-cache") {
            testVoxelReadBatch(scratch.path / "v2" / "batch.mdb");
            testMeshPageCache(scratch.path);
            std::cout << "PASS batched voxel snapshots and persisted mesh pages\n";
            return 0;
        }
        testTileCache(scratch.path);
        testCacheLibrary(scratch.path / "library");
        std::cout << "PASS active WAL cache reuse, receipts, source isolation and deletion\n";
        testLegacySkyReceipts(scratch.path / "legacy-sky.sqlite");
        std::cout << "PASS TileCodec, SQLite WAL and async storage\n";
        const auto world = scratch.path / "bedrock";
        writeWorld(world);
        testReader(world);
        leveldb_restarts::testBloomSeek(scratch.path);
        leveldb_restarts::testLiveWal(scratch.path);
        testDecorationStates();
        std::cout << "PASS Bedrock SSTable compression, fragmented WAL and tombstones\n";
        testImport(world, scratch.path / "import.sqlite");
        testVoxelWorld(world, scratch.path / "v2" / "world.mdb");
        testVoxelReadBatch(scratch.path / "v2" / "batch.mdb");
        testMeshPageCache(scratch.path);
        testEditHalo(scratch.path / "v2" / "halo.mdb");
        testOctants();
        testJointGeometry(scratch.path/"v2"/"joint.mdb");
        testRebuildRollback(scratch.path / "v2" / "rollback.mdb");
        testLegacyStamps(scratch.path / "v2" / "legacy-stamps.mdb");
        testLiveSequenceRollback(scratch.path / "v2" / "live-rollback.mdb");
        testDimensionMaintenance(scratch.path / "v2" / "maintenance.mdb");
        testVoxelLibrary(scratch.path/"v2-library");
        testBoundedCoarseBatches(scratch.path / "v2" / "coarse-batches.mdb");
        testLmdbReopen(scratch.path / "v2" / "reopen.mdb");
        testLmdbReceiptAndStamps(scratch.path / "v2" / "receipt-bitmap.mdb");
        if (argc==5) {
            ImportOptions opts;
            opts.worldDir=fs::path(argv[1]); opts.outDb=scratch.path/"v2"/"real.mdb";
            opts.centerChunkX=std::stoi(argv[2]); opts.centerChunkZ=std::stoi(argv[3]);
            opts.maxRadiusChunks=static_cast<unsigned>(std::stoul(argv[4]));
            opts.sectionRange=SectionRange{-4,19};
            const auto result=importVoxelWorld(opts);
            check(result.decodedSubChunks && result.generated.tileCount,"Real-world v2 import returned empty");
            std::cout<<"PASS real v2 import: decoded="<<result.decodedSubChunks<<" nodes="<<result.generated.tileCount
                     <<" elapsedMs="<<result.elapsedMs<<" fileBytes="<<fs::file_size(opts.outDb)<<"\n";
        }
        std::cout << "PASS SubChunk v1/v8/v9, LOD0-4 ingestion and persistent import\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "lod_storage_tests: " << error.what() << '\n';
        return 1;
    }
}
