#pragma once

#include "horizon/lod_core/color_lut.hpp"
#include "horizon/lod_core/voxel_node.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <map>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace horizon::lod::v2 {

inline constexpr std::size_t kNodeSize = 32;
inline constexpr std::size_t kNodeSliceCount = kNodeSize * kNodeSize;
inline constexpr std::size_t kNodeVoxelCount = kNodeSize * kNodeSize * kNodeSize;
inline constexpr std::uint8_t kV2MaxLod = 9;
inline constexpr std::size_t kChannelCount = 4;

enum class MaterialChannel : std::uint8_t {
    Opaque = 0,
    Cutout = 1,
    Water = 2,
    Translucent = 3,
};

enum class FaceDir : std::uint8_t {
    NegX = 0,
    PosX = 1,
    NegY = 2,
    PosY = 3,
    NegZ = 4,
    PosZ = 5,
};

enum class BoundaryState : std::uint8_t {
    KnownAir = 0,
    Occupied = 1,
    Unsampled = 2,
    NotResident = 3,
};

struct NodeKeyHash {
    std::size_t operator()(const NodeKey& key) const noexcept {
        auto hash = key.worldHash;
        for (const auto value : {static_cast<std::uint32_t>(key.dimension),
                                 static_cast<std::uint32_t>(key.lod),
                                 static_cast<std::uint32_t>(key.x),
                                 static_cast<std::uint32_t>(key.y),
                                 static_cast<std::uint32_t>(key.z)}) {
            hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6U) + (hash >> 2U);
        }
        return static_cast<std::size_t>(hash);
    }
};

[[nodiscard]] constexpr std::int32_t floorDiv2(std::int32_t v) noexcept {
    return v / 2 - (v % 2 < 0);
}

[[nodiscard]] constexpr std::uint8_t octantOf(std::int32_t x, std::int32_t y, std::int32_t z) noexcept {
    return static_cast<std::uint8_t>((x & 1) | ((y & 1) << 1) | ((z & 1) << 2));
}

[[nodiscard]] constexpr std::int64_t nodeBlockSize(std::uint8_t lod) noexcept {
    return static_cast<std::int64_t>(kNodeSize) << lod;
}

[[nodiscard]] constexpr std::array<std::int64_t, 3> nodeOriginBlock(const NodeKey& key) noexcept {
    const auto size = nodeBlockSize(key.lod);
    return {static_cast<std::int64_t>(key.x) * size,
            static_cast<std::int64_t>(key.y) * size,
            static_cast<std::int64_t>(key.z) * size};
}

[[nodiscard]] constexpr NodeKey parentOf(const NodeKey& key) noexcept {
    return {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod + 1),
            floorDiv2(key.x), floorDiv2(key.y), floorDiv2(key.z)};
}

[[nodiscard]] constexpr NodeKey childOf(const NodeKey& key, std::uint8_t octant) noexcept {
    return {key.worldHash, key.dimension, static_cast<std::uint8_t>(key.lod - 1),
            key.x * 2 + static_cast<std::int32_t>(octant & 1U),
            key.y * 2 + static_cast<std::int32_t>((octant >> 1U) & 1U),
            key.z * 2 + static_cast<std::int32_t>((octant >> 2U) & 1U)};
}

struct VoxelCell {
    std::uint16_t materialId{};
    std::uint16_t biomeId{};
    std::uint8_t shape{};
    std::uint8_t skyLight{};
    std::uint8_t blockLight{};
    std::uint8_t extraShape{};
    std::uint16_t extraMaterialId{};
};

struct VoxelNodeView {
    NodeKey key{};
    std::uint64_t revision{};
    std::uint8_t childMask{};
    bool knownEmpty{};
    std::span<const std::string> materialPalette;
    std::span<const std::string> biomePalette;
    std::span<const VoxelCell> voxels;
    std::array<BoundaryState, 6> neighborState{
        BoundaryState::KnownAir, BoundaryState::KnownAir, BoundaryState::KnownAir,
        BoundaryState::KnownAir, BoundaryState::KnownAir, BoundaryState::KnownAir};
    std::array<const VoxelNodeView*, 6> neighbors{};
    const VoxelNode* packed{};
    std::array<const VoxelNode*,4> biomeDiagonals{};
};

