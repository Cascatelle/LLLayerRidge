#include "horizon/leveldb_importer/bedrock_subchunk_decoder.hpp"
#include "horizon/leveldb_importer/world_importer.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_storage/tile_codec.hpp"

#include <snappy.h>
#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <thread>
#include <type_traits>

namespace {

using namespace horizon::lod;
using namespace horizon::lod_storage;
using namespace horizon::leveldb_importer;
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

void check(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

template <class F>
void rejected(F&& action, const char* description) {
    try {
        action();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(description);
}

class Scratch {
public:
    Scratch() {
        std::random_device random;
        const auto root = fs::temp_directory_path();
        do {
            path = root / ("horizon-storage-tests-" + std::to_string(random()) + "-" + std::to_string(random()));
        } while (!fs::create_directory(path));
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

template <class T>
void little(Bytes& dest, T value) {
    const auto bits = std::bit_cast<std::make_unsigned_t<T>>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dest.push_back(static_cast<std::uint8_t>(bits >> (i * 8)));
    }
}

void varint(Bytes& dest, std::uint64_t value) {
    for (; value >= 128; value >>= 7) {
        dest.push_back(static_cast<std::uint8_t>(value | 128));
    }
    dest.push_back(static_cast<std::uint8_t>(value));
}

void append(Bytes& dest, std::span<const std::uint8_t> data) {
    dest.insert(dest.end(), data.begin(), data.end());
}

void append(Bytes& dest, std::string_view text) {
    dest.insert(dest.end(), text.begin(), text.end());
}

void prefixed(Bytes& dest, std::span<const std::uint8_t> data) {
    varint(dest, data.size());
    append(dest, data);
}

void save(const fs::path& path, const Bytes& data) {
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    check(static_cast<bool>(file), "Could not write fixture file");
}

std::uint32_t maskedCrc(std::span<const std::uint8_t> data) {
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : data) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) {
            crc = (crc >> 1) ^ (0x82f63b78U * (crc & 1U));
        }
    }
    return std::rotl(~crc, 17) + 0xa282ead8U;
}

void logRecord(Bytes& file, std::span<const std::uint8_t> payload) {
    constexpr std::size_t blockSize = 32768;
    bool first = true;
    do {
        auto remaining = blockSize - file.size() % blockSize;
        if (remaining < 7) {
            file.resize(file.size() + remaining);
            remaining = blockSize;
        }
        const auto length = std::min(remaining - 7, payload.size());
        const bool last = length == payload.size();
        const auto type = static_cast<std::uint8_t>(first ? (last ? 1 : 2) : (last ? 4 : 3));
        Bytes checksummed{type};
        append(checksummed, payload.first(length));
        little(file, maskedCrc(checksummed));
        little(file, static_cast<std::uint16_t>(length));
        append(file, checksummed);
        payload = payload.subspan(length);
        first = false;
    } while (!payload.empty());
}

Bytes chunkKey(std::int32_t x, std::int32_t z, std::int8_t y, std::int32_t dim = 0) {
    Bytes key;
    little(key, x);
    little(key, z);
    if (dim != 0) {
        little(key, dim);
    }
    key.push_back(0x2f);
    little(key, y);
    return key;
}

struct Entry {
    Bytes key;
    Bytes value;
};

Entry internal(Bytes key, std::uint64_t sequence, Bytes data, bool deleted = false) {
    little(key, (sequence << 8) | (deleted ? 0ULL : 1ULL));
    return {std::move(key), std::move(data)};
}

Bytes restartBlock(std::vector<Entry> entries) {
    Bytes block;
    std::vector<std::uint32_t> restarts{0};
    Bytes prev;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& [key, value] = entries[i];
        std::size_t prefix = 0;
        if (i != 0 && i % 2 == 0) {
            restarts.push_back(static_cast<std::uint32_t>(block.size()));
        } else {
            prefix = static_cast<std::size_t>(std::ranges::mismatch(key, prev).in1 - key.begin());
        }
        varint(block, prefix);
        varint(block, key.size() - prefix);
        varint(block, value.size());
        append(block, std::span{key}.subspan(prefix));
        append(block, value);
        prev = key;
    }
    for (const auto offset : restarts) {
        little(block, offset);
    }
    little(block, static_cast<std::uint32_t>(restarts.size()));
    return block;
}

