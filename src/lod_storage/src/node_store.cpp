#include "horizon/lod_storage/node_store.hpp"
#include "offline_io/binary.hpp"
#include "dimension_cursor.hpp"
#include "lmdb_sync.hpp"
#include "node_store_index.hpp"
#include <lmdb.h>
#include "zstd_context.hpp"
#include <bit>
#include <atomic>
#include <cstring>
#include <map>
#include <list>
#include <mutex>
#include <random>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace horizon::lod_storage {
using namespace lod::v2;
using namespace offline_io;
namespace {

struct DbError : std::runtime_error {
    int code;
    explicit DbError(int value) : std::runtime_error(mdb_strerror(value)), code(value) {}
};
void check(int rc) {
    if (rc)
        throw DbError(rc);
}
using Buffer = std::vector<std::uint8_t>;
std::array<std::uint8_t, 25> keyBytes(NodeKey key) {
    static_assert(std::endian::native == std::endian::little);
    std::array<std::uint8_t, 25> out;
    std::memcpy(out.data(), &key.worldHash, 8);
    std::memcpy(out.data() + 8, &key.dimension, 4);
    out[12] = key.lod;
    std::memcpy(out.data() + 13, &key.x, 4);
    std::memcpy(out.data() + 17, &key.y, 4);
    std::memcpy(out.data() + 21, &key.z, 4);
    return out;
}
MDB_val val(std::span<const std::uint8_t> buf) {
    return {buf.size(), const_cast<std::uint8_t*>(buf.data())};
}
// The generated DB reserves LOD 0 for generation receipts and previously used LOD 1
// for live session stamps. LOD 2 indexes the horizontal LOD0 survey tiles.
constexpr std::uint8_t kSurveyMarkerLod = 2;

constexpr std::size_t maxRecord = 32u << 20;
void appendBytes(Buffer& out, const void* data, std::size_t size) {
    if (!size) return;
    const auto start = out.size();
    out.resize(start + size);
    std::memcpy(out.data() + start, data, size);
}
Buffer& codecBuffer(std::size_t bytes, Buffer& large) {
    thread_local Buffer scratch;
    auto& out = bytes <= (2u << 20) ? scratch : large;
    out.clear();
    out.reserve(bytes);
    return out;
}
void putPalette(Buffer& out, const std::vector<std::string>& names) {
    appendLe(out, static_cast<std::uint16_t>(names.size()));
    for (const auto& s : names) {
        if (s.size() > 65535)
            throw std::length_error("Oversized node palette name");
        appendLe(out, static_cast<std::uint16_t>(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
}
std::vector<std::string> getPalette(Cursor& c) {
    const auto count = c.le<std::uint16_t>();
    if (!count)
        throw std::runtime_error("Empty node name table");
    std::vector<std::string> result;
    result.reserve(count);
    for (unsigned i = 0; i < count; ++i)
        result.emplace_back(stringView(c.take(c.le<std::uint16_t>())));
    return result;
}
bool sameContent(const VoxelNode& a, const VoxelNode& b) {
    return a.childMask == b.childMask && a.knownEmpty == b.knownEmpty && a.bits == b.bits &&
           a.palette == b.palette && a.words == b.words && a.materialPalette == b.materialPalette &&
           a.biomePalette == b.biomePalette;
}

// Compare semantic voxel data even if rebuilding the node reordered its palettes.
std::uint16_t changedBoundary(const VoxelNode* old, const VoxelNode& node) {
    if (!old || old->knownEmpty != node.knownEmpty) return 0x3ff;
    const bool sameNames = old->materialPalette == node.materialPalette && old->biomePalette == node.biomePalette;
    const auto equalName = [](const auto& a, unsigned ai, const auto& b, unsigned bi) {
        if (ai >= a.size() || bi >= b.size()) return ai == bi;
        return a[ai] == b[bi];
    };
    const auto differs = [&](unsigned x,unsigned y,unsigned z) {
        auto a = old->at(x,y,z), b = node.at(x,y,z);
        if (!sameNames) {
            if (!equalName(old->materialPalette,a.materialId,node.materialPalette,b.materialId) ||
                !equalName(old->materialPalette,a.extraMaterialId,node.materialPalette,b.extraMaterialId) ||
                !equalName(old->biomePalette,a.biomeId,node.biomePalette,b.biomeId)) return true;
            a.materialId=b.materialId; a.extraMaterialId=b.extraMaterialId; a.biomeId=b.biomeId;
        }
        return a != b;
    };
    std::uint16_t mask{};
    for (unsigned face=0;face<6;++face) {
        const unsigned edge = face & 1 ? 31 : 0;
        bool dirty = false;
        for (unsigned v=0;v<32 && !dirty;++v) for (unsigned u=0;u<32;++u) {
            if (face<2 ? differs(edge,v,u) : face<4 ? differs(u,edge,v) : differs(u,v,edge)) {dirty=true; break;}
        }
        if (dirty) mask |= 1u << face;
    }
    if (node.key.lod <= 1) for (unsigned corner=0;corner<4;++corner) {
        const unsigned x = corner & 1, z = corner >> 1;
        if (!(mask & (1u<<x)) || !(mask & (16u<<z))) continue;
        for (unsigned y=0;y<32;++y) if (differs(31*x,y,31*z)) { mask |= 64u<<corner; break; }
    }
    return mask;
}

constexpr std::uint32_t kHbn1Magic = 0x314e4248; // HBN1 inside Zstd frame
constexpr std::uint32_t kHbn2HeaderMagic = 0x324e4248; // HBN2 uncompressed 12-byte header (magic + uint64 hash) + Zstd frame
constexpr std::uint32_t kHbn3HeaderMagic = 0x334e4248; // HBN3 uncompressed 12-byte header + shared-dict Zstd frame
constexpr std::size_t kHbn2HeaderBytes = 12;

std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::optional<std::uint64_t> headerStamp(Bytes record) {
    if (record.size() < kHbn2HeaderBytes) return {};
    Cursor header(record.first(kHbn2HeaderBytes));
    const auto magic = header.le<std::uint32_t>();
    if (magic != kHbn3HeaderMagic && magic != kHbn2HeaderMagic) return {};
    return header.le<std::uint64_t>();
}

Buffer encode(const VoxelNode& n) {
    std::size_t bytes = 20 + n.palette.size() * 10 + n.words.size() * sizeof(std::uint64_t);
    for (const auto* names : {&n.materialPalette, &n.biomePalette})
        for (const auto& name : *names) bytes += 2 + name.size();
    if (bytes > maxRecord) throw std::length_error("Oversized node");
    Buffer large;
    auto& raw = codecBuffer(bytes, large);
    appendLe(raw, kHbn1Magic); // HBN1, node codec within the v2 cache.
    appendLe(raw, n.revision);
    appendLe(raw, n.childMask);
    appendLe(raw, static_cast<std::uint8_t>(n.knownEmpty));
    putPalette(raw, n.materialPalette);
    putPalette(raw, n.biomePalette);
    appendLe(raw, static_cast<std::uint16_t>(n.palette.size()));
    for (const auto& v : n.palette) {
        appendLe(raw, v.materialId);
        appendLe(raw, v.biomeId);
        appendLe(raw, v.extraMaterialId);
        appendLe(raw, v.shape);
        appendLe(raw, v.extraShape);
        raw.push_back(static_cast<std::uint8_t>(v.skyLight | (v.blockLight << 4)));
        raw.push_back(v.partial);
    }
    appendBytes(raw, n.words.data(), n.words.size() * sizeof(std::uint64_t));
    if (raw.size() > maxRecord)
        throw std::length_error("Oversized node");
    Buffer out(kHbn2HeaderBytes + ZSTD_compressBound(raw.size()));
    const auto len = ZSTD_compress_usingCDict(detail::compressor(), out.data() + kHbn2HeaderBytes,
                                              out.size() - kHbn2HeaderBytes, raw.data(), raw.size(),
                                              detail::voxelCDict());
    if (ZSTD_isError(len))
        throw std::runtime_error(ZSTD_getErrorName(len));
    out.resize(kHbn2HeaderBytes + len);
    // Write uncompressed 12-byte HBN3 header: magic (4B) + 64-bit content hash (8B) for O(1) ReadBatch::stamp().
    const std::uint64_t contentHash = fnv1a64(out.data() + kHbn2HeaderBytes, len);
    std::memcpy(out.data(), &kHbn3HeaderMagic, sizeof(kHbn3HeaderMagic));
    std::memcpy(out.data() + 4, &contentHash, sizeof(contentHash));
    return out;
}
VoxelNode decodeNode(NodeKey key, MDB_val value) {
    const auto* data = static_cast<const std::uint8_t*>(value.mv_data);
    std::size_t compSize = value.mv_size;
    bool useDict = false;
    if (compSize >= kHbn2HeaderBytes) {
        std::uint32_t hdrMagic{};
        std::memcpy(&hdrMagic, data, sizeof(hdrMagic));
        if (hdrMagic == kHbn3HeaderMagic || hdrMagic == kHbn2HeaderMagic) {
            std::uint64_t storedHash{};
            std::memcpy(&storedHash, data + 4, sizeof(storedHash));
            useDict = (hdrMagic == kHbn3HeaderMagic);
            data += kHbn2HeaderBytes;
            compSize -= kHbn2HeaderBytes;
            if (fnv1a64(data, compSize) != storedHash)
                throw std::runtime_error("Corrupt node header checksum");
        }
    }
    const auto frameSize = ZSTD_findFrameCompressedSize(data, compSize);
    if (ZSTD_isError(frameSize) || frameSize != compSize)
        throw std::runtime_error("Invalid compressed node frame");
    const auto size = ZSTD_getFrameContentSize(data, compSize);
    if (size > maxRecord || size < 16)
        throw std::runtime_error("Invalid compressed node size");
    Buffer large;
    auto& raw = codecBuffer(static_cast<std::size_t>(size), large);
    raw.resize(static_cast<std::size_t>(size));
    const auto got = useDict
        ? ZSTD_decompress_usingDDict(detail::decompressor(), raw.data(), raw.size(), data, compSize, detail::voxelDDict())
        : ZSTD_decompressDCtx(detail::decompressor(), raw.data(), raw.size(), data, compSize);
    if (got != size)
        throw std::runtime_error("Invalid compressed node");
    Cursor c(raw);
    if (c.le<std::uint32_t>() != kHbn1Magic)
        throw std::runtime_error("Unknown node format");
    VoxelNode n;
    n.key = key;
    n.revision = c.le<std::uint64_t>();
    n.childMask = c.le<std::uint8_t>();
    n.knownEmpty = c.le<std::uint8_t>() != 0;
    n.materialPalette = getPalette(c);
    n.biomePalette = getPalette(c);
    const auto sizePalette = c.le<std::uint16_t>();
    if (!sizePalette || sizePalette > kVoxelCount)
        throw std::runtime_error("Invalid voxel palette size");
    n.palette.resize(sizePalette);
    for (auto& v : n.palette) {
        v.materialId = c.le<std::uint16_t>();
        v.biomeId = c.le<std::uint16_t>();
        v.extraMaterialId = c.le<std::uint16_t>();
        v.shape = c.le<std::uint8_t>();
        v.extraShape = c.le<std::uint8_t>();
        const auto light = c.le<std::uint8_t>();
        v.skyLight = light & 15;
        v.blockLight = light >> 4;
        v.partial = c.le<std::uint8_t>() != 0;
        if ((v.materialId != lod::kUnknownMaterialId && v.materialId >= n.materialPalette.size()) ||
            v.extraMaterialId >= n.materialPalette.size() || v.biomeId >= n.biomePalette.size())
            throw std::runtime_error("Invalid voxel palette reference");
    }
    n.bits = static_cast<std::uint8_t>(std::bit_width(static_cast<unsigned>(sizePalette - 1)));
    n.words.resize(kVoxelCount * n.bits / 64);
    const auto words = c.take(n.words.size() * sizeof(std::uint64_t));
    if (!words.empty()) std::memcpy(n.words.data(), words.data(), words.size());
    if (c.remaining())
        throw std::runtime_error("Trailing node data");
    return n;
}
std::optional<MDB_val> lookup(MDB_txn* txn, MDB_dbi db, NodeKey key) {
    const auto encoded = keyBytes(key);
    auto k = val(encoded);
    MDB_val value{};
    const int rc = mdb_get(txn, db, &k, &value);
    if (rc == MDB_NOTFOUND)
        return {};
    check(rc);
    return value;
}
// 解码失败只说明这一条缓存记录损坏，不吞掉 LMDB 或内存分配错误。
struct CorruptNode : std::runtime_error { using std::runtime_error::runtime_error; };
VoxelNode decodeChecked(NodeKey key, MDB_val value) {
    try {
        auto node = decodeNode(key, value);
        if (node.bits) {
            const auto paletteCount = node.palette.size();
            const std::size_t capacity = std::size_t{1} << node.bits;
            // When paletteCount == 2^bits, every bits-wide index is mathematically in-bounds.
            if (paletteCount < capacity) {
                const auto* words = node.words.data();
                const unsigned bits = node.bits;
                const std::uint64_t mask = capacity - 1;
                for (unsigned i = 0; i < kVoxelCount; ++i) {
                    const unsigned bit = i * bits;
                    const unsigned word = bit >> 6;
                    const unsigned shift = bit & 63;
                    std::uint64_t id = words[word] >> shift;
                    if (shift + bits > 64) id |= words[word + 1] << (64 - shift);
                    if ((id & mask) >= paletteCount)
                        throw std::runtime_error("Invalid packed voxel palette index");
                }
            }
        }
        return node;
    } catch (const std::runtime_error& e) {
        throw CorruptNode(e.what());
    }
}
std::optional<VoxelNode> readChecked(MDB_txn* txn, MDB_dbi db, NodeKey key,
                                     std::atomic_uint64_t* bytesRead = nullptr) {
    const auto value = lookup(txn, db, key);
    if (!value)
        return {};
    if (bytesRead)
        bytesRead->fetch_add(value->mv_size, std::memory_order_relaxed);
    return decodeChecked(key, *value);
}
std::optional<VoxelNode> read(MDB_txn* txn, MDB_dbi db, NodeKey key, std::atomic_uint64_t* bytesRead = nullptr) {
    return readChecked(txn, db, key, bytesRead);
}
bool exists(MDB_txn* txn, MDB_dbi db, NodeKey key) {
    return lookup(txn, db, key).has_value();
}
using KeyBytes = std::array<std::uint8_t, 25>;
constexpr std::size_t deleteBytes = 64; // Key, item header and B-tree bookkeeping.
struct WriteRecord {
    KeyBytes key;
    Buffer bytes;
    MDB_dbi db;
};
void sortWrites(std::vector<WriteRecord>& records) {
    std::stable_sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
        return std::tie(a.db, a.key) < std::tie(b.db, b.key);
    });
}
void put(MDB_txn* txn, MDB_dbi db, Bytes key, Bytes data, std::size_t& written) {
    auto k = val(key), v = val(data);
    check(mdb_put(txn, db, &k, &v, 0));
    written += key.size() + data.size();
}
struct SnapshotChanged {};
using Dimension = std::pair<std::uint64_t, int>;
using DirtyParents = std::map<NodeKey, unsigned>;
constexpr std::size_t coarseBatchSize = 256;
} // namespace

struct NodeStore::DecodedCache {
    static constexpr std::size_t kStripeCount = 16;
    static constexpr std::size_t kPerStripeCap = 256; // 16 * 256 = 4096 decoded nodes max
    static constexpr std::size_t kPerStripeMaxBytes = 8u << 20; // 16 * 8 MiB = 128 MiB hard cap
    struct Item {
        NodeKey key;
        std::uint64_t stamp;
        std::shared_ptr<const VoxelNode> node;
        std::size_t bytes{};
    };
    struct Stripe {
        std::mutex mutex;
        std::list<Item> lru;
        std::unordered_map<NodeKey, std::list<Item>::iterator, NodeKeyHash> byKey;
        std::size_t bytes{};
    };
    std::array<Stripe, kStripeCount> stripes;
    std::array<std::mutex, kStripeCount> fills; // Unrelated cold pages can decompress in parallel.

