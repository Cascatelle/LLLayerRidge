#include "horizon/leveldb_importer/bedrock_leveldb.hpp"

#include "offline_io/binary.hpp"

#include <snappy.h>
#include <zlib.h>

#if defined(_M_X64) || defined(__x86_64__)
#include <nmmintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <queue>
#include <unordered_map>
#include <mutex>
#include <set>
#include <string>
#include <utility>

namespace horizon::leveldb_importer {
namespace {

using namespace offline_io;
using Buffer = std::vector<std::uint8_t>;
using Path = std::filesystem::path;
using MutableBytes = std::span<std::uint8_t>;

constexpr std::size_t kLogBlock = 32768;
constexpr std::size_t kLogHeader = 7;
constexpr std::size_t kTableFooter = 48;
constexpr std::size_t kBlockTrailer = 5;
constexpr std::size_t kMaxBiomeBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaxBlockBytes = 64 * 1024 * 1024;
constexpr std::uint64_t kMaxSequence = (std::uint64_t{1} << 56) - 1;
constexpr std::uint64_t kTableMagic = 0xdb4775248b80fb57ULL;

void require(bool valid, const char* message) {
    if (!valid) {
        throw std::runtime_error(message);
    }
}

std::string pathName(const Path& path) {
    const auto name = path.filename().u8string();
    return {name.begin(), name.end()};
}

template <class F>
decltype(auto) readContext(const Path& path, F&& action) {
    try {
        return action();
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(pathName(path) + ": " + error.what());
    }
}

class InputFiles {
public:
    void forget(const Path& path) {
        if (const auto it = byPath_.find(path.native()); it != byPath_.end()) {
            files_.erase(it->second);
            byPath_.erase(it);
        }
    }
    void read(const Path& path, std::uint64_t offset, MutableBytes buffer) {
        auto it = byPath_.find(path.native());
        if (it == byPath_.end()) {
            if (files_.size() == 256) {
                byPath_.erase(files_.back().path.native());
                files_.pop_back();
            }
            files_.emplace_front(path);
            byPath_.emplace(files_.front().path.native(), files_.begin());
        } else {
            files_.splice(files_.begin(), files_, it->second);
        }
        auto& file = files_.front().file;
#ifdef _WIN32
        require(file != INVALID_HANDLE_VALUE && offset <= INT64_MAX, "Unable to read LevelDB file");
        LARGE_INTEGER position;
        position.QuadPart = static_cast<LONGLONG>(offset);
        DWORD received{};
        require(buffer.size() <= MAXDWORD && SetFilePointerEx(file, position, nullptr, FILE_BEGIN) &&
            ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &received, nullptr) &&
            received == buffer.size(), "Truncated LevelDB file or read failure");
#else
        require(file.is_open(), "Unable to open LevelDB file for reading");
        require(std::in_range<std::streamoff>(offset), "LevelDB file offset out of range");
        file.seekg(static_cast<std::streamoff>(offset));
        file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        require(static_cast<bool>(file), "Truncated LevelDB file or read failure");
#endif
    }

    [[nodiscard]] Buffer read(const Path& path, std::uint64_t offset, std::size_t size) {
        Buffer data(size);
        read(path, offset, MutableBytes{data});
        return data;
    }

private:
    struct Entry {
        Path path;
#ifdef _WIN32
        explicit Entry(const Path& name) : path(name), file(CreateFileW(name.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
        ~Entry() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
        HANDLE file;
#else
        explicit Entry(const Path& name) : path(name), file(path, std::ios::binary) {}
        std::ifstream file;
#endif
    };
    std::list<Entry> files_;
    std::unordered_map<Path::string_type, std::list<Entry>::iterator> byPath_;
};

constexpr auto crcTable() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        auto crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0x82f63b78U : 0U);
        }
        table[i] = crc;
    }
    return table;
}

#if defined(_M_X64) || defined(__x86_64__)
bool hasCrcInstructions() noexcept {
#ifdef _MSC_VER
    int registers[4]{};
    __cpuid(registers, 1);
    return (registers[2] & (1 << 20)) != 0;
#else
    unsigned eax, ebx, ecx, edx;
    return __get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_SSE4_2);
#endif
}
#if defined(__clang__) || defined(__GNUC__)
__attribute__((target("sse4.2")))
#endif
std::uint32_t crcHardware(std::uint32_t crc, Bytes part) noexcept {
    while (part.size() >= 8) {
        std::uint64_t word;
        std::memcpy(&word, part.data(), sizeof(word));
        crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
        part = part.subspan(8);
    }
    for (const auto byte : part) crc = _mm_crc32_u8(crc, byte);
    return crc;
}
#endif

bool matchesCrc(std::uint32_t expected, Bytes first, Bytes second = {}) {
    static constexpr auto table = crcTable();
    std::uint32_t crc = 0xffffffffU;
#if defined(_M_X64) || defined(__x86_64__)
    static const bool accelerated = hasCrcInstructions();
    if (accelerated) {
        crc = crcHardware(crcHardware(crc, first), second);
    } else
#endif
    {
        for (const auto part : {first, second})
            for (const auto byte : part) crc = table[(crc ^ byte) & 0xffU] ^ (crc >> 8);
    }
    return std::rotr(~crc, 15) + 0xa282ead8U == expected;
}

struct Fragment {
    std::uint64_t fileOffset{};
    std::size_t logicalOffset{}, size{};
};

template <class F>
bool readLog(InputFiles& files, const Path& path, std::uint64_t size, F&& consume, std::stop_token stop = {},
             bool active = false, std::uint64_t* checkpoint = nullptr, std::uint64_t* readBytes = nullptr) {
    Buffer joined;
    std::vector<Fragment> fragments;
    bool joining = false;
    std::array<std::uint8_t, kLogBlock> scratch;
    const auto start = checkpoint ? *checkpoint : 0;
    for (auto offset = start - start % kLogBlock; offset < size && start < size;) {
        if (stop.stop_requested()) return false;
        const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(kLogBlock, size - offset));
        const auto skip = start > offset ? static_cast<std::size_t>(start - offset) : 0;
        const auto block = MutableBytes(scratch).first(length);
        files.read(path, offset + skip, block.subspan(skip));
        if (readBytes) *readBytes += length - skip;
        const bool last = size - offset == length;
        Cursor cursor(Bytes(block).subspan(skip));
        while (cursor.remaining() >= kLogHeader) {
            const auto checksum = cursor.le<std::uint32_t>();
            const auto payloadSize = cursor.le<std::uint16_t>();
            const auto type = cursor.le<std::uint8_t>();
            if (type == 0 && payloadSize == 0 && checksum == 0) {
                require(std::ranges::all_of(cursor.take(cursor.remaining()), [](auto byte) { return byte == 0; }),
                    "Invalid zero-padded LevelDB log block");
                break;
            }
            if (last && payloadSize > cursor.remaining()) {
                return true;
            }
            const auto payloadPos = offset + skip + cursor.position();
            const auto payload = cursor.take(payloadSize);
            if (!matchesCrc(checksum, Bytes{&type, 1}, payload)) {
                const auto remainder = Bytes(block).subspan(skip + cursor.position());
                if (active && last && (remainder.size() < kLogHeader ||
                    std::ranges::all_of(remainder, [](auto byte) { return byte == 0; }))) return true;
                throw std::runtime_error("LevelDB log CRC32C mismatch");
            }
            switch (type) {
            case 1:
                require(!joining, "Unexpected full LevelDB log record");
                consume(payload, std::span<const Fragment>{std::array{Fragment{payloadPos, 0, payload.size()}}});
                break;
            case 2:
                require(!joining, "Unexpected first LevelDB log fragment");
                joining = true;
                joined.clear();
                fragments.clear();
                [[fallthrough]];
            case 3:
            case 4:
                require(joining, "Orphan LevelDB log fragment");
                require(payload.size() <= kMaxBlockBytes - joined.size(), "LevelDB log record exceeds size limit");
                fragments.push_back({payloadPos, joined.size(), payload.size()});
                joined.insert(joined.end(), payload.begin(), payload.end());
                if (type == 4) {
                    consume(Bytes{joined}, std::span<const Fragment>{fragments});
                    joining = false;
                }
                break;
            default: throw std::runtime_error("Unsupported LevelDB log record type");
            }
            if (checkpoint && !joining) *checkpoint = offset + skip + cursor.position();
        }
        const auto trailer = cursor.take(cursor.remaining());
        const bool zeroTrailer = std::ranges::all_of(trailer, [](auto byte) { return byte == 0; });
        if (!zeroTrailer && last && (active || length < kLogBlock)) {
            return true;
        }
        require(zeroTrailer, "Invalid LevelDB log block trailer");
        offset += length;
        if (checkpoint && !joining && !last) *checkpoint = offset;
    }
    return joining;
}

