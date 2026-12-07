#pragma once

#include <atomic>
#include <array>

namespace horizon::rd::probe {

// Includes the call through to the host and any nested detours on that thread.
// Detachment checks the count while host threads are paused.
struct HookActivity {
    struct alignas(64) Slot { std::atomic_uint count{}; };
    struct Counts {
        std::array<Slot, 64> slots;
        unsigned load() const noexcept {
            unsigned total = 0;
            for (const auto& slot : slots) total += slot.count.load(std::memory_order_acquire);
            return total;
        }
        operator unsigned() const noexcept { return load(); }
    };
    static Counts active;
    inline static std::atomic_uint nextSlot{};
    inline static thread_local unsigned depth{};
    static Slot& localSlot() noexcept {
        thread_local const unsigned index = nextSlot.fetch_add(1, std::memory_order_relaxed) % 64;
        return active.slots[index];
    }
    HookActivity() noexcept { if (!depth++) localSlot().count.fetch_add(1, std::memory_order_acq_rel); }
    ~HookActivity() { if (!--depth) localSlot().count.fetch_sub(1, std::memory_order_release); }
    HookActivity(const HookActivity&) = delete;
    HookActivity& operator=(const HookActivity&) = delete;
};

inline HookActivity::Counts HookActivity::active{};

} // namespace horizon::rd::probe
