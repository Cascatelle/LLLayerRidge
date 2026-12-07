#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <lmdb.h>
#include <shared_mutex>
#include <thread>

namespace horizon::lod_storage::detail {
// Flush dirty commits even when a player stops moving. Remapping requires exclusive access.
class DeferredSync {
public:
    DeferredSync(MDB_env* env, std::shared_mutex& mapping) : env_(env), mapping_(mapping),
        thread_([this](std::stop_token stop) {
            std::unique_lock lock(timerMutex_);
            while (!stop.stop_requested()) {
                timer_.wait_for(lock, stop, std::chrono::seconds(12), [] { return false; });
                flush();
            }
        }) {}
    ~DeferredSync() {
        thread_.request_stop();
        thread_.join();
        flush();
    }
    void dirty() noexcept { dirty_.store(true); }
    void flush() {
        std::lock_guard flushing(flushMutex_);
        if (!dirty_.exchange(false)) return;
        std::shared_lock guard(mapping_);
        if (mdb_env_sync(env_,1) != MDB_SUCCESS) dirty();
    }
private:
    MDB_env* env_;
    std::shared_mutex& mapping_;
    std::atomic_bool dirty_{true};
    std::mutex timerMutex_, flushMutex_;
    std::condition_variable_any timer_;
    std::jthread thread_;
};
}
