#include "horizon/lod_storage/mesh_page_cache.hpp"

#include "offline_io/binary.hpp"

#include "dimension_cursor.hpp"
#include "lmdb_sync.hpp"
#include <lmdb.h>
#include "zstd_context.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <utility>

namespace horizon::lod_storage {
namespace {
using namespace lod::v2;
using namespace offline_io;
using Buffer = std::vector<std::uint8_t>;
using Environment = std::unique_ptr<MDB_env, decltype(&mdb_env_close)>;
struct DbError : std::runtime_error {
    int code;
    explicit DbError(int value) : std::runtime_error(mdb_strerror(value)), code(value) {}
};

constexpr std::uint32_t kMagic = 0x364d4248;
constexpr char pageDb[] = "meshes_z1";
constexpr std::size_t kHeaderBytes = 4 + 3 * 8;
constexpr std::size_t kMeshHeaderBytes = 8 + 2 + 4 + 6 + 4 + kChannelCount * 4;
constexpr std::size_t kMaxPageBytes = 16u << 20;
constexpr std::size_t kMaxStyles = 1u << 16;

std::array<std::uint8_t, 25> nodeBytes(const NodeKey& node) {
    static_assert(std::endian::native == std::endian::little);
    std::array<std::uint8_t, 25> out;
    std::memcpy(out.data(), &node.worldHash, 8);
    std::memcpy(out.data() + 8, &node.dimension, 4);
    out[12] = node.lod;
    const std::array biased{static_cast<std::uint32_t>(node.x) ^ 0x80000000u,
                            static_cast<std::uint32_t>(node.y) ^ 0x80000000u,
                            static_cast<std::uint32_t>(node.z) ^ 0x80000000u};
    // Interleave eight bits at a time. X occupies the most significant bit of
    // each XYZ group, and the 12 output bytes are stored most-significant first.
    static constexpr auto spread = [] {
        std::array<std::uint32_t, 256> table{};
        for (unsigned value = 0; value < table.size(); ++value)
            for (unsigned bit = 0; bit < 8; ++bit) table[value] |= ((value >> bit) & 1u) << (3 * bit);
        return table;
    }();
    for (unsigned group = 0; group < 4; ++group) {
        const auto shift = (3 - group) * 8;
        const auto morton = (spread[(biased[0] >> shift) & 255] << 2) |
                            (spread[(biased[1] >> shift) & 255] << 1) |
                             spread[(biased[2] >> shift) & 255];
        out[13 + 3 * group] = static_cast<std::uint8_t>(morton >> 16);
        out[14 + 3 * group] = static_cast<std::uint8_t>(morton >> 8);
        out[15 + 3 * group] = static_cast<std::uint8_t>(morton);
    }
    return out;
}

MDB_val valueOf(std::span<const std::uint8_t> bytes) {
    return {bytes.size(), const_cast<std::uint8_t*>(bytes.data())};
}

void check(int result) {
    if (result != MDB_SUCCESS)
        throw DbError(result);
}

Buffer& codecBuffer(std::size_t size, Buffer& large) {
    thread_local Buffer scratch;
    auto& raw = size <= (2u << 20) ? scratch : large;
    raw.clear();
    raw.reserve(size);
    return raw;
}

bool validQuad(CompactQuad quad, std::size_t styles) {
    return ((quad.lo >> 25U) & 7U) < 6 && ((quad.hi >> 4U) & 0xffffU) < styles;
}

bool validBounds(const NodeQuadMesh& mesh, std::size_t quads) {
    if (((mesh.knownEmpty || mesh.airWithUnknown) && quads) || (mesh.knownEmpty && mesh.airWithUnknown))
        return false;
    for (std::size_t i = 0; i < mesh.minCell.size(); ++i) {
        if (mesh.minCell[i] < -16 || mesh.minCell[i] > int(kNodeSize) || mesh.maxCell[i] < 0 || mesh.maxCell[i] > int(kNodeSize)+16 ||
            (quads && mesh.minCell[i] >= mesh.maxCell[i]))
            return false;
    }
    return true;
}

void putStyle(Buffer& raw, const GpuQuadStyle& style) {
    for (auto texture : style.faceTextures)
        appendLe(raw, texture);
    appendLe(raw, style.channelAndFlags);
    appendLe(raw, style.boxMinMax);
    for (auto component : style.topColor)
        appendLe(raw, std::bit_cast<std::uint32_t>(component));
    for (auto component : style.sideColor)
        appendLe(raw, std::bit_cast<std::uint32_t>(component));
    appendLe(raw, style.textureTintRgb);
    appendLe(raw, style.blockKey);
}

GpuQuadStyle getStyle(Cursor& c) {
    GpuQuadStyle style;
    for (auto& texture : style.faceTextures)
        texture = c.le<std::uint32_t>();
    style.channelAndFlags = c.le<std::uint32_t>();
    style.boxMinMax = c.le<std::uint32_t>();
    for (auto& component : style.topColor)
        component = std::bit_cast<float>(c.le<std::uint32_t>());
    for (auto& component : style.sideColor)
        component = std::bit_cast<float>(c.le<std::uint32_t>());
    style.textureTintRgb = c.le<std::uint32_t>();
    style.blockKey = c.le<std::uint32_t>();
    return style;
}

bool validStyle(const GpuQuadStyle& style) {
    const auto finite = [](float component) { return std::isfinite(component); };
    return std::all_of(style.topColor.begin(), style.topColor.end(), finite) &&
           std::all_of(style.sideColor.begin(), style.sideColor.end(), finite);
}

constexpr std::size_t maxWaterSources = 8 + 64 + 512;
constexpr std::size_t sourceBytes = 1 + 3 * 4 + 8;

bool validWaterSource(NodeKey source, NodeKey parent) {
    if (source.lod >= parent.lod || parent.lod - source.lod > 3) return false;
    while (source.lod < parent.lod) source = parentKey(source);
    return source == parent;
}

Buffer encode(const MeshPageKey& key, const NodeQuadMesh& mesh, std::span<const GpuQuadStyle> styles,
              std::span<const MeshSource> sources) {
    if (mesh.key != key.node || key.node.lod > kV2MaxLod || styles.size() > kMaxStyles || sources.size() > maxWaterSources)
        return {};
    auto bytes = kMeshHeaderBytes + sources.size() * sourceBytes + styles.size() * sizeof(GpuQuadStyle);
    for (const auto& channel : mesh.channels) {
        if (channel.size() > (kMaxPageBytes - bytes) / sizeof(CompactQuad))
            return {};
        bytes += channel.size() * sizeof(CompactQuad);
    }
    if (!validBounds(mesh, mesh.totalQuads()))
        return {};

    Buffer large;
    auto& raw = codecBuffer(bytes, large);
    appendLe(raw, mesh.revision);
    appendLe(raw, mesh.childMask);
    appendLe(raw, static_cast<std::uint8_t>((mesh.knownEmpty ? 1u : 0u) | (mesh.airWithUnknown ? 2u : 0u) |
        (mesh.hasUnobservedBoundary ? 4u : 0u)));
    appendLe(raw, mesh.faceOctants);
    appendLe(raw, mesh.uncertainOctants);
    appendLe(raw, static_cast<std::uint16_t>(sources.size()));
    for (const auto& [node, stamp] : sources) {
        if (!validWaterSource(node, key.node)) return {};
        appendLe(raw, node.lod);
        appendLe(raw, node.x);
        appendLe(raw, node.y);
        appendLe(raw, node.z);
        appendLe(raw, stamp);
    }
    raw.insert(raw.end(), mesh.minCell.begin(), mesh.minCell.end());
    raw.insert(raw.end(), mesh.maxCell.begin(), mesh.maxCell.end());
    appendLe(raw, static_cast<std::uint32_t>(styles.size()));
    for (const auto& channel : mesh.channels)
        appendLe(raw, static_cast<std::uint32_t>(channel.size()));
    for (const auto& style : styles) {
        if (!validStyle(style))
            return {};
        putStyle(raw, style);
    }
    static_assert(sizeof(CompactQuad) == 8 && std::is_trivially_copyable_v<CompactQuad>);
    for (const auto& channel : mesh.channels) {
        if (!std::ranges::all_of(channel, [&](CompactQuad q) { return validQuad(q, styles.size()); }))
            return {};
        if (channel.empty()) continue;
        const auto offset = raw.size();
        const auto count = channel.size() * sizeof(CompactQuad);
        raw.resize(offset + count);
        std::memcpy(raw.data() + offset, channel.data(), count);
    }

    Buffer out;
    appendLe(out, kMagic);
    appendLe(out, key.contentRevision);
    appendLe(out, key.haloRevision);
    appendLe(out, key.fingerprint);
    out.resize(kHeaderBytes + ZSTD_compressBound(raw.size()));
    auto* ctx = detail::compressor();
    if (!ctx || ZSTD_isError(ZSTD_CCtx_setParameter(ctx, ZSTD_c_compressionLevel, 1)) ||
        ZSTD_isError(ZSTD_CCtx_setParameter(ctx, ZSTD_c_checksumFlag, 1)))
        return {};
    const auto len = ZSTD_compress2(ctx, out.data() + kHeaderBytes, out.size() - kHeaderBytes,
                                   raw.data(), raw.size());
    if (ZSTD_isError(len))
        return {};
    out.resize(kHeaderBytes + len);
    return out;
}

std::optional<MeshPage> decode(const MeshPageKey& key, Bytes bytes) {
    if (bytes.size() < kHeaderBytes || bytes.size() > kHeaderBytes + ZSTD_compressBound(kMaxPageBytes))
        return {};
    Cursor header(bytes.first(kHeaderBytes));
    if (header.le<std::uint32_t>() != kMagic || header.le<std::uint64_t>() != key.contentRevision ||
        header.le<std::uint64_t>() != key.haloRevision || header.le<std::uint64_t>() != key.fingerprint)
        return {};
    const auto compressed = bytes.subspan(kHeaderBytes);
    const auto size = ZSTD_getFrameContentSize(compressed.data(), compressed.size());
    if (size < kMeshHeaderBytes || size > kMaxPageBytes ||
        ZSTD_findFrameCompressedSize(compressed.data(), compressed.size()) != compressed.size())
        return {};
    Buffer large;
    auto& raw = codecBuffer(static_cast<std::size_t>(size), large);
    raw.resize(static_cast<std::size_t>(size));
    if (ZSTD_decompressDCtx(detail::decompressor(), raw.data(), raw.size(), compressed.data(), compressed.size()) != raw.size())
        return {};

    Cursor c(raw);
    MeshPage page;
    auto& mesh = page.mesh;
    mesh.key = key.node;
    mesh.revision = c.le<std::uint64_t>();
    mesh.childMask = c.le<std::uint8_t>();
    const auto coverage = c.le<std::uint8_t>();
    if ((coverage & ~7u) || (coverage & 3u) == 3u)
        return {};
    mesh.hasUnobservedBoundary = (coverage & 4u) != 0;
    mesh.knownEmpty = (coverage & 1u) != 0;
    mesh.airWithUnknown = (coverage & 2u) != 0;
    mesh.faceOctants = c.le<std::uint8_t>();
    mesh.uncertainOctants = c.le<std::uint8_t>();
    const auto sourceCount = c.le<std::uint16_t>();
    if (sourceCount > maxWaterSources || sourceCount * sourceBytes > c.remaining()) return {};
    for (unsigned i = 0; i < sourceCount; ++i) {
        auto source = key.node;
        source.lod = c.le<std::uint8_t>();
        source.x = c.le<std::int32_t>();
        source.y = c.le<std::int32_t>();
        source.z = c.le<std::int32_t>();
        if (!validWaterSource(source, key.node)) return {};
        page.waterSources.push_back({source, c.le<std::uint64_t>()});
    }
    for (auto& cell : mesh.minCell)
        cell = c.le<std::int8_t>();
    for (auto& cell : mesh.maxCell)
        cell = c.le<std::int8_t>();
    const auto styleCount = c.le<std::uint32_t>();
    if (styleCount > kMaxStyles)
        return {};
    std::array<std::uint32_t, kChannelCount> counts{};
    std::size_t quads = 0;
    for (auto& count : counts) {
        count = c.le<std::uint32_t>();
        if (count > kMaxPageBytes / sizeof(CompactQuad) - quads)
            return {};
        quads += count;
    }
    if (c.remaining() != styleCount * sizeof(GpuQuadStyle) + quads * sizeof(CompactQuad) ||
        !validBounds(mesh, quads))
        return {};

    page.styles.reserve(styleCount);
    for (std::uint32_t i = 0; i < styleCount; ++i) {
        const auto style = getStyle(c);
        if (!validStyle(style))
            return {};
        page.styles.push_back(style);
    }
    for (std::size_t channel = 0; channel < counts.size(); ++channel) {
        auto& out = mesh.channels[channel];
        out.resize(counts[channel]);
        const auto packed = c.take(out.size() * sizeof(CompactQuad));
        if (!packed.empty()) std::memcpy(out.data(), packed.data(), packed.size());
        if (!std::ranges::all_of(out, [&](CompactQuad q) { return validQuad(q, styleCount); }))
            return {};
    }
    // 方向面桶与簇区间不入盘：由已排序的四边形重建；顺序不对（旧格式）时宁可判定缓存失效。
    if (!lod::v2::rebuildMeshBuckets(mesh, page.styles))
        return {};
    return page;
}
} // namespace

struct MeshPageCache::Impl {
    Environment env{nullptr, mdb_env_close};
    MDB_dbi pages{};
    detail::LmdbMappingLock mapping;
    std::mutex writer;
    std::optional<detail::DeferredSync> sync;

