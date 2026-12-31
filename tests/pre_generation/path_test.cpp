#include "../../src/mc_adapter/v26_60_9/pre_generation_path.hpp"
#include "../../src/mc_adapter/v26_60_9/section_read_lock.hpp"

#include <array>
#include <cstdlib>
#include <limits>
#include <iostream>
#include <latch>

namespace {
using namespace horizon::mc::v26_60_9::pre_generation_detail;

constexpr unsigned kTicketLimit = 20; // 生产路径每张临时票据的最大列数。
constexpr unsigned kExhaustiveRadius = 128; // 默认视距：验证每个起点。
constexpr unsigned kMaxRadius = 4096; // 生产支持的最大半径。

RingOffset previousTarget(unsigned index, unsigned firstSide) {
    if (!index) return {};
    const int r = (static_cast<int>(std::sqrt(index)) + 1) / 2;
    const int side = 2 * r;
    const int offset = static_cast<int>(index) - (side - 1) * (side - 1);
    const int t = offset % side;
    switch ((offset / side + firstSide) % 4) {
    case 0: return {-r + t, -r};
    case 1: return {r, -r + t};
    case 2: return {r - t, r};
    default: return {-r, r - t};
    }
}

TicketRun previousRun(unsigned index, unsigned total, unsigned firstSide, unsigned limit) {
    const auto start = previousTarget(index, firstSide);
    auto previous = start;
    unsigned end = index + 1;
    for (; end < std::min(total, index + limit); ++end) {
        const auto p = previousTarget(end, firstSide);
        if ((p.x != start.x && p.z != start.z) || std::abs(p.x - previous.x) + std::abs(p.z - previous.z) != 1) break;
        previous = p;
    }
    return {end, previous};
}

constexpr unsigned area(unsigned radius) {
    const auto width = 2 * radius + 1;
    return width * width;
}

void verify(unsigned index, unsigned total, unsigned firstSide, unsigned limit = kTicketLimit) {
    const auto target = ringOffset(locateOnRing(index), firstSide);
    const auto reference = previousTarget(index, firstSide);
    if (target.x != reference.x || target.z != reference.z) std::abort();

    const auto run = ticketRun(index, total, firstSide, limit);
    const auto expected = previousRun(index, total, firstSide, limit);
    if (run.end != expected.end || run.last.x != expected.last.x || run.last.z != expected.last.z) std::abort();
}

void verifyNearCorners(unsigned radius, unsigned firstSide) {
    const unsigned start = area(radius - 1);
    const unsigned total = area(radius);
    for (unsigned side = 1; side <= 4; ++side) {
        const unsigned corner = start + side * 2 * radius;
        for (unsigned i = std::max(start, corner - std::min(corner, kTicketLimit)); i < corner; ++i) {
            verify(i, total, firstSide);
            // 允许探测下一环时，最后一条边也不能跨环。
            if (radius < kMaxRadius) verify(i, area(radius + 1), firstSide);
        }
        if (corner < total) verify(corner, total, firstSide);
    }
}
struct MockSectionLock {
    const std::uint64_t mNoThreadId;
    std::uint32_t mOwnerRefCount{};
    std::atomic_uint64_t owner;
    std::atomic_uint64_t* mOwnerThread{&owner};

