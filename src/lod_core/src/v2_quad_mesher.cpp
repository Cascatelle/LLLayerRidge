#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "photon_material.hpp"
#include "stair_geometry.hpp"
#include "decorative_geometry.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace horizon::lod::v2 {
namespace {

constexpr std::array<std::array<int, 3>, 6> kFaceNormal{{
    {-1, 0, 0}, // NegX
    { 1, 0, 0}, // PosX
    { 0,-1, 0}, // NegY
    { 0, 1, 0}, // PosY
    { 0, 0,-1}, // NegZ
    { 0, 0, 1}, // PosZ
}};

// Tangent +U and bitangent +V for each face such that cross_RH(U, V) == +Normal.
constexpr std::array<std::array<int, 3>, 6> kFaceU{{
    {0, 0, 1}, // NegX: +Z
    {0, 1, 0}, // PosX: +Y
    {1, 0, 0}, // NegY: +X
    {0, 0, 1}, // PosY: +Z
    {0, 1, 0}, // NegZ: +Y
    {1, 0, 0}, // PosZ: +X
}};

constexpr std::array<std::array<int, 3>, 6> kFaceV{{
    {0, 1, 0}, // NegX: +Y
    {0, 0, 1}, // PosX: +Z
    {0, 0, 1}, // NegY: +Z
    {1, 0, 0}, // PosY: +X
    {1, 0, 0}, // NegZ: +X
    {0, 1, 0}, // PosZ: +Y
}};

constexpr std::array<int, 6> kFaceAxis{0, 0, 1, 1, 2, 2};
constexpr std::array<bool, 6> kFacePositive{false, true, false, true, false, true};


bool isCutoutMaterial(std::string_view name, const MaterialStyle& style) noexcept {
    if (style.surface == SpanFlags::Water || style.surface == SpanFlags::Translucent) return false;
    for (const auto faceTex : style.faces) {
        if ((faceTex & kFaceCutout) != 0U) return true;
    }
    return isGroundCover(name) || name == "minecraft:ladder" || name == "minecraft:waterlily" || isLeafBlock(name) ||
           isGrassPlant(name) || isSingleFlower(name) || name == "minecraft:bamboo" ||
           isReeds(name) || name == "minecraft:seagrass" || name == "minecraft:tall_seagrass" ||
           name == "minecraft:kelp" || name == "minecraft:kelp_plant" ||
           name.ends_with("copper_grate") || name == "minecraft:iron_bars";
}

MaterialChannel classifyChannel(std::string_view name, const MaterialStyle& style) noexcept {
    if (style.bakedFaces >= 0) {
        if (style.surface == SpanFlags::Translucent) return MaterialChannel::Translucent;
        for (auto face : style.faces) if (face & kFaceCutout) return MaterialChannel::Cutout;
        return MaterialChannel::Opaque;
    }
    if (style.surface == SpanFlags::Water || isWaterBlock(name)) return MaterialChannel::Water;
    if (crossedPlant(name)) return MaterialChannel::Cutout;
    if (style.surface == SpanFlags::Translucent) return MaterialChannel::Translucent;
    if (isCutoutMaterial(name, style)) return MaterialChannel::Cutout;
    return MaterialChannel::Opaque;
}

bool naturalTerrain(std::string_view name) noexcept {
    if (!name.starts_with("minecraft:")) return false;
    name.remove_prefix(10);
    constexpr std::array blocks{"grass", "grass_block", "dirt", "coarse_dirt", "rooted_dirt", "podzol",
        "mycelium", "mud", "clay", "gravel", "sand", "red_sand", "sandstone", "red_sandstone",
        "stone", "granite", "diorite", "andesite", "deepslate", "calcite", "tuff", "dripstone_block",
        "snow", "moss_block", "pale_moss_block", "terracotta", "hardened_clay", "netherrack",
        "basalt", "blackstone", "soul_soil", "soul_sand", "end_stone"};
    return std::ranges::find(blocks, name) != blocks.end();
}

bool stairModel(std::string_view name, unsigned shape) noexcept {
    return name.ends_with("_stairs") && (isStairShape(shape) || hasStairCorner(shape));
}

// Snapshots predating block states still carry the material name.
std::uint8_t defaultShape(std::string_view name) noexcept {
    if (const auto shape = staticModelShape(name)) return shape;
    if (const auto shape = fenceShape(name)) return shape;
    if (isSingleSlab(name)) return 0x04;
    if (name.ends_with("_stairs")) return 0x80;
    if (name == "minecraft:snow_layer") return 1;
    if (isTrapdoor(name)) return 0xa0;
    if (name == "minecraft:end_rod") return 0xb1;
    if (name == "minecraft:portal") return 0x92;
    return 0;
}

bool compoundBoxShape(std::uint8_t shape) noexcept {
    return isGateShape(shape) || isHopperShape(shape) || shape == kLanternShape || shape == kHangingLanternShape ||
           (shape & 0xfe) == kAnvilShape;
}

template<class Emit>
void forEachCompoundBox(std::uint8_t shape, Emit emit) {
    if (isGateShape(shape)) {
        detail::forEachGateBox(shape,[&](int x0,int y0,int z0,int x1,int y1,int z1) {
            emit(packBoxSixteenths(x0,y0,z0,x1,y1,z1));
        });
    } else if (isHopperShape(shape)) {
        detail::forEachHopperBox(shape,[&](int x0,int y0,int z0,int x1,int y1,int z1) {
            emit(packBoxSixteenths(x0,y0,z0,x1,y1,z1));
        });
    } else if ((shape & 0xfe) == kAnvilShape) {
        const auto box = [&](int x0,int y0,int z0,int x1,int y1,int z1) {
            if (!(shape & 1)) { std::swap(x0,z0); std::swap(x1,z1); }
            emit(packBoxSixteenths(x0,y0,z0,x1,y1,z1));
        };
        box(2,0,2,14,4,14);
        box(3,4,4,13,5,12);
        box(4,5,6,12,10,10);
        box(0,10,3,16,16,13);
    } else {
        const int offset = shape == kHangingLanternShape;
        emit(packBoxSixteenths(5,offset,5,11,7+offset,11));
        emit(packBoxSixteenths(6,7+offset,6,10,9+offset,10));
        if (offset) emit(packBoxSixteenths(7,10,7,9,16,9));
    }
}

bool touchesBoundary(std::uint32_t box, unsigned face) noexcept {
    const unsigned shift = 4 * kFaceAxis[face] + (kFacePositive[face] ? 12 : 0);
    return ((box >> shift) & 15u) == (kFacePositive[face] ? 15u : 0u);
}

struct ModelDraw {
    MaterialChannel channel;
    std::uint16_t style;
    bool reverseSide;
};

struct CompiledModel {
    std::vector<ModelDraw> draws;
    std::array<int,3> minCell{}, maxCell{1,1,1};
};

unsigned emissionFlags(std::uint8_t level) {
    return level ? kStyleFlagEmissive | (unsigned(level) << 12) : 0u;
}

CompiledModel compileModel(const BlockModel& model, QuadStyleTable& styles, std::uint8_t emission,
                           std::uint8_t materialId, std::uint32_t blockKey) {
    CompiledModel compiled;
    for (const auto& face : model) {
        const bool blend = (face.texture & kFaceGlass) != 0;
        const bool cutout = (face.texture & kFaceCutout) != 0 && !blend;
        const auto channel = blend ? MaterialChannel::Translucent : cutout ? MaterialChannel::Cutout : MaterialChannel::Opaque;
        const unsigned flags = kStyleFlagModelFace | emissionFlags(emission) | (blend ? kStyleFlagTranslucent : 0u) |
            (cutout ? kStyleFlagCutout : 0u) | (cutout && !face.doubleSided ? kStyleFlagSingleSidedCutout : 0u);
        GpuQuadStyle style{};
        style.channelAndFlags = static_cast<unsigned>(channel) | (flags << 8);
        style.boxMinMax = style.textureTintRgb = 0;
        style.blockKey = blockKey;
        // Rectangular grid order for the vertex shader. A mirrored bone reverses winding.
        std::array<unsigned,4> order{0,3,1,2};
        const auto& p = face.corners;
        int orientation{};
        for (unsigned axis=0; axis<3; ++axis) {
            const auto a=(axis+1)%3, b=(axis+2)%3;
            orientation += face.normal[axis] * ((p[3][a]-p[0][a])*(p[1][b]-p[0][b]) -
                                                (p[3][b]-p[0][b])*(p[1][a]-p[0][a]));
            style.faceTextures[4] |= unsigned(face.normal[axis]+127) << (8*axis);
        }
        if (orientation < 0) std::swap(order[1],order[2]);
        for (unsigned i=0; i<4; ++i) {
            const auto j=order[i];
            for (unsigned axis=0; axis<3; ++axis) {
                style.faceTextures[i] |= unsigned(p[j][axis]+256) << (10*axis);
                compiled.minCell[axis] = std::min(compiled.minCell[axis],int(std::floor(p[j][axis]/16.f)));
                compiled.maxCell[axis] = std::max(compiled.maxCell[axis],int(std::ceil(p[j][axis]/16.f)));
            }
            auto& uvs = i<2 ? style.boxMinMax : style.textureTintRgb;
            uvs |= (unsigned(face.uv[j][0]) | (unsigned(face.uv[j][1]) << 8)) << (16*(i%2));
        }
        style.faceTextures[4] |= std::uint32_t(materialId) << 24;
        style.faceTextures[5] = face.texture;
        compiled.draws.push_back({channel,styles.internRaw(style),face.doubleSided && !cutout});
    }
    return compiled;
}

std::uint32_t boxForShape(std::string_view name, std::uint8_t shape, bool& nonFull) noexcept {
    nonFull = false;
    if (stairModel(name, shape)) {
        nonFull = true;
        return packBoxSixteenths(0, 0, 0, 8, 8, 8);
    }
    if (shape == kAddonModelShape) return packBoxSixteenths(0,0,0,16,16,16);
    if (isGroundCover(name)) {
        nonFull = true;
        return packBoxSixteenths(0,0,0,16,1,16);
    }
    if (isDecorBoxShape(shape)) {
        nonFull = true;
        const auto b = detail::decorBox(shape);
        return packBoxSixteenths(b.x0,b.y0,b.z0,b.x1,b.y1,b.z1);
    }
    if (shape == 0 || isFullBlockShape(shape)) {
        if (name == "minecraft:farmland" || name == "minecraft:grass_path" || name == "minecraft:dirt_path") {
            nonFull = true;
            return packBoxSixteenths(0,0,0,16,15,16);
        }
        return packBoxSixteenths(0, 0, 0, 16, 16, 16);
    }
    // Lower/upper slabs or snow layers (encoded in eighths: low 4 bits = top, high 4 bits = bottom).
    if (shape <= 0x7F && !isGateShape(shape)) {
        const auto bottomEighths = static_cast<std::uint8_t>((shape >> 4U) & 7U);
        const auto topEighths = static_cast<std::uint8_t>(shape & 15U);
        if (topEighths > bottomEighths && topEighths <= 8) {
            nonFull = (bottomEighths != 0 || topEighths != 8);
            return packBoxSixteenths(0, static_cast<std::uint8_t>(bottomEighths * 2), 0,
                                     16, static_cast<std::uint8_t>(topEighths * 2), 16);
        }
    }
    if (isFenceShape(shape)) {
        nonFull = true;
        return shape == kWallShape ? packBoxSixteenths(4, 0, 4, 12, 16, 12)
                             : packBoxSixteenths(6, 0, 6, 10, 16, 10);
    }
    if (isGateShape(shape) || isHopperShape(shape)) {
        nonFull = true;
        return packBoxSixteenths(0, 0, 0, 16, 16, 16); // compound parts supply the actual bounds
    }
    if (isPaneShape(shape)) {
        nonFull = true;
        return packBoxSixteenths(7, 0, 0, 9, 16, 16);
    }
    if (shape == 0xd2 || name.ends_with("_carpet")) {
        nonFull = true;
        return packBoxSixteenths(0, 0, 0, 16, 1, 16);
    }
    if (isBambooShape(shape) || name == "minecraft:bamboo") {
        nonFull = true;
        return packBoxSixteenths(6, 0, 6, 10, 16, 10);
    }
    if (isThinBoxShape(shape)) {
        nonFull = true;
        std::array<int,3> lo{}, hi{16,16,16};
        if (shape >= 0xb0) {
            const int axis = std::array{1,1,2,2,0,0}[shape-0xb0];
            lo = {7,7,7}; hi = {9,9,9};
            lo[axis] = 0; hi[axis] = 16;
        } else {
            const int axis = std::array{1,1,0,0,2,2}[shape-0xa0];
            if (shape & 1) lo[axis] = 13;
            else hi[axis] = 3;
        }
        return packBoxSixteenths(lo[0],lo[1],lo[2],hi[0],hi[1],hi[2]);
    }
    if (shape >= kTorchShape && shape <= kTorchShape + 4) {
        nonFull = true;
        constexpr int x[]{0,-5,5,0,0}, z[]{0,0,0,-5,5};
        const auto dir = shape - kTorchShape;
        const int y = dir ? 3 : 0;
        return packBoxSixteenths(7+x[dir], y, 7+z[dir], 9+x[dir], y+10, 9+z[dir]);
    }
    if (shape >= kChainShape && shape < kChainShape + 3) {
        nonFull = true;
        const auto axis = std::array{1,0,2}[shape-kChainShape];
        std::array<int,3> lo{7,7,7}, hi{9,9,9};
        lo[axis]=0; hi[axis]=16;
        return packBoxSixteenths(lo[0],lo[1],lo[2],hi[0],hi[1],hi[2]);
    }
    if (isPortalShape(shape)) {
        nonFull = true;
        return (shape & 1) ? packBoxSixteenths(7,0,0,9,16,16) : packBoxSixteenths(0,0,7,16,16,9);
    }
    if (isWaterBlock(name) && (shape & 0xF0U) == 0xF0U) {
        const auto level = static_cast<std::uint8_t>(shape & 7U);
        const auto maxY = static_cast<std::uint8_t>(std::clamp(14 - static_cast<int>(level) * 2, 2, 14));
        nonFull = true;
        return packBoxSixteenths(0, 0, 0, 16, maxY, 16);
    }
    return packBoxSixteenths(0, 0, 0, 16, 16, 16);
}

struct SampledVoxel {
    BoundaryState boundary{BoundaryState::KnownAir};
    bool hasMain{};
    std::uint8_t visibleFaces{63}, glassFaces{}, cutoutFaces{};
    bool mainOpaqueFull{};
    bool provenFullSolid{};
    bool partial{};
    bool mainWater{};
    bool mainTranslucent{};
    bool mainCutout{};
    bool foliage{};
    bool mainPlant{};
    bool mainStair{};
    const BlockModel* model{};
    std::uint32_t mainBox{};
    std::uint16_t mainMaterialId{};
    std::uint16_t mainBiomeId{};
    std::uint8_t mainShape{};
    std::uint8_t skyLight{};
    std::uint8_t blockLight{};
    std::uint8_t emission{};
    std::uint8_t modelMaterial{};
    std::uint32_t modelBlockKey{};
    bool fullWidthLayer{};
    std::uint16_t styleId{}, extraStyleId{};
    bool hasExtraWater{};
    std::uint16_t extraMaterialId{};
    std::uint8_t extraShape{};
    const VoxelNodeView* owner{};
};

template<class Cell>
SampledVoxel classifyVoxel(const VoxelNodeView& node, const Cell& cell, const ColorLut& colors) {
    SampledVoxel out{};
    out.owner = &node;
    if constexpr (requires { cell.partial; }) out.partial = cell.partial;
    if (cell.materialId == kUnknownMaterialId) {
        out.boundary = BoundaryState::Unsampled;
        return out;
    }
    out.skyLight = std::min<std::uint8_t>(cell.skyLight, 15U);
    out.blockLight = std::min<std::uint8_t>(cell.blockLight, 15U);
    out.mainBiomeId = cell.biomeId;
    if (cell.materialId != kAirMaterialId && cell.materialId < node.materialPalette.size()) {
        const auto& name = node.materialPalette[cell.materialId];
        const auto material = colors.describe(name);
        out.emission = material.emission(name, cell.shape);
        auto style = material.style;
        if (cell.shape == kExtinguishedCampfireShape) detail::useUnlitLogs(style);
        if (style.surface != SpanFlags::None) {
            out.boundary = BoundaryState::Occupied;
            out.hasMain = true;
            out.mainMaterialId = cell.materialId;
            out.mainShape = style.bakedFaces >= 0 ? kAddonModelShape : cell.shape ? cell.shape : defaultShape(name);
            if (style.bakedFaces >= 0) {
                out.visibleFaces=static_cast<std::uint8_t>(style.bakedFaces);
                for (unsigned d=0;d<6;++d) {
                    if (style.faces[d]&kFaceGlass) out.glassFaces |= 1u<<d;
                    if (style.faces[d]&kFaceCutout) out.cutoutFaces |= 1u<<d;
                }
            } else if (out.mainShape == kEndPortalShape) {
                // Vanilla Bedrock's EndPortalBlockActor draws only the horizontal y=12/16 top plane.
                out.visibleFaces = 1u << static_cast<unsigned>(FaceDir::PosY);
            }
            if (node.key.lod == 0 || style.bakedFaces < 0) out.model = material.model;
            if (out.model) {
                out.modelMaterial = photonMaterial(name,out.mainShape,out.emission);
                out.modelBlockKey = material.blockKey(name, out.mainShape);
            }
            const auto ch = classifyChannel(name, style);
            out.mainWater = (ch == MaterialChannel::Water);
            out.mainTranslucent = (ch == MaterialChannel::Translucent);
            out.mainCutout = (ch == MaterialChannel::Cutout);
            out.foliage = style.bakedFaces < 0 && out.mainCutout && isLeafBlock(name);
            out.mainStair = stairModel(name, out.mainShape);
            out.mainPlant = style.bakedFaces < 0 && out.mainCutout && crossedPlant(name);
            bool nonFull = false;
            out.mainBox = boxForShape(name, out.mainShape, nonFull);
            const bool layer = isSingleSlab(name) || name == "minecraft:snow_layer" || name == "minecraft:farmland" ||
                name == "minecraft:grass_path" || name == "minecraft:dirt_path" || name.ends_with("_carpet") || isGroundCover(name);
            out.fullWidthLayer = layer && nonFull && !out.model && !out.mainPlant &&
                touchesBoundary(out.mainBox,0) && touchesBoundary(out.mainBox,1) &&
                touchesBoundary(out.mainBox,4) && touchesBoundary(out.mainBox,5);
            out.mainOpaqueFull = ch == MaterialChannel::Opaque && style.sealsCell() && !nonFull && !out.model && !compoundBoxShape(out.mainShape);
            out.provenFullSolid = node.key.lod == 0 && !out.partial && out.mainOpaqueFull && !out.mainStair &&
                isFullBlockShape(out.mainShape) && cell.extraMaterialId == kAirMaterialId &&
                style.alpha == 1.0F &&
                std::ranges::none_of(style.faces, [](auto tex) { return (tex & (kFaceCutout | kFaceGlass)) != 0; });
        }
    }
    if (cell.extraMaterialId != kAirMaterialId && cell.extraMaterialId != kUnknownMaterialId &&
        cell.extraMaterialId < node.materialPalette.size()) {
        const auto& extraName = node.materialPalette[cell.extraMaterialId];
        if (isWaterBlock(extraName)) {
            out.boundary = BoundaryState::Occupied;
            out.hasExtraWater = true;
            out.extraMaterialId = cell.extraMaterialId;
            out.extraShape = cell.extraShape;
        }
    }
    return out;
}

// Packed nodes classify each distinct voxel once. Decode the frequently sampled center
// into compact indices, and access the six neighbors directly for boundary and AO samples.
struct MeshWorkspace {
    template<class Key, class Value>
    struct Entry {
        Key key{};
        Value value{};
        std::uint32_t generation{};
    };

