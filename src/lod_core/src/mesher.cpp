#include "horizon/lod_core/mesher.hpp"

#include "tile_util.hpp"

#include <bit>
#include <cmath>
#include <compare>
#include <map>
#include <utility>

namespace horizon::lod {
namespace {

struct Interval {
    int first;
    int last;
};

struct Column {
    detail::SurfaceSpans spans;
    std::vector<Interval> solid;
    std::vector<Interval> occupied;
};

// The blockers are sorted, disjoint half-open intervals.
template <class Emit>
void subtract(Interval interval, std::span<const Interval> blockers, Emit emit) {
    auto first = interval.first;
    for (auto it = std::ranges::partition_point(blockers, [&](Interval span) { return span.last <= first; });
         it != blockers.end() && it->first < interval.last; ++it) {
        if (first < it->first) {
            emit(Interval{first, it->first});
        }
        first = std::max(first, it->last);
    }
    if (first < interval.last) {
        emit(Interval{first, interval.last});
    }
}

void extendCoverage(std::vector<Interval>& coverage, const std::vector<HeightSpan>& spans) {
    for (const auto& span : spans) {
        coverage.push_back({span.y0, span.y1});
    }
    std::ranges::sort(coverage, {}, &Interval::first);
    std::size_t size = 0;
    for (const auto current : coverage) {
        if (size != 0 && current.first <= coverage[size - 1].last) {
            coverage[size - 1].last = std::max(coverage[size - 1].last, current.last);
        } else {
            coverage[size++] = current;
        }
    }
    coverage.resize(size);
}

bool covers(std::span<const Interval> coverage, int y) {
    const auto it = std::ranges::partition_point(coverage, [=](Interval span) { return span.last <= y; });
    return it != coverage.end() && it->first <= y;
}

std::vector<Column> visibleColumns(const LodTile& tile, const ColorLut& colors) {
    std::vector<SpanFlags> surfaces;
    for (const auto& name : tile.materialPalette) surfaces.push_back(colors.lookup(name).surface);
    std::vector<Column> output(kTileColumnCount);
    for (std::size_t i = 0; i < output.size(); ++i) {
        auto& column = output[i];
        detail::SurfaceSpans input;
        for (auto span : tile.columnSpans(i)) {
            if (span.y0 >= span.y1) {
                throw std::invalid_argument("Invalid half-open mesh span");
            }
            const auto surface = surfaces.at(span.materialId);
            if (surface == SpanFlags::None) continue;
            if (surface == SpanFlags::Translucent) span.flags = static_cast<std::uint8_t>(surface);
            input[detail::surfaceIndex(span.flags)].push_back(span);
        }
        column.spans[0] = std::move(input[0]);
        extendCoverage(column.solid, column.spans[0]);
        column.occupied = column.solid;
        // An occupied solid voxel hides its stored extra water layer. Open water in the
        // neighboring cells and the exposed part of any partly blocked span survive.
        for (std::size_t surface = 1; surface < column.spans.size(); ++surface) {
            for (auto span : input[surface]) {
                subtract({span.y0, span.y1}, column.occupied, [&](Interval piece) {
                    auto clipped = span;
                    clipped.y0 = static_cast<std::int16_t>(piece.first);
                    clipped.y1 = static_cast<std::int16_t>(piece.last);
                    column.spans[surface].push_back(clipped);
                });
            }
            extendCoverage(column.occupied, column.spans[surface]);
        }
    }
    return output;
}

enum class Normal : std::uint8_t { NegX, PosX, NegY, PosY, NegZ, PosZ };

struct FaceKey {
    Normal normal;
    int plane;
    std::uint16_t material;
    std::uint16_t biome;
    std::uint8_t sky;
    std::uint8_t block;
    std::uint8_t flags;

