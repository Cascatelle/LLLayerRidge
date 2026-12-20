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
    NegX = 0, // West  (-X), u=+Z, v=+Y
    PosX = 1, // East  (+X), u=+Y, v=+Z
    NegY = 2, // Down  (-Y), u=+X, v=+Z
    PosY = 3, // Up    (+Y), u=+Z, v=+X
    NegZ = 4, // North (-Z), u=+Y, v=+X
    PosZ = 5, // South (+Z), u=+X, v=+Y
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

// Read-only voxel sample aligned with A1 (32^3 linear layout: (y * 32 + z) * 32 + x).
struct VoxelCell {
    std::uint16_t materialId{};      // 0 = air, kUnknownMaterialId = unsampled
    std::uint16_t biomeId{};
    std::uint8_t shape{};            // Reuses horizon::lod shape encodings from types.hpp
    std::uint8_t skyLight{};         // 0..15
    std::uint8_t blockLight{};       // 0..15
    std::uint8_t extraShape{};       // Optional water/overlay shape
    std::uint16_t extraMaterialId{}; // Optional waterlogged overlay material id (0 = none)
};

struct VoxelNodeView {
    NodeKey key{};
    std::uint64_t revision{};
    std::uint8_t childMask{};
    bool knownEmpty{};
    std::span<const std::string> materialPalette;
    std::span<const std::string> biomePalette;
    std::span<const VoxelCell> voxels; // Either empty (knownEmpty) or kNodeVoxelCount entries.
    std::array<BoundaryState, 6> neighborState{
        BoundaryState::KnownAir, BoundaryState::KnownAir, BoundaryState::KnownAir,
        BoundaryState::KnownAir, BoundaryState::KnownAir, BoundaryState::KnownAir};
    std::array<const VoxelNodeView*, 6> neighbors{};
    const VoxelNode* packed{}; // Optional palette-compressed source, valid for this mesh build.
    std::array<const VoxelNode*,4> biomeDiagonals{}; // XZ --, +-, -+, ++; only used at LOD 0/1.
};

// 8-byte compact quad shared bit-for-bit with v2_quad_render.hlsl.
// lo:
//   [0..4]   x (0..31)
//   [5..9]   y (0..31)
//   [10..14] z (0..31)
//   [15..19] widthM1 (0..31 -> 1..32 along face +U)
//   [20..24] heightM1 (0..31 -> 1..32 along face +V)
//   [25..27] face (0..5: -X,+X,-Y,+Y,-Z,+Z)
//   [28..31] skyLight (0..15)
// hi:
//   [0..3]   blockLight (0..15)
//   [4..19]  styleId (0..65535 -> StructuredBuffer<GpuQuadStyle>)
//   [20..27] four 2-bit corner AO values, or liquid column thickness in blocks for water tops
//   [28..31] aux (0..15: water depth/surface offset or non-full-block vertical offset in 1/16ths)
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

inline constexpr std::uint32_t kStyleFlagStair = 1U << 7U; // aux identifies the occupied half-cell (Y/Z/X).
inline constexpr std::uint32_t kStyleFlagWater = 1U << 0U;
inline constexpr std::uint32_t kStyleFlagCutout = 1U << 1U;
inline constexpr std::uint32_t kStyleFlagTranslucent = 1U << 2U;
inline constexpr std::uint32_t kStyleFlagEmissive = 1U << 4U; // Bits 20..23 in channelAndFlags hold the level.
inline constexpr std::uint32_t kStyleFlagTopCornerTints = 1U << 6U;
inline constexpr std::uint32_t kStyleFlagWaterCorners = kStyleFlagTopCornerTints;
inline constexpr std::uint32_t kStyleFlagGrass = 1U << 8U;
// Authored face: slots 0..3 store XYZ in signed-offset ten-bit sixteenths,
// slot 4 the normal, slot 5 the texture. boxMinMax / textureTintRgb store four UV pairs.
inline constexpr std::uint32_t kStyleFlagModelFace = 1U << 9U;
inline constexpr std::uint32_t kStyleFlagSingleSidedCutout = 1U << 10U;
inline constexpr std::uint32_t kStyleFlagTorchUv = 1U << 17U; // Keep the shaft on the center of its cutout sprite.
inline constexpr std::uint32_t kStyleFlagBakedModel = 1U << 18U; // One projection per LOD cell.
inline constexpr std::uint32_t kStyleFlagNaturalTerrain = 1U << 16U;
inline constexpr std::uint32_t kStyleFlagFoliage = 1U << 11U;
inline constexpr std::uint32_t kStyleFlagCrossedPlant = 1U << 5U;
inline constexpr std::uint32_t kStyleFlagNonFullBox = 1U << 3U;

