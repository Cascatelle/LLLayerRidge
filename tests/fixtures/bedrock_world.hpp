#pragma once

#include <snappy.h>
#include <zlib.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace horizon::tests {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

inline void check(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

class Scratch {
public:
    Scratch() {
        std::random_device random;
        const auto root = fs::temp_directory_path();
        do {
            path = root / ("horizon-terrain-tests-" + std::to_string(random()) + "-" + std::to_string(random()));
        } while (!fs::create_directory(path));
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

template <class T>
inline void little(Bytes& dest, T value) {
    const auto bits = std::bit_cast<std::make_unsigned_t<T>>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dest.push_back(static_cast<std::uint8_t>(bits >> (i * 8)));
    }
}

inline void varint(Bytes& dest, std::uint64_t value) {
    for (; value >= 128; value >>= 7) {
        dest.push_back(static_cast<std::uint8_t>(value | 128));
    }
    dest.push_back(static_cast<std::uint8_t>(value));
}

inline void append(Bytes& dest, std::span<const std::uint8_t> data) {
    dest.insert(dest.end(), data.begin(), data.end());
}

inline void append(Bytes& dest, std::string_view text) {
    dest.insert(dest.end(), text.begin(), text.end());
}

inline void prefixed(Bytes& dest, std::span<const std::uint8_t> data) {
    varint(dest, data.size());
    append(dest, data);
}

inline void save(const fs::path& path, const Bytes& data) {
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    check(static_cast<bool>(file), "Could not write fixture file");
}

inline std::uint32_t maskedCrc(std::span<const std::uint8_t> data) {
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : data) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) {
            crc = (crc >> 1) ^ (0x82f63b78U * (crc & 1U));
        }
    }
    return std::rotl(~crc, 17) + 0xa282ead8U;
}

inline void logRecord(Bytes& file, std::span<const std::uint8_t> payload) {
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

inline Bytes chunkKey(std::int32_t x, std::int32_t z, std::int8_t y, std::int32_t dim = 0) {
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

inline Bytes restartBlock(std::vector<Entry> entries) {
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

inline Bytes compress(Bytes decoded, std::uint8_t type) {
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

inline Bytes addBlock(Bytes& file, Bytes data, std::uint8_t type) {
    auto packed = compress(std::move(data), type);
    Bytes handle;
    varint(handle, file.size());
    varint(handle, packed.size());
    packed.push_back(type);
    little(packed, maskedCrc(packed));
    append(file, packed);
    return handle;
}

inline void saveTable(const fs::path& path, std::vector<Entry> entries, std::uint8_t dataType, std::uint8_t indexType) {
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

inline void nbtString(Bytes& data, std::string_view value) {
    little(data, static_cast<std::uint16_t>(value.size()));
    append(data, value);
}

inline void nbtTag(Bytes& data, std::uint8_t type, std::string_view key) {
    data.push_back(type);
    nbtString(data, key);
}

inline void nbtPalette(Bytes& data, std::string_view name, bool complex = false, std::size_t padding = 0) {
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

inline Bytes uniform(std::uint8_t version, std::int8_t y, std::string_view name, std::size_t padding = 0) {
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

inline Bytes layered() {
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

inline void newFile(Bytes& edit, std::uint64_t number, std::uint64_t size) {
    varint(edit, 7);
    varint(edit, 0);
    varint(edit, number);
    varint(edit, size);
    prefixed(edit, Bytes{0, 0, 0, 0, 0, 0, 0, 1});
    prefixed(edit, Bytes{0, 0, 0, 0, 0, 0, 0, 1});
}

inline void walPut(Bytes& batch, const Bytes& key, const Bytes& value) {
    batch.push_back(1);
    prefixed(batch, key);
    prefixed(batch, value);
}

inline void writeWorld(const fs::path& world, bool incompleteWalTail = true) {
    const auto db = world / "db";
    fs::create_directories(db);
    Bytes current;
    append(current, "MANIFEST-000001\n");
    save(db / "CURRENT", current);
    const auto biomeKey = [](int x, int z, std::uint8_t tag, int dimension = 0) {
        auto key = chunkKey(x, z, 0, dimension);
        key.resize(key.size() - 2);
        key.push_back(tag);
        return key;
    };
    Bytes modern(512);
    modern.push_back(2); // 1-bit palette. Sample at x=1,z=3,y=8 selects cherry.
    for (unsigned n=0; n<128; ++n) little(modern, std::uint32_t{n == 9 ? 1U << 24 : 0U});
    little(modern,std::uint32_t{2}); little(modern,std::uint32_t{6}); little(modern,std::uint32_t{192});
    modern.push_back(255); modern.push_back(255);
    Bytes legacy(768,1); legacy[512+3*16+1] = 21;
    saveTable(db / "000003.ldb", {
        internal(biomeKey(-1,1,43), 1, modern),
        internal(biomeKey(2,2,43,1), 1, Bytes(513, 32)), // Truncated 16-bit section, no 2D backup.
        internal(biomeKey(1,1,43), 1, Bytes(513,255)), // damaged modern, use valid 2D
        internal(biomeKey(1,1,45), 1, legacy),
        // Large non-terrain structure data shares a compressed block with terrain.
        internal(Bytes{'s','t','r'}, 2, Bytes(9*1024*1024,0)),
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
    if (incompleteWalTail) wal.push_back(0xff); // Interrupted trailing record may be ignored.
    save(db / "000010.log", wal);
}

} // namespace horizon::tests
