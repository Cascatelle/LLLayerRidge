#pragma once

#include "horizon/lod_core/types.hpp"

#include <unordered_set>

namespace horizon::lod {

enum class TileSlotState : std::uint8_t { Empty, Queued, CpuReady, UploadPending, GpuReady };

class TileSlot {
public:
    [[nodiscard]] TileSlotState state() const noexcept { return state_; }
    [[nodiscard]] bool advance(TileSlotState expected, TileSlotState next) noexcept;
    void reset() noexcept { state_ = TileSlotState::Empty; }

private:
    TileSlotState state_{TileSlotState::Empty};
};

struct SchedulerSettings {
    float splitPx{2.0F};
    float mergePx{1.25F};
};

struct TileSelection {
    std::vector<TileKey> visible;
    std::vector<TileKey> requested;
};

[[nodiscard]] double projectedErrorPixels(
    double geometricErrorBlocks, double distanceBlocks, double viewportHeight, double verticalFovRadians);

class LodScheduler {
public:
    using ScreenError = std::function<double(const TileKey&)>;
    using LookupState = std::function<TileSlotState(const TileKey&)>;

    explicit LodScheduler(SchedulerSettings settings = {});
    [[nodiscard]] bool wantsSplit(double errorPx, bool previouslySplit) const noexcept;

    // Roots form a disjoint, already balanced cut. Query functions see one residency snapshot.
    // Cache resident ancestors of visible tiles so that they remain available for fallback.
    [[nodiscard]] TileSelection select(std::span<const TileKey> roots,
                                       const ScreenError& error, const LookupState& state);

private:
    SchedulerSettings settings_;
    std::unordered_set<TileKey> splitIntent_;
};

} // namespace horizon::lod