std::optional<std::uint64_t> fileNumber(std::string_view name) {
    std::uint64_t number{};
    const auto result = std::from_chars(name.data(), name.data() + name.size(), number);
    if (result.ec == std::errc{} && result.ptr == name.data() + name.size()) {
        return number;
    }
    return std::nullopt;
}

std::string currentManifest(InputFiles& files, const Path& directory) {
    const auto path = directory / "CURRENT";
    const auto size = std::filesystem::file_size(path);
    require(size > 0 && size <= 128, "Invalid LevelDB CURRENT size");
    const auto data = files.read(path, 0, static_cast<std::size_t>(size));
    auto name = stringView(data);
    require(name.ends_with('\n'), "Invalid LevelDB CURRENT terminator");
    name.remove_suffix(1);
    if (name.ends_with('\r')) {
        name.remove_suffix(1);
    }
    constexpr std::string_view prefix = "MANIFEST-";
    require(name.starts_with(prefix) && fileNumber(name.substr(prefix.size())).has_value(),
        "Invalid LevelDB CURRENT manifest name");
    return std::string{name};
}

struct Manifest {
    using Table = std::pair<std::uint32_t, std::uint64_t>; // Level and file number.
    struct TableMeta {
        std::uint64_t size{};
        Buffer smallest, largest;
    };
    std::map<Table, TableMeta> tables;
    std::optional<std::uint64_t> logNumber;
    std::uint64_t previousLogNumber{};

    void apply(Bytes record) {
        Cursor edit(record);
        std::vector<std::pair<Table, TableMeta>> added;
        const auto stripInternal = [](Bytes key) -> Buffer {
            if (key.size() >= 8) key = key.first(key.size() - 8);
            return Buffer(key.begin(), key.end());
        };
        while (edit.remaining() != 0) {
            switch (edit.varint<std::uint32_t>()) {
            case 1:
                require(stringView(edit.lengthPrefixed()) == "leveldb.BytewiseComparator",
                    "Unsupported LevelDB comparator");
                break;
            case 2: logNumber = edit.varint<std::uint64_t>(); break;
            case 3: // Next file number.
            case 4: static_cast<void>(edit.varint<std::uint64_t>()); break; // Last sequence.
            case 5: // Compaction pointer.
                static_cast<void>(edit.varint<std::uint32_t>());
                static_cast<void>(edit.lengthPrefixed());
                break;
            case 6: tables.erase(Table{edit.varint<std::uint32_t>(), edit.varint<std::uint64_t>()}); break;
            case 7: {
                const Table table{edit.varint<std::uint32_t>(), edit.varint<std::uint64_t>()};
                const auto fileSize = edit.varint<std::uint64_t>();
                const auto smallest = stripInternal(edit.lengthPrefixed());
                const auto largest = stripInternal(edit.lengthPrefixed());
                added.emplace_back(table, TableMeta{fileSize, smallest, largest});
                break;
            }
            case 9: previousLogNumber = edit.varint<std::uint64_t>(); break;
            default: throw std::runtime_error("Unsupported LevelDB VersionEdit tag");
            }
        }
        for (auto& [table, meta] : added) {
            tables.insert_or_assign(table, std::move(meta));
        }
    }
};

std::uint64_t keyPrefixLower(Bytes user) noexcept {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i)
        v = (v << 8) | (i < user.size() ? static_cast<unsigned char>(user[i]) : 0u);
    return v;
}

std::uint64_t keyPrefixUpper(Bytes user) noexcept {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i)
        v = (v << 8) | (i < user.size() ? static_cast<unsigned char>(user[i]) : 255u);
    return v;
}

bool tableMatchesPrefixes(const Manifest::TableMeta& meta, std::span<const std::uint64_t> prefixes) noexcept {
    if (prefixes.empty() || meta.smallest.empty() || meta.largest.empty()) return true;
    const auto lo = keyPrefixLower(meta.smallest);
    const auto hi = keyPrefixUpper(meta.largest);
    const auto first = std::lower_bound(prefixes.begin(), prefixes.end(), lo);
    return first != prefixes.end() && *first <= hi;
}

Manifest loadManifestCached(InputFiles& files, const Path& directory, const std::string& manifestName,
                            const Path& manifestPath, std::uint64_t manifestSize, std::stop_token stop) {
    struct CachedManifest {
        Path::string_type dir;
        std::string name;
        std::uint64_t size{};
        std::filesystem::file_time_type writeTime{};
        Manifest manifest;
    };
    static std::mutex cacheMutex;
    static std::list<CachedManifest> cache;
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(manifestPath, ec);
    if (!ec) {
        std::lock_guard lock(cacheMutex);
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (it->dir == directory.native() && it->name == manifestName &&
                it->size == manifestSize && it->writeTime == mtime) {
                cache.splice(cache.begin(), cache, it);
                return it->manifest;
            }
        }
    }
    Manifest manifest;
    readContext(manifestPath, [&] {
        require(!readLog(files, manifestPath, manifestSize, [&](Bytes record, auto) { manifest.apply(record); }, stop),
            "Incomplete LevelDB MANIFEST tail");
        if (stop.stop_requested()) return;
        require(manifest.logNumber.has_value(), "LevelDB MANIFEST has no log number");
    });
    if (!stop.stop_requested() && !ec) {
        std::lock_guard lock(cacheMutex);
        std::erase_if(cache, [&](const CachedManifest& item) { return item.dir == directory.native(); });
        if (cache.size() >= 8) cache.pop_back();
        cache.push_front({directory.native(), manifestName, manifestSize, mtime, manifest});
    }
    return manifest;
}

struct BlockHandle {
    std::uint64_t offset{}, size{};
};

BlockHandle readHandle(Cursor& cursor) {
    return {cursor.varint<std::uint64_t>(), cursor.varint<std::uint64_t>()};
}

std::optional<SubChunkKey> terrainKey(Bytes key) {
    if ((key.size() == 9 || key.size() == 13) && (key.back() == 43 || key.back() == 45)) {
        Cursor input(key);
        SubChunkKey result;
        result.chunkX = input.le<std::int32_t>();
        result.chunkZ = input.le<std::int32_t>();
        if (key.size() == 13) {
            result.dimension = input.le<std::int32_t>();
            if (!result.dimension) return {};
        }
        result.tag = key.back();
        return result;
    }
    return parseSubChunkKey(key);
}