    static std::size_t estimateBytes(const VoxelNode& n) noexcept {
        std::size_t total = sizeof(VoxelNode) + n.words.size() * sizeof(std::uint64_t) +
                            n.palette.size() * sizeof(Voxel);
        for (const auto& s : n.materialPalette) total += sizeof(std::string) + s.capacity();
        for (const auto& s : n.biomePalette) total += sizeof(std::string) + s.capacity();
        return total;
    }

    static std::size_t stripeOf(NodeKey key) noexcept {
        return (static_cast<std::size_t>(key.x) * 17U + static_cast<std::size_t>(key.y) * 7U +
                static_cast<std::size_t>(key.z) + key.lod) & (kStripeCount - 1U);
    }

    std::shared_ptr<const VoxelNode> find(NodeKey key, std::uint64_t stamp) {
        auto& s = stripes[stripeOf(key)];
        std::lock_guard lock(s.mutex);
        auto it = s.byKey.find(key);
        if (it == s.byKey.end() || it->second->stamp != stamp) return {};
        s.lru.splice(s.lru.begin(), s.lru, it->second);
        return it->second->node;
    }
    void forget(std::span<const NodeKey> keys) {
        for (auto key : keys) {
            auto& s = stripes[stripeOf(key)];
            std::lock_guard lock(s.mutex);
            if (auto it = s.byKey.find(key); it != s.byKey.end()) {
                s.bytes -= it->second->bytes;
                s.lru.erase(it->second);
                s.byKey.erase(it);
            }
        }
    }
    void forgetDimension(std::uint64_t world, int dim) {
        for (auto& s : stripes) {
            std::lock_guard lock(s.mutex);
            std::erase_if(s.byKey, [&](const auto& entry) {
                if (entry.first.worldHash != world || entry.first.dimension != dim) return false;
                s.bytes -= entry.second->bytes;
                s.lru.erase(entry.second);
                return true;
            });
        }
    }
    void insert(Item item) {
        if (!item.node) return;
        item.bytes = estimateBytes(*item.node);
        if (item.bytes > kPerStripeMaxBytes) return;
        auto& s = stripes[stripeOf(item.key)];
        std::lock_guard lock(s.mutex);
        if (auto prev = s.byKey.find(item.key); prev != s.byKey.end()) {
            s.bytes -= prev->second->bytes;
            s.lru.erase(prev->second);
            s.byKey.erase(prev);
        }
        s.bytes += item.bytes;
        s.lru.push_front(std::move(item));
        s.byKey.emplace(s.lru.front().key, s.lru.begin());
        while (s.byKey.size() > kPerStripeCap || (s.bytes > kPerStripeMaxBytes && s.byKey.size() > 1)) {
            s.bytes -= s.lru.back().bytes;
            s.byKey.erase(s.lru.back().key);
            s.lru.pop_back();
        }
    }
};

struct NodeStore::Impl {
    struct TempDirectory {
        std::filesystem::path path;
        ~TempDirectory() {
            if (path.empty())
                return;
            std::error_code ec;
            for (const auto* file : {"session.mdb", "session.mdb-lock"})
                std::filesystem::remove(path / file, ec);
            std::filesystem::remove(path, ec);
        }
    } temp;
    std::unique_ptr<MDB_env, decltype(&mdb_env_close)> env{nullptr, mdb_env_close};
    MDB_dbi nodes{}, columns{};
    std::map<Dimension, detail::LiveSectionRevisions> liveSectionSeq; // guarded by writer
    std::atomic_uint64_t pointReads{}, compressedReadBytes{}, batchReads{}, batchLookups{};
    mutable std::atomic_uint64_t summaryScans{}, generatedLookups{};
    std::shared_ptr<std::atomic_uint64_t> batchDecodes = std::make_shared<std::atomic_uint64_t>(0);
    mutable detail::LmdbMappingLock mapping;
    std::mutex writer;
    std::shared_ptr<DecodedCache> decoded = std::make_shared<DecodedCache>();
    std::optional<detail::DeferredSync> sync;
    std::filesystem::path dataFile;
    std::uint64_t summaryTxn{};
    std::map<std::pair<std::uint64_t, int>, DimensionSummary> summaries; // guarded by writer
    struct DeferredWork {
        DirtyParents pending;
        BoundaryMasks committed; // Retain notifications if a later batch fails.
    };
    std::map<Dimension, DeferredWork> deferredCoarse; // guarded by writer
    mutable detail::GeneratedRegions generatedCache;
    std::atomic_uint64_t generatedEpoch{1}, generatedVersion{};
    bool registered{};

