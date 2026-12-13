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

double distanceToTile(const lod::TileKey& tile, const Camera& camera, bool radial = false) {
    const auto size = static_cast<double>(lod::tileBlockSize(tile.lod));
    const auto x = size * tile.tileX;
    const auto z = size * tile.tileZ;
    const auto dx = std::max({x - camera.x, camera.x - (x + size), 0.0});
    const auto dz = std::max({z - camera.z, camera.z - (z + size), 0.0});
    return radial ? std::hypot(dx,dz) : std::max(dx,dz);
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

std::vector<lod::TileKey> LodScheduler::initialCover(const Camera& camera,
        std::span<const lod::TileKey> selected, const TileKeys& available) const {
    std::unordered_map<lod::TileKey, unsigned> covered;
    for (const auto& tile : selected) {
        const unsigned area = 1u << (2 * tile.lod);
        for (auto parent = tile; parent.lod <= kCoarsestLod; parent = ancestorAt(parent, parent.lod + 1))
            covered[parent] += area;
    }
    TileKeys visited;
    std::vector<lod::TileKey> cover;
    for (const auto& tile : selected) {
        auto candidate = tile;
        for (auto level = kCoarsestLod; level > tile.lod; --level) {
            const auto parent = ancestorAt(tile, level);
            if (covered.at(parent) == (1u << (2 * level)) && available.contains(parent) &&
                distanceToTile(parent, camera,true) >= camera.vanillaRenderDistanceBlocks) {
                candidate = parent;
                break;
            }
        }
        if (candidate.lod && distanceToTile(candidate, camera,true) >= camera.vanillaRenderDistanceBlocks &&
            visited.insert(candidate).second) cover.push_back(candidate);
    }
    return cover;
}

std::vector<lod::TileKey> LodScheduler::select(const Camera& camera, std::uint64_t worldHash,
    unsigned radiusChunks, std::size_t limit, const LoadedChunks& loaded, const TileKeys& available,
    const TileKeys& detailedParents) const {
    std::vector<lod::TileKey> result;
    if (!std::isfinite(camera.x) || !std::isfinite(camera.z) || std::abs(camera.x) >= 1.0e9 ||
        std::abs(camera.z) >= 1.0e9 || limit == 0 || available.empty()) return result;
    const auto radius = static_cast<double>(std::clamp(radiusChunks, 16U, 256U)) * 16.0;
    const double vanilla = std::isfinite(camera.vanillaRenderDistanceBlocks) ?
        std::max(0.0F, camera.vanillaRenderDistanceBlocks) : 0.0F;
    // The native color buffer supplies detail in the overlap. Retain continuous
    // depth there without forcing block-resolution meshes across a huge native radius.
    const auto refineDistance = (camera.continuousSurface ? std::min(vanilla, 256.0) : vanilla) + 32.0;
    const auto nearEdge = std::clamp(std::min(refineDistance, 288.0), radius / 16.0, radius * 0.65);
    // A coarse cell should cover at most 1/256 of the picture height. The clip-space
    // projection spans two units vertically. The existing tile budget still caps this cut.
    const auto focal = std::clamp(camera.verticalProjectionScale, 0.0F, 32.0F);
    const double forwardLength = std::hypot(camera.forwardX, camera.forwardZ);
    const bool directionalZoom = focal > 3.0F;
    const double length = std::hypot(forwardLength, double(camera.forwardY));
    const double fx = length ? camera.forwardX / length : 0, fz = length ? camera.forwardZ / length : 0;
    const double fy = length ? camera.forwardY / length : -1;
    const double rightX = forwardLength ? camera.forwardZ / forwardLength : 1;
    const double rightZ = forwardLength ? -camera.forwardX / forwardLength : 0;
    const auto inFocus = [&](const lod::TileKey& key) {
        if (!directionalZoom) return true;
        const auto size = static_cast<double>(lod::tileBlockSize(key.lod));
        const auto x = (key.tileX + 0.5) * size - camera.x;
        const auto z = (key.tileZ + 0.5) * size - camera.z;
        const double halfY = (double(camera.maxY) - camera.minY) * 0.5;
        const double y = camera.minY + halfY - camera.y;
        // Test the positive support point of the tile's vertical prism against each frustum plane.
        const auto intersects = [&](double nx, double ny, double nz) {
            return nx*x + ny*y + nz*z + (std::abs(nx)+std::abs(nz))*size*0.5 + std::abs(ny)*halfY >= 0;
        };
        const double w = std::clamp(camera.aspectRatio, 0.5F, 4.0F) / focal, h = 1.0 / focal;
        const double upX = fy*rightZ, upY = fz*rightX-fx*rightZ, upZ = -fy*rightX;
        return intersects(fx,fy,fz) &&
            intersects(w*fx+rightX,w*fy,w*fz+rightZ) && intersects(w*fx-rightX,w*fy,w*fz-rightZ) &&
            intersects(h*fx+upX,h*fy+upY,h*fz+upZ) && intersects(h*fx-upX,h*fy-upY,h*fz-upZ);
    };

    struct Coverage { bool missing{}, native{}; };
    const auto visit = [&](auto&& self, lod::TileKey key) -> Coverage {
        if (distanceToTile(key, camera) >= radius) return {};
        if (!camera.continuousSurface && key.lod == 0 && insideVanilla(key, camera, loaded)) return {.native = true};
        const bool exists = available.contains(key);
        const auto ideal = std::ldexp(radius, static_cast<int>(key.lod) - 5);
        const auto inner = nearEdge + (ideal - radius / 16.0) * (radius - nearEdge) / (radius * 15.0 / 16.0);
        const bool focus = inFocus(key);
        const double projected = focus ? focal : 1.5;
        const double detailDistance = std::ldexp(128.0 * projected, key.lod);
        const double featureRange = detailedParents.contains(key) && focus ?
            std::min(radius, 384.0 * std::clamp(projected, 1.0, 4.0)) : 0;
        const bool refine = key.lod > 0 && (!exists || distanceToTile(key,camera,true) < refineDistance ||
            distanceToTile(key, camera) < std::max({inner, detailDistance, featureRange}));
        if (refine) {
            const auto firstChild = result.size();
            Coverage coverage;
            for (int z = 0; z < 2; ++z) {
                for (int x = 0; x < 2; ++x) {
                    auto child = key;
                    --child.lod;
                    child.tileX = key.tileX * 2 + x;
                    child.tileZ = key.tileZ * 2 + z;
                    const auto childCoverage = self(self, child);
                    coverage.missing |= childCoverage.missing;
                    coverage.native |= childCoverage.native;
                }
            }
            // 父页不能只补一个象限。保留原版接管的区域，否则让父页替代不完整的细化结果。
            if (!coverage.missing || !exists || coverage.native) return coverage;
            result.resize(firstChild);
        }
        if (exists) result.push_back(key);
        return {.missing = !exists};
    };

    const auto rootSize = static_cast<double>(lod::tileBlockSize(kCoarsestLod));
    const auto rootAt = [&](double block) { return static_cast<std::int32_t>(std::floor(block / rootSize)); };
    for (auto z = rootAt(camera.z - radius); z <= rootAt(camera.z + radius); ++z) {
        for (auto x = rootAt(camera.x - radius); x <= rootAt(camera.x + radius); ++x) {
            visit(visit, {worldHash, camera.dimension, kCoarsestLod, x, z});
        }
    }
    const auto closer = [&](const auto& a, const auto& b) {
        const auto priority = [&](const lod::TileKey& tile) {
            const auto distance = distanceToTile(tile, camera);
            return std::tuple{directionalZoom && distance > refineDistance && !inFocus(tile),
                              distance, tile.lod, tile.tileZ, tile.tileX};
        };
        return priority(a) < priority(b);
    };
    if (result.size() > limit) {
        // Use the available parents to keep coverage before evicting by distance.
        TileKeys cut(result.begin(), result.end());
        for (std::uint8_t level = 1; level <= kCoarsestLod && cut.size() > limit; ++level) {
            std::unordered_map<lod::TileKey, std::vector<lod::TileKey>> groups;
            for (const auto& tile : cut) {
                if (tile.lod >= level) continue;
                const auto parent = ancestorAt(tile, level);
                if (distanceToTile(parent, camera,true) >= std::min(refineDistance,288.0) && available.contains(parent)) {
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
            std::ranges::sort(parents, [&](const auto& a, const auto& b) {
                return closer(b, a);
            });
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
    // Balance mixed edges when the cache and budget can represent a complete
    // replacement. A missing child must never punch a new hole in the cut.
    TileKeys cut(result.begin(),result.end());
    const auto childrenOf = [](lod::TileKey parent) {
        std::array<lod::TileKey,4> children;
        for (int i=0;i<4;++i) children[i] = {parent.worldHash,parent.dimension,
            std::uint8_t(parent.lod-1),parent.tileX*2+i%2,parent.tileZ*2+i/2};
        return children;
    };
    for (unsigned round=0; round<kCoarsestLod; ++round) {
        bool changed = false;
        for (const auto& fine : result) {
            if (fine.lod+1 >= kCoarsestLod || !cut.contains(fine)) continue;
            for (const auto [dx,dz] : {std::pair{-1,0}, {1,0}, {0,-1}, {0,1}}) {
                auto adjacent = fine;
                adjacent.tileX += dx;
                adjacent.tileZ += dz;
                auto coarse = ancestorAt(adjacent,fine.lod+2);
                while (!cut.contains(coarse) && coarse.lod < kCoarsestLod)
                    coarse = ancestorAt(coarse,coarse.lod+1);
                if (!cut.contains(coarse)) continue;
                const auto children = childrenOf(coarse);
                if (cut.size()+3 <= limit && std::ranges::all_of(children,[&](auto k){return available.contains(k);})) {
                    cut.erase(coarse);
                    cut.insert(children.begin(),children.end());
                    changed = true;
                } else {
                    const auto parent = ancestorAt(fine,fine.lod+1);
                    if (distanceToTile(parent,camera,true) < std::min(refineDistance,288.0) || !available.contains(parent)) continue;
                    const auto siblings = childrenOf(parent);
                    if (!std::ranges::all_of(siblings,[&](auto k){return cut.contains(k);})) continue;
                    for (const auto& k : siblings) cut.erase(k);
                    cut.insert(parent);
                    changed = true;
                    break;
                }
            }
        }
        if (!changed) break;
        result.assign(cut.begin(),cut.end());
        std::ranges::sort(result,closer);
    }
    return result;
}

} // namespace horizon::lod_engine