struct CompactQuad {
    std::uint32_t lo{};
    std::uint32_t hi{};

    bool operator==(const CompactQuad&) const = default;
};

static_assert(sizeof(CompactQuad) == 8);

struct UnpackedQuad {
    std::uint8_t x{};
    std::uint8_t y{};
    std::uint8_t z{};
    std::uint8_t width{1};
    std::uint8_t height{1};
    FaceDir face{FaceDir::PosY};
    std::uint8_t skyLight{};
    std::uint8_t blockLight{};
    std::uint16_t styleId{};
    std::array<std::uint8_t, 4> cornerAo{};
    std::uint8_t aux{};

    bool operator==(const UnpackedQuad&) const = default;
};

[[nodiscard]] constexpr CompactQuad packQuad(const UnpackedQuad& q) noexcept {
    const std::uint32_t lo =
        (static_cast<std::uint32_t>(q.x & 31U)) |
        (static_cast<std::uint32_t>(q.y & 31U) << 5U) |
        (static_cast<std::uint32_t>(q.z & 31U) << 10U) |
        (static_cast<std::uint32_t>((q.width - 1U) & 31U) << 15U) |
        (static_cast<std::uint32_t>((q.height - 1U) & 31U) << 20U) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(q.face) & 7U) << 25U) |
        (static_cast<std::uint32_t>(q.skyLight & 15U) << 28U);
    const std::uint32_t ao =
        (static_cast<std::uint32_t>(q.cornerAo[0] & 3U)) |
        (static_cast<std::uint32_t>(q.cornerAo[1] & 3U) << 2U) |
        (static_cast<std::uint32_t>(q.cornerAo[2] & 3U) << 4U) |
        (static_cast<std::uint32_t>(q.cornerAo[3] & 3U) << 6U);
    const std::uint32_t hi =
        (static_cast<std::uint32_t>(q.blockLight & 15U)) |
        (static_cast<std::uint32_t>(q.styleId) << 4U) |
        (ao << 20U) |
        (static_cast<std::uint32_t>(q.aux & 15U) << 28U);
    return {lo, hi};
}

[[nodiscard]] constexpr UnpackedQuad unpackQuad(CompactQuad q) noexcept {
    UnpackedQuad out{};
    out.x = static_cast<std::uint8_t>(q.lo & 31U);
    out.y = static_cast<std::uint8_t>((q.lo >> 5U) & 31U);
    out.z = static_cast<std::uint8_t>((q.lo >> 10U) & 31U);
    out.width = static_cast<std::uint8_t>(((q.lo >> 15U) & 31U) + 1U);
    out.height = static_cast<std::uint8_t>(((q.lo >> 20U) & 31U) + 1U);
    out.face = static_cast<FaceDir>((q.lo >> 25U) & 7U);
    out.skyLight = static_cast<std::uint8_t>((q.lo >> 28U) & 15U);
    out.blockLight = static_cast<std::uint8_t>(q.hi & 15U);
    out.styleId = static_cast<std::uint16_t>((q.hi >> 4U) & 0xFFFFU);
    out.cornerAo = {
        static_cast<std::uint8_t>((q.hi >> 20U) & 3U),
        static_cast<std::uint8_t>((q.hi >> 22U) & 3U),
        static_cast<std::uint8_t>((q.hi >> 24U) & 3U),
        static_cast<std::uint8_t>((q.hi >> 26U) & 3U),
    };
    out.aux = static_cast<std::uint8_t>((q.hi >> 28U) & 15U);
    return out;
}

inline constexpr std::uint32_t kStyleFlagStair = 1U << 7U;
inline constexpr std::uint32_t kStyleFlagWater = 1U << 0U;
inline constexpr std::uint32_t kStyleFlagCutout = 1U << 1U;
inline constexpr std::uint32_t kStyleFlagTranslucent = 1U << 2U;
inline constexpr std::uint32_t kStyleFlagEmissive = 1U << 4U;
inline constexpr std::uint32_t kStyleFlagTopCornerTints = 1U << 6U;
inline constexpr std::uint32_t kStyleFlagWaterCorners = kStyleFlagTopCornerTints;
inline constexpr std::uint32_t kStyleFlagGrass = 1U << 8U;