    struct Registry {
        std::mutex mutex;
        std::condition_variable closed;
        struct Entry {
            std::weak_ptr<Impl> env;
            bool readonly;
        };
        std::map<std::filesystem::path, Entry> files;
    };
    static Registry& registry() {
        static Registry instance;
        return instance;
    }
    static std::filesystem::path canonical(const std::filesystem::path& path) {
        return std::filesystem::weakly_canonical(std::filesystem::absolute(path));
    }
    static std::shared_ptr<Impl> existing(const std::filesystem::path& path, std::unique_lock<std::mutex>& lock,
                                          bool writable) {
        auto& r = registry();
        for (;;) {
            const auto it = r.files.find(path);
            if (it == r.files.end()) return {};
            if (!writable || !it->second.readonly) {
                if (auto active = it->second.env.lock()) return active;
            }
            // The last owner is finishing sync/close. Do not open a second LMDB environment yet.
            r.closed.wait(lock);
        }
    }
    static std::shared_ptr<Impl> open(const std::filesystem::path& file) {
        if (file == ":memory:") return std::make_shared<Impl>(file, false);
        const auto path = canonical(file);
        auto& r = registry();
        std::unique_lock lock(r.mutex);
        if (auto active = existing(path, lock, true)) return active;
        auto result = std::make_shared<Impl>(path, false);
        r.files.emplace(path, Registry::Entry{result, false});
        result->registered = true;
        return result;
    }
    ~Impl() {
        sync.reset();
        env.reset();
        if (registered) {
            auto& r = registry();
            {
                std::lock_guard lock(r.mutex);
                r.files.erase(dataFile);
            }
            r.closed.notify_all();
        }
    }
    auto begin(unsigned flags) const { return detail::beginMapped(env.get(), mapping, flags, check); }
    void observeTransaction(std::uint64_t revision) {
        // An external writer invalidates both summary counts and cached receipt answers.
        if (revision != summaryTxn) {
            summaries.clear();
            generatedEpoch.fetch_add(1, std::memory_order_release);
        }
        summaryTxn = revision;
        generatedVersion.store(revision, std::memory_order_release);
    }
    template<class Operation>
    auto write(Operation operation, std::optional<std::uint64_t> prepared = {}, bool publishVersion = true) {
        for (;;) {
            try {
                auto t = begin(0);
                const auto revision = mdb_txn_id(t.get());
                observeTransaction(revision - 1);
                if (prepared && *prepared != revision - 1) throw SnapshotChanged{};
                std::size_t written = 0;
                auto result = operation(t.get(), written);
                check(mdb_txn_commit(t.release()));
                if (written) sync->dirty(written);
                summaryTxn = written ? revision : revision - 1;
                generatedVersion.store(publishVersion ? summaryTxn : 0, std::memory_order_release);
                return result;
            } catch (const DbError& e) {
                if (e.code != MDB_MAP_FULL) throw;
                detail::growMap(env.get(), mapping, check);
            }
        }
    }
    void commit(std::span<const WriteRecord> records, std::uint64_t prepared, bool publishVersion = true) {
        constexpr std::array marker{std::uint8_t{1}};
        write([&](MDB_txn* txn, std::size_t& written) {
            for (const auto& record : records) {
                const Bytes bytes = record.bytes.empty() ? Bytes(marker) : Bytes(record.bytes);
                put(txn, record.db, record.key, bytes, written);
            }
            return 0;
        }, prepared, publishVersion);
    }