struct ScanCancelled {};

struct InflateContext {
    z_stream stream{};
    InflateContext() {
        require(inflateInit2(&stream, MAX_WBITS) == Z_OK, "Unable to initialize LevelDB zlib context");
    }
    ~InflateContext() { inflateEnd(&stream); }
};

class InflateStream {
  public:
    InflateStream(Bytes encoded, bool raw, std::stop_token stop) : stop_(stop) {
        require(inflateReset2(&stream_, raw ? -MAX_WBITS : MAX_WBITS) == Z_OK,
                "Unable to reset LevelDB zlib context");
        stream_.next_in = const_cast<Bytef*>(encoded.data());
        stream_.avail_in = static_cast<uInt>(encoded.size());
    }
    Bytes next() {
        if (finished_) return {};
        if (stop_.stop_requested()) throw ScanCancelled{};
        stream_.next_out = buffer_.data();
        stream_.avail_out = static_cast<uInt>(buffer_.size());
        const auto status = inflate(&stream_, Z_NO_FLUSH);
        require(status == Z_OK || status == Z_STREAM_END, "Invalid LevelDB zlib block");
        finished_ = status == Z_STREAM_END;
        require(finished_ || stream_.avail_out != buffer_.size(), "Incomplete LevelDB zlib stream");
        require(!finished_ || !stream_.avail_in, "Trailing LevelDB zlib block bytes");
        return Bytes(buffer_).first(buffer_.size() - stream_.avail_out);
    }
    void take(std::size_t size, Buffer* out = nullptr) {
        while (size) {
            if (available_.empty()) available_ = next();
            require(!available_.empty(), "Truncated LevelDB value");
            const auto part = available_.first(std::min(size, available_.size()));
            if (out) out->insert(out->end(), part.begin(), part.end());
            size -= part.size();
            available_ = available_.subspan(part.size());
            position += part.size();
        }
    }
    std::uint32_t varint() {
        std::uint32_t value{};
        for (unsigned shift = 0; shift < 32; shift += 7) {
            if (available_.empty()) available_ = next();
            require(!available_.empty(), "Truncated LevelDB entry header");
            const auto byte = available_.front();
            take(1);
            require(shift < 28 || byte < 16, "Invalid LevelDB entry header");
            value |= std::uint32_t(byte & 127) << shift;
            if (byte < 128) return value;
        }
        throw std::runtime_error("Invalid LevelDB entry header");
    }
    std::size_t position{};

  private:
    static z_stream& context() {
        static thread_local InflateContext state;
        return state.stream;
    }
    z_stream& stream_{context()};
    std::stop_token stop_;
    std::array<std::uint8_t, 32768> buffer_{};
    Bytes available_;
    bool finished_{};
};

void appendVarint(Buffer& data, std::uint32_t n) {
    while (n >= 128) {
        data.push_back(static_cast<std::uint8_t>(n | 128));
        n >>= 7;
    }
    data.push_back(static_cast<std::uint8_t>(n));
}

Buffer inflateBlock(Bytes encoded, bool raw, bool terrain, std::stop_token stop) {
    Buffer result;
    result.reserve(std::min(encoded.size() * 3, kMaxBlockBytes));
    std::array<std::uint8_t, 4> tail{};
    std::size_t size{};
    {
        InflateStream stream(encoded, raw, stop);
        for (auto part = stream.next(); !part.empty(); part = stream.next()) {
            size += part.size();
            constexpr std::size_t maxTerrainBlockBytes = 512ULL * 1024 * 1024;
            require(size <= (terrain ? maxTerrainBlockBytes : kMaxBlockBytes), "Inflated LevelDB block exceeds the scan budget");
            if (!terrain || size <= 8 * 1024 * 1024) result.insert(result.end(), part.begin(), part.end());
            if (part.size() >= tail.size())
                std::ranges::copy(part.last(4), tail.begin());
            else {
                std::move(tail.begin() + part.size(), tail.end(), tail.begin());
                std::ranges::copy(part, tail.end() - part.size());
            }
        }
    }
    if (result.size() == size) return result;

    // Large structure-template values can share a data block with actual terrain.
    // Replay its compressed stream, retaining terrain and optional biome metadata.
    Cursor footer(tail);
    const std::size_t count = footer.le<std::uint32_t>();
    require(count > 0 && count < size / 4, "Invalid LevelDB block restart count");
    const auto end = size - 4 * (1 + count);
    InflateStream entries(encoded, raw, stop);
    Buffer key;
    result.clear();
    while (entries.position < end) {
        const auto shared = entries.varint(), suffix = entries.varint(), value = entries.varint();
        constexpr auto maxKeyBytes = 1024u * 1024u;
        require(shared <= key.size() && shared <= maxKeyBytes && suffix <= maxKeyBytes - shared && entries.position <= end &&
                    std::uint64_t(suffix) + value <= end - entries.position,
                "Invalid oversized LevelDB data entry");
        key.resize(shared);
        entries.take(suffix, &key);
        require(key.size() >= 8, "Invalid LevelDB internal key");
        const auto parsed = terrainKey(Bytes(key).first(key.size() - 8));
        const bool keepValue = parsed && (parsed->tag == 47 || value <= kMaxBiomeBytes);
        if (parsed) {
            // Keep the key and sequence even for an invalid optional value so an
            // older biome record cannot win the merge or abort a valid terrain import.
            const auto length = keepValue ? value : 0;
            require(key.size() + std::size_t(length) + 16 <= kMaxBlockBytes - result.size(), "Oversized terrain data");
            result.push_back(0);
            appendVarint(result, static_cast<std::uint32_t>(key.size()));
            appendVarint(result, length);
            result.insert(result.end(), key.begin(), key.end());
        }
        entries.take(value, keepValue ? &result : nullptr);
    }
    appendLe(result, std::uint32_t{0});
    appendLe(result, std::uint32_t{1});
    return result;
}

Buffer readBlock(InputFiles& files, const Path& path, BlockHandle handle, std::uint64_t end, LevelDbStats& stats,
    bool terrain = false, std::stop_token stop = {}, Buffer output = {}) {
    require(handle.size <= kMaxBlockBytes && handle.offset <= end && end - handle.offset >= kBlockTrailer &&
        handle.size <= end - handle.offset - kBlockTrailer, "Invalid LevelDB block handle");
    if (terrain) ++stats.dataBlocks;
    Buffer large;
    thread_local Buffer scratch;
    auto& block = handle.size <= (2u << 20) ? scratch : large;
    block.resize(static_cast<std::size_t>(handle.size) + kBlockTrailer);
    files.read(path, handle.offset, MutableBytes(block));
    const auto size = static_cast<std::size_t>(handle.size);
    Cursor crc(Bytes{block}.subspan(size + 1));
    require(matchesCrc(crc.le<std::uint32_t>(), Bytes{block}.first(size + 1)), "LevelDB table block CRC32C mismatch");
    const auto data = Bytes{block}.first(size);
    switch (block[size]) {
    case 0:
        ++stats.rawBlocks;
        if (&block == &large) {
            large.resize(size);
            return large;
        }
        output.assign(data.begin(), data.end());
        return output;
    case 1: {
        std::size_t decodedSize{};
        const auto* input = reinterpret_cast<const char*>(data.data());
        require(snappy::GetUncompressedLength(input, data.size(), &decodedSize) && decodedSize <= kMaxBlockBytes,
            "Invalid or oversized LevelDB Snappy block");
        output.resize(decodedSize);
        require(snappy::RawUncompress(input, data.size(), reinterpret_cast<char*>(output.data())),
            "Invalid LevelDB Snappy block");
        ++stats.snappyBlocks;
        return output;
    }
    case 2:
        ++stats.zlibBlocks;
        return inflateBlock(data, false, terrain, stop);
    case 4:
        ++stats.zlibRawBlocks;
        return inflateBlock(data, true, terrain, stop);
    default: throw std::runtime_error("Unsupported LevelDB block compression type");
    }
}

