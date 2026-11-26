#include "horizon/lod_core/ingest.hpp"

#include "tile_util.hpp"

#include <algorithm>
#include <limits>
#include <map>

namespace horizon::lod {
namespace {

struct MappedMaterial {
    std::uint16_t id{};
    SpanFlags surface{SpanFlags::None};
};

struct Section {
    const SubChunkSnapshot* snapshot{};
    std::vector<MappedMaterial> materials;
    std::vector<std::uint16_t> biomes;
};

void validateRange(SectionRange range) {
    if (range.first > range.last ||
        range.first * 16 < std::numeric_limits<std::int16_t>::min() ||
        (range.last + 1) * 16 > std::numeric_limits<std::int16_t>::max()) {
        throw std::out_of_range("Section window does not fit int16_t half-open spans");
    }
}

void appendBlock(detail::SurfaceSpans& spans, MappedMaterial material, std::int16_t y,
                 std::uint16_t biome, std::uint8_t sky, std::uint8_t block) {
    const auto flags = static_cast<std::uint8_t>(material.surface);
    detail::appendSpan(spans[detail::surfaceIndex(flags)], {
        y, static_cast<std::int16_t>(y + 1), material.id, biome, sky, block, flags, 0});
}

} // namespace

TileKey lod0KeyForChunk(std::uint64_t worldHash, std::int32_t dimension,
                       std::int32_t chunkX, std::int32_t chunkZ) noexcept {
    return {worldHash, dimension, 0, static_cast<std::int32_t>(detail::floorDiv(chunkX, 2)),
            static_cast<std::int32_t>(detail::floorDiv(chunkZ, 2))};
}

LodTile ingestTile(TileKey key, std::span<const SubChunkSnapshot> snapshots,
                   std::int64_t worldEpoch, std::uint64_t revision, const ColorLut& colors,
                   std::optional<SectionRange> sectionRange) {
    if (key.lod != 0) {
        throw std::invalid_argument("Sub-chunks can only be ingested into LOD 0");
    }
    const bool inferRange = !sectionRange.has_value();
    if (sectionRange) {
        validateRange(*sectionRange);
    }
    LodTile tile;
    tile.key = key;
    tile.revision = revision;
    tile.worldEpoch = worldEpoch;
    std::array<std::map<std::int16_t, Section>, 4> sections;
    for (const auto& snapshot : snapshots) {
        if (lod0KeyForChunk(key.worldHash, key.dimension, snapshot.chunkX, snapshot.chunkZ) != key) {
            continue;
        }
        const auto y = snapshot.sectionY;
        if (inferRange) {
            if (!sectionRange) {
                sectionRange = SectionRange{y, y};
            }
            sectionRange->first = std::min(sectionRange->first, y);
            sectionRange->last = std::max(sectionRange->last, y);
        } else if (y < sectionRange->first || y > sectionRange->last) {
            throw std::invalid_argument("Snapshot is outside the supplied section window");
        }
        const auto x = static_cast<std::size_t>(snapshot.chunkX - static_cast<std::int64_t>(key.tileX) * 2);
        const auto z = static_cast<std::size_t>(snapshot.chunkZ - static_cast<std::int64_t>(key.tileZ) * 2);
        auto& entry = sections[z * 2 + x][y];
        if (entry.snapshot == nullptr || entry.snapshot->isPlaceholder || !snapshot.isPlaceholder) {
            entry.snapshot = &snapshot;
        }
    }
    if (!sectionRange) {
        return tile;
    }
    validateRange(*sectionRange);
    tile.sampledSections = sectionRange;
    const auto expected = static_cast<std::size_t>(sectionRange->last - sectionRange->first + 1);
    detail::PaletteBuilder materials(tile.materialPalette);
    detail::PaletteBuilder biomes(tile.biomePalette);
    for (auto& chunk : sections) {
        for (auto& [y, section] : chunk) {
            const auto& snapshot = *section.snapshot;
            if (snapshot.isPlaceholder) {
                continue;
            }
            section.materials.resize(snapshot.materialPalette.size());
            for (std::size_t index = 1; index < section.materials.size(); ++index) {
                const auto& name = snapshot.materialPalette[index];
                const auto surface = colors.lookup(name).surface;
                if (surface != SpanFlags::None) {
                    section.materials[index] = {materials.intern(name), surface};
                }
            }
            section.biomes.reserve(snapshot.biomePalette.size());
            for (const auto& name : snapshot.biomePalette) {
                section.biomes.push_back(biomes.intern(name));
            }
        }
    }

    detail::SurfaceSpans spans;
    for (std::size_t z = 0; z < kTileCols; ++z) {
        for (std::size_t x = 0; x < kTileCols; ++x) {
            for (auto& layer : spans) {
                layer.clear();
            }
            const auto& chunk = sections[(z / kSectionSize) * 2 + x / kSectionSize];
            bool complete = chunk.size() == expected;
            const auto localX = x % kSectionSize;
            const auto localZ = z % kSectionSize;
            for (const auto& [sectionY, section] : chunk) {
                const auto& snapshot = *section.snapshot;
                if (snapshot.isPlaceholder) {
                    complete = false;
                    continue;
                }
                const auto biome = section.biomes.at(snapshot.biomeIds[localZ * kSectionSize + localX]);
                for (std::size_t localY = 0; localY < kSectionSize; ++localY) {
                    const auto index = SubChunkSnapshot::blockIndex(localX, localY, localZ);
                    const auto mainId = snapshot.mainLayer[index];
                    const auto extraId = snapshot.extraLayer ? (*snapshot.extraLayer)[index] : kAirMaterialId;
                    if (mainId == kUnknownMaterialId || extraId == kUnknownMaterialId) {
                        complete = false;
                    }
                    const auto mapped = [&](std::uint16_t id) {
                        return id == kUnknownMaterialId || id == kAirMaterialId
                            ? MappedMaterial{} : section.materials.at(id);
                    };
                    const auto main = mapped(mainId);
                    const auto extra = mapped(extraId);
                    const auto y = static_cast<std::int16_t>(sectionY * 16 + static_cast<int>(localY));
                    const auto sky = std::min<std::uint8_t>(snapshot.skyLight[index], 15);
                    const auto block = std::min<std::uint8_t>(snapshot.blockLight[index], 15);
                    if (main.surface != SpanFlags::None) {
                        appendBlock(spans, main, y, biome, sky, block);
                    }
                    if (extra.surface != SpanFlags::None && extra.surface != main.surface) {
                        appendBlock(spans, extra, y, biome, sky, block);
                    }
                }
            }
            detail::appendColumn(tile, z * kTileCols + x, spans, complete);
        }
    }
    return tile;
}

} // namespace horizon::lod
