#include "horizon/lod_storage/node_store.hpp"
#include "offline_io/binary.hpp"
#include "dimension_cursor.hpp"
#include "lmdb_sync.hpp"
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
using Txn = std::unique_ptr<MDB_txn, decltype(&mdb_txn_abort)>;
Txn begin(MDB_env* env, unsigned flags) {
    MDB_txn* txn{};
    check(mdb_txn_begin(env, nullptr, flags, &txn));
    return {txn, mdb_txn_abort};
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
    Buffer raw;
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
    for (auto word : n.words)
        appendLe(raw, word);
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
    Buffer raw(static_cast<std::size_t>(size));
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
    for (auto& word : n.words)
        word = c.le<std::uint64_t>();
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
// 自动增量写入不得重写坏记录，也不能用缺省内容覆盖原有字节。
std::optional<VoxelNode> readForIngest(MDB_txn* txn, MDB_dbi db, NodeKey key, bool& corrupt) {
    corrupt = false;
    try {
        return readChecked(txn, db, key);
    } catch (const CorruptNode&) {
        corrupt = true;
        return {};
    }
}
bool exists(MDB_txn* txn, MDB_dbi db, NodeKey key) {
    return lookup(txn, db, key).has_value();
}
void put(MDB_txn* txn, MDB_dbi db, NodeKey key, const Buffer& data) {
    const auto encoded = keyBytes(key);
    auto k = val(encoded), v = val(data);
    check(mdb_put(txn, db, &k, &v, 0));
}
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
    std::unordered_map<NodeKey, std::uint64_t, NodeKeyHash> liveSectionSeq; // guarded by writer
    std::atomic_uint64_t pointReads{}, compressedReadBytes{}, batchReads{}, batchLookups{};
    std::shared_ptr<std::atomic_uint64_t> batchDecodes = std::make_shared<std::atomic_uint64_t>(0);
    detail::LmdbMappingLock mapping;
    std::mutex writer;
    std::shared_ptr<DecodedCache> decoded = std::make_shared<DecodedCache>();
    std::optional<detail::DeferredSync> sync;
    std::filesystem::path dataFile;
    std::uint64_t summaryTxn{};
    std::map<std::pair<std::uint64_t, int>, DimensionSummary> summaries; // guarded by writer
    std::map<std::pair<std::uint64_t, int>, std::unordered_map<NodeKey, unsigned, NodeKeyHash>> deferredCoarse; // guarded by writer
    mutable std::shared_mutex generatedMutex;
    mutable std::unordered_set<NodeKey, NodeKeyHash> generatedCache; // O(1) cache of known-generated columns
    std::atomic<std::uint64_t> generatedEpoch{0};
    void observeTransaction(std::uint64_t revision) {
        // An external importer may have committed since our last local transaction.
        if (revision != summaryTxn) summaries.clear();
        summaryTxn = revision;
    }
    template<class Operation>
    auto write(Operation operation, std::size_t approxBytes = 64u << 10) {
        for (;;) {
            try {
                auto lock = mapping.sharedLock();
                auto t = begin(env.get(), 0);
                const auto revision = mdb_txn_id(t.get());
                observeTransaction(revision - 1);
                auto result = operation(t.get());
                check(mdb_txn_commit(t.release()));
                sync->dirty(approxBytes);
                summaryTxn = revision;
                return result;
            } catch (const DbError& e) {
                if (e.code != MDB_MAP_FULL) throw;
                auto lock = mapping.exclusiveRemapLock();
                MDB_envinfo info{};
                check(mdb_env_info(env.get(), &info));
                check(mdb_env_set_mapsize(env.get(),
                    info.me_mapsize + std::min<std::size_t>(info.me_mapsize, 512u << 20)));
            }
        }
    }
    explicit Impl(std::filesystem::path file) {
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
        if (!file.parent_path().empty())
            std::filesystem::create_directories(file.parent_path());
        MDB_env* handle{};
        check(mdb_env_create(&handle));
        env.reset(handle);
        check(mdb_env_set_maxdbs(handle, 2));
        const auto used = std::filesystem::exists(file) ? std::filesystem::file_size(file) : 0;
        const std::size_t headroom = used >= (64u << 20) ? (128u << 20) : (64u << 20);
        check(mdb_env_set_mapsize(handle, used + headroom));
        dataFile = file;
        const auto path = file.u8string();
        check(mdb_env_open(handle, reinterpret_cast<const char*>(path.c_str()), MDB_NOSUBDIR | MDB_NOTLS | MDB_NOSYNC | MDB_NOMETASYNC, 0664));
        auto t = begin(handle, 0);
        check(mdb_dbi_open(t.get(), "nodes", MDB_CREATE, &nodes));
        check(mdb_dbi_open(t.get(), "generated", MDB_CREATE, &columns));
        check(mdb_txn_commit(t.release()));
        detail::SyncPolicy policy{};
        policy.idleDelay = std::chrono::milliseconds(5000);
        policy.maxDirtyAge = std::chrono::milliseconds(45000);
        policy.maxDirtyBytes = 32u << 20;
        sync.emplace(handle, mapping, policy);
    }
};
NodeStore::NodeStore(const std::filesystem::path& file) : impl_(std::make_unique<Impl>(file)) {
}
NodeStore::~NodeStore() = default;
void NodeStore::flush() { impl_->sync->flush(); }
std::optional<NodeKey> NodeStore::firstLeaf(int dimension,std::optional<std::uint64_t> world) const {
    auto lock = impl_->mapping.sharedLock();
    auto t=begin(impl_->env.get(),MDB_RDONLY);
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
    if (file == ":memory:")
        return std::make_shared<NodeStore>(file);
    // LMDB requires all users of a file in this process to share its environment.
    static std::mutex mutex;
    static std::map<std::filesystem::path, std::weak_ptr<NodeStore>> handles;
    const auto path = std::filesystem::weakly_canonical(std::filesystem::absolute(file));
    std::lock_guard lock(mutex);
    std::erase_if(handles, [](const auto& entry) { return entry.second.expired(); });
    if (auto existing = handles[path].lock())
        return existing;
    auto db = std::make_shared<NodeStore>(path);
    handles[path] = db;
    return db;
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
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    return readIdentity(t.get(), impl_->columns, world);
}
std::uint64_t NodeStore::identify(const CacheIdentity& identity, std::uint64_t world) {
    std::lock_guard writer(impl_->writer);
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), 0);
    (void)readIdentity(t.get(), impl_->columns, world);
    Buffer raw;
    appendLe(raw, world);
    appendLe(raw, identity.seed);
    appendLe(raw, identity.generator);
    putPalette(raw, {identity.label, identity.location});
    auto key = val(identityKey), data = val(raw);
    check(mdb_put(t.get(), impl_->columns, &key, &data, 0));
    check(mdb_txn_commit(t.release()));
    impl_->sync->dirty(raw.size());
    return world;
}
void NodeStore::backupTo(const std::filesystem::path& file) const {
    auto lock = impl_->mapping.sharedLock();
    const auto name = file.u8string();
    check(mdb_env_copy2(impl_->env.get(), reinterpret_cast<const char*>(name.c_str()), MDB_CP_COMPACT));
}
std::optional<VoxelNode> NodeStore::get(NodeKey key) const {
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    impl_->pointReads.fetch_add(1, std::memory_order_relaxed);
    try {
        return read(t.get(), impl_->nodes, key, &impl_->compressedReadBytes);
    } catch (const CorruptNode&) {
        return {};
    }
}
NodeStore::ReadBatch NodeStore::readBatch(std::span<const NodeKey> keys) const {
    ReadBatch batch;
    if (keys.empty())
        return batch;
    batch.cache_ = impl_->decoded;
    batch.decodes_ = impl_->batchDecodes;
    batch.entries_.reserve(keys.size());
    for (auto key : keys)
        batch.entries_.try_emplace(key);

    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    std::uint64_t bytes = 0;
    for (auto& [key, entry] : batch.entries_) {
        const auto value = lookup(t.get(), impl_->nodes, key);
        if (!value)
            continue;
        bytes += value->mv_size;
        if (const auto stamp = headerStamp({static_cast<const std::uint8_t*>(value->mv_data), value->mv_size})) {
            entry.stamp = stamp;
            if (auto cached = impl_->decoded->find(key, *stamp)) {
                entry.node = std::move(cached);
                continue;
            }
        }
        entry.compressed.emplace(value->mv_size);
        if (value->mv_size)
            std::memcpy(entry.compressed->data(), value->mv_data, value->mv_size);
    }
    impl_->batchReads.fetch_add(1, std::memory_order_relaxed);
    impl_->batchLookups.fetch_add(batch.entries_.size(), std::memory_order_relaxed);
    impl_->compressedReadBytes.fetch_add(bytes, std::memory_order_relaxed);
    return batch;
}
std::vector<std::optional<std::uint64_t>> NodeStore::readStamps(std::span<const NodeKey> keys) const {
    std::vector<std::optional<std::uint64_t>> stamps(keys.size());
    if (keys.empty()) return stamps;
    auto lock = impl_->mapping.sharedLock();
    auto txn = begin(impl_->env.get(), MDB_RDONLY);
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
    const auto it = entries_.find(key);
    if (it == entries_.end() || (!it->second.compressed && !it->second.node))
        return {};
    const auto& entry = it->second;
    if (!entry.stamp) {
        const auto& bytes = *entry.compressed;
        // HBN1 has no stamp in front of its compressed frame.
        entry.stamp = fnv1a64(bytes.data(), bytes.size());
    }
    return entry.stamp;
}
const VoxelNode* NodeStore::ReadBatch::decode(NodeKey key) {
    const auto it = entries_.find(key);
    if (it == entries_.end() || (!it->second.compressed && !it->second.node) || it->second.corrupt)
        return nullptr;
    auto& entry = it->second;
    if (!entry.node) {
        const auto version = *stamp(key);
        entry.node = cache_->find(key,version);
        if (!entry.node) {
            const auto stripe = (unsigned(key.x)*17u + unsigned(key.y)*7u + unsigned(key.z) + key.lod) % cache_->fills.size();
            std::lock_guard fill(cache_->fills[stripe]);
            if ((entry.node = cache_->find(key,version))) return entry.node.get();
            try {
                entry.node = std::make_shared<VoxelNode>(decodeChecked(key, val(*entry.compressed)));
            } catch (const CorruptNode&) {
                entry.corrupt = true;
                return nullptr;
            }
            cache_->insert({key,version,entry.node});
            decodes_->fetch_add(1,std::memory_order_relaxed);
        }
    }
    return &*entry.node;
}
NodeStore::ReadStats NodeStore::readStats() const noexcept {
    return {impl_->pointReads.load(std::memory_order_relaxed),
            impl_->compressedReadBytes.load(std::memory_order_relaxed),
            impl_->batchReads.load(std::memory_order_relaxed),
            impl_->batchLookups.load(std::memory_order_relaxed),
            impl_->batchDecodes->load(std::memory_order_relaxed)};
}
bool NodeStore::contains(NodeKey key) const {
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    return exists(t.get(), impl_->nodes, key);
}
std::vector<NodeKey> NodeStore::existingKeys(std::span<const NodeKey> keys) const {
    std::vector<NodeKey> out;
    if (keys.empty()) return out;
    out.reserve(keys.size());
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    for (const auto key : keys) {
        if (exists(t.get(), impl_->nodes, key)) out.push_back(key);
    }
    return out;
}
bool NodeStore::generated(std::uint64_t world, int dim, int x, int z) const {
    const NodeKey colKey{world, dim, 0, x, 0, z};
    {
        std::shared_lock cacheLock(impl_->generatedMutex);
        if (impl_->generatedCache.contains(colKey)) return true;
    }
    const auto epoch = impl_->generatedEpoch.load(std::memory_order_acquire);
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    if (!exists(t.get(), impl_->columns, colKey)) return false;
    std::unique_lock cacheLock(impl_->generatedMutex);
    if (impl_->generatedEpoch.load(std::memory_order_acquire) == epoch && impl_->generatedCache.size() < 262144)
        impl_->generatedCache.insert(colKey);
    return true;
}
std::uint64_t NodeStore::count() const {
    auto lock = impl_->mapping.sharedLock();
    auto t = begin(impl_->env.get(), MDB_RDONLY);
    MDB_stat stat{};
    check(mdb_stat(t.get(), impl_->nodes, &stat));
    return stat.ms_entries;
}
NodeStore::DimensionSummary NodeStore::summary(std::uint64_t world, int dim) const {
    std::lock_guard writer(impl_->writer);
    auto lock = impl_->mapping.sharedLock();
    auto txn = begin(impl_->env.get(), MDB_RDONLY);
    impl_->observeTransaction(mdb_txn_id(txn.get()));
    auto it = impl_->summaries.find({world, dim});
    if (it == impl_->summaries.end()) {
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
    auto counts = impl_->write([&](MDB_txn* txn) {
        DimensionSummary result;
        std::set<NodeKey> parents;
        detail::visitDimension(txn, impl_->nodes, world, dim, 0, [&](NodeKey key) {
            if (key.lod) return true; // remove orphaned coarse branches too
            ++result.leaves;
            parents.insert(parentKey(key));
            return false;
        }, check);
        result.nodes = result.leaves;
        while (!parents.empty()) {
            std::set<NodeKey> next;
            for (const auto key : parents) {
                std::array<std::optional<VoxelNode>, 8> owned;
                std::array<const VoxelNode*, 8> children{};
                for (int i = 0; i < 8; ++i) {
                    owned[i] = read(txn, impl_->nodes, {world, dim, static_cast<std::uint8_t>(key.lod - 1),
                        key.x * 2 + (i & 1), key.y * 2 + ((i >> 1) & 1), key.z * 2 + (i >> 2)});
                    if (owned[i]) children[i] = &*owned[i];
                }
                put(txn, impl_->nodes, key, encode(downsample(key, children, mdb_txn_id(txn))));
                ++result.nodes;
                if (key.lod < kMaxNodeLod) next.insert(parentKey(key));
            }
            parents.swap(next);
        }
        return result;
    });
    impl_->decoded->forgetDimension(world,dim);
    impl_->deferredCoarse.erase({world, dim});
    impl_->summaries[{world, dim}] = counts;
}

void NodeStore::clearDimension(std::uint64_t world, int dim) {
    std::lock_guard writer(impl_->writer);
    impl_->write([&](MDB_txn* txn) {
        for (auto db : {impl_->nodes, impl_->columns})
            detail::visitDimension(txn, db, world, dim, 0, [](NodeKey) { return true; }, check);
        return 0;
    });
    impl_->decoded->forgetDimension(world,dim);
    impl_->deferredCoarse.erase({world, dim});
    std::erase_if(impl_->liveSectionSeq, [=](const auto& entry) {
        return entry.first.worldHash == world && entry.first.dimension == dim;
    });
    {
        std::unique_lock cacheLock(impl_->generatedMutex);
        impl_->generatedEpoch.fetch_add(1, std::memory_order_acq_rel);
        std::erase_if(impl_->generatedCache, [&](const NodeKey& k) {
            return k.worldHash == world && k.dimension == dim;
        });
    }
    impl_->summaries[{world, dim}] = {};
}
std::size_t NodeStore::deferredCoarseCount(std::uint64_t world, int dim) const {
    std::lock_guard writer(impl_->writer);
    const auto it = impl_->deferredCoarse.find({world, dim});
    return it == impl_->deferredCoarse.end() ? 0 : it->second.size();
}

std::vector<lod::TileKey> NodeStore::surveyedTiles(std::uint64_t world, int dim) const {
    auto lock = impl_->mapping.sharedLock();
    auto txn = begin(impl_->env.get(), MDB_RDONLY);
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
    impl_->write([&](MDB_txn* txn) {
        for (const auto& tile : tiles) {
            if (tile.worldHash != world || tile.dimension != dim || tile.lod != 0) continue;
            const auto encoded = keyBytes({world, dim, kSurveyMarkerLod, tile.tileX, 0, tile.tileZ});
            auto key = val(encoded);
            const int rc = mdb_del(txn, impl_->columns, &key, nullptr);
            if (rc != MDB_NOTFOUND) check(rc);
        }
        return 0;
    });
}

std::vector<NodeKey> NodeStore::flushDeferredCoarse(std::uint64_t world, int dim, BoundaryMasks* boundaries) {
    std::lock_guard writer(impl_->writer);
    const auto defIt = impl_->deferredCoarse.find({world, dim});
    if (defIt == impl_->deferredCoarse.end() || defIt->second.empty()) {
        if (boundaries) boundaries->clear();
        return {};
    }
    const auto& initialParents = defIt->second;
    BoundaryMasks masks;
    DimensionSummary added;
    auto result = impl_->write([&](MDB_txn* txn) {
        const auto revision = mdb_txn_id(txn);
        added = {};
        masks.clear();
        std::array<std::unordered_map<NodeKey, unsigned, NodeKeyHash>, kMaxNodeLod + 1> parentsByLod;
        for (const auto& [pKey, mask] : initialParents) {
            if (pKey.lod >= 1U && pKey.lod <= kMaxNodeLod) parentsByLod[pKey.lod][pKey] |= mask;
        }
        std::unordered_map<NodeKey, VoxelNode, NodeKeyHash> prevBuilt, currBuilt;
        std::vector<NodeKey> changed;
        for (std::uint8_t lod = 1U; lod <= kMaxNodeLod; ++lod) {
            for (const auto& [key, dirty] : parentsByLod[lod]) {
                bool corrupt{};
                auto prior = readForIngest(txn, impl_->nodes, key, corrupt);
                if (corrupt) continue;
                std::array<std::optional<VoxelNode>, 8> owned;
                std::array<const VoxelNode*, 8> children{};
                for (int i = 0; i < 8; ++i) {
                    if (prior && !(dirty & (1u << i))) continue;
                    const NodeKey child{world,
                                        dim,
                                        static_cast<std::uint8_t>(key.lod - 1),
                                        key.x * 2 + (i & 1),
                                        key.y * 2 + ((i >> 1) & 1),
                                        key.z * 2 + (i >> 2)};
                    if (auto it = prevBuilt.find(child); it != prevBuilt.end()) {
                        children[i] = &it->second;
                        continue;
                    }
                    bool childCorrupt{};
                    owned[i] = readForIngest(txn, impl_->nodes, child, childCorrupt);
                    if (owned[i]) children[i] = &*owned[i];
                }
                auto parent = downsample(key, children, revision, prior ? &*prior : nullptr);
                if (prior && sameContent(*prior, parent)) continue;
                if (!prior) ++added.nodes;
                put(txn, impl_->nodes, key, encode(parent));
                if (boundaries) masks.emplace(key, changedBoundary(prior ? &*prior : nullptr, parent));
                currBuilt.emplace(key, std::move(parent));
                changed.push_back(key);
                if (key.lod < kMaxNodeLod) {
                    const auto nextParent = parentKey(key);
                    parentsByLod[nextParent.lod][nextParent] |= 1u << octant(key.x, key.y, key.z);
                }
            }
            prevBuilt.clear();
            prevBuilt.swap(currBuilt);
        }
        return changed;
    });
    impl_->deferredCoarse.erase(defIt);
    if (auto it = impl_->summaries.find({world, dim}); it != impl_->summaries.end()) {
        it->second.nodes += added.nodes;
    }
    impl_->decoded->forget(result);
    if (boundaries) boundaries->swap(masks);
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
    DimensionSummary added;
    std::vector<std::array<int, 2>> writtenColumns;
    std::unordered_map<NodeKey, unsigned, NodeKeyHash> deferredThisBatch;
    std::unordered_map<NodeKey, std::uint64_t, NodeKeyHash> liveThisBatch;
    std::vector<lod::TileKey> writtenSurveyed;
    if (!fromDisk && !sections.empty())
        impl_->liveSectionSeq.reserve(impl_->liveSectionSeq.size() + sections.size());
    auto result = impl_->write([&](MDB_txn* txn) {
        const auto revision = mdb_txn_id(txn);
        struct LeafInput {
            std::vector<const lod::SubChunkSnapshot*> updates, fill;
            std::optional<VoxelNode> previous;
            bool corrupt{};
        };
        std::unordered_map<NodeKey, LeafInput, NodeKeyHash> leaves;
        std::set<std::array<int, 2>> corruptColumns;
        liveThisBatch.clear();
        for (std::size_t i = 0; i < sections.size(); ++i) {
            const auto* s = sections[i];
            if (!s || s->isPlaceholder)
                continue;
            const auto key = leafKey(world, dim, *s);
            auto [leaf, inserted] = leaves.try_emplace(key);
            auto& input = leaf->second;
            if (inserted) input.previous = readForIngest(txn, impl_->nodes, key, input.corrupt);
            if (input.corrupt) {
                corruptColumns.insert({s->chunkX, s->chunkZ});
                continue;
            }
            const NodeKey stamp{world, dim, 1, s->chunkX, s->sectionY, s->chunkZ};
            const auto seq = sourceRevisions.empty() ? revision : sourceRevisions[i];
            const auto staged = liveThisBatch.find(stamp);
            const auto live = impl_->liveSectionSeq.find(stamp);
            const auto* prior = staged != liveThisBatch.end() ? &staged->second :
                                live != impl_->liveSectionSeq.end() ? &live->second : nullptr;
            if (prior && (fromDisk || *prior > seq)) {
                if (fromDisk) input.fill.push_back(s);
                continue;
            }
            if (!fromDisk) liveThisBatch.insert_or_assign(stamp, seq);
            input.updates.push_back(s);
        }
        added = {};
        masks.clear();
        deferredThisBatch.clear();
        std::array<std::unordered_map<NodeKey, unsigned, NodeKeyHash>, kMaxNodeLod + 1> parentsByLod;
        std::unordered_map<NodeKey, VoxelNode, NodeKeyHash> prevBuilt, currBuilt;
        std::unordered_set<NodeKey, NodeKeyHash> checkedAncestors;
        std::vector<NodeKey> changed;
        for (const auto& [key, batch] : leaves) {
            if (batch.corrupt || (batch.updates.empty() && batch.fill.empty())) continue;
            const auto& old = batch.previous;
            auto node = batch.updates.empty() && old
                            ? *old
                            : ingestSections(key, batch.updates, revision, old ? &*old : nullptr);
            if (!batch.fill.empty())
                node = ingestSections(key, batch.fill, revision, &node, true);
            // 存档内容没变化也可能缺中间页；沿本批涉及的分支补建缺键，不重写健康页。
            if (fromDisk) {
                for (auto child = key; child.lod < kMaxNodeLod;) {
                    const auto parent = parentKey(child);
                    if (!checkedAncestors.insert(parent).second) break;
                    if (!exists(txn, impl_->nodes, parent))
                        parentsByLod[parent.lod][parent] |= 1u << octant(child.x, child.y, child.z);
                    child = parent;
                }
            }
            if (old && sameContent(*old, node))
                continue;
            if (!old) { ++added.nodes; ++added.leaves; }
            put(txn, impl_->nodes, key, encode(node));
            if (boundaries) masks.emplace(key,changedBoundary(old ? &*old : nullptr,node));
            prevBuilt.emplace(key,std::move(node));
            changed.push_back(key);
            const auto pKey = parentKey(key);
            parentsByLod[pKey.lod][pKey] |= 1u << octant(key.x, key.y, key.z);
        }
        leaves.clear();
        if (!deferCoarse) {
            if (const auto defIt = impl_->deferredCoarse.find({world, dim}); defIt != impl_->deferredCoarse.end()) {
                for (const auto& [pKey, mask] : defIt->second) {
                    parentsByLod[pKey.lod][pKey] |= mask;
                }
            }
        }
        const std::uint8_t maxLodThisTxn = deferCoarse ? 1U : kMaxNodeLod;
        for (std::uint8_t lod = 1U; lod <= maxLodThisTxn; ++lod) {
            for (const auto& [key, dirty] : parentsByLod[lod]) {
                bool corrupt{};
                auto prior = readForIngest(txn, impl_->nodes, key, corrupt);
                if (corrupt) continue;
                std::array<std::optional<VoxelNode>, 8> owned;
                std::array<const VoxelNode*, 8> children{};
                for (int i = 0; i < 8; ++i) {
                    if (prior && !(dirty & (1u << i))) continue;
                    const NodeKey child{world,
                                        dim,
                                        static_cast<std::uint8_t>(key.lod - 1),
                                        key.x * 2 + (i & 1),
                                        key.y * 2 + ((i >> 1) & 1),
                                        key.z * 2 + (i >> 2)};
                    if (auto it = prevBuilt.find(child); it != prevBuilt.end()) {
                        children[i] = &it->second;
                        continue;
                    }
                    bool childCorrupt{};
                    owned[i] = readForIngest(txn, impl_->nodes, child, childCorrupt);
                    if (owned[i])
                        children[i] = &*owned[i];
                }
                auto parent = downsample(key, children, revision, prior ? &*prior : nullptr);
                if (prior && sameContent(*prior, parent)) continue;
                if (!prior) ++added.nodes;
                put(txn, impl_->nodes, key, encode(parent));
                if (boundaries) masks.emplace(key,changedBoundary(prior ? &*prior : nullptr,parent));
                currBuilt.emplace(key,std::move(parent));
                changed.push_back(key);
                if (key.lod < kMaxNodeLod) {
                    const auto nextParent = parentKey(key);
                    parentsByLod[nextParent.lod][nextParent] |= 1u << octant(key.x, key.y, key.z);
                }
            }
            prevBuilt.clear();
            prevBuilt.swap(currBuilt);
        }
        if (deferCoarse) {
            for (std::uint8_t lod = 2U; lod <= kMaxNodeLod; ++lod) {
                for (const auto& [pKey, mask] : parentsByLod[lod]) {
                    deferredThisBatch[pKey] |= mask;
                }
            }
        }
        writtenColumns.clear();
        for (auto column : generatedColumns)
            if (!corruptColumns.contains(column)) {
                put(txn, impl_->columns, {world, dim, 0, column[0], 0, column[1]}, {1});
                writtenColumns.push_back(column);
            }
        writtenSurveyed.clear();
        for (const auto& tile : surveyed) {
            if (tile.worldHash != world || tile.dimension != dim || tile.lod != 0) continue;
            bool corrupt = false;
            for (int oct = 0; oct < 4; ++oct)
                corrupt |= corruptColumns.contains({tile.tileX * 2 + (oct & 1), tile.tileZ * 2 + (oct >> 1)});
            if (!corrupt) {
                put(txn, impl_->columns, {world, dim, kSurveyMarkerLod, tile.tileX, 0, tile.tileZ}, {1});
                writtenSurveyed.push_back(tile);
            }
        }
        return changed;
    });
    impl_->liveSectionSeq.merge(liveThisBatch);
    for (const auto& [key, seq] : liveThisBatch) impl_->liveSectionSeq.find(key)->second = seq;
    if (committedSurveyed) committedSurveyed->swap(writtenSurveyed);
    if (deferCoarse) {
        if (!deferredThisBatch.empty()) {
            auto& bucket = impl_->deferredCoarse[{world, dim}];
            for (const auto& [pKey, mask] : deferredThisBatch) bucket[pKey] |= mask;
        }
    } else {
        impl_->deferredCoarse.erase({world, dim});
    }
    if (auto it = impl_->summaries.find({world, dim}); it != impl_->summaries.end()) {
        it->second.nodes += added.nodes;
        it->second.leaves += added.leaves;
    }
    if (!writtenColumns.empty()) {
        std::unique_lock cacheLock(impl_->generatedMutex);
        if (impl_->generatedCache.size() < 262144) {
            for (const auto& col : writtenColumns) {
                impl_->generatedCache.insert({world, dim, 0, col[0], 0, col[1]});
            }
        }
    }
    impl_->decoded->forget(result);
    if (boundaries) boundaries->swap(masks);
    return result;
}
} // namespace horizon::lod_storage