    std::array<std::vector<SampledVoxel>, 7> classified;
    std::vector<std::uint16_t> indices;
    std::array<std::vector<std::uint8_t>, 7> inferredLight;
    std::array<std::vector<unsigned>, 16> lightBuckets;
    std::array<std::vector<std::uint16_t>, 7> ctmPalette;
    std::vector<std::uint64_t> emittingPalette;
    std::vector<std::uint16_t> diagonalCtmPalette;
    std::vector<std::uint16_t> biomeIndices;
    struct BiomeTint {
        std::array<float, 3> linear{};
        std::array<std::uint32_t, 3> uniformRgb{}; // 4, 9 or 16 equal samples.
    };
    std::array<std::vector<BiomeTint>, 3> denseBiomeTints;
    std::array<std::array<std::uint64_t, kNodeSliceCount>, kChannelCount> masks;
    std::array<std::array<std::uint32_t, kNodeSize>, kChannelCount> rowValid;
    std::array<std::array<std::uint32_t, kNodeSize>, kNodeSize> transposedCandidates;
    std::array<Entry<unsigned, SampledVoxel>, 512> materials{};
    std::array<Entry<std::uint64_t, std::uint16_t>, 512> ids{};
    // A column's biome may differ with height. Keep the last Y at each X/Z and footprint.
    std::array<std::array<Entry<int, std::uint32_t>, 34 * 34>, 6> sampledTints{};
    std::array<std::array<Entry<std::string_view, std::array<float, 3>>, 64>, 3> biomeTints{};
    std::uint32_t generation{};

    std::uint32_t advance() {
        if (++generation == 0) {
            for (auto& entry : materials) entry.generation = 0;
            for (auto& entry : ids) entry.generation = 0;
            for (auto& plane : sampledTints) for (auto& entry : plane) entry.generation = 0;
            for (auto& table : biomeTints) for (auto& entry : table) entry.generation = 0;
            generation = 1;
        }
        return generation;
    }
};

struct MeshSamples {
    MeshWorkspace& workspace;
    std::array<std::vector<SampledVoxel>, 7>& classified;
    std::vector<std::uint16_t>& indices;
    std::array<std::vector<std::uint8_t>, 7>& inferredLight;
    const VoxelNodeView& node;
    const ColorLut& colors;

    MeshSamples(const VoxelNodeView& source, const ColorLut& lut, QuadStyleTable& styles, MeshWorkspace& work)
        : workspace(work), classified(work.classified), indices(work.indices), inferredLight(work.inferredLight),
          node(source), colors(lut) {
        for (auto& samples : classified) samples.clear();
        for (auto& light : inferredLight) light.clear();
        indices.clear();
        for (unsigned slot = 0; slot < classified.size(); ++slot) {
            const auto* view = slot ? node.neighbors[slot - 1] : &node;
            if (!view || view->knownEmpty) continue;
            auto& samples = classified[slot];
            const auto generation = workspace.advance();
            const auto classify = [&](auto cell) {
                const unsigned key = unsigned(cell.materialId) << 8 | cell.shape;
                auto& entry = workspace.materials[(cell.materialId * 131u + cell.shape) % workspace.materials.size()];
                if (entry.generation != generation || entry.key != key) {
                    auto base = cell;
                    base.extraMaterialId = kAirMaterialId;
                    if constexpr (requires {base.partial;}) base.partial = false;
                    entry = {key, classifyVoxel(*view, base, colors), generation};
                }
                auto sample = entry.value;
                if (cell.materialId == kUnknownMaterialId) return sample;
                sample.mainBiomeId = cell.biomeId;
                sample.skyLight = std::min<unsigned>(cell.skyLight,15);
                sample.blockLight = std::min<unsigned>(cell.blockLight,15);
                if constexpr (requires {cell.partial;}) sample.partial = cell.partial;
                sample.provenFullSolid &= !sample.partial && cell.extraMaterialId == kAirMaterialId;
                if (cell.materialId != kUnknownMaterialId && cell.extraMaterialId &&
                    cell.extraMaterialId < view->materialPalette.size() && isWaterBlock(view->materialPalette[cell.extraMaterialId])) {
                    sample.boundary = BoundaryState::Occupied;
                    sample.hasExtraWater = true;
                    sample.extraMaterialId = cell.extraMaterialId;
                    sample.extraShape = cell.extraShape;
                }
                const auto id = [&](unsigned mat, unsigned shape) {
                    const auto k = (std::uint64_t(mat) << 24) | (unsigned(cell.biomeId) << 8) | shape;
                    auto& pos = workspace.ids[(mat * 131u + cell.biomeId * 17u + shape) % workspace.ids.size()];
                    if (pos.generation != generation || pos.key != k) {
                        pos = {k, styles.intern(view->materialPalette[mat],
                            cell.biomeId < view->biomePalette.size() ? std::string_view(view->biomePalette[cell.biomeId]) :
                            std::string_view("minecraft:plains"), shape, colors), generation};
                    }
                    return pos.value;
                };
                if (!slot && sample.hasMain && !sample.model) sample.styleId = id(sample.mainMaterialId,sample.mainShape);
                if (!slot && sample.hasExtraWater) sample.extraStyleId = id(sample.extraMaterialId,sample.extraShape);
                return sample;
            };
            if (view->packed) {
                samples.reserve(view->packed->palette.size());
                for (const auto& voxel : view->packed->palette)
                    samples.push_back(classify(voxel));
            } else if (!slot) {
                samples.reserve(view->voxels.size());
                for (const auto& voxel : view->voxels)
                    samples.push_back(classify(voxel));
            }
        }
        if (node.packed && node.packed->bits) {
            // 缓存里可能残留调色板被截短的节点。越界索引按"未采样"处理：
            // 一次抛异常会把整个 LOD 会话打崩、远景重载，代价远大于一格空白。
            const auto paletteCount = classified[0].size();
            indices.resize(kNodeVoxelCount);
            bool anyInvalid = false;
            const unsigned bits = node.packed->bits;
            const auto* words = node.packed->words.data();
            const bool validWords = bits <= 16 && node.packed->words.size() >= (kNodeVoxelCount * bits + 63) / 64;
            for (unsigned i = 0; i < indices.size(); ++i) {
                auto index = paletteCount;
                if (validWords) {
                    const unsigned offset = i * bits, shift = offset % 64;
                    const auto* word = words + offset / 64;
                    auto value = *word >> shift;
                    if (shift + bits > 64) value |= word[1] << (64 - shift);
                    index = value & ((1u << bits) - 1);
                }
                if (index >= paletteCount) {
                    index = paletteCount;
                    anyInvalid = true;
                }
                indices[i] = static_cast<std::uint16_t>(index);
            }
            if (anyInvalid) {
                SampledVoxel unknownSlot{};
                unknownSlot.boundary = BoundaryState::Unsampled;
                classified[0].push_back(unknownSlot);
            }
        }
    }

    const SampledVoxel& rawCenter(std::size_t i) const {
        return classified[0][node.packed ? (indices.empty() ? 0 : indices[i]) : i];
    }

    SampledVoxel rawNeighbor(std::size_t face, unsigned i) const {
        const auto& view = *node.neighbors[face];
        if (view.knownEmpty) {
            // Empty nodes have no occlusion or geometry, but are still sampled
            // air. Keep their native light across the node boundary.
            SampledVoxel air{};
            if (const auto* packed = view.packed) {
                const auto index = packed->paletteIndex(i);
                if (index < packed->palette.size()) {
                    air.skyLight = std::min<std::uint8_t>(15, packed->palette[index].skyLight);
                    air.blockLight = std::min<std::uint8_t>(15, packed->palette[index].blockLight);
                }
            }
            return air;
        }
        if (view.packed) {
            const auto index = view.packed->paletteIndex(i);
            if (index >= classified[face + 1].size()) {
                static const SampledVoxel unknown = [] {
                    SampledVoxel value{};
                    value.boundary = BoundaryState::Unsampled;
                    return value;
                }();
                return unknown;
            }
            return classified[face + 1][index];
        }
        if (!view.knownEmpty && !view.voxels.empty()) return classifyVoxel(view, view.voxels[i], colors);
        SampledVoxel air{};
        air.owner = &view;
        return air;
    }