    auto begin(unsigned flags) { return detail::beginMapped(env.get(), mapping, flags, check); }
    template<class Operation>
    void write(Operation operation) {
        std::lock_guard serialized(writer);
        for (;;) {
            try {
                auto txn = begin(0);
                const auto bytes = operation(txn.get());
                check(mdb_txn_commit(txn.release()));
                if (bytes) sync->dirty(bytes);
                return;
            } catch (const DbError& error) {
                if (error.code != MDB_MAP_FULL) throw;
                detail::growMap(env.get(), mapping, check);
            }
        }
    }

    Impl(const std::filesystem::path& directory, std::size_t initialMapBytes) {
        MDB_env* handle{};
        check(mdb_env_create(&handle));
        env.reset(handle);
        check(mdb_env_set_maxdbs(handle, 1));
        check(mdb_env_set_mapsize(handle, std::filesystem::exists(directory / "data.mdb") ? 0 : initialMapBytes));
        const auto path = directory.u8string();
        check(mdb_env_open(handle, reinterpret_cast<const char*>(path.c_str()), MDB_NOTLS | MDB_NOSYNC | MDB_NOMETASYNC, 0664));
        check(mdb_reader_check(handle, nullptr));
        int status;
        {
            auto txn = begin(MDB_RDONLY);
            status = mdb_dbi_open(txn.get(), pageDb, 0, &pages);
            if (status != MDB_NOTFOUND) {
                check(status);
                check(mdb_txn_commit(txn.release()));
            }
        }
        detail::SyncPolicy policy{};
        policy.idleDelay = std::chrono::milliseconds(10000);
        policy.maxDirtyAge = std::chrono::milliseconds(90000);
        policy.maxDirtyBytes = 64u << 20;
        sync.emplace(handle, mapping, policy);
        if (status == MDB_NOTFOUND) write([&](MDB_txn* txn) {
            const auto present = mdb_dbi_open(txn, pageDb, 0, &pages);
            if (present != MDB_NOTFOUND) { check(present); return std::size_t{}; }
            // Older cache formats used the unnamed database. Reclaim its pages so
            // regenerating Morton keys can reuse space from the legacy records.
            MDB_dbi legacy{};
            check(mdb_dbi_open(txn, nullptr, 0, &legacy));
            MDB_stat stat{};
            check(mdb_stat(txn, legacy, &stat));
            if (stat.ms_entries) check(mdb_drop(txn, legacy, 0));
            check(mdb_dbi_open(txn, pageDb, MDB_CREATE, &pages));
            return 64 * (stat.ms_entries + 1);
        });
    }
};

MeshPageCache::MeshPageCache(std::filesystem::path directory, std::size_t initialMapBytes)
    : directory_(std::move(directory)), initialMapBytes_(std::max<std::size_t>(initialMapBytes,64u << 10)) {}

std::atomic<std::uint64_t>& meshCacheCreateEpoch() noexcept {
    static std::atomic<std::uint64_t> epoch{1};
    return epoch;
}

std::shared_ptr<MeshPageCache::Impl> MeshPageCache::open(bool create) const {
    if (hasImpl_.load(std::memory_order_acquire))
        return impl_;
    if (directory_.empty())
        return {};
    if (!create && missingEpoch_.load(std::memory_order_acquire) == meshCacheCreateEpoch().load(std::memory_order_acquire))
        return {};
    std::lock_guard lock(mutex_);
    if (impl_)
        return impl_;
    const auto observedEpoch = meshCacheCreateEpoch().load(std::memory_order_acquire);
    const auto directory = std::filesystem::weakly_canonical(std::filesystem::absolute(directory_));
    const auto data = directory / "data.mdb";
    const bool exists = std::filesystem::exists(data);
    if (!exists && !create) {
        missingEpoch_.store(observedEpoch, std::memory_order_release);
        return {};
    }
    if (exists && std::filesystem::file_size(data) < 8192) {
        if (!create) missingEpoch_.store(observedEpoch, std::memory_order_release);
        return {};
    }

    // 同一进程共享句柄，避免重复打开 LMDB 环境释放文件锁。
    static std::mutex registryMutex;
    static std::map<std::filesystem::path, std::weak_ptr<Impl>> registry;
    std::lock_guard registryLock(registryMutex);
    std::erase_if(registry, [](const auto& entry) { return entry.second.expired(); });
    if (const auto it = registry.find(directory); it != registry.end())
        impl_ = it->second.lock();
    if (!impl_) {
        if (create)
            std::filesystem::create_directories(directory);
        impl_ = std::make_shared<Impl>(directory,initialMapBytes_);
        registry[directory] = impl_;
        if (create) meshCacheCreateEpoch().fetch_add(1, std::memory_order_release);
    }
    hasImpl_.store(true, std::memory_order_release);
    return impl_;
}

void MeshPageCache::flush() const {
    std::shared_ptr<Impl> handle;
    { std::lock_guard lock(mutex_); handle = impl_; }
    if (handle) handle->sync->flush();
}

std::optional<MeshPage> MeshPageCache::get(const MeshPageKey& key) const noexcept {
    try {
        const auto impl = open(false);
        if (!impl || key.node.lod > kV2MaxLod)
            return {};
        const auto node = nodeBytes(key.node);
        auto slot = valueOf(node);
        auto txn = impl->begin(MDB_RDONLY);
        MDB_val record{};
        if (mdb_get(txn.get(), impl->pages, &slot, &record) != MDB_SUCCESS)
            return {};
        return decode(key, {static_cast<const std::uint8_t*>(record.mv_data), record.mv_size});
    } catch (...) {
        return {};
    }
}

void MeshPageCache::invalidateDimension(std::uint64_t world, int dim, bool coarseOnly) {
    const auto impl = open(false);
    if (!impl) return;
    impl->write([&](MDB_txn* txn) {
        std::size_t bytes = 0;
        // The shared prefix is independent of Morton encoding. Only deletion is used here.
        detail::visitDimension(txn, impl->pages, world, dim, coarseOnly ? 1 : 0,
                               [&](NodeKey) { bytes += 64; return true; }, check);
        return bytes;
    });
}

bool MeshPageCache::put(const MeshPageKey& key, const NodeQuadMesh& mesh,
                       std::span<const GpuQuadStyle> styles, std::span<const MeshSource> sources) const noexcept {
    const Write page{key,mesh,styles,sources};
    return putBatch(std::span{&page,1});
}

bool MeshPageCache::putBatch(std::span<const Write> pages) const noexcept {
    try {
        std::vector<std::pair<std::array<std::uint8_t, 25>, Buffer>> records;
        records.reserve(pages.size());
        std::size_t encodedBytes{};
        for (const auto& p : pages) {
            auto value = encode(p.key,p.mesh,p.styles,p.sources);
            if (value.empty()) return false;
            encodedBytes += value.size();
            records.emplace_back(nodeBytes(p.key.node),std::move(value));
        }
        if (records.empty()) return true;
        std::stable_sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        const auto impl = open(true);
        if (!impl) return false;
        impl->write([&](MDB_txn* txn) {
            for (const auto& [key, value] : records) {
                auto k = valueOf(key), v = valueOf(value);
                check(mdb_put(txn, impl->pages, &k, &v, 0));
            }
            return encodedBytes + records.size() * 25;
        });
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace horizon::lod_storage
