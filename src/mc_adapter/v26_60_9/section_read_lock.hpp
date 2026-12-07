#pragma once

#include "mc/platform/threading/SpinLockImpl.h"
#include <thread>

namespace horizon::mc::v26_60_9 {
// The 26.60.9 SpinLockImpl only exports blocking lock(). Use its uncontended
// acquisition and re-entry rules, leaving a section for the next scan on contention.
class SectionReadLock {
public:
    explicit SectionReadLock(SpinLockImpl& lock) : lock_(lock) {
        static thread_local const auto thread = std::hash<std::thread::id>{}(std::this_thread::get_id());
        auto expected = static_cast<std::uint64_t>(lock_.mNoThreadId);
        if (thread == expected) return;
        if (lock_.mOwnerThread->compare_exchange_strong(expected, thread)) {
            lock_.mOwnerRefCount = 1;
            owns_ = true;
        } else if (expected == thread && lock_.mOwnerRefCount != 0xFFFFFFFEu) {
            lock_.mOwnerRefCount = static_cast<std::uint32_t>(lock_.mOwnerRefCount) + 1;
            owns_ = true;
        }
    }
    ~SectionReadLock() { release(); }
    void release() { if (owns_) { owns_ = false; lock_.unlock(); } }
    explicit operator bool() const noexcept { return owns_; }
    SectionReadLock(const SectionReadLock&) = delete;
    SectionReadLock& operator=(const SectionReadLock&) = delete;

private:
    SpinLockImpl& lock_;
    bool owns_{};
};
} // namespace horizon::mc::v26_60_9
