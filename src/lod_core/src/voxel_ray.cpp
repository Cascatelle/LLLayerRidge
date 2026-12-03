#include "horizon/lod_core/voxel_ray.hpp"

#include <algorithm>
#include <cmath>

namespace horizon::lod::v2 {

VoxelRayResult raycastVoxelNode(const VoxelNode& node, const VoxelRay& ray) {
    constexpr double inf = std::numeric_limits<double>::infinity();
    if (!(ray.maxDistance >= 0)) return {};

    double scale = 0;
    for (int axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(ray.origin[axis]) || !std::isfinite(ray.direction[axis])) return {};
        scale = std::max(scale, std::abs(ray.direction[axis]));
    }
    if (scale == 0) return {};

    const auto origin = blockOrigin(node.key);
    const double cellSize = 1 << node.key.lod;
    std::array<double, 3> min{}, direction{};
    std::array<int, 3> step{};
    for (int axis = 0; axis < 3; ++axis) {
        min[axis] = static_cast<double>(origin[axis]);
        direction[axis] = ray.direction[axis] / scale;
        step[axis] = (direction[axis] > 0) - (direction[axis] < 0);
    }
    const double worldPerT = std::sqrt(direction[0] * direction[0] + direction[1] * direction[1] +
                                       direction[2] * direction[2]);
    // Plane numbers increase along the ray (including for negative directions).
    const auto planeT = [&](int axis, int plane) {
        const auto gridPlane = step[axis] > 0 ? plane : kNodeSide - plane;
        return (min[axis] + gridPlane * cellSize - ray.origin[axis]) / direction[axis];
    };

    // Clip against the node's world-space AABB before visiting any cells.
    double t = 0;
    double exit = inf;
    for (int axis = 0; axis < 3; ++axis) {
        if (step[axis] == 0) {
            if (ray.origin[axis] < min[axis] || ray.origin[axis] >= min[axis] + kNodeSide * cellSize)
                return {};
        } else {
            t = std::max(t, planeT(axis, 0));
            exit = std::min(exit, planeT(axis, kNodeSide));
        }
    }
    if (!(t < exit)) return {}; // No positive-length overlap (e.g. a grazing corner).

    std::array<int, 3> cell{}, normal{}, along{};
    std::array<double, 3> next{};
    int entryAxis = -1;
    for (int axis = 0; axis < 3; ++axis) {
        if (step[axis] == 0) {
            const double local = std::floor(ray.origin[axis] / cellSize) - min[axis] / cellSize;
            cell[axis] = std::clamp(static_cast<int>(local), 0, kNodeSide - 1);
            next[axis] = inf;
            continue;
        }
        // Find the last plane at or before entry with the same crossing math as the DDA.
        // This avoids picking a zero-length side cell due to rounding an entry point.
        int low = 0, high = kNodeSide;
        while (high - low > 1) {
            const int mid = (low + high) / 2;
            if (planeT(axis, mid) <= t) low = mid;
            else high = mid;
        }
        along[axis] = low;
        cell[axis] = step[axis] > 0 ? low : kNodeSide - 1 - low;
        next[axis] = planeT(axis, high);
        if (entryAxis < 0 && planeT(axis, low) == t) entryAxis = axis;
    }
    if (entryAxis >= 0) normal[entryAxis] = -step[entryAxis];

    for (;;) {
        const double distance = t * worldPerT;
        if (!std::isfinite(distance) || distance > ray.maxDistance) return {};
        const auto& voxel = node.at(cell[0], cell[1], cell[2]);
        const auto coverage = voxel.coverage();
        if (coverage == Coverage::Occupied)
            return {VoxelRayStatus::Hit, distance, cell, normal, voxel};
        if (coverage != Coverage::KnownAir || voxel.partial)
            return {VoxelRayStatus::Unknown, distance, cell, normal, voxel};

        t = std::min({next[0], next[1], next[2]});
        if (!(t < exit)) return {};
        normal = {};
        bool entered = false;
        for (int axis = 0; axis < 3; ++axis) {
            if (next[axis] != t) continue;
            if (!entered) {
                normal[axis] = -step[axis];
                entered = true;
            }
            // Skip equal-time planes together; only cells with an interval are visited.
            do {
                cell[axis] += step[axis];
                next[axis] = planeT(axis, ++along[axis] + 1);
            } while (next[axis] == t);
        }
    }
}

} // namespace horizon::lod::v2
