#pragma once

#include "horizon/lod_core/voxel_ray.hpp"

#include <cmath>

namespace horizon::tests {

inline void testVoxelRay() {
    using namespace horizon::lod;
    using namespace horizon::lod::v2;
    using Status = VoxelRayStatus;
    const auto check = [](bool passed, const char* message) {
        if (!passed) throw std::runtime_error(message);
    };

    SubChunkSnapshot section;
    section.mainLayer.fill(kAirMaterialId);
    section.materialPalette.emplace_back("minecraft:stone");
    const auto set = [&](unsigned x, unsigned y, unsigned z, std::uint16_t id) {
        section.mainLayer[SubChunkSnapshot::blockIndex(x, y, z)] = id;
    };
    set(4, 2, 3, 1);
    set(2, 2, 4, kUnknownMaterialId);
    set(4, 2, 4, 1);
    set(5, 2, 2, kUnknownMaterialId);
    set(1, 0, 0, 1); // Touched at a corner only by the diagonal ray below.
    set(3, 3, 0, 1);
    const SubChunkSnapshot* sections[]{&section};
    const auto node = ingestSections({}, sections, 1);

    auto hit = raycastVoxelNode(node, {{-5, 2.5, 3.5}, {7, 0, 0}});
    check(hit.status == Status::Hit && hit.distance == 9 && hit.cell == std::array{4, 2, 3} &&
              hit.normal == std::array{-1, 0, 0} && node.materialPalette.at(hit.voxel.materialId) == "minecraft:stone",
          "Voxel ray: traverse packed air to stone and report world distance and entry face");
    check(raycastVoxelNode(node, {{-5, 2.5, 3.5}, {7, 0, 0}, 9}).status == Status::Hit &&
              raycastVoxelNode(node, {{-5, 2.5, 3.5}, {7, 0, 0}, 8.99}).status == Status::Miss,
          "Voxel ray: max distance is inclusive");

    hit = raycastVoxelNode(node, {{6.5, 2.5, 3.5}, {-2, 0, 0}});
    check(hit.status == Status::Hit && hit.distance == 1.5 && hit.normal == std::array{1, 0, 0},
          "Voxel ray: negative direction reports positive entry normal");
    hit = raycastVoxelNode(node, {{4.5, 5, 3.5}, {0, -1, 0}});
    check(hit.status == Status::Hit && hit.distance == 2 && hit.normal == std::array{0, 1, 0},
          "Voxel ray: Y face normal");
    hit = raycastVoxelNode(node, {{4.5, 2.5, 1}, {0, 0, 1}});
    check(hit.status == Status::Hit && hit.distance == 2 && hit.normal == std::array{0, 0, -1},
          "Voxel ray: Z face normal");
    hit = raycastVoxelNode(node, {{4.5, 2.5, 3.5}, {1, 0, 0}, 0});
    check(hit.status == Status::Hit && hit.distance == 0 && hit.normal == std::array{0, 0, 0},
          "Voxel ray: starting inside a solid has no entry face");
    hit = raycastVoxelNode(node, {{5, 2.5, 3.5}, {-1, 0, 0}});
    check(hit.status == Status::Hit && hit.distance == 0 && hit.normal == std::array{1, 0, 0},
          "Voxel ray: a start on a grid plane belongs to the forward cell");

    hit = raycastVoxelNode(node, {{-5, 2.5, 4.5}, {1, 0, 0}});
    check(hit.status == Status::Unknown && hit.distance == 7 && hit.cell == std::array{2, 2, 4} &&
              hit.voxel.materialId == kUnknownMaterialId,
          "Voxel ray: unsampled cell stops traversal before stone behind it");
    hit = raycastVoxelNode(node, {{0.5, 0.5, 0.5}, {2, 2, 0}});
    check(hit.status == Status::Hit && hit.cell == std::array{3, 3, 0} && hit.normal == std::array{-1, 0, 0} &&
              std::abs(hit.distance - 2.5 * std::sqrt(2.0)) < 1e-12,
          "Voxel ray: cross tied planes together and measure diagonal distance");

    VoxelNode air;
    air.palette[0].materialId = kAirMaterialId;
    check(raycastVoxelNode(air, {{-5, 2.5, 3.5}, {1, 0, 0}}).status == Status::Miss,
          "Voxel ray: crossing a known-air node is a miss");
    air.palette[0].partial = true;
    check(raycastVoxelNode(air, {{-5, 2.5, 3.5}, {1, 0, 0}}).status == Status::Unknown,
          "Voxel ray: partial air is not known empty");
    check(raycastVoxelNode(air, {{-5, 32, 0}, {1, 0, 0}}).status == Status::Miss &&
              raycastVoxelNode(air, {{-1, 1, 0.5}, {1, -1, 0}}).status == Status::Miss &&
              raycastVoxelNode(air, {{0, 0, 0}, {0, 0, 0}}).status == Status::Miss,
          "Voxel ray: reject parallel max boundary, corner-only contact and zero direction");

    // Put the ingested leaf in octant 1 of a negative parent; its isolated stone
    // becomes a partial occupied representative in a cell two world blocks wide.
    auto child = node;
    child.key.x = -1;
    std::array<const VoxelNode*, 8> children{};
    children[1] = &child;
    const auto coarse = downsample(parentKey(child.key), children, 2);
    hit = raycastVoxelNode(coarse, {{-31, 2.5, 3.5}, {8, 0, 0}});
    check(hit.status == Status::Hit && hit.distance == 3 && hit.cell == std::array{18, 1, 1} &&
              hit.normal == std::array{-1, 0, 0} && hit.voxel.partial,
          "Voxel ray: actual downsampled node at negative origin uses scaled world coordinates");
}

} // namespace horizon::tests
