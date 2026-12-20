#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <array>
#include <atomic>

namespace horizon::rd::probe {

// Includes the call through to the host and any nested detours on that thread.
// Hot path uses plain relaxed stores + compiler barrier (zero LOCK instructions);
// detachment/load issues Win32 FlushProcessWriteBuffers() as an asymmetric barrier.
struct HookActivity {
    static constexpr unsigned kSlotCount = 64;
    struct alignas(64) Slot {
        std::atomic_uint count{};
        std::atomic_uint claimed{};
    };
    struct Counts {
        std::array<Slot, kSlotCount> slots;
        alignas(64) std::atomic_uint overflow{};
        unsigned load() const noexcept {
            FlushProcessWriteBuffers();
            unsigned total = overflow.load(std::memory_order_acquire);
            for (const auto& slot : slots) total += slot.count.load(std::memory_order_acquire);
            return total;
        }
        operator unsigned() const noexcept { return load(); }
    };
    static Counts active;
    inline static thread_local unsigned depth{};
    struct SlotLease {
        unsigned index{kSlotCount};
        SlotLease() noexcept {
            for (unsigned i = 0; i < kSlotCount; ++i) {
                unsigned expected = 0;
                if (active.slots[i].claimed.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
                    index = i;
                    return;
                }
            }
        }
        ~SlotLease() {
            if (index < kSlotCount) {
                active.slots[index].count.store(0, std::memory_order_release);
                active.slots[index].claimed.store(0, std::memory_order_release);
            }
        }
    };
    static unsigned localSlotIndex() noexcept {
        thread_local SlotLease lease;
        return lease.index;
    }
    HookActivity() noexcept {
        if (!depth++) {
            const unsigned idx = localSlotIndex();
            if (idx < kSlotCount) {
                active.slots[idx].count.store(1, std::memory_order_relaxed);
                std::atomic_signal_fence(std::memory_order_seq_cst);
            } else {
                active.overflow.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }
    ~HookActivity() {
        if (!--depth) {
            const unsigned idx = localSlotIndex();
            if (idx < kSlotCount) {
                std::atomic_signal_fence(std::memory_order_seq_cst);
                active.slots[idx].count.store(0, std::memory_order_relaxed);
            } else {
                active.overflow.fetch_sub(1, std::memory_order_release);
            }
        }
    }
    HookActivity(const HookActivity&) = delete;
    HookActivity& operator=(const HookActivity&) = delete;
};

inline HookActivity::Counts HookActivity::active{};

} // namespace horizon::rd::probe