// 64-byte GPU style entry (matches HLSL StructuredBuffer<GpuQuadStyle>).
// boxMinMax packs 6 x 4-bit bounds in 1/16ths:
//   minX[0..3], minY[4..7], minZ[8..11], maxX_m1[12..15], maxY_m1[16..19], maxZ_m1[20..23]
//   where maxCoord = (max_m1 + 1) / 16.0 (full block = min 0, max_m1 15 -> 0x00FFF000).
struct GpuQuadStyle {
    std::array<std::uint32_t, 6> faceTextures{}; // -X,+X,-Y,+Y,-Z,+Z. TopCornerTints stores RGB in slots 0,1,2,4.
    std::uint32_t channelAndFlags{};             // low 2 bits = MaterialChannel, bits 8 and above = kStyleFlag*
    std::uint32_t boxMinMax{0x00FFF000U};
    std::array<float, 4> topColor{1, 1, 1, 1};   // Linear RGB + straight alpha
    std::array<float, 3> sideColor{1, 1, 1};
    std::uint32_t textureTintRgb{0xffffffu};    // Linear biome tint for faces marked kFaceTint.

    // Ordinary faces use RGB tint and authored faces use an RGB normal. In both
    // cases the unused fourth byte holds the Photon block.properties mask.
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

// CPU-side mirror of v2_quad_render.hlsl VSMain vertex expansion for exact bit-for-bit verification.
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
    // Resident styles span the world. Only the on-disk mesh's local indices are 16 bit.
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
    bool enclosedSolid{}; // 六面都被已知实心遮住；不是空气。
    bool airWithUnknown{}; // 仅存有空气和未知体素，不能视为完整空气。
    bool hasUnobservedBoundary{}; // 面被邻区未知抑制，不能作为完整替代。
    std::uint8_t uncertainOctants{}; // Coarse samples or suppressed boundaries with incomplete source coverage.
    std::uint8_t faceOctants{0xff}; // 缺少几何证明时，不放行任何未知子区。
    static constexpr std::size_t kFaceBucketCount = 7; // 0..5 = NegX..PosZ, 6 = Unculled (cutout/model/plant)
    bool faceBucketed{};
    /// 逐簇绘制：LOD>0 页面的每个通道按"四边形最小格所在八分区"分桶并排序，
    /// octantQuadStarts[ch][o]..[o+1] 就是该簇在通道里的区间。叶页不分簇。
    std::array<std::array<std::uint32_t, 9>, kChannelCount> octantQuadStarts{};
    /// 6 方向面桶 + 不可剔除桶 (0..6)：LOD 0 与整页绘制的 LOD>0 直接按可见面掩码剔除 ~50% 背面。
    std::array<std::array<std::uint32_t, kFaceBucketCount + 1>, kChannelCount> faceQuadStarts{};
    /// LOD>0 混合 (faceBucket, octant) 二级分桶：索引 [b * 8 + oct]..[+1]，兼顾局部八分区让位与方向面剔除。
    std::array<std::array<std::uint32_t, kFaceBucketCount * 8 + 1>, kChannelCount> octantFaceQuadStarts{};
    [[nodiscard]] std::uint32_t octantQuadCount(std::size_t channel, unsigned octant) const noexcept {
        if (faceBucketed && key.lod != 0) {
            std::uint32_t total = 0;
            for (std::size_t b = 0; b < kFaceBucketCount; ++b) {
                const std::size_t idx = b * 8 + octant;
                total += octantFaceQuadStarts[channel][idx + 1] - octantFaceQuadStarts[channel][idx];
            }
            return total;
        }
        return octantQuadStarts[channel][octant + 1] - octantQuadStarts[channel][octant];
    }
    std::array<std::vector<CompactQuad>, kChannelCount> channels;
    // Runtime only. Pages that reference a high global ID carry a compact lookup after their quads.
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
/// Rebuilds octantQuadStarts from the stored quad order; also verifies the order is already
/// clustered, so a page decoded from an older cache is detected instead of drawn wrongly.
[[nodiscard]] bool rebuildOctantClusters(NodeQuadMesh& mesh);
/// Rebuilds 6-direction face buckets (LOD 0) or (faceBucket, octant) buckets (LOD > 0) from stored quad order.
[[nodiscard]] bool rebuildMeshBuckets(NodeQuadMesh& mesh, std::span<const GpuQuadStyle> styles);

struct NodeMeshOptions {
    bool emitUnobservedBoundaries{false};
    std::function<const VoxelNode*(NodeKey)> finerNode{};
};

// Direct overload consuming Codex A1's VoxelNode + NodeNeighbors via readVoxel().
[[nodiscard]] NodeQuadMesh buildNodeQuadMesh(
    const VoxelNode& node, const NodeNeighbors& neighbors, const ColorLut& colors,
    QuadStyleTable& styles, NodeMeshOptions options = {});

[[nodiscard]] NodeQuadMesh buildNodeQuadMesh(
    const VoxelNodeView& node, const ColorLut& colors, QuadStyleTable& styles,
    NodeMeshOptions options = {});

// Canonical joint fixture for A1/B1/B2/viewer integration:
// Includes negative-Y node (0,-1,0), hollow cave with torches, cross-node solid stone
// spanning (0,-1,0)<->(0,0,0)<->(1,0,0), stepped water + waterlogged fence/slab,
// leaf canopy (Cutout), stained glass (Translucent), and non-full slabs/snow.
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

} // namespace horizon::lod::v2

template <>
struct std::hash<horizon::lod::v2::NodeKey> : horizon::lod::v2::NodeKeyHash {};
