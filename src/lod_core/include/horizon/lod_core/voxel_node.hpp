#pragma once

#include "horizon/lod_core/types.hpp"

#include <compare>

namespace horizon::lod::v2 {

inline constexpr int kNodeSide = 32;
inline constexpr int kVoxelCount = 32 * 32 * 32;
inline constexpr std::uint8_t kMaxNodeLod = 9;

struct NodeKey {
    std::uint64_t worldHash{};
    std::int32_t dimension{};
    std::uint8_t lod{};
    std::int32_t x{}, y{}, z{};
    auto operator<=>(const NodeKey&) const = default;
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

[[nodiscard]] NodeKey leafKey(std::uint64_t world, int dimension, const SubChunkSnapshot& section) noexcept;
[[nodiscard]] NodeKey parentKey(NodeKey key);
[[nodiscard]] unsigned octant(int x, int y, int z) noexcept;
[[nodiscard]] std::array<std::int64_t, 3> blockOrigin(NodeKey key);
[[nodiscard]] constexpr std::size_t voxelIndex(std::size_t x, std::size_t y, std::size_t z) noexcept {
    return (y * 32 + z) * 32 + x;
}

enum class Coverage : std::uint8_t { Unsampled, KnownAir, Occupied, NotResident };

struct Voxel {
    std::uint16_t materialId{kUnknownMaterialId}, biomeId{}, extraMaterialId{};
    std::uint8_t shape{}, extraShape{}, skyLight{}, blockLight{};
    // Partial coarse cells retain the observed surface without declaring all descendants known.
    bool partial{};
    [[nodiscard]] Coverage coverage() const noexcept;
    bool operator==(const Voxel&) const = default;
};

// The palette indices of all cells share one bit width. A uniform node uses no index words.
struct VoxelNode {
    NodeKey key{};
    std::uint64_t revision{};
    std::uint8_t childMask{};
    bool knownEmpty{};
    std::vector<std::string> materialPalette{"minecraft:air"};
    std::vector<std::string> biomePalette{"minecraft:unknown"};
    std::vector<Voxel> palette{Voxel{}};
    std::uint8_t bits{};
    std::vector<std::uint64_t> words;
    [[nodiscard]] unsigned paletteIndex(unsigned index) const {
        if (!bits) return 0;
        const unsigned offset = index * bits, shift = offset % 64;
        auto value = words.at(offset / 64) >> shift;
        if (shift + bits > 64) value |= words.at(offset / 64 + 1) << (64 - shift);
        return static_cast<unsigned>(value & ((1U << bits) - 1));
    }
    [[nodiscard]] const Voxel& at(unsigned x, unsigned y, unsigned z) const;
};

// Face order W/E/D/U/N/S. Null + absent = unobserved, null + present = awaiting I/O.
struct NodeNeighbors {
    std::array<const VoxelNode*, 6> faces{};
    std::uint8_t presentMask{};
    std::array<const VoxelNode*,4> biomeDiagonals{};
};

struct VoxelRead {
    Coverage state{};
    const VoxelNode* node{}; // Owns the material and biome IDs in value.
    Voxel value{};
};

[[nodiscard]] VoxelRead readVoxel(const VoxelNode& node, const NodeNeighbors& neighbors, int x, int y, int z);
[[nodiscard]] VoxelNode ingestSections(NodeKey key, std::span<const SubChunkSnapshot* const> sections,
                                       std::uint64_t revision, const VoxelNode* previous = nullptr,
                                       bool fillUnsampledOnly = false);
// With a previous parent, supplied children replace their octants and other octants retain their contents.
[[nodiscard]] VoxelNode downsample(NodeKey parent, const std::array<const VoxelNode*, 8>& children,
                                   std::uint64_t revision, const VoxelNode* previous = nullptr);

} // namespace horizon::lod::v2
