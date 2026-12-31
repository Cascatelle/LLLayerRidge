#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace horizon::mc::v26_60_9::pre_generation_detail {

// Cancellation may run under the renderer's target mutex. Leave all
// server-owned ticket and chunk cleanup to a tick or the shutdown callback.
template<class Job, class State>
void cancelAndForget(std::atomic<std::shared_ptr<Job>>& pending, State cancelled) noexcept {
    if (const auto job = pending.exchange({})) job->state.store(cancelled);
}

inline bool tryRetire(std::mutex& tickMutex, const auto& retire) {
    std::unique_lock lock(tickMutex, std::try_to_lock);
    return lock && retire();
}


struct RingOffset {
    int x;
    int z;
};

struct RingPosition {
    int radius;
    unsigned side;
    int step;
};

inline RingPosition locateOnRing(unsigned index) {
    if (!index) return {};
    const int radius = (static_cast<int>(std::sqrt(index)) + 1) / 2;
    const int sideLength = 2 * radius;
    const int withinRing = static_cast<int>(index) - (sideLength - 1) * (sideLength - 1);
    return {radius, static_cast<unsigned>(withinRing / sideLength), withinRing % sideLength};
}

constexpr RingOffset ringOffset(RingPosition position, unsigned firstSide) {
    const int r = position.radius;
    const int t = position.step;
    switch ((position.side + firstSide) % 4) {
    case 0: return {-r + t, -r};
    case 1: return {r, -r + t};
    case 2: return {r - t, r};
    default: return {-r, r - t};
    }
}

struct TicketRun {
    unsigned end;
    RingOffset last;
};

// 前提：index < total，且 limit 至少为 1 列。
inline TicketRun ticketRun(unsigned index, unsigned total, unsigned firstSide, unsigned limit) {
    auto position = locateOnRing(index);
    unsigned length = 1;
    if (index) {
        // 同一环下一条边的首个角点仍与当前边共线；最后一边则跳到外环。
        const auto remaining = static_cast<unsigned>(2 * position.radius - position.step);
        length = remaining + (position.side != 3);
    }
    length = std::min({length, total - index, limit});
    position.step += static_cast<int>(length - 1);
    return {index + length, ringOffset(position, firstSide)};
}

struct SystemMemorySample {
    std::uint64_t totalPhysBytes{};
    std::uint64_t availPhysBytes{};
    std::uint64_t totalCommitLimitBytes{};
    std::uint64_t availCommitBytes{};
    std::uint64_t processPrivateBytes{};
    unsigned memoryLoadPercent{};
};

// Hysteresis memory guard for large singleplayer Pre-Generation runs.
// Pauses chunk ticket creation before Bedrock's integrated server + LevelDB
// push 16 GB systems into massive Windows pagefile.sys expansion.
class MemoryPressureGuard {
public:
    static constexpr unsigned kPauseLoadPercent = 82;
    static constexpr unsigned kResumeLoadPercent = 74;
    static constexpr std::uint64_t kPauseMinAvailBytes = 2048ULL << 20;
    static constexpr std::uint64_t kResumeMinAvailBytes = 2560ULL << 20;

    [[nodiscard]] bool paused() const noexcept { return paused_; }

    void reset() noexcept { paused_ = false; }

    [[nodiscard]] bool update(const SystemMemorySample& sample) noexcept {
        if (sample.totalPhysBytes == 0) return paused_;
        const std::uint64_t usedCommit =
            sample.totalCommitLimitBytes >= sample.availCommitBytes
                ? (sample.totalCommitLimitBytes - sample.availCommitBytes)
                : 0ULL;
        const std::uint64_t pauseAvail = std::min(kPauseMinAvailBytes, sample.totalPhysBytes / 5);
        const std::uint64_t resumeAvail = std::min(kResumeMinAvailBytes, sample.totalPhysBytes / 4);
        const bool highLoad = sample.memoryLoadPercent >= kPauseLoadPercent;
        const bool lowAvail = sample.availPhysBytes < pauseAvail;
        // System commit > 115% of physical RAM means Windows is actively paging out to pagefile.sys.
        const bool highCommit = usedCommit > 0 && (usedCommit * 100ULL >= sample.totalPhysBytes * 115ULL);

        if (!paused_) {
            if (highLoad || lowAvail || highCommit) paused_ = true;
        } else {
            const bool loadOk = sample.memoryLoadPercent <= kResumeLoadPercent;
            const bool availOk = sample.availPhysBytes >= resumeAvail;
            const bool commitOk = usedCommit == 0 || (usedCommit * 100ULL <= sample.totalPhysBytes * 100ULL);
            if (loadOk && availOk && commitOk) paused_ = false;
        }
        return paused_;
    }

private:
    bool paused_{};
};

// Use smaller transient ticking areas on <=16 GiB machines so Bedrock's integrated
// server can unload generated chunks and compact LevelDB between batches.
constexpr unsigned recommendedTicketColumns(std::uint64_t totalPhysBytes) noexcept {
    if (totalPhysBytes > 0 && totalPhysBytes <= (18ULL << 30)) return 12;
    return 20;
}

} // namespace horizon::mc::v26_60_9::pre_generation_detail