    // Saved subchunks carry block states but can have no light layer. Work in mesh-local
    // storage so older recorded nodes benefit without touching the player's world/cache.
    void restoreLight() {
        if (node.key.lod >= 4) return;
        const int step = 1 << node.key.lod;
        constexpr int strides[]{1,1024,32};
        const auto needsLight = [&](unsigned slot, unsigned i, const SampledVoxel& source) {
            if (source.blockLight < source.emission) return true;
            // Importers retain emission at the source even when propagation is missing.
            // Check this lamp's open neighbors so a native-lit portion of a mixed page
            // cannot suppress a different saved lamp's reconstruction.
            for (unsigned face=0;face<6;++face) {
                const int stride=strides[face/2], axis=(i/stride)&31, dir=(face&1)?1:-1;
                unsigned nextSlot=slot;
                int next=int(i)+dir*stride;
                if (axis+dir<0 || axis+dir>=32) {
                    if (slot && slot-1 != (face^1u)) continue;
                    nextSlot=slot ? 0 : face+1;
                    next-=dir*32*stride;
                }
                if (nextSlot && !node.neighbors[nextSlot-1]) {
                    if (node.neighborState[nextSlot-1] == BoundaryState::KnownAir) return true;
                    continue;
                }
                const auto other = nextSlot ? rawNeighbor(nextSlot-1,next) : rawCenter(next);
                if (other.boundary != BoundaryState::Unsampled && !other.mainOpaqueFull &&
                    other.blockLight + step < source.emission) return true;
            }
            return false;
        };
        auto& buckets = workspace.lightBuckets;
        for (auto& bucket : buckets) bucket.clear();
        auto add = [&](unsigned slot, unsigned index, unsigned level, bool propagate = true) {
            auto& field = inferredLight[slot];
            if (field.empty()) field.resize(kNodeVoxelCount);
            if (field[index] >= level) return;
            field[index] = static_cast<std::uint8_t>(level);
            if (propagate && level > unsigned(step)) buckets[level].push_back(slot * kNodeVoxelCount + index);
        };
        for (unsigned slot = 0; slot < 7; ++slot) {
            const auto* view = slot ? node.neighbors[slot-1] : &node;
            if (!view || view->knownEmpty) continue;
            const auto& palette = classified[slot];
            const auto* packed = view->packed;
            const auto isEmitter = [&](const auto& sample) { return sample.emission > step; };
            if (!palette.empty()) {
                if (std::ranges::none_of(palette, isEmitter)) continue;
            } else if (std::ranges::none_of(view->materialPalette, [&](const auto& id) {
                           return colors.emission(id) > step;
                       })) continue;
            auto& emitting = workspace.emittingPalette;
            if (packed) {
                emitting.assign((palette.size() + 63) / 64, 0);
                for (std::size_t id = 0; id < palette.size(); ++id) {
                    if (isEmitter(palette[id])) emitting[id >> 6] |= std::uint64_t{1} << (id & 63);
                }
            }
            const auto paletteIndex = [&](unsigned i) {
                if (!packed) return i;
                if (!slot) return indices.empty() ? 0U : unsigned(indices[i]);
                return packed->paletteIndex(i);
            };
            // Preserve ascending voxel order. With a step of 1 the existing
            // test admits distances 0..14, and at larger steps ceil(15/step) cells.
            std::array<unsigned, 3> first{}, end{32, 32, 32};
            if (slot) {
                const auto face = slot - 1;
                const auto depth = (15u + step - 1) / step;
                if (face & 1) end[face / 2] = depth;
                else first[face / 2] = 32 - depth;
            }
            for (unsigned y = first[1]; y < end[1]; ++y)
                for (unsigned z = first[2]; z < end[2]; ++z)
                    for (unsigned x = first[0]; x < end[0]; ++x) {
                        const auto i = voxelIndex(x, y, z);
                        const SampledVoxel* sample;
                        SampledVoxel unpacked;
                        if (packed) {
                            const auto id = paletteIndex(i);
                            if (id >= palette.size() || !(emitting[id >> 6] & (std::uint64_t{1} << (id & 63))))
                                continue;
                            sample = &palette[id];
                        } else if (slot) {
                            unpacked = rawNeighbor(slot - 1, i);
                            if (!isEmitter(unpacked)) continue;
                            sample = &unpacked;
                        } else {
                            sample = &palette[i];
                            if (!isEmitter(*sample)) continue;
                        }
                        if (packed && x > first[0] && x + 1 < end[0] && y > first[1] && y + 1 < end[1] &&
                            z > first[2] && z + 1 < end[2]) {
                            if (!packed->bits && sample->blockLight >= sample->emission) continue;
                            // A buried source still needs its own light. Its propagation
                            // is redundant only if each adjacent emitter is opaque or
                            // supplies at least the same light independently.
                            if (sample->blockLight < sample->emission &&
                                std::ranges::all_of(strides, [&](int stride) {
                                    for (const int offset : {-stride, stride}) {
                                        const auto id = paletteIndex(i + offset);
                                        if (id >= palette.size()) return false;
                                        const auto& peer = palette[id];
                                        if (peer.emission < sample->emission ||
                                            (!peer.mainOpaqueFull && peer.blockLight >= peer.emission)) return false;
                                    }
                                    return true;
                                })) {
                                add(slot, i, sample->emission, false);
                                continue;
                            }
                        }
                        if (needsLight(slot, i, *sample)) add(slot, i, sample->emission);
                    }
        }
        for (int level=15; level>step; --level) for (auto pos : buckets[level]) {
            const unsigned slot=pos/kNodeVoxelCount, i=pos%kNodeVoxelCount;
            if (inferredLight[slot][i] != level) continue;
            for (unsigned face=0; face<6; ++face) {
                const int stride=strides[face/2], axis=(i/stride)&31, dir=(face&1)?1:-1;
                unsigned nextSlot=slot;
                int next=int(i)+dir*stride;
                if (axis+dir<0 || axis+dir>=32) {
                    if (slot && slot-1 != (face^1u)) continue;
                    nextSlot=slot ? 0 : face+1;
                    next-=dir*32*stride;
                }
                if (!inferredLight[nextSlot].empty() && inferredLight[nextSlot][next]>=level-step) continue;
                if (nextSlot && !node.neighbors[nextSlot-1] && node.neighborState[nextSlot-1]!=BoundaryState::KnownAir) continue;
                if (!nextSlot || node.neighbors[nextSlot-1]) {
                    const auto s=nextSlot ? rawNeighbor(nextSlot-1,next) : rawCenter(next);
                    if (s.boundary==BoundaryState::Unsampled || s.mainOpaqueFull) continue;
                }
                add(nextSlot,next,level-step);
            }
        }
    }
    SampledVoxel lit(SampledVoxel sample, unsigned slot, unsigned i) const {
        if (!inferredLight[slot].empty()) sample.blockLight=std::max(sample.blockLight,inferredLight[slot][i]);
        return sample;
    }
    std::uint8_t centerBlockLight(unsigned i, std::uint8_t base) const noexcept {
        return inferredLight[0].empty() ? base : std::max(base, inferredLight[0][i]);
    }
    const SampledVoxel& operator[](unsigned i) const { return rawCenter(i); }
};

// 34x34x34 padded L1-friendly bitflag grid for O(1) AO & water-column lookups.
// bit 0: mainOpaqueFull, bit 1: foliage, bit 2: water (mainWater || hasExtraWater).
constexpr unsigned kPaddedSize = kNodeSize + 2U;
constexpr unsigned kPaddedCount = kPaddedSize * kPaddedSize * kPaddedSize;
inline unsigned paddedIndex(int x, int y, int z) noexcept {
    return static_cast<unsigned>(x + 1) + kPaddedSize * (static_cast<unsigned>(z + 1) + kPaddedSize * static_cast<unsigned>(y + 1));
}

inline std::uint8_t voxelBitflags(const SampledVoxel& s) noexcept {
    const bool opaqueFullNonPartial = s.mainOpaqueFull && !s.partial;
    const bool occ = s.boundary == BoundaryState::Occupied;
    const bool fullBox = s.mainBox == packBoxSixteenths(0, 0, 0, 16, 16, 16);
    const bool specAll = occ && (!fullBox || s.partial || s.mainStair || compoundBoxShape(s.mainShape));
    const bool specF0 = occ && (s.model != nullptr || s.mainPlant || isPaneShape(s.mainShape) || isFenceShape(s.mainShape));
    return static_cast<std::uint8_t>((s.mainOpaqueFull ? 1U : 0U) |
                                     (s.foliage ? 2U : 0U) |
                                     ((s.mainWater || s.hasExtraWater) ? 4U : 0U) |
                                     (opaqueFullNonPartial ? 8U : 0U) |
                                     (occ ? 16U : 0U) |
                                     (specAll ? 32U : 0U) |
                                     (specF0 ? 64U : 0U));
}

struct NodeBitmasks {
    std::array<std::uint8_t, kPaddedCount> flags{};
    // Dense CTM material id per padded cell (zero for non-CTM materials) for O(1) neighbour masks.
    std::array<std::uint16_t, kPaddedCount> ctmIds{};
    // All source rows are contiguous in X. The two Y/Z halos are padded;
    // X halos live in flags and contribute the missing bit on a shift.
    std::array<std::array<std::uint32_t, 34>, 34> opaqueYZ{};
    std::array<std::array<std::uint32_t, 32>, 32> occYZ{};
    std::array<std::array<std::uint32_t, 32>, 32> specialYZ{};
    std::array<std::array<std::uint32_t, 32>, 32> specialNegX{};
};

void buildPaddedFlags(const VoxelNodeView& node, const MeshSamples& center, NodeBitmasks& bm, bool ctm) {
    bm.flags.fill(0);
    auto& ctmPalette = center.workspace.ctmPalette;
    if (ctm) {
        bm.ctmIds.fill(0);
        for (unsigned slot = 1; slot < ctmPalette.size(); ++slot) {
            auto& mapping = ctmPalette[slot];
            mapping.clear();
            if (const auto* view = node.neighbors[slot - 1]) {
                mapping.reserve(view->materialPalette.size());
                for (const auto& name : view->materialPalette) mapping.push_back(center.colors.ctmId(name));
            }
        }
    }
    const auto ctmOf = [&](unsigned slot, const SampledVoxel& s) -> std::uint16_t {
        if (!ctm || !s.hasMain || s.mainMaterialId >= ctmPalette[slot].size()) return 0;
        return ctmPalette[slot][s.mainMaterialId];
    };
    for (auto& plane : bm.opaqueYZ) plane.fill(0);
    // Build the bit planes and padded flags in a single contiguous pass.
    for (int y = 0; y < 32; ++y) {
        const unsigned yBase = static_cast<unsigned>(y + 1) * kPaddedSize * kPaddedSize;
        for (int z = 0; z < 32; ++z) {
            const unsigned rowDst = yBase + static_cast<unsigned>(z + 1) * kPaddedSize + 1U;
            const unsigned rowSrc = voxelIndex(0, y, z);
            std::uint32_t rowOpaque = 0U;
            std::uint32_t rowOcc = 0U;
            std::uint32_t rowSpecial = 0U;
            std::uint32_t rowSpecialNegX = 0U;
            for (int x = 0; x < 32; ++x) {
                const auto& sample = center.rawCenter(rowSrc + static_cast<unsigned>(x));
                const std::uint8_t fl = voxelBitflags(sample);
                bm.flags[rowDst + static_cast<unsigned>(x)] = fl;
                if (ctm) bm.ctmIds[rowDst + static_cast<unsigned>(x)] = ctmOf(0, sample);
                const std::uint32_t xBit = 1U << static_cast<unsigned>(x);
                if (fl & 8U) rowOpaque |= xBit;
                if (fl & 16U) rowOcc |= xBit;
                if (fl & 32U) rowSpecial |= xBit;
                if (fl & 64U) rowSpecialNegX |= xBit;
            }
            bm.opaqueYZ[y + 1][z + 1] = rowOpaque;
            bm.occYZ[y][z] = rowOcc;
            bm.specialYZ[y][z] = rowSpecial;
            bm.specialNegX[y][z] = rowSpecialNegX;
        }
    }
    // 6 face halos (32x32 each; edge/corner strips stay 0 = KnownAir matching sampleAt).
    for (unsigned face = 0; face < 6; ++face) {
        if (node.neighborState[face] != BoundaryState::Occupied || node.neighbors[face] == nullptr) continue;
        const int axis = kFaceAxis[face];
        const int dstCoord = kFacePositive[face] ? 32 : -1;
        const int srcCoord = kFacePositive[face] ? 0 : 31;
        for (int b = 0; b < 32; ++b) {
            for (int a = 0; a < 32; ++a) {
                int dp[3]{};
                int sp[3]{};
                dp[axis] = dstCoord;
                sp[axis] = srcCoord;
                dp[(axis + 1) % 3] = sp[(axis + 1) % 3] = a;
                dp[(axis + 2) % 3] = sp[(axis + 2) % 3] = b;
                const auto s = center.rawNeighbor(face, voxelIndex(sp[0], sp[1], sp[2]));
                const std::uint8_t fl = voxelBitflags(s);
                bm.flags[paddedIndex(dp[0], dp[1], dp[2])] = fl;
                if (ctm) bm.ctmIds[paddedIndex(dp[0], dp[1], dp[2])] = ctmOf(face + 1, s);
                if (axis != 0 && (fl & 8U))
                    bm.opaqueYZ[dp[1] + 1][dp[2] + 1] |= 1U << static_cast<unsigned>(dp[0]);
            }
        }
    }
    if (ctm) {
        auto& diagonalIds = center.workspace.diagonalCtmPalette;
        for (unsigned corner = 0; corner < node.biomeDiagonals.size(); ++corner) {
            const auto* diagonal = node.biomeDiagonals[corner];
            if (!diagonal || diagonal->knownEmpty) continue;
            const int x = (corner & 1) ? 32 : -1, z = (corner & 2) ? 32 : -1;
            diagonalIds.clear();
            for (const auto& name : diagonal->materialPalette) {
                const auto id = center.colors.ctmId(name);
                diagonalIds.push_back(id && center.colors.lookup(name).surface != SpanFlags::None ? id : 0);
            }
            if (std::ranges::none_of(diagonalIds, [](auto id) { return id != 0; })) continue;
            for (int y = 0; y < 32; ++y) {
                const auto paletteId = diagonal->paletteIndex(voxelIndex(x & 31, y, z & 31));
                if (paletteId >= diagonal->palette.size()) continue;
                const auto id = diagonal->palette[paletteId].materialId;
                if (id != kAirMaterialId && id < diagonalIds.size())
                    bm.ctmIds[paddedIndex(x, y, z)] = diagonalIds[id];
            }
        }
    }
}

// Reorient 32 X-contiguous rows in place. The output row i contains input bit i
// from each row, in the same order as the face's greedy U coordinate.
void transposeRows(std::array<std::uint32_t, kNodeSize>& rows, std::uint32_t active) {
    // Partial layers often have just one or two rows. Scatter their set bits
    // without paying for a full 32x32 transpose.
    if (std::popcount(active) <= 4) {
        std::array<std::uint32_t, kNodeSize> transposed{};
        while (active) {
            const auto row = std::countr_zero(active);
            active &= active - 1;
            for (auto bits = rows[row]; bits; bits &= bits - 1)
                transposed[std::countr_zero(bits)] |= 1U << row;
        }
        rows = transposed;
        return;
    }
    constexpr std::array masks{0x0000ffffU, 0x00ff00ffU, 0x0f0f0f0fU, 0x33333333U, 0x55555555U};
    for (unsigned stage = 0; stage < masks.size(); ++stage) {
        const unsigned stride = 16U >> stage;
        for (unsigned block = 0; block < kNodeSize; block += 2 * stride) {
            for (unsigned i = block; i < block + stride; ++i) {
                auto& low = rows[i];
                auto& high = rows[i + stride];
                const auto swap = ((low >> stride) ^ high) & masks[stage];
                low ^= swap << stride;
                high ^= swap;
            }
        }
    }
}

std::uint32_t faceCandidates(const NodeBitmasks& bm, unsigned face, int y, int z) {
    const auto opaque = bm.opaqueYZ[y + 1][z + 1];
    std::uint32_t adjacent;
    auto special = bm.specialYZ[y][z];
    switch (face) {
    case 0:
        adjacent = (opaque << 1) | ((bm.flags[paddedIndex(-1, y, z)] & 8U) != 0);
        special |= bm.specialNegX[y][z];
        break;
    case 1:
        adjacent = (opaque >> 1) | (std::uint32_t{(bm.flags[paddedIndex(32, y, z)] & 8U) != 0} << 31);
        break;
    case 2: adjacent = bm.opaqueYZ[y][z + 1]; break;
    case 3: adjacent = bm.opaqueYZ[y + 2][z + 1]; break;
    case 4: adjacent = bm.opaqueYZ[y + 1][z]; break;
    default: adjacent = bm.opaqueYZ[y + 1][z + 2]; break;
    }
    return (bm.occYZ[y][z] & ~adjacent) | special;
}

SampledVoxel sampleAt(const VoxelNodeView& node, int x, int y, int z, const MeshSamples& center) {
    if (x >= 0 && x < static_cast<int>(kNodeSize) &&
        y >= 0 && y < static_cast<int>(kNodeSize) &&
        z >= 0 && z < static_cast<int>(kNodeSize)) {
        const auto i = voxelIndex(x, y, z);
        return center.lit(center.rawCenter(i), 0, i);
    }
    // Single-axis neighbor lookup across the 6 node boundaries.
    const int ox = (x < 0) ? -1 : (x >= static_cast<int>(kNodeSize) ? 1 : 0);
    const int oy = (y < 0) ? -1 : (y >= static_cast<int>(kNodeSize) ? 1 : 0);
    const int oz = (z < 0) ? -1 : (z >= static_cast<int>(kNodeSize) ? 1 : 0);
    if (std::abs(ox) + std::abs(oy) + std::abs(oz) == 1) {
        const std::size_t face = ox < 0 ? 0 : ox > 0 ? 1 : oy < 0 ? 2 : oy > 0 ? 3 : oz < 0 ? 4 : 5;
        const auto state = node.neighborState[face];
        if ((state == BoundaryState::Occupied || state == BoundaryState::KnownAir) && node.neighbors[face]) {
            const int nx = (x + static_cast<int>(kNodeSize)) & 31;
            const int ny = (y + static_cast<int>(kNodeSize)) & 31;
            const int nz = (z + static_cast<int>(kNodeSize)) & 31;
            const auto i = voxelIndex(nx,ny,nz);
            return center.lit(center.rawNeighbor(face,i),face+1,i);
        }
        SampledVoxel out{};
        out.boundary = state;
        return center.lit(out,face+1,voxelIndex((x+32)&31,(y+32)&31,(z+32)&31));
    }
    // Diagonal edge/corner outside node: treat as air for AO so boundary faces stay bright.
    SampledVoxel out{};
    out.boundary = BoundaryState::KnownAir;
    return out;
}

std::uint8_t ctmNeighbours(const std::array<std::uint16_t, kPaddedCount>& ctmIds, int x, int y, int z, int face,
                           std::uint16_t material) noexcept {
    const auto& u = kFaceU[face];
    const auto& v = kFaceV[face];
    struct Offset {
        int          du, dv;
        std::uint8_t bit;
    };
    static constexpr Offset offsets[8] = {
        {-1, 0, 1}, {1, 0, 2}, {0, 1, 4}, {0, -1, 8},
        {-1, 1, 16}, {1, 1, 32}, {-1, -1, 64}, {1, -1, 128},
    };
    std::uint8_t bits = 0;
    for (auto const& o : offsets) {
        const int nx = x + u[0] * o.du + v[0] * o.dv;
        const int ny = y + u[1] * o.du + v[1] * o.dv;
        const int nz = z + u[2] * o.du + v[2] * o.dv;
        if (ctmIds[paddedIndex(nx, ny, nz)] == material) bits |= o.bit;
    }
    return bits;
}

// Assemble a post and non-overlapping arms. Each piece uses the normal compact quad format.
void emitConnections(const VoxelNodeView& node, const MeshSamples& center, const SampledVoxel& cur,
                     int x, int y, int z, std::uint16_t base, QuadStyleTable& styles,
                     std::vector<CompactQuad>& quads, bool emitUnknown) {
    const bool pane = isPaneShape(cur.mainShape);
    constexpr std::array<unsigned,4> sideFaces{0,1,4,5};
    std::array<SampledVoxel,6> neighbors;
    unsigned blocked{};
    for (unsigned f = 0; f < 6; ++f) {
        const auto& n = kFaceNormal[f];
        auto& adj = neighbors[f] = sampleAt(node, x+n[0], y+n[1], z+n[2], center);
        if (adj.mainOpaqueFull || (!emitUnknown && (adj.boundary == BoundaryState::NotResident ||
                                                   adj.boundary == BoundaryState::Unsampled))) blocked |= 1u << f;
    }
    unsigned connects{};
    for (unsigned d = 0; d < 4; ++d) {
        auto& adj = neighbors[sideFaces[d]];
        bool join = adj.mainOpaqueFull;
        if (pane && adj.hasMain) {
            const auto& name = adj.owner->materialPalette[adj.mainMaterialId];
            join |= adj.mainShape == cur.mainShape || name.ends_with("glass") || name.ends_with("ice");
        } else if (!pane) {
            if (isGateShape(adj.mainShape)) join |= (adj.mainShape & 1u) ? d >= 2 : d < 2;
            else if (cur.mainShape == kWallShape) join |= adj.mainShape == kWallShape;
            else join |= isFenceShape(adj.mainShape) && adj.mainShape != kWallShape &&
                         (cur.mainShape == 0x91) == (adj.mainShape == 0x91);
            if (hasFenceConnections(cur.mainShape)) join = (fenceConnections(cur.mainShape) & (1u << d)) != 0;
        }
        if (join) connects |= 1u << sideFaces[d];
    }
    auto box = [&](std::array<int,3> lo, std::array<int,3> hi, unsigned hidden) {
        const auto style = styles.boxStyle(base, packBoxSixteenths(lo[0],lo[1],lo[2],hi[0],hi[1],hi[2]));
        for (unsigned f = 0; f < 6; ++f) {
            const int axis = kFaceAxis[f];
            if ((hidden & (1u << f)) || ((blocked & (1u << f)) &&
                (kFacePositive[f] ? hi[axis] == 16 : lo[axis] == 0))) continue;
            UnpackedQuad q{};
            q.x=x; q.y=y; q.z=z; q.face=static_cast<FaceDir>(f); q.styleId=style;
            q.skyLight=std::max(cur.skyLight,neighbors[f].skyLight);
            q.blockLight=std::max(center.centerBlockLight(voxelIndex(x,y,z), cur.blockLight), neighbors[f].blockLight);
            quads.push_back(packQuad(q));
        }
    };
    if (cur.mainShape == kWallShape) {
        const auto& above = neighbors[3];
        const auto coversCenter = [&](unsigned shift) {
            return ((above.mainBox >> shift) & 15u) < 9u && ((above.mainBox >> (shift+12)) & 15u) >= 7u;
        };
        const bool capped = above.hasMain && !above.mainWater && !above.mainPlant && !isGateShape(above.mainShape) &&
                            touchesBoundary(above.mainBox,2) && coversCenter(0) && coversCenter(8);
        constexpr unsigned alongX = 3u, alongZ = 3u << 4;
        unsigned endCaps{};
        for (auto f : sideFaces) if (neighbors[f].mainShape == kWallShape) endCaps |= 1u << f;
        if (!capped && connects == alongX) box({0,0,5},{16,14,11},endCaps);
        else if (!capped && connects == alongZ) box({5,0,0},{11,14,16},endCaps);
        else {
            box({4,0,4},{12,16,12},0);
            for (auto f : sideFaces) {
                if (!(connects & (1u << f))) continue;
                const int axis = kFaceAxis[f];
                std::array<int,3> lo{5,0,5}, hi{11,14,11};
                lo[axis] = kFacePositive[f] ? 12 : 0;
                hi[axis] = kFacePositive[f] ? 16 : 4;
                box(lo,hi,(endCaps & (1u << f)) | (1u << (f^1u)));
            }
        }
        return;
    }
    const int edge = pane ? 7 : 6;
    unsigned hidden = pane ? connects : 0u;
    for (const unsigned f : {2u,3u}) if (neighbors[f].mainShape == cur.mainShape) hidden |= 1u << f;
    box({edge,0,edge},{16-edge,16,16-edge},hidden);
    for (auto f : sideFaces) {
        if (!(connects & (1u << f))) continue;
        for (int level = 0; level < (pane ? 1 : 2); ++level) {
            const int y0 = pane ? 0 : 6 + level * 6;
            std::array<int,3> lo{7,y0,7}, hi{9,pane ? 16 : y0+3,9};
            const int axis = kFaceAxis[f];
            lo[axis] = kFacePositive[f] ? 16-edge : 0;
            hi[axis] = kFacePositive[f] ? 16 : edge;
            box(lo,hi,(1u << f) | (1u << (f^1u)));
        }
    }
}

std::uint8_t vertexAo(bool side1, bool side2, bool corner) noexcept {
    if (side1 && side2) return 3;
    return static_cast<std::uint8_t>(static_cast<int>(side1) + static_cast<int>(side2) + static_cast<int>(corner));
}

template<class Solid>
std::array<std::uint8_t,4> cornerOcclusion(const Solid& solid) {
    const bool uNeg = solid(-1, 0);
    const bool uPos = solid( 1, 0);
    const bool vNeg = solid( 0,-1);
    const bool vPos = solid( 0, 1);
    // Corner order matches VSMain: c0=(0,0), c1=(1,0), c2=(0,1), c3=(1,1) in (u, v).
    return {
        vertexAo(uNeg, vNeg, solid(-1, -1)),
        vertexAo(uPos, vNeg, solid( 1, -1)),
        vertexAo(uNeg, vPos, solid(-1,  1)),
        vertexAo(uPos, vPos, solid( 1,  1)),
    };
}

std::array<std::uint8_t, 4> computeFaceAo(int x, int y, int z, std::size_t face,
                                          const std::array<std::uint8_t, kPaddedCount>& flagsGrid, bool foliage) noexcept {
    const auto& n = kFaceNormal[face];
    const auto& u = kFaceU[face];
    const auto& v = kFaceV[face];
    const int fx = x + n[0];
    const int fy = y + n[1];
    const int fz = z + n[2];
    const std::uint8_t mask = foliage ? 3U : 1U;
    const auto solid = [&](int du, int dv) noexcept {
        return (flagsGrid[paddedIndex(fx + du * u[0] + dv * v[0],
                                      fy + du * u[1] + dv * v[1],
                                      fz + du * u[2] + dv * v[2])] & mask) != 0U;
    };
    return cornerOcclusion(solid);
}

struct MaskEntry {
    bool mergeable{true};
    std::uint16_t styleId{};
    std::uint8_t skyLight{};
    std::uint8_t blockLight{};
    std::array<std::uint8_t, 4> cornerAo{};
    std::uint8_t aux{};

