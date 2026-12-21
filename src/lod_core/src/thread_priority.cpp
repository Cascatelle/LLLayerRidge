#include "horizon/lod_core/thread_priority.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

namespace horizon {

void setCurrentThreadBelowNormal() noexcept {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

void setCurrentThreadNormal() noexcept {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
}

} // namespace horizon
