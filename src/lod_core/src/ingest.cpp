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
    std::uint8_t shape{};
};

struct Section {
    const SubChunkSnapshot* snapshot{};
    std::vector<MappedMaterial> materials;
    std::vector<std::uint16_t> biomes;
    bool knownAir{};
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
        y, static_cast<std::int16_t>(y + 1), material.id, biome, sky, block, flags, material.shape});
}

} // namespace

TileKey lod0KeyForChunk(std::uint64_t worldHash, std::int32_t dimension,
                       std::int32_t chunkX, std::int32_t chunkZ) noexcept {
    return {worldHash, dimension, 0, static_cast<std::int32_t>(detail::floorDiv(chunkX, 2)),
            static_cast<std::int32_t>(detail::floorDiv(chunkZ, 2))};
}

LodTile ingestTile(TileKey key, std::span<const SubChunkSnapshot> snapshots,
                   std::int64_t worldEpoch, std::uint64_t revision, const ColorLut& colors,
                   std::optional<SectionRange> sectionRange, const LodTile* previous,
                   std::uint8_t fullyReadStoredChunks) {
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
            // Discard stale samples outside the requested dimension's vertical window.
            continue;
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
    if (previous && previous->key != key) {
        throw std::invalid_argument("Previous terrain belongs to a different tile");
    }
    if (previous && previous->sampledSections) {
        sectionRange->first = std::min(sectionRange->first, previous->sampledSections->first);
        sectionRange->last = std::max(sectionRange->last, previous->sampledSections->last);
        tile.materialPalette = previous->materialPalette;
        tile.biomePalette = previous->biomePalette;
    } else {
        previous = nullptr;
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
            section.knownAir = snapshot.materialPalette.size() == 1 && !snapshot.extraLayer &&
                std::ranges::all_of(snapshot.mainLayer, [](auto id) { return id == kAirMaterialId; });
            if (section.knownAir) continue;
            section.materials.resize(snapshot.materialPalette.size());
            for (std::size_t index = 1; index < section.materials.size(); ++index) {
                const auto& name = snapshot.materialPalette[index];
                const auto surface = colors.lookup(name).surface;
                if (surface != SpanFlags::None) {
                    section.materials[index] = {materials.intern(name), surface};
                    if (index < snapshot.materialShapes.size()) section.materials[index].shape = snapshot.materialShapes[index];
                    if (isGrassPlant(name) && !isPlantShape(section.materials[index].shape))
                        section.materials[index].shape = 0xc0;
                    if (!section.materials[index].shape) section.materials[index].shape = staticModelShape(name);
                    if (auto fence = fenceShape(name); fence && !hasFenceConnections(section.materials[index].shape))
                        section.materials[index].shape = fence;
                    if (!name.starts_with("minecraft:") && colors.model(name)) section.materials[index].shape = kAddonModelShape;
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
            const auto column = z * kTileCols + x;
            const auto chunkIndex = (z / kSectionSize) * 2 + x / kSectionSize;
            const auto& chunk = sections[chunkIndex];
            bool complete = (fullyReadStoredChunks & (1U << chunkIndex)) || chunk.size() == expected ||
                (previous && previous->sampledSections == sectionRange &&
                previous->coverage[column] != ColumnCoverage::Unknown);
            const auto localX = x % kSectionSize;
            const auto localZ = z % kSectionSize;
            if (previous) {
                // Preserve unobserved blocks, including vertical sections outside the live update.
                for (auto span : previous->columnSpans(column)) {
                    const int end = span.y1;
                    while (span.y0 < end) {
                        const auto sectionY = static_cast<std::int16_t>(detail::floorDiv(span.y0, 16));
                        const auto found = chunk.find(sectionY);
                        const int next = std::min(end, (sectionY + 1) * 16);
                        if (found == chunk.end() || found->second.snapshot->isPlaceholder) {
                            span.y1 = static_cast<std::int16_t>(next);
                            detail::appendSpan(spans[detail::surfaceIndex(span.flags)], span);
                            span.y0 = span.y1;
                            continue;
                        }
                        const auto& snapshot = *found->second.snapshot;
                        if (found->second.knownAir) { span.y0 = static_cast<std::int16_t>(next); continue; }
                        for (; span.y0 < next; ++span.y0) {
                            const auto index = SubChunkSnapshot::blockIndex(localX,
                                static_cast<std::size_t>(span.y0 - sectionY * 16), localZ);
                            // An unknown block can have an opaque or overlay surface. Its old
                            // geometry stays in place until both layers can be sampled.
                            if (snapshot.mainLayer[index] == kUnknownMaterialId ||
                                (snapshot.extraLayer && (*snapshot.extraLayer)[index] == kUnknownMaterialId)) {
                                span.y1 = static_cast<std::int16_t>(span.y0 + 1);
                                detail::appendSpan(spans[detail::surfaceIndex(span.flags)], span);
                            }
                        }
                    }
                }
            }
            for (const auto& [sectionY, section] : chunk) {
                const auto& snapshot = *section.snapshot;
                if (snapshot.isPlaceholder) {
                    complete = false;
                    continue;
                }
                if (section.knownAir) continue;
                const auto biome = section.biomes.at(snapshot.biomeIds[localZ * kSectionSize + localX]);
                for (std::size_t localY = 0; localY < kSectionSize; ++localY) {
                    const auto index = SubChunkSnapshot::blockIndex(localX, localY, localZ);
                    const auto mainId = snapshot.mainLayer[index];
                    const auto extraId = snapshot.extraLayer ? (*snapshot.extraLayer)[index] : kAirMaterialId;
                    if (mainId == kUnknownMaterialId || extraId == kUnknownMaterialId) {
                        complete = false;
                        if (previous) continue;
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
            if (previous) {
                for (auto& layer : spans) {
                    std::ranges::sort(layer, {}, &HeightSpan::y0);
                    std::size_t count = 0;
                    for (const auto span : layer) {
                        if (count && layer[count - 1].y1 == span.y0 && detail::sameSurface(layer[count - 1], span)) {
                            layer[count - 1].y1 = span.y1;
                        } else {
                            layer[count++] = span;
                        }
                    }
                    layer.resize(count);
                }
            }
            detail::appendColumn(tile, column, spans, complete);
        }
    }
    return tile;
}

} // namespace horizon::lod
