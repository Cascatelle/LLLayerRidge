#pragma once

#include "horizon/lod_core/voxel_node.hpp"

#include <limits>

namespace horizon::lod::v2 {

struct VoxelRay {
    std::array<double, 3> origin{};
    std::array<double, 3> direction{};
    double maxDistance{std::numeric_limits<double>::infinity()};
};

enum class VoxelRayStatus : std::uint8_t { Miss, Hit, Unknown };

struct VoxelRayResult {
    VoxelRayStatus status{VoxelRayStatus::Miss};
    double distance{std::numeric_limits<double>::infinity()};
    std::array<int, 3> cell{-1, -1, -1};
    std::array<int, 3> normal{};
    Voxel voxel{};
};

[[nodiscard]] VoxelRayResult raycastVoxelNode(const VoxelNode& node, const VoxelRay& ray);

}