    std::optional<bool> queryGenerated(NodeKey key, bool nonblocking) const {
        detail::MappedTxn t;
        if (nonblocking) {
            t.lock = mapping.trySharedLock();
            if (!t.lock) return {};
        } else {
            t.lock = mapping.sharedLock();
        }
        MDB_envinfo info{};
        check(mdb_env_info(env.get(), &info));
        const auto epoch = generatedEpoch.load(std::memory_order_acquire);
        const auto published = generatedVersion.load(std::memory_order_acquire);
        if (published == info.me_last_txnid) {
            if (const auto hit = generatedCache.find(key, epoch)) return hit;
        }
        MDB_txn* raw{};
        const auto rc = mdb_txn_begin(env.get(), nullptr, MDB_RDONLY, &raw);
        if (rc == MDB_MAP_RESIZED) {
            if (nonblocking) return {};
            t.lock.unlock();
            t = begin(MDB_RDONLY);
        } else {
            check(rc);
            t.txn.reset(raw);
        }
        generatedLookups.fetch_add(1, std::memory_order_relaxed);
        const auto version = mdb_txn_id(t.get());
        const bool result = exists(t.get(), columns, key);
        try {
            generatedCache.remember(key, result, epoch, generatedEpoch, version, generatedVersion);
        } catch (const std::bad_alloc&) {
            // A cache allocation is optional after a successful receipt read.
        }
        return result;
    }

    struct Input {
        std::shared_ptr<const VoxelNode> node;
        Buffer frame;
        bool corrupt{};
    };
    using Inputs = std::unordered_map<NodeKey, Input, NodeKeyHash>;
    using Built = std::unordered_map<NodeKey, VoxelNode, NodeKeyHash>;
    using Parent = std::pair<NodeKey, unsigned>;

    auto readAt(std::optional<std::uint64_t>& version) {
        auto txn = begin(MDB_RDONLY);
        const auto actual = mdb_txn_id(txn.get());
        if (version && *version != actual) throw SnapshotChanged{};
        version = actual;
        return txn;
    }
    Inputs readForIngest(std::vector<NodeKey> keys, std::optional<std::uint64_t>& version) {
        std::ranges::sort(keys, {}, keyBytes);
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        Inputs inputs;
        inputs.reserve(keys.size());
        {
            auto txn = readAt(version);
            for (const auto key : keys) {
                const auto value = lookup(txn.get(), nodes, key);
                if (!value) continue;
                auto& input = inputs[key];
                const Bytes record{static_cast<const std::uint8_t*>(value->mv_data), value->mv_size};
                const auto stamp = headerStamp(record);
                input.node = decoded->find(key, stamp ? *stamp : fnv1a64(record.data(), record.size()));
                if (!input.node) input.frame.assign(record.begin(), record.end());
            }
        }
        for (auto& [key, input] : inputs) {
            if (input.node) continue;
            try {
                input.node = std::make_shared<VoxelNode>(decodeChecked(key, val(input.frame)));
            } catch (const CorruptNode&) {
                input.corrupt = true;
            }
            Buffer{}.swap(input.frame);
        }
        return inputs;
    }

    static NodeKey childKey(NodeKey key, unsigned index) {
        return {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod - 1),
                key.x * 2 + int(index & 1), key.y * 2 + int((index >> 1) & 1), key.z * 2 + int(index >> 2)};
    }
    template<class Save>
    void prepareParents(std::span<const Parent> parents, const Built& built, std::optional<std::uint64_t>& version,
                        bool rebuild, Save save) {
        std::vector<NodeKey> keys;
        keys.reserve(parents.size());
        for (const auto& [key, _] : parents) keys.push_back(key);
        const auto previous = readForIngest(std::move(keys), version);
        keys.clear();
        for (const auto& [key, dirty] : parents) {
            const auto prior = previous.find(key);
            if (!rebuild && prior != previous.end() && prior->second.corrupt) continue;
            for (unsigned i = 0; i < 8; ++i) {
                if (!rebuild && prior != previous.end() && !(dirty & (1u << i))) continue;
                const auto child = childKey(key, i);
                if (!built.contains(child)) keys.push_back(child);
            }
        }
        const auto inputs = readForIngest(std::move(keys), version);
        for (const auto& [key, dirty] : parents) {
            const auto entry = previous.find(key);
            if (!rebuild && entry != previous.end() && entry->second.corrupt) continue;
            const auto* prior = entry != previous.end() ? entry->second.node.get() : nullptr;
            std::array<const VoxelNode*, 8> children{};
            for (unsigned i = 0; i < children.size(); ++i) {
                if (!rebuild && prior && !(dirty & (1u << i))) continue;
                const auto child = childKey(key, i);
                if (const auto it = built.find(child); it != built.end()) {
                    children[i] = &it->second;
                } else if (const auto input = inputs.find(child); input != inputs.end()) {
                    if (rebuild && input->second.corrupt) throw CorruptNode("Unreadable child during coarse rebuild");
                    children[i] = input->second.node.get();
                }
            }
            auto parent = downsample(key, children, *version + 1, rebuild ? nullptr : prior);
            if (rebuild || !prior || !sameContent(*prior, parent)) save(key, prior, std::move(parent));
        }
    }

    template<class Visit>
    void visitLod(MDB_txn* txn, std::uint64_t world, int dim, unsigned lod, Visit visit) {
        const auto prefixKey = keyBytes({world, dim, static_cast<std::uint8_t>(lod), 0, 0, 0});
        const auto prefix = Bytes(prefixKey).first<13>();
        MDB_cursor* raw{};
        check(mdb_cursor_open(txn, nodes, &raw));
        const std::unique_ptr<MDB_cursor, decltype(&mdb_cursor_close)> cursor(raw, mdb_cursor_close);
        auto key = val(prefix);
        MDB_val data{};
        for (auto op = MDB_SET_RANGE;; op = MDB_NEXT) {
            const auto rc = mdb_cursor_get(raw, &key, &data, op);
            if (rc == MDB_NOTFOUND) return;
            check(rc);
            if (key.mv_size != 25 || std::memcmp(key.mv_data, prefix.data(), prefix.size()) != 0) return;
            Cursor bits({static_cast<const std::uint8_t*>(key.mv_data) + prefix.size(), 12});
            visit(NodeKey{world, dim, static_cast<std::uint8_t>(lod),
                          bits.le<int>(), bits.le<int>(), bits.le<int>()});
        }
    }

    explicit Impl(std::filesystem::path file, bool readonly) {
        if (file == ":memory:") {
            std::random_device random;
            for (;;) {
                auto directory =
                    std::filesystem::temp_directory_path() / ("LLLayerRidge-v2-" + std::to_string(random()));
                if (std::filesystem::create_directory(directory)) {
                    temp.path = std::move(directory);
                    break;
                }
            }
            file = temp.path / "session.mdb";
        }
        if (!readonly && !file.parent_path().empty())
            std::filesystem::create_directories(file.parent_path());
        MDB_env* handle{};
        check(mdb_env_create(&handle));
        env.reset(handle);
        check(mdb_env_set_maxdbs(handle, 2));
        // A zero setting lets mdb_env_open adopt the existing metadata mapsize.
        const bool fresh = !readonly && (!std::filesystem::exists(file) || std::filesystem::file_size(file) == 0);
        check(mdb_env_set_mapsize(handle, fresh ? 64u << 20 : 0));
        dataFile = file;
        const auto path = file.u8string();
        const auto flags = MDB_NOSUBDIR | MDB_NOTLS | (readonly ? MDB_RDONLY : MDB_NOSYNC | MDB_NOMETASYNC);
        check(mdb_env_open(handle, reinterpret_cast<const char*>(path.c_str()), flags, 0664));
        check(mdb_reader_check(handle, nullptr));

        int nodesStatus, columnsStatus;
        {
            auto t = begin(MDB_RDONLY);
            nodesStatus = mdb_dbi_open(t.get(), "nodes", 0, &nodes);
            columnsStatus = mdb_dbi_open(t.get(), "generated", 0, &columns);
            if (nodesStatus != MDB_NOTFOUND) check(nodesStatus);
            if (columnsStatus != MDB_NOTFOUND) check(columnsStatus);
            observeTransaction(mdb_txn_id(t.get()));
            if (!nodesStatus && !columnsStatus) check(mdb_txn_commit(t.release()));
        }
        if (readonly) {
            check(nodesStatus);
            check(columnsStatus);
            return;
        }
        sync.emplace(handle, mapping);
        if (nodesStatus == MDB_NOTFOUND || columnsStatus == MDB_NOTFOUND) {
            write([&](MDB_txn* txn, std::size_t& written) {
                check(mdb_dbi_open(txn, "nodes", MDB_CREATE, &nodes));
                check(mdb_dbi_open(txn, "generated", MDB_CREATE, &columns));
                written += 2 * deleteBytes;
                return 0;
            });
        }
    }
};