    static constexpr std::uint64_t kMergeable = 1ULL << 40;
    static constexpr std::uint64_t kPartialHeight = 1ULL << 41;

    [[nodiscard]] std::uint64_t packed(std::uint32_t box) const {
        const bool partialHeight = !touchesBoundary(box, 2) || !touchesBoundary(box, 3);
        return (1ULL << 42) | (partialHeight ? kPartialHeight : 0) | (mergeable ? kMergeable : 0) |
            (std::uint64_t{aux} << 32) | (std::uint64_t{cornerAo[3]} << 30) |
            (std::uint64_t{cornerAo[2]} << 28) | (std::uint64_t{cornerAo[1]} << 26) |
            (std::uint64_t{cornerAo[0]} << 24) | (std::uint64_t{blockLight} << 20) |
            (std::uint64_t{skyLight} << 16) | styleId;
    }
};

} // namespace

std::size_t QuadStyleTable::StyleKeyHash::operator()(StyleView k) const noexcept {
    std::size_t h = std::hash<std::string_view>{}(k.material);
    h ^= std::hash<std::string_view>{}(k.biome) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    h ^= static_cast<std::size_t>(k.shape) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    return h;
}

std::size_t QuadStyleTable::RawStyleHash::operator()(const GpuQuadStyle& style) const noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    const auto add = [&](std::uint32_t value) { hash = (hash ^ value) * 1099511628211ULL; };
    for (const auto face : style.faceTextures) add(face);
    add(style.channelAndFlags);
    add(style.boxMinMax);
    for (const auto c : style.topColor) add(std::bit_cast<std::uint32_t>(c));
    for (const auto c : style.sideColor) add(std::bit_cast<std::uint32_t>(c));
    add(style.textureTintRgb);
    add(style.blockKey);
    return static_cast<std::size_t>(hash);
}

bool QuadStyleTable::RawStyleEqual::operator()(const GpuQuadStyle& a, const GpuQuadStyle& b) const noexcept {
    const auto equalBits = [](float x, float y) {
        return std::bit_cast<std::uint32_t>(x) == std::bit_cast<std::uint32_t>(y);
    };
    return a.faceTextures == b.faceTextures && a.channelAndFlags == b.channelAndFlags &&
           a.boxMinMax == b.boxMinMax && a.textureTintRgb == b.textureTintRgb && a.blockKey == b.blockKey &&
           std::ranges::equal(a.topColor, b.topColor, equalBits) &&
           std::ranges::equal(a.sideColor, b.sideColor, equalBits);
}

QuadStyleTable::QuadStyleTable() {
    // 0 保留给不透明白色兜底样式。
    entries_.push_back(GpuQuadStyle{});
    rawIndex_.emplace(entries_.front(), 0);
}

std::uint16_t QuadStyleTable::append(const GpuQuadStyle& style) {
    const auto [it, inserted] = rawIndex_.try_emplace(style, static_cast<std::uint32_t>(entries_.size()));
    if (!inserted) {
        if (it->second > UINT16_MAX) throw std::overflow_error("Local quad style out of range");
        return static_cast<std::uint16_t>(it->second);
    }
    if (entries_.size() > UINT16_MAX) {
        rawIndex_.erase(it);
        throw std::overflow_error("Quad style table exhausted");
    }
    const auto id = static_cast<std::uint16_t>(entries_.size());
    try {
        entries_.push_back(style);
    } catch (...) {
        rawIndex_.erase(it);
        throw;
    }
    ++version_;
    return id;
}

std::uint16_t QuadStyleTable::internRaw(const GpuQuadStyle& style) {
    if (const auto it = rawIndex_.find(style); it != rawIndex_.end()) {
        if (it->second > UINT16_MAX) throw std::overflow_error("Local quad style out of range");
        return static_cast<std::uint16_t>(it->second);
    }
    return append(style);
}

std::uint32_t QuadStyleTable::internResident(const GpuQuadStyle& style) {
    if (entries_.size() >= UINT32_MAX) throw std::overflow_error("Resident quad style limit");
    const auto id = static_cast<std::uint32_t>(entries_.size());
    const auto [it, inserted] = rawIndex_.try_emplace(style, id);
    if (inserted) {
        try {
            entries_.push_back(style);
        } catch (...) {
            rawIndex_.erase(it);
            throw;
        }
        ++version_;
    }
    return it->second;
}

std::uint16_t QuadStyleTable::intern(std::string_view material, std::string_view biome,
                                     std::uint8_t shape, const ColorLut& colors) {
    const auto generation = colors.styleGeneration();
    if (colorGeneration_ != generation) {
        lookup_.clear();
        colorGeneration_ = generation;
    }
    if (!shape) shape = defaultShape(material);
    StyleView key{material, biome, shape};
    if (const auto it = lookup_.find(key); it != lookup_.end()) {
        return it->second;
    }
    struct CachedStyle {
        std::uint64_t generation{};
        StyleKey key;
        GpuQuadStyle style{};
    };
    thread_local std::array<CachedStyle, 512> cache;
    auto& cached = cache[StyleKeyHash{}(key) % cache.size()];
    if (cached.generation == generation && StyleView(cached.key) == key) {
        const auto id = append(cached.style);
        lookup_.emplace(cached.key, id);
        return id;
    }
    const auto materialInfo = colors.describe(material);
    const auto blockKey = materialInfo.blockKey(material, shape);
    auto tinted = colors.tinted(materialInfo.style, material, biome);
    if (tinted.bakedFaces >= 0) shape = kAddonModelShape;
    if (shape == kExtinguishedCampfireShape) detail::useUnlitLogs(tinted);
    const auto channel = classifyChannel(material, tinted);
    bool nonFull = false;
    const auto box = boxForShape(material, shape, nonFull);

    const auto emission = channel == MaterialChannel::Water ? std::uint8_t{} : materialInfo.emission(material, shape);
    std::uint32_t flags = emissionFlags(emission);
    if (tinted.bakedFaces >= 0) flags |= kStyleFlagBakedModel;
    if (channel == MaterialChannel::Opaque && !nonFull && !(flags & kStyleFlagEmissive) && naturalTerrain(material))
        flags |= kStyleFlagNaturalTerrain;
    if (channel == MaterialChannel::Water) flags |= kStyleFlagWater;
    if (channel == MaterialChannel::Cutout) flags |= kStyleFlagCutout;
    if (channel == MaterialChannel::Cutout && tinted.bakedFaces < 0 && isLeafBlock(material))
        flags |= kStyleFlagFoliage | kStyleFlagSingleSidedCutout;
    if (channel == MaterialChannel::Translucent) flags |= kStyleFlagTranslucent;
    if (stairModel(material, shape)) flags |= kStyleFlagStair;
    if (nonFull || compoundBoxShape(shape)) flags |= kStyleFlagNonFullBox;
    if (shape >= kTorchShape && shape <= kTorchShape+4) flags |= kStyleFlagTorchUv;

    GpuQuadStyle gpu{};
    // 横放原木必须换面：否则顶面显示年轮断面，整根原木看起来是竖着的。
    gpu.faceTextures = horizontalPillarFaces(shape, tinted.faces);
    if (isPaneShape(shape)) {
        gpu.faceTextures.fill(tinted.faces[4]);
        gpu.faceTextures[2] = gpu.faceTextures[3] = tinted.faces[1];
    }
    if (tinted.bakedFaces < 0 && crossedPlant(material)) {
        flags |= kStyleFlagCrossedPlant;
        if (isGrassPlant(material)) flags |= kStyleFlagGrass;
        // Bedrock stores plant halves in down/up. The side slot can hold a sunflower head.
        unsigned half = (shape == 0xc1 || shape == kSeagrassShape) ? 3u : 2u;
        if (shape == kUpperSeagrassShape) half = 4u;
        gpu.faceTextures[4] = gpu.faceTextures[5] = tinted.faces[half];
        if (isWheatShape(shape))
            gpu.faceTextures[4] = gpu.faceTextures[5] = colors.wheatFace(shape-kWheatShape);
    }
    gpu.channelAndFlags = static_cast<std::uint32_t>(channel) | (flags << 8U);
    gpu.boxMinMax = box;
    gpu.topColor = {tinted.topLinear[0], tinted.topLinear[1], tinted.topLinear[2], tinted.alpha};
    gpu.sideColor = tinted.sideLinear;
    const auto tintByte=[](float x) {return static_cast<std::uint32_t>(std::lround(std::clamp(x,0.0F,1.0F)*255.0F));};
    gpu.textureTintRgb = tintByte(tinted.textureTint[0]) | (tintByte(tinted.textureTint[1])<<8) |
                         (tintByte(tinted.textureTint[2])<<16);
    if (channel != MaterialChannel::Water)
        gpu.textureTintRgb |= std::uint32_t(photonMaterial(material,shape,emission)) << 24;
    gpu.blockKey = blockKey;

    const auto id = append(gpu);
    cached.generation = 0;
    cached.key.material.assign(material);
    cached.key.biome.assign(biome);
    cached.key.shape = key.shape;
    cached.style = gpu;
    cached.generation = generation;
    lookup_.emplace(cached.key, id);
    return id;
}

std::uint16_t QuadStyleTable::boxStyle(std::uint16_t base, std::uint32_t box) {
    if (entries_[base].boxMinMax == box) return base;
    const auto key = std::pair{base, box};
    if (auto it = boxStyles_.find(key); it != boxStyles_.end()) return it->second;
    auto style = entries_[base];
    style.boxMinMax = box;
    const auto id = append(style);
    boxStyles_.emplace(key, id);
    return id;
}

std::uint16_t QuadStyleTable::tintedStyle(std::uint16_t base, std::uint32_t tint) {
    tint &= 0xffffffu;
    if ((entries_[base].textureTintRgb & 0xffffffu) == tint) return base;
    auto style = entries_[base];
    if ((style.channelAndFlags >> 8U) & kStyleFlagWater) {
        for (unsigned c=0; c<3; ++c) style.topColor[c] = float((tint >> (8*c)) & 255u) / 255.0F;
    } else {
        for (unsigned c=0; c<3; ++c) {
            const float original = float((style.textureTintRgb >> (8*c)) & 255u);
            if (!original) continue;
            const float gain = float((tint >> (8*c)) & 255u) / original;
            style.topColor[c] = std::min(1.0F, style.topColor[c]*gain);
            style.sideColor[c] = std::min(1.0F, style.sideColor[c]*gain);
        }
    }
    style.textureTintRgb = (style.textureTintRgb & 0xff000000u) | tint;
    return internRaw(style);
}

std::uint16_t QuadStyleTable::topCornerStyle(std::uint16_t base, const std::array<std::uint32_t,4>& tints) {
    if (std::ranges::all_of(tints, [&](auto rgb) { return (rgb & 0xffffffu) == (tints.front() & 0xffffffu); }))
        return tintedStyle(base, tints.front());
    auto style = entries_[base];
    style.channelAndFlags |= kStyleFlagTopCornerTints << 8U;
    // Top-only: slot 3 stays the face texture (including tint mask), and textureTintRgb retains the Photon ID.
    for (unsigned i=0; i<4; ++i) style.faceTextures[i == 3 ? 4 : i] = tints[i] & 0xffffffu;
    return internRaw(style);
}

namespace {
unsigned clusterOfQuad(CompactQuad quad) noexcept {
    const auto q = unpackQuad(quad);
    return (q.x >= 16 ? 1U : 0U) | (q.y >= 16 ? 2U : 0U) | (q.z >= 16 ? 4U : 0U);
}

unsigned faceBucketOfQuad(std::size_t channel, CompactQuad quad, std::span<const GpuQuadStyle> styles) noexcept {
    // Cutout is rendered two-sided (D3D12_CULL_MODE_NONE); never directionally face-cull it.
    if (channel == static_cast<std::size_t>(MaterialChannel::Cutout)) return 6U;
    const std::uint32_t styleId = (quad.hi >> 4U) & 0xFFFFU;
    if (styleId < styles.size()) {
        const std::uint32_t flags = styles[styleId].channelAndFlags >> 8U;
        if ((flags & (kStyleFlagModelFace | kStyleFlagCrossedPlant)) != 0U) return 6U;
    }
    const unsigned face = (quad.lo >> 25U) & 7U;
    return face < 6U ? face : 6U;
}
} // namespace

bool rebuildOctantClusters(NodeQuadMesh& mesh) {
    mesh.octantQuadStarts = {};
    mesh.faceQuadStarts = {};
    mesh.octantFaceQuadStarts = {};
    mesh.faceBucketed = false;
    if (mesh.key.lod == 0) return true;
    for (std::size_t channel = 0; channel < mesh.channels.size(); ++channel) {
        auto& starts = mesh.octantQuadStarts[channel];
        const auto& quads = mesh.channels[channel];
        std::size_t index = 0;
        for (unsigned oct = 0; oct < 8; ++oct) {
            starts[oct] = static_cast<std::uint32_t>(index);
            while (index < quads.size() && clusterOfQuad(quads[index]) == oct) ++index;
            // 只接受已经按簇排好的页面；否则区间会切错，宁可重建缓存。
            if (index < quads.size() && clusterOfQuad(quads[index]) < oct) return false;
        }
        starts[8] = static_cast<std::uint32_t>(quads.size());
        if (index != quads.size()) return false;
    }
    return true;
}