class BlockEntries {
public:
    explicit BlockEntries(Buffer data) : BlockEntries(std::make_shared<const Buffer>(std::move(data))) {}
    explicit BlockEntries(std::shared_ptr<const Buffer> data)
        : data_(std::move(data)), entries_(Bytes{}), restarts_(Bytes{}) {
        const auto block = Bytes{*data_};
        require(block.size() >= 8, "Truncated LevelDB block restart array");
        Cursor footer(block.last(4));
        const auto count = footer.le<std::uint32_t>();
        require(count > 0 && count <= (block.size() - 4) / 4, "Invalid LevelDB block restart count");
        const auto restartBytes = static_cast<std::size_t>(count) * 4;
        const auto entriesBytes = block.size() - restartBytes - 4;
        entries_ = Cursor(block.first(entriesBytes));
        body_ = block.first(entriesBytes);
        restartBytes_ = block.subspan(entriesBytes, restartBytes);
        restarts_ = Cursor(restartBytes_);
        require(restarts_.le<std::uint32_t>() == 0, "Invalid first LevelDB block restart");
        if (entriesBytes == 0) {
            require(count == 1, "Empty LevelDB block has extra restarts");
        }
    }

    template<class Compare>
    bool seek(std::string_view target, Compare compare) {
        const auto count = restartBytes_.size() / 4;
        const auto restart = [&](std::size_t index) {
            Cursor at(restartBytes_.subspan(index * 4, 4));
            return at.le<std::uint32_t>();
        };
        if (body_.empty()) return false;
        std::size_t lo = 0, hi = count;
        while (lo + 1 < hi) {
            const auto mid = (lo + hi) / 2;
            const auto offset = restart(mid);
            require(offset < body_.size(), "Invalid LevelDB seek restart");
            Cursor entry(body_.subspan(offset));
            require(entry.varint<std::uint32_t>() == 0, "Invalid LevelDB seek prefix");
            const auto suffix = entry.varint<std::uint32_t>();
            const auto size = entry.varint<std::uint32_t>();
            const auto name = stringView(entry.take(suffix));
            static_cast<void>(entry.take(size));
            // Use the restart strictly before an equal key. Earlier entries may
            // have the same user key at different internal sequence numbers.
            if (compare(name, target) < 0) lo = mid;
            else hi = mid;
        }
        base_ = restart(lo);
        require(base_ < body_.size(), "Invalid LevelDB seek offset");
        entries_ = Cursor(body_.subspan(base_));
        restarts_ = Cursor(restartBytes_.subspan((lo + 1) * 4));
        nextRestart_ = base_;
        key.clear();
        while (next()) if (compare(key, target) >= 0) return true;
        return false;
    }

    [[nodiscard]] bool next() {
        if (entries_.remaining() == 0) {
            require(restarts_.remaining() == 0 && !nextRestart_, "Unused LevelDB block restart");
            return false;
        }
        const auto position = base_ + entries_.position();
        const auto shared = entries_.varint<std::uint32_t>();
        const auto nonShared = entries_.varint<std::uint32_t>();
        const auto valueSize = entries_.varint<std::uint32_t>();
        const auto suffix = entries_.take(nonShared);
        value = entries_.take(valueSize);
        require(shared <= key.size() && (!nextRestart_ || position <= *nextRestart_),
            "Invalid LevelDB block key prefix or restart");
        if (position == 0 || nextRestart_ == position) {
            require(shared == 0, "LevelDB restart has a shared prefix");
            nextRestart_.reset();
            if (restarts_.remaining() != 0) {
                nextRestart_ = restarts_.le<std::uint32_t>();
                require(*nextRestart_ > position, "LevelDB block restarts are not increasing");
            }
        }
        key.resize(shared);
        key.append(stringView(suffix));
        return true;
    }

    std::string key;
    Bytes value;

private:
    std::shared_ptr<const Buffer> data_;
    Cursor entries_, restarts_;
    Bytes body_, restartBytes_;
    std::size_t base_{};
    std::optional<std::size_t> nextRestart_;
};

struct Candidate {
    SubChunkKey parsed;
    std::uint64_t sequence{};
    bool deleted{};
};

bool newer(const Candidate& a, const Candidate& b) {
    return a.sequence > b.sequence || (a.sequence == b.sequence && a.deleted && !b.deleted);
}

// The low bit of each little-endian coordinate is the parity of the column
// inside its 2x2 tile. In each parity lane, raw key order remains monotonic
// after clearing those two bits. Merging the lanes makes whole tiles adjacent.
constexpr auto kXParity = std::uint64_t{1} << 56;
constexpr auto kZParity = std::uint64_t{1} << 24;
constexpr auto kColumnParity = kXParity | kZParity;

unsigned columnLane(std::uint64_t prefix) {
    return ((prefix & kXParity) ? 1u : 0u) | ((prefix & kZParity) ? 2u : 0u);
}

std::optional<std::uint64_t> firstLanePrefix(std::uint64_t lo, unsigned lane) {
    const auto laneBits = ((lane & 1) ? kXParity : 0) | ((lane & 2) ? kZParity : 0);
    const auto mismatch = std::bit_floor((lo ^ laneBits) & kColumnParity);
    if (!mismatch) return lo;
    auto advance = mismatch;
    if (!(laneBits & mismatch)) {
        // Turn on the nearest higher free bit to move above the lower bound.
        const auto available = ~lo & ~kColumnParity & ~(mismatch | (mismatch - 1));
        if (!available) return {};
        advance = available & (0 - available);
    }
    return (lo & ~(advance | (advance - 1))) | advance | (laneBits & (advance - 1));
}

unsigned blockLanes(std::uint64_t lo, std::uint64_t hi, std::span<const std::uint64_t> prefixes, bool tileOrder) {
    auto first = std::lower_bound(prefixes.begin(), prefixes.end(), lo);
    if (!tileOrder) return prefixes.empty() || (first != prefixes.end() && *first <= hi) ? 1u : 0u;
    unsigned lanes{};
    if (prefixes.empty()) {
        for (unsigned lane = 0; lane < 4; ++lane)
            if (const auto first = firstLanePrefix(lo, lane); first && *first <= hi) lanes |= 1u << lane;
    } else {
        for (; first != prefixes.end() && *first <= hi && lanes != 15; ++first)
            lanes |= 1u << columnLane(*first);
    }
    return lanes;
}

int compareInternal(std::string_view a, std::string_view b) {
    require(a.size() >= 8 && b.size() >= 8, "Truncated LevelDB internal comparator key");
    const auto order = a.substr(0, a.size() - 8).compare(b.substr(0, b.size() - 8));
    if (order) return order;
    const auto aTag = Cursor(bytes(a.substr(a.size() - 8))).le<std::uint64_t>();
    const auto bTag = Cursor(bytes(b.substr(b.size() - 8))).le<std::uint64_t>();
    return aTag == bTag ? 0 : aTag > bTag ? -1 : 1;
}

