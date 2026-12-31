#include "horizon/lod_core/thread_priority.hpp"
#include "stream_mesh_workers.hpp"

#include <algorithm>
#include <bit>

namespace horizon::lod_engine {
namespace {
using namespace lod::v2;

std::array<NodeKey, 11> meshKeys(NodeKey center) {
    std::array<NodeKey, 11> keys;
    keys.fill(center);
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

template<class Range, class Stamp>
std::uint64_t haloStamp(const Range& neighbors, Stamp getStamp) {
    std::uint64_t stamp = 0xcbf29ce484222325ULL;
    for (const auto& key : neighbors) {
        const auto value = getStamp(key);
        stamp ^= value ? std::rotl(*value, 1) | 1 : 0;
        stamp *= 0x100000001b3ULL;
    }
    return stamp;
}
bool waterSourcesCurrent(const lod_storage::NodeStore::StampLookup& stamp, std::span<const lod_storage::MeshSource> sources) {
    return std::ranges::all_of(sources, [&](const auto& source) {
        return stamp(source.key).value_or(0) == source.stamp;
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
    queuedCapacity_ = count * 2;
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

std::size_t VoxelStream::MeshWorkers::jobSlots() const {
    std::lock_guard lock(mutex_);
    return std::min(queuedCapacity_ - jobs_.size(), capacity_ - inFlight.size() - completed.size());
}

bool VoxelStream::MeshWorkers::submit(Key key, Clock::time_point requested) {
    if (resultsSaturated()) return false;
    {
        std::lock_guard lock{mutex_};
        if (jobs_.size() >= queuedCapacity_) return false;
        if (!inFlight.insert(key).second) return true;
        try {
            jobs_.push_back({key, requested});
        } catch (...) {
            inFlight.erase(key);
            throw;
        }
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

VoxelStream::MeshWorkers::HotStripe& VoxelStream::MeshWorkers::hotStripe(Key key) noexcept {
    const auto hash = static_cast<unsigned>(key.x) * 17u + static_cast<unsigned>(key.y) * 7u +
                      static_cast<unsigned>(key.z) * 31u + key.lod;
    return hot_[hash % hot_.size()];
}

bool VoxelStream::MeshWorkers::hasHotMesh(Key key) {
    auto& stripe = hotStripe(key);
    std::lock_guard lock(stripe.mutex);
    return stripe.index.contains(key);
}

std::shared_ptr<const lod_storage::MeshPage> VoxelStream::MeshWorkers::lookupHotMesh(
    Key key, std::uint64_t centerStamp, std::uint64_t hStamp) {
    auto& stripe = hotStripe(key);
    std::lock_guard lock{stripe.mutex};
    const auto it = stripe.index.find(key);
    if (it == stripe.index.end()) return nullptr;
    if (it->second->centerStamp != centerStamp || it->second->haloStamp != hStamp) {
        stripe.bytes -= it->second->bytes;
        stripe.lru.erase(it->second);
        stripe.index.erase(it);
        return nullptr;
    }
    stripe.lru.splice(stripe.lru.begin(), stripe.lru, it->second);
    return it->second->page;
}

void VoxelStream::MeshWorkers::storeHotMesh(
    Key key, std::uint64_t centerStamp, std::uint64_t hStamp,
    std::shared_ptr<const lod_storage::MeshPage> page, std::size_t bytes) {
    constexpr std::size_t kMaxHotBytes = 4u << 20;
    constexpr std::size_t kMaxHotEntries = 128;
    if (!page || bytes > kMaxHotBytes) return;
    auto& stripe = hotStripe(key);
    std::lock_guard lock{stripe.mutex};
    if (const auto it = stripe.index.find(key); it != stripe.index.end()) {
        stripe.bytes -= it->second->bytes;
        stripe.lru.erase(it->second);
        stripe.index.erase(it);
    }
    while ((!stripe.lru.empty() && stripe.bytes + bytes > kMaxHotBytes) || stripe.lru.size() >= kMaxHotEntries) {
        stripe.bytes -= stripe.lru.back().bytes;
        stripe.index.erase(stripe.lru.back().key);
        stripe.lru.pop_back();
    }
    stripe.lru.push_front({key, centerStamp, hStamp, std::move(page), bytes});
    stripe.index.emplace(key, stripe.lru.begin());
    stripe.bytes += bytes;
}

bool VoxelStream::MeshWorkers::recentlyPersistedLocked(Key key, Clock::time_point now) noexcept {
    constexpr auto kWriteCooldown = std::chrono::seconds(30);
    const auto it = recentPersistedIndex_.find(key);
    if (it == recentPersistedIndex_.end()) return false;
    if (now - it->second->writtenAt < kWriteCooldown) return true;
    recentPersisted_.erase(it->second);
    recentPersistedIndex_.erase(it);
    return false;
}

void VoxelStream::MeshWorkers::recordPersistedLocked(Key key, Clock::time_point now) {
    constexpr std::size_t kMaxRecentPersisted = 4096;
    if (const auto it = recentPersistedIndex_.find(key); it != recentPersistedIndex_.end()) {
        it->second->writtenAt = now;
        recentPersisted_.splice(recentPersisted_.begin(), recentPersisted_, it->second);
        return;
    }
    while (recentPersisted_.size() >= kMaxRecentPersisted) {
        recentPersistedIndex_.erase(recentPersisted_.back().key);
        recentPersisted_.pop_back();
    }
    recentPersisted_.push_front({key, now});
    recentPersistedIndex_.emplace(key, recentPersisted_.begin());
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
        Result result{};
        result.key = job.key;
        result.requested = job.requested;
        std::optional<lod_storage::MeshPageKey> cacheKey;
        std::uint64_t hotCenterStamp{}, hotHaloStamp{};
        bool canCacheHot = false;
        try {
            const auto readStart = Clock::now();
            const auto storage = meshKeys(job.key);
            const auto keys = std::span(storage).first(job.key.lod <= 1 ? 11 : 7);
            const auto neighbors = keys.subspan(1);
            const bool hotCacheableLod = job.key.lod <= 1;
            const bool diskCacheableLod = cache_ && job.key.lod >= 2;
            lod_storage::NodeStore::BatchProbe probe;
            if ((hotCacheableLod && hasHotMesh(job.key)) || diskCacheableLod) {
                probe = [&](const auto& stamp) {
                    const auto center = stamp(job.key);
                    if (!center) return true; // No center and nothing to build.
                    const auto hStamp = haloStamp(neighbors, stamp);
                    if (hotCacheableLod) {
                        if (auto page = lookupHotMesh(job.key, *center, hStamp);
                            page && waterSourcesCurrent(stamp, page->waterSources)) result.page = std::move(page);
                    } else {
                        const lod_storage::MeshPageKey key{job.key, *center, hStamp, fingerprint_};
                        if (auto page = cache_->get(key); page && waterSourcesCurrent(stamp, page->waterSources))
                            result.page = std::make_shared<lod_storage::MeshPage>(std::move(*page));
                    }
                    result.cacheHit = bool(result.page);
                    return result.cacheHit;
                };
            }
            auto batch = store_->readBatchIfMiss(keys, probe);
            if (!result.page) {
                const auto center = batch.stamp(job.key);
                // Cache the mesh under the same snapshot used for its halo.
                if (center && (hotCacheableLod || diskCacheableLod)) {
                    const auto hStamp = haloStamp(neighbors, [&](const auto& key) { return batch.stamp(key); });
                    if (diskCacheableLod) cacheKey = lod_storage::MeshPageKey{job.key, *center, hStamp, fingerprint_};
                    else {
                        canCacheHot = true;
                        hotCenterStamp = *center;
                        hotHaloStamp = hStamp;
                    }
                }
                result.read = Clock::now() - readStart;
                const auto* node = center ? batch.decode(job.key) : nullptr;
                result.corrupt = center && !node;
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
            } else {
                result.read = Clock::now() - readStart;
            }
            if (result.page) {
                result.bytes = sizeof(lod_storage::MeshPage) + result.page->mesh.totalQuads() * sizeof(CompactQuad)
                    + result.page->styles.size() * sizeof(GpuQuadStyle) + result.page->waterSources.size() * sizeof(lod_storage::MeshSource);
                if (canCacheHot) storeHotMesh(job.key, hotCenterStamp, hotHaloStamp, result.page, result.bytes);
            }
        } catch (...) {
            result.error = std::current_exception();
            cacheKey.reset();
        }
        // Never persist volatile flight-frontier pages (LOD <= 3 with unobserved boundary)
        // to SSD; they will be superseded as soon as adjacent columns arrive.
        if (cacheKey && result.page && job.key.lod <= 3 && result.page->mesh.hasUnobservedBoundary) {
            cacheKey.reset();
        }
        bool queuedWrite = false;
        {
            std::lock_guard lock{mutex_};
            constexpr std::size_t maxCacheWrites = 128;
            constexpr std::size_t maxCacheWriteBytes = 16u << 20;
            const auto now = Clock::now();
            if (cacheKey && result.page && !recentlyPersistedLocked(cacheKey->node, now)) {
                bool replaced = false;
                for (auto& existing : cacheWrites_) {
                    if (existing.key.node == cacheKey->node) {
                        const auto withoutOld = cacheWriteBytes_ - existing.bytes;
                        if (result.bytes <= maxCacheWriteBytes - withoutOld) {
                            cacheWriteBytes_ = withoutOld + result.bytes;
                            existing = {*cacheKey, result.page, result.bytes};
                        }
                        replaced = true;
                        break;
                    }
                }
                if (!replaced && cacheWrites_.size() < maxCacheWrites &&
                    result.bytes <= maxCacheWriteBytes - cacheWriteBytes_) {
                    cacheWrites_.push_back({*cacheKey, result.page, result.bytes});
                    cacheWriteBytes_ += result.bytes;
                    queuedWrite = true;
                }
            }
            results_.push_back(std::move(result));
        }
        wake_();
        if (queuedWrite) cacheReady_.notify_one();
    }
}

void VoxelStream::MeshWorkers::writeCache(std::stop_token stop) {
    horizon::setCurrentThreadBelowNormal();
    constexpr std::size_t kBatchPages = 128;
    constexpr std::size_t kBatchTargetBytes = 8u << 20;
    constexpr double kMaxSustainedBytesPerSec = 8.0 * 1024.0 * 1024.0;
    constexpr double kMaxBurstBytes = 16.0 * 1024.0 * 1024.0;
    double tokenBudget = kMaxBurstBytes;
    auto lastRefill = Clock::now();

    for (;;) {
        std::vector<CacheWrite> batch;
        bool drainingForStop = false;
        {
            std::unique_lock lock{mutex_};
            if (!cacheReady_.wait(lock, stop, [&] { return !cacheWrites_.empty(); })) return;
            if (!stop.stop_requested()) {
                cacheReady_.wait_for(lock, stop, std::chrono::milliseconds(2000), [&] {
                    return cacheWrites_.size() >= kBatchPages || cacheWriteBytes_ >= kBatchTargetBytes;
                });
            }
            drainingForStop = stop.stop_requested();
            std::size_t batchBytes = 0;
            while (!cacheWrites_.empty() && batch.size() < kBatchPages &&
                   (batch.empty() || batchBytes + cacheWrites_.front().bytes <= kBatchTargetBytes)) {
                batchBytes += cacheWrites_.front().bytes;
                batch.push_back(std::move(cacheWrites_.front()));
                cacheWrites_.pop_front();
            }
        }
        if (batch.empty()) continue;

        const auto now = Clock::now();
        const double elapsedSec = std::chrono::duration<double>(now - lastRefill).count();
        lastRefill = now;
        if (elapsedSec > 0.0) {
            tokenBudget = std::min(kMaxBurstBytes, tokenBudget + elapsedSec * kMaxSustainedBytesPerSec);
        }

        std::vector<lod_storage::MeshPageCache::Write> pages;
        pages.reserve(batch.size());
        std::vector<Key> writtenKeys;
        writtenKeys.reserve(batch.size());
        std::size_t totalDequeuedBytes{};
        for (const auto& write : batch) {
            totalDequeuedBytes += write.bytes;
            // Under sustained high-speed flight exceeding the SSD write cap, skip optional
            // low-LOD cache writes while always allowing shutdown drains and high-LOD roots.
            const bool keep = drainingForStop || write.key.node.lod >= 4 || tokenBudget >= static_cast<double>(write.bytes);
            if (!keep) continue;
            tokenBudget = std::max(0.0, tokenBudget - static_cast<double>(write.bytes));
            pages.push_back({write.key, write.page->mesh, write.page->styles, write.page->waterSources});
            writtenKeys.push_back(write.key.node);
        }
        if (!pages.empty() && cache_->putBatch(pages)) {
            std::lock_guard lock{mutex_};
            cacheWriteBytes_ -= totalDequeuedBytes;
            for (const auto key : writtenKeys) recordPersistedLocked(key, now);
        } else {
            std::lock_guard lock{mutex_};
            cacheWriteBytes_ -= totalDequeuedBytes;
        }
    }
}

} // namespace horizon::lod_engine