bool rebuildMeshBuckets(NodeQuadMesh& mesh, std::span<const GpuQuadStyle> styles) {
    mesh.octantQuadStarts = {};
    mesh.faceQuadStarts = {};
    mesh.octantFaceQuadStarts = {};
    mesh.faceBucketed = true;
    if (mesh.key.lod == 0) {
        for (std::size_t channel = 0; channel < mesh.channels.size(); ++channel) {
            auto& starts = mesh.faceQuadStarts[channel];
            const auto& quads = mesh.channels[channel];
            std::size_t index = 0;
            for (unsigned b = 0; b < NodeQuadMesh::kFaceBucketCount; ++b) {
                starts[b] = static_cast<std::uint32_t>(index);
                while (index < quads.size() && faceBucketOfQuad(channel, quads[index], styles) == b) ++index;
                if (index < quads.size() && faceBucketOfQuad(channel, quads[index], styles) < b) {
                    mesh.faceBucketed = false;
                    return false;
                }
            }
            starts[NodeQuadMesh::kFaceBucketCount] = static_cast<std::uint32_t>(quads.size());
            if (index != quads.size()) {
                mesh.faceBucketed = false;
                return false;
            }
        }
        return true;
    }
    for (std::size_t channel = 0; channel < mesh.channels.size(); ++channel) {
        auto& subStarts = mesh.octantFaceQuadStarts[channel];
        auto& faceStarts = mesh.faceQuadStarts[channel];
        const auto& quads = mesh.channels[channel];
        std::size_t index = 0;
        for (unsigned b = 0; b < NodeQuadMesh::kFaceBucketCount; ++b) {
            faceStarts[b] = static_cast<std::uint32_t>(index);
            for (unsigned oct = 0; oct < 8; ++oct) {
                const unsigned key = b * 8U + oct;
                subStarts[key] = static_cast<std::uint32_t>(index);
                while (index < quads.size()) {
                    const unsigned qb = faceBucketOfQuad(channel, quads[index], styles);
                    const unsigned qo = clusterOfQuad(quads[index]);
                    const unsigned qKey = qb * 8U + qo;
                    if (qKey == key) { ++index; continue; }
                    if (qKey < key) {
                        mesh.faceBucketed = false;
                        return false;
                    }
                    break;
                }
            }
        }
        const auto total = static_cast<std::uint32_t>(quads.size());
        faceStarts[NodeQuadMesh::kFaceBucketCount] = total;
        subStarts[NodeQuadMesh::kFaceBucketCount * 8U] = total;
        if (index != quads.size()) {
            mesh.faceBucketed = false;
            return false;
        }
    }
    return true;
}

void remapQuadStyles(NodeQuadMesh& mesh, std::span<const GpuQuadStyle> localStyles, QuadStyleTable& styles) {
    constexpr auto maxId = std::numeric_limits<std::uint16_t>::max();
    constexpr std::uint32_t unused = UINT32_MAX;
    constexpr std::uint32_t styleMask = static_cast<std::uint32_t>(maxId) << 4U;
    const auto localId = [](CompactQuad quad) { return (quad.hi & styleMask) >> 4U; };
    if (localStyles.size() > maxId + 1U) throw std::overflow_error("Local quad style table exhausted");
    std::vector<std::uint32_t> remap(localStyles.size(), unused);
    for (const auto& channel : mesh.channels) {
        for (const auto quad : channel) {
            const auto id = localId(quad);
            if (id >= remap.size()) throw std::out_of_range("Invalid local quad style ID");
            remap[id] = 0;
        }
    }
    bool needsPalette = false;
    for (std::size_t id = 0; id < remap.size(); ++id) {
        if (remap[id] == unused) continue;
        remap[id] = styles.internResident(localStyles[id]);
        needsPalette |= remap[id] > maxId;
    }
    std::vector<std::uint32_t> palette;
    if (needsPalette) {
        for (auto& id : remap) {
            if (id == unused) continue;
            palette.push_back(id);
            id = static_cast<std::uint32_t>(palette.size() - 1);
        }
    }
    mesh.residentStyleIds = std::move(palette);
    // 解析全部样式后才改写网格，失败时保留原始 ID。
    for (auto& channel : mesh.channels) {
        for (auto& quad : channel) quad.hi = (quad.hi & ~styleMask) | (remap[localId(quad)] << 4U);
    }
}

std::array<ExpandedQuadVertex, 6> expandQuadVerticesCpu(
    CompactQuad quad, const GpuQuadStyle& style, float nodeScale) noexcept {
    const auto uq = unpackQuad(quad);
    const auto f = static_cast<std::size_t>(uq.face);
    const auto& n = kFaceNormal[f];
    const auto& uAxis = kFaceU[f];
    const auto& vAxis = kFaceV[f];

    const float bMinX = static_cast<float>(style.boxMinMax & 15U) / 16.0F;
    const float bMinY = static_cast<float>((style.boxMinMax >> 4U) & 15U) / 16.0F;
    const float bMinZ = static_cast<float>((style.boxMinMax >> 8U) & 15U) / 16.0F;
    float bMaxX = static_cast<float>(((style.boxMinMax >> 12U) & 15U) + 1U) / 16.0F;
    float bMaxY = static_cast<float>(((style.boxMinMax >> 16U) & 15U) + 1U) / 16.0F;
    float bMaxZ = static_cast<float>(((style.boxMinMax >> 20U) & 15U) + 1U) / 16.0F;

    const bool isWater = ((style.channelAndFlags >> 8U) & kStyleFlagWater) != 0U;
    if (isWater && uq.face == FaceDir::PosY && uq.aux > 0) {
        bMaxY = 1.0F - static_cast<float>(uq.aux) / (16.0F * nodeScale);
    }

    else if (isWater) {
        bMaxY = 1.0F - (1.0F - bMaxY) / nodeScale;
    }

    if (isWater) bMaxY -= static_cast<float>(style.channelAndFlags >> 20U) / nodeScale;

    const float w = static_cast<float>(uq.width);
    const float h = static_cast<float>(uq.height);
    std::array<float, 3> boxMin{bMinX, bMinY, bMinZ};
    std::array<float, 3> boxMax{bMaxX, bMaxY, bMaxZ};
    if ((style.channelAndFlags >> 8U) & kStyleFlagStair) {
        boxMin = {0.5F * (uq.aux & 1U), 0.5F * ((uq.aux >> 2U) & 1U), 0.5F * ((uq.aux >> 1U) & 1U)};
        for (int axis = 0; axis < 3; ++axis) boxMax[axis] = boxMin[axis] + 0.5F;
    }

    std::array<ExpandedQuadVertex, 4> corners{};
    for (std::size_t ci = 0; ci < 4; ++ci) {
        const float cu = (ci & 1U) ? 1.0F : 0.0F;
        const float cv = (ci & 2U) ? 1.0F : 0.0F;
        std::array<float, 3> cell{
            static_cast<float>(uq.x),
            static_cast<float>(uq.y),
            static_cast<float>(uq.z),
        };
        for (int axis = 0; axis < 3; ++axis) {
            if (axis == kFaceAxis[f]) {
                cell[axis] += kFacePositive[f] ? boxMax[axis] : boxMin[axis];
            } else if (uAxis[axis] != 0) {
                cell[axis] += cu > 0.5F ? ((w - 1.0F) + boxMax[axis]) : boxMin[axis];
            } else if (vAxis[axis] != 0) {
                cell[axis] += cv > 0.5F ? ((h - 1.0F) + boxMax[axis]) : boxMin[axis];
            }
            cell[axis] *= nodeScale;
        }
        corners[ci].localPos = cell;
        corners[ci].normal = {static_cast<float>(n[0]), static_cast<float>(n[1]), static_cast<float>(n[2])};
        if ((style.channelAndFlags >> 8U) & kStyleFlagModelFace) {
            const auto point = style.faceTextures[ci ^ (uq.aux & 1u)];
            const std::array<int,3> origin{uq.x,uq.y,uq.z};
            for (unsigned axis=0; axis<3; ++axis) {
                const int offset = int((point >> (10*axis)) & 1023u)-256;
                corners[ci].localPos[axis] = (origin[axis]+offset/16.0F)*nodeScale;
                const int normal = int((style.faceTextures[4] >> (8*axis)) & 255u)-127;
                corners[ci].normal[axis] = normal*(uq.aux ? -1.0F : 1.0F)/127.0F;
            }
        }
        if ((style.channelAndFlags >> 8U) & kStyleFlagCrossedPlant) {
            const bool head = uq.face == FaceDir::PosX;
            const bool rising = uq.face == FaceDir::PosZ;
            const float inset = (nodeScale - 1.0F) * 0.5F;
            corners[ci].localPos = {uq.x * nodeScale + inset + (head ? 0.55F : cu), uq.y * nodeScale + cv,
                                    uq.z * nodeScale + inset + (head ? cu : rising ? cu : 1.0F - cu)};
            corners[ci].normal = head ? std::array<float,3>{-1,0,0}
                                      : std::array<float,3>{rising ? -0.70710678F : 0.70710678F,0,0.70710678F};
        }
        corners[ci].ao = isWater ? 0.0F : static_cast<float>(uq.cornerAo[ci]) / 3.0F;
        if ((style.channelAndFlags >> 8U) & kStyleFlagCrossedPlant)
            corners[ci].ao = uq.aux == 0 && uq.face != FaceDir::PosX ? 0.4F * (1.0F - cv) : 0.0F;
        corners[ci].skyLight = static_cast<float>(uq.skyLight) / 15.0F;
        corners[ci].blockLight = static_cast<float>(uq.blockLight) / 15.0F;
    }

    // Flip quad diagonal when AO anisotropy prefers (0,3) over (1,2).
    const bool flip = (uq.cornerAo[0] + uq.cornerAo[3]) < (uq.cornerAo[1] + uq.cornerAo[2]);
    const std::array<std::size_t, 6> order = flip
        ? std::array<std::size_t, 6>{0, 1, 3, 0, 3, 2}
        : std::array<std::size_t, 6>{0, 1, 2, 2, 1, 3};
    std::array<ExpandedQuadVertex, 6> out{};
    for (std::size_t i = 0; i < 6; ++i) {
        out[i] = corners[order[i]];
    }
    return out;
}

NodeQuadMesh buildNodeQuadMesh(const VoxelNode& node, const NodeNeighbors& neighbors,
                               const ColorLut& colors, QuadStyleTable& styles,
                               NodeMeshOptions options) {
    const auto viewOf = [](const VoxelNode& src) {
        VoxelNodeView view{};
        view.key = src.key;
        view.revision = src.revision;
        view.childMask = src.childMask;
        view.knownEmpty = src.knownEmpty;
        view.materialPalette = src.materialPalette;
        view.biomePalette = src.biomePalette;
        view.packed = &src;
        return view;
    };
    auto center = viewOf(node);
    center.biomeDiagonals = neighbors.biomeDiagonals;
    std::array<VoxelNodeView, 6> views{};
    for (std::size_t face = 0; face < views.size(); ++face) {
        if (const auto* neighbor = neighbors.faces[face]) {
            center.neighborState[face] = neighbor->knownEmpty ? BoundaryState::KnownAir : BoundaryState::Occupied;
            views[face] = viewOf(*neighbor);
            center.neighbors[face] = &views[face];
        } else {
            center.neighborState[face] = (neighbors.presentMask & (1U << face))
                ? BoundaryState::NotResident : BoundaryState::Unsampled;
        }
    }
    return buildNodeQuadMesh(center, colors, styles, options);
}