    auto operator<=>(const FaceKey&) const = default;
};

struct Strip {
    int u;
    int v0;
    int v1;
};

void countFace(FaceCounts& counts, Normal normal) {
    switch (normal) {
    case Normal::PosY: ++counts.top; break;
    case Normal::NegY: ++counts.bottom; break;
    default: ++counts.side; break;
    }
}

std::array<int, 3> point(const FaceKey& face, int u, int v) {
    switch (face.normal) {
    case Normal::NegX:
    case Normal::PosX: return {face.plane, v, u};
    case Normal::NegY:
    case Normal::PosY: return {u, face.plane, v};
    default: return {u, v, face.plane};
    }
}

void emitQuad(TileMesh& mesh, const FaceKey& face, const MaterialStyle& material,
              int u0, int u1, int v0, int v1) {
    const bool opaque = face.flags == static_cast<std::uint8_t>(SpanFlags::Opaque);
    auto& vertices = opaque ? mesh.opaqueVertices : mesh.waterVertices;
    auto& indices = opaque ? mesh.opaqueIndices : mesh.waterIndices;
    if (vertices.size() > std::numeric_limits<std::uint32_t>::max() - 3U) {
        throw std::length_error("Mesh exceeds 32-bit index range");
    }
    const auto index = static_cast<std::uint32_t>(vertices.size());
    const auto direction = static_cast<std::size_t>(face.normal);
    std::array<std::int8_t, 4> normal{};
    normal[direction / 2] = direction % 2 == 0 ? -127 : 127;
    const auto& rgb = face.normal == Normal::PosY ? material.topLinear : material.sideLinear;
    const auto byte = [](float value) {
        return static_cast<std::uint8_t>(std::lround(value * 255.0F));
    };
    const std::array rgba{byte(rgb[0]), byte(rgb[1]), byte(rgb[2]),
                          byte(opaque ? 1.0F : material.alpha)};
    const auto light = static_cast<std::int16_t>((face.sky & 15U) | ((face.block & 15U) << 4U) |
        (face.flags == static_cast<std::uint8_t>(SpanFlags::Water) ? 0x100U : 0U));
    for (const auto position : {point(face, u0, v0), point(face, u1, v0),
                                point(face, u1, v1), point(face, u0, v1)}) {
        vertices.push_back({static_cast<std::int16_t>(position[0]), static_cast<std::int16_t>(position[1]),
                            static_cast<std::int16_t>(position[2]), light, normal, rgba});
    }
    if (face.normal == Normal::NegX || face.normal == Normal::NegY || face.normal == Normal::PosZ) {
        indices.insert(indices.end(), {index, index + 1, index + 2, index, index + 2, index + 3});
    } else {
        indices.insert(indices.end(), {index, index + 2, index + 1, index, index + 3, index + 2});
    }
    countFace(opaque ? mesh.statistics.opaque : mesh.statistics.water, face.normal);
}

void mergePlane(TileMesh& mesh, const FaceKey& face, const MaterialStyle& material,
                const std::vector<Strip>& strips) {
    std::vector<int> edges;
    edges.reserve(strips.size() * 2);
    for (const auto strip : strips) {
        edges.push_back(strip.v0);
        edges.push_back(strip.v1);
    }
    std::ranges::sort(edges);
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

    // The horizontal axis is 32 cells. Compress the other axis by actual span edges.
    static_assert(kTileCols == std::numeric_limits<std::uint32_t>::digits);
    std::vector<std::uint32_t> rows(edges.size() - 1);
    for (const auto strip : strips) {
        const auto first = std::ranges::lower_bound(edges, strip.v0) - edges.begin();
        const auto last = std::ranges::lower_bound(edges, strip.v1) - edges.begin();
        for (auto row = first; row < last; ++row) {
            rows[static_cast<std::size_t>(row)] |= std::uint32_t{1} << strip.u;
        }
    }
    for (std::size_t row = 0; row < rows.size(); ++row) {
        while (rows[row] != 0) {
            const int u0 = std::countr_zero(rows[row]);
            const int run = std::countr_one(rows[row] >> u0);
            const auto mask = run == static_cast<int>(kTileCols) ? ~std::uint32_t{0}
                : ((std::uint32_t{1} << run) - 1U) << u0;
            auto end = row;
            do {
                rows[end++] &= ~mask;
            } while (end < rows.size() && (rows[end] & mask) == mask);
            emitQuad(mesh, face, material, u0, u0 + run, edges[row], edges[end]);
        }
    }
}

} // namespace

std::array<float, 3> computeTileOriginRelative(std::int64_t tileBlockX, std::int64_t tileBlockZ,
                                               double camX, double camY, double camZ) noexcept {
    return {static_cast<float>(static_cast<double>(tileBlockX) - camX), static_cast<float>(-camY),
            static_cast<float>(static_cast<double>(tileBlockZ) - camZ)};
}

TileMesh buildTileMesh(const LodTile& tile, const ColorLut& colors) {
    TileMesh mesh;
    mesh.lod = tile.key.lod;
    const auto size = tileBlockSize(mesh.lod);
    mesh.originBlockX = tile.key.tileX * size;
    mesh.originBlockZ = tile.key.tileZ * size;
    const auto columns = visibleColumns(tile, colors);
    constexpr auto width = static_cast<int>(kTileCols);
    const auto columnAt = [&](int x, int z) -> const Column& {
        return columns[static_cast<std::size_t>(z * width + x)];
    };
    const auto blockersAt = [&](int x, int z, bool opaque) -> std::span<const Interval> {
        if (x < 0 || z < 0 || x >= width || z >= width) {
            return {};
        }
        const auto& column = columnAt(x, z);
        return opaque ? column.solid : column.occupied;
    };
    std::map<FaceKey, std::vector<Strip>> planes;
    for (int z = 0; z < width; ++z) {
        for (int x = 0; x < width; ++x) {
            const auto& column = columnAt(x, z);
            for (std::size_t surface = 0; surface < column.spans.size(); ++surface) {
                const bool opaque = surface == 0;
                const auto& ownCoverage = opaque ? column.solid : column.occupied;
                auto& counts = opaque ? mesh.statistics.rawOpaque : mesh.statistics.rawWater;
                for (const auto& span : column.spans[surface]) {
                    const auto add = [&](Normal normal, int plane, int u, Interval v) {
                        planes[{normal, plane, span.materialId, span.biomeId, span.skyLight,
                                span.blockLight, span.flags}].push_back({u, v.first, v.last});
                        countFace(counts, normal);
                    };
                    if (!covers(ownCoverage, span.y1)) {
                        add(Normal::PosY, span.y1, x, {z, z + 1});
                    }
                    if (!covers(ownCoverage, span.y0 - 1)) {
                        add(Normal::NegY, span.y0, x, {z, z + 1});
                    }
                    const auto side = [&](Normal normal, int plane, int u, int nx, int nz) {
                        if (!opaque && (nx < 0 || nz < 0 || nx >= width || nz >= width)) {
                            return;
                        }
                        subtract({span.y0, span.y1}, blockersAt(nx, nz, opaque),
                                 [&](Interval exposed) { add(normal, plane, u, exposed); });
                    };
                    side(Normal::NegX, x, z, x - 1, z);
                    side(Normal::PosX, x + 1, z, x + 1, z);
                    side(Normal::NegZ, z, x, x, z - 1);
                    side(Normal::PosZ, z + 1, x, x, z + 1);
                }
            }
        }
    }
    std::map<std::pair<std::uint16_t,std::uint16_t>,MaterialStyle> styles;
    for (const auto& [face, strips] : planes) {
        const auto [it, inserted] = styles.try_emplace({face.material,face.biome});
        if (inserted) it->second = colors.tinted(tile.materialPalette.at(face.material),tile.biomePalette.at(face.biome));
        mergePlane(mesh, face, it->second, strips);
    }
    return mesh;
}

} // namespace horizon::lod
