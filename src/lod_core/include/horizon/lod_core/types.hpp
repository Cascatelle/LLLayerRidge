#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace horizon::lod {

inline constexpr std::size_t kTileCols = 32;
inline constexpr std::size_t kTileColumnCount = kTileCols * kTileCols;
inline constexpr std::size_t kSectionSize = 16;
inline constexpr std::size_t kSectionColumnCount = kSectionSize * kSectionSize;
inline constexpr std::size_t kSectionBlockCount = kSectionColumnCount * kSectionSize;
inline constexpr std::uint16_t kAirMaterialId = 0;
inline constexpr std::uint16_t kUnknownMaterialId = 0xffff;
inline constexpr std::uint8_t kMaxLod = 26;

struct TileKey {
    std::uint64_t worldHash{};
    std::int32_t dimension{};
    std::uint8_t lod{};
    std::int32_t tileX{};
    std::int32_t tileZ{};

    bool operator==(const TileKey&) const = default;
};

struct TileKeyHash {
    std::size_t operator()(const TileKey& key) const noexcept {
        auto hash = key.worldHash;
        for (const auto value : {static_cast<std::uint32_t>(key.dimension),
                                 static_cast<std::uint32_t>(key.lod),
                                 static_cast<std::uint32_t>(key.tileX),
                                 static_cast<std::uint32_t>(key.tileZ)}) {
            hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6U) + (hash >> 2U);
        }
        return static_cast<std::size_t>(hash);
    }
};

enum class ColumnCoverage : std::uint8_t { Unknown = 0, KnownAir = 1, Occupied = 2 };
enum class SpanFlags : std::uint8_t { None = 0, Opaque = 1, Water = 2, Translucent = 4 };

struct HeightSpan {
    std::int16_t y0{};
    std::int16_t y1{};
    std::uint16_t materialId{};
    std::uint16_t biomeId{};
    std::uint8_t skyLight{};
    std::uint8_t blockLight{};
    std::uint8_t flags{};
    std::uint8_t reserved{};

    bool operator==(const HeightSpan&) const = default;
};

static_assert(sizeof(HeightSpan) == 12);

struct SectionRange {
    std::int16_t first{};
    std::int16_t last{}; // Inclusive.

    bool operator==(const SectionRange&) const = default;
};

struct LodTile {
    TileKey key{};
    std::array<std::uint32_t, kTileColumnCount + 1> columnSpanOffset{};
    std::vector<HeightSpan> spans;
    std::array<ColumnCoverage, kTileColumnCount> coverage{};
    std::uint64_t revision{};
    std::int64_t worldEpoch{};
    std::vector<std::string> materialPalette{"minecraft:air"};
    std::vector<std::string> biomePalette{"minecraft:unknown"};
    std::optional<SectionRange> sampledSections; // Complete coverage refers to this window when present.

    // Column spans are sorted by y0 with half-open endpoints. Surface classes may overlap.
    [[nodiscard]] std::span<const HeightSpan> columnSpans(std::size_t column) const {
        const auto first = columnSpanOffset.at(column);
        const auto last = columnSpanOffset.at(column + 1);
        if (last < first || last > spans.size()) {
            throw std::out_of_range("Invalid LodTile column span offsets");
        }
        return std::span{spans}.subspan(first, last - first);
    }
};

struct SubChunkSnapshot {
    std::int32_t chunkX{};
    std::int32_t chunkZ{};
    std::int16_t sectionY{};
    bool isPlaceholder{};
    std::array<std::uint16_t, kSectionBlockCount> mainLayer = [] {
        std::array<std::uint16_t, kSectionBlockCount> blocks{};
        blocks.fill(kUnknownMaterialId);
        return blocks;
    }();
    std::optional<std::array<std::uint16_t, kSectionBlockCount>> extraLayer;
    std::array<std::uint8_t, kSectionBlockCount> skyLight{};
    std::array<std::uint8_t, kSectionBlockCount> blockLight{};
    std::array<std::uint16_t, kSectionColumnCount> biomeIds{};
    std::vector<std::string> materialPalette{"minecraft:air"};
    std::vector<std::string> biomePalette{"minecraft:unknown"};

    [[nodiscard]] static constexpr std::size_t blockIndex(
        std::size_t x, std::size_t y, std::size_t z) noexcept {
        return (y * kSectionSize + z) * kSectionSize + x;
    }
};

[[nodiscard]] inline std::int64_t tileBlockSize(std::uint8_t lod) {
    if (lod > kMaxLod) {
        throw std::out_of_range("LOD exceeds the supported tile coordinate range");
    }
    return static_cast<std::int64_t>(kTileCols) << lod;
}

} // namespace horizon::lod

template <>
struct std::hash<horizon::lod::TileKey> : horizon::lod::TileKeyHash {};
