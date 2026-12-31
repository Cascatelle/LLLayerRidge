#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_core/color_lut.hpp"

#include "tile_util.hpp"

#include <optional>
#include <ranges>
#include <tuple>

namespace horizon::lod {
namespace {

struct Endpoint {
    std::int16_t y;
    bool start;
    std::size_t column;
    std::size_t surface;
    HeightSpan span;
};

using ActiveSpans = std::array<std::optional<HeightSpan>, 4>;

std::optional<HeightSpan> chooseSpan(const ActiveSpans& active, const std::vector<std::string>& palette,
                                     bool rejectSparse) {
    // Homogeneous terrain has the same material, shape and biome in each
    // participating column. Only its light needs combining in that case.
    const HeightSpan* first = nullptr;
    unsigned count = 0;
    bool unanimous = true;
    std::uint8_t sky{}, block{};
    for (const auto& span : active) {
        if (!span) continue;
        if (!first) first = &*span;
        unanimous &= span->materialId == first->materialId && span->biomeId == first->biomeId && span->shape == first->shape;
        sky = std::max(sky,span->skyLight);
        block = std::max(block,span->blockLight);
        ++count;
    }
    if (!first || (rejectSparse && count < 2)) return {};
    if (unanimous) {
        auto result = *first;
        result.skyLight = sky;
        result.blockLight = block;
        return result;
    }
    std::optional<HeightSpan> winner;
    int bestVotes = 0;
    for (const auto& candidate : active) {
        if (!candidate) {
            continue;
        }
        const auto votes = static_cast<int>(std::ranges::count_if(active, [&](const auto& other) {
            return other && other->materialId == candidate->materialId;
        }));
        if (!winner || votes > bestVotes || (votes == bestVotes &&
            palette[candidate->materialId] < palette[winner->materialId])) {
            winner = candidate;
            bestVotes = votes;
        }
    }
    if (!winner) return {};
    int bestBiomeVotes = 0, bestShapeVotes = 0;
    for (const auto& span : active) {
        if (!span || span->materialId != winner->materialId) continue;
        winner->skyLight = std::max(winner->skyLight,span->skyLight);
        winner->blockLight = std::max(winner->blockLight,span->blockLight);
        const int shapeVotes = static_cast<int>(std::ranges::count_if(active,[&](const auto& other) {
            return other && other->materialId == span->materialId && other->shape == span->shape;
        }));
        if (shapeVotes > bestShapeVotes || (shapeVotes == bestShapeVotes && span->shape < winner->shape)) {
            winner->shape = span->shape;
            bestShapeVotes = shapeVotes;
        }
        const int votes = static_cast<int>(std::ranges::count_if(active,[&](const auto& other) {
            return other && other->materialId == span->materialId && other->biomeId == span->biomeId;
        }));
        if (votes > bestBiomeVotes || (votes == bestBiomeVotes && span->biomeId < winner->biomeId)) {
            winner->biomeId = span->biomeId;
            bestBiomeVotes = votes;
        }
    }
    return winner;
}

void sweepColumn(const std::vector<std::string>& palette, std::vector<Endpoint>& endpoints,
                 detail::SurfaceSpans& output, bool rejectSparse) {
    std::ranges::sort(endpoints, [](const Endpoint& a, const Endpoint& b) {
        return std::tie(a.y, a.start) < std::tie(b.y, b.start);
    });
    std::array<ActiveSpans, detail::kSurfaceCount> active{};
    std::size_t i = 0;
    while (i < endpoints.size()) {
        const auto y = endpoints[i].y;
        do {
            const auto& event = endpoints[i++];
            auto& slot = active[event.surface][event.column];
            if (event.start) {
                if (slot) {
                    throw std::invalid_argument("Overlapping spans in one child surface class");
                }
                slot = event.span;
            } else {
                slot.reset();
            }
        } while (i < endpoints.size() && endpoints[i].y == y);
        if (i == endpoints.size()) {
            break;
        }
        for (std::size_t surface = 0; surface < output.size(); ++surface) {
            if (auto span = chooseSpan(active[surface], palette, rejectSparse)) {
                span->y0 = y;
                span->y1 = endpoints[i].y;
                detail::appendSpan(output[surface], *span);
            }
        }
    }
}

void enforceBudget(detail::SurfaceSpans& surfaces, std::size_t budget) {
    if (budget == 0) {
        return;
    }
    std::size_t count = 0;
    std::size_t classes = 0;
    for (const auto& spans : surfaces) {
        count += spans.size();
        classes += spans.empty() ? 0U : 1U;
    }
    budget = std::max(budget, classes);
    while (count > budget) {
        auto best = std::tuple{3,std::numeric_limits<int>::max()};
        std::size_t bestSurface = 0;
        std::size_t bestIndex = 0;
        for (std::size_t surface = 0; surface < surfaces.size(); ++surface) {
            const auto& spans = surfaces[surface];
            // Keep the highest surface of each class, including its material and light.
            for (std::size_t i = 0; i + 1 < spans.size(); ++i) {
                const int thickness = spans[i].y1 - spans[i].y0;
                const bool below = i && spans[i-1].y1 == spans[i].y0;
                const bool above = spans[i].y1 == spans[i+1].y0;
                const bool same = (below && spans[i-1].materialId == spans[i].materialId) ||
                    (above && spans[i+1].materialId == spans[i].materialId);
                const auto cost = std::tuple{same ? 0 : (above || below) ? 1 : 2,thickness};
                if (cost < best) {
                    best = cost;
                    bestSurface = surface;
                    bestIndex = i;
                }
            }
        }
        auto& spans = surfaces[bestSurface];
        const bool above = spans[bestIndex].y1 == spans[bestIndex+1].y0;
        if (bestIndex && spans[bestIndex-1].y1 == spans[bestIndex].y0 &&
            (!above || spans[bestIndex-1].materialId == spans[bestIndex].materialId ||
             spans[bestIndex+1].materialId != spans[bestIndex].materialId)) {
            spans[bestIndex - 1].y1 = spans[bestIndex].y1;
        } else if (above) {
            spans[bestIndex + 1].y0 = spans[bestIndex].y0;
        }
        spans.erase(spans.begin() + static_cast<std::ptrdiff_t>(bestIndex));
        --count;
    }
}

} // namespace

bool LodTile::hasBeacon() const {
    const auto it = std::ranges::find(materialPalette,"minecraft:beacon");
    if (it == materialPalette.end()) return false;
    const auto id = static_cast<std::uint16_t>(it - materialPalette.begin());
    return std::ranges::any_of(spans,[=](const HeightSpan& span) { return span.materialId == id; });
}

bool LodTile::hasBamboo() const {
    const auto it = std::ranges::find(materialPalette,"minecraft:bamboo");
    if (it == materialPalette.end()) return false;
    const auto id = static_cast<std::uint16_t>(it - materialPalette.begin());
    return std::ranges::any_of(spans,[=](const HeightSpan& span) { return span.materialId == id; });
}

bool LodTile::hasSurfaceDetail(const ColorLut* resources) const {
    if (key.lod || spans.empty()) return false;
    std::vector<bool> feature;
    std::vector<bool> registeredModel;
    for (const auto& n : materialPalette) {
        registeredModel.push_back(resources && !n.starts_with("minecraft:") && resources->model(n));
        feature.push_back(decorBoxShape(n) || n == "minecraft:hopper" || n == "minecraft:wheat" || n == "minecraft:oak_stairs" || isAnvil(n) || isTorch(n) || isChain(n) || fenceShape(n) || isFenceGate(n) || isChorus(n) ||
            n == "minecraft:bamboo" || n == "minecraft:beacon" || n == "minecraft:portal" ||
            n == "minecraft:end_rod" || n == "minecraft:iron_bars" || n == "minecraft:glass_pane" ||
            n.ends_with("_glass_pane") || n == "minecraft:lantern" || n == "minecraft:soul_lantern" ||
            !n.starts_with("minecraft:"));
    }
    if (std::ranges::find(feature,true) == feature.end()) return false;
    for (std::size_t col=0; col<kTileColumnCount; ++col) {
        int roof = std::numeric_limits<int>::min();
        for (const auto& span : columnSpans(col) | std::views::reverse) {
            if (feature.at(span.materialId) && (span.y1 > roof || span.skyLight >= 8)) {
                const auto& name = materialPalette[span.materialId];
                if (name.starts_with("minecraft:") || !isFullBlockShape(span.shape) || registeredModel[span.materialId]) return true;
            }
            if (span.flags == static_cast<std::uint8_t>(SpanFlags::Opaque) && isFullBlockShape(span.shape))
                roof = std::max<int>(roof,span.y1);
        }
    }
    return false;
}

LodTile downsampleTile(TileKey parentKey, const std::array<const LodTile*, 4>& children,
                       std::int64_t worldEpoch, std::uint64_t revision, DownsampleOptions options) {
    if (parentKey.lod == 0 || parentKey.lod > kMaxLod) {
        throw std::invalid_argument("Parent LOD must have a valid finer level");
    }
    LodTile parent;
    parent.key = parentKey;
    parent.worldEpoch = worldEpoch;
    parent.revision = revision;
    detail::PaletteBuilder materials(parent.materialPalette);
    detail::PaletteBuilder biomes(parent.biomePalette);
    struct ChildPalettes {
        std::vector<std::uint16_t> materialIds;
        std::vector<std::uint16_t> biomeIds;
        std::vector<std::uint8_t> defaultShapes;
    };
    std::array<ChildPalettes, 4> palettes;
    for (std::size_t index = 0; index < children.size(); ++index) {
        const auto* tile = children[index];
        if (!tile) {
            continue;
        }
        const auto& key = tile->key;
        if (key.worldHash != parentKey.worldHash || key.dimension != parentKey.dimension ||
            key.lod + 1 != parentKey.lod || tile->worldEpoch != worldEpoch ||
            key.tileX != static_cast<std::int64_t>(parentKey.tileX) * 2 + static_cast<int>(index % 2) ||
            key.tileZ != static_cast<std::int64_t>(parentKey.tileZ) * 2 + static_cast<int>(index / 2)) {
            throw std::invalid_argument("Child tile key or world epoch does not match its parent");
        }
        if (tile->sampledSections) {
            if (!parent.sampledSections) {
                parent.sampledSections = tile->sampledSections;
            } else {
                parent.sampledSections->first = std::min(parent.sampledSections->first, tile->sampledSections->first);
                parent.sampledSections->last = std::max(parent.sampledSections->last, tile->sampledSections->last);
            }
        }
        palettes[index].materialIds.resize(tile->materialPalette.size(),kUnknownMaterialId);
        palettes[index].biomeIds.resize(tile->biomePalette.size(),kUnknownMaterialId);
        auto& shapes = palettes[index].defaultShapes;
        shapes.reserve(tile->materialPalette.size());
        for (const auto& name : tile->materialPalette) shapes.push_back(staticModelShape(name));
    }

    std::vector<Endpoint> endpoints;
    detail::SurfaceSpans surfaces;
    for (std::size_t z = 0; z < kTileCols; ++z) {
        for (std::size_t x = 0; x < kTileCols; ++x) {
            endpoints.clear();
            for (auto& spans : surfaces) {
                spans.clear();
            }
            const auto childIndex = (z / (kTileCols / 2)) * 2 + x / (kTileCols / 2);
            const auto* child = children[childIndex];
            bool complete = child && (!child->sampledSections || child->sampledSections == parent.sampledSections);
            if (child) {
                const auto fineX = (x * 2) % kTileCols;
                const auto fineZ = (z * 2) % kTileCols;
                for (std::size_t column = 0; column < 4; ++column) {
                    const auto source = (fineZ + column / 2) * kTileCols + fineX + column % 2;
                    complete = complete && child->coverage[source] != ColumnCoverage::Unknown;
                    for (auto span : child->columnSpans(source)) {
                        // A narrow railing must never turn into a solid two-block-wide voxel.
                        if (!span.shape) span.shape = palettes[childIndex].defaultShapes.at(span.materialId);
                        if (isDecorBoxShape(span.shape) || isHopperShape(span.shape) || span.shape == kAddonModelShape || (span.shape & 0xfe) == kAnvilShape || isBambooShape(span.shape) || span.shape == kBeaconShape ||
                            (span.shape >= kChainShape && span.shape <= kHangingLanternShape)) continue;
                        if (isGateShape(span.shape) || isFenceShape(span.shape) || isThinBoxShape(span.shape) || isPlantShape(span.shape) ||
                            isPaneShape(span.shape) || span.shape == 0xd2) continue;
                        if (hasStairCorner(span.shape) && child->materialPalette.at(span.materialId)=="minecraft:oak_stairs")
                            span.shape=static_cast<std::uint8_t>(0x80 | (span.shape&7));
                        if (span.y0 >= span.y1) {
                            throw std::invalid_argument("Invalid half-open child span");
                        }
                        auto& material = palettes[childIndex].materialIds.at(span.materialId);
                        if (material == kUnknownMaterialId) material = materials.intern(child->materialPalette[span.materialId]);
                        auto& biome = palettes[childIndex].biomeIds.at(span.biomeId);
                        if (biome == kUnknownMaterialId) biome = biomes.intern(child->biomePalette[span.biomeId]);
                        span.materialId = material;
                        span.biomeId = biome;
                        const auto surface = detail::surfaceIndex(span.flags);
                        endpoints.push_back({span.y0, true, column, surface, span});
                        endpoints.push_back({span.y1, false, column, surface, span});
                    }
                }
                // Preserve silhouettes in the first reduction. On subsequent reductions
                // a lone occupied child among four observed cells must not grow indefinitely.
                sweepColumn(parent.materialPalette, endpoints, surfaces, complete && parent.key.lod > 1);
                enforceBudget(surfaces, options.maxSpansPerColumn);
            }
            detail::appendColumn(parent, z * kTileCols + x, surfaces, complete);
        }
    }
    return parent;
}

} // namespace horizon::lod