NodeStore::NodeStore(const std::filesystem::path& file) : impl_(Impl::open(file)) {}
NodeStore::NodeStore(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
NodeStore::~NodeStore() = default;
void NodeStore::flush() { if (impl_->sync) impl_->sync->flush(); }
void NodeStore::withRemapLockForTest(const std::function<void()>& work) const {
    auto lock = impl_->mapping.exclusiveRemapLock();
    work();
}
std::optional<NodeKey> NodeStore::firstLeaf(int dimension,std::optional<std::uint64_t> world) const {
    auto t = impl_->begin(MDB_RDONLY);
    MDB_cursor* raw{};
    check(mdb_cursor_open(t.get(),impl_->nodes,&raw));
    const std::unique_ptr<MDB_cursor,decltype(&mdb_cursor_close)> cursor(raw,mdb_cursor_close);
    MDB_val key{},value{};
    if (!world) {
        const int rc=mdb_cursor_get(raw,&key,&value,MDB_FIRST);
        if (rc==MDB_NOTFOUND) return {};
        check(rc);
        Cursor c({static_cast<const std::uint8_t*>(key.mv_data),key.mv_size});
        world=c.le<std::uint64_t>();
    }
    const auto encoded = keyBytes({*world, dimension, 0, 0, 0, 0});
    const auto prefix = Bytes{encoded}.first<13>(); // world, dimension and LOD
    key=val(prefix);
    const int rc=mdb_cursor_get(raw,&key,&value,MDB_SET_RANGE);
    if (rc==MDB_NOTFOUND) return {};
    check(rc);
    const Bytes bytes{static_cast<const std::uint8_t*>(key.mv_data),key.mv_size};
    if (bytes.size()!=25 || !std::ranges::equal(bytes.first(prefix.size()),prefix)) return {};
    Cursor c(bytes.subspan(prefix.size()));
    return NodeKey{*world,dimension,0,c.le<std::int32_t>(),c.le<std::int32_t>(),c.le<std::int32_t>()};
}
std::shared_ptr<NodeStore> NodeStore::openShared(const std::filesystem::path& file) {
    return std::make_shared<NodeStore>(file);
}

template<class Operation>
auto NodeStore::probe(const std::filesystem::path& file, Operation operation) {
    const auto path = Impl::canonical(file);
    auto& registry = Impl::registry();
    std::unique_lock lock(registry.mutex);
    auto active = Impl::existing(path, lock, false);
    if (!active) {
        active = std::make_shared<Impl>(path, true);
        registry.files.emplace(path, Impl::Registry::Entry{active, true});
        active->registered = true;
    }
    lock.unlock();
    return operation(NodeStore(std::move(active)));
}

std::optional<CacheIdentity> NodeStore::probeIdentity(const std::filesystem::path& file, std::uint64_t& world) {
    return probe(file, [&](const NodeStore& store) { return store.identity(world); });
}
NodeStore::DimensionSummary NodeStore::probeSummary(const std::filesystem::path& file, std::uint64_t world, int dimension) {
    return probe(file, [&](const NodeStore& store) { return store.summary(world, dimension); });
}

namespace {
const Buffer identityKey{'i', 'd'};
std::optional<CacheIdentity> readIdentity(MDB_txn* txn, MDB_dbi db, std::uint64_t& payloadWorld) {
    auto key = val(identityKey);
    MDB_val data{};
    const auto rc = mdb_get(txn, db, &key, &data);
    if (rc == MDB_NOTFOUND)
        return {};
    check(rc);
    Cursor c({static_cast<const std::uint8_t*>(data.mv_data), data.mv_size});
    payloadWorld = c.le<std::uint64_t>();
    CacheIdentity info;
    info.seed = c.le<std::int64_t>();
    info.generator = c.le<std::int32_t>();
    auto names = getPalette(c);
    if (names.size() != 2 || c.remaining())
        throw std::runtime_error("Invalid world identity");
    info.label = std::move(names[0]);
    info.location = std::move(names[1]);
    return info;
}
} // namespace
std::optional<CacheIdentity> NodeStore::identity(std::uint64_t& world) const {
    auto t = impl_->begin(MDB_RDONLY);
    return readIdentity(t.get(), impl_->columns, world);
}
std::uint64_t NodeStore::identify(const CacheIdentity& identity, std::uint64_t world) {
    std::lock_guard writer(impl_->writer);
    return impl_->write([&](MDB_txn* txn, std::size_t& written) {
        auto payload = world;
        const auto old = readIdentity(txn, impl_->columns, payload);
        if (old && old->seed == identity.seed && old->generator == identity.generator &&
            old->label == identity.label && old->location == identity.location) return payload;
        Buffer raw;
        appendLe(raw, payload);
        appendLe(raw, identity.seed);
        appendLe(raw, identity.generator);
        putPalette(raw, {identity.label, identity.location});
        put(txn, impl_->columns, identityKey, raw, written);
        return payload;
    });
}

bool NodeStore::probeBackupTo(const std::filesystem::path& file, const std::filesystem::path& newFile) {
    return probe(file, [&](const NodeStore& store) {
        if (!store.count()) return false;
        store.backupTo(newFile);
        return true;
    });
}
void NodeStore::backupTo(const std::filesystem::path& file) const {
    auto lock = impl_->mapping.sharedLock();
    const auto name = file.u8string();
    check(mdb_env_copy2(impl_->env.get(), reinterpret_cast<const char*>(name.c_str()), MDB_CP_COMPACT));
}
std::optional<VoxelNode> NodeStore::get(NodeKey key) const {
    auto t = impl_->begin(MDB_RDONLY);
    impl_->pointReads.fetch_add(1, std::memory_order_relaxed);
    try {
        return read(t.get(), impl_->nodes, key, &impl_->compressedReadBytes);
    } catch (const CorruptNode&) {
        return {};
    }
}
NodeStore::ReadBatch NodeStore::readBatch(std::span<const NodeKey> keys) const {
    return readBatchIfMiss(keys, {});
}

NodeStore::ReadBatch NodeStore::readBatchIfMiss(std::span<const NodeKey> keys, const BatchProbe& probe) const {
    ReadBatch batch;
    if (keys.empty()) return batch;
    batch.cache_ = impl_->decoded;
    batch.decodes_ = impl_->batchDecodes;

    struct Record {
        KeyBytes raw;
        NodeKey key;
        std::optional<MDB_val> value;
    };
    std::array<Record, ReadBatch::inlineCapacity> local;
    std::vector<Record> overflow;
    if (keys.size() > local.size()) overflow.resize(keys.size());
    auto ordered = overflow.empty() ? std::span<Record>(local).first(keys.size()) : std::span<Record>(overflow);
    for (std::size_t i = 0; i < keys.size(); ++i) ordered[i] = {keyBytes(keys[i]), keys[i], {}};
    std::ranges::sort(ordered, {}, &Record::raw);
    const auto duplicates = std::ranges::unique(ordered, {}, &Record::raw);
    ordered = ordered.first(duplicates.begin() - ordered.begin());
    batch.size_ = ordered.size();
    if (batch.size_ > batch.inlineCapacity) batch.overflow_.resize(batch.size_);

    auto txn = impl_->begin(MDB_RDONLY);
    std::size_t lookups = 0;
    std::uint64_t bytes = 0;
    const auto stampOf = [](MDB_val value) {
        const Bytes raw(static_cast<const std::uint8_t*>(value.mv_data), value.mv_size);
        if (const auto stamp = headerStamp(raw)) return *stamp;
        return fnv1a64(raw.data(), raw.size());
    };
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        auto& record = ordered[i];
        auto& entry = batch.entries()[i];
        entry.key = record.key;
        auto k = val(record.raw);
        MDB_val value{};
        const auto rc = mdb_get(txn.get(), impl_->nodes, &k, &value);
        ++lookups;
        if (rc == MDB_NOTFOUND) continue;
        check(rc);
        record.value = value;
        entry.stamp = stampOf(value);
    }
    const bool hit = probe && probe([&](NodeKey key) -> std::optional<std::uint64_t> {
        const auto entries = batch.entries();
        if (auto it = std::ranges::find(entries, key, &ReadBatch::Entry::key); it != entries.end())
            return it->stamp;
        ++lookups;
        if (const auto value = lookup(txn.get(), impl_->nodes, key)) return stampOf(*value);
        return {};
    });
    if (!hit) {
        for (std::size_t i = 0; i < ordered.size(); ++i) {
            const auto& record = ordered[i];
            if (!record.value) continue;
            auto& entry = batch.entries()[i];
            const auto value = *record.value;
            entry.node = impl_->decoded->find(entry.key, *entry.stamp);
            if (entry.node) continue;
            entry.compressed.emplace(value.mv_size);
            if (value.mv_size) std::memcpy(entry.compressed->data(), value.mv_data, value.mv_size);
            bytes += value.mv_size;
        }
    }
    impl_->batchReads.fetch_add(1, std::memory_order_relaxed);
    impl_->batchLookups.fetch_add(lookups, std::memory_order_relaxed);
    impl_->compressedReadBytes.fetch_add(bytes, std::memory_order_relaxed);
    return batch;
}
std::vector<std::optional<std::uint64_t>> NodeStore::readStamps(std::span<const NodeKey> keys) const {
    std::vector<std::optional<std::uint64_t>> stamps(keys.size());
    if (keys.empty()) return stamps;
    auto txn = impl_->begin(MDB_RDONLY);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (const auto value = lookup(txn.get(), impl_->nodes, keys[i])) {
            const Bytes record{static_cast<const std::uint8_t*>(value->mv_data), value->mv_size};
            if (const auto header = headerStamp(record)) stamps[i] = header;
            else stamps[i] = fnv1a64(record.data(), record.size());
        }
    }
    impl_->batchReads.fetch_add(1, std::memory_order_relaxed);
    impl_->batchLookups.fetch_add(keys.size(), std::memory_order_relaxed);
    return stamps;
}

