#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <lmdb.h>
#include <mutex>
#include <shared_mutex>
#include <thread>

namespace horizon::lod_storage::detail {

// Coordinates LMDB mmap readers/writers/sync with exclusive mapsize growth.
// Background sync yields immediately when a remap is queued so readers are never
// starved behind a unique_lock waiting on a slow FlushFileBuffers call.
class LmdbMappingLock {
public:
    class ExclusiveRemapGuard {
    public:
        explicit ExclusiveRemapGuard(LmdbMappingLock& owner) : owner_(owner) {
            owner_.remapWaiters_.fetch_add(1, std::memory_order_acq_rel);
            lock_ = std::unique_lock<std::shared_mutex>(owner_.mutex_);
        }
        ExclusiveRemapGuard(const ExclusiveRemapGuard&) = delete;
        ExclusiveRemapGuard& operator=(const ExclusiveRemapGuard&) = delete;
        ~ExclusiveRemapGuard() {
            if (lock_.owns_lock()) lock_.unlock();
            owner_.remapWaiters_.fetch_sub(1, std::memory_order_release);
        }

    private:
        LmdbMappingLock& owner_;
        std::unique_lock<std::shared_mutex> lock_;
    };

    [[nodiscard]] std::shared_lock<std::shared_mutex> sharedLock() const {
        return std::shared_lock<std::shared_mutex>(mutex_);
    }

    // Non-blocking shared lock for background sync: yields when any remap is pending.
    [[nodiscard]] std::shared_lock<std::shared_mutex> trySharedForSync() const {
        if (remapWaiters_.load(std::memory_order_acquire) != 0) return {};
        return std::shared_lock<std::shared_mutex>(mutex_, std::try_to_lock);
    }

    [[nodiscard]] ExclusiveRemapGuard exclusiveRemapLock() {
        return ExclusiveRemapGuard(*this);
    }

    [[nodiscard]] bool remapPending() const noexcept {
        return remapWaiters_.load(std::memory_order_acquire) != 0;
    }

private:
    mutable std::shared_mutex mutex_;
    std::atomic_uint32_t remapWaiters_{0};
};

struct SyncPolicy {
    std::chrono::milliseconds idleDelay{5000};
    std::chrono::milliseconds maxDirtyAge{45000};
    std::size_t maxDirtyBytes{32u << 20};
    std::chrono::milliseconds retryBackoff{250};
};

// Debounced, byte- and idle-aware background fsync for MDB_NOSYNC LMDB environments.
// - Never flushes on read-only sessions (starts clean).
// - Coalesces high-speed flight / burst writes until idle, maxDirtyBytes, or maxDirtyAge.
// - Yields to pending mapsize growth instead of starving readers behind unique_lock.
class DeferredSync {
public:
    using Clock = std::chrono::steady_clock;

    DeferredSync(MDB_env* env, LmdbMappingLock& mapping, SyncPolicy policy = {})
        : env_(env), mapping_(mapping), policy_(policy),
          thread_([this](std::stop_token stop) { run(stop); }) {}

    DeferredSync(const DeferredSync&) = delete;
    DeferredSync& operator=(const DeferredSync&) = delete;

    ~DeferredSync() {
        thread_.request_stop();
        {
            std::lock_guard lk(waitMutex_);
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
        flush();
    }

    void dirty(std::size_t approxBytes = 0) noexcept {
        const auto nowMs = steadyNowMs();
        lastDirtyMs_.store(nowMs, std::memory_order_relaxed);
        const auto prevBytes = dirtyBytes_.fetch_add(approxBytes, std::memory_order_relaxed);
        const auto prevCommits = dirtyCommits_.fetch_add(1, std::memory_order_release);
        const bool crossedBytes = policy_.maxDirtyBytes > 0 &&
            prevBytes < policy_.maxDirtyBytes &&
            prevBytes + approxBytes >= policy_.maxDirtyBytes;
        if (prevCommits == 0) {
            std::int64_t expected = 0;
            firstDirtyMs_.compare_exchange_strong(expected, nowMs, std::memory_order_relaxed);
        }
        if (prevCommits == 0 || crossedBytes) {
            {
                std::lock_guard lk(waitMutex_);
            }
            wake_.notify_one();
        }
    }

    void flush() {
        if (dirtyCommits_.load(std::memory_order_acquire) == 0) return;
        std::lock_guard flushing(flushMutex_);
        syncLocked(/*background=*/false);
    }

    [[nodiscard]] std::uint64_t syncCount() const noexcept {
        return syncCount_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool isDirty() const noexcept {
        return dirtyCommits_.load(std::memory_order_acquire) != 0;
    }

private:
    static std::int64_t steadyNowMs() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now().time_since_epoch())
            .count();
    }

