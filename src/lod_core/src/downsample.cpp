#include "horizon/lod_core/downsample.hpp"

#include "tile_util.hpp"

#include <optional>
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

std::optional<HeightSpan> chooseSpan(const ActiveSpans& active, const std::vector<std::string>& palette) {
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
    return winner;
}

void sweepColumn(const std::vector<std::string>& palette, std::vector<Endpoint>& endpoints,
                 detail::SurfaceSpans& output) {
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
            if (auto span = chooseSpan(active[surface], palette)) {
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
        auto bestThickness = std::numeric_limits<int>::max();
        std::size_t bestSurface = 0;
        std::size_t bestIndex = 0;
        for (std::size_t surface = 0; surface < surfaces.size(); ++surface) {
            const auto& spans = surfaces[surface];
            // Keep the highest surface of each class, including its material and light.
            for (std::size_t i = 0; i + 1 < spans.size(); ++i) {
                const int thickness = spans[i].y1 - spans[i].y0;
                if (thickness < bestThickness) {
                    bestThickness = thickness;
                    bestSurface = surface;
                    bestIndex = i;
                }
            }
        }
        auto& spans = surfaces[bestSurface];
        if (spans[bestIndex].y1 == spans[bestIndex + 1].y0) {
            spans[bestIndex + 1].y0 = spans[bestIndex].y0;
        } else if (bestIndex != 0 && spans[bestIndex - 1].y1 == spans[bestIndex].y0) {
            spans[bestIndex - 1].y1 = spans[bestIndex].y1;
        }
        spans.erase(spans.begin() + static_cast<std::ptrdiff_t>(bestIndex));
        --count;
    }
}

} // namespace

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
        for (const auto& name : tile->materialPalette) {
            palettes[index].materialIds.push_back(materials.intern(name));
        }
        for (const auto& name : tile->biomePalette) {
            palettes[index].biomeIds.push_back(biomes.intern(name));
        }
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
                        if (span.y0 >= span.y1) {
                            throw std::invalid_argument("Invalid half-open child span");
                        }
                        span.materialId = palettes[childIndex].materialIds.at(span.materialId);
                        span.biomeId = palettes[childIndex].biomeIds.at(span.biomeId);
                        const auto surface = detail::surfaceIndex(span.flags);
                        endpoints.push_back({span.y0, true, column, surface, span});
                        endpoints.push_back({span.y1, false, column, surface, span});
                    }
                }
                sweepColumn(parent.materialPalette, endpoints, surfaces);
                enforceBudget(surfaces, options.maxSpansPerColumn);
            }
            detail::appendColumn(parent, z * kTileCols + x, surfaces, complete);
        }
    }
    return parent;
}

} // namespace horizon::lod