std::optional<std::uint64_t> NodeStore::ReadBatch::stamp(NodeKey key) const {
    const auto slots = entries();
    const auto it = std::ranges::find(slots, key, &Entry::key);
    return it == slots.end() ? std::nullopt : it->stamp;
}
const VoxelNode* NodeStore::ReadBatch::decode(NodeKey key) {
    const auto slots = entries();
    const auto it = std::ranges::find(slots, key, &Entry::key);
    if (it == slots.end() || it->corrupt) return nullptr;
    auto& entry = *it;
    if (!entry.node && entry.compressed) {
        const auto version = *entry.stamp;
        entry.node = cache_->find(key, version);
        if (!entry.node) {
            const auto stripe = DecodedCache::stripeOf(key);
            std::lock_guard fill(cache_->fills[stripe]);
            entry.node = cache_->find(key, version);
            if (!entry.node) {
                try {
                    entry.node = std::make_shared<VoxelNode>(decodeChecked(key, val(*entry.compressed)));
                } catch (const CorruptNode&) {
                    entry.corrupt = true;
                    entry.compressed.reset();
                    return nullptr;
                }
                cache_->insert({key, version, entry.node});
                decodes_->fetch_add(1, std::memory_order_relaxed);
            }
        }
        entry.compressed.reset();
    }
    return entry.node.get();
}
NodeStore::ReadStats NodeStore::readStats() const noexcept {
    return {impl_->pointReads.load(std::memory_order_relaxed),
            impl_->compressedReadBytes.load(std::memory_order_relaxed),
            impl_->batchReads.load(std::memory_order_relaxed),
            impl_->batchLookups.load(std::memory_order_relaxed),
            impl_->batchDecodes->load(std::memory_order_relaxed),
            impl_->summaryScans.load(std::memory_order_relaxed), impl_->generatedLookups.load(std::memory_order_relaxed)};
}
bool NodeStore::contains(NodeKey key) const {
    auto t = impl_->begin(MDB_RDONLY);
    return exists(t.get(), impl_->nodes, key);
}
std::vector<NodeKey> NodeStore::existingKeys(std::span<const NodeKey> keys) const {
    std::vector<NodeKey> out;
    if (keys.empty()) return out;
    out.reserve(keys.size());
    auto t = impl_->begin(MDB_RDONLY);
    for (const auto key : keys) {
        if (exists(t.get(), impl_->nodes, key)) out.push_back(key);
    }
    return out;
}
bool NodeStore::generated(std::uint64_t world, int dim, int x, int z) const {
    return *impl_->queryGenerated({world, dim, 0, x, 0, z}, false);
}
std::optional<bool> NodeStore::tryGenerated(std::uint64_t world, int dim, int x, int z) const {
    return impl_->queryGenerated({world, dim, 0, x, 0, z}, true);
}
std::uint64_t NodeStore::count() const {
    auto t = impl_->begin(MDB_RDONLY);
    MDB_stat stat{};
    check(mdb_stat(t.get(), impl_->nodes, &stat));
    return stat.ms_entries;
}
NodeStore::DimensionSummary NodeStore::summary(std::uint64_t world, int dim) const {
    std::lock_guard writer(impl_->writer);
    auto txn = impl_->begin(MDB_RDONLY);
    impl_->observeTransaction(mdb_txn_id(txn.get()));
    auto it = impl_->summaries.find({world, dim});
    if (it == impl_->summaries.end()) {
        impl_->summaryScans.fetch_add(1, std::memory_order_relaxed);
        DimensionSummary counts;
        detail::visitDimension(txn.get(), impl_->nodes, world, dim, 0, [&](NodeKey key) {
            ++counts.nodes;
            if (!key.lod) ++counts.leaves;
            return false;
        }, check);
        it = impl_->summaries.emplace(std::pair{world, dim}, counts).first;
    }
    auto result = it->second;
    result.fileBytes = std::filesystem::file_size(impl_->dataFile);
    return result;
}

void NodeStore::rebuildCoarseLevels(std::uint64_t world, int dim) {
    std::lock_guard writer(impl_->writer);
    const Dimension dimension{world, dim};
    // A partial rebuild can be rerun: a lower level is complete before its parent
    // level is touched, and obsolete records are removed only from that level.
    auto batchLimit = coarseBatchSize;
    for (;;) {
        try {
            std::optional<std::uint64_t> version;
            std::vector<NodeKey> leaves;
            {
                auto read = impl_->readAt(version);
                impl_->visitLod(read.get(), world, dim, 0, [&](NodeKey key) { leaves.push_back(key); });
            }
            // Refuse a damaged base before committing any coarse changes, even when
            // corruption is in a leaf beyond the first batch.
            for (std::size_t i = 0; i < leaves.size(); i += coarseBatchSize) {
                const auto end = i + std::min(coarseBatchSize, leaves.size() - i);
                const auto inputs = impl_->readForIngest({leaves.begin() + i, leaves.begin() + end}, version);
                if (std::ranges::any_of(inputs, [](const auto& entry) { return entry.second.corrupt; }))
                    throw CorruptNode("Unreadable leaf during coarse rebuild");
            }
            for (unsigned lod = 1; lod <= kMaxNodeLod; ++lod) {
                std::set<NodeKey> wanted;
                std::vector<NodeKey> obsolete;
                {
                    auto read = impl_->readAt(version);
                    impl_->visitLod(read.get(), world, dim, lod - 1,
                        [&](NodeKey child) { wanted.insert(parentKey(child)); });
                    impl_->visitLod(read.get(), world, dim, lod,
                        [&](NodeKey key) { if (!wanted.contains(key)) obsolete.push_back(key); });
                }
                std::vector<Impl::Parent> batch;
                batch.reserve(batchLimit);
                auto rebuildBatch = [&] {
                    std::vector<WriteRecord> records;
                    impl_->prepareParents(batch, {}, version, true, [&](NodeKey key, const VoxelNode*, VoxelNode node) {
                        records.push_back({keyBytes(key), encode(node), impl_->nodes});
                    });
                    sortWrites(records);
                    impl_->commit(records, *version);
                    version = impl_->summaryTxn;
                    impl_->summaries.erase(dimension);
                    batch.clear();
                };
                for (const auto key : wanted) {
                    batch.emplace_back(key, 0xff);
                    if (batch.size() == batchLimit) rebuildBatch();
                }
                if (!batch.empty()) rebuildBatch();
                for (std::size_t i = 0; i < obsolete.size(); i += batchLimit) {
                    const auto keys = std::span(obsolete).subspan(i, std::min(batchLimit, obsolete.size() - i));
                    impl_->write([&](MDB_txn* txn, std::size_t& written) {
                        for (const auto key : keys) {
                            const auto encoded = keyBytes(key);
                            auto k = val(encoded);
                            check(mdb_del(txn, impl_->nodes, &k, nullptr));
                            written += deleteBytes;
                        }
                        return 0;
                    }, version);
                    version = impl_->summaryTxn;
                    impl_->summaries.erase(dimension);
                }
            }
            break;
        } catch (const SnapshotChanged&) {
            // An external write can affect any lower level. Restart at the leaves.
        } catch (const DbError& error) {
            if (error.code != MDB_TXN_FULL || batchLimit == 1) throw;
            batchLimit /= 2;
        }
    }
    impl_->decoded->forgetDimension(world, dim);
    impl_->deferredCoarse.erase(dimension);
    impl_->summaries.erase(dimension);
}