std::array<char, 16> prefixSeekKey(std::uint64_t prefix) {
    std::array<char, 16> key{};
    for (unsigned i = 0; i < 8; ++i) key[i] = static_cast<char>(prefix >> ((7 - i) * 8));
    std::fill(key.begin() + 8, key.end(), static_cast<char>(0xff));
    key[8] = 1; // InternalKeyComparator orders the largest sequence and seek type first.
    return key;
}

class TableBloom {
public:
    explicit TableBloom(Buffer payload) : data_(std::move(payload)) {}
    bool mayMatch(std::uint64_t offset, Bytes key) const {
        if (data_.size() < 5 || data_.back() >= 64) return true;
        const auto array = Cursor(Bytes(data_).subspan(data_.size() - 5, 4)).le<std::uint32_t>();
        if (array > data_.size() - 5 || (data_.size() - 5 - array) % 4) return true;
        const auto slot = offset >> data_.back();
        if (slot >= (data_.size() - 5 - array) / 4) return true;
        Cursor offsets(Bytes(data_).subspan(array + 4 * slot, 8));
        const auto start = offsets.le<std::uint32_t>(), end = offsets.le<std::uint32_t>();
        if (start > end || end > array) return true;
        if (start == end) return false;
        if (end - start < 2) return true;
        const auto filter = Bytes(data_).subspan(start, end - start);
        const auto probes = filter.back();
        if (!probes || probes > 30) return true;
        const auto bits = (filter.size() - 1) * 8;
        constexpr std::uint32_t multiplier = 0xc6a4a793u;
        std::uint32_t hash = 0xbc9f1d34u ^ (static_cast<std::uint32_t>(key.size()) * multiplier);
        Cursor reader(key);
        while (reader.remaining() >= 4) {
            hash += reader.le<std::uint32_t>();
            hash *= multiplier;
            hash ^= hash >> 16;
        }
        const auto remainder = reader.take(reader.remaining());
        if (!remainder.empty()) {
            for (unsigned i = 0; i < remainder.size(); ++i) hash += std::uint32_t(remainder[i]) << (8 * i);
            hash *= multiplier;
            hash ^= hash >> 24;
        }
        const auto delta = std::rotr(hash, 17);
        for (unsigned i = 0; i < probes; ++i, hash += delta) {
            const auto bit = hash % bits;
            if (!(filter[bit / 8] & (1u << (bit % 8)))) return false;
        }
        return true;
    }

private:
    Buffer data_;
};

thread_local std::array<Buffer, 4> freeDataBlocks;

struct ParsedTableBlock {
    ~ParsedTableBlock() {
        if (!data.capacity() || data.capacity() > (2u << 20)) return;
        const auto slot = std::ranges::min_element(freeDataBlocks, {}, &Buffer::capacity);
        if (slot->capacity() < data.capacity()) slot->swap(data);
    }
    struct Entry {
        Candidate candidate;
        std::array<char, 14> name;
        std::uint8_t length;
        Bytes value;
    };
    Buffer data;
    std::array<std::vector<Entry>, 4> lanes;
};

class ScanTable {
public:
    ScanTable(InputFiles& files, Path pathValue, const Manifest::TableMeta& meta, LevelDbStats& statsValue,
              std::span<const std::uint64_t> prefixes, bool tileOrder, std::optional<int> dimension,
              const BedrockLevelDb::Filter& filter)
        : path(std::move(pathValue)), stats(statsValue), files_(files), prefixes_(prefixes), tileOrder_(tileOrder) {
        readContext(path, [&] {
            const auto size = std::filesystem::file_size(path);
            require(size == meta.size, "LevelDB table size differs from MANIFEST");
            require(size >= kTableFooter, "Truncated LevelDB table footer");
            end_ = size - kTableFooter;
            const auto footer = files_.read(path, end_, kTableFooter);
            Cursor signature(Bytes{footer}.last(8));
            require(signature.le<std::uint64_t>() == kTableMagic, "Invalid LevelDB table magic");
            Cursor handles(Bytes{footer}.first(40));
            const auto metaIndex = readHandle(handles);
            const auto index = readHandle(handles);
            std::optional<TableBloom> bloom;
            if (dimension && !prefixes.empty() && prefixes.size() <= 64 && metaIndex.size) {
                try {
                    BlockEntries metadata(readBlock(files_, path, metaIndex, end_, stats));
                    constexpr std::string_view filterKey = "filter.leveldb.BuiltinBloomFilter2";
                    if (metadata.seek(filterKey, [](auto a, auto b) { return a.compare(b); }) && metadata.key == filterKey) {
                        Cursor handle(metadata.value);
                        bloom.emplace(readBlock(files_, path, readHandle(handle), end_, stats));
                    }
                } catch (const std::runtime_error&) {
                    // Optional metadata cannot exclude terrain when its encoding is unreadable.
                }
            }
            BlockEntries entries(readBlock(files_, path, index, end_, stats));
            std::uint64_t lower = keyPrefixLower(meta.smallest);
            bool valid;
            if (const auto first = std::lower_bound(prefixes.begin(), prefixes.end(), lower); first != prefixes.end()) {
                const auto target = prefixSeekKey(*first);
                ++stats.restartSeeks;
                valid = entries.seek({target.data(), target.size()}, compareInternal);
            } else {
                valid = entries.next();
            }
            while (valid) {
                require(entries.key.size() >= 8, "Invalid LevelDB index separator");
                const auto user = bytes(std::string_view(entries.key).substr(0, entries.key.size() - 8));
                const auto upper = keyPrefixUpper(user);
                const auto lo = lower;
                lower = keyPrefixLower(user);
                const auto lanes = blockLanes(lo, upper, prefixes, tileOrder);
                if (lanes) {
                    Cursor handle(entries.value);
                    const auto block = readHandle(handle);
                    if (bloom && !bloomMatches(*bloom, block, lo, upper, *dimension, filter)) {
                        ++stats.bloomRejectedBlocks;
                    } else {
                        blocks_.push_back({block, lanes, lo});
                        lanes_ |= lanes;
                    }
                }
                if (!prefixes.empty() && lower > prefixes.back()) break;
                valid = entries.next();
            }
            ++stats.sstables;
        });
    }

    unsigned lanes() const noexcept { return lanes_; }

