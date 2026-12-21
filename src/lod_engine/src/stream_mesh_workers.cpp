#include "horizon/lod_core/thread_priority.hpp"
#include "stream_mesh_workers.hpp"

#include <algorithm>
#include <bit>

namespace horizon::lod_engine {
namespace {
using namespace lod::v2;

std::vector<NodeKey> meshKeys(NodeKey center) {
    std::vector<NodeKey> keys(center.lod <= 1 ? 11 : 7, center);
    --keys[1].x;
    ++keys[2].x;
    --keys[3].y;
    ++keys[4].y;
    --keys[5].z;
    ++keys[6].z;
    for (unsigned i = 7; i < keys.size(); ++i) {
        keys[i].x += ((i-7) & 1) ? 1 : -1;
        keys[i].z += ((i-7) & 2) ? 1 : -1;
    }
    return keys;
}

std::uint64_t haloStamp(const lod_storage::NodeStore::ReadBatch& batch, std::span<const NodeKey> neighbors) {
    std::uint64_t stamp = 0xcbf29ce484222325ULL;
    for (const auto& key : neighbors) {
        auto value = batch.stamp(key);
        stamp ^= value ? std::rotl(*value, 1) | 1 : 0;
        stamp *= 0x100000001b3ULL;
    }
    return stamp;
}
bool waterSourcesCurrent(const lod_storage::NodeStore& store, std::span<const lod_storage::MeshSource> sources) {
    if (sources.empty()) return true;
    std::vector<NodeKey> keys;
    keys.reserve(sources.size());
    for (const auto& source : sources) keys.push_back(source.key);
    auto batch = store.readBatch(keys);
    return std::ranges::all_of(sources, [&](const auto& source) {
        return batch.stamp(source.key).value_or(0) == source.stamp;
    });
}
} // namespace

VoxelStream::MeshWorkers::MeshWorkers(std::shared_ptr<lod_storage::NodeStore> store, const WorldSessionConfig& config,
                                      const lod::ColorLut& colors, std::function<void()> wake)
    : store_(std::move(store)), colors_(colors), wake_(std::move(wake)) {
    if (config.cacheCoarseMeshes && config.dbPath != ":memory:" && !config.dbPath.empty()) {
        auto path = config.dbPath;
        path += ".meshes";
        cache_.emplace(std::move(path));
        fingerprint_ = colors_.meshFingerprint();
    }
    const auto maxHw = std::clamp(std::thread::hardware_concurrency(), 4u, 8u);
    const auto count = std::clamp(config.meshWorkers, 1u, maxHw);
    capacity_ = count * 10;
    for (unsigned i = 0; i < count; ++i) {
        threads_.emplace_back([this](std::stop_token stop) { run(stop); });
    }
    if (cache_) cacheWriter_ = std::jthread([this](std::stop_token stop) { writeCache(stop); });
}

VoxelStream::MeshWorkers::~MeshWorkers() {
    for (auto& thread : threads_) thread.request_stop();
    available_.notify_all();
    threads_.clear();
    if (cacheWriter_.joinable()) {
        cacheWriter_.request_stop();
        cacheReady_.notify_one();
        cacheWriter_.join();
        cache_->flush();
    }
}

bool VoxelStream::MeshWorkers::submit(Key key, Clock::time_point requested) {
    if (inFlight.size() + completed.size() >= capacity_) return false;
    if (!inFlight.insert(key).second) return true;
    {
        std::lock_guard lock{mutex_};
        jobs_.push_back({key, requested});
    }
    available_.notify_one();
    return true;
}

bool VoxelStream::MeshWorkers::ready() const {
    std::lock_guard lock{mutex_};
    return !results_.empty();
}

void VoxelStream::MeshWorkers::discardQueuedOutside(const KeySet& roots) {
    std::lock_guard lock{mutex_};
    std::erase_if(jobs_, [&](const Job& job) {
        auto root = job.key;
        while (root.lod < kMaxNodeLod) root = parentKey(root);
        if (roots.contains(root)) return false;
        inFlight.erase(job.key);
        return true;
    });
}

void VoxelStream::MeshWorkers::returnQueuedJobs(KeySet& waiting) {
    std::lock_guard lock{mutex_};
    // 只撤回尚未被线程取走的任务；已开始的构网格和结果保持不变。
    for (const auto& job : jobs_) {
        waiting.insert(job.key);
        inFlight.erase(job.key);
    }
    jobs_.clear();
}

void VoxelStream::MeshWorkers::collect() {
    std::deque<Result> results;
    {
        std::lock_guard lock{mutex_};
        results.swap(results_);
    }
    for (auto& result : results) {
        inFlight.erase(result.key);
        completed.insert_or_assign(result.key, std::move(result));
    }
}

std::shared_ptr<const lod_storage::MeshPage> VoxelStream::MeshWorkers::lookupHotMesh(
    Key key, std::uint64_t centerStamp, std::uint64_t hStamp) {
    std::lock_guard lock{hotCacheMutex_};
    const auto it = hotIndex_.find(key);
    if (it == hotIndex_.end()) return nullptr;
    if (it->second->centerStamp != centerStamp || it->second->haloStamp != hStamp) {
        hotCacheBytes_ -= it->second->bytes;
        hotLru_.erase(it->second);
        hotIndex_.erase(it);
        return nullptr;
    }
    hotLru_.splice(hotLru_.begin(), hotLru_, it->second);
    return it->second->page;
}

void VoxelStream::MeshWorkers::storeHotMesh(
    Key key, std::uint64_t centerStamp, std::uint64_t hStamp,
    std::shared_ptr<const lod_storage::MeshPage> page, std::size_t bytes) {
    constexpr std::size_t kMaxHotBytes = 64u << 20;
    constexpr std::size_t kMaxHotEntries = 2048;
    if (!page || bytes > kMaxHotBytes / 4) return;
    std::lock_guard lock{hotCacheMutex_};
    if (const auto it = hotIndex_.find(key); it != hotIndex_.end()) {
        hotCacheBytes_ -= it->second->bytes;
        hotLru_.erase(it->second);
        hotIndex_.erase(it);
    }
    while ((!hotLru_.empty() && hotCacheBytes_ + bytes > kMaxHotBytes) || hotLru_.size() >= kMaxHotEntries) {
        hotCacheBytes_ -= hotLru_.back().bytes;
        hotIndex_.erase(hotLru_.back().key);
        hotLru_.pop_back();
    }
    hotLru_.push_front({key, centerStamp, hStamp, std::move(page), bytes});
    hotIndex_.emplace(key, hotLru_.begin());
    hotCacheBytes_ += bytes;
}

void VoxelStream::MeshWorkers::run(std::stop_token stop) {
    bool elevated = false;
    horizon::setCurrentThreadBelowNormal();
    while (!stop.stop_requested()) {
        Job job;
        {
            std::unique_lock lock{mutex_};
            if (!available_.wait(lock, stop, [&] { return !jobs_.empty(); }) || stop.stop_requested()) return;
            job = jobs_.front();
            jobs_.pop_front();
        }
        const bool wantElevated = burstPriority_.load(std::memory_order_relaxed);
        if (wantElevated != elevated) {
            if (wantElevated) horizon::setCurrentThreadNormal();
            else horizon::setCurrentThreadBelowNormal();
            elevated = wantElevated;
        }
        Result result{.key = job.key, .requested = job.requested};
        std::optional<lod_storage::MeshPageKey> cacheKey;
        std::uint64_t hotCenterStamp{}, hotHaloStamp{};
        bool canCacheHot = false;
        try {
            const auto readStart = Clock::now();
            const auto keys = meshKeys(job.key);
            auto batch = store_->readBatch(keys);
            if (const auto center = batch.stamp(job.key)) {
                const auto hStamp = (job.key.lod <= 1 || cache_) ? haloStamp(batch, std::span{keys}.subspan(1)) : 0ULL;
                if (job.key.lod <= 1) {
                    hotCenterStamp = *center;
                    hotHaloStamp = hStamp;
                    canCacheHot = true;
                    if (auto page = lookupHotMesh(job.key, hotCenterStamp, hotHaloStamp);
                        page && waterSourcesCurrent(*store_, page->waterSources)) {
                        result.page = std::move(page);
                        result.cacheHit = true;
                    }
                }
                if (!result.page && cache_ && job.key.lod >= 1) {
                    cacheKey = lod_storage::MeshPageKey{job.key, *center, hStamp, fingerprint_};
                    if (auto page = cache_->get(*cacheKey); page && waterSourcesCurrent(*store_, page->waterSources)) {
                        result.page = std::make_shared<lod_storage::MeshPage>(std::move(*page));
                        result.cacheHit = true;
                        cacheKey.reset();
                    }
                }
                result.read = Clock::now() - readStart;
                const auto* node = result.page ? nullptr : batch.decode(job.key);
                result.corrupt = !result.page && !node;
                if (node) {
                    const auto meshStart = Clock::now();
                    NodeNeighbors halo;
                    if (!node->knownEmpty) {
                        for (unsigned i = 0; i < halo.faces.size(); ++i) {
                            halo.faces[i] = batch.decode(keys[i + 1]);
                            if (halo.faces[i]) halo.presentMask |= static_cast<std::uint8_t>(1u << i);
                        }
                        for (unsigned i = 7; i < keys.size(); ++i) halo.biomeDiagonals[i-7] = batch.decode(keys[i]);
                    }
                    QuadStyleTable styles;
                    std::map<Key, lod_storage::NodeStore::ReadBatch> finer;
                    std::map<Key, std::uint64_t> stamps;
                    NodeMeshOptions options;
                    if (node->key.lod && std::ranges::any_of(node->materialPalette, lod::isWaterBlock)) {
                        options.finerNode = [&](Key key) -> const VoxelNode* {
                            const auto parent = parentKey(key);
                            auto it = finer.find(parent);
                            if (it == finer.end()) {
                                std::array<Key, 8> children;
                                for (unsigned oct = 0; oct < children.size(); ++oct)
                                    children[oct] = childOf(parent, static_cast<std::uint8_t>(oct));
                                it = finer.emplace(parent, store_->readBatch(children)).first;
                            }
                            if ((cacheKey || canCacheHot) && !stamps.contains(key)) stamps.emplace(key, it->second.stamp(key).value_or(0));
                            return it->second.decode(key);
                        };
                    }
                    auto mesh = buildNodeQuadMesh(*node, halo, colors_, styles, options);
                    auto entries = styles.entries();
                    lod_storage::MeshPage page{std::move(mesh), {entries.begin(), entries.end()}};
                    for (const auto& [key, stamp] : stamps) page.waterSources.push_back({key, stamp});
                    result.page = std::make_shared<lod_storage::MeshPage>(std::move(page));
                    result.mesh = Clock::now() - meshStart;
                }
                if (result.page) {
                    result.bytes = sizeof(lod_storage::MeshPage) + result.page->mesh.totalQuads() * sizeof(CompactQuad)
                        + result.page->styles.size() * sizeof(GpuQuadStyle) + result.page->waterSources.size() * sizeof(lod_storage::MeshSource);
                    if (canCacheHot && !result.cacheHit) {
                        storeHotMesh(job.key, hotCenterStamp, hotHaloStamp, result.page, result.bytes);
                    }
                }
            }
        } catch (...) {
            result.error = std::current_exception();
            cacheKey.reset();
        }
        bool queuedWrite = false;
        {
            std::lock_guard lock{mutex_};
            constexpr std::size_t maxCacheWrites = 32;
            constexpr std::size_t maxCacheWriteBytes = 16u << 20;
            if (cacheKey && result.page && cacheWrites_.size() < maxCacheWrites &&
                result.bytes <= maxCacheWriteBytes - cacheWriteBytes_) {
                cacheWrites_.push_back({*cacheKey, result.page, result.bytes});
                cacheWriteBytes_ += result.bytes;
                queuedWrite = true;
            }
            results_.push_back(std::move(result));
        }
        wake_();
        if (queuedWrite) cacheReady_.notify_one();
    }
}

void VoxelStream::MeshWorkers::writeCache(std::stop_token stop) {
    horizon::setCurrentThreadBelowNormal();
    for (;;) {
        std::vector<CacheWrite> batch;
        {
            std::unique_lock lock{mutex_};
            if (!cacheReady_.wait(lock, stop, [&] { return !cacheWrites_.empty(); })) return;
            cacheReady_.wait_for(lock,stop,std::chrono::milliseconds(250),[&] {return cacheWrites_.size() >= 32;});
            while (!cacheWrites_.empty() && batch.size() < 32) {
                batch.push_back(std::move(cacheWrites_.front()));
                cacheWrites_.pop_front();
            }
        }
        std::vector<lod_storage::MeshPageCache::Write> pages;
        std::size_t bytes{};
        for (const auto& write : batch) {
            pages.push_back({write.key,write.page->mesh,write.page->styles,write.page->waterSources});
            bytes += write.bytes;
        }
        static_cast<void>(cache_->putBatch(pages));
        std::lock_guard lock{mutex_};
        cacheWriteBytes_ -= bytes;
    }
}

} // namespace horizon::lod_engine
