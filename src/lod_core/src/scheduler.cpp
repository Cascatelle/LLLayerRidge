#include "horizon/lod_core/scheduler.hpp"

#include "tile_util.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace horizon::lod {
namespace {

using TileSet = std::unordered_set<TileKey>;

TileKey atCoarserLevel(const TileKey& key, std::int64_t x, std::int64_t z, std::uint8_t lod) {
    const auto scale = std::int64_t{1} << (lod - key.lod);
    return {key.worldHash, key.dimension, lod, static_cast<std::int32_t>(detail::floorDiv(x, scale)),
            static_cast<std::int32_t>(detail::floorDiv(z, scale))};
}

std::array<std::optional<TileKey>, 4> coarserNeighbors(const TileSet& cut, const TileKey& key) {
    constexpr std::array<std::array<int, 2>, 4> offsets{{{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
    std::array<std::optional<TileKey>, 4> result{};
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        const auto x = static_cast<std::int64_t>(key.tileX) + offsets[i][0];
        const auto z = static_cast<std::int64_t>(key.tileZ) + offsets[i][1];
        for (auto lod = static_cast<std::uint8_t>(key.lod + 1); lod <= kMaxLod; ++lod) {
            const auto neighbor = atCoarserLevel(key, x, z, lod);
            if (cut.contains(neighbor)) {
                result[i] = neighbor;
                break;
            }
        }
    }
    return result;
}

std::optional<std::array<TileKey, 4>> childrenOf(const TileKey& key) {
    const auto x = static_cast<std::int64_t>(key.tileX) * 2;
    const auto z = static_cast<std::int64_t>(key.tileZ) * 2;
    constexpr auto min = std::numeric_limits<std::int32_t>::min();
    constexpr auto max = std::numeric_limits<std::int32_t>::max();
    if (key.lod == 0 || x < min || x + 1 > max || z < min || z + 1 > max) {
        return std::nullopt;
    }
    std::array<TileKey, 4> children{};
    for (std::size_t i = 0; i < children.size(); ++i) {
        children[i] = {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod - 1),
                       static_cast<std::int32_t>(x + static_cast<int>(i % 2)),
                       static_cast<std::int32_t>(z + static_cast<int>(i / 2))};
    }
    return children;
}

struct Split {
    TileKey parent;
    std::array<TileKey, 4> children;
};

bool planSplit(const TileSet& cut, const TileKey& parent, const LodScheduler::LookupState& state,
               TileSet& requested, std::vector<Split>& plan) {
    if (std::ranges::find(plan, parent, &Split::parent) != plan.end()) {
        return true;
    }
    const auto children = childrenOf(parent);
    if (!children) {
        return false;
    }
    bool ready = true;
    for (const auto& child : *children) {
        const auto slot = state(child);
        if (slot == TileSlotState::Empty) {
            requested.insert(child);
        }
        ready = ready && slot == TileSlotState::GpuReady;
    }
    // Plan dependencies up the level hierarchy before editing the visible cut.
    for (const auto& neighbor : coarserNeighbors(cut, parent)) {
        if (neighbor && !planSplit(cut, *neighbor, state, requested, plan)) {
            ready = false;
        }
    }
    if (ready) {
        plan.push_back({parent, *children});
    }
    return ready;
}

void validateRoots(const TileSet& roots) {
    for (const auto& key : roots) {
        if (key.lod > kMaxLod) {
            throw std::out_of_range("Invalid scheduler root LOD");
        }
        for (auto lod = static_cast<std::uint8_t>(key.lod + 1); lod <= kMaxLod; ++lod) {
            if (roots.contains(atCoarserLevel(key, key.tileX, key.tileZ, lod))) {
                throw std::invalid_argument("Scheduler roots overlap");
            }
        }
        for (const auto& neighbor : coarserNeighbors(roots, key)) {
            if (neighbor && neighbor->lod > key.lod + 1) {
                throw std::invalid_argument("Scheduler roots must be balanced");
            }
        }
    }
}

std::vector<TileKey> sortedKeys(const TileSet& keys) {
    std::vector<TileKey> result(keys.begin(), keys.end());
    std::ranges::sort(result, [](const TileKey& a, const TileKey& b) {
        return std::tie(a.worldHash, a.dimension, a.lod, a.tileZ, a.tileX)
             < std::tie(b.worldHash, b.dimension, b.lod, b.tileZ, b.tileX);
    });
    return result;
}

} // namespace

bool TileSlot::advance(TileSlotState expected, TileSlotState next) noexcept {
    if (state_ != expected || state_ == TileSlotState::GpuReady ||
        static_cast<int>(next) != static_cast<int>(state_) + 1) {
        return false;
    }
    state_ = next;
    return true;
}

double projectedErrorPixels(double geometricErrorBlocks, double distanceBlocks,
                            double viewportHeight, double verticalFovRadians) {
    if (!std::isfinite(geometricErrorBlocks) || geometricErrorBlocks < 0.0 ||
        !std::isfinite(distanceBlocks) || distanceBlocks < 0.0 ||
        !std::isfinite(viewportHeight) || viewportHeight <= 0.0 ||
        !(verticalFovRadians > 0.0 && verticalFovRadians < std::numbers::pi)) {
        throw std::invalid_argument("Invalid projected error inputs");
    }
    if (geometricErrorBlocks == 0.0) {
        return 0.0;
    }
    if (distanceBlocks == 0.0) {
        return std::numeric_limits<double>::infinity();
    }
    return (geometricErrorBlocks / distanceBlocks) * (viewportHeight * 0.5 / std::tan(verticalFovRadians * 0.5));
}

LodScheduler::LodScheduler(SchedulerSettings settings) : settings_(settings) {
    if (!std::isfinite(settings_.splitPx) || settings_.splitPx <= settings_.mergePx ||
        !(settings_.mergePx >= 0.0F)) {
        throw std::invalid_argument("Invalid LOD hysteresis thresholds");
    }
}

bool LodScheduler::wantsSplit(double errorPx, bool previouslySplit) const noexcept {
    return previouslySplit ? errorPx > settings_.mergePx : errorPx >= settings_.splitPx;
}

TileSelection LodScheduler::select(std::span<const TileKey> roots,
                                  const ScreenError& error, const LookupState& state) {
    const TileSet rootSet(roots.begin(), roots.end());
    validateRoots(rootSet);
    TileSet cut;
    TileSet requested;
    TileSet nextIntent;
    for (const auto& root : rootSet) {
        const auto slot = state(root);
        if (slot == TileSlotState::GpuReady) {
            cut.insert(root);
        } else if (slot == TileSlotState::Empty) {
            requested.insert(root);
        }
    }
    auto agenda = sortedKeys(cut);
    std::vector<Split> plan;
    for (std::size_t i = 0; i < agenda.size(); ++i) {
        const auto key = agenda[i];
        if (key.lod == 0 || !wantsSplit(error(key), splitIntent_.contains(key))) {
            continue;
        }
        nextIntent.insert(key);
        if (!cut.contains(key)) {
            continue;
        }
        plan.clear();
        if (planSplit(cut, key, state, requested, plan)) {
            for (const auto& split : plan) {
                cut.erase(split.parent);
                cut.insert(split.children.begin(), split.children.end());
                agenda.insert(agenda.end(), split.children.begin(), split.children.end());
            }
        }
    }
    splitIntent_ = std::move(nextIntent);
    return {sortedKeys(cut), sortedKeys(requested)};
}

} // namespace horizon::lod