    explicit MockSectionLock(std::uint64_t empty) : mNoThreadId(empty), owner(empty) {}
    void unlock() { if (--mOwnerRefCount == 0) owner.store(mNoThreadId); }
};

void verifyHostLockAndRetirement() {
    using horizon::mc::v26_60_9::SectionReadGuard;
    const auto empty = std::hash<std::thread::id>{}(std::thread::id{});
    MockSectionLock incompatible(empty ^ 1u);
    {
        SectionReadGuard guard(incompatible);
        if (guard || incompatible.owner != incompatible.mNoThreadId || incompatible.mOwnerRefCount) std::abort();
    }
    MockSectionLock lock(empty);
    {
        SectionReadGuard first(lock);
        if (!first || lock.mOwnerRefCount != 1) std::abort();
        {
            SectionReadGuard recursive(lock);
            if (!recursive || lock.mOwnerRefCount != 2) std::abort();
            std::jthread other([&] {
                SectionReadGuard contested(lock);
                if (contested) std::abort();
            });
        }
        if (lock.mOwnerRefCount != 1) std::abort();
        first.release();
    }
    if (lock.mOwnerRefCount || lock.owner != empty) std::abort();

    enum class State { Running, Cancelled };
    struct Job { std::atomic<State> state{State::Running}; };
    std::mutex tickMutex;
    std::atomic<std::shared_ptr<Job>> pending{std::make_shared<Job>()};
    std::latch entered(1), resume(1);
    bool active = true;
    std::jthread tick([&] {
        std::lock_guard guard(tickMutex);
        const auto current = pending.load();
        entered.count_down();
        resume.wait();
        if (current->state != State::Cancelled || pending.load()) std::abort();
        active = false;
    });
    entered.wait();
    cancelAndForget(pending, State::Cancelled);
    if (pending.load() || tryRetire(tickMutex, [] { std::abort(); return true; })) std::abort();
    resume.count_down();
    tick.join();
    if (!tryRetire(tickMutex, [&] { return !active; })) std::abort();
    std::cout << "PASS section lock ABI, recursion and contention; cancellation while a tick is active and safe retirement\n";
}

} // namespace

int main() {
    verifyHostLockAndRetirement();
    constexpr std::array rotations{0u, 1u, 2u, 3u, std::numeric_limits<unsigned>::max()};
    for (unsigned side : rotations) {
        verify(0, area(0), side);
        for (unsigned i = 0; i < area(kExhaustiveRadius); ++i) {
            verify(i, area(kExhaustiveRadius), side);
            verify(i, i + 1, side);
            verify(i, area(kExhaustiveRadius), side, 1);
        }
        for (unsigned radius = 1; radius <= kMaxRadius; ++radius) {
            verifyNearCorners(radius, side);
        }
    }

    // MemoryPressureGuard & 16 GiB ticket sizing regression tests.
    constexpr std::uint64_t kGiB = 1ULL << 30;
    if (recommendedTicketColumns(16 * kGiB) != 12 || recommendedTicketColumns(32 * kGiB) != 20 ||
        recommendedTicketColumns(0) != 20) {
        std::abort();
    }
    MemoryPressureGuard guard;
    SystemMemorySample healthy{16 * kGiB, 6 * kGiB, 32 * kGiB, 20 * kGiB, 2 * kGiB, 62};
    if (guard.update(healthy)) std::abort();
    // High physical memory load triggers pause.
    SystemMemorySample highLoad{16 * kGiB, 2800ULL << 20, 32 * kGiB, 18 * kGiB, 4 * kGiB, 83};
    if (!guard.update(highLoad)) std::abort();
    // Hysteresis: 78% load stays paused until load <= 74% & avail >= 2560 MiB & commit <= 100% phys.
    SystemMemorySample midRecovery{16 * kGiB, 3500ULL << 20, 32 * kGiB, 17 * kGiB, 3 * kGiB, 78};
    if (!guard.update(midRecovery)) std::abort();
    // Commit charge still >100% phys (pagefile still heavy) keeps paused even if RAM load dropped.
    SystemMemorySample commitStillHigh{16 * kGiB, 4 * kGiB, 40 * kGiB, 22 * kGiB, 3 * kGiB, 70};
    if (!guard.update(commitStillHigh)) std::abort();
    // Full recovery resumes pre-generation.
    if (guard.update(healthy)) std::abort();
    // Pure commit/pagefile runaway (>115% phys) triggers pause even when RAM load looks moderate.
    SystemMemorySample pagefileRunaway{16 * kGiB, 5 * kGiB, 64 * kGiB, 44 * kGiB, 4 * kGiB, 70};
    if (!guard.update(pagefileRunaway)) std::abort();
}