Bytes compress(Bytes decoded, std::uint8_t type) {
    if (type == 0) {
        return decoded;
    }
    if (type == 1) {
        std::string packed;
        snappy::Compress(reinterpret_cast<const char*>(decoded.data()), decoded.size(), &packed);
        return {packed.begin(), packed.end()};
    }
    z_stream stream{};
    const auto window = type == 4 ? -MAX_WBITS : MAX_WBITS;
    check(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window, 8, Z_DEFAULT_STRATEGY) == Z_OK,
        "Could not initialize test zlib deflater");
    const auto close = [](z_stream* value) { deflateEnd(value); };
    const std::unique_ptr<z_stream, decltype(close)> guard(&stream, close);
    Bytes packed(deflateBound(&stream, static_cast<uLong>(decoded.size())));
    stream.next_in = decoded.data();
    stream.avail_in = static_cast<uInt>(decoded.size());
    stream.next_out = packed.data();
    stream.avail_out = static_cast<uInt>(packed.size());
    check(deflate(&stream, Z_FINISH) == Z_STREAM_END, "Could not compress test SSTable block");
    packed.resize(stream.total_out);
    return packed;
}

Bytes addBlock(Bytes& file, Bytes data, std::uint8_t type) {
    auto packed = compress(std::move(data), type);
    Bytes handle;
    varint(handle, file.size());
    varint(handle, packed.size());
    packed.push_back(type);
    little(packed, maskedCrc(packed));
    append(file, packed);
    return handle;
}

void saveTable(const fs::path& path, std::vector<Entry> entries, std::uint8_t dataType, std::uint8_t indexType) {
    std::ranges::sort(entries, {}, &Entry::key);
    Bytes file;
    const auto data = addBlock(file, restartBlock(entries), dataType);
    const auto meta = addBlock(file, restartBlock({}), 0);
    const auto index = addBlock(file, restartBlock({{entries.back().key, data}}), indexType);
    const auto footer = file.size();
    append(file, meta);
    append(file, index);
    file.resize(footer + 40);
    little(file, 0xdb4775248b80fb57ULL);
    save(path, file);
}

void nbtString(Bytes& data, std::string_view value) {
    little(data, static_cast<std::uint16_t>(value.size()));
    append(data, value);
}

void nbtTag(Bytes& data, std::uint8_t type, std::string_view key) {
    data.push_back(type);
    nbtString(data, key);
}

void nbtPalette(Bytes& data, std::string_view name, bool complex = false, std::size_t padding = 0) {
    nbtTag(data, 10, "");
    if (complex) {
        nbtTag(data, 10, "states");
        nbtTag(data, 8, "name");
        nbtString(data, "nested field is ignored");
        for (const auto [tag, length] : std::array<std::pair<std::uint8_t, std::size_t>, 6>{
             {{1, 1}, {2, 2}, {3, 4}, {4, 8}, {5, 4}, {6, 8}}}) {
            nbtTag(data, tag, "numeric");
            data.resize(data.size() + length);
        }
        nbtTag(data, 9, "list");
        data.push_back(10);
        little(data, std::int32_t{1});
        data.push_back(0);
        nbtTag(data, 11, "ints");
        little(data, std::int32_t{1});
        little(data, std::uint32_t{42});
        nbtTag(data, 12, "longs");
        little(data, std::int32_t{1});
        little(data, std::uint64_t{42});
        data.push_back(0);
    }
    if (padding != 0) {
        nbtTag(data, 7, "bytes");
        little(data, static_cast<std::int32_t>(padding));
        data.resize(data.size() + padding);
    }
    nbtTag(data, 8, "name");
    nbtString(data, name);
    data.push_back(0);
}

Bytes uniform(std::uint8_t version, std::int8_t y, std::string_view name, std::size_t padding = 0) {
    Bytes data{version};
    if (version != 1) {
        data.push_back(1);
    }
    if (version == 9) {
        little(data, y);
    }
    data.push_back(0);
    nbtPalette(data, name, true, padding);
    return data;
}

Bytes layered() {
    Bytes data{8, 2, 6}; // 3 bits per index, 10 entries per word. Palette 1 is used at one asymmetric coordinate.
    constexpr auto special = (1U << 8) | (3U << 4) | 2U;
    for (unsigned word = 0; word < 410; ++word) {
        little(data, word == special / 10 ? (1U << (3 * (special % 10))) : 0U);
    }
    little(data, std::uint32_t{2});
    nbtPalette(data, "minecraft:air");
    nbtPalette(data, "minecraft:grass_block", true);
    data.push_back(0);
    nbtPalette(data, "minecraft:water");
    return data;
}