void NodeStore::clearDimension(std::uint64_t world, int dim) {
    std::lock_guard writer(impl_->writer);
    impl_->write([&](MDB_txn* txn, std::size_t& written) {
        for (auto db : {impl_->nodes, impl_->columns})
            detail::visitDimension(txn, db, world, dim, 0, [&](NodeKey) { written += deleteBytes; return true; }, check);
        return 0;
    }, {}, false);
    impl_->generatedEpoch.fetch_add(1, std::memory_order_release);
    impl_->generatedVersion.store(impl_->summaryTxn, std::memory_order_release);
    impl_->decoded->forgetDimension(world,dim);
    impl_->deferredCoarse.erase({world, dim});
    impl_->liveSectionSeq.erase({world, dim});
    impl_->summaries[{world, dim}] = {};
}
std::size_t NodeStore::deferredCoarseCount(std::uint64_t world, int dim) const {
    std::lock_guard writer(impl_->writer);
    const auto it = impl_->deferredCoarse.find({world, dim});
    return it == impl_->deferredCoarse.end() ? 0 : it->second.pending.size();
}

std::vector<lod::TileKey> NodeStore::surveyedTiles(std::uint64_t world, int dim) const {
    auto txn = impl_->begin(MDB_RDONLY);
    std::vector<lod::TileKey> surveyed;
    detail::visitDimension(txn.get(), impl_->columns, world, dim, kSurveyMarkerLod, [&](NodeKey key) {
        if (key.lod == kSurveyMarkerLod && key.y == 0) surveyed.push_back({world, dim, 0, key.x, key.z});
        return false;
    }, check);
    return surveyed;
}

void NodeStore::forgetSurveyedTiles(std::uint64_t world, int dim, std::span<const lod::TileKey> tiles) {
    if (tiles.empty()) return;
    std::lock_guard writer(impl_->writer);
    impl_->write([&](MDB_txn* txn, std::size_t& written) {
        for (const auto& tile : tiles) {
            if (tile.worldHash != world || tile.dimension != dim || tile.lod != 0) continue;
            const auto encoded = keyBytes({world, dim, kSurveyMarkerLod, tile.tileX, 0, tile.tileZ});
            auto key = val(encoded);
            const int rc = mdb_del(txn, impl_->columns, &key, nullptr);
            if (rc != MDB_NOTFOUND) {
                check(rc);
                written += deleteBytes;
            }
        }
        return 0;
    });
}

std::vector<NodeKey> NodeStore::flushDeferredCoarse(std::uint64_t world, int dim, BoundaryMasks* boundaries,
                                                  std::size_t maxBatches) {
    std::lock_guard writer(impl_->writer);
    const auto defIt = impl_->deferredCoarse.find({world, dim});
    if (defIt == impl_->deferredCoarse.end()) {
        if (boundaries) boundaries->clear();
        return {};
    }
    auto& work = defIt->second;
    auto batchLimit = coarseBatchSize;
    while (maxBatches && !work.pending.empty()) {
        // NodeKey orders LOD before coordinates, so all children are committed before
        // any parent at the following level is prepared.
        std::vector<Impl::Parent> batch;
        batch.reserve(batchLimit);
        const auto lod = work.pending.begin()->first.lod;
        for (auto it = work.pending.begin(); it != work.pending.end() && it->first.lod == lod &&
            batch.size() < batchLimit; ++it) batch.push_back(*it);
        try {
            std::optional<std::uint64_t> version;
            std::vector<WriteRecord> records;
            BoundaryMasks changed;
            DirtyParents next;
            std::uint64_t added = 0;
            impl_->prepareParents(batch, {}, version, false, [&](NodeKey key, const VoxelNode* prior, VoxelNode node) {
                if (!prior) ++added;
                records.push_back({keyBytes(key), encode(node), impl_->nodes});
                changed.emplace(key, boundaries ? changedBoundary(prior, node) : 0x3ff);
                if (key.lod < kMaxNodeLod) next[parentKey(key)] |= 1u << octant(key.x, key.y, key.z);
            });
            sortWrites(records);
            impl_->commit(records, *version);
            --maxBatches;
            for (const auto& [key, _] : batch) work.pending.erase(key);
            work.pending.merge(next);
            for (const auto& [key, mask] : next) work.pending.find(key)->second |= mask;
            work.committed.merge(changed);
            for (const auto& [key, mask] : changed) work.committed.find(key)->second |= mask;
            if (auto it = impl_->summaries.find({world, dim}); it != impl_->summaries.end()) it->second.nodes += added;
        } catch (const SnapshotChanged&) {
            // Keep the batch pending and recompute from the latest read snapshot.
        } catch (const DbError& error) {
            if (error.code != MDB_TXN_FULL || batch.size() <= 1) throw;
            batchLimit = batch.size() / 2;
        }
    }
    std::vector<NodeKey> result;
    result.reserve(work.committed.size());
    for (const auto& [key, _] : work.committed) result.push_back(key);
    impl_->decoded->forget(result);
    if (boundaries) {
        boundaries->clear();
        boundaries->swap(work.committed);
    } else {
        work.committed.clear();
    }
    if (work.pending.empty()) impl_->deferredCoarse.erase(defIt);
    return result;
}

