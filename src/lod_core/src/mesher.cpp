#include "horizon/lod_core/mesher.hpp"

#include "tile_util.hpp"
#include "stair_geometry.hpp"
#include "decorative_geometry.hpp"
#include "block_light.hpp"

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

struct MeshSpan {
    int y0, y1; // Eighths of a world block.
    HeightSpan source;
};
using MeshSpans = std::array<std::vector<MeshSpan>, detail::kSurfaceCount>;

struct Column {
    bool unobserved{};
    MeshSpans spans;
    std::vector<Interval> solid;
    std::vector<Interval> occupied, water, foliageShadow;
    std::vector<std::pair<std::string_view, std::vector<Interval>>> cutoutLayers;

    std::span<const Interval> matchingCutout(std::string_view name) const {
        for (const auto& [material, layers] : cutoutLayers)
            if (material == name) return layers;
        return {};
    }
    std::vector<HeightSpan> stairs;
    std::vector<HeightSpan> fences, portals, panels, plants, panes, models, chorus, narrow;
    std::vector<Interval> beaconBase, paneSupports;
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

void extendCoverage(std::vector<Interval>& coverage, const std::vector<MeshSpan>& spans,
                    std::span<const std::uint8_t> cutouts = {}) {
    for (const auto& span : spans) {
        if (!cutouts.empty() && cutouts[span.source.materialId]) continue;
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

bool isBeaconBase(std::string_view name) {
    return name == "minecraft:iron_block" || name == "minecraft:gold_block" || name == "minecraft:emerald_block" ||
           name == "minecraft:diamond_block" || name == "minecraft:netherite_block";
}

std::vector<Column> visibleColumns(const LodTile& tile, const ColorLut& colors,
                                   std::size_t start = 0, std::size_t stride = 1, std::size_t count = kTileColumnCount) {
    std::vector<SpanFlags> surfaces;
    std::vector<std::uint8_t> cutouts;
    std::vector<std::uint8_t> modelShapes;
    std::vector<bool> beaconBase;
    for (const auto& name : tile.materialPalette) {
        const auto& style = colors.lookup(name);
        surfaces.push_back(style.surface);
        cutouts.push_back(std::ranges::any_of(style.faces, [](auto face) { return (face & kFaceCutout) != 0; }));
        beaconBase.push_back(isBeaconBase(name));
        modelShapes.push_back(colors.model(name) ? 0xff : staticModelShape(name));
    }
    std::vector<Column> output(count);
    for (std::size_t i = 0; i < output.size(); ++i) {
        auto& column = output[i];
        const auto sourceColumn = start + stride * i;
        column.unobserved = tile.coverage[sourceColumn] == ColumnCoverage::Unknown && tile.columnSpans(sourceColumn).empty();
        MeshSpans input;
        for (auto span : tile.columnSpans(sourceColumn)) {
            if (span.y0 >= span.y1) {
                throw std::invalid_argument("Invalid half-open mesh span");
            }
            const auto surface = surfaces.at(span.materialId);
            if (surface == SpanFlags::None) continue;
            if (beaconBase[span.materialId]) column.beaconBase.push_back({span.y0,span.y1});
            if (surface == SpanFlags::Translucent && isFullBlockShape(span.shape)) {
                const auto& name = tile.materialPalette[span.materialId];
                if (name.ends_with("glass") || name.ends_with("ice")) column.paneSupports.push_back({span.y0,span.y1});
            }
            if (surface == SpanFlags::Translucent) span.flags = static_cast<std::uint8_t>(surface);
            if (modelShapes[span.materialId] == 0xff) {
                if (!tile.key.lod) column.models.push_back(span);
                continue;
            }
            if (!span.shape) span.shape = modelShapes[span.materialId];
            if (modelShapes[span.materialId]==kChorusStem || modelShapes[span.materialId]==kChorusFlower) {
                if (!tile.key.lod) column.chorus.push_back(span);
                continue;
            }
            if (isDecorBoxShape(span.shape) || isHopperShape(span.shape) || (span.shape & 0xfe) == kAnvilShape || isBambooShape(span.shape) || span.shape == kBeaconShape ||
                (span.shape >= kChainShape && span.shape <= kHangingLanternShape)) {
                if (!tile.key.lod) column.narrow.push_back(span);
                continue;
            }
            if (isPaneShape(span.shape)) {
                if (tile.key.lod == 0) column.panes.push_back(span);
                continue;
            }
            if (isPlantShape(span.shape)) {
                if (tile.key.lod == 0) column.plants.push_back(span);
                continue;
            }
            if (isThinBoxShape(span.shape) || span.shape == 0xd2) {
                if (tile.key.lod == 0) column.panels.push_back(span);
                continue;
            }
            if (isPortalShape(span.shape)) {
                if (!tile.key.lod) column.portals.push_back(span);
                continue;
            }
            if (isGateShape(span.shape) || isFenceShape(span.shape)) {
                if (tile.key.lod == 0) column.fences.push_back(span);
                continue;
            }
            if (tile.key.lod == 0 && (isStairShape(span.shape) ||
                (hasStairCorner(span.shape) && tile.materialPalette[span.materialId]=="minecraft:oak_stairs")) && surface == SpanFlags::Opaque) {
                column.stairs.push_back(span);
                if (cutouts[span.materialId]) continue;
                const int base = (span.shape & 4) ? 4 : 0;
                for (int y = span.y0; y < span.y1; ++y) column.solid.push_back({8*y + base, 8*y + base + 4});
                continue;
            }
            auto& dest = input[detail::surfaceIndex(span.flags)];
            const int low = span.shape >> 4, high = span.shape & 15;
            if (low < high && high <= 8 && (low != 0 || high != 8)) {
                for (int y = span.y0; y < span.y1; ++y) dest.push_back({8*y + low, 8*y + high, span});
            } else {
                dest.push_back({8*span.y0, 8*span.y1, span});
            }
        }
        column.spans[0] = std::move(input[0]);
        extendCoverage(column.solid, column.spans[0], cutouts);
        for (const auto& span : column.spans[0]) {
            if (!cutouts[span.source.materialId]) continue;
            const auto& name = tile.materialPalette[span.source.materialId];
            auto it = std::ranges::find_if(column.cutoutLayers, [&](const auto& item) { return item.first == name; });
            auto& layers = it == column.cutoutLayers.end()
                ? column.cutoutLayers.emplace_back(name, std::vector<Interval>{}).second : it->second;
            if (!layers.empty() && layers.back().last == span.y0) layers.back().last = span.y1;
            else layers.push_back({span.y0,span.y1});
            if (name.ends_with("_leaves") || name == "minecraft:leaves" || name == "minecraft:leaves2" || name.ends_with("_leaves_flowered"))
                column.foliageShadow.push_back({span.y0,span.y1});
        }
        if (!column.foliageShadow.empty()) {
            column.foliageShadow.insert(column.foliageShadow.end(), column.solid.begin(), column.solid.end());
            extendCoverage(column.foliageShadow, {});
        }
        column.occupied = column.solid;
        // An occupied solid voxel hides its stored extra water layer. Open water in the
        // neighboring cells and the exposed part of any partly blocked span survive.
        for (std::size_t surface = 1; surface < column.spans.size(); ++surface) {
            for (auto span : input[surface]) {
                subtract({span.y0, span.y1}, column.occupied, [&](Interval piece) {
                    auto clipped = span;
                    clipped.y0 = piece.first;
                    clipped.y1 = piece.last;
                    column.spans[surface].push_back(clipped);
                });
            }
            extendCoverage(column.occupied, column.spans[surface]);
            if (surface == detail::surfaceIndex(static_cast<std::uint8_t>(SpanFlags::Water)))
                extendCoverage(column.water, column.spans[surface]);
        }
    }
    return output;
}

// Smooth the surface tint across biome boundaries, including both sides of a
// tile edge. A summed-area table keeps the work independent of filter radius.
using WaterTint = std::array<std::uint8_t, 3>;
constexpr int kWaterGrid = static_cast<int>(kTileCols) + 1;
std::vector<WaterTint> waterCornerTints(const LodTile& tile, const TileNeighbors& neighbors, const ColorLut& colors) {
    const int radius = std::max(1, 5 >> tile.key.lod);
    const int width = static_cast<int>(kTileCols);
    const int stride = width + 2*radius + 1;
    using Sum = std::array<int,4>;
    std::vector<Sum> prefix(stride * stride);
    std::map<std::string_view, Sum> palette;
    for (int z = -radius; z < width + radius; ++z) {
        Sum row{};
        for (int x = -radius; x < width + radius; ++x) {
            const int dx = (x >= width) - (x < 0), dz = (z >= width) - (z < 0);
            const auto* source = &tile;
            if (dx && dz) source = neighbors[4 + (dx > 0) + 2*(dz > 0)];
            else if (dx) source = neighbors[dx > 0 ? 1 : 0];
            else if (dz) source = neighbors[dz > 0 ? 3 : 2];
            if (source) {
                const auto spans = source->columnSpans((z - dz*width)*width + x - dx*width);
                if (!spans.empty()) {
                    const auto liquid = std::find_if(spans.rbegin(), spans.rend(), [](const HeightSpan& s) {
                        return s.flags == static_cast<std::uint8_t>(SpanFlags::Water);
                    });
                    const auto& name = source->biomePalette[liquid == spans.rend() ? spans.back().biomeId : liquid->biomeId];
                    const auto [it, added] = palette.try_emplace(name);
                    if (added) {
                        const auto tint = colors.tinted("minecraft:water", name).textureTint;
                        for (int c=0; c<3; ++c) it->second[c] = static_cast<int>(std::lround(tint[c] * 65535));
                        it->second[3] = 1;
                    }
                    for (int c=0; c<4; ++c) row[c] += it->second[c];
                }
            }
            const int i = (z + radius + 1)*stride + x + radius + 1;
            for (int c=0; c<4; ++c) prefix[i][c] = prefix[i-stride][c] + row[c];
        }
    }
    std::vector<WaterTint> result(kWaterGrid * kWaterGrid);
    for (int z=0; z<=width; ++z) for (int x=0; x<=width; ++x) {
        const int a=z*stride+x, b=a+2*radius, c=a+2*radius*stride, d=c+2*radius;
        const auto sum = [&](int channel){return prefix[d][channel]-prefix[c][channel]-prefix[b][channel]+prefix[a][channel];};
        const auto n = sum(3);
        if (n > 0) for (int channel=0; channel<3; ++channel)
            result[z*kWaterGrid+x][channel] = static_cast<std::uint8_t>((sum(channel) + 128*n) / (257*n));
    }
    return result;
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
    std::uint8_t cornerOcclusion; // Two bits per corner in vertex order.

    std::uint8_t waterDepth{}; // Water blocks between this surface and the bed.
    std::uint8_t submerged{};
    std::uint8_t pillar{};
    std::array<std::uint8_t,4> waterDrop{}; // Sixteenths below the full block plane in vertex order.

    std::uint16_t waterGradientCell{};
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
              int u0, int u1, int v0, int v1, int xzUnits = 1, int yUnits = 8) {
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
    // Model-space material face and quarter-turns of its UV for a horizontal pillar.
    constexpr unsigned xFaces[]{2,3,1,0,4,5}, xTurns[]{1,1,1,1,3,1};
    constexpr unsigned zFaces[]{0,1,5,4,2,3}, zTurns[]{1,3,0,2,2,0};
    unsigned modelFace = static_cast<unsigned>(direction), turns = 0;
    if (face.pillar == 0xe1) { modelFace = xFaces[direction]; turns = xTurns[direction]; }
    if (face.pillar == 0xe2) { modelFace = zFaces[direction]; turns = zTurns[direction]; }
    const auto texture = material.faces[modelFace] ? material.faces[modelFace] | (turns << 29) : 0u;
    const std::array<float,3> white{1,1,1};
    const auto& rgb = texture ? ((texture & kFaceTint) ? material.textureTint : white)
                              : (modelFace == static_cast<unsigned>(Normal::PosY) ? material.topLinear : material.sideLinear);
    const auto byte = [](float value) {
        return static_cast<std::uint8_t>(std::lround(value * 255.0F));
    };
    const std::array rgba{byte(rgb[0]), byte(rgb[1]), byte(rgb[2]),
                          byte(opaque ? 1.0F : material.alpha)};
    const auto light = static_cast<std::int16_t>((face.sky & 15U) | ((face.block & 15U) << 4U) |
        (face.flags == static_cast<std::uint8_t>(SpanFlags::Water) ? 0x100U : 0U) | (face.submerged << 13U));
    unsigned corner = 0;
    for (const auto position : {point(face, u0, v0), point(face, u1, v0),
                                point(face, u1, v1), point(face, u0, v1)}) {
        normal[3] = face.waterDepth ? static_cast<std::int8_t>(face.waterDepth) :
            static_cast<std::int8_t>(((face.cornerOcclusion >> (2 * corner)) & 3) * 42);
        auto vertexColor = rgba;
        if (texture & kFaceModelUv) {
            vertexColor[0] = (corner == 1 || corner == 2) ? 255 : 0;
            vertexColor[1] = corner < 2 ? 255 : 0;
            vertexColor[2] = 255;
        }
        const auto height = position[1] * (16 / yUnits) - face.waterDrop[corner++];
        const auto y = detail::floorDiv(height, 16);
        const auto fraction = static_cast<int>(height - 16 * y);
        const auto fx = (position[0] % xzUnits) * (16 / xzUnits);
        const auto fz = (position[2] % xzUnits) * (16 / xzUnits);
        vertices.push_back({static_cast<std::int16_t>(position[0] / xzUnits), static_cast<std::int16_t>(y),
                            static_cast<std::int16_t>(position[2] / xzUnits),
                            static_cast<std::int16_t>(light | ((fraction >> 1) << 9) | ((fraction & 1) << 12)),
                            normal, vertexColor, texture | (std::uint32_t(fx) << 20) | (std::uint32_t(fz) << 24)});
    }
    const bool forward = face.normal == Normal::NegX || face.normal == Normal::NegY || face.normal == Normal::PosZ;
    const auto ao = face.cornerOcclusion;
    if ((ao & 3) + ((ao >> 4) & 3) > ((ao >> 2) & 3) + ((ao >> 6) & 3)) {
        if (forward) indices.insert(indices.end(), {index,index+1,index+3,index+1,index+2,index+3});
        else indices.insert(indices.end(), {index,index+3,index+1,index+1,index+3,index+2});
    } else if (forward) {
        indices.insert(indices.end(), {index, index + 1, index + 2, index, index + 2, index + 3});
    } else {
        indices.insert(indices.end(), {index, index + 2, index + 1, index, index + 3, index + 2});
    }
    countFace(opaque ? mesh.statistics.opaque : mesh.statistics.water, face.normal);
}

void emitModel(TileMesh& mesh, const HeightSpan& span, const BlockModel& model, int x, int z, std::uint32_t textureOverride = 0) {
    for (const auto& face : model) {
        const bool translucent = (face.texture & kFaceGlass) != 0;
        auto& vertices = translucent ? mesh.waterVertices : mesh.opaqueVertices;
        auto& indices = translucent ? mesh.waterIndices : mesh.opaqueIndices;
        for (int y=span.y0; y<span.y1; ++y) {
            if (vertices.size()>UINT32_MAX-4u) throw std::length_error("Block model mesh too large");
            const auto first=static_cast<std::uint32_t>(vertices.size());
            for (unsigned i=0;i<4;++i) {
                const auto& point=face.corners[i];
                const int px=int(detail::floorDiv(point[0],16)),py=int(detail::floorDiv(point[1],16)),pz=int(detail::floorDiv(point[2],16));
                const unsigned fy=point[1]-16*py;
                LodVertex vertex{};
                vertex.x=static_cast<std::int16_t>(x+px);
                vertex.y=static_cast<std::int16_t>(y+py);
                vertex.z=static_cast<std::int16_t>(z+pz);
                vertex.packedLight=static_cast<std::int16_t>(span.skyLight|(span.blockLight<<4)|((fy>>1)<<9)|((fy&1)<<12));
                vertex.normal=isWheatShape(span.shape) ? std::array<std::int8_t,4>{0,127,0,0}
                    : std::array<std::int8_t,4>{face.normal[0],face.normal[1],face.normal[2],0};
                const auto section = static_cast<std::uint8_t>((x>>4) | ((z>>4)<<1));
                vertex.rgba={face.uv[i][0],face.uv[i][1],isWheatShape(span.shape) ? section : std::uint8_t{255},255};
                vertex.faceTexture=(textureOverride ? textureOverride | kFaceModelUv : face.texture)|(std::uint32_t(point[0]-16*px)<<20)|(std::uint32_t(point[2]-16*pz)<<24);
                vertices.push_back(vertex);
            }
            indices.insert(indices.end(),{first,first+2,first+1,first,first+3,first+2});
            if (face.doubleSided) indices.insert(indices.end(),{first,first+1,first+2,first,first+2,first+3});
            const auto normal=std::abs(face.normal[1])>90 ? (face.normal[1]>0?Normal::PosY:Normal::NegY) : Normal::PosX;
            countFace(translucent?mesh.statistics.water:mesh.statistics.opaque,normal);
            countFace(translucent?mesh.statistics.rawWater:mesh.statistics.rawOpaque,normal);
        }
    }
}

void emitPlant(TileMesh& mesh, const HeightSpan& span, MaterialStyle material, int x, int z, bool kelpAbove,
               std::span<const Interval> water, int offsetX = 0, int offsetZ = 0) {
    const auto faces = material.faces;
    for (int y = span.y0; y < span.y1; ++y) {
        unsigned side = (span.shape & 1) ? 3u : 2u;
        // The vanilla pack assigns four animated kelp stems to down/up/north/south and the crown to east.
        if (span.shape == kKelpShape)
            side = y + 1 == span.y1 && !kelpAbove ? 1u : 2u + (static_cast<unsigned>(x + 3*z + y) & 3u);
        if (span.shape == kSeagrassShape) side = 3;
        if (span.shape == kLowerSeagrassShape) side = 2;
        if (span.shape == kUpperSeagrassShape) side = 4;
        if (!faces[side]) continue;
        material.faces.fill(faces[side]);
        for (int slope : {-1, 1}) for (int side : {-1, 1}) {
            const auto normal = side > 0 ? Normal::PosZ : Normal::NegZ;
            // Cutout pixels write opaque depth behind the independent water layer.
            const auto liquid = std::ranges::find_if(water, [y](Interval layer) { return layer.first <= y*8 && y*8 < layer.last; });
            const auto depth = liquid == water.end() ? std::uint8_t{} : static_cast<std::uint8_t>(std::clamp((liquid->last - y*8)/8, 1, 7));
            const FaceKey face{normal, z, span.materialId, span.biomeId, span.skyLight, span.blockLight,
                               static_cast<std::uint8_t>(SpanFlags::Opaque), 0, 0, depth};
            const auto first = mesh.opaqueVertices.size();
            emitQuad(mesh, face, material, x, x + 1, y * 8, (y + 1) * 8);
            for (auto& vertex : std::span(mesh.opaqueVertices).subspan(first)) {
                const int u = vertex.x - x;
                vertex.z = static_cast<std::int16_t>(z + (slope > 0 ? u : 1 - u));
                vertex.x += static_cast<std::int16_t>(detail::floorDiv(offsetX,16));
                vertex.z += static_cast<std::int16_t>(detail::floorDiv(offsetZ,16));
                vertex.faceTexture |= (static_cast<unsigned>(offsetX) & 15u) << 20 |
                                      (static_cast<unsigned>(offsetZ) & 15u) << 24;
                vertex.normal[0] = static_cast<std::int8_t>(-slope * side * 90);
                vertex.normal[2] = static_cast<std::int8_t>(side * 90);
            }
            countFace(mesh.statistics.rawOpaque, normal);
        }
    }
}

void mergePlane(TileMesh& mesh, const FaceKey& face, const MaterialStyle& material,
                const std::vector<Strip>& strips) {
    // Joining non-uniform gradients would stretch one block's contact shadow over the roof.
    if (face.cornerOcclusion != (face.cornerOcclusion & 3) * 0x55 ||
        !std::ranges::all_of(face.waterDrop, [&](auto drop) { return drop == face.waterDrop.front(); })) {
        for (const auto strip : strips)
            emitQuad(mesh, face, material, strip.u, strip.u + 1, strip.v0, strip.v1);
        return;
    }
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

template <class Filled>
void emitStair(TileMesh& mesh, const HeightSpan& span, const MaterialStyle& material,
               int x, int y, int z, unsigned voxels, const Filled& filledOutside) {
    const auto filled = [&](int sx, int sy, int sz) {
        if (sx >= 0 && sx < 2 && sy >= 0 && sy < 2 && sz >= 0 && sz < 2)
            return (voxels & (1u << (4 * sy + 2 * sz + sx))) != 0;
        return filledOutside(2*x + sx, 2*y + sy, 2*z + sz);
    };
    for (int sy = 0; sy < 2; ++sy) for (int sz = 0; sz < 2; ++sz) for (int sx = 0; sx < 2; ++sx) {
        if (!filled(sx,sy,sz)) continue;
        const int px = 2*x + sx, pz = 2*z + sz, py = 8*y + 4*sy;
        const auto face = [&](Normal normal, int plane, int u, int v, int height) {
            emitQuad(mesh, {normal,plane,span.materialId,span.biomeId,span.skyLight,span.blockLight,span.flags,0},
                     material, u, u+1, v, v+height, 2);
            countFace(mesh.statistics.rawOpaque, normal);
        };
        if (!filled(sx-1,sy,sz)) face(Normal::NegX, px, pz, py, 4);
        if (!filled(sx+1,sy,sz)) face(Normal::PosX, px+1, pz, py, 4);
        if (!filled(sx,sy-1,sz)) face(Normal::NegY, py, px, pz, 1);
        if (!filled(sx,sy+1,sz)) face(Normal::PosY, py+4, px, pz, 1);
        if (!filled(sx,sy,sz-1)) face(Normal::NegZ, pz, px, py, 4);
        if (!filled(sx,sy,sz+1)) face(Normal::PosZ, pz+1, px, py, 4);
    }
}

void emitBox(TileMesh& mesh, const HeightSpan& span, const MaterialStyle& material, int x, int y, int z,
             int x0, int y0, int z0, int x1, int y1, int z1, int railAxis = -1, unsigned hiddenFaces = 0) {
    x0 += x*16; x1 += x*16; y0 += y*16; y1 += y*16; z0 += z*16; z1 += z*16;
    const auto face = [&](Normal normal, int plane, int u0, int u1, int v0, int v1) {
        if (hiddenFaces & (1u << static_cast<unsigned>(normal))) return;
        emitQuad(mesh, {normal,plane,span.materialId,span.biomeId,span.skyLight,span.blockLight,span.flags,0},
                 material, u0, u1, v0, v1, 16, 16);
        countFace(span.flags == static_cast<std::uint8_t>(SpanFlags::Opaque) ?
            mesh.statistics.rawOpaque : mesh.statistics.rawWater, normal);
    };
    // Both ends of a rail meet either the center post or the adjacent block.
    if (railAxis != 0) {
        face(Normal::NegX,x0,z0,z1,y0,y1);
        face(Normal::PosX,x1,z0,z1,y0,y1);
    }
    face(Normal::NegY,y0,x0,x1,z0,z1);
    face(Normal::PosY,y1,x0,x1,z0,z1);
    if (railAxis != 2) {
        face(Normal::NegZ,z0,x0,x1,y0,y1);
        face(Normal::PosZ,z1,x0,x1,y0,y1);
    }
}

void emitBambooSpan(TileMesh& mesh, HeightSpan span, const MaterialStyle& material, int x, int z) {
    span.flags = static_cast<std::uint8_t>(SpanFlags::Opaque);
    auto stem = material;
    stem.faces.fill(material.faces[4]);
    const auto noise = std::uint32_t(mesh.originBlockX + x) * 0x85ebca6bu ^
                       std::uint32_t(mesh.originBlockZ + z) * 0xc2b2ae35u;
    const int x0 = 4 + int((noise >> 16) % 5), z0 = 4 + int((noise >> 24) % 5);
    const int width = (span.shape & 1) ? 4 : 3;
    emitBox(mesh,span,stem,x,span.y0,z,x0,0,z0,x0+width,(span.y1-span.y0)*16,z0+width);
    const unsigned leaves = isBambooShape(span.shape) ? (span.shape-kBambooShape)/2 : 0;
    if (leaves) {
        auto leaf = material;
        leaf.faces.fill(material.faces[leaves == 2 ? 3 : 5]);
        emitPlant(mesh,span,leaf,x,z,false,{},x0+width/2-8,z0+width/2-8);
    }
}

void emitBeaconBeam(TileMesh& mesh, const LodTile& tile, std::size_t columnIndex, const ColorLut& colors,
                    HeightSpan beacon, int x, int y, int z) {
    auto part = colors.lookup("minecraft:beacon");
    beacon.flags = static_cast<std::uint8_t>(SpanFlags::Translucent);
    beacon.blockLight = 15;
    bool active = true;
    struct BeamSegment { int y; std::array<float,3> rgb; };
    std::vector<BeamSegment> segments{{y+1,{1,1,1}}};
    bool tinted = false;
    for (const auto& above : tile.columnSpans(columnIndex)) {
        if (above.y1 <= y+1) continue;
        const auto& block = tile.materialPalette[above.materialId];
        if (block.ends_with("_stained_glass") || block.ends_with("_stained_glass_pane")) {
            auto wool = block.substr(0,block.find("_stained_glass")) + "_wool";
            const auto dye = colors.lookup(wool).topLinear;
            for (int glassY = std::max<int>(y+1,above.y0); glassY < above.y1; ++glassY) {
                auto rgb = dye;
                if (tinted) for (unsigned c=0;c<3;++c) rgb[c] = (rgb[c]+segments.back().rgb[c])*0.5F;
                if (rgb != segments.back().rgb) segments.push_back({glassY,rgb});
                tinted = true;
            }
        } else if (colors.lookup(block).surface == SpanFlags::Opaque && isFullBlockShape(above.shape) &&
                   !block.ends_with("_leaves") && block != "minecraft:bedrock" && block != "minecraft:leaves" &&
                   block != "minecraft:leaves2" && !(block.starts_with("minecraft:") && block.ends_with("copper_grate")) &&
                   block != "minecraft:mangrove_roots" && block != "minecraft:mob_spawner" &&
                   block != "minecraft:spawner" && block != "minecraft:scaffolding") {
            active = false;
            break;
        }
    }
    if (!active) return;
    part.faces.fill(0);
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const int top = i+1 < segments.size() ? segments[i+1].y :
            std::min<int>(std::numeric_limits<std::int16_t>::max(),
                std::max({320, y+256, tile.sampledSections ? (tile.sampledSections->last+1)*16 : 320}));
        const int height = top - segments[i].y;
        if (height <= 0) continue;
        part.topLinear = part.sideLinear = segments[i].rgb;
        const auto firstBeamVertex = mesh.waterVertices.size();
        part.alpha = 0.82F;
        emitBox(mesh,beacon,part,x,segments[i].y,z,6,0,6,10,height*16,10,-1,12);
        part.alpha = 0.24F;
        emitBox(mesh,beacon,part,x,segments[i].y,z,4,0,4,12,height*16,12,-1,12);
        for (auto& v : std::span(mesh.waterVertices).subspan(firstBeamVertex)) v.normal[3] = -127;
    }
}

void emitFence(TileMesh& mesh, const HeightSpan& span, const MaterialStyle& material,
               int x, int y, int z, const std::array<bool,4>& connects, bool stackedWall) {
    const auto box = [&](int x0, int y0, int z0, int x1, int y1, int z1, int axis) {
        emitBox(mesh, span, material, x, y, z, x0, y0, z0, x1, y1, z1, axis);
    };
    if (isGateShape(span.shape)) {
        detail::forEachGateBox(span.shape,[&](int x0,int y0,int z0,int x1,int y1,int z1) {
            box(x0,y0,z0,x1,y1,z1,-1);
        });
        return;
    }
    if (span.shape == kWallShape) {
        const int arm = stackedWall ? 16 : 14;
        // Low wall arms meet at the central column. Straight low walls omit the raised post.
        const bool straight = (connects[0] && connects[1] && !connects[2] && !connects[3]) ||
                              (connects[2] && connects[3] && !connects[0] && !connects[1]);
        if (straight && !stackedWall) {
            if (connects[0]) box(0,0,5,16,arm,11,0);
            else box(5,0,0,11,arm,16,2);
        } else {
            box(4,0,4,12,16,12,-1);
            if (connects[0]) box(0,0,5,4,arm,11,0);
            if (connects[1]) box(12,0,5,16,arm,11,0);
            if (connects[2]) box(5,0,0,11,arm,4,2);
            if (connects[3]) box(5,0,12,11,arm,16,2);
        }
        return;
    }
    box(6,0,6,10,16,10,-1);
    for (int low : {6,12}) {
        if (connects[0]) box(0,low,7,6,low+3,9,0);
        if (connects[1]) box(10,low,7,16,low+3,9,0);
        if (connects[2]) box(7,low,0,9,low+3,6,2);
        if (connects[3]) box(7,low,10,9,low+3,16,2);
    }
}

} // namespace

std::array<float, 3> computeTileOriginRelative(std::int64_t tileBlockX, std::int64_t tileBlockZ,
                                               double camX, double camY, double camZ) noexcept {
    return {static_cast<float>(static_cast<double>(tileBlockX) - camX), static_cast<float>(-camY),
            static_cast<float>(static_cast<double>(tileBlockZ) - camZ)};
}

std::optional<TileKey> horizontalNeighbor(TileKey tile, unsigned direction) {
    constexpr std::array<int,8> dx{-1,1,0,0,-1,1,-1,1}, dz{0,0,-1,1,-1,-1,1,1};
    const auto x = std::int64_t(tile.tileX) + dx.at(direction);
    const auto z = std::int64_t(tile.tileZ) + dz.at(direction);
    if (x < INT32_MIN || x > INT32_MAX || z < INT32_MIN || z > INT32_MAX)
        return std::nullopt;
    tile.tileX = static_cast<std::int32_t>(x);
    tile.tileZ = static_cast<std::int32_t>(z);
    return tile;
}

TileMesh buildTileMesh(const LodTile& tile, const ColorLut& colors, const TileNeighbors& neighbors,
                       bool hideUnobservedEdges, std::uint8_t transitionEdges) {
    TileMesh mesh;
    mesh.atlas = colors.atlas();
    mesh.lod = tile.key.lod;
    const auto size = tileBlockSize(mesh.lod);
    mesh.originBlockX = tile.key.tileX * size;
    mesh.originBlockZ = tile.key.tileZ * size;
    const auto lit = tile.key.lod == 0 ? detail::withBlockLight(tile,neighbors) : LodTile{};
    const auto columns = visibleColumns(lit.spans.empty() ? tile : lit, colors);
    constexpr auto width = static_cast<int>(kTileCols);
    std::array<std::vector<Column>,8> borders;
    constexpr std::array<std::size_t,8> first{width-1,0,(width-1)*width,0,width*width-1,(width-1)*width,width-1,0};
    for (unsigned d = 0; d < neighbors.size(); ++d) {
        if (!neighbors[d]) continue;
        if (neighbors[d]->key != horizontalNeighbor(tile.key,d)) throw std::invalid_argument("Wrong mesh neighbor");
        borders[d] = visibleColumns(*neighbors[d], colors, first[d], d < 2 ? width : 1, d < 4 ? width : 1);
    }
    const auto columnAt = [&](int x, int z) -> const Column& {
        return columns[static_cast<std::size_t>(z * width + x)];
    };
    const auto neighboringColumn = [&](int x, int z) -> const Column* {
        if (x >= 0 && x < width && z >= 0 && z < width) {
            return &columnAt(x,z);
        } else {
            const bool outsideX = x < 0 || x >= width;
            if (outsideX && (z < 0 || z >= width)) {
                const auto& corner = borders[4 + (x >= width) + 2 * (z >= width)];
                return corner.empty() ? nullptr : &corner.front();
            }
            const int along = outsideX ? z : x;
            const unsigned d = outsideX ? (x < 0 ? 0 : 1) : (z < 0 ? 2 : 3);
            if (along < 0 || along >= width || borders[d].empty()) return {};
            if (outsideX ? (x < -1 || x > width) : (z < -1 || z > width)) return nullptr;
            return &borders[d][along];
        }
    };
    const auto blockersAt = [&](int x, int z, bool opaque) -> std::span<const Interval> {
        const auto* neighbor = neighboringColumn(x,z);
        if (!neighbor) return {};
        return opaque ? neighbor->solid : neighbor->occupied;
    };
    const auto shadowAt = [&](int x, int z) -> std::span<const Interval> {
        const auto* c = neighboringColumn(x,z);
        if (!c) return {};
        return c->foliageShadow.empty() ? c->solid : c->foliageShadow;
    };
    const auto calculateLiquidDrop = [&](int cornerX, int top, int cornerZ) -> std::uint8_t {
        int sum = 0, weights = 0, maxDrop = 16;
        for (int dz : {-1,0}) for (int dx : {-1,0}) {
            const auto* c = neighboringColumn(cornerX + dx, cornerZ + dz);
            if (!c || c->unobserved) continue;
            if (covers(c->water,top) && covers(c->water,top-1)) return 0;
            const auto& liquid = c->spans[detail::surfaceIndex(static_cast<std::uint8_t>(SpanFlags::Water))];
            const auto it = std::ranges::partition_point(liquid, [&](const auto& span) { return span.y1 < top; });
            if (it == liquid.end() || it->y0 >= top) {
                if (!covers(c->occupied, top-1)) ++weights;
                continue;
            }
            if ((it->source.shape & 0xf8) == 0xf8) return 0;
            maxDrop = std::min(maxDrop,(top-it->y0)*2-1);
            // Adjacent source cells carry more weight than the shallow edge of a stream.
            const unsigned level = (it->source.shape & 0xf8) == 0xf0 ? it->source.shape & 7 : 0;
            const int height = (16 * (8 - int(level)) + 4) / 9;
            const int weight = level == 0 ? 10 : 1;
            sum += height * weight;
            weights += weight;
        }
        return static_cast<std::uint8_t>(std::min(maxDrop,weights ? 16 - (sum + weights/2) / weights : 2));
    };
    struct CachedWaterCorner { int height{INT_MIN}; std::uint8_t drop{}; };
    std::array<CachedWaterCorner,(width+1)*(width+1)> waterCorners;
    const auto liquidDrop = [&](int x, int height, int z) {
        auto& corner = waterCorners[z*(width+1)+x];
        if (corner.height != height) corner = {height, calculateLiquidDrop(x,height,z)};
        return corner.drop;
    };
    const auto findStair = [&](int x, int y, int z) -> std::uint8_t {
        if (const auto* column = neighboringColumn(x,z))
            for (const auto& s : column->stairs) if (s.y0 <= y && y < s.y1) return s.shape;
        return 0;
    };
    const auto stairMask = [&](int x,int y,int z,unsigned shape) {
        if (hasStairCorner(shape) && colors.nativeModels) {
            if (const auto mask=colors.nativeModels->stairOccupancy[shape]) return unsigned(mask);
        }
        return detail::stairVoxels(x,y,z,shape,findStair);
    };
    const auto halfCellFilled = [&](int hx, int hy, int hz) {
        const int x = static_cast<int>(detail::floorDiv(hx,2)), z = static_cast<int>(detail::floorDiv(hz,2));
        const int y = static_cast<int>(detail::floorDiv(hy,2));
        if (auto shape = findStair(x,y,z)) {
            const unsigned bit = 4*(hy - 2*y) + 2*(hz - 2*z) + (hx - 2*x);
            return (stairMask(x,y,z,shape) & (1u << bit)) != 0;
        }
        const auto solid = blockersAt(x,z,true);
        return covers(solid,4*hy) && covers(solid,4*hy+3);
    };
    const auto tints = std::ranges::any_of(columns, [](const auto& c){return !c.water.empty();}) ?
        waterCornerTints(tile, neighbors, colors) : std::vector<WaterTint>{};
    std::map<FaceKey, std::vector<Strip>> planes;
    for (int z = 0; z < width; ++z) {
        for (int x = 0; x < width; ++x) {
            const auto& column = columnAt(x, z);
            for (const auto& span : column.models) emitModel(mesh,span,*colors.model(tile.materialPalette[span.materialId]),x,z);
            for (auto span : column.narrow) {
                const auto& name = tile.materialPalette[span.materialId];
                const auto material = colors.tinted(name, tile.biomePalette[span.biomeId]);
                span.flags = static_cast<std::uint8_t>(SpanFlags::Opaque);
                if (isBambooShape(span.shape)) {
                    emitBambooSpan(mesh,span,material,x,z);
                    continue;
                }
                for (int y = span.y0; y < span.y1; ++y) {
                    if (isDecorBoxShape(span.shape)) {
                        const auto b = detail::decorBox(span.shape);
                        auto boxMaterial = material;
                        if (span.shape == kExtinguishedCampfireShape) detail::useUnlitLogs(boxMaterial);
                        const unsigned hiddenFaces = span.shape == kEndPortalShape ? (63u & ~(1u << 3)) : 0u;
                        emitBox(mesh,span,boxMaterial,x,y,z,b.x0,b.y0,b.z0,b.x1,b.y1,b.z1,-1,hiddenFaces);
                    } else if (isHopperShape(span.shape)) {
                        detail::forEachHopperBox(span.shape, [&](int x0, int y0, int z0, int x1, int y1, int z1) {
                            emitBox(mesh,span,material,x,y,z,x0,y0,z0,x1,y1,z1);
                        });
                    } else if ((span.shape & 0xfe) == kAnvilShape) {
                        const auto box = [&](int x0,int y0,int z0,int x1,int y1,int z1) {
                            auto rotated = material;
                            if (!(span.shape & 1)) {
                                std::swap(x0,z0); std::swap(x1,z1);
                                if (rotated.faces[3]) rotated.faces[3] |= 1u << 29;
                                if (rotated.faces[2]) rotated.faces[2] |= 1u << 29;
                            }
                            emitBox(mesh,span,rotated,x,y,z,x0,y0,z0,x1,y1,z1);
                        };
                        box(2,0,2,14,4,14);
                        box(3,4,4,13,5,12);
                        box(4,5,6,12,10,10);
                        box(0,10,3,16,16,13);
                    } else if (span.shape == kBeaconShape) {
                        auto beacon = span;
                        auto part = material;
                        part.faces.fill(material.faces[2]);
                        emitBox(mesh,span,part,x,y,z,2,0,2,14,3,14);
                        part.faces.fill(material.faces[3]);
                        beacon.blockLight = 15;
                        emitBox(mesh,beacon,part,x,y,z,5,3,5,11,12,11);
                        beacon.flags = static_cast<std::uint8_t>(SpanFlags::Translucent);
                        part.faces.fill(material.faces[0]);
                        part.alpha = material.faces[0] ? 0.82F : 0.22F;
                        emitBox(mesh,beacon,part,x,y,z,0,0,0,16,16,16);
                        bool active = true;
                        for (int dz = -1; dz <= 1 && active; ++dz) for (int dx = -1; dx <= 1; ++dx) {
                            const auto* below = neighboringColumn(x+dx,z+dz);
                            if (!below || !covers(below->beaconBase, y-1)) { active = false; break; }
                        }
                        if (!active) continue;
                        emitBeaconBeam(mesh,tile,z*width+x,colors,beacon,x,y,z);
                    } else if (span.shape >= kTorchShape && span.shape <= kTorchShape+4) {
                        constexpr int offsetX[]{0,-5,5,0,0}, offsetZ[]{0,0,0,-5,5};
                        const int d = span.shape-kTorchShape, sx=offsetX[d], sz=offsetZ[d];
                        const int h = d ? 3 : 0;
                        auto wood = material;
                        wood.faces.fill(0);
                        wood.topLinear = wood.sideLinear = {0.32F,0.17F,0.065F};
                        emitBox(mesh,span,wood,x,y,z,7+sx,h,7+sz,9+sx,h+8,9+sz);
                        wood.topLinear = wood.sideLinear = name=="minecraft:soul_torch" ?
                            std::array{0.13F,0.89F,1.0F} : name.ends_with("redstone_torch") ? material.topLinear : std::array{1.0F,0.76F,0.24F};
                        emitBox(mesh,span,wood,x,y,z,7+sx,h+8,7+sz,9+sx,h+10,9+sz);
                    } else if (span.shape == kLanternShape || span.shape == kHangingLanternShape) {
                        span.blockLight = name == "minecraft:soul_lantern" ? 10 : 15;
                        const int offset = span.shape == kHangingLanternShape ? 1 : 0;
                        emitBox(mesh,span,material,x,y,z,5,offset,5,11,7+offset,11);
                        emitBox(mesh,span,material,x,y,z,6,7+offset,6,10,9+offset,10);
                        if (offset) {
                            auto chain = colors.tinted("minecraft:chain",tile.biomePalette[span.biomeId]);
                            emitBox(mesh,span,chain,x,y,z,7,10,7,9,16,9);
                        }
                    } else {
                        const unsigned axis = std::array{1,0,2}[span.shape-kChainShape];
                        std::array<int,3> lo{7,7,7}, hi{9,9,9};
                        lo[axis] = 0; hi[axis] = 16;
                        emitBox(mesh,span,material,x,y,z,lo[0],lo[1],lo[2],hi[0],hi[1],hi[2]);
                    }
                }
            }
            for (const auto& stem : column.chorus) {
                auto material=colors.tinted(tile.materialPalette[stem.materialId],tile.biomePalette[stem.biomeId]);
                for (int y=stem.y0;y<stem.y1;++y) {
                    if (tile.materialPalette[stem.materialId]=="minecraft:chorus_flower") {
                        const auto texture=material.faces[stem.shape==kDeadChorusFlower?1:0];
                        material.faces.fill(texture);
                        emitBox(mesh,stem,material,x,y,z,1,1,1,15,15,15);
                        continue;
                    }
                    constexpr int dx[]{-1,1,0,0,0,0},dy[]{0,0,-1,1,0,0},dz[]{0,0,0,0,-1,1};
                    unsigned mask=stem.shape & 63;
                    if ((stem.shape & 0xc0)!=0x40) {
                        mask=0;
                        for (unsigned d=0;d<6;++d) {
                            const auto* adj=neighboringColumn(x+dx[d],z+dz[d]);
                            if (adj && (std::ranges::any_of(adj->chorus,[&](const auto& v){return v.y0<=y+dy[d] && y+dy[d]<v.y1;}) ||
                                (d==2 && covers(adj->solid,8*(y-1)+7)))) mask|=1u<<d;
                        }
                    }
                    emitBox(mesh,stem,material,x,y,z,3,3,3,13,13,13,-1,mask);
                    for (unsigned d=0;d<6;++d) if (mask&(1u<<d)) {
                        const int axis=d/2;
                        int lo[]{3,3,3},hi[]{13,13,13};
                        lo[axis]=d%2?13:0; hi[axis]=d%2?16:3;
                        emitBox(mesh,stem,material,x,y,z,lo[0],lo[1],lo[2],hi[0],hi[1],hi[2],-1,1u<<(d^1));
                    }
                }
            }
            for (const auto& plant : column.plants) {
                const bool kelpAbove = plant.shape == kKelpShape && std::ranges::any_of(column.plants,
                    [&](const auto& next) { return next.shape == kKelpShape && next.y0 == plant.y1; });
                auto material = colors.tinted(tile.materialPalette[plant.materialId], tile.biomePalette[plant.biomeId]);
                if (isWheatShape(plant.shape)) {
                    if (const auto face = colors.wheatFace(plant.shape - kWheatShape)) {
                        if (const auto* model = colors.nativeModel(plant.shape)) {
                            emitModel(mesh,plant,*model,x,z,face);
                        }
                    }
                    continue;
                }
                emitPlant(mesh, plant, material, x, z, kelpAbove, column.water);
            }
            for (const auto& pane : column.panes) {
                auto material = colors.tinted(tile.materialPalette[pane.materialId], tile.biomePalette[pane.biomeId]);
                // Bedrock names the broad pane face "north" and the narrow edge "east".
                const auto side = material.faces[4], edge = material.faces[1];
                material.faces.fill(side);
                material.faces[2] = material.faces[3] = edge;
                for (int y = pane.y0; y < pane.y1; ++y) {
                    const auto full = [&](const Column* neighbor, int at) {
                        return neighbor && (covers(neighbor->paneSupports,at) ||
                            (covers(neighbor->solid,8*at) && covers(neighbor->solid,8*at+7)));
                    };
                    const auto connects = [&](const Column* neighbor, int at) {
                        return neighbor && (full(neighbor,at) ||
                            std::ranges::any_of(neighbor->panes, [&](const auto& other) {
                                return other.shape == pane.shape && other.y0 <= at && at < other.y1;
                            }));
                    };
                    const bool west = connects(neighboringColumn(x-1,z),y), east = connects(neighboringColumn(x+1,z),y);
                    const bool north = connects(neighboringColumn(x,z-1),y), south = connects(neighboringColumn(x,z+1),y);
                    const unsigned caps = (connects(&column,y-1) ? 4u : 0u) | (connects(&column,y+1) ? 8u : 0u);
                    const unsigned hidden = caps | unsigned(west) | (unsigned(east)<<1) | (unsigned(north)<<4) | (unsigned(south)<<5);
                    emitBox(mesh,pane,material,x,y,z,7,0,7,9,16,9,-1,hidden);
                    const auto armCaps = [&](const Column* next) {
                        const auto filled = [&](int at) {return full(&column,at) || (connects(&column,at) && connects(next,at));};
                        return (filled(y-1) ? 4u : 0u) | (filled(y+1) ? 8u : 0u);
                    };
                    if (west) emitBox(mesh,pane,material,x,y,z,0,0,7,7,16,9,0,armCaps(neighboringColumn(x-1,z)));
                    if (east) emitBox(mesh,pane,material,x,y,z,9,0,7,16,16,9,0,armCaps(neighboringColumn(x+1,z)));
                    if (north) emitBox(mesh,pane,material,x,y,z,7,0,0,9,16,7,2,armCaps(neighboringColumn(x,z-1)));
                    if (south) emitBox(mesh,pane,material,x,y,z,7,0,9,9,16,16,2,armCaps(neighboringColumn(x,z+1)));
                }
            }
            for (const auto& panel : column.panels) {
                auto material = colors.tinted(tile.materialPalette[panel.materialId], tile.biomePalette[panel.biomeId]);
                const bool rod = panel.shape >= 0xb0 && panel.shape <= 0xb5;
                auto span = panel;
                std::array<int,3> low{}, high{16,16,16};
                if (panel.shape == 0xd2) {
                    high[1] = 1;
                } else if (rod) {
                    const int axis = std::array{1,1,2,2,0,0}[panel.shape - 0xb0];
                    low = {7,7,7}; high = {9,9,9}; low[axis] = 0; high[axis] = 16;
                    span.blockLight = std::max<std::uint8_t>(14, span.blockLight);
                } else {
                    const int axis = std::array{1,1,0,0,2,2}[panel.shape - 0xa0];
                    if (panel.shape & 1) low[axis] = 13;
                    else high[axis] = 3;
                }
                for (int y = span.y0; y < span.y1; ++y) {
                    emitBox(mesh,span,material,x,y,z,low[0],low[1],low[2],high[0],high[1],high[2]);
                    if (rod) {
                        const auto direction = panel.shape - 0xb0;
                        const int axis = std::array{1,1,2,2,0,0}[direction];
                        std::array<int,3> footLow{6,6,6}, footHigh{10,10,10};
                        footLow[axis] = direction%2 ? 0 : 15;
                        footHigh[axis] = footLow[axis]+1;
                        emitBox(mesh,span,material,x,y,z,footLow[0],footLow[1],footLow[2],
                                footHigh[0],footHigh[1],footHigh[2]);
                    }
                }
            }
            for (const auto& portal : column.portals) {
                const auto material = colors.tinted(tile.materialPalette[portal.materialId], tile.biomePalette[portal.biomeId]);
                const bool alongZ = (portal.shape & 1) != 0;
                const int u = 16 * (alongZ ? z : x);
                const int cross = 16 * (alongZ ? x : z);
                for (int side = 0; side < 2; ++side) {
                    const auto normal = alongZ ? (side ? Normal::PosX : Normal::NegX) : (side ? Normal::PosZ : Normal::NegZ);
                    const FaceKey face{normal, cross + (side ? 10 : 6), portal.materialId, portal.biomeId,
                        portal.skyLight, std::max<std::uint8_t>(11, portal.blockLight), portal.flags, 0};
                    emitQuad(mesh, face, material, u, u+16, portal.y0*16, portal.y1*16, 16, 16);
                    countFace(mesh.statistics.rawWater, normal);
                }
            }
            for (const auto& fence : column.fences) {
                const auto material = colors.tinted(tile.materialPalette[fence.materialId],tile.biomePalette[fence.biomeId]);
                for (int y = fence.y0; y < fence.y1; ++y) {
                    const auto connects = [&](int nx, int nz) {
                        const auto* adjacent = neighboringColumn(nx,nz);
                        if (!adjacent) return false;
                        return (covers(adjacent->solid,8*y) && covers(adjacent->solid,8*y+7)) ||
                            std::ranges::any_of(adjacent->fences, [&](const auto& other) {
                                  const bool gateConnects = isGateShape(other.shape) && ((other.shape & 1) ? nz != z : nx != x);
                                  const auto fenceType = [](unsigned shape) { return hasFenceConnections(shape) ? 0x90u : shape; };
                                  return (fenceType(other.shape) == fenceType(fence.shape) || gateConnects) && other.y0 <= y && y < other.y1;
                            });
                    };
                    const bool stackedWall = fence.shape == kWallShape && (covers(column.solid,8*(y+1)) ||
                        std::ranges::any_of(column.fences,[&](const auto& above) {
                            return above.shape == kWallShape && above.y0 <= y+1 && y+1 < above.y1;
                        }));
                    const auto stored = fenceConnections(fence.shape);
                    const std::array connected = hasFenceConnections(fence.shape) ?
                        std::array{bool(stored&1),bool(stored&2),bool(stored&4),bool(stored&8)} :
                        std::array{connects(x-1,z),connects(x+1,z),connects(x,z-1),connects(x,z+1)};
                    if (tile.materialPalette[fence.materialId] == "minecraft:oak_fence" && material.faces[0]) {
                        const unsigned mask = connected[0] | connected[1]<<1 | connected[2]<<2 | connected[3]<<3;
                        if (const auto* model = colors.nativeModel(nativeFenceKey(mask))) {
                            auto block = fence;
                            block.y0 = y; block.y1 = y+1;
                            emitModel(mesh,block,*model,x,z,material.faces[0]);
                            continue;
                        }
                    }
                    emitFence(mesh,fence,material,x,y,z,connected,stackedWall);
                }
            }
            for (const auto& stair : column.stairs) {
                const auto material = colors.tinted(tile.materialPalette[stair.materialId], tile.biomePalette[stair.biomeId]);
                for (int y = stair.y0; y < stair.y1; ++y) {
                    const auto mask = stairMask(x,y,z,stair.shape);
                    if (tile.materialPalette[stair.materialId] == "minecraft:oak_stairs" && material.faces[0]) {
                        if (const auto* model = colors.nativeModel(nativeStairKey(stair.shape,mask))) {
                            auto block = stair;
                            block.y0 = y; block.y1 = y+1;
                            emitModel(mesh,block,*model,x,z,material.faces[0]);
                            continue;
                        }
                    }
                    emitStair(mesh, stair, material, x, y, z, mask, halfCellFilled);
                }
            }
            for (std::size_t surface = 0; surface < column.spans.size(); ++surface) {
                const bool opaque = surface == 0;
                const auto& ownCoverage = opaque ? column.solid : column.occupied;
                auto& counts = opaque ? mesh.statistics.rawOpaque : mesh.statistics.rawWater;
                int bottom = 0, previousEnd = INT_MIN;
                for (const auto& span : column.spans[surface]) {
                    const auto& name = tile.materialPalette[span.source.materialId];
                    const auto same = opaque ? column.matchingCutout(name) : std::span<const Interval>{};
                    const bool leafShell = !mesh.lod && !same.empty() && (name.ends_with("_leaves") || name == "minecraft:leaves" ||
                        name == "minecraft:leaves2" || name.ends_with("_leaves_flowered"));
                    if (previousEnd != span.y0) bottom = span.y0;
                    previousEnd = span.y1;
                    const auto waterDepth = span.source.flags == static_cast<std::uint8_t>(SpanFlags::Water) ?
                        static_cast<std::uint8_t>(std::clamp((span.y1 - bottom + 7) / 8, 1, 127)) : std::uint8_t{};
                    std::array<std::uint8_t,4> drops{};
                    if (waterDepth && !covers(ownCoverage, span.y1)) {
                        drops = {liquidDrop(x,span.y1,z), liquidDrop(x+1,span.y1,z),
                                 liquidDrop(x+1,span.y1,z+1), liquidDrop(x,span.y1,z+1)};
                    }
                    const auto add = [&](Normal normal, int plane, int u, Interval v, std::uint8_t ao = 0) {
                        const auto& source = span.source;
                        std::uint8_t submerged{};
                        if (opaque && normal == Normal::PosY) {
                            const auto water = std::ranges::lower_bound(column.water, plane, {}, &Interval::first);
                            if (water != column.water.end() && water->first == plane)
                                submerged = static_cast<std::uint8_t>(std::clamp((water->last - plane + 7)/8, 1, 7));
                        }
                        std::array<std::uint8_t,4> faceDrop{};
                        if (normal == Normal::PosY) faceDrop = drops;
                        else if (waterDepth && v.last == span.y1 && normal != Normal::NegY) {
                            // Side vertices 2/3 meet the same two corners as the liquid top.
                            if (normal == Normal::NegX) { faceDrop[2] = drops[3]; faceDrop[3] = drops[0]; }
                            if (normal == Normal::PosX) { faceDrop[2] = drops[2]; faceDrop[3] = drops[1]; }
                            if (normal == Normal::NegZ) { faceDrop[2] = drops[1]; faceDrop[3] = drops[0]; }
                            if (normal == Normal::PosZ) { faceDrop[2] = drops[2]; faceDrop[3] = drops[3]; }
                            // An adjacent partial block can hide all but a thin strip of this side.
                            const int exposedHeight = (v.last - v.first) * 2;
                            faceDrop[0] = static_cast<std::uint8_t>(std::max(0, int(faceDrop[3])-exposedHeight));
                            faceDrop[1] = static_cast<std::uint8_t>(std::max(0, int(faceDrop[2])-exposedHeight));
                        }
                        std::uint16_t gradientCell{};
                        if (waterDepth) {
                            const auto i = z*kWaterGrid+x;
                            if (tints[i] != tints[i+1] || tints[i] != tints[i+kWaterGrid] || tints[i] != tints[i+kWaterGrid+1])
                                gradientCell = static_cast<std::uint16_t>(z*width+x+1);
                        }
                        FaceKey key{normal, plane, source.materialId, source.biomeId, source.skyLight,
                                source.blockLight, source.flags, ao, waterDepth, submerged,
                                (source.shape == 0xe1 || source.shape == 0xe2) ? source.shape : std::uint8_t{}, faceDrop, gradientCell};
                        planes[key].push_back({u, v.first, v.last});
                        countFace(counts, normal);
                        if (!leafShell) return;
                        // A canopy silhouette includes the leaves visible through the first layer.
                        // Keep one actual inward layer only where a neighboring leaf exists.
                        key.cornerOcclusion = 0;
                        if (normal == Normal::PosY || normal == Normal::NegY) {
                            key.plane += normal == Normal::PosY ? -8 : 8;
                            const int insideY = normal == Normal::PosY ? key.plane - 1 : key.plane;
                            if (covers(same, insideY)) {
                                planes[key].push_back({u,v.first,v.last});
                                countFace(counts,normal);
                            }
                        } else {
                            const int dx = (normal == Normal::NegX) - (normal == Normal::PosX);
                            const int dz = (normal == Normal::NegZ) - (normal == Normal::PosZ);
                            const auto* behind = neighboringColumn(x+dx,z+dz);
                            if (!behind) return;
                            key.plane += dx + dz;
                            for (const auto layer : behind->matchingCutout(name)) {
                                const int low = std::max(v.first,layer.first), high = std::min(v.last,layer.last);
                                if (low < high) {
                                    planes[key].push_back({u,low,high});
                                    countFace(counts,normal);
                                }
                            }
                        }
                    };
                    if (!covers(ownCoverage, span.y1) && !covers(same, span.y1)) {
                        std::uint8_t ao{};
                        if (opaque && mesh.lod <= 1) {
                            const auto occupied = [&](int dx, int dz) {
                                return covers(shadowAt(x + dx, z + dz), span.y1);
                            };
                            const bool west = occupied(-1,0), east = occupied(1,0);
                            const bool north = occupied(0,-1), south = occupied(0,1);
                            const auto corner = [&](bool a, bool b, int dx, int dz) {
                                return a && b ? 3 : int(a) + int(b) + int(occupied(dx,dz));
                            };
                            ao = static_cast<std::uint8_t>(corner(west,north,-1,-1) | (corner(east,north,1,-1) << 2) |
                                (corner(east,south,1,1) << 4) | (corner(west,south,-1,1) << 6));
                        }
                        add(Normal::PosY, span.y1, x, {z, z + 1}, ao);
                    }
                    if (!covers(ownCoverage, span.y0 - 1) && !covers(same, span.y0 - 1)) {
                        add(Normal::NegY, span.y0, x, {z, z + 1});
                    }
                    const auto side = [&](Normal normal, int plane, int u, int nx, int nz) {
                        const unsigned direction = nx < 0 ? 0 : nx >= width ? 1 : nz < 0 ? 2 : 3;
                        if (opaque && (nx < 0 || nx >= width || nz < 0 || nz >= width) && (transitionEdges & (1u << direction))) {
                            // A different-resolution neighbor has a different height profile.
                            // Close the actual span, including thin bridges and overhangs.
                            add(normal,plane,u,{span.y0,span.y1});
                            return;
                        }
                        const auto* adjacent = neighboringColumn(nx,nz);
                        // A missing streamed column is not evidence of a cliff. Its
                        // true faces will be meshed as soon as that neighbor arrives.
                        if (hideUnobservedEdges && (!adjacent || adjacent->unobserved)) return;
                        if (!opaque && !adjacent) return;
                        const auto emitExposed = [&](Interval exposed) {
                            if (!opaque || mesh.lod > 1) {
                                add(normal, plane, u, exposed);
                                return;
                            }
                            // On a stair-stepped hillside the block below the outward
                            // face shadows its lower corners, even with open sky above.
                            const int tx = nz != z, tz = nx != x;
                            const auto front = shadowAt(nx, nz);
                            const auto left = shadowAt(nx - tx, nz - tz);
                            const auto right = shadowAt(nx + tx, nz + tz);
                            const auto emit = [&](int low, int high) {
                                const auto corner = [&](auto flank, int inner, int outer) {
                                    const bool a = covers(flank, inner), b = covers(front, outer);
                                    return a && b ? 3 : int(a) + int(b) + int(covers(flank, outer));
                                };
                                const auto ao = corner(left,low,low-1) | (corner(right,low,low-1) << 2) |
                                    (corner(right,high-1,high) << 4) | (corner(left,high-1,high) << 6);
                                add(normal, plane, u, {low,high}, static_cast<std::uint8_t>(ao));
                            };
                            if (exposed.last - exposed.first <= 8) {
                                emit(exposed.first, exposed.last);
                            } else {
                                int middle = std::min(exposed.first + 8, exposed.last - 1);
                                emit(exposed.first, middle);
                                if (exposed.last - middle > 8) {
                                    emit(middle, exposed.last - 8);
                                    middle = exposed.last - 8;
                                }
                                emit(middle, exposed.last);
                            }
                        };
                        const auto shared = adjacent && !same.empty() ? adjacent->matchingCutout(name) : std::span<const Interval>{};
                        subtract({span.y0,span.y1}, blockersAt(nx,nz,opaque), [&](Interval piece) {
                            subtract(piece, shared, emitExposed);
                        });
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
    std::vector<std::uint32_t> grateOverlay;
    for (const auto& [face, strips] : planes) {
        const auto [it, inserted] = styles.try_emplace({face.material,face.biome});
        if (inserted) {
            const auto& name = tile.materialPalette.at(face.material);
            it->second = colors.tinted(name,tile.biomePalette.at(face.biome));
            // Keep the physical cutout for meshing. When drawn, the open fraction
            // of a distant grating must blend over the opaque backing or the sky.
            if (name.starts_with("minecraft:") && name.ends_with("copper_grate")) {
                for (auto& texture : it->second.faces)
                    if (texture & kFaceCutout) texture = (texture & ~kFaceCutout) | kFaceGlass;
            }
        }
        const auto surface = detail::surfaceIndex(face.flags);
        auto drawFace = face;
        const bool grate = !surface && (it->second.faces[static_cast<unsigned>(face.normal)] & kFaceGlass);
        if (grate) drawFace.flags = static_cast<std::uint8_t>(SpanFlags::Translucent);
        auto& vertices = drawFace.flags == static_cast<std::uint8_t>(SpanFlags::Opaque) ? mesh.opaqueVertices : mesh.waterVertices;
        const auto first = vertices.size();
        const auto firstIndex = mesh.waterIndices.size();
        mergePlane(mesh, drawFace, it->second, strips);
        if (grate) {
            // The liquid and the grating can share a plane in a waterlogged cell.
            // Draw its filtered holes over the liquid after all ordinary surfaces.
            auto indices = std::span(mesh.waterIndices).subspan(firstIndex);
            grateOverlay.insert(grateOverlay.end(), indices.begin(), indices.end());
            mesh.waterIndices.resize(firstIndex);
        }
        if (mesh.lod != 0 || face.normal != Normal::PosY || face.block == 0 || face.block == 15) continue;
        // Share the lamp sample at a corner between exposed, coplanar faces.
        // A different floor or a roof in the next column must not light this face.
        for (auto& v : std::span(vertices).subspan(first)) {
            unsigned sum{}, count{};
            for (int dz : {-1,0}) for (int dx : {-1,0}) {
                const auto* col = neighboringColumn(v.x+dx,v.z+dz);
                if (!col || covers(col->solid,face.plane)) continue;
                const auto& neighborsAtHeight = col->spans[surface];
                const auto adjacent = std::ranges::lower_bound(neighborsAtHeight,face.plane,{},&MeshSpan::y1);
                if (adjacent != neighborsAtHeight.end() && adjacent->y1 == face.plane) {
                    sum += adjacent->source.blockLight;
                    ++count;
                }
            }
            if (count) v.packedLight = (v.packedLight & ~0xf0) | (((sum+count/2)/count) << 4);
        }
    }
    mesh.waterIndices.insert(mesh.waterIndices.end(), grateOverlay.begin(), grateOverlay.end());
    for (auto& vertex : mesh.waterVertices) {
        if (!(vertex.packedLight & 0x100)) continue;
        const auto& tint = tints[vertex.z*kWaterGrid + vertex.x];
        std::copy(tint.begin(), tint.end(), vertex.rgba.begin());
    }
    return mesh;
}

void appendDistantBamboo(TileMesh& mesh,const LodTile& leaf,const ColorLut& colors) {
    constexpr int width = kTileCols;
    const auto bamboo = std::ranges::find(leaf.materialPalette,"minecraft:bamboo");
    if (bamboo == leaf.materialPalette.end() || !mesh.lod || mesh.lod > 4) return;
    const auto id = static_cast<std::uint16_t>(bamboo-leaf.materialPalette.begin());
    const int stride = 1 << mesh.lod;
    const int offsetX = int(std::int64_t(leaf.key.tileX)*width - mesh.originBlockX);
    const int offsetZ = int(std::int64_t(leaf.key.tileZ)*width - mesh.originBlockZ);
    const auto first = mesh.opaqueVertices.size();
    // An isolated stalk survives every level. Dense stands share one real crown per coarse cell.
    for (int z=0; z<width; z+=stride) for (int x=0; x<width; x+=stride) {
        int best = -1, top = std::numeric_limits<int>::min();
        for (int dz=0; dz<stride; ++dz) for (int dx=0; dx<stride; ++dx) {
            const int column = (z+dz)*width+x+dx;
            for (const auto& span : leaf.columnSpans(column)) {
                if (span.materialId == id && span.y1 > top) {
                    best = column;
                    top = span.y1;
                }
            }
        }
        if (best < 0) continue;
        for (const auto& span : leaf.columnSpans(best)) {
            if (span.materialId == id)
                emitBambooSpan(mesh,span,colors.tinted(*bamboo,leaf.biomePalette[span.biomeId]),
                    offsetX+best%width,offsetZ+best/width);
        }
    }
    for (auto& v : std::span(mesh.opaqueVertices).subspan(first)) v.normal[3] = -64;
}

void appendDistantBeaconBeams(TileMesh& mesh,const LodTile& leaf,const ColorLut& colors,const TileNeighbors& neighbors) {
    constexpr int width = kTileCols;
    const int offsetX = int(std::int64_t(leaf.key.tileX)*width - mesh.originBlockX);
    const int offsetZ = int(std::int64_t(leaf.key.tileZ)*width - mesh.originBlockZ);
    const auto baseAt = [&](int x,int y,int z) {
        const auto dx = (x >= width) - (x < 0), dz = (z >= width) - (z < 0);
        const auto* tile = &leaf;
        if (dx || dz) {
            const int direction = dx && dz ? 4 + (dx > 0) + 2*(dz > 0) : dx ? (dx > 0) : 2 + (dz > 0);
            tile = neighbors[direction];
            if (!tile) return false;
        }
        for (const auto& span : tile->columnSpans((z-dz*width)*width + x-dx*width))
            if (span.y0 <= y && y < span.y1 && isBeaconBase(tile->materialPalette[span.materialId])) return true;
        return false;
    };
    for (int z=0;z<width;++z) for (int x=0;x<width;++x) {
        const int columnIndex = z*width+x;
        for (const auto& span : leaf.columnSpans(columnIndex)) {
            if (leaf.materialPalette[span.materialId] != "minecraft:beacon") continue;
            for (int y=span.y0;y<span.y1;++y) {
                bool powered = true;
                for (int dz=-1;dz<=1 && powered;++dz) for (int dx=-1;dx<=1 && powered;++dx)
                    powered = baseAt(x+dx,y-1,z+dz);
                if (powered) emitBeaconBeam(mesh,leaf,columnIndex,colors,span,offsetX+x,y,offsetZ+z);
            }
        }
    }
}

} // namespace horizon::lod