void newFile(Bytes& edit, std::uint64_t number, std::uint64_t size) {
    varint(edit, 7);
    varint(edit, 0);
    varint(edit, number);
    varint(edit, size);
    prefixed(edit, Bytes{0, 0, 0, 0, 0, 0, 0, 1});
    prefixed(edit, Bytes{0, 0, 0, 0, 0, 0, 0, 1});
}

void walPut(Bytes& batch, const Bytes& key, const Bytes& value) {
    batch.push_back(1);
    prefixed(batch, key);
    prefixed(batch, value);
}

void writeWorld(const fs::path& world) {
    const auto db = world / "db";
    fs::create_directories(db);
    Bytes current;
    append(current, "MANIFEST-000001\n");
    save(db / "CURRENT", current);
    saveTable(db / "000003.ldb", {
        internal(chunkKey(-1, 1, -4), 4, uniform(9, -4, "minecraft:deepslate")),
        internal(chunkKey(-1, 1, -3), 5, layered()),
        internal(chunkKey(-1, 1, -2), 6, uniform(8, -2, "minecraft:stone")),
        internal(chunkKey(-1, 1, -1), 7, uniform(9, -1, "minecraft:stone")),
        internal(chunkKey(2, 2, 1, 1), 8, uniform(9, 1, "minecraft:netherrack")),
        internal(chunkKey(1, 0, 0), 9, Bytes{0xff}),
        internal(chunkKey(2, 0, 0), 10, Bytes{9, 1, 0, 0})
    }, 4, 0);
    saveTable(db / "000004.ldb", {
        internal(chunkKey(-1, 1, -3), 2, uniform(8, -3, "minecraft:dirt")),
        internal(chunkKey(1, 1, -1), 3, uniform(9, -1, "minecraft:sand"))
    }, 1, 2);
    Bytes manifest;
    Bytes edit{2, 10, 9, 8}; // Current WAL 10, previous WAL 8.
    newFile(edit, 2, 99);    // This file is removed by the next edit.
    newFile(edit, 3, fs::file_size(db / "000003.ldb"));
    logRecord(manifest, edit);
    edit = {6, 0, 2};
    newFile(edit, 4, fs::file_size(db / "000004.ldb"));
    logRecord(manifest, edit);
    save(db / "MANIFEST-000001", manifest);

    Bytes previous;
    little(previous, std::uint64_t{14});
    little(previous, std::uint32_t{1});
    walPut(previous, chunkKey(1, 1, -2), uniform(1, -2, "minecraft:stone"));
    Bytes previousLog;
    logRecord(previousLog, previous);
    save(db / "000008.log", previousLog);
    save(db / "000009.log", {0xff}); // Obsolete WAL file is not opened.
    Bytes batch;
    little(batch, std::uint64_t{20});
    little(batch, std::uint32_t{4});
    walPut(batch, Bytes{0xaa}, Bytes(32000, 0xbb));
    walPut(batch, chunkKey(-1, 1, -2), uniform(9, -2, "minecraft:sand", 40000));
    batch.push_back(0);
    prefixed(batch, chunkKey(-1, 1, -1));
    walPut(batch, chunkKey(1, 1, -1), uniform(9, -1, "minecraft:grass_block"));
    Bytes wal;
    logRecord(wal, batch);
    wal.push_back(0xff); // Interrupted trailing record may be ignored; complete batches are retained.
    save(db / "000010.log", wal);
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
        stats.skippedSubChunks == 1 && stats.failedSubChunks == 1 && stats.offlineLight && stats.levelDb.filtered == 1,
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
        for (const auto* level : {&*tile, &*parent}) {
            const auto mesh = buildTileMesh(*level, ColorLut{});
            check(!mesh.opaqueIndices.empty() && !mesh.waterIndices.empty(), "Stored tile lost solid or water geometry");
        }
        check(db.stats().compressedBytes == stats.generated.compressedBytes, "Published tile statistics differ");
    }
    opts.dimension = 1;
    check(importBedrockWorld(opts).decodedSubChunks == 1, "Non-overworld dimension was not selected correctly");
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