std::vector<NodeKey> NodeStore::ingest(std::uint64_t world, int dim,
                                       std::span<const lod::SubChunkSnapshot* const> sections,
                                       std::span<const std::array<int, 2>> generatedColumns,
                                       std::span<const std::uint64_t> sourceRevisions, bool fromDisk,
                                       BoundaryMasks* boundaries, bool deferCoarse,
                                       std::span<const lod::TileKey> surveyed,
                                       std::vector<lod::TileKey>* committedSurveyed) {
    BoundaryMasks masks;
    if (!sourceRevisions.empty() && sourceRevisions.size() != sections.size())
        throw std::invalid_argument("Expected one source revision per section");
    if (sections.empty() && generatedColumns.empty() && surveyed.empty()) {
        if (committedSurveyed) committedSurveyed->clear();
        if (!deferCoarse) return flushDeferredCoarse(world, dim, boundaries);
        return {};
    }
    std::lock_guard writer(impl_->writer);
    const Dimension dimension{world, dim};
    for (;;) {
        try {
            std::optional<std::uint64_t> version;
            std::vector<NodeKey> leafKeys;
            leafKeys.reserve(sections.size());
            for (const auto* section : sections)
                if (section && !section->isPlaceholder) leafKeys.push_back(leafKey(world, dim, *section));
            const auto previous = impl_->readForIngest(std::move(leafKeys), version);
            const auto revision = *version + 1;

            struct LeafInput {
                std::vector<const lod::SubChunkSnapshot*> updates, fill;
                const VoxelNode* previous{};
                bool corrupt{};
            };
            std::unordered_map<NodeKey, LeafInput, NodeKeyHash> leaves;
            std::set<std::array<int, 2>> corruptColumns;
            std::unordered_map<std::uint64_t, std::uint64_t> liveThisBatch;
            const auto liveBucket = impl_->liveSectionSeq.find(dimension);
            for (std::size_t i = 0; i < sections.size(); ++i) {
                const auto* section = sections[i];
                if (!section || section->isPlaceholder) continue;
                const auto key = leafKey(world, dim, *section);
                auto [leaf, inserted] = leaves.try_emplace(key);
                auto& input = leaf->second;
                if (inserted) {
                    if (const auto it = previous.find(key); it != previous.end()) {
                        input.previous = it->second.node.get();
                        input.corrupt = it->second.corrupt;
                    }
                }
                if (input.corrupt) {
                    corruptColumns.insert({section->chunkX, section->chunkZ});
                    continue;
                }
                const auto stamp = detail::LiveSectionRevisions::pack(section->chunkX, section->chunkZ, section->sectionY);
                const auto seq = sourceRevisions.empty() ? revision : sourceRevisions[i];
                std::optional<std::uint64_t> prior;
                if (stamp) {
                    if (const auto staged = liveThisBatch.find(*stamp); staged != liveThisBatch.end())
                        prior = staged->second;
                    else if (liveBucket != impl_->liveSectionSeq.end()) prior = liveBucket->second.find(*stamp);
                }
                if (prior && (fromDisk || *prior > seq)) {
                    if (fromDisk) input.fill.push_back(section);
                    continue;
                }
                if (!fromDisk && stamp) liveThisBatch.insert_or_assign(*stamp, seq);
                input.updates.push_back(section);
            }

            std::array<DirtyParents, kMaxNodeLod + 1> parentsByLod;
            if (fromDisk) {
                // Unchanged saved data may still be needed to repair missing intermediate pages.
                std::unordered_map<NodeKey, unsigned, NodeKeyHash> ancestors;
                for (const auto& [key, leaf] : leaves) {
                    if (leaf.corrupt || (leaf.updates.empty() && leaf.fill.empty())) continue;
                    for (auto child = key; child.lod < kMaxNodeLod;) {
                        const auto parent = parentKey(child);
                        auto [entry, inserted] = ancestors.try_emplace(parent, 0);
                        entry->second |= 1u << octant(child.x, child.y, child.z);
                        if (!inserted) break;
                        child = parent;
                    }
                }
                std::vector<NodeKey> keys;
                keys.reserve(ancestors.size());
                for (const auto& [key, _] : ancestors) keys.push_back(key);
                std::ranges::sort(keys, {}, keyBytes);
                auto read = impl_->readAt(version);
                for (auto key : keys)
                    if (!exists(read.get(), impl_->nodes, key)) parentsByLod[key.lod][key] |= ancestors.at(key);
            }

            DimensionSummary added;
            masks.clear();
            std::vector<WriteRecord> records;
            std::vector<NodeKey> changed;
            Impl::Built previousLevel, currentLevel;
            const auto save = [&](NodeKey key, const VoxelNode* prior, VoxelNode node, Impl::Built& level) {
                if (!prior) {
                    ++added.nodes;
                    if (!key.lod) ++added.leaves;
                }
                records.push_back({keyBytes(key), encode(node), impl_->nodes});
                if (boundaries) masks.emplace(key, changedBoundary(prior, node));
                level.emplace(key, std::move(node));
                changed.push_back(key);
                if (key.lod < kMaxNodeLod)
                    parentsByLod[key.lod + 1][parentKey(key)] |= 1u << octant(key.x, key.y, key.z);
            };
            for (const auto& [key, leaf] : leaves) {
                if (leaf.corrupt || (leaf.updates.empty() && leaf.fill.empty())) continue;
                const auto* prior = leaf.previous;
                auto node = leaf.updates.empty() && prior
                    ? *prior : ingestSections(key, leaf.updates, revision, prior);
                if (!leaf.fill.empty()) node = ingestSections(key, leaf.fill, revision, &node, true);
                if (!prior || !sameContent(*prior, node)) save(key, prior, std::move(node), previousLevel);
            }
            leaves.clear();

            const auto deferred = impl_->deferredCoarse.find(dimension);
            if (!deferCoarse && deferred != impl_->deferredCoarse.end())
                for (const auto& [key, mask] : deferred->second.pending) parentsByLod[key.lod][key] |= mask;
            const unsigned maxLod = deferCoarse ? 1 : kMaxNodeLod;
            for (unsigned lod = 1; lod <= maxLod; ++lod) {
                const auto& parents = parentsByLod[lod];
                auto it = parents.begin();
                while (it != parents.end()) {
                    std::vector<Impl::Parent> batch;
                    batch.reserve(std::min(coarseBatchSize, parents.size()));
                    for (; it != parents.end() && batch.size() < coarseBatchSize; ++it) batch.push_back(*it);
                    impl_->prepareParents(batch, previousLevel, version, false,
                        [&](NodeKey key, const VoxelNode* prior, VoxelNode node) {
                            save(key, prior, std::move(node), currentLevel);
                        });
                }
                previousLevel.clear();
                previousLevel.swap(currentLevel);
            }

            std::vector<std::array<int, 2>> writtenColumns;
            for (const auto col : generatedColumns) {
                if (corruptColumns.contains(col)) continue;
                records.push_back({keyBytes({world, dim, 0, col[0], 0, col[1]}), {}, impl_->columns});
                writtenColumns.push_back(col);
            }
            std::vector<lod::TileKey> writtenSurveyed;
            for (const auto& tile : surveyed) {
                if (tile.worldHash != world || tile.dimension != dim || tile.lod != 0) continue;
                bool corrupt = false;
                for (int oct = 0; oct < 4; ++oct)
                    corrupt |= corruptColumns.contains({tile.tileX * 2 + (oct & 1), tile.tileZ * 2 + (oct >> 1)});
                if (!corrupt) {
                    records.push_back({keyBytes({world, dim, kSurveyMarkerLod, tile.tileX, 0, tile.tileZ}), {}, impl_->columns});
                    writtenSurveyed.push_back(tile);
                }
            }

            DirtyParents pending;
            if (deferCoarse)
                for (unsigned lod = 2; lod <= kMaxNodeLod; ++lod) pending.merge(parentsByLod[lod]);
            auto* receiving = pending.empty() ? nullptr : &impl_->deferredCoarse.try_emplace(dimension).first->second.pending;
            auto* revisions = liveThisBatch.empty() ? nullptr : &impl_->liveSectionSeq.try_emplace(dimension).first->second;
            if (revisions) revisions->prepare(liveThisBatch.size());
            sortWrites(records);
            impl_->commit(records, *version, writtenColumns.empty());

            if (!writtenColumns.empty()) {
                const auto epoch = impl_->generatedEpoch.load(std::memory_order_acquire);
                for (const auto& col : writtenColumns)
                    impl_->generatedCache.publish({world, dim, 0, col[0], 0, col[1]}, epoch);
                impl_->generatedVersion.store(impl_->summaryTxn, std::memory_order_release);
            }
            if (revisions) for (const auto& [key, seq] : liveThisBatch) revisions->publish(key, seq);
            if (committedSurveyed) committedSurveyed->swap(writtenSurveyed);
            if (receiving) {
                receiving->merge(pending);
                for (const auto& [key, mask] : pending) receiving->find(key)->second |= mask;
            }
            if (!deferCoarse) impl_->deferredCoarse.erase(dimension);
            if (auto it = impl_->summaries.find(dimension); it != impl_->summaries.end()) {
                it->second.nodes += added.nodes;
                it->second.leaves += added.leaves;
            }
            impl_->decoded->forget(changed);
            if (boundaries) boundaries->swap(masks);
            return changed;
        } catch (const SnapshotChanged&) {
            // Keep all caller-visible state unchanged until the prepared snapshot commits.
        }
    }
}
} // namespace horizon::lod_storage
