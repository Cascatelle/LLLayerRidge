#pragma once

#include "horizon/leveldb_importer/bedrock_leveldb.hpp"
#include "../fixtures/bedrock_world.hpp"
#include <future>
#include <iostream>
#include <tuple>

namespace horizon::tests {
namespace leveldb_restarts {

inline std::uint64_t prefix(Bytes key) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value = (value << 8) | key[i];
    return value;
}

// Build the LevelDB filter policy's user-key filter, separately from its offset table.
inline void addBloom(Bytes& output, const std::vector<Entry>& entries) {
    constexpr unsigned width = 64;
    std::array<std::uint8_t, width / 8> bits{};
    for (const auto& entry : entries) {
        const auto key = std::span(entry.key).first(entry.key.size() - 8);
        constexpr std::uint32_t mul = 0xc6a4a793u;
        auto hash = std::uint32_t{0xbc9f1d34} ^ (static_cast<std::uint32_t>(key.size()) * mul);
        std::size_t offset{};
        while (key.size() - offset >= 4) {
            std::uint32_t word = 0;
            for (unsigned b = 0; b < 4; ++b) word |= std::uint32_t(key[offset + b]) << (8 * b);
            hash = (hash + word) * mul;
            hash ^= hash >> 16;
            offset += 4;
        }
        if (offset != key.size()) {
            for (unsigned b = 0; offset < key.size(); ++b, ++offset) hash += std::uint32_t(key[offset]) << (8 * b);
            hash *= mul;
            hash ^= hash >> 24;
        }
        const auto step = std::rotr(hash, 17);
        for (int i = 0; i < 6; ++i, hash += step) {
            const auto bit = hash % width;
            bits[bit / 8] |= static_cast<std::uint8_t>(1u << (bit % 8));
        }
    }
    append(output, bits);
    output.push_back(6);
}

inline void manifest(const fs::path& db, std::size_t size = 0, const Bytes& first = {}, const Bytes& last = {}) {
    fs::create_directories(db);
    Bytes current;
    append(current, "MANIFEST-000001\n");
    save(db / "CURRENT", current);
    Bytes edit;
    varint(edit, 2);
    varint(edit, 7);
    if (size) {
        varint(edit, 7);
        varint(edit, 0);
        varint(edit, 2);
        varint(edit, size);
        prefixed(edit, first);
        prefixed(edit, last);
    }
    Bytes file;
    logRecord(file, edit);
    save(db / "MANIFEST-000001", file);
}

inline void testBloomSeek(const fs::path& root) {
    using namespace horizon::leveldb_importer;
    const auto db = root / "precise";
    const std::vector<std::vector<Entry>> blocks{
        {internal(chunkKey(0,0,0), 8, {1}), internal(chunkKey(2,0,0), 12, {3}), internal(chunkKey(2,0,0), 11, {4})},
        {internal(chunkKey(2,0,0), 10, {5}), internal(chunkKey(2,0,1), 9, {}, true), internal(chunkKey(4,0,0,-1), 8, {7})},
        {internal(chunkKey(8,0,0), 8, {8}), internal(chunkKey(12,0,-1), 8, {12})},
        {internal(chunkKey(16,0,0), 8, {16}), internal(chunkKey(17,0,0), 8, {17})}
    };
    Bytes file, filter;
    std::vector<Entry> index;
    std::vector<std::uint32_t> offsets;
    for (const auto& block : blocks) {
        check(file.size() % 2048 == 0, "Bloom fixture address");
        offsets.push_back(static_cast<std::uint32_t>(filter.size()));
        addBloom(filter, block);
        const auto handle = addBlock(file, restartBlock(block), 1);
        index.push_back({block.back().key, handle});
        file.resize((file.size() + 2047) & ~std::size_t(2047));
    }
    const auto array = static_cast<std::uint32_t>(filter.size());
    for (auto offset : offsets) little(filter, offset);
    little(filter, array);
    filter.push_back(11);
    const auto filterHandle = addBlock(file, std::move(filter), 0);
    Bytes filterKey;
    append(filterKey, "filter.leveldb.BuiltinBloomFilter2");
    const auto meta = addBlock(file, restartBlock({{filterKey, filterHandle}}), 0);
    const auto indexHandle = addBlock(file, restartBlock(index), 0);
    const auto footer = file.size();
    append(file, meta);
    append(file, indexHandle);
    file.resize(footer + 40);
    little(file, 0xdb4775248b80fb57ULL);
    manifest(db, file.size(), blocks.front().front().key, blocks.back().back().key);
    save(db / "000002.ldb", file);

    using Record = std::tuple<int,int,int,int,std::uint64_t,Bytes>;
    const auto record = [](const RawSubChunkRecord& r) -> Record {
        return {r.key.chunkX, r.key.chunkZ, r.key.dimension, r.key.subChunkY, r.sequence,
                Bytes(r.payload.begin(), r.payload.end())};
    };
    BedrockLevelDb reader(db);
    std::vector<Record> full, precise;
    const auto selected = [](const SubChunkKey& key) { return key.dimension == 0 && (key.chunkX == 2 || key.chunkX == 12); };
    const auto baseline = reader.forEachSubChunk([&](const auto& r) {
        if (selected(r.key)) full.push_back(record(r));
        return true;
    });
    const std::array picked{prefix(chunkKey(2,0,0)), prefix(chunkKey(12,0,0))};
    const auto stats = reader.forEachSubChunk([&](const auto& r) { precise.push_back(record(r)); return true; },
        selected, {}, picked, {}, BedrockLevelDb::ScanOrder::Tile, 0);
    check(full == precise && precise.size() == 2 && std::get<4>(precise.front()) == 12 &&
          stats.dataBlocks < baseline.dataBlocks && stats.restartSeeks > 1,
          "Bloom/restart filtered scan changed key order, internal versions, or block work");
    const std::array absent{prefix(chunkKey(6,0,0))};
    const auto miss = reader.forEachSubChunk([](const auto&) -> bool {
        throw std::runtime_error("Precise miss unexpectedly returned a row");
    }, [](const auto& k) { return k.chunkX == 6; }, {}, absent, {}, BedrockLevelDb::ScanOrder::Tile, 0);
    check(miss.bloomRejectedBlocks >= 1 && miss.dataBlocks == 0, "Bloom miss touched a data block");
    std::cout << "PASS precise restart seek equals full scan, version split preserved, Bloom miss read 0 data blocks\n";
}

inline void testLiveWal(const fs::path& root) {
    using namespace horizon::leveldb_importer;
    const auto db = root / "live-wal";
    manifest(db);
    const auto path = db / "000007.log";
    const auto makeBatch = [](std::uint64_t seq, unsigned marker) {
        Bytes batch;
        little(batch, seq);
        little(batch, std::uint32_t{1});
        batch.push_back(1);
        prefixed(batch, chunkKey(0,0,0));
        prefixed(batch, Bytes{static_cast<std::uint8_t>(marker)});
        return batch;
    };
    const auto initial = makeBatch(10, 1);
    const auto next = makeBatch(11, 2);
    Bytes head;
    logRecord(head, initial);
    // Fill the last block with one well-formed record and a trailer header whose
    // declared payload crosses the 32 KiB boundary of the file snapshot.
    Bytes sized = head;
    Bytes padding; // Valid write batch with a nonterrain key and a large value.
    little(padding, std::uint64_t{1});
    little(padding, std::uint32_t{1});
    padding.push_back(1);
    prefixed(padding, Bytes{1});
    std::size_t payloadSize = 32768 - sized.size() - 7 - 9 - padding.size() - 3;
    prefixed(padding, Bytes(payloadSize));
    logRecord(sized, padding);
    check(sized.size() == 32768 - 9, "WAL boundary fixture offset");
    little(sized, std::uint32_t{1});
    little(sized, std::uint16_t{10});
    sized.push_back(1);
    sized.push_back(0);
    sized.push_back(0);
    save(path, sized);
    const auto read = [&](bool precise, unsigned expected, bool complete) {
        BedrockLevelDb reader(db);
        const std::array wanted{prefix(chunkKey(0,0,0))};
        unsigned seen = 0;
        auto stats = reader.forEachSubChunk([&](const RawSubChunkRecord& r) {
            ++seen;
            check(r.payload.size() == 1 && r.payload.front() == expected && r.completeWal == complete,
                "WAL winner or completeness marker changed");
            return true;
        }, {}, {}, precise ? std::span<const std::uint64_t>(wanted) : std::span<const std::uint64_t>{});
        check(seen == 1, "Valid WAL prefix went missing");
        return stats;
    };
    check(read(false,1,false).incompleteWalTails == 1, "A full-size final block with a short record threw");
    Bytes torn = head;
    logRecord(torn, next);
    const auto good = torn;
    torn.back() = 0; // Same length, bad CRC in the active final record.
    save(path, torn);
    const auto first = read(true,1,false);
    check(first.incompleteWalTails == 1, "Torn active WAL was not marked incomplete");
    const auto repeated = std::async(std::launch::async, [&] { return read(true,1,false); }).get();
    check(repeated.walBytesRead < first.walBytesRead, "Precise requests on different threads reread the WAL prefix");
    save(path, good); // Retry from the last verified byte, replacing a torn record at the same offset.
    check(read(true,2,true).incompleteWalTails == 0, "Repairing a torn WAL failed to publish the newer record");
    Bytes middle = torn;
    logRecord(middle, makeBatch(12, 3));
    save(path, middle);
    bool rejectedCorruption = false;
    try { read(false,3,true); } catch (const std::runtime_error& error) {
        rejectedCorruption = std::string_view(error.what()).find("CRC32C") != std::string_view::npos;
    }
    check(rejectedCorruption, "Active WAL accepted CRC corruption before a complete record");
    std::cout << "PASS 32 KiB WAL tail, concurrent half-write CRC, cross-thread offset resume and interior CRC rejection\n";
}

} // namespace leveldb_restarts
} // namespace horizon::tests
