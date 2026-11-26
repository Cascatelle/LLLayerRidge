#include "horizon/lod_engine/lod_scheduler.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <unordered_map>

namespace horizon::lod_engine {
namespace {

constexpr std::uint8_t kCoarsestLod = 4;

lod::TileKey ancestorAt(lod::TileKey key, std::uint8_t level) {
    const auto align = [](int value, int scale) { return value / scale - (value % scale < 0 ? 1 : 0); };
    const auto scale = 1 << (level - key.lod);
    return {key.worldHash, key.dimension, level, align(key.tileX, scale), align(key.tileZ, scale)};
}

double distanceToTile(const lod::TileKey& tile, const Camera& camera) {
    const auto size = static_cast<double>(lod::tileBlockSize(tile.lod));
    const auto x = size * tile.tileX;
    const auto z = size * tile.tileZ;
    return std::max({x - camera.x, camera.x - (x + size), z - camera.z, camera.z - (z + size), 0.0});
}

bool insideVanilla(const lod::TileKey& key, const Camera& camera, const LoadedChunks& loaded) {
    const auto size = static_cast<double>(lod::tileBlockSize(0));
    const auto dx = std::abs((key.tileX + 0.5) * size - camera.x);
    const auto dz = std::abs((key.tileZ + 0.5) * size - camera.z);
    if (std::hypot(dx, dz) + size * std::sqrt(0.5) >= camera.vanillaRenderDistanceBlocks - 16.0) return false;
    for (int z = 0; z < 2; ++z) {
        for (int x = 0; x < 2; ++x) {
            if (!loaded.contains({key.tileX * 2 + x, key.tileZ * 2 + z})) return false;
        }
    }
    return true;
}

} // namespace

std::vector<lod::TileKey> LodScheduler::select(const Camera& camera, std::uint64_t worldHash,
    unsigned radiusChunks, std::size_t limit, const LoadedChunks& loaded, const TileKeys& available) const {
    std::vector<lod::TileKey> result;
    if (!std::isfinite(camera.x) || !std::isfinite(camera.z) || std::abs(camera.x) >= 1.0e9 ||
        std::abs(camera.z) >= 1.0e9 || limit == 0 || available.empty()) return result;
    const auto radius = static_cast<double>(std::clamp(radiusChunks, 16U, 256U)) * 16.0;
    const double vanilla = std::isfinite(camera.vanillaRenderDistanceBlocks) ?
        std::max(0.0F, camera.vanillaRenderDistanceBlocks) : 0.0F;
    const auto refineDistance = vanilla + 32.0;
    const auto nearEdge = std::clamp(refineDistance, radius / 16.0, radius * 0.65);

    const auto visit = [&](auto&& self, lod::TileKey key) -> bool {
        if (key.lod == 0 && insideVanilla(key, camera, loaded)) return true;
        const bool exists = available.contains(key);
        const auto ideal = std::ldexp(radius, static_cast<int>(key.lod) - 5);
        const auto inner = nearEdge + (ideal - radius / 16.0) * (radius - nearEdge) / (radius * 15.0 / 16.0);
        const bool refine = key.lod > 0 && (!exists || distanceToTile(key, camera) < std::max(inner, refineDistance));
        if (refine) {
            bool anyChildCovered = false;
            for (int z = 0; z < 2; ++z) {
                for (int x = 0; x < 2; ++x) {
                    auto child = key;
                    --child.lod;
                    child.tileX = key.tileX * 2 + x;
                    child.tileZ = key.tileZ * 2 + z;
                    if (self(self, child)) anyChildCovered = true;
                }
            }
            if (anyChildCovered) return true;
        }
        if (exists) result.push_back(key);
        return exists;
    };

    const auto rootSize = static_cast<double>(lod::tileBlockSize(kCoarsestLod));
    const auto rootAt = [&](double block) { return static_cast<std::int32_t>(std::floor(block / rootSize)); };
    for (auto z = rootAt(camera.z - radius); z <= rootAt(camera.z + radius); ++z) {
        for (auto x = rootAt(camera.x - radius); x <= rootAt(camera.x + radius); ++x) {
            visit(visit, {worldHash, camera.dimension, kCoarsestLod, x, z});
        }
    }
    const auto closer = [&](const auto& a, const auto& b) {
        return std::tuple{distanceToTile(a, camera), a.lod, a.tileZ, a.tileX} <
               std::tuple{distanceToTile(b, camera), b.lod, b.tileZ, b.tileX};
    };
    if (result.size() > limit) {
        // Use the available parents to keep coverage before evicting by distance.
        TileKeys cut(result.begin(), result.end());
        for (std::uint8_t level = 1; level <= kCoarsestLod && cut.size() > limit; ++level) {
            std::unordered_map<lod::TileKey, std::vector<lod::TileKey>> groups;
            for (const auto& tile : cut) {
                if (tile.lod >= level) continue;
                const auto parent = ancestorAt(tile, level);
                if (distanceToTile(parent, camera) >= refineDistance && available.contains(parent)) {
                    groups[parent].push_back(tile);
                }
            }
            std::vector<lod::TileKey> parents;
            for (const auto& [parent, children] : groups) {
                // Do not refill vanilla-suppressed or unexplored holes when enforcing the budget.
                int covered = 0;
                for (const auto& child : children) covered += 1 << (2 * child.lod);
                if (covered == (1 << (2 * level))) parents.push_back(parent);
            }
            std::ranges::sort(parents, [&](const auto& a, const auto& b) { return closer(b, a); });
            for (const auto& parent : parents) {
                for (const auto& child : groups.at(parent)) cut.erase(child);
                cut.insert(parent);
                if (cut.size() <= limit) break;
            }
        }
        result.assign(cut.begin(), cut.end());
    }
    std::ranges::sort(result, closer);
    if (result.size() > limit) result.resize(limit);
    return result;
}

} // namespace horizon::lod_engine