NodeQuadMesh buildNodeQuadMesh(const VoxelNodeView& node, const ColorLut& colors,
                               QuadStyleTable& styles, NodeMeshOptions options) {
    NodeQuadMesh mesh{};
    mesh.key = node.key;
    mesh.revision = node.revision;
    mesh.childMask = node.childMask;
    mesh.knownEmpty = node.knownEmpty;
    if (node.knownEmpty || (!node.packed && node.voxels.empty())) {
        return mesh;
    }
    if (!node.packed && node.voxels.size() != kNodeVoxelCount) {
        throw std::invalid_argument("VoxelNodeView::voxels must contain 32^3 cells");
    }

    const auto updateBounds = [&](int x, int y, int z) {
        mesh.minCell[0] = std::min(mesh.minCell[0], static_cast<std::int8_t>(x));
        mesh.minCell[1] = std::min(mesh.minCell[1], static_cast<std::int8_t>(y));
        mesh.minCell[2] = std::min(mesh.minCell[2], static_cast<std::int8_t>(z));
        mesh.maxCell[0] = std::max(mesh.maxCell[0], static_cast<std::int8_t>(x + 1));
        mesh.maxCell[1] = std::max(mesh.maxCell[1], static_cast<std::int8_t>(y + 1));
        mesh.maxCell[2] = std::max(mesh.maxCell[2], static_cast<std::int8_t>(z + 1));
    };

    thread_local MeshWorkspace workspace;
    MeshSamples center(node, colors, styles, workspace);
    center.restoreLight();
    thread_local NodeBitmasks bm;
    std::map<std::tuple<const BlockModel*,std::uint8_t,std::uint8_t,std::uint32_t>,CompiledModel> modelDraws;
    std::unordered_map<unsigned,unsigned> stairMasks;
    auto stairMask = [&](int x, int y, int z, unsigned shape) {
        if (hasStairCorner(shape) && colors.nativeModels) {
            if (auto mask = colors.nativeModels->stairOccupancy[shape]) return unsigned(mask);
        }
        const auto pos = unsigned(x+2) | (unsigned(y+2)<<6) | (unsigned(z+2)<<12);
        const auto [cached, fresh] = stairMasks.try_emplace(pos);
        if (fresh) cached->second = detail::stairVoxels(x, y, z, shape, [&](int nx, int ny, int nz) {
            const auto s = sampleAt(node, nx, ny, nz, center);
            return s.mainStair ? unsigned(s.mainShape) : 0u;
        });
        return cached->second;
    };
    const auto occupied = [](const SampledVoxel& v) { return v.boundary == BoundaryState::Occupied; };
    if (std::ranges::none_of(center.classified[0], occupied)) {
        if (node.packed && !node.packed->palette.empty()) {
            const auto& palette = node.packed->palette;
            mesh.airWithUnknown = std::ranges::all_of(palette, [](const Voxel& v) {
                return v.extraMaterialId == kAirMaterialId &&
                    (v.materialId == kAirMaterialId || v.materialId == kUnknownMaterialId);
            }) && std::ranges::any_of(palette, [](const Voxel& v) {
                return v.partial || v.materialId == kUnknownMaterialId;
            });
        }
        return mesh;
    }

    // Build L1-friendly 34x34x34 bitflag grid + binary surface bitmasks in one linear pass.
    auto& ctmPalette = workspace.ctmPalette[0];
    ctmPalette.clear();
    bool hasCtm = false;
    if (colors.ctmEnabled()) {
        ctmPalette.reserve(node.materialPalette.size());
        for (const auto& name : node.materialPalette) {
            const auto id = colors.ctmId(name);
            ctmPalette.push_back(id);
            hasCtm |= id != 0;
        }
    }
    buildPaddedFlags(node, center, bm, hasCtm);
    struct CtmStyleEntry {
        std::uint64_t key{};
        std::uint16_t style{};
    };
    std::array<CtmStyleEntry, 128> ctmStyles{};
    const auto& flagsGrid = bm.flags;
    const auto ctmOrigin = nodeOriginBlock(node.key);
    const auto ctmScale = std::int64_t{1} << node.key.lod;
    const auto ctmCoordinate = [&](unsigned axis, int cell) {
        return static_cast<int>(std::clamp<std::int64_t>(ctmOrigin[axis] + cell * ctmScale,
            std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
    };
    std::array<int, 3> lo{0, 0, 0}, hi{32, 32, 32};
    if (!std::ranges::all_of(center.classified[0], occupied)) {
        lo = {32, 32, 32};
        hi = {0, 0, 0};
        for (int y = 0; y < 32; ++y) for (int z = 0; z < 32; ++z) {
            const std::uint32_t occ = bm.occYZ[y][z];
            if (!occ) continue;
            const int first = std::countr_zero(occ);
            const int end = 32 - std::countl_zero(occ);
            lo = {std::min(lo[0], first), std::min(lo[1], y), std::min(lo[2], z)};
            hi = {std::max(hi[0], end), std::max(hi[1], y + 1), std::max(hi[2], z + 1)};
        }
    }
    // Adjacent top faces evaluate their shared world-space corners with the same footprint.
    enum TintSource { Water, Grass, Foliage };
    constexpr std::array tintMaterials{"minecraft:water", "minecraft:short_grass", "minecraft:oak_leaves"};
    auto& biomeTints = workspace.biomeTints;
    // Corner and 3x3 cell footprints have different origins, and therefore separate cache keys.
    const auto tintGeneration = workspace.advance();
    auto& biomeIndices = workspace.biomeIndices;
    biomeIndices.clear();
    const auto buildBiomeIndices = [&] {
        if (!biomeIndices.empty()) return;
        biomeIndices.resize(kNodeVoxelCount);
        for (unsigned i = 0; i < biomeIndices.size(); ++i) {
            const auto& sample = center.rawCenter(i);
            biomeIndices[i] = sample.owner && sample.boundary != BoundaryState::Unsampled &&
                sample.mainBiomeId < node.biomePalette.size() ? sample.mainBiomeId : UINT16_MAX;
        }
    };
    const auto rgbFromSum = [](const std::array<float, 3>& sum, unsigned count) {
        std::uint32_t rgb = 0;
        for (unsigned ch = 0; ch < 3; ++ch)
            rgb |= static_cast<std::uint32_t>(std::lround(sum[ch] * 255.0F / count)) << (8 * ch);
        return rgb;
    };
    for (auto& table : workspace.denseBiomeTints) table.clear();
    const auto denseTints = [&](TintSource source) -> const auto& {
        auto& table = workspace.denseBiomeTints[source];
        if (table.empty()) {
            for (const auto& biome : node.biomePalette) {
                auto& tint = table.emplace_back();
                tint.linear = colors.tinted(tintMaterials[source], biome).textureTint;
                constexpr std::array counts{4U, 9U, 16U};
                for (unsigned i = 0; i < counts.size(); ++i) {
                    std::array<float, 3> sum{};
                    for (unsigned n = 0; n < counts[i]; ++n)
                        for (unsigned ch = 0; ch < 3; ++ch) sum[ch] += tint.linear[ch];
                    tint.uniformRgb[i] = rgbFromSum(sum, counts[i]);
                }
            }
        }
        return table;
    };
    const auto uniformBiome = [&](int x, int y, int z, int radius) {
        if (x < radius || z < radius || x + radius >= int(kNodeSize) || z + radius >= int(kNodeSize))
            return std::uint16_t{UINT16_MAX};
        buildBiomeIndices();
        const auto id = biomeIndices[voxelIndex(x - radius, y, z - radius)];
        if (id == UINT16_MAX) return id;
        for (int dz = -radius; dz <= radius; ++dz) {
            const auto* row = biomeIndices.data() + voxelIndex(x - radius, y, z + dz);
            if (!std::all_of(row, row + 2 * radius + 1, [&](auto other) { return id == other; })) return std::uint16_t{UINT16_MAX};
        }
        return id;
    };
    const auto averageTint = [&](TintSource source, bool corner, int x, int y, int z, std::uint32_t fallback) {
        auto& entry = workspace.sampledTints[unsigned(source) * 2 + unsigned(corner)]
            [static_cast<unsigned>(x + 1) + 34 * static_cast<unsigned>(z + 1)];
        if (entry.generation == tintGeneration && entry.key == y) return entry.value;
        std::array<float,3> sum{};
        unsigned count = 0;
        const int radius = corner && source == Water && node.key.lod == 0 ? 2 : 1;
        const int end = corner ? radius : 2;
        buildBiomeIndices();
        const auto& dense = denseTints(source);
        for (int dz = -radius; dz < end; ++dz) for (int dx = -radius; dx < end; ++dx) {
            const int sx = x+dx, sz = z+dz;
            if (unsigned(sx) < kNodeSize && unsigned(sz) < kNodeSize) {
                const auto id = biomeIndices[voxelIndex(sx, y, sz)];
                if (id != UINT16_MAX) {
                    for (unsigned ch = 0; ch < 3; ++ch) sum[ch] += dense[id].linear[ch];
                    ++count;
                }
                continue;
            }
            std::string_view biome;
            if ((unsigned(sx) >= kNodeSize && unsigned(sz) >= kNodeSize) && source != Water) {
                const auto* diagonal = node.biomeDiagonals[(sx >= int(kNodeSize)) + 2*(sz >= int(kNodeSize))];
                if (!diagonal) continue;
                const auto voxel = diagonal->at(sx & 31,y,sz & 31);
                if (voxel.coverage() == Coverage::Unsampled || voxel.biomeId >= diagonal->biomePalette.size()) continue;
                biome = diagonal->biomePalette[voxel.biomeId];
            } else {
                const auto cell = sampleAt(node,sx,y,sz,center);
                if (!cell.owner || cell.boundary == BoundaryState::Unsampled ||
                    cell.mainBiomeId >= cell.owner->biomePalette.size()) continue;
                biome = cell.owner->biomePalette[cell.mainBiomeId];
            }
            auto& table = biomeTints[source];
            auto& cached = table[std::hash<std::string_view>{}(biome) % table.size()];
            if (cached.generation != tintGeneration || cached.key != biome)
                cached = {biome, colors.tinted(tintMaterials[source], biome).textureTint, tintGeneration};
            for (unsigned ch = 0; ch < 3; ++ch) sum[ch] += cached.value[ch];
            ++count;
        }
        if (!count) return fallback;
        const auto tint = rgbFromSum(sum, count);
        entry = {y, tint, tintGeneration};
        return tint;
    };
    const auto tintSurface = [&](MaskEntry& entry, TintSource source, int x, int y, int z) {
        const int radius = source == Water && node.key.lod == 0 ? 2 : 1;
        if (const auto id = uniformBiome(x, y, z, radius); id != UINT16_MAX) {
            entry.styleId = styles.tintedStyle(entry.styleId, denseTints(source)[id].uniformRgb[radius == 2 ? 2 : 0]);
            return;
        }
        const auto base = styles.entries()[entry.styleId].textureTintRgb & 0xffffffu;
        const auto corner = [&](int cx,int cz) { return averageTint(source,true,cx,y,cz,base); };
        // +Y quad U points along Z, V along X.
        const std::array tints{corner(x,z),corner(x,z+1),corner(x+1,z),corner(x+1,z+1)};
        entry.styleId = styles.topCornerStyle(entry.styleId,tints);
        if (!std::ranges::all_of(tints,[&](auto value){return value == tints[0];})) entry.mergeable = false;
    };
    const auto tintCell = [&](std::uint16_t base,TintSource source,int x,int y,int z) {
        if (const auto id = uniformBiome(x, y, z, 1); id != UINT16_MAX)
            return styles.tintedStyle(base, denseTints(source)[id].uniformRgb[1]);
        return styles.tintedStyle(base, averageTint(source, false, x, y, z, styles.entries()[base].textureTintRgb & 0xffffffu));
    };
    const auto otherBiomes = [&](const auto* view) {
        return view && !std::ranges::equal(node.biomePalette,view->biomePalette);
    };
    const bool blendBiomes = node.key.lod <= 1 && (node.biomePalette.size() > 1 ||
        std::ranges::any_of(node.neighbors, [&](const VoxelNodeView* view) {
            return view && !view->knownEmpty && otherBiomes(view);
        }) || std::ranges::any_of(node.biomeDiagonals, otherBiomes));
    std::map<std::uint16_t,std::uint16_t> snowySides;
    const auto snowySide = [&](std::uint16_t base) {
        auto [it,fresh] = snowySides.try_emplace(base);
        if (fresh) {
            auto style = styles.entries()[base];
            for (unsigned face : {0u,1u,4u,5u}) style.faceTextures[face] = colors.snowyGrassFace();
            // Flat-color fallback mixes snow with the exposed dirt at the foot of the block.
            const auto snow = colors.lookup("minecraft:snow").sideLinear;
            for (unsigned c=0; c<3; ++c) style.sideColor[c] = 0.65F*snow[c] + 0.35F*style.sideColor[c];
            it->second = styles.internRaw(style);
        }
        return it->second;
    };
    // Follow the centre column into the actual finer samples. Only known air above
    // observed water may lower its surface. Three levels bound the lookups per mesh.
    const auto waterStyle = [&](std::uint16_t base, int x, int y, int z) {
        if (!node.key.lod || !options.finerNode) return base;
        const int scale = 1 << node.key.lod;
        const int bx = x * scale + scale / 2, bz = z * scale + scale / 2;
        auto key = node.key;
        unsigned inset = 0;
        for (unsigned level = 0; key.lod && level < 3; ++level) {
            const int cx = (bx >> key.lod) & 31, cz = (bz >> key.lod) & 31;
            const unsigned oct = (cx >= 16) | ((y >= 16) << 1) | ((cz >= 16) << 2);
            key = childOf(key, static_cast<std::uint8_t>(oct));
            const auto* finer = options.finerNode(key);
            if (!finer) break;
            const unsigned fx = (bx >> key.lod) & 31, fz = (bz >> key.lod) & 31;
            y = (y & 15) * 2 + 1;
            const auto wet = [&](const Voxel& cell) {
                const auto& names = finer->materialPalette;
                return (cell.materialId < names.size() && isWaterBlock(names[cell.materialId])) ||
                       (cell.extraMaterialId < names.size() && isWaterBlock(names[cell.extraMaterialId]));
            };
            const auto& upper = finer->at(fx, y, fz);
            if (wet(upper)) continue;
            if (upper.partial || upper.coverage() != Coverage::KnownAir || !wet(finer->at(fx, y - 1, fz))) break;
            --y;
            inset += 1u << key.lod;
        }
        if (!inset) return base;
        auto style = styles.entries()[base];
        style.channelAndFlags |= inset << 20U;
        return styles.internRaw(style);
    };
    // Water has no corner AO. Use those eight bits for the liquid column thickness in blocks.
    const auto waterColumn = [&](int x, int y, int z) {
        int cells = 1;
        const int scale = 1 << node.key.lod;
        for (int iy = y - 1; iy >= -32 && cells * scale < 255; --iy) {
            if (iy >= -1) {
                if ((flagsGrid[paddedIndex(x, iy, z)] & 4U) == 0U) break;
            } else {
                const auto below = sampleAt(node, x, iy, z, center);
                if (!below.mainWater && !below.hasExtraWater) break;
            }
            ++cells;
        }
        constexpr std::array depths{1,2,3,4,6,8,12,16,24,32,48,64,96,128,192,255};
        const unsigned blocks = *std::ranges::lower_bound(depths,std::min(255,cells*scale));
        return std::array<std::uint8_t, 4>{static_cast<std::uint8_t>(blocks & 3),
            static_cast<std::uint8_t>((blocks >> 2) & 3), static_cast<std::uint8_t>((blocks >> 4) & 3),
            static_cast<std::uint8_t>((blocks >> 6) & 3)};
    };
    auto& masks = center.workspace.masks;
    auto& rowValid = center.workspace.rowValid;
    for (auto& rows : rowValid) rows.fill(0);
    auto& candidates = center.workspace.transposedCandidates;
    const auto bitRange = [](int first, int count) {
        return static_cast<std::uint32_t>(((std::uint64_t{1} << count) - 1) << first);
    };

    for (std::size_t f = 0; f < 6; ++f) {
        const int axis = kFaceAxis[f];
        const auto& n = kFaceNormal[f];
        const auto& uVec = kFaceU[f];
        const auto& vVec = kFaceV[f];
        const int uAxis = uVec[0] ? 0 : (uVec[1] ? 1 : 2);
        const int vAxis = vVec[0] ? 0 : (vVec[1] ? 1 : 2);
        if (lo[axis] >= hi[axis]) continue;
        const auto bounds = bitRange(lo[uAxis], hi[uAxis] - lo[uAxis]);

        if (uAxis != 0) {
            const int fixedAxis = f < 2 ? vAxis : axis;
            const int rowAxis = 3 - fixedAxis;
            for (int fixed = lo[fixedAxis]; fixed < hi[fixedAxis]; ++fixed) {
                auto& rows = candidates[fixed];
                rows.fill(0);
                std::uint32_t active = 0;
                for (int row = lo[rowAxis]; row < hi[rowAxis]; ++row) {
                    rows[row] = fixedAxis == 1 ? faceCandidates(bm, unsigned(f), fixed, row)
                                               : faceCandidates(bm, unsigned(f), row, fixed);
                    if (rows[row]) active |= 1U << row;
                }
                if (active) transposeRows(rows, active);
            }
        }
        for (int slice = lo[axis]; slice < hi[axis]; ++slice) {
            const auto put = [&](std::size_t channel, int u, int v, const MaskEntry& entry) {
                masks[channel][v * kNodeSize + u] = entry.packed(styles.entries()[entry.styleId].boxMinMax);
                rowValid[channel][v] |= 1U << u;
            };
            for (int v = lo[vAxis]; v < hi[vAxis]; ++v) {
                std::uint32_t rowMask;
                if (f < 2) rowMask = candidates[v][slice];
                else if (uAxis != 0) rowMask = candidates[slice][v];
                else if (f == 2) rowMask = faceCandidates(bm, unsigned(f), slice, v);
                else rowMask = faceCandidates(bm, unsigned(f), v, slice);
                rowMask &= bounds;
                while (rowMask != 0U) {
                    const int u = std::countr_zero(rowMask);
                    rowMask &= rowMask - 1U;
                    int pos[3]{};
                    pos[axis] = slice;
                    pos[uAxis] = u;
                    pos[vAxis] = v;
                    const int x = pos[0], y = pos[1], z = pos[2];

                    const auto curIdx = voxelIndex(x, y, z);
                    const auto& cur = center[curIdx];
                    if (cur.boundary != BoundaryState::Occupied) continue;
                    const auto curBlockLight = center.centerBlockLight(curIdx, cur.blockLight);

                    const bool plant = cur.mainPlant && !cur.model;
                    if (cur.model && f == 0) {
                        auto [it, inserted] = modelDraws.try_emplace(std::tuple{cur.model,cur.emission,cur.modelMaterial,cur.modelBlockKey});
                        if (inserted) it->second = compileModel(*cur.model,styles,cur.emission,cur.modelMaterial,cur.modelBlockKey);
                        UnpackedQuad q{};
                        q.x=x; q.y=y; q.z=z; q.skyLight=cur.skyLight; q.blockLight=curBlockLight;
                        const auto& compiled = it->second;
                        for (const auto& draw : compiled.draws) {
                            auto& channel = mesh.channels[static_cast<unsigned>(draw.channel)];
                            q.styleId=draw.style; q.aux=0;
                            channel.push_back(packQuad(q));
                            if (draw.reverseSide) { q.aux=1; channel.push_back(packQuad(q)); }
                        }
                        for (unsigned axis=0; axis<3; ++axis) {
                            mesh.minCell[axis] = std::min(mesh.minCell[axis], std::int8_t(pos[axis]+compiled.minCell[axis]));
                            mesh.maxCell[axis] = std::max(mesh.maxCell[axis], std::int8_t(pos[axis]+compiled.maxCell[axis]));
                        }
                    }
                    if (plant && f == 0 && node.key.lod <= 1) {
                        const auto& material = node.materialPalette[cur.mainMaterialId];
                        const auto biome = cur.mainBiomeId < node.biomePalette.size()
                            ? std::string_view{node.biomePalette[cur.mainBiomeId]} : std::string_view{"minecraft:plains"};
                        auto shape = cur.mainShape;
                        // Older snapshots omitted the upper bit for tall flowers.
                        if (isTallFlower(material) && shape == 0) {
                            const auto below = sampleAt(node, x, y - 1, z, center);
                            shape = below.hasMain && below.owner->materialPalette[below.mainMaterialId] == material ? 0xc1 : 0xc0;
                        }
                        UnpackedQuad q{};
                        q.x = static_cast<std::uint8_t>(x);
                        q.y = static_cast<std::uint8_t>(y);
                        q.z = static_cast<std::uint8_t>(z);
                        q.skyLight = cur.skyLight;
                        q.blockLight = curBlockLight;
                        q.styleId = shape == cur.mainShape ? cur.styleId : styles.intern(material, biome, shape, colors);
                        if (blendBiomes && (isGrassPlant(material) || isReeds(material)))
                            q.styleId = tintCell(q.styleId,Grass,x,y,z);
                        // Upper sprites share their lower half's bright tip at the join.
                        q.aux = (shape == 0xc1 || shape == kUpperSeagrassShape) ? 1 : 0;
                        auto& blades = mesh.channels[static_cast<std::size_t>(MaterialChannel::Cutout)];
                        for (auto face : {FaceDir::NegZ, FaceDir::PosZ}) {
                            q.face = face;
                            blades.push_back(packQuad(q));
                        }
                        if (material == "minecraft:sunflower" && shape == 0xc1) {
                            q.face = FaceDir::PosX;
                            blades.push_back(packQuad(q));
                        }
                        updateBounds(x, y, z);
                    }
                    if (plant && !cur.hasExtraWater) continue;
                    const int ax=x+n[0], ay=y+n[1], az=z+n[2];
                    SampledVoxel outside;
                    const bool adjInside = (unsigned(ax)|unsigned(ay)|unsigned(az)) < kNodeSize;
                    const auto adjIdx = adjInside ? voxelIndex(ax,ay,az) : 0U;
                    const auto& adj = adjInside ? center[adjIdx] : (outside = sampleAt(node,ax,ay,az,center));
                    const auto adjBlockLight = adjInside ? center.centerBlockLight(adjIdx, adj.blockLight) : adj.blockLight;
                    const bool adjUnobserved = (adj.boundary == BoundaryState::Unsampled ||
                                                adj.boundary == BoundaryState::NotResident);
                    const bool connected = isPaneShape(cur.mainShape) || isFenceShape(cur.mainShape);
                    if ((adjUnobserved || cur.partial || adj.partial) && node.key.lod != 0) {
                        const unsigned oct = (x >= 16) | ((y >= 16) << 1) | ((z >= 16) << 2);
                        mesh.uncertainOctants |= static_cast<std::uint8_t>(1u << oct);
                    }
                    if (adjUnobserved) {
                        // 未采到的邻区不能证明这个网格能完整接住父页。
                        mesh.hasUnobservedBoundary = true;
                        // 粗页保留已采样的水顶作为近似；未知邻格仍不能证明覆盖，也不补水侧壁。
                        const bool coarseWaterTop = node.key.lod && cur.mainWater &&
                            f == static_cast<std::size_t>(FaceDir::PosY);
                        if (!coarseWaterTop && !cur.mainStair && !connected && !compoundBoxShape(cur.mainShape) &&
                            touchesBoundary(cur.mainBox,f) && !options.emitUnobservedBoundaries) continue;
                    }

                    const auto faceSky = adj.boundary == BoundaryState::KnownAir || !adj.mainOpaqueFull
                        ? std::max(cur.skyLight, adj.skyLight) : cur.skyLight;
                    const auto faceBlock = adj.boundary == BoundaryState::KnownAir || !adj.mainOpaqueFull
                        ? std::max(curBlockLight, adjBlockLight) : curBlockLight;

                    // 1) Main layer face emission.
                    if (cur.hasMain && !plant && !cur.model && (cur.visibleFaces & (1u << f))) {
                        const auto& matName = node.materialPalette[cur.mainMaterialId];
                        // Promote distant foliage (LOD >= 2) to Opaque for Early-Z, HW backface cull, and 6-dir compute face culling.
                        const bool opaqueFoliage = cur.foliage && node.key.lod >= 2;
                        auto ch = cur.mainWater ? MaterialChannel::Water : (cur.mainCutout && !opaqueFoliage) ? MaterialChannel::Cutout :
                                        cur.mainTranslucent ? MaterialChannel::Translucent : MaterialChannel::Opaque;
                        if (cur.glassFaces || cur.cutoutFaces) {
                            ch = cur.glassFaces & (1u<<f) ? MaterialChannel::Translucent :
                                 cur.cutoutFaces & (1u<<f) ? MaterialChannel::Cutout : MaterialChannel::Opaque;
                        }
                        bool emit = false;
                        if (ch == MaterialChannel::Opaque) {
                            emit = !adj.mainOpaqueFull;
                        } else if (ch == MaterialChannel::Cutout) {
                            emit = !adj.mainOpaqueFull;
                        } else if (ch == MaterialChannel::Water) {
                            const bool adjHasWater = adj.mainWater || adj.hasExtraWater;
                            emit = !adj.mainOpaqueFull && !adjHasWater;
                        } else {
                            // Translucent: suppress identical adjacent translucent faces (e.g. stained glass wall).
                            const bool sameAdj = adj.mainTranslucent && adj.owner &&
                                adj.mainMaterialId < adj.owner->materialPalette.size() &&
                                adj.owner->materialPalette[adj.mainMaterialId] == matName;
                            emit = !adj.mainOpaqueFull && !sameAdj;
                        }

                        // A neighboring block only hides faces that actually reach its cell.
                        if (!touchesBoundary(cur.mainBox,f) && ch != MaterialChannel::Water) emit = true;
                        const bool sameCluster = !node.key.lod || (pos[axis] >> 4) == ((pos[axis]+n[axis]) >> 4);
                        if (emit && sameCluster && !cur.partial && !adj.partial && !cur.hasExtraWater &&
                            !adj.hasExtraWater && adj.hasMain && adj.owner) {
                            const bool same = (cur.fullWidthLayer || cur.foliage) &&
                                adj.owner->materialPalette[adj.mainMaterialId] == matName;
                            if (same && ((cur.fullWidthLayer && adj.fullWidthLayer && cur.mainBox == adj.mainBox &&
                                          axis != 1) || (cur.foliage && adj.foliage))) emit = false;
                            if (f == 3 && adj.fullWidthLayer && !adj.mainWater && !adj.mainCutout && !adj.mainTranslucent &&
                                touchesBoundary(adj.mainBox,2) && touchesBoundary(cur.mainBox,3)) emit = false;
                        }
                        if (compoundBoxShape(cur.mainShape)) {
                            const auto base = cur.styleId;
                            forEachCompoundBox(cur.mainShape,[&](std::uint32_t box) {
                                if (touchesBoundary(box,f) && (adj.mainOpaqueFull ||
                                    (adjUnobserved && !options.emitUnobservedBoundaries))) return;
                                UnpackedQuad q{};
                                q.x=x; q.y=y; q.z=z; q.face=static_cast<FaceDir>(f);
                                q.styleId=styles.boxStyle(base,box); q.skyLight=faceSky; q.blockLight=faceBlock;
                                mesh.channels[static_cast<unsigned>(ch)].push_back(packQuad(q));
                                updateBounds(x,y,z);
                            });
                        } else if (connected) {
                            if (f == 0) {
                                const auto base = cur.styleId;
                                emitConnections(node, center, cur, x, y, z, base, styles,
                                                mesh.channels[static_cast<unsigned>(ch)], options.emitUnobservedBoundaries);
                                updateBounds(x,y,z);
                            }
                        } else if (cur.mainStair) {
                            const unsigned mask = stairMask(x, y, z, cur.mainShape);
                            const unsigned adjacentMask = adj.mainStair ? stairMask(x+n[0], y+n[1], z+n[2], adj.mainShape)
                                : (adj.mainOpaqueFull || (adjUnobserved && !options.emitUnobservedBoundaries) ? 255u : 0u);
                            // Bits are ordered X, Z, Y. Cull contact faces on both sides of a block boundary.
                            const unsigned axisBit = n[0] ? 1u : n[1] ? 4u : 2u;
                            const bool positive = n[0] + n[1] + n[2] > 0;
                            UnpackedQuad q{};
                            q.x = static_cast<std::uint8_t>(x);
                            q.y = static_cast<std::uint8_t>(y);
                            q.z = static_cast<std::uint8_t>(z);
                            q.face = static_cast<FaceDir>(f);
                            q.styleId = cur.styleId;
                            q.skyLight = faceSky;
                            q.blockLight = faceBlock;
                            for (unsigned half = 0; half < 8; ++half) {
                                const bool boundary = ((half & axisBit) != 0) == positive;
                                if (!(mask & (1u << half)) || ((boundary ? adjacentMask : mask) & (1u << (half ^ axisBit))))
                                    continue;
                                // Occlude at half-block resolution so the riser shades the tread below it.
                                q.cornerAo = cornerOcclusion([&](int du, int dv) {
                                    const int sx = int(half & 1) + n[0] + du*kFaceU[f][0] + dv*kFaceV[f][0];
                                    const int sy = int((half >> 2) & 1) + n[1] + du*kFaceU[f][1] + dv*kFaceV[f][1];
                                    const int sz = int((half >> 1) & 1) + n[2] + du*kFaceU[f][2] + dv*kFaceV[f][2];
                                    const unsigned bit = 1u << ((sx & 1) + 4*(sy & 1) + 2*(sz & 1));
                                    if (unsigned(sx)<2 && unsigned(sy)<2 && unsigned(sz)<2) return bool(mask & bit);
                                    const int nx=x+floorDiv2(sx), ny=y+floorDiv2(sy), nz=z+floorDiv2(sz);
                                    const auto v = sampleAt(node,nx,ny,nz,center);
                                    return v.mainOpaqueFull || (v.mainStair && (stairMask(nx,ny,nz,v.mainShape) & bit));
                                });
                                q.aux = static_cast<std::uint8_t>(half);
                                mesh.channels[static_cast<unsigned>(ch)].push_back(packQuad(q));
                                updateBounds(x, y, z);
                            }
                        } else if (emit) {
                            const auto styleId = cur.styleId;
                            MaskEntry entry{};
                            entry.mergeable = cur.fullWidthLayer || cur.mainShape == kEndPortalShape ||
                                (cur.mainWater && axis == 1) || cur.mainBox == packBoxSixteenths(0,0,0,16,16,16);
                            entry.styleId = styleId;
                            if ((cur.glassFaces || cur.cutoutFaces || opaqueFoliage) &&
                                (styles.entries()[styleId].channelAndFlags & 3u) != static_cast<unsigned>(ch)) {
                                auto style=styles.entries()[styleId];
                                style.channelAndFlags &= ~(3u | ((kStyleFlagCutout|kStyleFlagTranslucent|kStyleFlagSingleSidedCutout)<<8));
                                style.channelAndFlags |= static_cast<unsigned>(ch);
                                if (ch==MaterialChannel::Cutout) style.channelAndFlags |= kStyleFlagCutout<<8;
                                if (ch==MaterialChannel::Translucent) style.channelAndFlags |= kStyleFlagTranslucent<<8;
                                if (opaqueFoliage) {
                                    const auto* atlas = colors.atlas().get();
                                    for (auto& ft : style.faceTextures) {
                                        ft &= ~kFaceCutout;
                                        if (atlas) {
                                            const auto id = ft & 65535u;
                                            if (const auto dit = atlas->distantLeaves.find(id); dit != atlas->distantLeaves.end()) {
                                                ft = (ft & ~65535u) | (dit->second & 65535u);
                                            }
                                        }
                                    }
                                }
                                entry.styleId=styles.internRaw(style);
                            }
                            entry.skyLight = faceSky;
                            entry.blockLight = faceBlock;
                            entry.cornerAo = (ch == MaterialChannel::Water)
                                ? std::array<std::uint8_t, 4>{0, 0, 0, 0}
                                : computeFaceAo(x, y, z, f, flagsGrid, cur.foliage);
                            // WO-P10A: Coarse LOD >= 2 tolerance greedy merging for opaque terrain.
                            // Quantizing imperceptible 1-step distant light/AO differences lets greedy 2D merge
                            // coalesce distant hills and forests into 35-55% fewer quads with zero near-field loss.
                            if (node.key.lod >= 2 && ch == MaterialChannel::Opaque) {
                                if (node.key.lod == 2) {
                                    entry.skyLight = static_cast<std::uint8_t>(std::min<unsigned>(15u, (entry.skyLight + 1u) & ~1u));
                                    entry.blockLight = static_cast<std::uint8_t>(std::min<unsigned>(15u, (entry.blockLight + 1u) & ~1u));
                                    const auto [minIt, maxIt] = std::minmax_element(entry.cornerAo.begin(), entry.cornerAo.end());
                                    if (*maxIt - *minIt <= 1u) {
                                        const auto avg = static_cast<std::uint8_t>((entry.cornerAo[0] + entry.cornerAo[1] +
                                                                                    entry.cornerAo[2] + entry.cornerAo[3] + 2u) >> 2u);
                                        entry.cornerAo = {avg, avg, avg, avg};
                                    }
                                } else {
                                    entry.skyLight = static_cast<std::uint8_t>(std::min<unsigned>(15u, (entry.skyLight + 2u) & ~3u));
                                    entry.blockLight = static_cast<std::uint8_t>(std::min<unsigned>(15u, (entry.blockLight + 2u) & ~3u));
                                    const auto avg = static_cast<std::uint8_t>((entry.cornerAo[0] + entry.cornerAo[1] +
                                                                                entry.cornerAo[2] + entry.cornerAo[3] + 2u) >> 2u);
                                    entry.cornerAo = {avg, avg, avg, avg};
                                }
                            }
                            if (matName == "minecraft:grass" || matName == "minecraft:grass_block") {
                                if (f == 3 && blendBiomes) tintSurface(entry,Grass,x,y,z);
                                if (f != 2 && f != 3) {
                                    const auto above = sampleAt(node,x,y+1,z,center);
                                    const auto cap = above.hasMain ? std::string_view{above.owner->materialPalette[above.mainMaterialId]}
                                                                   : std::string_view{};
                                    if (cap == "minecraft:snow_layer" || cap == "minecraft:snow" ||
                                        cap == "minecraft:snow_block" || cap == "minecraft:powder_snow")
                                        entry.styleId = snowySide(styleId);
                                    else if (blendBiomes && (styles.entries()[styleId].faceTextures[f] & kFaceTintMask))
                                        entry.styleId = tintCell(styleId,Grass,x,y,z);
                                }
                            } else if (blendBiomes && biomeTintedLeaves(matName)) {
                                entry.styleId = tintCell(styleId,Foliage,x,y,z);
                            }
                            if (ch == MaterialChannel::Water && f == static_cast<std::size_t>(FaceDir::PosY)) {
                                entry.cornerAo = waterColumn(x, y, z);
                                if (blendBiomes) tintSurface(entry,Water,x,y,z);
                                // Standard Bedrock water top sits ~2/16 below full block top.
                                entry.aux = ((cur.mainShape & 0xF0U) == 0xF0U)
                                    ? static_cast<std::uint8_t>(std::min<unsigned>(14U, 2U + 2U * (cur.mainShape & 7U)))
                                    : std::uint8_t{2};
                            }
                            if (ch == MaterialChannel::Water && f != static_cast<std::size_t>(FaceDir::NegY))
                                entry.styleId = waterStyle(entry.styleId, x, y, z);
                            const auto ctmId = hasCtm && cur.mainMaterialId < ctmPalette.size()
                                                   ? ctmPalette[cur.mainMaterialId] : std::uint16_t{0};
                            if (ctmId != 0) {
                                auto const neighbours = ctmNeighbours(bm.ctmIds, x, y, z, int(f), ctmId);
                                bool const aboveSame = bm.ctmIds[paddedIndex(x, y + 1, z)] == ctmId;
                                const auto original = styles.entries()[entry.styleId].faceTextures[f];
                                if (auto const texture = colors.ctmFaceId(ctmId, unsigned(f), neighbours,
                                        ctmCoordinate(0, x), ctmCoordinate(1, y), ctmCoordinate(2, z),
                                        aboveSame, original);
                                    texture && texture != original) {
                                    const auto key = (std::uint64_t(texture) << 19) | (std::uint64_t(entry.styleId) << 3) | f;
                                    auto& cached = ctmStyles[(texture * 17u + entry.styleId * 31u + f) % ctmStyles.size()];
                                    if (cached.key != key) {
                                        auto style = styles.entries()[entry.styleId];
                                        style.faceTextures[f] = texture;
                                        cached = {key, styles.internRaw(style)};
                                    }
                                    entry.styleId = cached.style;
                                }
                            }
                            put(static_cast<std::size_t>(ch), u, v, entry);
                            updateBounds(x, y, z);
                        }
                    }

                    // 2) Waterlogged extra layer emission (emits in Water channel independently of main layer).
                    if (cur.hasExtraWater && (!adjUnobserved || options.emitUnobservedBoundaries)) {
                        const bool adjHasWater = adj.mainWater || adj.hasExtraWater;
                        if (!adj.mainOpaqueFull && !adjHasWater) {
                            const auto styleId = cur.extraStyleId;
                            MaskEntry entry{};
                            entry.mergeable = true;
                            entry.styleId = styleId;
                            entry.skyLight = faceSky;
                            entry.blockLight = faceBlock;
                            if (f == static_cast<std::size_t>(FaceDir::PosY)) {
                                entry.cornerAo = waterColumn(x, y, z);
                                if (blendBiomes) tintSurface(entry,Water,x,y,z);
                            }
                            entry.aux = (f == static_cast<std::size_t>(FaceDir::PosY)) ? std::uint8_t{2} : std::uint8_t{0};
                            if (f != static_cast<std::size_t>(FaceDir::NegY))
                                entry.styleId = waterStyle(entry.styleId, x, y, z);
                            put(static_cast<std::size_t>(MaterialChannel::Water), u, v, entry);
                            updateBounds(x, y, z);
                        }
                    }
                }
            }

            // Greedy 2D merge per channel on the (u, v) slice.
            for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
                auto& mask = masks[ch];
                auto& valid = rowValid[ch];
                for (int v = lo[vAxis]; v < hi[vAxis]; ++v) {
                    while (const auto pending = valid[v]) {
                        const int u = std::countr_zero(pending);
                        const auto base = mask[v * kNodeSize + u];
                        int width = 1;
                        int height = 1;
                        if (base & MaskEntry::kMergeable) {
                            const int half = kNodeSize / 2;
                            const bool partialHeight = (base & MaskEntry::kPartialHeight) != 0;
                            const int uEnd = partialHeight && uAxis == 1 ? u + 1 :
                                             node.key.lod && u < half ? std::min(hi[uAxis], half) : hi[uAxis];
                            const int vEnd = partialHeight && vAxis == 1 ? v + 1 :
                                             node.key.lod && v < half ? std::min(hi[vAxis], half) : hi[vAxis];
                            const int run = std::min<int>(std::countr_one(pending >> u), uEnd - u);
                            while (width < run && mask[v * kNodeSize + u + width] == base) ++width;
                            const auto span = bitRange(u, width);
                            while (v + height < vEnd && (valid[v + height] & span) == span) {
                                const auto* row = &mask[(v + height) * kNodeSize + u];
                                if (!std::all_of(row, row + width, [&](auto entry) { return entry == base; })) break;
                                ++height;
                            }
                        }

                        int pos[3]{};
                        pos[axis] = slice;
                        pos[uAxis] = u;
                        pos[vAxis] = v;

                        UnpackedQuad uq{};
                        uq.x = static_cast<std::uint8_t>(pos[0]);
                        uq.y = static_cast<std::uint8_t>(pos[1]);
                        uq.z = static_cast<std::uint8_t>(pos[2]);
                        uq.width = static_cast<std::uint8_t>(width);
                        uq.height = static_cast<std::uint8_t>(height);
                        uq.face = static_cast<FaceDir>(f);
                        uq.skyLight = static_cast<std::uint8_t>((base >> 16) & 15);
                        uq.blockLight = static_cast<std::uint8_t>((base >> 20) & 15);
                        uq.styleId = static_cast<std::uint16_t>(base);
                        for (unsigned corner = 0; corner < uq.cornerAo.size(); ++corner)
                            uq.cornerAo[corner] = static_cast<std::uint8_t>((base >> (24 + 2 * corner)) & 3);
                        uq.aux = static_cast<std::uint8_t>(base >> 32);
                        mesh.channels[ch].push_back(packQuad(uq));

                        const auto keep = ~bitRange(u, width);
                        for (int dv = 0; dv < height; ++dv) {
                            valid[v + dv] &= keep;
                            std::fill_n(&mask[(v + dv) * kNodeSize + u], width, std::uint64_t{0});
                        }
                    }
                }
            }
        }
    }

    // 地下整块可以包含多种岩石或光照；调色板条数不能代表覆盖是否完整。
    const auto provenSolid = [](const SampledVoxel& cell) { return cell.provenFullSolid; };
    if (!mesh.hasGeometry() && node.key.lod == 0 && node.packed &&
        !center.classified[0].empty() &&
        std::ranges::all_of(center.classified[0], provenSolid)) {
        mesh.enclosedSolid = true;
        for (unsigned face = 0; face < 6 && mesh.enclosedSolid; ++face) {
            if (!node.neighbors[face] || !node.neighbors[face]->packed) {
                mesh.enclosedSolid = false;
                break;
            }
            const int axis = kFaceAxis[face];
            const int plane = kFacePositive[face] ? 0 : 31;
            for (int v = 0; v < 32 && mesh.enclosedSolid; ++v) {
                for (int u = 0; u < 32; ++u) {
                    std::array<int, 3> p{};
                    p[axis] = plane;
                    p[(axis + 1) % 3] = u;
                    p[(axis + 2) % 3] = v;
                    if (!center.rawNeighbor(face, voxelIndex(p[0], p[1], p[2])).provenFullSolid) {
                        mesh.enclosedSolid = false;
                        break;
                    }
                }
            }
        }
    }
    mesh.faceOctants = 0;
    mesh.octantQuadStarts = {};
    mesh.faceQuadStarts = {};
    mesh.octantFaceQuadStarts = {};
    mesh.faceBucketed = true;
    const auto styleEntries = styles.entries();
    thread_local std::vector<CompactQuad> scratch;
    if (mesh.key.lod == 0) {
        // O(Q) counting-sort scatter into 7 face buckets (NegX..PosZ + Unculled).
        for (std::size_t ch = 0; ch < mesh.channels.size(); ++ch) {
            auto& quads = mesh.channels[ch];
            auto& starts = mesh.faceQuadStarts[ch];
            if (quads.empty()) continue;
            if (ch == static_cast<std::size_t>(MaterialChannel::Cutout)) {
                starts.fill(0);
                starts[NodeQuadMesh::kFaceBucketCount] = static_cast<std::uint32_t>(quads.size());
                continue;
            }
            std::array<std::uint32_t, NodeQuadMesh::kFaceBucketCount> counts{};
            for (const auto q : quads) ++counts[faceBucketOfQuad(ch, q, styleEntries)];
            std::uint32_t cursor = 0;
            for (std::size_t b = 0; b < NodeQuadMesh::kFaceBucketCount; ++b) {
                starts[b] = cursor;
                cursor += counts[b];
            }
            starts[NodeQuadMesh::kFaceBucketCount] = cursor;
            auto writePos = starts;
            scratch.resize(quads.size());
            for (const auto q : quads) {
                const auto b = faceBucketOfQuad(ch, q, styleEntries);
                scratch[writePos[b]++] = q;
            }
            std::ranges::copy(scratch, quads.begin());
        }
    } else {
        const float scale = float(1u << mesh.key.lod);
        for (const auto& channel : mesh.channels) {
            if (mesh.faceOctants == 0xFFU) break;
            for (const auto quad : channel) {
                const auto uq = unpackQuad(quad);
                const auto& st = styleEntries[uq.styleId];
                const std::uint32_t sFlags = st.channelAndFlags >> 8U;
                std::array<float, 3> qLo{}, qHi{};
                if ((sFlags & (kStyleFlagModelFace | kStyleFlagCrossedPlant)) != 0U) {
                    const auto verts = expandQuadVerticesCpu(quad, st, scale);
                    qLo = qHi = verts.front().localPos;
                    for (const auto& vertex : verts) for (unsigned axis = 0; axis < 3; ++axis) {
                        qLo[axis] = std::min(qLo[axis], vertex.localPos[axis]);
                        qHi[axis] = std::max(qHi[axis], vertex.localPos[axis]);
                    }
                } else {
                    const auto fIdx = static_cast<std::size_t>(uq.face);
                    const auto& uAx = kFaceU[fIdx];
                    std::array<float, 3> bMin{
                        static_cast<float>(st.boxMinMax & 15U) / 16.0F,
                        static_cast<float>((st.boxMinMax >> 4U) & 15U) / 16.0F,
                        static_cast<float>((st.boxMinMax >> 8U) & 15U) / 16.0F,
                    };
                    std::array<float, 3> bMax{
                        static_cast<float>(((st.boxMinMax >> 12U) & 15U) + 1U) / 16.0F,
                        static_cast<float>(((st.boxMinMax >> 16U) & 15U) + 1U) / 16.0F,
                        static_cast<float>(((st.boxMinMax >> 20U) & 15U) + 1U) / 16.0F,
                    };
                    if ((sFlags & kStyleFlagWater) != 0U) {
                        if (uq.face == FaceDir::PosY && uq.aux > 0)
                            bMax[1] = 1.0F - static_cast<float>(uq.aux) / (16.0F * scale);
                        else
                            bMax[1] = 1.0F - (1.0F - bMax[1]) / scale;
                        bMax[1] -= static_cast<float>(st.channelAndFlags >> 20U) / scale;
                    } else if ((sFlags & kStyleFlagStair) != 0U) {
                        bMin = {0.5F * (uq.aux & 1U), 0.5F * ((uq.aux >> 2U) & 1U), 0.5F * ((uq.aux >> 1U) & 1U)};
                        bMax = {bMin[0] + 0.5F, bMin[1] + 0.5F, bMin[2] + 0.5F};
                    }
                    const std::array<float, 3> base{static_cast<float>(uq.x), static_cast<float>(uq.y), static_cast<float>(uq.z)};
                    const float wSpan = static_cast<float>(uq.width - 1U);
                    const float hSpan = static_cast<float>(uq.height - 1U);
                    for (unsigned axis = 0; axis < 3; ++axis) {
                        if (static_cast<int>(axis) == kFaceAxis[fIdx]) {
                            qLo[axis] = qHi[axis] = (base[axis] + (kFacePositive[fIdx] ? bMax[axis] : bMin[axis])) * scale;
                        } else if (uAx[axis] != 0) {
                            qLo[axis] = (base[axis] + bMin[axis]) * scale;
                            qHi[axis] = (base[axis] + wSpan + bMax[axis]) * scale;
                        } else {
                            qLo[axis] = (base[axis] + bMin[axis]) * scale;
                            qHi[axis] = (base[axis] + hSpan + bMax[axis]) * scale;
                        }
                    }
                }
                const float mid = 16.0F * scale;
                const unsigned xMask = (qLo[0] <= mid ? 1U : 0U) | (qHi[0] >= mid ? 2U : 0U);
                const unsigned yMask = (qLo[1] <= mid ? 1U : 0U) | (qHi[1] >= mid ? 2U : 0U);
                const unsigned zMask = (qLo[2] <= mid ? 1U : 0U) | (qHi[2] >= mid ? 2U : 0U);
                for (unsigned oct = 0; oct < 8; ++oct) {
                    if ((xMask & (1U << (oct & 1U))) &&
                        (yMask & (1U << ((oct >> 1U) & 1U))) &&
                        (zMask & (1U << ((oct >> 2U) & 1U)))) {
                        mesh.faceOctants |= static_cast<std::uint8_t>(1U << oct);
                    }
                }
                if (mesh.faceOctants == 0xFFU) break;
            }
        }
        // O(Q) counting-sort scatter into (faceBucket * 8 + octant) buckets so whole-node draws
        // get contiguous 6-direction face culling while partial-handoff draws keep exact octant yield.
        constexpr std::size_t kSubBuckets = NodeQuadMesh::kFaceBucketCount * 8U;
        for (std::size_t ch = 0; ch < mesh.channels.size(); ++ch) {
            auto& quads = mesh.channels[ch];
            auto& subStarts = mesh.octantFaceQuadStarts[ch];
            auto& faceStarts = mesh.faceQuadStarts[ch];
            if (quads.empty()) continue;
            std::array<std::uint32_t, kSubBuckets> counts{};
            for (const auto q : quads) {
                const unsigned key = faceBucketOfQuad(ch, q, styleEntries) * 8U + clusterOfQuad(q);
                ++counts[key];
            }
            std::uint32_t cursor = 0;
            for (std::size_t b = 0; b < NodeQuadMesh::kFaceBucketCount; ++b) {
                faceStarts[b] = cursor;
                for (std::size_t oct = 0; oct < 8U; ++oct) {
                    const std::size_t key = b * 8U + oct;
                    subStarts[key] = cursor;
                    cursor += counts[key];
                }
            }
            faceStarts[NodeQuadMesh::kFaceBucketCount] = cursor;
            subStarts[kSubBuckets] = cursor;
            auto writePos = subStarts;
            scratch.resize(quads.size());
            for (const auto q : quads) {
                const unsigned key = faceBucketOfQuad(ch, q, styleEntries) * 8U + clusterOfQuad(q);
                scratch[writePos[key]++] = q;
            }
            std::ranges::copy(scratch, quads.begin());
        }
    }
    return mesh;
}

JointV2FixtureScene makeJointV2FixtureScene(const ColorLut& colors, std::uint64_t worldHash) {
    JointV2FixtureScene scene{};
    const std::vector<std::string> palette{
        "minecraft:air",
        "minecraft:stone",
        "minecraft:grass_block",
        "minecraft:water",
        "minecraft:oak_leaves",
        "minecraft:oak_log",
        "minecraft:oak_slab",
        "minecraft:oak_fence",
        "minecraft:blue_stained_glass",
        "minecraft:snow_layer",
    };
    const std::vector<std::string> biomes{"minecraft:plains"};

    auto makeEmptyNode = [&](std::int32_t nx, std::int32_t ny, std::int32_t nz) {
        OwnedVoxelNode n{};
        n.key = {worldHash, 0, 0, nx, ny, nz};
        n.revision = 1;
        n.materialPalette = palette;
        n.biomePalette = biomes;
        n.voxels.assign(kNodeVoxelCount, VoxelCell{0, 0, 0, 15, 0, 0, 0});
        return n;
    };

    // Node 0: (0, -1, 0) -> world Y = [-32, -1], X = [0, 31], Z = [0, 31]
    // Negative-Y bedrock/stone foundation with a hollow lit cave cavity and stone pillar reaching y=-1 (cross-node into (0,0,0)).
    auto negY = makeEmptyNode(0, -1, 0);
    for (int y = 0; y < 32; ++y) {
        for (int z = 0; z < 32; ++z) {
            for (int x = 0; x < 32; ++x) {
                auto& cell = negY.voxels[voxelIndex(x, y, z)];
                // Solid stone base from y=-16..-1 (local y=16..31)
                if (y >= 16) {
                    cell.materialId = 1; // stone
                    cell.skyLight = 0;
                    cell.blockLight = 0;
                }
                // Hollow cave carved inside negative Y: local x=6..25, y=18..27, z=0..24 (open toward -Z so camera sees inside!)
                if (x >= 6 && x <= 25 && y >= 18 && y <= 27 && z <= 24) {
                    cell.materialId = 0; // air cavity
                    cell.skyLight = (z <= 4) ? 12 : 4;
                    cell.blockLight = (x >= 13 && x <= 18 && z >= 10 && z <= 15) ? 14 : 8;
                }
                // Underground water pool inside cave floor (local y=17, x=10..21, z=4..16)
                if (x >= 10 && x <= 21 && y == 17 && z >= 4 && z <= 16) {
                    cell.materialId = 3; // water
                    cell.skyLight = 6;
                    cell.blockLight = 10;
                }
            }
        }
    }

    // Node 1: (0, 0, 0) -> world Y = [0, 31], X = [0, 31], Z = [0, 31]
    // Cross-node stone continuity at y=0 and x=31, grass terrace, stepped lake with waterlogged fence,
    // oak tree with leaf canopy (Cutout), stained glass beacon window (Translucent), slabs & snow layers.
    auto mainNode = makeEmptyNode(0, 0, 0);
    for (int z = 0; z < 32; ++z) {
        for (int x = 0; x < 32; ++x) {
            // Base stone y=0..3 continuous with negY (0,-1,0) and eastNode (1,0,0)
            for (int y = 0; y <= 3; ++y) {
                auto& c = mainNode.voxels[voxelIndex(x, y, z)];
                c.materialId = 1;
                c.skyLight = 15;
            }
            // Grass top at y=4 except water basin x=2..14, z=4..16
            if (x >= 2 && x <= 14 && z >= 4 && z <= 16) {
                auto& w = mainNode.voxels[voxelIndex(x, 4, z)];
                w.materialId = 3; // water
                w.skyLight = 15;
                // Waterlogged oak fence post inside the pond at (6, 4, 8)
                if (x == 6 && z == 8) {
                    w.materialId = 7; // oak_fence
                    w.shape = fenceShape("minecraft:oak_fence");
                    w.extraMaterialId = 3; // water
                }
            } else {
                auto& g = mainNode.voxels[voxelIndex(x, 4, z)];
                g.materialId = 2; // grass_block
                g.skyLight = 15;
            }
        }
    }
    // Cross-node solid stone wall extending flush to x=31 (seam with node (1,0,0)), y=4..11, z=10..22
    for (int y = 4; y <= 11; ++y) {
        for (int z = 10; z <= 22; ++z) {
            for (int x = 24; x < 32; ++x) {
                auto& c = mainNode.voxels[voxelIndex(x, y, z)];
                c.materialId = 1; // stone
                c.skyLight = 15;
            }
        }
    }
    // Oak tree at (18, 5..12, 14) with leaf canopy (Cutout)
    for (int y = 5; y <= 9; ++y) {
        mainNode.voxels[voxelIndex(18, y, 14)].materialId = 5; // oak_log
    }
    for (int y = 9; y <= 12; ++y) {
        const int r = (y == 12) ? 1 : 2;
        for (int dz = -r; dz <= r; ++dz) {
            for (int dx = -r; dx <= r; ++dx) {
                auto& leaf = mainNode.voxels[voxelIndex(18 + dx, y, 14 + dz)];
                if (leaf.materialId == 0) {
                    leaf.materialId = 4; // oak_leaves
                    leaf.skyLight = 15;
                }
            }
        }
    }
    // Stained glass screen (Translucent) at x=10..15, y=5..9, z=20
    for (int y = 5; y <= 9; ++y) {
        for (int x = 10; x <= 15; ++x) {
            auto& gl = mainNode.voxels[voxelIndex(x, y, 20)];
            gl.materialId = 8; // blue_stained_glass
            gl.skyLight = 15;
        }
    }
    // Non-full slabs (lower slab) & snow layers on terrace
    for (int x = 16; x <= 22; ++x) {
        auto& slab = mainNode.voxels[voxelIndex(x, 5, 6)];
        slab.materialId = 6; // oak_slab
        slab.shape = 0x04;   // lower half slab
        slab.skyLight = 15;

        auto& snow = mainNode.voxels[voxelIndex(x, 5, 8)];
        snow.materialId = 9; // snow_layer
        snow.shape = 0x02;   // 2/8 height snow
        snow.skyLight = 15;
    }

    // Node 2: (1, 0, 0) -> world X = [32, 63], Y = [0, 31], Z = [0, 31]
    // Continuation of cross-node solid stone wall at x=0..7, y=0..11, z=10..22 + grass terrace.
    auto eastNode = makeEmptyNode(1, 0, 0);
    for (int z = 0; z < 32; ++z) {
        for (int x = 0; x < 16; ++x) {
            for (int y = 0; y <= 3; ++y) {
                eastNode.voxels[voxelIndex(x, y, z)].materialId = 1;
                eastNode.voxels[voxelIndex(x, y, z)].skyLight = 15;
            }
            eastNode.voxels[voxelIndex(x, 4, z)].materialId = 2;
            eastNode.voxels[voxelIndex(x, 4, z)].skyLight = 15;
        }
    }
    for (int y = 4; y <= 11; ++y) {
        for (int z = 10; z <= 22; ++z) {
            for (int x = 0; x <= 7; ++x) {
                eastNode.voxels[voxelIndex(x, y, z)].materialId = 1;
                eastNode.voxels[voxelIndex(x, y, z)].skyLight = 15;
            }
        }
    }

    // Wire cross-node neighbor states.
    negY.neighborState[static_cast<std::size_t>(FaceDir::PosY)] = BoundaryState::Occupied;
    mainNode.neighborState[static_cast<std::size_t>(FaceDir::NegY)] = BoundaryState::Occupied;
    mainNode.neighborState[static_cast<std::size_t>(FaceDir::PosX)] = BoundaryState::Occupied;
    eastNode.neighborState[static_cast<std::size_t>(FaceDir::NegX)] = BoundaryState::Occupied;

    scene.nodes.push_back(std::move(negY));
    scene.nodes.push_back(std::move(mainNode));
    scene.nodes.push_back(std::move(eastNode));

    const auto v0 = scene.nodes[0].view();
    const auto v1 = scene.nodes[1].view();
    const auto v2 = scene.nodes[2].view();

    std::array<const VoxelNodeView*, 6> n0{};
    n0[static_cast<std::size_t>(FaceDir::PosY)] = &v1;
    std::array<const VoxelNodeView*, 6> n1{};
    n1[static_cast<std::size_t>(FaceDir::NegY)] = &v0;
    n1[static_cast<std::size_t>(FaceDir::PosX)] = &v2;
    std::array<const VoxelNodeView*, 6> n2{};
    n2[static_cast<std::size_t>(FaceDir::NegX)] = &v1;

    scene.meshes.push_back(buildNodeQuadMesh(scene.nodes[0].view(n0), colors, scene.styles));
    scene.meshes.push_back(buildNodeQuadMesh(scene.nodes[1].view(n1), colors, scene.styles));
    scene.meshes.push_back(buildNodeQuadMesh(scene.nodes[2].view(n2), colors, scene.styles));
    return scene;
}

} // namespace horizon::lod::v2