inline constexpr std::uint32_t kStyleFlagModelFace = 1U << 9U;
inline constexpr std::uint32_t kStyleFlagSingleSidedCutout = 1U << 10U;
inline constexpr std::uint32_t kStyleFlagTorchUv = 1U << 17U;
inline constexpr std::uint32_t kStyleFlagBakedModel = 1U << 18U;
inline constexpr std::uint32_t kStyleFlagNaturalTerrain = 1U << 16U;
inline constexpr std::uint32_t kStyleFlagFoliage = 1U << 11U;
inline constexpr std::uint32_t kStyleFlagCrossedPlant = 1U << 5U;
inline constexpr std::uint32_t kStyleFlagNonFullBox = 1U << 3U;

struct GpuQuadStyle {
    std::array<std::uint32_t, 6> faceTextures{};
    std::uint32_t channelAndFlags{};
    std::uint32_t boxMinMax{0x00FFF000U};
    std::array<float, 4> topColor{1, 1, 1, 1};
    std::array<float, 3> sideColor{1, 1, 1};
    std::uint32_t textureTintRgb{0xffffffu};

    [[nodiscard]] std::uint8_t shaderpackMaterialId() const noexcept {
        return static_cast<std::uint8_t>(((channelAndFlags & (kStyleFlagModelFace << 8))
            ? faceTextures[4] : textureTintRgb) >> 24);
    }

    bool operator==(const GpuQuadStyle&) const = default;
};

static_assert(sizeof(GpuQuadStyle) == 64);

[[nodiscard]] constexpr std::uint32_t packBoxSixteenths(
    std::uint8_t minX, std::uint8_t minY, std::uint8_t minZ,
    std::uint8_t maxX, std::uint8_t maxY, std::uint8_t maxZ) noexcept {
    return (static_cast<std::uint32_t>(minX & 15U)) |
           (static_cast<std::uint32_t>(minY & 15U) << 4U) |
           (static_cast<std::uint32_t>(minZ & 15U) << 8U) |
           (static_cast<std::uint32_t>((maxX - 1U) & 15U) << 12U) |
           (static_cast<std::uint32_t>((maxY - 1U) & 15U) << 16U) |
           (static_cast<std::uint32_t>((maxZ - 1U) & 15U) << 20U);
}

struct ExpandedQuadVertex {
    std::array<float, 3> localPos{};
    std::array<float, 3> normal{};
    float ao{};
    float skyLight{};
    float blockLight{};
};

[[nodiscard]] std::array<ExpandedQuadVertex, 6> expandQuadVerticesCpu(
    CompactQuad quad, const GpuQuadStyle& style, float nodeScale) noexcept;

class QuadStyleTable {
public:
    QuadStyleTable();

    std::uint16_t intern(std::string_view material, std::string_view biome, std::uint8_t shape,
                         const ColorLut& colors);
    std::uint16_t internRaw(const GpuQuadStyle& style);

    std::uint32_t internResident(const GpuQuadStyle& style);

    std::uint16_t boxStyle(std::uint16_t base, std::uint32_t box);
    std::uint16_t tintedStyle(std::uint16_t base, std::uint32_t tint);
    std::uint16_t topCornerStyle(std::uint16_t base, const std::array<std::uint32_t,4>& cornerTints);
    std::uint16_t waterTopStyle(std::uint16_t base, const std::array<std::uint32_t,4>& cornerTints) {
        return topCornerStyle(base,cornerTints);
    }
    [[nodiscard]] std::span<const GpuQuadStyle> entries() const noexcept { return entries_; }
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }

private:
    struct StyleView {
        std::string_view material, biome;
        std::uint8_t shape;
        bool operator==(const StyleView&) const = default;
    };
    struct StyleKey {
        std::string material;
        std::string biome;
        std::uint8_t shape{};
        operator StyleView() const noexcept { return {material, biome, shape}; }
    };
    struct StyleKeyHash {
        using is_transparent = void;
        std::size_t operator()(StyleView k) const noexcept;
    };
    struct StyleEqual {
        using is_transparent = void;
        bool operator()(StyleView a, StyleView b) const noexcept { return a == b; }
    };

    struct RawStyleHash {
        std::size_t operator()(const GpuQuadStyle& style) const noexcept;
    };
    struct RawStyleEqual {
        bool operator()(const GpuQuadStyle& a, const GpuQuadStyle& b) const noexcept;
    };

    std::uint16_t append(const GpuQuadStyle& style);

    std::map<std::pair<std::uint16_t,std::uint32_t>,std::uint16_t> boxStyles_;

    std::vector<GpuQuadStyle> entries_;
    std::unordered_map<StyleKey, std::uint16_t, StyleKeyHash, StyleEqual> lookup_;
    std::unordered_map<GpuQuadStyle, std::uint32_t, RawStyleHash, RawStyleEqual> rawIndex_;
    std::uint64_t version_{1};
};

