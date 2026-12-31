#pragma once

#include <cstdint>
#include <functional>
#include <thread>

class SpinLockImpl;

namespace horizon::mc::v26_60_9 {
// The 26.60.9 SpinLockImpl only exports blocking lock(). Use its uncontended
// acquisition and re-entry rules, leaving a section for the next scan on contention.
template<class Lock>
class SectionReadGuard {
public:
    explicit SectionReadGuard(Lock& lock) : lock_(lock) {
        static thread_local const auto thread = std::hash<std::thread::id>{}(std::this_thread::get_id());
        auto expected = static_cast<std::uint64_t>(lock_.mNoThreadId);
        static const auto empty = std::hash<std::thread::id>{}(std::thread::id{});
        // The sentinel is immutable. Validate before touching the owner or recursion count.
        if (expected != empty || thread == expected) return;
        if (lock_.mOwnerThread->compare_exchange_strong(expected, thread)) {
            lock_.mOwnerRefCount = 1;
            owns_ = true;
        } else if (expected == thread && lock_.mOwnerRefCount != 0xFFFFFFFEu) {
            lock_.mOwnerRefCount = static_cast<std::uint32_t>(lock_.mOwnerRefCount) + 1;
            owns_ = true;
        }
    }
    ~SectionReadGuard() { release(); }
    void release() { if (owns_) { owns_ = false; lock_.unlock(); } }
    explicit operator bool() const noexcept { return owns_; }
    SectionReadGuard(const SectionReadGuard&) = delete;
    SectionReadGuard& operator=(const SectionReadGuard&) = delete;

private:
    Lock& lock_;
    bool owns_{};
};
using SectionReadLock = SectionReadGuard<SpinLockImpl>;
} // namespace horizon::mc::v26_60_9
