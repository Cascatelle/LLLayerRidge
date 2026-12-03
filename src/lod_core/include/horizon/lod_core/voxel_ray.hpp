#pragma once

#include "horizon/lod_core/voxel_node.hpp"

#include <limits>

namespace horizon::lod::v2 {

struct VoxelRay {
    std::array<double, 3> origin{};
    std::array<double, 3> direction{}; // Need not be normalized.
    double maxDistance{std::numeric_limits<double>::infinity()}; // World blocks, inclusive.
};

enum class VoxelRayStatus : std::uint8_t { Miss, Hit, Unknown };

struct VoxelRayResult {
    VoxelRayStatus status{VoxelRayStatus::Miss};
    double distance{std::numeric_limits<double>::infinity()};
    std::array<int, 3> cell{-1, -1, -1}; // Node-local x, y, z.
    std::array<int, 3> normal{}; // Entry face; zero if starting inside the cell.
    Voxel voxel{}; // IDs belong to the input node's palettes.
};

// Trace one resident node as a grid of full cells (no shape or transparency evaluation).
// Stop at the first occupied cell or unresolved cell (unsampled or partial air).
// Partial occupied cells are hits at this LOD; the returned voxel retains the partial flag.
// Cells on a plane parallel to the ray use half-open ownership [min, max).
// At edge/corner crossings enter the diagonal cell, with X/Y/Z priority for the normal.
// A miss only describes this node. Non-finite vectors, zero direction or invalid range also miss.
[[nodiscard]] VoxelRayResult raycastVoxelNode(const VoxelNode& node, const VoxelRay& ray);

} // namespace horizon::lod::v2