struct NodeQuadMesh {
    NodeKey key{};
    std::uint64_t revision{};
    std::uint8_t childMask{};
    bool knownEmpty{};
    bool enclosedSolid{};
    bool airWithUnknown{};
    bool hasUnobservedBoundary{};
    std::uint8_t uncertainOctants{};
    std::uint8_t faceOctants{0xff};

    std::array<std::array<std::uint32_t, 9>, kChannelCount> octantQuadStarts{};
    [[nodiscard]] std::uint32_t octantQuadCount(std::size_t channel, unsigned octant) const noexcept {
        return octantQuadStarts[channel][octant + 1] - octantQuadStarts[channel][octant];
    }
    std::array<std::vector<CompactQuad>, kChannelCount> channels;

    std::vector<std::uint32_t> residentStyleIds;
    std::array<std::int8_t, 3> minCell{32, 32, 32};
    std::array<std::int8_t, 3> maxCell{0, 0, 0};

    [[nodiscard]] std::size_t totalQuads() const noexcept {
        return channels[0].size() + channels[1].size() + channels[2].size() + channels[3].size();
    }
    [[nodiscard]] bool hasGeometry() const noexcept { return totalQuads() > 0; }
    [[nodiscard]] std::size_t uploadSlots() const noexcept {
        return totalQuads() + (residentStyleIds.size() + 1) / 2;
    }
};

void remapQuadStyles(NodeQuadMesh& mesh, std::span<const GpuQuadStyle> localStyles, QuadStyleTable& styles);

[[nodiscard]] bool rebuildOctantClusters(NodeQuadMesh& mesh);

struct NodeMeshOptions {
    bool emitUnobservedBoundaries{false};
    std::function<const VoxelNode*(NodeKey)> finerNode{};
};

[[nodiscard]] NodeQuadMesh buildNodeQuadMesh(
    const VoxelNode& node, const NodeNeighbors& neighbors, const ColorLut& colors,
    QuadStyleTable& styles, NodeMeshOptions options = {});

[[nodiscard]] NodeQuadMesh buildNodeQuadMesh(
    const VoxelNodeView& node, const ColorLut& colors, QuadStyleTable& styles,
    NodeMeshOptions options = {});

struct OwnedVoxelNode {
    NodeKey key{};
    std::uint64_t revision{1};
    std::uint8_t childMask{};
    bool knownEmpty{};
    std::vector<std::string> materialPalette{"minecraft:air"};
    std::vector<std::string> biomePalette{"minecraft:plains"};
    std::vector<VoxelCell> voxels;
    std::array<BoundaryState, 6> neighborState{
        BoundaryState::KnownAir, BoundaryState::KnownAir, BoundaryState::KnownAir,
        BoundaryState::KnownAir, BoundaryState::KnownAir, BoundaryState::KnownAir};

    [[nodiscard]] VoxelNodeView view(const std::array<const VoxelNodeView*, 6>& neighborPtrs = {}) const noexcept {
        return {key, revision, childMask, knownEmpty, materialPalette, biomePalette, voxels, neighborState, neighborPtrs};
    }
};

struct JointV2FixtureScene {
    std::vector<OwnedVoxelNode> nodes;
    std::vector<NodeQuadMesh> meshes;
    QuadStyleTable styles;
};

[[nodiscard]] JointV2FixtureScene makeJointV2FixtureScene(const ColorLut& colors, std::uint64_t worldHash = 0x5632CAFEULL);

}

template <>
struct std::hash<horizon::lod::v2::NodeKey> : horizon::lod::v2::NodeKeyHash {};
