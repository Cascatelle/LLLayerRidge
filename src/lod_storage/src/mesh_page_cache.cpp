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
using Transaction = std::unique_ptr<MDB_txn, decltype(&mdb_txn_abort)>;

constexpr std::uint32_t kMagic = 0x354d4248;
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
    std::memcpy(out.data() + 13, &node.x, 4);
    std::memcpy(out.data() + 17, &node.y, 4);
    std::memcpy(out.data() + 21, &node.z, 4);
    return out;
}

MDB_val valueOf(std::span<const std::uint8_t> bytes) {
    return {bytes.size(), const_cast<std::uint8_t*>(bytes.data())};
}

void check(int result) {
    if (result != MDB_SUCCESS)
        throw std::runtime_error(mdb_strerror(result));
}

Transaction begin(MDB_env* env, unsigned flags) {
    MDB_txn* txn{};
    check(mdb_txn_begin(env, nullptr, flags, &txn));
    return {txn, mdb_txn_abort};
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

    Buffer raw;
    raw.reserve(bytes);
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
    for (const auto& channel : mesh.channels) {
        for (const auto quad : channel) {
            if (!validQuad(quad, styles.size()))
                return {};
            appendLe(raw, quad.lo);
            appendLe(raw, quad.hi);
        }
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
    Buffer raw(static_cast<std::size_t>(size));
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
        out.reserve(counts[channel]);
        for (std::uint32_t i = 0; i < counts[channel]; ++i) {
            const CompactQuad quad{c.le<std::uint32_t>(), c.le<std::uint32_t>()};
            if (!validQuad(quad, styleCount))
                return {};
            out.push_back(quad);
        }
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
    std::optional<detail::DeferredSync> sync;

    Impl(const std::filesystem::path& directory, std::size_t initialMapBytes) {
        MDB_env* handle{};
        check(mdb_env_create(&handle));
        env.reset(handle);
        check(mdb_env_set_mapsize(handle, initialMapBytes));
        const auto path = directory.u8string();
        check(mdb_env_open(handle, reinterpret_cast<const char*>(path.c_str()), MDB_NOTLS | MDB_NOSYNC | MDB_NOMETASYNC, 0664));
        auto txn = begin(handle, MDB_RDONLY);
        check(mdb_dbi_open(txn.get(), nullptr, 0, &pages));
        check(mdb_txn_commit(txn.release()));
        detail::SyncPolicy policy{};
        policy.idleDelay = std::chrono::milliseconds(10000);
        policy.maxDirtyAge = std::chrono::milliseconds(90000);
        policy.maxDirtyBytes = 64u << 20;
        sync.emplace(handle, mapping, policy);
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
        auto mapping = impl->mapping.sharedLock();
        auto txn = begin(impl->env.get(), MDB_RDONLY);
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
    auto mapping = impl->mapping.sharedLock();
    auto txn = begin(impl->env.get(), 0);
    detail::visitDimension(txn.get(), impl->pages, world, dim, coarseOnly ? 1 : 0,
                           [](NodeKey) { return true; }, check);
    check(mdb_txn_commit(txn.release()));
    impl->sync->dirty(64u << 10);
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
        const auto impl = open(true);
        if (!impl) return false;
        for (;;) {
            std::size_t priorSize;
            {
                auto mapping = impl->mapping.sharedLock();
                MDB_envinfo info{};
                check(mdb_env_info(impl->env.get(),&info));
                priorSize = info.me_mapsize;
                auto txn = begin(impl->env.get(),0);
                int rc = MDB_SUCCESS;
                for (const auto& [key,value] : records) {
                    auto k = valueOf(key), v = valueOf(value);
                    rc = mdb_put(txn.get(),impl->pages,&k,&v,0);
                    if (rc != MDB_SUCCESS) break;
                }
                if (rc == MDB_SUCCESS) rc = mdb_txn_commit(txn.release());
                if (rc == MDB_SUCCESS) { impl->sync->dirty(encodedBytes); return true; }
                if (rc != MDB_MAP_FULL) return false;
            }
            auto mapping = impl->mapping.exclusiveRemapLock();
            MDB_envinfo info{};
            check(mdb_env_info(impl->env.get(),&info));
            if (info.me_mapsize == priorSize) {
                const auto increase = std::min<std::size_t>(priorSize,512u << 20);
                if (priorSize > SIZE_MAX - increase) return false;
                check(mdb_env_set_mapsize(impl->env.get(),priorSize+increase));
            }
        }
    } catch (...) {
        return false;
    }
}

} // namespace horizon::lod_storage
