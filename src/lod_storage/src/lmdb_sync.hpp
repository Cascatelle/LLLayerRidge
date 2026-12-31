#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <lmdb.h>
#include <memory>
#include <mutex>
#include <stdexcept>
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

    // Yield to an active or queued remap without waiting.
    [[nodiscard]] std::shared_lock<std::shared_mutex> trySharedLock() const {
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

struct MappedTxn {
    std::shared_lock<std::shared_mutex> lock;
    std::unique_ptr<MDB_txn, decltype(&mdb_txn_abort)> txn{nullptr, mdb_txn_abort};
    MDB_txn* get() const noexcept { return txn.get(); }
    MDB_txn* release() noexcept { return txn.release(); }
};

template<class Check>
MappedTxn beginMapped(MDB_env* env, LmdbMappingLock& mapping, unsigned flags, Check check) {
    for (;;) {
        {
            MappedTxn result{mapping.sharedLock()};
            MDB_txn* raw{};
            const auto rc = mdb_txn_begin(env, nullptr, flags, &raw);
            if (rc != MDB_MAP_RESIZED) {
                check(rc);
                result.txn.reset(raw);
                return result;
            }
        }
        auto lock = mapping.exclusiveRemapLock();
        check(mdb_env_set_mapsize(env, 0));
    }
}

template<class Check>
void growMap(MDB_env* env, LmdbMappingLock& mapping, Check check) {
    auto lock = mapping.exclusiveRemapLock();
    MDB_envinfo info{};
    MDB_stat stat{};
    check(mdb_env_info(env, &info));
    check(mdb_env_stat(env, &stat));
    const auto used = (info.me_last_pgno + 1) * stat.ms_psize;
    const auto base = std::max(info.me_mapsize, used);
    const auto increase = std::min<std::size_t>(base, 512u << 20);
    if (base > SIZE_MAX - increase) throw std::overflow_error("LMDB map size exhausted");
    check(mdb_env_set_mapsize(env, base + increase));
}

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
        bool notify;
        {
            std::lock_guard accounting(accountingMutex_);
            const auto nowMs = steadyNowMs();
            lastDirtyMs_.store(nowMs, std::memory_order_relaxed);
            const auto prevBytes = dirtyBytes_.fetch_add(approxBytes, std::memory_order_relaxed);
            const auto prevCommits = dirtyCommits_.fetch_add(1, std::memory_order_release);
            const bool crossedBytes = policy_.maxDirtyBytes > 0 &&
                prevBytes < policy_.maxDirtyBytes &&
                prevBytes + approxBytes >= policy_.maxDirtyBytes;
            if (prevCommits == 0) firstDirtyMs_.store(nowMs, std::memory_order_relaxed);
            notify = prevCommits == 0 || crossedBytes;
        }
        if (notify) {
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
        std::uint64_t snapshotCommits;
        std::size_t snapshotBytes;
        {
            std::lock_guard accounting(accountingMutex_);
            snapshotCommits = dirtyCommits_.load(std::memory_order_acquire);
            if (snapshotCommits == 0) return true;
            snapshotBytes = dirtyBytes_.load(std::memory_order_relaxed);
        }

        std::shared_lock<std::shared_mutex> guard;
        if (background) {
            guard = mapping_.trySharedLock();
            if (!guard.owns_lock()) return false;
        } else {
            guard = mapping_.sharedLock();
        }

        if (mdb_env_sync(env_, 1) != MDB_SUCCESS) return false;
        syncCount_.fetch_add(1, std::memory_order_relaxed);

        // Subtract only what was present before mdb_env_sync began; concurrent writes
        // that landed during FlushFileBuffers remain dirty for the next cycle.
        {
            std::lock_guard accounting(accountingMutex_);
            const auto remaining = dirtyCommits_.fetch_sub(snapshotCommits, std::memory_order_acq_rel) - snapshotCommits;
            dirtyBytes_.fetch_sub(snapshotBytes, std::memory_order_relaxed);
            firstDirtyMs_.store(remaining ? steadyNowMs() : 0, std::memory_order_relaxed);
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
    std::mutex waitMutex_, flushMutex_, accountingMutex_;
    std::condition_variable_any wake_;
    std::jthread thread_;
};

} // namespace horizon::lod_storage::detail
