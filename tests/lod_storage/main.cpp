#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"
#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_storage/tile_codec.hpp"

#include "../fixtures/bedrock_world.hpp"
#include <sqlite3.h>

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

template <class F>
void rejected(F&& action, const char* description) {
    try {
        action();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(description);
}

void compareTiles(const LodTile& a, const LodTile& b) {
    check(a.key == b.key && a.revision == b.revision && a.worldEpoch == b.worldEpoch && a.coverage == b.coverage &&
        a.columnSpanOffset == b.columnSpanOffset && a.spans == b.spans && a.materialPalette == b.materialPalette &&
        a.biomePalette == b.biomePalette && a.sampledSections == b.sampledSections, "Tile round-trip changed fields");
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
    {
        TileDatabase db(path);
        db.putBatch(std::array{tile, other});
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
    }
    sqlite3* raw = nullptr;
    const auto dbPath = path.u8string();
    const std::string sqlPath(dbPath.begin(), dbPath.end());
    const auto open = sqlite3_open(sqlPath.c_str(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> direct(raw, sqlite3_close);
    check(open == SQLITE_OK, "Unable to reopen SQLite fixture directly");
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

} // namespace

int main() {
    try {
        const Scratch scratch;
        testTileCache(scratch.path);
        std::cout << "PASS TileCodec, SQLite WAL and async storage\n";
        const auto world = scratch.path / "bedrock";
        writeWorld(world);
        testReader(world);
        std::cout << "PASS Bedrock SSTable compression, fragmented WAL and tombstones\n";
        testImport(world, scratch.path / "import.sqlite");
        std::cout << "PASS SubChunk v1/v8/v9, LOD0-4 ingestion and persistent import\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "lod_storage_tests: " << error.what() << '\n';
        return 1;
    }
}
