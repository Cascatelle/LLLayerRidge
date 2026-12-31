#pragma once

#include "horizon/lod_engine/voxel_stream.hpp"
#include "horizon/lod_storage/mesh_page_cache.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <list>
#include <mutex>
#include <thread>

namespace horizon::lod_engine {

struct VoxelStream::MeshWorkers {
    using Clock = std::chrono::steady_clock;
    struct Result {
        Key key;
        std::shared_ptr<const lod_storage::MeshPage> page;
        std::size_t bytes{};
        bool cacheHit{}, corrupt{};
        Clock::duration read{}, mesh{};
        Clock::time_point requested;
        std::exception_ptr error;
    };
    struct Job {
        Key key;
        Clock::time_point requested;
    };

    MeshWorkers(std::shared_ptr<lod_storage::NodeStore> store, const WorldSessionConfig& config,
                const lod::ColorLut& colors, std::function<void()> wake);
    ~MeshWorkers();
    bool submit(Key key, Clock::time_point requested);
    [[nodiscard]] bool ready() const;
    [[nodiscard]] std::size_t jobSlots() const;
    [[nodiscard]] bool resultsSaturated() const noexcept { return inFlight.size() + completed.size() >= capacity_; }
    void collect();
    void discardQueuedOutside(const KeySet& roots);
    void returnQueuedJobs(KeySet& waiting);
    void setBurstPriority(bool burst) noexcept { burstPriority_.store(burst, std::memory_order_relaxed); }

    KeySet inFlight;
    std::unordered_map<Key, Result, lod::v2::NodeKeyHash> completed;

private:
    friend struct VoxelStreamTestAccess;
    struct CacheWrite {
        lod_storage::MeshPageKey key;
        std::shared_ptr<const lod_storage::MeshPage> page;
        std::size_t bytes;
    };
    struct RecentPersist {
        Key key;
        Clock::time_point writtenAt;
    };
    struct HotMeshEntry {
        Key key;
        std::uint64_t centerStamp{};
        std::uint64_t haloStamp{};
        std::shared_ptr<const lod_storage::MeshPage> page;
        std::size_t bytes{};
    };

    void run(std::stop_token stop);
    void writeCache(std::stop_token stop);
    bool recentlyPersistedLocked(Key key, Clock::time_point now) noexcept;
    void recordPersistedLocked(Key key, Clock::time_point now);
    struct HotStripe {
        std::mutex mutex;
        std::list<HotMeshEntry> lru;
        std::unordered_map<Key, std::list<HotMeshEntry>::iterator, lod::v2::NodeKeyHash> index;
        std::size_t bytes{};
    };
    HotStripe& hotStripe(Key key) noexcept;
    bool hasHotMesh(Key key);
    std::shared_ptr<const lod_storage::MeshPage> lookupHotMesh(Key key, std::uint64_t centerStamp, std::uint64_t haloStamp);
    void storeHotMesh(Key key, std::uint64_t centerStamp, std::uint64_t haloStamp,
                      std::shared_ptr<const lod_storage::MeshPage> page, std::size_t bytes);

    std::shared_ptr<lod_storage::NodeStore> store_;
    lod::ColorLut colors_;
    std::function<void()> wake_;
    std::optional<lod_storage::MeshPageCache> cache_;
    std::uint64_t fingerprint_{};
    std::size_t capacity_{}, queuedCapacity_{};
    std::atomic_bool burstPriority_{false};
    std::array<HotStripe, 16> hot_;
    mutable std::mutex mutex_;
    std::condition_variable_any available_;
    std::deque<Job> jobs_;
    std::deque<Result> results_;
    std::condition_variable_any cacheReady_;
    std::deque<CacheWrite> cacheWrites_;
    std::size_t cacheWriteBytes_{};
    std::list<RecentPersist> recentPersisted_;
    std::unordered_map<Key, std::list<RecentPersist>::iterator, lod::v2::NodeKeyHash> recentPersistedIndex_;
    std::jthread cacheWriter_;
    std::vector<std::jthread> threads_;
};

} // namespace horizon::lod_engine