    bool syncLocked(bool background) {
        const auto snapshotCommits = dirtyCommits_.load(std::memory_order_acquire);
        if (snapshotCommits == 0) return true;
        const auto snapshotBytes = dirtyBytes_.load(std::memory_order_relaxed);

        std::shared_lock<std::shared_mutex> guard;
        if (background) {
            guard = mapping_.trySharedForSync();
            if (!guard.owns_lock()) return false;
        } else {
            guard = mapping_.sharedLock();
        }

        if (mdb_env_sync(env_, 1) != MDB_SUCCESS) return false;
        syncCount_.fetch_add(1, std::memory_order_relaxed);

        // Subtract only what was present before mdb_env_sync began; concurrent writes
        // that landed during FlushFileBuffers remain dirty for the next cycle.
        const auto remaining = dirtyCommits_.fetch_sub(snapshotCommits, std::memory_order_acq_rel) - snapshotCommits;
        auto curBytes = dirtyBytes_.load(std::memory_order_relaxed);
        while (!dirtyBytes_.compare_exchange_weak(
            curBytes, curBytes > snapshotBytes ? curBytes - snapshotBytes : 0,
            std::memory_order_relaxed)) {}
        if (remaining == 0) {
            firstDirtyMs_.store(0, std::memory_order_relaxed);
        } else {
            firstDirtyMs_.store(steadyNowMs(), std::memory_order_relaxed);
        }
        return true;
    }

    void run(std::stop_token stop) {
        std::unique_lock lock(waitMutex_);
        while (!stop.stop_requested()) {
            if (!wake_.wait(lock, stop, [this] { return dirtyCommits_.load(std::memory_order_acquire) != 0; }) ||
                stop.stop_requested()) {
                return;
            }
            while (!stop.stop_requested()) {
                const auto commits = dirtyCommits_.load(std::memory_order_acquire);
                if (commits == 0) break;
                const auto bytes = dirtyBytes_.load(std::memory_order_relaxed);
                const auto nowMs = steadyNowMs();
                auto firstMs = firstDirtyMs_.load(std::memory_order_relaxed);
                if (firstMs == 0) {
                    firstMs = nowMs;
                    firstDirtyMs_.store(nowMs, std::memory_order_relaxed);
                }
                const auto lastMs = lastDirtyMs_.load(std::memory_order_relaxed);
                const auto idleDue = lastMs + policy_.idleDelay.count();
                const auto maxDue = firstMs + policy_.maxDirtyAge.count();
                const auto dueMs = std::min(idleDue, maxDue);
                const bool byteTriggered = policy_.maxDirtyBytes > 0 && bytes >= policy_.maxDirtyBytes;

                if (!byteTriggered && nowMs < dueMs) {
                    const auto waitMs = std::clamp<std::int64_t>(dueMs - nowMs, 25, 1000);
                    wake_.wait_for(lock, stop, std::chrono::milliseconds(waitMs), [this] {
                        return dirtyCommits_.load(std::memory_order_acquire) == 0 ||
                               (policy_.maxDirtyBytes > 0 &&
                                dirtyBytes_.load(std::memory_order_relaxed) >= policy_.maxDirtyBytes);
                    });
                    continue;
                }

                lock.unlock();
                bool ok = false;
                {
                    std::lock_guard flushing(flushMutex_);
                    ok = syncLocked(/*background=*/true);
                }
                lock.lock();
                if (!ok && !stop.stop_requested()) {
                    wake_.wait_for(lock, stop, policy_.retryBackoff, [] { return false; });
                } else {
                    break;
                }
            }
        }
    }

    MDB_env* env_;
    LmdbMappingLock& mapping_;
    SyncPolicy policy_;
    std::atomic_uint64_t dirtyCommits_{0};
    std::atomic_size_t dirtyBytes_{0};
    std::atomic_int64_t firstDirtyMs_{0};
    std::atomic_int64_t lastDirtyMs_{0};
    std::atomic_uint64_t syncCount_{0};
    std::mutex waitMutex_, flushMutex_;
    std::condition_variable_any wake_;
    std::jthread thread_;
};

} // namespace horizon::lod_storage::detail