    std::shared_ptr<const ParsedTableBlock> next(std::size_t& position, unsigned lane,
                                                  const BedrockLevelDb::Filter& filter, std::stop_token stop) {
        const auto bit = 1u << lane;
        while (position < blocks_.size()) {
            const auto index = position++;
            auto& block = blocks_[index];
            if (!(block.pending & bit)) continue;
            block.pending &= ~bit;
            if (const auto prior = shared_.find(index); prior != shared_.end()) {
                auto data = prior->second;
                if (!block.pending) shared_.erase(prior);
                return data;
            }
            auto data = std::make_shared<ParsedTableBlock>();
            auto slot = std::ranges::max_element(freeDataBlocks, {}, &Buffer::capacity);
            data->data = readBlock(files_, path, block.handle, end_, stats, true, stop, std::exchange(*slot, {}));
            const std::shared_ptr<const Buffer> bytesOwner(data, &data->data);
            BlockEntries entries(bytesOwner);
            const auto seek = [&](std::uint64_t prefix) {
                const auto target = prefixSeekKey(prefix);
                ++stats.restartSeeks;
                return entries.seek({target.data(), target.size()}, compareInternal);
            };
            auto desired = std::lower_bound(prefixes_.begin(), prefixes_.end(), block.lower);
            bool found = prefixes_.empty() ? entries.next() : desired != prefixes_.end() && seek(*desired);
            while (found) {
                if (stop.stop_requested()) throw ScanCancelled{};
                const std::string_view internal = entries.key;
                require(internal.size() >= 8, "Truncated LevelDB internal key");
                const auto key = internal.substr(0, internal.size() - 8);
                const auto prefix = keyPrefixLower(bytes(key));
                if (!prefixes_.empty() && prefix > *desired) {
                    desired = std::lower_bound(desired, prefixes_.end(), prefix);
                    if (desired == prefixes_.end()) break;
                    if (*desired != prefix) { found = seek(*desired); continue; }
                }
                if (const auto parsed = terrainKey(bytes(key))) {
                    const auto seq = Cursor(bytes(internal.substr(key.size()))).le<std::uint64_t>();
                    const auto type = static_cast<std::uint8_t>(seq);
                    require(type <= 1, "Unsupported LevelDB internal value type");
                    const auto entryLane = tileOrder_ ? columnLane(prefix) : 0;
                    if (!((block.pending | bit) & (1u << entryLane))) { found = entries.next(); continue; }
                    ++stats.records;
                    if (!filter(*parsed)) ++stats.filtered;
                    else {
                        auto& list = data->lanes[entryLane];
                        require(list.empty() || std::string_view(list.back().name.data(), list.back().length) <= key,
                                "LevelDB internal keys are not sorted");
                        ParsedTableBlock::Entry entry{{*parsed, seq >> 8, type == 0}, {},
                            static_cast<std::uint8_t>(key.size()), entries.value};
                        std::ranges::copy(key, entry.name.begin());
                        list.push_back(entry);
                    }
                }
                found = entries.next();
            }
            for (unsigned i = 0; i < data->lanes.size(); ++i)
                if (data->lanes[i].empty()) block.pending &= ~(1u << i);
            if (block.pending) {
                if (shared_.size() == 8) shared_.erase(shared_.begin());
                shared_.emplace(index, data);
            }
            return data;
        }
        return {};
    }

    const Path path;
    LevelDbStats& stats;

private:
    bool bloomMatches(const TableBloom& bloom, BlockHandle handle, std::uint64_t lower, std::uint64_t upper,
                      int dimension, const BedrockLevelDb::Filter& filter) const {
        auto prefix = std::lower_bound(prefixes_.begin(), prefixes_.end(), lower);
        for (; prefix != prefixes_.end() && *prefix <= upper; ++prefix) {
            const auto target = prefixSeekKey(*prefix);
            std::array<std::uint8_t,14> key{};
            std::memcpy(key.data(), target.data(), 8);
            Cursor column(Bytes(key).first(8));
            SubChunkKey section{column.le<std::int32_t>(), column.le<std::int32_t>(), dimension, 0};
            const auto tagOffset = dimension ? 12u : 8u;
            if (dimension) std::memcpy(key.data() + 8, &dimension, 4);
            constexpr std::array<std::uint8_t, 3> tags{43, 45, 47};
            for (const auto tag : tags) {
                section.tag = tag;
                key[tagOffset] = tag;
                const unsigned count = tag == 47 ? 256 : 1;
                for (unsigned y = 0; y < count; ++y) {
                    section.subChunkY = std::bit_cast<std::int8_t>(static_cast<std::uint8_t>(y));
                    if (!filter(section)) continue;
                    key[tagOffset + 1] = static_cast<std::uint8_t>(y);
                    if (bloom.mayMatch(handle.offset, Bytes(key).first(tagOffset + (tag == 47 ? 2 : 1)))) return true;
                }
            }
        }
        return false;
    }

    struct Block {
        BlockHandle handle;
        unsigned pending;
        std::uint64_t lower;
    };
    InputFiles& files_;
    std::span<const std::uint64_t> prefixes_;
    bool tileOrder_;
    std::uint64_t end_{};
    unsigned lanes_{};
    std::vector<Block> blocks_;
    std::unordered_map<std::size_t, std::shared_ptr<const ParsedTableBlock>> shared_;
};

class TableCursor {
public:
    TableCursor(ScanTable& table, unsigned lane) : table_(table), lane_(lane) {}

    bool advance(const BedrockLevelDb::Filter& filter, std::stop_token stop) try {
        return readContext(table_.path, [&] {
            while (!stop.stop_requested()) {
                if (block_ && position_ < block_->lanes[lane_].size()) {
                    const auto& entry = block_->lanes[lane_][position_++];
                    key = {entry.name.data(), entry.length};
                    require(previous_.empty() || previous_ <= key, "LevelDB block keys are not sorted");
                    previous_ = key;
                    candidate = entry.candidate;
                    value_ = entry.value;
                    return true;
                }
                block_.reset();
                position_ = 0;
                block_ = table_.next(nextBlock_, lane_, filter, stop);
                if (!block_) return false;
            }
            return false;
        });
    } catch (const ScanCancelled&) { return false; }

    [[nodiscard]] Bytes value() const { return value_; }
    std::string_view key;
    Candidate candidate;

private:
    ScanTable& table_;
    unsigned lane_{};
    std::size_t nextBlock_{}, position_{};
    std::shared_ptr<const ParsedTableBlock> block_;
    std::string previous_;
    Bytes value_;
};

struct WalSource {
    Path path;
    std::vector<Fragment> fragments;
};

struct WalValue {
    Candidate candidate;
    std::shared_ptr<const WalSource> source;
    std::size_t offset{}, size{};
    static constexpr std::size_t inlineLimit = 24;
    std::array<std::uint8_t, inlineLimit> inlinePayload{};

    void load(InputFiles& files, Buffer& buffer) const {
        if (!source) {
            const auto inlineBytes = Bytes(inlinePayload).first(size);
            buffer.assign(inlineBytes.begin(), inlineBytes.end());
            return;
        }
        buffer.resize(size);
        const auto end = offset + size;
        for (const auto& fragment : source->fragments) {
            const auto first = std::max(offset, fragment.logicalOffset);
            const auto last = std::min(end, fragment.logicalOffset + fragment.size);
            if (first < last) {
                files.read(source->path, fragment.fileOffset + (first - fragment.logicalOffset),
                    MutableBytes{buffer}.subspan(first - offset, last - first));
            }
        }
    }
};

using WalIndex = std::map<std::string, WalValue, std::less<>>;

