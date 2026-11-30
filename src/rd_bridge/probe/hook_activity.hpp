#pragma once

#include <atomic>

namespace horizon::rd::probe {

// Includes the call through to the host and any nested detours on that thread.
// Detachment checks the count while host threads are paused.
struct HookActivity {
    inline static std::atomic_uint active{};
    inline static thread_local unsigned depth{};
    HookActivity() noexcept { if (!depth++) ++active; }
    ~HookActivity() { if (!--depth) --active; }
    HookActivity(const HookActivity&) = delete;
    HookActivity& operator=(const HookActivity&) = delete;
};

} // namespace horizon::rd::probe