void indexBatch(Bytes batch, const Path& path, std::span<const Fragment> fragments, WalIndex& index,
    const BedrockLevelDb::Filter& filter, LevelDbStats& stats) {
    Cursor cursor(batch);
    const auto sequence = cursor.le<std::uint64_t>();
    const auto count = cursor.le<std::uint32_t>();
    require(sequence <= kMaxSequence && (count == 0 || count - 1 <= kMaxSequence - sequence) &&
        count <= cursor.remaining() / 2, "Invalid LevelDB WAL batch header");
    std::shared_ptr<WalSource> source;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto type = cursor.le<std::uint8_t>();
        require(type <= 1, "Unsupported LevelDB WAL operation");
        const auto key = cursor.lengthPrefixed();
        const auto value = type == 1 ? cursor.lengthPrefixed() : Bytes{};
        const auto subChunk = terrainKey(key);
        if (!subChunk) {
            continue;
        }
        ++stats.records;
        if (filter && !filter(*subChunk)) {
            ++stats.filtered;
            continue;
        }
        const Candidate candidate{*subChunk, sequence + i, type == 0};
        const auto name = stringView(key);
        const auto found = index.find(name);
        if (found != index.end() && !newer(candidate, found->second.candidate)) {
            continue;
        }
        const bool external = type == 1 && value.size() > WalValue::inlineLimit;
        if (external && !source) {
            source = std::make_shared<WalSource>();
            source->path = path;
            source->fragments.assign(fragments.begin(), fragments.end());
        }
        WalValue entry{candidate, external ? source : nullptr, cursor.position() - value.size(), value.size()};
        if (!external) std::ranges::copy(value, entry.inlinePayload.begin());
        if (found == index.end()) {
            index.emplace(name, std::move(entry));
        } else {
            found->second = std::move(entry);
        }
    }
    require(cursor.remaining() == 0, "Trailing LevelDB WAL batch bytes");
}

struct DemandFiles {
    using Clock = std::chrono::steady_clock;
    struct Log {
        std::uint64_t checkpoint{}, previousSize{};
        std::filesystem::file_time_type mtime{};
        WalIndex index;
        bool tooDense{};
    };
    std::mutex mutex;
    Path directory;
    std::string manifestName;
    std::uint64_t manifestSize{};
    std::filesystem::file_time_type manifestTime{};
    Clock::time_point recent{};
    InputFiles files;
    std::map<std::uint64_t, Log> wal;
};

std::shared_ptr<DemandFiles> demandFiles(const Path& directory) {
    static std::mutex mutex;
    static std::list<std::shared_ptr<DemandFiles>> sources;
    std::lock_guard lock(mutex);
    const auto found = std::ranges::find_if(sources, [&](const auto& source) { return source->directory == directory; });
    if (found != sources.end()) {
        sources.splice(sources.begin(), sources, found);
        return sources.front();
    }
    auto source = std::make_shared<DemandFiles>();
    source->directory = directory;
    if (sources.size() == 4) sources.pop_back();
    sources.push_front(source);
    return source;
}
struct DenseWal {};

} // namespace

std::optional<SubChunkKey> parseSubChunkKey(std::span<const std::uint8_t> key) {
    if ((key.size() != 10 && key.size() != 14) || key[key.size() - 2] != 0x2f) {
        return std::nullopt;
    }
    Cursor cursor(key);
    SubChunkKey parsed;
    parsed.chunkX = cursor.le<std::int32_t>();
    parsed.chunkZ = cursor.le<std::int32_t>();
    if (key.size() == 14) {
        parsed.dimension = cursor.le<std::int32_t>();
        if (parsed.dimension == 0) {
            return std::nullopt;
        }
    }
    parsed.subChunkY = std::bit_cast<std::int8_t>(key.back());
    return parsed;
}

BedrockLevelDb::BedrockLevelDb(std::filesystem::path dbDirectory) : directory_(std::move(dbDirectory)) {}

LevelDbStats BedrockLevelDb::forEachSubChunk(const Visitor& visit, const Filter& selection, std::stop_token stop,
    std::span<const std::uint64_t> prefixes, const Visitor& biomeVisitor, ScanOrder order,
    std::optional<std::int32_t> exactDimension) const {
    const bool tileOrder = order == ScanOrder::Tile;
    const Filter filter = [&](const SubChunkKey& key) {
        return (!exactDimension || key.dimension == *exactDimension) &&
            (key.tag == 47 || biomeVisitor) && (!selection || selection(key));
    };
    LevelDbStats stats;
    if (stop.stop_requested()) return stats;
    InputFiles temporary;
    // CURRENT itself is replaced on rotation; never reuse a handle to it.
    const auto manifestName = currentManifest(temporary, directory_);
    const auto manifestPath = directory_ / manifestName;
    const auto manifestSize = std::filesystem::file_size(manifestPath);
    const auto source = prefixes.empty() ? nullptr : demandFiles(directory_);
    std::unique_lock<std::mutex> cachedLock;
    if (source) cachedLock = std::unique_lock(source->mutex, std::try_to_lock);
    DemandFiles ephemeral;
    auto& cached = cachedLock ? *source : ephemeral;
    const auto now = DemandFiles::Clock::now();
    const auto manifestTime = std::filesystem::last_write_time(manifestPath);
    const bool precise = !prefixes.empty();
    if (precise && (cached.manifestName != manifestName ||
        cached.manifestSize != manifestSize || cached.manifestTime != manifestTime ||
        now - cached.recent > std::chrono::seconds(10))) {
        cached.files = {};
        cached.wal.clear();
        cached.manifestName = manifestName;
        cached.manifestSize = manifestSize;
        cached.manifestTime = manifestTime;
    }
    if (precise) cached.recent = now;
    auto& files = precise ? cached.files : temporary;
    const auto manifest = loadManifestCached(files, directory_, manifestName, manifestPath, manifestSize, stop);
    if (stop.stop_requested()) return stats;
    std::map<std::uint64_t, Path> tables, logs;
    for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
        if (stop.stop_requested()) return stats;
        if (!entry.is_regular_file()) {
            continue;
        }
        const auto name = pathName(entry.path());
        const auto extension = entry.path().extension();
        if (extension != ".ldb" && extension != ".sst" && extension != ".log") {
            continue;
        }
        const auto number = fileNumber(std::string_view{name}.substr(0, name.size() - 4));
        if (!number) {
            continue;
        }
        if (extension == ".log") {
            if (*number >= *manifest.logNumber || *number == manifest.previousLogNumber) {
                require(logs.try_emplace(*number, entry.path()).second, "Duplicate LevelDB WAL file number");
            }
        } else if (extension == ".ldb") {
            tables.insert_or_assign(*number, entry.path());
        } else {
            tables.try_emplace(*number, entry.path());
        }
    }

    WalIndex wal;
    std::vector<std::pair<const Path*, std::uint64_t>> logSizes;
    std::erase_if(cached.wal, [&](const auto& item) { return !logs.contains(item.first); });
    const auto matches = [&](const SubChunkKey& key) {
        if (!filter(key)) return false;
        if (!precise) return true;
        const std::array column{key.chunkX, key.chunkZ};
        const auto prefix = keyPrefixLower({reinterpret_cast<const std::uint8_t*>(column.data()), sizeof(column)});
        return std::binary_search(prefixes.begin(), prefixes.end(), prefix);
    };
    for (const auto& [number, path] : logs) {
        if (stop.stop_requested()) return stats;
        const auto size = std::filesystem::file_size(path);
        logSizes.emplace_back(&path, size);
        const bool active = number >= *manifest.logNumber && number == logs.rbegin()->first;
        readContext(path, [&] {
            constexpr std::size_t maxCachedWal = 8u << 20;
            if (precise && size <= maxCachedWal && (cached.wal.contains(number) || cached.wal.size() < 4)) {
                auto& log = cached.wal[number];
                const auto time = std::filesystem::last_write_time(path);
                if (size < log.previousSize || (size == log.previousSize && time != log.mtime && log.checkpoint == size)) {
                    files.forget(path);
                    log = {};
                }
                LevelDbStats replay;
                if (!log.tooDense) try {
                    stats.incompleteWalTails += readLog(files, path, size, [&](Bytes record, auto fragments) {
                        indexBatch(record, path, fragments, log.index, {}, replay);
                        if (log.index.size() > 32768) throw DenseWal{};
                    }, stop, active, &log.checkpoint, &stats.walBytesRead) ? 1U : 0U;
                } catch (const DenseWal&) {
                    log.index.clear();
                    log.tooDense = true;
                } catch (...) {
                    cached.wal.erase(number);
                    files.forget(path);
                    throw;
                }
                log.previousSize = size;
                log.mtime = time;
                if (log.tooDense) {
                    stats.incompleteWalTails += readLog(files, path, size, [&](Bytes record, auto fragments) {
                        indexBatch(record, path, fragments, wal, matches, stats);
                    }, stop, active, nullptr, &stats.walBytesRead) ? 1U : 0U;
                }
                for (const auto prefix : prefixes) {
                    const auto seek = prefixSeekKey(prefix);
                    const std::string_view column(seek.data(), 8);
                    for (auto it = log.index.lower_bound(column); it != log.index.end() && it->first.starts_with(column); ++it) {
                        ++stats.records;
                        if (!filter(it->second.candidate.parsed)) { ++stats.filtered; continue; }
                        const auto found = wal.find(it->first);
                        if (found == wal.end() || newer(it->second.candidate, found->second.candidate))
                            wal.insert_or_assign(it->first, it->second);
                    }
                }
            } else {
                cached.wal.erase(number);
                stats.incompleteWalTails += readLog(files, path, size, [&](Bytes record, auto fragments) {
                    indexBatch(record, path, fragments, wal, matches, stats);
                }, stop, active, nullptr, &stats.walBytesRead) ? 1U : 0U;
            }
            ++stats.walFiles;
        });
    }

    const auto compare = [tileOrder](std::string_view a, std::string_view b) {
        if (tileOrder) {
            const auto aTile = keyPrefixLower(bytes(a)) & ~kColumnParity;
            const auto bTile = keyPrefixLower(bytes(b)) & ~kColumnParity;
            if (aTile != bTile) return aTile < bTile ? -1 : 1;
        }
        return a.compare(b);
    };
    const auto later = [&](const TableCursor* a, const TableCursor* b) { return compare(a->key, b->key) > 0; };
    std::priority_queue<TableCursor*, std::vector<TableCursor*>, decltype(later)> heap(later);
    std::vector<std::unique_ptr<ScanTable>> inputs;
    std::vector<std::unique_ptr<TableCursor>> cursors;
    struct Unopened { std::uint64_t lower; ScanTable* table; unsigned lane; };
    std::vector<Unopened> unopened;
    std::set<std::uint64_t> opened;
    for (const auto& [tableId, meta] : manifest.tables) {
        if (stop.stop_requested()) return stats;
        const auto number = tableId.second;
        require(opened.insert(number).second, "LevelDB table appears in multiple levels");
        if (!tableMatchesPrefixes(meta, prefixes)) continue;
        const auto found = tables.find(number);
        if (found == tables.end()) {
            throw std::runtime_error("Missing live LevelDB table " + std::to_string(number));
        }
        auto table = std::make_unique<ScanTable>(files, found->second, meta, stats, prefixes, tileOrder, exactDimension, filter);
        for (unsigned lane = 0; lane < (tileOrder ? 4u : 1u); ++lane) {
            if (!(table->lanes() & (1u << lane))) continue;
            const auto lower = keyPrefixLower(meta.smallest);
            const auto floor = tileOrder ? firstLanePrefix(lower, lane).value_or(lower) & ~kColumnParity : lower;
            unopened.push_back({floor, table.get(), lane});
        }
        inputs.push_back(std::move(table));
    }
    std::ranges::sort(unopened, std::greater{}, &Unopened::lower);
    const auto orderPrefix = [tileOrder](std::string_view key) {
        const auto prefix = keyPrefixLower(bytes(key));
        return tileOrder ? prefix & ~kColumnParity : prefix;
    };

    std::vector<const WalIndex::value_type*> orderedWal;
    if (tileOrder) {
        orderedWal.reserve(wal.size());
        for (const auto& entry : wal) orderedWal.push_back(&entry);
        std::ranges::sort(orderedWal, [&](auto* a, auto* b) { return compare(a->first, b->first) < 0; });
    }
    auto log = wal.begin();
    std::size_t logPosition{};
    const auto nextLog = [&]() -> const WalIndex::value_type* {
        if (tileOrder) return logPosition < orderedWal.size() ? orderedWal[logPosition] : nullptr;
        return log == wal.end() ? nullptr : &*log;
    };
    Buffer winnerBytes;
    while (!heap.empty() || nextLog() || !unopened.empty()) {
        if (stop.stop_requested()) return stats;
        while (!unopened.empty()) {
            auto boundary = heap.empty() ? UINT64_MAX : orderPrefix(heap.top()->key);
            if (const auto* next = nextLog()) boundary = std::min(boundary, orderPrefix(next->first));
            if (unopened.back().lower > boundary) break;
            const auto entry = unopened.back();
            unopened.pop_back();
            auto cursor = std::make_unique<TableCursor>(*entry.table, entry.lane);
            if (cursor->advance(filter, stop)) {
                heap.push(cursor.get());
                cursors.push_back(std::move(cursor));
            }
        }
        const auto* logEntry = nextLog();
        if (heap.empty() && !logEntry) break;
        const bool hasLog = logEntry && (heap.empty() || compare(logEntry->first, heap.top()->key) <= 0);
        const std::string key(hasLog ? std::string_view{logEntry->first} : heap.top()->key);
        std::optional<Candidate> winner;
        winnerBytes.clear();
        const auto* walWinner = hasLog ? &logEntry->second : nullptr;
        if (walWinner) {
            winner = walWinner->candidate;
            if (tileOrder) ++logPosition;
            else ++log;
        }
        while (!heap.empty() && heap.top()->key == key) {
            auto* table = heap.top();
            heap.pop();
            if (!winner || newer(table->candidate, *winner)) {
                winner = table->candidate;
                const auto payload = table->value();
                winnerBytes.clear();
                if (winner->parsed.tag == 47 || payload.size() <= kMaxBiomeBytes)
                    winnerBytes.assign(payload.begin(), payload.end());
                walWinner = nullptr;
            }
            if (table->advance(filter, stop)) {
                heap.push(table);
            }
        }
        if (winner->deleted) {
            ++stats.tombstones;
            continue;
        }
        if (walWinner && (winner->parsed.tag == 47 || walWinner->size <= kMaxBiomeBytes)) {
            if (walWinner->source)
                readContext(walWinner->source->path, [&] { walWinner->load(files, winnerBytes); });
            else
                walWinner->load(files, winnerBytes);
        }
        const auto& consume = winner->parsed.tag == 47 ? visit : biomeVisitor;
        if (!consume(RawSubChunkRecord{winner->parsed, winner->sequence, winnerBytes, stats.incompleteWalTails == 0})) {
            return stats;
        }
    }
    if (stop.stop_requested()) return stats;
    InputFiles fresh;
    require(currentManifest(fresh, directory_) == manifestName &&
        std::filesystem::file_size(manifestPath) == manifestSize, "LevelDB changed while reading; use a closed world copy");
    for (const auto& [path, size] : logSizes) {
        require(std::filesystem::file_size(*path) >= size, "LevelDB WAL prefix was truncated while reading");
    }
    return stats;
}

} // namespace horizon::leveldb_importer
