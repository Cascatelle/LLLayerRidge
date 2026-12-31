#include "horizon/lod_core/downsample.hpp"
#include "horizon/lod_core/ingest.hpp"
#include "horizon/lod_core/mesher.hpp"
#include "horizon/lod_core/scheduler.hpp"
#include "horizon/lod_core/v2_quad_mesher.hpp"
#include "rd_bridge/probe/frame_probe.hpp"
#include "voxel_ray_test.hpp"
#include "../../src/lod_core/src/block_models.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <numbers>
#include <set>
#include <source_location>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace {

using namespace horizon::lod;

void check(bool value, std::string_view description,
           std::source_location location = std::source_location::current()) {
    if (!value) {
        throw std::runtime_error(std::string{location.file_name()} + ":" +
                                 std::to_string(location.line()) + " " + std::string{description});
    }
}

SubChunkSnapshot airSection(std::int32_t x, std::int32_t z, std::int16_t y = 0) {
    SubChunkSnapshot snapshot;
    snapshot.chunkX = x;
    snapshot.chunkZ = z;
    snapshot.sectionY = y;
    snapshot.mainLayer.fill(kAirMaterialId);
    snapshot.materialPalette.insert(snapshot.materialPalette.end(), {"minecraft:stone", "minecraft:water"});
    snapshot.skyLight.fill(15);
    return snapshot;
}

constexpr std::size_t column(std::size_t x, std::size_t z) { return z * kTileCols + x; }

void testPhotonMaterials() {
    using namespace horizon::lod::v2;
    static_assert(sizeof(CompactQuad) == 8 && sizeof(GpuQuadStyle) == 68);
    ColorLut colors;
    QuadStyleTable styles;
    const auto verify = [&](std::string_view block, unsigned mask, std::uint8_t shape = 0) {
        const std::string id = "minecraft:" + std::string(block);
        const auto index = styles.intern(id, "minecraft:plains", shape, colors);
        check(styles.entries()[index].shaderpackMaterialId() == mask, id);
    };
    for (auto name : {"short_grass","tallgrass","fern","poppy","wheat","carrots","potatoes",
                      "beetroot","beetroots","waterlily","lily_pad","red_flower"}) verify(name,2);
    for (auto name : {"tall_grass","large_fern","sunflower","lilac","peony","rose_bush","double_plant","pitcher_plant"}) {
        verify(name,3,0xc0);
        verify(name,4,0xc1);
    }
    verify("seagrass",3,kLowerSeagrassShape);
    verify("seagrass",4,kUpperSeagrassShape);
    for (auto name : {"oak_leaves","cherry_leaves","azalea_leaves_flowered","pale_oak_leaves","leaves2"}) verify(name,5);
    for (auto name : {"sand","sandstone","chiseled_sandstone"}) verify(name,7);
    for (auto name : {"ice","packed_ice","blue_ice"}) verify(name,8);
    for (auto name : {"red_sand","red_sandstone","smooth_red_sandstone"}) verify(name,9);
    for (auto name : {"quartz_block","diamond_block","emerald_block","lapis_block","iron_block","gold_block","netherite_block"}) verify(name,13);
    for (auto name : {"copper_block","waxed_copper","waxed_weathered_cut_copper","oxidized_copper"}) verify(name,27);
    for (auto name : {"waxed_oxidized_lightning_rod","lightning_rod","copper_grate"}) verify(name,28);
    verify("sea_lantern",32);
    verify("end_rod",33);
    for (auto name : {"glowstone","lantern","lit_redstone_lamp"}) verify(name,35);
    for (auto name : {"torch","campfire","lit_campfire","lit_furnace","lit_smoker","lit_blast_furnace"}) verify(name,36);
    for (auto name : {"redstone_torch","redstone_wall_torch","lit_redstone_ore","lit_deepslate_redstone_ore"}) verify(name,38);
    for (auto name : {"lava","flowing_lava"}) verify(name,39);
    for (auto name : {"magma","magma_block","shroomlight"}) verify(name,40);
    verify("lit_pumpkin",42);
    for (auto name : {"soul_lantern","soul_torch","soul_wall_torch","soul_fire","soul_campfire","lit_soul_campfire"}) verify(name,43);
    verify("beacon",44);
    verify("sculk",46);
    verify("ochre_froglight",51);
    verify("verdant_froglight",52);
    verify("pearlescent_froglight",53);
    for (auto name : {"portal","nether_portal"}) verify(name,62);
    for (auto name : {"campfire","soul_campfire","lit_campfire","lit_soul_campfire"}) verify(name,30,kExtinguishedCampfireShape);
    for (auto name : {"furnace","blast_furnace","smoker","redstone_lamp","redstone_ore","deepslate_redstone_ore"}) verify(name,0);
    verify("copper_bulb",27); // Photon has a distinct non-emitting copper rule.
    verify("unlit_redstone_torch",0);
    for (auto name : {"snow","snow_layer","snow_block","powder_snow"}) verify(name,80);
    for (auto name : {"stone","grass","grass_block","water","unlisted_solid"}) verify(name,0);
    verify("blue_stained_glass",87);

    ColorLut::Table blocks;
    for (const auto name : {"redstone_torch", "unlit_redstone_torch", "campfire", "tall_grass", "seagrass", "warped_stem"})
        blocks.emplace("minecraft:" + std::string(name), colors.lookup("minecraft:stone"));
    colors.replaceOverrides(std::move(blocks));
    const auto keys = colors.blockKeys();
    std::set<std::uint32_t> distinctKeys;
    std::set<std::string> distinctNames;
    for (const auto& [name, key] : keys) {
        distinctKeys.insert(key);
        distinctNames.insert(name);
    }
    check(distinctKeys.size() == keys.size() && distinctNames.size() == keys.size() && !distinctKeys.contains(0),
          "Arke gets one name per nonzero block key");
    const auto named = [&](std::string_view material, std::uint8_t shape) {
        const auto key = colors.blockKey(material, shape);
        const auto it = std::ranges::find_if(keys, [&](const auto& entry) { return entry.second == key; });
        return it == keys.end() ? std::string() : it->first;
    };
    check(named("minecraft:redstone_torch", 0) == "minecraft:redstone_torch" &&
          named("minecraft:unlit_redstone_torch", 0) == "minecraft:unlit_redstone_torch" &&
          named("minecraft:campfire", kCampfireShape) == "minecraft:campfire[extinguished=0]" &&
          named("minecraft:campfire", kExtinguishedCampfireShape) == "minecraft:campfire[extinguished=1]",
          "Arke tells lit and unlit blocks apart");
    check(named("minecraft:tall_grass", 0xc0) == "minecraft:tall_grass[upper_block_bit=0]" &&
          named("minecraft:tall_grass", 0xc1) == "minecraft:tall_grass[upper_block_bit=1]" &&
          named("minecraft:seagrass", kLowerSeagrassShape) == "minecraft:seagrass[sea_grass_type=double_bot]" &&
          named("minecraft:seagrass", kUpperSeagrassShape) == "minecraft:seagrass[sea_grass_type=double_top]",
          "Arke tells both plant halves apart");
    check(named("minecraft:warped_stem", 0) == "minecraft:warped_stem[pillar_axis=y]" &&
          named("minecraft:warped_stem", 0xe1) == "minecraft:warped_stem[pillar_axis=x]" &&
          named("minecraft:warped_stem", 0xe2) == "minecraft:warped_stem[pillar_axis=z]", "Arke tells all pillar axes apart");
    check(named("minecraft:water", 0) == "minecraft:water" && colors.blockKey("minecraft:unlisted_solid", 0) == 0,
          "Water has a key of its own and unknown blocks have none");
    QuadStyleTable keyedStyles;
    const auto tallGrass = keyedStyles.intern("minecraft:tall_grass", "minecraft:plains", 0xc1, colors);
    check(keyedStyles.entries()[tallGrass].blockKey == colors.blockKey("minecraft:tall_grass", 0xc1), "Styles carry their block key");
}

void testSnapshotExtraLayer() {
    SubChunkSnapshot empty;
    check(!empty.extraLayer && !empty.extraLayer.has_value(), "Extra layer starts empty");
    const auto emptyCopy = empty;
    auto movedEmpty = std::move(empty);
    check(!emptyCopy.extraLayer && !movedEmpty.extraLayer, "Empty layer survives copy and move");

    SubChunkSnapshot original;
    const auto index = SubChunkSnapshot::blockIndex(4, 5, 6);
    original.extraLayer.emplace()[index] = 2;
    auto copied = original;
    copied.extraLayer->at(index) = 3;
    check(original.extraLayer->at(index) == 2 && copied.extraLayer->at(index) == 3,
          "Copy construction owns independent overlay blocks");
    copied = original;
    check((*copied.extraLayer)[index] == 2 && copied.extraLayer.operator->() != original.extraLayer.operator->(),
          "Copy assignment copies overlay blocks");
    const auto* storage = copied.extraLayer.operator->();
    auto moved = std::move(copied);
    check(!copied.extraLayer && moved.extraLayer.operator->() == storage && (*moved.extraLayer)[index] == 2,
          "Move construction transfers overlay storage");
    movedEmpty = std::move(moved);
    check(!moved.extraLayer && movedEmpty.extraLayer.operator->() == storage,
          "Move assignment transfers overlay storage");
    movedEmpty = emptyCopy;
    check(!movedEmpty.extraLayer, "Assigning an empty layer drops the overlay");
    original.extraLayer.emplace();
    check((*original.extraLayer)[index] == 0, "Emplace value-initializes overlay blocks");
    original.extraLayer.reset();
    check(!original.extraLayer, "Reset releases overlay storage");
    std::cout << "PASS snapshot extra layer value semantics\n";
}

void testIngest() {
    const ColorLut colors;
    const auto key = lod0KeyForChunk(37, 0, -1, -1);
    check(key.tileX == -1 && key.tileZ == -1, "negative chunk addresses floor into the correct tile");
    std::vector<SubChunkSnapshot> sections;
    for (std::int16_t y = -4; y <= 0; ++y) {
        sections.push_back(airSection(-1, -1, y));
    }
    sections[0].mainLayer[SubChunkSnapshot::blockIndex(0, 0, 0)] = 1;  // -64
    sections[2].mainLayer[SubChunkSnapshot::blockIndex(0, 15, 0)] = 1; // -17
    sections[3].mainLayer[SubChunkSnapshot::blockIndex(0, 0, 0)] = 1;  // -16
    sections[3].mainLayer[SubChunkSnapshot::blockIndex(0, 15, 0)] = 1; // -1
    sections[4].mainLayer[SubChunkSnapshot::blockIndex(0, 0, 0)] = 1;  // 0
    sections[3].extraLayer.emplace();
    (*sections[3].extraLayer)[SubChunkSnapshot::blockIndex(0, 15, 0)] = 2;
    sections[4].extraLayer.emplace();
    (*sections[4].extraLayer)[SubChunkSnapshot::blockIndex(0, 1, 0)] = 2;
    sections[0].mainLayer[SubChunkSnapshot::blockIndex(2, 0, 0)] = kUnknownMaterialId;
    sections[0].mainLayer[SubChunkSnapshot::blockIndex(2, 1, 0)] = 1;
    for (std::int16_t y = -4; y <= 0; ++y) {
        auto placeholder = airSection(-2, -1, y);
        placeholder.isPlaceholder = true;
        sections.push_back(std::move(placeholder));
    }
    sections.push_back(airSection(-1, -1, 4));
    const auto tile = ingestTile(key, sections, 10, 3, colors, SectionRange{-4, 0});
    const auto spans = tile.columnSpans(column(16, 16));
    check(tile.revision == 3 && tile.worldEpoch == 10, "tile revision and world epoch");
    check(tile.coverage[column(16, 16)] == ColumnCoverage::Occupied, "complete occupied column");
    check(spans.size() == 5, "three solid and two separate water intervals");
    check(spans[0].y0 == -64 && spans[0].y1 == -63, "bottom negative section height");
    check(spans[1].y0 == -17 && spans[1].y1 == -15, "interval merges over the -17/-16 boundary");
    check(spans[2].y0 == -1 && spans[2].y1 == 0 &&
          spans[2].flags == static_cast<std::uint8_t>(SpanFlags::Water), "waterlogged voxel preserves the extra layer");
    check(spans[3].y0 == -1 && spans[3].y1 == 1 &&
          spans[3].flags == static_cast<std::uint8_t>(SpanFlags::Opaque), "water leaves the supporting step intact");
    check(spans[4].y0 == 1 && spans[4].y1 == 2, "water above the step");
    check(tile.coverage[column(17, 16)] == ColumnCoverage::KnownAir, "known air");
    check(tile.coverage[column(18, 16)] == ColumnCoverage::Unknown &&
          tile.columnSpans(column(18, 16)).size() == 1, "unknown voxel retains known solid evidence");
    check(tile.coverage[column(0, 16)] == ColumnCoverage::Unknown &&
          tile.columnSpans(column(0, 16)).empty(), "air-filled placeholder stays unknown");
    check(tile.coverage[column(0, 0)] == ColumnCoverage::Unknown, "missing sub-chunk stays unknown");
    const auto stored = ingestTile(key,std::span{sections}.first(1),10,4,colors,SectionRange{-4,19},nullptr,8);
    const auto updated = ingestTile(key,std::span{sections}.subspan(2,1),10,5,colors,SectionRange{-4,19},&stored);
    check(updated.coverage[column(17,16)] == ColumnCoverage::KnownAir &&
          updated.coverage[column(0,0)] == ColumnCoverage::Unknown &&
          updated.coverage[column(18,16)] == ColumnCoverage::Unknown,
          "Sparse saved terrain must distinguish omitted air, unfamiliar cells and unvisited chunks after a live edit");
    const auto mesh = buildTileMesh(tile, colors);
    check(mesh.statistics.water.top == 1, "open water is rendered and contained water is clipped");
}

void testDownsample() {
    const ColorLut colors;
    const TileKey key{37, 0, 1, -1, 0};
    std::array<LodTile, 4> fine;
    std::array<const LodTile*, 4> children{};
    for (std::size_t c = 0; c < fine.size(); ++c) {
        const auto x = -4 + 2 * static_cast<int>(c % 2);
        const auto z = 2 * static_cast<int>(c / 2);
        auto snap = airSection(x, z);
        if (c == 0) {
            for (std::size_t y : {0U, 1U, 4U, 8U, 9U}) {
                snap.mainLayer[SubChunkSnapshot::blockIndex(0, y, 0)] = 1;
            }
            snap.mainLayer[SubChunkSnapshot::blockIndex(1, 3, 1)] = 2;
            snap.mainLayer[SubChunkSnapshot::blockIndex(4, 0, 0)] = kUnknownMaterialId;
        } else if (c == 1) {
            std::swap(snap.materialPalette[1], snap.materialPalette[2]);
            snap.mainLayer[SubChunkSnapshot::blockIndex(0, 2, 0)] = 2;
        }
        fine[c] = ingestTile(lod0KeyForChunk(37, 0, x, z), std::span{&snap, 1}, 5, 1, colors);
        children[c] = &fine[c];
    }
    const auto tile = downsampleTile(key, children, 5, 2);
    const auto spans = tile.columnSpans(column(0, 0));
    check(spans.size() == 4, "endpoint sweep preserves a bridge, an isolated run and water");
    check(spans[0].y0 == 0 && spans[0].y1 == 2 && spans[3].y0 == 8 && spans[3].y1 == 10,
          "base and overhang are separated by open intervals");
    check(spans[1].flags == static_cast<std::uint8_t>(SpanFlags::Water) &&
          tile.materialPalette[spans[1].materialId] == "minecraft:water", "water stays separate");
    check(tile.coverage[column(1, 0)] == ColumnCoverage::KnownAir, "four known-air fine columns");
    check(tile.coverage[column(2, 0)] == ColumnCoverage::Unknown, "one unknown contributor propagates");
    const auto sparse = downsampleTile({37,0,2,-1,0}, {nullptr,&tile,nullptr,nullptr}, 5, 3);
    check(sparse.coverage[column(16,0)] == ColumnCoverage::KnownAir,
        "An isolated silhouette preserved at LOD1 cannot expand into a four-block-wide slab at LOD2");
    const auto otherChild = tile.columnSpans(column(16, 0));
    check(otherChild.size() == 1 && otherChild[0].y0 == 2 &&
          tile.materialPalette[otherChild[0].materialId] == "minecraft:stone", "quadrant and palette remapping");
    const auto far = downsampleTile(key, children, 5, 3, {3});
    const auto simplified = far.columnSpans(0);
    check(simplified.size() == 3 && simplified[2].y0 == 8 && simplified[2].y1 == 10,
          "far budget keeps the top surface and removes the thin isolated run");
    children[3] = nullptr;
    const auto incomplete = downsampleTile(key, children, 5, 4);
    check(incomplete.coverage[column(16, 16)] == ColumnCoverage::Unknown, "missing child quadrant stays unknown");
    auto tallerWindow = airSection(-2, 0);
    fine[1] = ingestTile(fine[1].key, std::span{&tallerWindow, 1}, 5, 2, colors, SectionRange{-1, 0});
    const auto mixedWindows = downsampleTile(key, children, 5, 5);
    check(mixedWindows.sampledSections == SectionRange{-1, 0} &&
          mixedWindows.coverage[column(1, 0)] == ColumnCoverage::Unknown,
          "a smaller sampling window cannot mark the expanded parent column as known air");
}

void testGreedyMeshing() {
    ColorLut colors;
    auto snap = airSection(0, 0);
    for (std::size_t z = 0; z < kSectionSize; ++z) {
        for (std::size_t x = 0; x < kSectionSize; ++x) {
            snap.mainLayer[SubChunkSnapshot::blockIndex(x, 0, z)] = 1;
        }
    }
    const auto tile = ingestTile({37, 0, 0, 0, 0}, std::span{&snap, 1}, 0, 1, colors);
    const auto mesh = buildTileMesh(tile, colors);
    check(mesh.statistics.rawOpaque.top == 256 && mesh.statistics.opaque.top == 1,
          "16x16 horizontal plane merges to one top quad");
    check(mesh.statistics.opaque.total() == 6 && mesh.opaqueVertices.size() == 24 &&
          mesh.opaqueIndices.size() == 36, "flat patch becomes a six-quad cuboid");
    check(std::ranges::all_of(mesh.opaqueIndices, [&](auto i) { return i < mesh.opaqueVertices.size(); }),
          "all generated indices reference existing vertices");
    for (std::size_t i = 0; i < mesh.opaqueIndices.size(); i += 3) {
        const auto& a = mesh.opaqueVertices[mesh.opaqueIndices[i]];
        const auto& b = mesh.opaqueVertices[mesh.opaqueIndices[i + 1]];
        const auto& c = mesh.opaqueVertices[mesh.opaqueIndices[i + 2]];
        const std::array ab{b.x - a.x, b.y - a.y, b.z - a.z};
        const std::array ac{c.x - a.x, c.y - a.y, c.z - a.z};
        const std::array cross{ab[1] * ac[2] - ab[2] * ac[1], ab[2] * ac[0] - ab[0] * ac[2],
                               ab[0] * ac[1] - ab[1] * ac[0]};
        check(cross[0] * a.normal[0] + cross[1] * a.normal[1] + cross[2] * a.normal[2] > 0,
              "triangle winding agrees with face normal");
    }
    colors.replaceOverrides({{"minecraft:stone", {{1.0F, 0.0F, 0.0F}, {1.0F, 0.0F, 0.0F}}}});
    check(buildTileMesh(tile, colors).opaqueVertices.front().rgba[0] == 255, "resource override refreshes mesh color");
}

void testCameraRelative() {
    const auto center = computeTileOriginRelative(0, 0, 0.1234567, -27.75, -0.2345678);
    for (std::int64_t origin : {100000, -100000}) {
        const auto shift = static_cast<double>(origin);
        const auto far = computeTileOriginRelative(origin, origin, shift + 0.1234567, -27.75, shift - 0.2345678);
        for (std::size_t axis = 0; axis < center.size(); ++axis) {
            check(std::abs(far[axis] - center[axis]) < 1.0e-4F, "camera-relative offset is translation invariant");
        }
    }
}

void testSoftwareBakery() {
    using namespace horizon::lod::detail;
    // Each row is a top-left, top-right, bottom-right, bottom-left face in the
    // renderer's texture space. Corner bits encode positive X, Y, Z.
    constexpr unsigned corners[6][4] = {{2, 6, 4, 0}, {7, 3, 1, 5}, {4, 5, 1, 0},
                                        {2, 3, 7, 6}, {3, 2, 0, 1}, {6, 7, 5, 4}};
    constexpr std::array<std::uint8_t, 16> markers{17, 33,  79,  255, 251, 53, 109, 255,
                                                   37, 163, 193, 255, 61,  97, 229, 255};
    std::array<BakePolygon, 6> cube;
    for (unsigned d = 0; d < 6; ++d) {
        auto& face = cube[d];
        face.image = {markers, 2, 2};
        face.normal[d / 2] = (d % 2) ? 1.f : -1.f;
        for (unsigned i = 0; i < 4; ++i) {
            unsigned bits = corners[d][i];
            face.vertices[i] = {{bits & 1 ? 16.f : 0.f, bits & 2 ? 16.f : 0.f, bits & 4 ? 16.f : 0.f},
                                {i == 1 || i == 2 ? 1.f : 0.f, i >= 2 ? 1.f : 0.f}};
        }
    }
    const auto baked = bakeSixFaces(cube);
    for (const auto& f : baked.faces) {
        check(!f.empty && !f.hasHoles && !f.translucent && f.sealsBoundary, "Opaque cube seals all six faces");
        for (unsigned i = 0; i < 4; ++i) {
            const auto p = 4 * ((i & 1 ? 15 : 0) + (i & 2 ? 15 * 16 : 0));
            check(std::equal(markers.begin() + 4 * i, markers.begin() + 4 * i + 4, f.rgba.begin() + p),
                  "Orthographic UVs and unlit corner markers must match all six shader orientations");
        }
    }
    // From +Z: opaque blue core, two half-transparent layers, then an occluded layer.
    std::array<std::uint8_t, 4> red{255, 0, 0, 128}, green{0, 255, 0, 128}, blue{0, 0, 255, 255};
    auto plane = [&](float z, const auto& pixel, BakeMode mode) {
        auto p = cube[5];
        p.mode = mode;
        p.image = {pixel, 1, 1};
        for (auto& v : p.vertices)
            v.position[2] = z;
        return p;
    };
    std::array layers{plane(11, red, BakeMode::Blend), plane(3, red, BakeMode::Blend),
                      plane(5, blue, BakeMode::Opaque), plane(8, green, BakeMode::Blend),
                      plane(17, green, BakeMode::Opaque)};
    auto layered = bakeSixFaces(layers);
    const std::array<std::uint8_t, 4> expected{188, 137, 136, 255};
    const auto& front = layered.faces[5];
    for (int i = 0; i < 256; ++i)
        for (int k = 0; k < 4; ++k)
            check(std::abs(int(front.rgba[i * 4 + k]) - expected[k]) <= 1,
                  "Linear light over, depth clipping and quad diagonal ownership");
    check(layered.faces[4].empty && !front.translucent && !front.sealsBoundary &&
              std::abs(layered.topLinear[0] - 128.f / 255) < 0.0001f && layered.sideLinear == layered.topLinear,
          "Single-sided backface culling and coverage-weighted mean fallback");
    auto below = green;
    below[3] = 127;
    layers[0] = plane(12, below, BakeMode::Cutout);
    layers[1] = plane(11, red, BakeMode::Cutout);
    auto clipped = bakeSixFaces(layers);
    check(clipped.faces[5].cutout && clipped.faces[5].rgba[0] == 255 && clipped.faces[5].rgba[1] == 0,
          "Cutout accepts alpha 128 and rejects 127 before writing depth");
    auto sliver = plane(7, blue, BakeMode::Opaque);
    for (auto& v : sliver.vertices)
        v.position[0] = v.position[0] ? .5f : -1.f;
    sliver.doubleSided = true;
    auto edge = bakeSixFaces(std::span{&sliver, 1});
    check(edge.faces[5].rgba[3] == 128 && edge.faces[5].rgba[7] == 0 && edge.faces[5].rgba[2] == 255 &&
              edge.faces[5].hasHoles && !edge.faces[4].empty,
          "Clip subpixel geometry without rounding; supersample coverage without dark borders");
    for (auto& v : sliver.vertices)
        v.position[0] = 0;
    check(bakeSixFaces(std::span{&sliver, 1}).faces[5].empty, "Zero-area primitives are skipped");
}

void testPackBakeryLods() {
    namespace fs = std::filesystem;
    using Json = nlohmann::json;
    using namespace horizon::lod::v2;
    const auto root =
        fs::temp_directory_path() /
        ("horizon-bakery-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        fs::path p;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(p, ec);
        }
    } cleanup{root};
    const auto rp = root / "resources", bp = root / "behavior";
    fs::create_directories(rp / "textures" / "blocks");
    fs::create_directories(rp / "models");
    fs::create_directories(bp / "blocks");
    auto jsonFile = [](const fs::path& path, const Json& object) { std::ofstream(path) << object; };
    std::ofstream(rp / "textures" / "terrain_texture.json")
        << R"({"texture_data":{"solid":{"textures":"textures/blocks/solid"},"marks":{"textures":"textures/blocks/marks"},"glass":{"textures":"textures/blocks/glass"}}})";
    auto tga = [&](const char* name, std::array<unsigned char, 16> rgba) {
        const std::array<unsigned char, 18> header{0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 32, 40};
        std::ofstream out(rp / "textures" / "blocks" / (std::string(name) + ".tga"), std::ios::binary);
        out.write(reinterpret_cast<const char*>(header.data()), header.size());
        for (int i = 0; i < 4; ++i)
            std::swap(rgba[4 * i], rgba[4 * i + 2]);
        out.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
    };
    tga("solid", {180, 40, 10, 255, 180, 40, 10, 255, 180, 40, 10, 255, 180, 40, 10, 255});
    tga("marks", {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255});
    tga("glass", {20, 180, 200, 96, 20, 180, 200, 96, 20, 180, 200, 96, 20, 180, 200, 96});
    const auto directions = std::array{"west", "east", "down", "up", "north", "south"};
    Json faces = Json::object();
    for (const auto d : directions)
        faces[d] = {{"uv", {0, 0}}, {"uv_size", {16, 16}}};
    const Json cube = {{"origin", {-8, 0, -8}}, {"size", {16, 16, 16}}, {"uv", faces}};
    auto geometry = [](const char* name, Json bones) {
        return Json{{"description", {{"identifier", name}, {"texture_width", 16}, {"texture_height", 16}}},
                    {"bones", bones}};
    };
    auto cubes = Json::array({cube});
    for (unsigned i = 1; i < 20; ++i) {
        auto inner = cube;
        inner["origin"] = {-4, 5, -4};
        inner["size"] = {8, 4, 8};
        for (const auto d : directions)
            inner["uv"][d]["uv"] = {i, 2 * i};
        cubes.push_back(inner);
    }
    auto high = geometry("geo.high", Json::array({{{"name", "root"}, {"cubes", cubes}}}));
    auto simple = geometry("geo.simple", Json::array({{{"name", "root"}, {"cubes", Json::array({cube})}}}));
    Json mat = {{"*", {{"texture", "solid"}}}};
    auto block = [&](const std::string& id, Json components, Json permutations = Json::array()) {
        jsonFile(bp / "blocks" / (id + ".json"), {{"minecraft:block",
                                                   {{"description", {{"identifier", "qa:" + id}}},
                                                    {"components", components},
                                                    {"permutations", permutations}}}});
    };
    auto component = [&](const char* name) {
        return Json{{"minecraft:material_instances", mat}, {"minecraft:geometry", name}};
    };
    block("high", component("geo.high"));
    // A real pack can also have an RP blocks.json declaration for the same BP block.
    jsonFile(rp / "blocks.json", {{"qa:high", {{"textures", "marks"}}}});
    jsonFile(rp / "models" / "pack.json", {{"minecraft:geometry", Json::array({high})}});
    const std::array behaviors{bp};
    ColorLut colors;
    check(colors.loadResourcePack(rp, {}, behaviors) == 1 && colors.atlas() && colors.atlas()->faces.size() == 1 &&
              !colors.model("qa:high"),
          "120-face model bakes to one symmetric slice without allocating source rectangles");
    const auto highStyle = colors.lookup("qa:high");
    check(highStyle.bakedFaces == 63 && highStyle.sealsCell() && highStyle.sideLinear == highStyle.topLinear &&
              highStyle.sideLinear[0] > .44f && highStyle.sideLinear[0] < .47f,
          "Mean albedo and coverage survive high-poly collapse");
    // Force atlas exhaustion through the same allocator contract.
    unsigned directCalls{};
    std::array<std::uint8_t, 4> rgb{180, 40, 10, 255};
    ColorLut::Emissions emissions;
    const auto capped = detail::bakePackBlocks(
                            std::array{rp}, behaviors, [&](const auto&) { return detail::ImageView{rgb, 1, 1}; },
                            [](const auto&) { return 0u; },
                            [&](const auto&) {
                                ++directCalls;
                                return std::vector<std::uint32_t>{};
                            },
                            emissions)
                            .at("qa:high")
                            .style;
    check(!directCalls && capped.faces[0] == 0 && capped.bakedFaces == 63 &&
              capped.topLinear == highStyle.topLinear,
          "Capacity fallback keeps true coverage and linear albedo without requesting direct textures");

    block("implicit", {{"minecraft:material_instances", mat}});
    block("unit", {{"minecraft:unit_cube", Json::object()}, {"minecraft:material_instances", mat}});
    block("cross", component("minecraft:geometry.cross"));
    block("simple", component("geo.simple"));
    auto emit = component("geo.simple");
    emit["minecraft:light_emission"] = 14;
    auto rotation = Json{{"condition", "q.block_state('qa:dir') == 1"},
                         {"components", {{"minecraft:transformation", {{"rotation", {0, 90, 0}}}}}}};
    block("permuted", emit, Json::array({rotation}));
    rotation["components"]["minecraft:light_emission"] = 0;
    block("dynamic", emit, Json::array({rotation}));
    jsonFile(bp/"blocks"/"dynamic_vanilla.json", {{"minecraft:block", {
        {"description", {{"identifier","minecraft:sea_lantern"}}}, {"components",emit},
        {"permutations",Json::array({rotation})}}}});
    auto glass = component("minecraft:unit_cube");
    glass["minecraft:material_instances"]["*"] = {{"texture", "glass"}, {"render_method", "blend"}};
    block("glass", glass);

    // Four vertices facing +Z; an additional triangle on +Y. V starts at the bottom in poly_mesh.
    const Json indices = Json::parse("[[[0,0,0],[1,0,1],[2,0,2],[3,0,3]],[[4,1,0],[5,1,1],[6,1,2]]]");
    Json poly = {
        {"positions", {{-8, 16, 0}, {8, 16, 0}, {8, 0, 0}, {-8, 0, 0}, {-8, 8, -8}, {8, 8, -8}, {8, 8, 8}}},
        {"normals", {{0, 0, 1}, {0, 1, 0}}},
        {"uvs", {{0, 1}, {1, 1}, {1, 0}, {0, 0}}},
        {"normalized_uvs", true},
        {"polys", indices}};
    auto polyGeometry = [&](const char* id, const Json& mesh) {
        return geometry(id, Json::array({{{"name", "root"}, {"poly_mesh", mesh}}}));
    };
    auto geos = Json::array({high, simple, polyGeometry("geo.poly", poly)});
    poly["normalized_uvs"] = false;
    poly["uvs"] = {{0, 16}, {16, 16}, {16, 0}, {0, 0}};
    geos.push_back(polyGeometry("geo.pixels", poly));
    // The compact list form shares position, normal and UV indices.
    poly["positions"].erase(poly["positions"].begin() + 4, poly["positions"].end());
    poly["normals"] = Json::array({{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}});
    poly["polys"] = "quad_list";
    geos.push_back(polyGeometry("geo.quads", poly));
    for (auto field : {"positions", "normals", "uvs"})
        poly[field].erase(3);
    poly["polys"] = "tri_list";
    geos.push_back(polyGeometry("geo.tris", poly));
    for (auto name : {"poly", "pixels", "quads", "tris"}) {
        auto c = component(("geo." + std::string(name)).c_str());
        c["minecraft:material_instances"]["*"]["texture"] = "marks";
        block(name, c);
    }
    const auto panel = [](float width, float z, const char* direction, const char* slot) {
        Json face = {{"uv", {0, 0}}, {"uv_size", {16, 16}}, {"material_instance", slot}};
        return Json{{"origin", {-width / 2, 0, z}}, {"size", {width, 16, 0}}, {"uv", {{direction, face}}}};
    };
    geos.push_back(geometry(
        "geo.display",
        Json::array({{{"name", "mount"}, {"rotation", {0, 30, 0}}},
                     {{"name", "display"},
                      {"parent", "mount"},
                      {"rotation", {0, 60, 0}},
                      {"cubes", Json::array({panel(8, -2, "south", "*"), panel(16, 2, "south", "window")})}}})));
    auto display = component("geo.display");
    display["minecraft:material_instances"]["window"] = {{"texture", "glass"}, {"render_method", "blend"}};
    block("display", display);
    jsonFile(rp / "models" / "pack.json", {{"minecraft:geometry", geos}});
    colors.loadResourcePack(rp, {}, behaviors);
    for (auto id : {"qa:implicit", "qa:unit", "qa:permuted", "qa:dynamic"})
        check(colors.lookup(id).faces == colors.lookup("qa:high").faces && !colors.model(id),
              "Default-state cube must bake");
    check(colors.emission("qa:permuted") == 14 && colors.emission("qa:dynamic") == 0 && colors.emission("minecraft:sea_lantern")==0,
          "Only state-independent emission is static");
    const auto cross = colors.lookup("qa:cross"), translucent = colors.lookup("qa:glass");
    check(cross.bakedFaces == 51 && (cross.faces[0] & kFaceCutout) && !cross.sealsCell() &&
              !colors.blocksLight("qa:cross"),
          "Cross has exactly four cutout projections and cannot occlude neighbors");
    check(translucent.surface == SpanFlags::Translucent && (translucent.faces[0] & kFaceGlass) && !(translucent.faces[0] & kFaceCutout) &&
              !translucent.sealsCell(),
          "Blend-only models keep the glass pass");
    const auto meshStyle = colors.lookup("qa:poly");
    check(!colors.model("qa:poly") && meshStyle.bakedFaces == 40 &&
              meshStyle.faces == colors.lookup("qa:pixels").faces && meshStyle.faces[3] & kFaceCutout,
          "Indexed triangles and quads, pixel and normalized UVs");
    const auto& slice = colors.atlas()->faces.at((meshStyle.faces[5] & 65535u) - 1);
    check(slice[0] == 0xff0000ff && slice[15] == 0xff00ff00 && slice[240] == 0xffff0000 && slice[255] == 0xff00ffff,
          "poly_mesh source V points up and baked +Z V points down");

    check(colors.lookup("qa:quads").faces[5] == meshStyle.faces[5] && colors.lookup("qa:tris").bakedFaces == 32 &&
              (colors.lookup("qa:tris").faces[5] & kFaceCutout),
          "Unindexed triangle and quad lists retain coverage and source UVs");
    const auto displayStyle = colors.lookup("qa:display");
    check(colors.model("qa:display") && displayStyle.bakedFaces == 3 && !colors.blocksLight("qa:display"),
          "Parent and child rotations transform the window and core to the X faces");
    const auto& displayFace = colors.atlas()->faces.at((displayStyle.faces[1] & 65535u) - 1);
    const auto edgePixel = displayFace[0], corePixel = displayFace[8 * 16 + 8];
    check((corePixel >> 24) == 255 && (edgePixel >> 24) == 96 && (corePixel & 255u) > 140 &&
              (corePixel & 255u) < 149 && ((corePixel >> 8) & 255u) > 110,
          "Two rotated bones preserve source glass over an opaque core in linear light");

    OwnedVoxelNode node;
    node.voxels.resize(kNodeVoxelCount);
    node.materialPalette = {"minecraft:air", "qa:simple", "qa:cross", "minecraft:stone"};
    node.voxels[voxelIndex(4, 4, 4)].materialId = node.voxels[voxelIndex(5, 4, 4)].materialId = 1;
    QuadStyleTable styles;
    const auto near = buildNodeQuadMesh(node.view(), colors, styles);
    node.key.lod = 1;
    const auto far = buildNodeQuadMesh(node.view(), colors, styles);
    check(colors.model("qa:simple") && near.channels[unsigned(MaterialChannel::Opaque)].size() == 12 &&
              far.channels[unsigned(MaterialChannel::Opaque)].size() == 6,
          "Direct LOD 0; greedy exterior for two touching LOD 1 proxies");
    const auto coarseStyle =
        styles.entries()[unpackQuad(far.channels[unsigned(MaterialChannel::Opaque)].front()).styleId];
    check((coarseStyle.channelAndFlags >> 8) & kStyleFlagBakedModel, "Baked UVs tile once per coarse cell");
    node.voxels[voxelIndex(4, 4, 4)].materialId = 2;
    node.voxels[voxelIndex(5, 4, 4)].materialId = 0;
    node.voxels[voxelIndex(4, 3, 4)].materialId = 3;
    const auto touching = buildNodeQuadMesh(node.view(), colors, styles);
    check(touching.channels[unsigned(MaterialChannel::Opaque)].size() == 6 &&
              touching.channels[unsigned(MaterialChannel::Cutout)].size() == 4,
          "Opaque neighbor retains its contact face; empty top and bottom never emit fallback quads");
}

void testPackBlockModels() {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("horizon-pack-model-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto rp=root/"vanilla", bp=root/"behaviors";
    const auto unicodePack = root/u8"资源🌲";
    fs::create_directories(unicodePack/"textures");
    std::ofstream(unicodePack/"textures"/"terrain_texture.json") << R"({"texture_data":{"test":{"textures":[]}}})";
    fs::create_directories(rp/"textures"/"blocks");
    fs::create_directories(rp/"models"/"blocks");
    fs::create_directories(rp/"models"/"entity");
    fs::create_directories(bp/"blocks");
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir,ec); }
    } cleanup{root};
    std::ofstream(rp/"textures"/"terrain_texture.json") << R"({"texture_data":{"test":{"textures":"textures/blocks/信号🌲"}}})";
    // Two top-origin TGA texels. The first atlas half must remain red through the last mip.
    const std::array<unsigned char,26> image{0,0,2,0,0,0,0,0,0,0,0,0,2,0,1,0,32,40,0,0,255,255,255,0,0,64};
    std::ofstream(rp/"textures"/"blocks"/u8"信号🌲.tga",std::ios::binary).write(reinterpret_cast<const char*>(image.data()),image.size());
    std::ofstream(rp/"models"/"blocks"/"signal.geo.json") << R"({
        "minecraft:geometry":[{"description":{"identifier":"geometry.signal","texture_width":16,"texture_height":16},
          "bones":[{"name":"root","pivot":[0,0,0],"rotation":[0,90,0]},
                   {"name":"sign","parent":"root","cubes":[{"origin":[0,0,0],"size":[4,8,2],"uv":{
                     "up":{"uv":[0,0],"uv_size":[8,16],"material_instance":"alias","uv_rotation":90},
                     "east":{"uv":[8,0],"uv_size":[8,16],"material_instance":"glass"}}}]},
                   {"name":"hidden","cubes":[{"origin":[0,0,0],"size":[16,16,16],"uv":[0,0]}]}]}]})";
    std::ofstream(bp/"blocks"/"signal.json") << R"({"minecraft:block":{"description":{"identifier":"qa:signal"},
        "components":{"minecraft:light_emission":13,"minecraft:geometry":{"identifier":"geometry.signal","bone_visibility":{"hidden":false}},
          "minecraft:transformation":{"translation":[0.25,0,0],"scale":[2,1,1]},
          "minecraft:material_instances":{"*":{"texture":"test","render_method":"alpha_test"},
           "alias":"*","glass":{"texture":"test","render_method":"blend"}}}}})";
    std::ofstream(rp/"models"/"entity"/"unrelated.geo.json") << R"({
        "minecraft:geometry":[{"description":{"identifier":"geometry.entity_only","texture_width":16,"texture_height":16},
          "bones":[{"name":"root","cubes":[{"origin":[-8,0,-8],"size":[16,16,16],"uv":[0,0]}]}]}]})";
    std::ofstream(bp/"blocks"/"entity_only.json") << R"({"minecraft:block":{"description":{"identifier":"qa:entity_only"},
        "components":{"minecraft:geometry":"geometry.entity_only",
          "minecraft:material_instances":{"*":{"texture":"test"}}}}})";
    std::ofstream(bp/"blocks"/"invalid.json") << R"({"minecraft:block":{"description":{"identifier":"qa:invalid"},
        "components":{"minecraft:geometry":"geometry.signal","minecraft:material_instances":{"*":"cycle","cycle":"*"}}}})";
    std::ofstream(bp/"blocks"/"raised.json") << R"({"minecraft:block":{"description":{"identifier":"qa:raised"},
        "components":{"minecraft:geometry":"minecraft:geometry.full_block","minecraft:material_instances":{"*":{"texture":"test"}},
        "minecraft:transformation":{"scale":[1,0.5,1],"scale_pivot":[0,-0.5,0],"translation":[0,0.25,0]}}}})";
    ColorLut colors;
    const std::array packs{bp};
    const std::array layers{unicodePack};
    check(colors.loadResourcePack(rp,layers,packs)==2 && !colors.model("qa:invalid") && !colors.model("qa:entity_only"),
          "Model baking keeps usable block geometry and skips the entity subtree and material cycles");
    const auto* raised=colors.model("qa:raised");
    check(raised && raised->size()==6 && std::ranges::all_of(*raised,[](const auto& face) {
        return std::ranges::all_of(face.corners,[](auto corner){return corner[1]==4 || corner[1]==12;});
    }),"The built-in full block must respect the behavior pack's scale pivot and translation");
    const auto* model=colors.model("qa:signal");
    check(colors.emission("qa:signal")==13 && colors.emission("minecraft:sea_lantern")==15 &&
          colors.emission("minecraft:redstone_lamp")==0 && colors.emission("minecraft:stone")==0,
          "Only emitting vanilla and pack blocks should light up at night");
    check(model && model->size()==2 && colors.atlas(),"Visible bones and explicitly assigned model faces");
    v2::QuadStyleTable customStyles;
    const auto signalStyle = customStyles.intern("qa:signal", "minecraft:plains", 0, colors);
    check(customStyles.entries()[signalStyle].shaderpackMaterialId() == 36, "Unlisted emissive uses the generic Photon mask");
    const auto& side=model->front();
    const auto& top=model->back();
    check((top.texture & kFaceCutout) && (side.texture & kFaceGlass) && top.doubleSided && side.doubleSided,"Separate cutout and blend materials");
    check(top.normal[1]==127 && side.normal[2]==-127,"Normals follow the parent pivot and the block transform");
    check(std::ranges::all_of(top.corners,[](auto p){return p[1]==8 && p[0]>=12 && p[0]<=16 && p[2]>=4 && p[2]<=8;}),
          "Rotated bone, translated and nonuniformly scaled in block space");
    const auto& atlas=*colors.atlas();
    auto texel=[&](auto face){return atlas.faces.at((face.texture&65535)-1).back();};
    check(texel(top)==0xff0000ffu && texel(side)==0x40ff0000u,"Cropped mip colors and linear alpha must not bleed between model UV rectangles");
    auto snap=airSection(0,0,-1);
    snap.materialPalette.push_back("qa:signal");
    snap.mainLayer[SubChunkSnapshot::blockIndex(2,15,3)]=3;
    const auto tile=ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    auto legacy = tile;
    for (auto& span : legacy.spans) span.shape = 0;
    check(legacy.hasSurfaceDetail(&colors) && !legacy.hasSurfaceDetail(),
          "A legacy full-shape add-on model needs its active resource pack for detail indexing");
    const auto mesh=buildTileMesh(tile,colors);
    check(mesh.opaqueVertices.size()==4 && mesh.waterVertices.size()==4 && mesh.opaqueIndices.size()==12 && mesh.waterIndices.size()==12,
          "One cutout and one blended quad with explicit back faces");
    check(std::ranges::all_of(mesh.opaqueVertices,[](auto v){return v.y==-1 && (v.faceTexture&kFaceModelUv);}),
          "Model vertices keep negative section coordinates and local UVs");

    using namespace horizon::lod::v2;
    OwnedVoxelNode page;
    page.materialPalette.push_back("qa:signal");
    page.voxels.resize(kNodeVoxelCount);
    page.voxels[voxelIndex(2,4,3)].materialId = 1; // Existing cache, no shape byte.
    QuadStyleTable styles;
    const auto pageMesh = buildNodeQuadMesh(page.view(),colors,styles);
    for (const auto& style : styles.entries().subspan(1))
        check(style.shaderpackMaterialId() == 36, "Authored model faces retain their intrinsic emission class");
    for (const auto& face : *model) {
        const bool blend = (face.texture & kFaceGlass) != 0;
        const auto& quads = pageMesh.channels[unsigned(blend ? MaterialChannel::Translucent : MaterialChannel::Cutout)];
        check(quads.size() == (blend ? 2u : 1u), "Authored geometry must keep each face's own render pass and sidedness");
        const auto& style = styles.entries()[unpackQuad(quads.front()).styleId];
        check(((style.channelAndFlags >> 8) & kStyleFlagEmissive) && ((style.channelAndFlags >> 20) & 15u)==13,
              "Each material pass must carry the model's declared emission level");
        check(style.faceTextures[5] == face.texture, "Each face must sample its own cropped texture");
        const auto vertices = expandQuadVerticesCpu(quads.front(),style,1);
        for (const auto& corner : face.corners) {
            const std::array<float,3> expected{2+corner[0]/16.f,4+corner[1]/16.f,3+corner[2]/16.f};
            check(std::ranges::any_of(vertices,[&](const auto& v){ return v.localPos == expected; }),
                  "Streamed geometry must retain the transformed model corners");
        }
    }
    check(pageMesh.channels[unsigned(MaterialChannel::Opaque)].empty(),"No solid proxy may cover a mixed-material model");

    // No engine light samples on either page. The source is in the adjacent page,
    // and its light must reach only the exposed side of an opaque partition.
    OwnedVoxelNode room, lamps;
    room.materialPalette.push_back("minecraft:stone");
    lamps.materialPalette.push_back("qa:signal");
    room.voxels.resize(kNodeVoxelCount);
    lamps.voxels.resize(kNodeVoxelCount);
    lamps.voxels[voxelIndex(0,16,16)].materialId = 1;
    for (int y=0; y<32; ++y) for (int z=0; z<32; ++z)
        room.voxels[voxelIndex(29,y,z)].materialId = 1;
    auto lampView = lamps.view();
    auto roomView = room.view();
    roomView.neighborState[1] = BoundaryState::Occupied;
    roomView.neighbors[1] = &lampView;
    const auto litRoom = buildNodeQuadMesh(roomView,colors,styles);
    int toward{}, away{};
    for (auto quad : litRoom.channels[unsigned(MaterialChannel::Opaque)]) {
        const auto q = unpackQuad(quad);
        if (q.face == FaceDir::PosX) toward = std::max(toward,int(q.blockLight));
        if (q.face == FaceDir::NegX) away = std::max(away,int(q.blockLight));
    }
    check(toward==11 && away==0, "Saved emitters must light across page boundaries and respect opaque walls");

    // A plant can reuse the same cutout pixels as a leaf without changing at distance.
    std::ofstream(rp/"blocks.json") << R"({"oak_leaves":{"textures":"leaf"},"fern":{"textures":"plain"},
        "waterlily":{"textures":"waterlily"},"ladder":{"textures":"plain"},
        "campfire":{"textures":{"down":"log","side":"plain","up":"plain"}},
        "chest":{"textures":{"side":"log","south":"plain"}},"trapped_chest":{"textures":{"side":"log","south":"log"}}})";
    std::ofstream(rp/"textures"/"terrain_texture.json") << R"({"texture_data":{
        "leaf":{"textures":["textures/blocks/cut","textures/blocks/dense"]},
        "plain":{"textures":"textures/blocks/cut"},"log":{"textures":"textures/blocks/dense"},
        "waterlily":{"textures":[{"path":"textures/blocks/cut","tint_color":"#00ff00"}]}}})";
    auto cut = image;
    cut[25] = 0;
    auto dense = image;
    dense[25] = 255;
    const auto writeImage = [](const fs::path& path, const auto& data) {
        std::ofstream(path,std::ios::binary).write(reinterpret_cast<const char*>(data.data()),data.size());
    };
    writeImage(rp/"textures"/"blocks"/"cut.tga",cut);
    writeImage(rp/"textures"/"blocks"/"dense.tga",dense);
    colors.loadResourcePack(rp);
    const auto lily = colors.tinted("minecraft:waterlily","minecraft:plains");
    check((lily.faces[3] & (kFaceCutout | kFaceTint)) == (kFaceCutout | kFaceTint) &&
          lily.textureTint == std::array{0.0F,1.0F,0.0F}, "Preserve lily pad alpha and resource-pack tint");
    check(colors.lookup("minecraft:ladder").faces[0] & kFaceCutout,"Ladder uses the cutout texture");
    const auto chest = colors.lookup("minecraft:chest"), trapped = colors.lookup("minecraft:trapped_chest");
    check(chest.faces[0] && chest.faces[0] == trapped.faces[0] && chest.faces[5] != trapped.faces[5],
          "Chest types keep their own front and shared side texture");
    QuadStyleTable fireStyles;
    const auto litId = fireStyles.intern("minecraft:campfire","minecraft:plains",kCampfireShape,colors);
    const auto darkId = fireStyles.intern("minecraft:campfire","minecraft:plains",kExtinguishedCampfireShape,colors);
    const auto& lit = fireStyles.entries()[litId];
    const auto& dark = fireStyles.entries()[darkId];
    check(lit.faceTextures[3] != lit.faceTextures[2] && lit.faceTextures[2] &&
          std::ranges::all_of(dark.faceTextures,[&](auto f){return f == lit.faceTextures[2];}) &&
          (dark.channelAndFlags & 255u) == unsigned(MaterialChannel::Opaque) &&
          !(dark.channelAndFlags & (kStyleFlagEmissive << 8)),
          "Extinguished campfire uses unlit log faces and no longer uses the flame's cutout channel");
    const auto leaf = colors.lookup("minecraft:oak_leaves").faces[0] & 65535u;
    const auto fern = colors.lookup("minecraft:fern").faces[0] & 65535u;
    const auto& canopy = *colors.atlas();
    const auto pairedFace = canopy.distantLeaves.at(leaf);
    check(canopy.faces.at(leaf-1).back() == 0x80800080U && canopy.faces.at(fern-1).back() == 0x800000ffU,
          "Leaf mips filter authored RGB and coverage independently even when a fern shares the sprite");
    check(!canopy.distantLeaves.contains(fern) && (canopy.faces.at(leaf-1)[15] >> 24) == 0 &&
          canopy.faces.at(pairedFace-1)[15] == 0xffff0000,
          "Only the leaf pairs its near cutout with the pack's opaque blue texel");
    fs::create_directories(unicodePack/"textures"/"blocks");
    writeImage(unicodePack/"textures"/"blocks"/"cut.tga",cut);
    colors.loadResourcePack(rp,layers,{},false);
    const auto solid = colors.lookup("minecraft:oak_leaves").faces[0];
    const auto& fallback = colors.atlas()->faces.at((solid & 65535u)-1);
    check(!(solid & kFaceCutout) && colors.atlas()->distantLeaves.empty() &&
          std::ranges::all_of(fallback,[](auto pixel){return (pixel >> 24) == 255;}) &&
          fallback[15] != 0xffff0000, "A cutout-only overlay supplies its own dense foliage at every mip");
}

void testPartialBlocks() {
    ColorLut colors;
    auto snap = airSection(0, 0, -1);
    snap.materialPalette.insert(snap.materialPalette.end(), {"minecraft:oak_slab","minecraft:oak_slab","minecraft:snow_layer"});
    snap.materialShapes = {0,0,0,verticalShape("minecraft:oak_slab",false,0),
        verticalShape("minecraft:oak_slab",true,0),verticalShape("minecraft:snow_layer",false,2)};
    for (int x = 0; x < 3; ++x) snap.mainLayer[SubChunkSnapshot::blockIndex(x,15,0)] = std::uint16_t(x + 3);
    const auto tile = ingestTile({2,0,0,0,0}, std::span{&snap,1}, 1,1,colors);
    const auto mesh = buildTileMesh(tile,colors);
    const auto hasPlane = [&](int x, int eighths, int direction) {
        return std::ranges::any_of(mesh.opaqueVertices, [&](const auto& v) {
            return v.x == x && v.y * 8 + ((v.packedLight >> 9) & 7) == eighths && v.normal[1] == direction;
        });
    };
    check(hasPlane(0,-4,127) && hasPlane(2,-4,-127) && hasPlane(3,-5,127),
        "Lower slab, upper slab and three-layer snow retain fractional planes below zero");
    check(tile.columnSpans(0).front().materialId == tile.columnSpans(1).front().materialId &&
        tile.columnSpans(0).front().shape != tile.columnSpans(1).front().shape,
        "Different slab states can share a material without sharing a model");
    auto west = airSection(-1,0,-1);
    west.mainLayer[SubChunkSnapshot::blockIndex(15,15,0)] = 1;
    const auto neighborKey = horizontalNeighbor(tile.key,0);
    const auto neighbor = ingestTile(neighborKey.value(),std::span{&west,1},1,1,colors);
    const auto joined = buildTileMesh(tile,colors,{&neighbor,nullptr,nullptr,nullptr});
    check(std::ranges::none_of(joined.opaqueVertices, [](const auto& v) { return v.x == 0 && v.normal[0] == -127; }),
        "The mesher emitted a buried wall against the adjacent tile");
    const auto other = buildTileMesh(neighbor,colors,{nullptr,&tile,nullptr,nullptr});
    const auto transition = buildTileMesh(neighbor,colors,{nullptr,&tile},true,1u << 1);
    check(std::ranges::any_of(transition.opaqueVertices, [](const auto& v) {
        return v.x == 32 && v.normal[0] == 127 && v.y * 8 + ((v.packedLight >> 9) & 7) < -4;
    }), "The mixed-LOD boundary must close the actual span below its cached same-level neighbor");
    const auto streaming = buildTileMesh(neighbor,colors,{},true);
    check(std::ranges::none_of(streaming.opaqueVertices, [](const auto& v) { return v.x == 32 && v.normal[0] == 127; }),
        "Missing streamed terrain is unknown, not a bedrock-to-surface cliff");
    for (const auto& v : other.opaqueVertices) {
        if (v.x == 32 && v.normal[0] == 127)
            check(v.y * 8 + ((v.packedLight >> 9) & 7) >= -4, "Only the part above the adjacent slab is exposed");
    }
}

void testStairsAndFences() {
    ColorLut colors;
    const auto position = [](const LodVertex& v) {
        return std::array{v.x*16 + int((v.faceTexture >> 20) & 15),
            v.y*16 + 2*((v.packedLight >> 9) & 7) + ((v.packedLight >> 12) & 1),
            v.z*16 + int((v.faceTexture >> 24) & 15)};
    };
    {
        auto gate = airSection(0,0);
        gate.materialPalette.push_back("minecraft:spruce_fence_gate");
        gate.materialShapes.resize(gate.materialPalette.size());
        gate.mainLayer[SubChunkSnapshot::blockIndex(4,3,5)] = 3;
        gate.extraLayer.emplace().fill(kAirMaterialId);
        (*gate.extraLayer)[SubChunkSnapshot::blockIndex(4,3,5)] = 2;
        for (const bool open : {false,true}) {
            gate.materialShapes[3] = gateShape("north",0,open,false);
            const auto tile = ingestTile({2,0,0,0,0},std::span{&gate,1},1,1,colors);
            const auto mesh = buildTileMesh(tile,colors);
            check(tile.hasSurfaceDetail() && !mesh.waterVertices.empty(),"Water must survive inside a fence gate");
            check(!mesh.opaqueVertices.empty() && std::ranges::all_of(mesh.opaqueVertices,[&](const auto& v) {
                const auto p = position(v);
                return open ? (p[0]<=66 || p[0]>=78) : (p[2]>=87 && p[2]<=89);
            }),"The open gate must fold to its posts and the closed gate must stay two texels thick");
        }
    }
    {
        auto plants = airSection(0,0);
        plants.materialPalette.insert(plants.materialPalette.end(), {"minecraft:chorus_plant","minecraft:chorus_flower","minecraft:reeds"});
        plants.materialShapes = {0,0,0,0x4a,kDeadChorusFlower,kReedsShape}; // east and up
        for (unsigned i=0; i<3; ++i) plants.mainLayer[SubChunkSnapshot::blockIndex(2+i*3,2,2)] = static_cast<std::uint16_t>(3+i);
        auto stem = colors.lookup("minecraft:chorus_plant"), flower = colors.lookup("minecraft:chorus_flower"), reed = colors.lookup("minecraft:reeds");
        stem.faces.fill(11); flower.faces.fill(12); flower.faces[1]=13; reed.faces.fill(14 | kFaceCutout);
        colors.replaceOverrides({{"minecraft:chorus_plant",stem},{"minecraft:chorus_flower",flower},{"minecraft:reeds",reed}});
        const auto mesh = buildTileMesh(ingestTile({2,0,0,0,0}, std::span{&plants,1},1,1,colors),colors);
        bool east=false,up=false;
        unsigned flowers{},reeds{};
        for (const auto& vertex : mesh.opaqueVertices) {
            const auto pos=position(vertex);
            switch (vertex.faceTexture & 65535u) {
                case 11: east |= pos[0]==48; up |= pos[1]==48;
                    check(pos[0]>=35 && pos[1]>=35 && pos[2]>=35 && pos[2]<=45, "An unconnected chorus arm protrudes");
                    break;
                case 12: throw std::runtime_error("Dead flower received the living flower texture");
                case 13: ++flowers; break;
                case 14: check((vertex.faceTexture & kFaceCutout) && vertex.normal[0] && vertex.normal[2], "Reed is a solid wall"); ++reeds; break;
            }
        }
        check(east && up && flowers==24 && reeds==16 && mesh.waterVertices.empty(), "Missing connected stem, flower or crossed reeds");
    }
    {
        auto sample=airSection(0,0);
        sample.materialPalette.insert(sample.materialPalette.end(),{"minecraft:oak_fence","minecraft:stone","minecraft:wheat"});
        sample.materialShapes={0,0,0,connectedFenceShape(0),0,wheatShape(7)};
        sample.mainLayer[SubChunkSnapshot::blockIndex(4,4,4)]=3;
        sample.mainLayer[SubChunkSnapshot::blockIndex(5,4,4)]=4;
        sample.mainLayer[SubChunkSnapshot::blockIndex(7,4,4)]=5;
        const auto tile=ingestTile({2,0,0,0,0},std::span{&sample,1},1,1,colors);
        check(tile.columnSpans(4*kTileCols+4).front().shape==connectedFenceShape(0) &&
              tile.columnSpans(4*kTileCols+7).front().shape==wheatShape(7),"Stored fence and wheat state was lost");
        const auto mesh=buildTileMesh(tile,colors);
        check(std::ranges::none_of(mesh.opaqueVertices,[&](const auto& v){
            const auto p=position(v);
            return p[0]==80 && (p[1]==70 || p[1]==73 || p[1]==76 || p[1]==79) && (p[2]==71 || p[2]==73);
        }),"A neighboring block overrode the fence's explicit disconnected state");
    }
    const auto tread = [&](int direction, bool flipped, int turnOffset) {
        auto snap = airSection(0,0,-1);
        snap.materialPalette.insert(snap.materialPalette.end(), {"minecraft:oak_stairs","minecraft:birch_stairs"});
        snap.materialShapes = {0,0,0,verticalShape("minecraft:oak_stairs",flipped,0,direction),
            verticalShape("minecraft:birch_stairs",flipped,0,2)};
        snap.mainLayer[SubChunkSnapshot::blockIndex(4,15,4)] = 3;
        if (turnOffset) snap.mainLayer[SubChunkSnapshot::blockIndex(4 + turnOffset,15,4)] = 4;
        const auto tile = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
        const auto mesh = buildTileMesh(tile,colors);
        unsigned mask{};
        for (std::size_t i = 0; i < mesh.opaqueVertices.size(); i += 4) {
            const auto& v = mesh.opaqueVertices[i];
            const auto p = position(v);
            if (v.normal[1] != (flipped ? -127 : 127) || p[1] != (flipped ? -16 : 0) ||
                p[0] < 64 || p[0] >= 80 || p[2] < 64 || p[2] >= 80) continue;
            mask |= 1u << ((p[0] - 64)/8 + 2*((p[2] - 64)/8));
        }
        return mask;
    };
    constexpr std::array<unsigned,4> directions{10,5,12,3};
    for (const bool flipped : {false,true}) {
        for (int d = 0; d < 4; ++d) check(tread(d,flipped,0) == directions[d],"Rotated stair tread");
        check(tread(0,flipped,1) == 8 && tread(0,flipped,-1) == 14,"Outer and inner stair corners");
    }
    auto snap = airSection(0,0,-1);
    snap.materialPalette.push_back("minecraft:oak_fence");
    snap.mainLayer[SubChunkSnapshot::blockIndex(0,15,0)] = 3;
    auto tile = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    auto fence = buildTileMesh(tile,colors);
    check(fence.opaqueVertices.size() == 24 && std::ranges::all_of(fence.opaqueVertices,[&](const auto& v) {
        const auto p = position(v); return (p[0] == 6 || p[0] == 10) && (p[2] == 6 || p[2] == 10);
    }),"Isolated fence has the Java four-pixel post");
    snap.mainLayer[SubChunkSnapshot::blockIndex(1,15,0)] = 3;
    tile = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    fence = buildTileMesh(tile,colors);
    for (int height : {-10,-7,-4,-1})
        check(std::ranges::any_of(fence.opaqueVertices,[&](const auto& v) {
            const auto p = position(v); return p[0] == 16 && p[1] == height && (p[2] == 7 || p[2] == 9);
        }),"Connected fence rails have the correct sixteenth-block width and heights");
    const auto coarse = downsampleTile({2,0,1,0,0},{&tile,nullptr,nullptr,nullptr},1,1);
    check(coarse.spans.empty(),"Thin fence rails became solid blocks at a coarser level");
    check(tile.hasSurfaceDetail() && std::ranges::find(coarse.materialPalette,"minecraft:oak_fence") == coarse.materialPalette.end(),
          "Refinement follows visible source geometry, not unused coarse palette entries");
    {
        auto underRoof = airSection(0,0);
        underRoof.materialPalette.push_back("minecraft:oak_fence");
        underRoof.mainLayer[SubChunkSnapshot::blockIndex(4,2,4)] = 3;
        underRoof.mainLayer[SubChunkSnapshot::blockIndex(4,4,4)] = 1;
        auto fixture = [&] { return ingestTile({2,0,0,0,0},std::span{&underRoof,1},1,1,colors); };
        check(fixture().hasSurfaceDetail(),"A skylit railing under an eave needs detail");
        underRoof.skyLight.fill(0);
        check(!fixture().hasSurfaceDetail(),"A buried railing must not refine the terrain above it");
        underRoof.materialPalette.back() = "example:basalt";
        underRoof.mainLayer[SubChunkSnapshot::blockIndex(4,4,4)] = 0;
        check(!fixture().hasSurfaceDetail(),"An ordinary add-on terrain block must not force LOD0");
        underRoof.materialShapes.resize(4);
        underRoof.materialShapes.back() = kAddonModelShape;
        check(fixture().hasSurfaceDetail(),"An exposed add-on model must retain its detail marker");
    }
    snap = airSection(0,0);
    snap.materialPalette.push_back("minecraft:bamboo");
    snap.materialShapes = {0,0,0,bambooShape(true,"no_leaves")};
    snap.mainLayer[SubChunkSnapshot::blockIndex(4,2,4)] = 3;
    tile = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    auto bamboo = buildTileMesh(tile,colors);
    check(bamboo.opaqueVertices.size() == 24 && bamboo.waterVertices.empty(), "Bamboo stalk must be opaque");
    const auto [minX,maxX] = std::ranges::minmax(bamboo.opaqueVertices,{},[&](auto v){return position(v)[0];});
    check(position(maxX)[0]-position(minX)[0] == 4, "A thick stalk occupies four sixteenths of a block");
    for (int y=2;y<9;++y) snap.mainLayer[SubChunkSnapshot::blockIndex(5,y,4)] = 3;
    tile = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    for (std::uint8_t level=1;level<=4;++level) {
        TileMesh distant;
        distant.lod = level;
        appendDistantBamboo(distant,tile,colors);
        check(distant.opaqueVertices.size() == 24 && distant.waterVertices.empty(),
            "Two stems in one coarse cell must retain one real stalk");
        const auto [lo,hi] = std::ranges::minmax(distant.opaqueVertices,{},[&](auto v){return position(v)[0];});
        check(lo.x == 5 && position(hi)[0]-position(lo)[0] == 4 && lo.normal[3] == -64 &&
              std::ranges::max(distant.opaqueVertices,{},&LodVertex::y).y == 9,
              "Coarse bamboo must keep the taller stalk at its block position and width");
    }
    snap = airSection(0,0);
    snap.materialPalette.insert(snap.materialPalette.end(), {"minecraft:gold_block","minecraft:beacon","minecraft:pink_stained_glass_pane"});
    for (int x=6;x<=8;++x) for (int z=6;z<=8;++z) snap.mainLayer[SubChunkSnapshot::blockIndex(x,0,z)]=3;
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,1,7)]=4;
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,2,7)]=5;
    auto beamHeight = [&] {
        const auto t = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
        auto m = buildTileMesh(t,colors);
        return m.waterVertices.empty() ? INT_MIN : int(std::ranges::max_element(m.waterVertices,{},&LodVertex::y)->y);
    };
    check(beamHeight() == 320, "A mineral pyramid and dyed glass pane must produce a continuous beam");
    snap.sectionY=19;
    std::swap(snap.mainLayer[SubChunkSnapshot::blockIndex(7,1,7)],snap.mainLayer[SubChunkSnapshot::blockIndex(7,15,7)]);
    for (int x=6; x<=8; ++x) for(int z=6;z<=8;++z)
        std::swap(snap.mainLayer[SubChunkSnapshot::blockIndex(x,0,z)],snap.mainLayer[SubChunkSnapshot::blockIndex(x,14,z)]);
    check(beamHeight() >= 575,"A beacon at Y=319 must emit a beam above the dimension ceiling");
    snap.sectionY=0;
    std::swap(snap.mainLayer[SubChunkSnapshot::blockIndex(7,1,7)],snap.mainLayer[SubChunkSnapshot::blockIndex(7,15,7)]);
    for (int x=6; x<=8; ++x) for(int z=6;z<=8;++z)
        std::swap(snap.mainLayer[SubChunkSnapshot::blockIndex(x,0,z)],snap.mainLayer[SubChunkSnapshot::blockIndex(x,14,z)]);
    snap.materialPalette.push_back("minecraft:oak_log");
    snap.materialShapes.resize(snap.materialPalette.size());
    snap.materialShapes.back()=pillarShape("z");
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,5,7)]=static_cast<std::uint16_t>(snap.materialPalette.size()-1);
    check(beamHeight()<10,"A horizontal log must block a beacon");
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,5,7)]=1;
    check(beamHeight() < 10, "An opaque block above the beacon stops the beam");
    snap.mainLayer[SubChunkSnapshot::blockIndex(7,5,7)]=0;
    snap.mainLayer[SubChunkSnapshot::blockIndex(6,0,6)]=0;
    check(beamHeight() < 10, "An incomplete beacon pyramid must not emit a beam");
    auto neighborLamp = airSection(-1,0);
    neighborLamp.materialPalette.push_back("minecraft:sea_lantern");
    neighborLamp.mainLayer[SubChunkSnapshot::blockIndex(15,2,3)] = 3;
    const auto westLamp = ingestTile({2,0,0,-1,0},std::span{&neighborLamp,1},1,1,colors);
    snap = airSection(0,0);
    snap.mainLayer[SubChunkSnapshot::blockIndex(0,2,3)] = 1;
    tile = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    const auto lit = buildTileMesh(tile,colors,{&westLamp});
    check(std::ranges::any_of(lit.opaqueVertices,[](const auto& v){return ((v.packedLight>>4)&15)==14;}),
        "A lamp across the tile edge must light the adjacent surface");
    neighborLamp.materialPalette.back() = "minecraft:lava";
    const auto westLava = ingestTile({2,0,0,-1,0},std::span{&neighborLamp,1},1,1,colors);
    const auto lavaLit = buildTileMesh(tile,colors,{&westLava});
    check(std::ranges::any_of(lavaLit.opaqueVertices,[](const auto& v){return ((v.packedLight>>4)&15)==14;}),
        "Lava across the tile edge must light the adjacent surface");
    snap = airSection(0,0);
    snap.materialPalette.push_back("minecraft:spruce_trapdoor");
    snap.materialPalette.push_back("minecraft:portal");
    snap.materialShapes = {0,0,0,trapdoorShape(true,false,3),0x93};
    snap.mainLayer[SubChunkSnapshot::blockIndex(1,0,1)] = 3;
    snap.mainLayer[SubChunkSnapshot::blockIndex(4,0,1)] = 4;
    const auto thin = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors),colors);
    check(thin.opaqueVertices.size() == 24 && std::ranges::all_of(thin.opaqueVertices,[&](const auto& v) {
        const auto p = position(v); return p[2] == 29 || p[2] == 32;
    }),"Open trapdoor must be three sixteenths thick on its hinge side");
    check(thin.waterIndices.size() == 12 && std::ranges::all_of(thin.waterVertices,[&](const auto& v) {
        const auto p = position(v); return (p[0] == 70 || p[0] == 74) && v.rgba[3] < 255;
    }),"Active portal must render both translucent faces along its saved axis");
    {
        auto section = airSection(0,0);
        section.materialPalette.push_back("example:grate");
        const auto grate = SubChunkSnapshot::blockIndex(1,2,1);
        section.mainLayer[grate] = 3;
        section.extraLayer.emplace();
        (*section.extraLayer)[grate] = 2;
        section.mainLayer[SubChunkSnapshot::blockIndex(2,2,1)] = 1;
        auto style = colors.lookup("minecraft:stone");
        for (bool open : {false,true}) {
            style.faces.fill(12u | (open ? kFaceCutout : 0u));
            colors.replaceOverrides({{"example:grate",style}});
            const auto blockMesh = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&section,1},1,1,colors),colors);
            const bool hasBackingFace = std::ranges::any_of(blockMesh.opaqueVertices,[&](const auto& v) {
                return position(v)[0] == 32 && v.normal[0] == -127;
            });
            check(hasBackingFace == open && !blockMesh.waterVertices.empty() == open,
                "A waterlogged cutout must preserve its water layer and the solid face behind it");
        }
        section.mainLayer[SubChunkSnapshot::blockIndex(1,3,1)] = 3;
        section.mainLayer[SubChunkSnapshot::blockIndex(2,3,1)] = 3;
        const auto sharedMesh = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&section,1},1,1,colors),colors);
        check(std::ranges::none_of(sharedMesh.opaqueVertices, [&](const auto& v) {
            const auto p = position(v);
            return p[0] == 32 && p[1] == 64 && v.normal[0] != 0;
        }), "Adjacent matching cutouts must cull their shared side");
    }
    {
        auto leaves = colors.lookup("minecraft:oak_leaves");
        leaves.faces.fill(29 | kFaceCutout);
        colors.replaceOverrides({{"minecraft:oak_leaves",leaves}});
        LodTile canopy;
        canopy.materialPalette.emplace_back("minecraft:oak_leaves");
        canopy.coverage.fill(ColumnCoverage::Occupied);
        for (unsigned i=0; i<kTileColumnCount; ++i) {
            canopy.spans.push_back({4,5,1,0,15,0,static_cast<std::uint8_t>(SpanFlags::Opaque),0});
            canopy.columnSpanOffset[i+1] = i+1;
        }
        for (std::uint8_t level : {0,1,2,3,4}) {
            canopy.key.lod = level;
            auto neighbor = canopy;
            neighbor.key.tileX = 1;
            neighbor.materialPalette.insert(neighbor.materialPalette.begin()+1,"minecraft:stone");
            for (auto& span : neighbor.spans) span.materialId = 2;
            const auto sides = buildTileMesh(canopy,colors).statistics.rawOpaque.side;
            const auto joined = buildTileMesh(canopy,colors,{nullptr,&neighbor}).statistics.rawOpaque.side;
            const unsigned layers = level == 0 ? 2 : 1;
            check(sides == layers*4*kTileCols && joined == layers*3*kTileCols,
                "Canopy cost scales with its exposed perimeter, including one backed layer at full detail");
        }
        auto twig = airSection(0,0);
        twig.materialPalette.emplace_back("minecraft:oak_leaves");
        twig.mainLayer[SubChunkSnapshot::blockIndex(5,5,5)] = 3;
        const auto lone = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&twig,1},1,1,colors),colors);
        check(lone.statistics.rawOpaque.side == 4 && lone.statistics.rawOpaque.top == 1 &&
              lone.statistics.rawOpaque.bottom == 1, "A single leaf block retains its six cutout faces without backing");
        auto shade = airSection(0,0);
        shade.materialPalette.emplace_back("minecraft:oak_leaves");
        shade.mainLayer[SubChunkSnapshot::blockIndex(1,1,1)] = 1;
        shade.mainLayer[SubChunkSnapshot::blockIndex(2,2,1)] = 3;
        const auto shaded = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&shade,1},1,1,colors),colors);
        check(std::ranges::any_of(shaded.opaqueVertices,[&](const auto& v) {
            return v.normal[1]==127 && position(v)[1]==32 && v.normal[3]>0;
        }),"Leaves must shade the adjacent solid top without hiding it");
    }
    auto plantMaterial = colors.lookup("minecraft:tall_grass");
    plantMaterial.faces[2] = 1 | kFaceTint | kFaceCutout;
    plantMaterial.faces[3] = 2 | kFaceTint | kFaceCutout;
    colors.replaceOverrides({{"minecraft:tall_grass", plantMaterial}});
    snap = airSection(0,0);
    snap.materialPalette.insert(snap.materialPalette.end(), {"minecraft:tall_grass","minecraft:tall_grass"});
    snap.materialShapes = {0,0,0,0xc0,0xc1};
    snap.mainLayer[SubChunkSnapshot::blockIndex(2,1,2)] = 3;
    snap.mainLayer[SubChunkSnapshot::blockIndex(2,2,2)] = 4;
    const auto plants = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    const auto sprites = buildTileMesh(plants,colors);
    check(sprites.opaqueVertices.size() == 32 && sprites.opaqueIndices.size() == 48 &&
          std::ranges::count_if(sprites.opaqueVertices, [](const auto& v) {
              return (v.faceTexture & 0xffffU) == 2 && std::abs(v.normal[0]) == 90 && std::abs(v.normal[2]) == 90;
          }) == 16, "Tall grass must use two double-sided crossed sprites and the correct texture for each half");
    check(downsampleTile({2,0,1,0,0},{&plants,nullptr,nullptr,nullptr},1,1).spans.empty(),
          "Coarse terrain must not turn grass blades into solid cubes");
    auto kelpMaterial = colors.lookup("minecraft:kelp");
    kelpMaterial.faces.fill(6u | kFaceCutout);
    kelpMaterial.faces[1] = 7u | kFaceCutout;
    colors.replaceOverrides({{"minecraft:kelp",kelpMaterial}});
    snap = airSection(0,0);
    snap.materialPalette.push_back("minecraft:kelp");
    snap.extraLayer.emplace();
    for (int y : {1,2}) {
        const auto i = SubChunkSnapshot::blockIndex(2,y,2);
        snap.mainLayer[i] = 3;
        (*snap.extraLayer)[i] = 2;
    }
    const auto kelp = ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors);
    const auto underwater = buildTileMesh(kelp,colors);
    check(underwater.opaqueVertices.size() == 32 && !underwater.waterIndices.empty() &&
          std::ranges::count_if(underwater.opaqueVertices, [](const auto& v) {
              return (v.faceTexture & 0xffff) == 7 && std::abs(v.normal[0]) == 90;
          }) == 16, "Waterlogged kelp must draw a cutout stem and crown behind an independent water surface");
    auto seagrass = colors.lookup("minecraft:seagrass");
    seagrass.faces[2] = 8 | kFaceCutout;
    seagrass.faces[4] = 9 | kFaceCutout;
    colors.replaceOverrides({{"minecraft:seagrass",seagrass}});
    snap.materialPalette[3] = "minecraft:seagrass";
    snap.materialPalette.push_back("minecraft:seagrass");
    snap.materialShapes = {0,0,0,seagrassShape("double_bot"),seagrassShape("double_top")};
    snap.mainLayer[SubChunkSnapshot::blockIndex(2,2,2)] = 4;
    const auto blades = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors),colors);
    for (unsigned face : {8u,9u}) {
        check(std::ranges::count_if(blades.opaqueVertices, [=](const auto& v) {
            return (v.faceTexture & 0xffff) == face;
        }) == 16,"Tall seagrass must keep the resource-pack texture assigned to each saved half");
    }
    snap = airSection(0,0);
    snap.materialPalette.insert(snap.materialPalette.end(), {"minecraft:glass_pane","minecraft:red_carpet","minecraft:oak_log"});
    snap.materialShapes = {0,0,0,0,0,pillarShape("x")};
    snap.mainLayer[SubChunkSnapshot::blockIndex(5,0,5)] = 3;
    snap.mainLayer[SubChunkSnapshot::blockIndex(6,0,5)] = 3;
    snap.mainLayer[SubChunkSnapshot::blockIndex(2,0,2)] = 4;
    snap.mainLayer[SubChunkSnapshot::blockIndex(8,0,8)] = 5;
    MaterialStyle log = colors.lookup("minecraft:oak_log");
    log.faces = {1,2,3,4,5,6};
    colors.replaceOverrides({{"minecraft:oak_log",log}});
    const auto shapes = buildTileMesh(ingestTile({2,0,0,0,0},std::span{&snap,1},1,1,colors),colors);
    check(!shapes.waterVertices.empty() && std::ranges::all_of(shapes.waterVertices, [&](const auto& v) {
        const auto z = position(v)[2]; return (z == 87 || z == 89) && v.rgba[3] < 255;
    }), "Adjacent glass panes must join across X, stay two sixteenths wide and retain transparency");
    check(std::ranges::any_of(shapes.opaqueVertices, [&](const auto& v) {
        const auto q = position(v); return q[0] == 32 && q[1] == 1 && q[2] == 32;
    }), "Carpet top must be one sixteenth above its supporting surface");
    check(std::ranges::any_of(shapes.opaqueVertices, [&](const auto& v) {
        return v.normal[0] == 127 && (v.faceTexture & 65535u) == 4u && (v.faceTexture >> 29) == 1;
    }), "Horizontal log must expose its rotated model end face on X");

    {
        auto west = airSection(1,0), east = airSection(2,0);
        west.biomePalette = {"minecraft:cold_ocean"};
        east.biomePalette = {"minecraft:warm_ocean"};
        for (unsigned x=0; x<16; ++x) for (unsigned z=0; z<16; ++z) {
            west.mainLayer[SubChunkSnapshot::blockIndex(x,2,z)] = 2;
            east.mainLayer[SubChunkSnapshot::blockIndex(x,2,z)] = 2;
        }
        auto a = ingestTile({2,0,0,0,0},std::span{&west,1},1,1,colors);
        auto b = ingestTile({2,0,0,1,0},std::span{&east,1},1,1,colors);
        const auto left = buildTileMesh(a,colors,{nullptr,&b});
        const auto right = buildTileMesh(b,colors,{&a});
        const auto edgeColor = [&](const auto& mesh, int x) {
            const auto found = std::ranges::find_if(mesh.waterVertices,[&](const auto& v) {
                return v.x==x && v.z==8 && v.normal[1]==127;
            });
            if (found==mesh.waterVertices.end()) throw std::runtime_error("Missing water gradient vertex");
            return found->rgba;
        };
        check(edgeColor(left,32)==edgeColor(right,0) && edgeColor(left,29)!=edgeColor(right,3),
              "Ocean and shore must share a continuous tint at the tile edge");
    }
    // A source and a shallow stream meet across a tile boundary below world zero.
    auto leftSection = airSection(1,0,-1), rightSection = airSection(2,0,-1);
    rightSection.materialShapes = {0,0,waterShape(6)};
    for (int z=3; z<7; ++z) {
        leftSection.mainLayer[SubChunkSnapshot::blockIndex(15,13,z)]=2;
        rightSection.mainLayer[SubChunkSnapshot::blockIndex(0,13,z)]=2;
    }
    const auto leftTile = ingestTile({2,0,0,0,0},std::span{&leftSection,1},1,1,colors);
    const auto rightTile = ingestTile({2,0,0,1,0},std::span{&rightSection,1},1,1,colors);
    const auto leftWater = buildTileMesh(leftTile,colors,{nullptr,&rightTile});
    const auto rightWater = buildTileMesh(rightTile,colors,{&leftTile});
    const auto edge = [&](const TileMesh& mesh, int localX) {
        int height = INT_MIN;
        for (const auto& v : mesh.waterVertices) {
            if (v.normal[1] != 127 || v.x != localX || v.z < 4 || v.z > 5) continue;
            const int y = position(v)[1];
            check(height == INT_MIN || y == height, "Duplicate top vertices disagree at a liquid corner");
            height = y;
        }
        return height;
    };
    const int seam = edge(leftWater,32);
    check(seam == edge(rightWater,0) && seam > -48 && seam < -32 && edge(rightWater,1) < seam,
          "Flowing water must slope downward and meet the same sixteenth at the shared edge");
    rightSection.materialShapes[2]=waterShape(8);
    const auto fall=ingestTile({2,0,0,1,0},std::span{&rightSection,1},1,2,colors);
    const auto falling=buildTileMesh(fall,colors,{&leftTile});
    const auto bank=buildTileMesh(leftTile,colors,{nullptr,&fall});
    const auto fallEdge = [&](const TileMesh& mesh, int localX) {
        for (std::size_t i=0;i+3<mesh.waterVertices.size();i+=4) {
            const auto quad = std::span(mesh.waterVertices).subspan(i,4);
            if (quad.front().normal[1]!=127) continue;
            int lowZ=INT_MAX,highZ=INT_MIN;
            for (const auto& v : quad) if (v.x==localX && position(v)[1]==-32) {
                lowZ=std::min<int>(lowZ,v.z);
                highZ=std::max<int>(highZ,v.z);
            }
            if (lowZ<=4 && highZ>=5) return true;
        }
        return false;
    };
    check(fallEdge(bank,32) && fallEdge(falling,0),"Falling water must join its neighbor at full height across a tile edge");

}

void testScheduler() {
    LodScheduler scheduler;
    check(scheduler.wantsSplit(2.0, false) && !scheduler.wantsSplit(1.99, false), "2.0 px split threshold");
    check(scheduler.wantsSplit(1.26, true) && !scheduler.wantsSplit(1.25, true), "1.25 px merge threshold");
    check(std::abs(projectedErrorPixels(1.0, 250.0, 1000.0, std::numbers::pi / 2.0) - 2.0) < 1.0e-9,
          "screen-space geometric projection");
    TileSlot slot;
    check(!slot.advance(TileSlotState::Empty, TileSlotState::GpuReady), "slot rejects skipped upload states");
    check(slot.advance(TileSlotState::Empty, TileSlotState::Queued) &&
          slot.advance(TileSlotState::Queued, TileSlotState::CpuReady) &&
          slot.advance(TileSlotState::CpuReady, TileSlotState::UploadPending) &&
          slot.advance(TileSlotState::UploadPending, TileSlotState::GpuReady), "ordered tile slot transitions");

    const std::array roots{TileKey{1, 0, 2, 0, 0}, TileKey{1, 0, 2, 1, 0}};
    const TileKey edge{1, 0, 1, 1, 0};
    std::unordered_map<TileKey, TileSlotState> states;
    states[roots[0]] = states[roots[1]] = TileSlotState::GpuReady;
    const auto state = [&](const TileKey& key) {
        const auto found = states.find(key);
        return found == states.end() ? TileSlotState::Empty : found->second;
    };
    double screenError = 2.0;
    const auto error = [&](const TileKey& key) { return key == roots[0] || key == edge ? screenError : 0.0; };
    auto selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 2 && selection.requested.size() == 4, "missing children keep parent visible");
    for (const auto& child : selection.requested) {
        states[child] = TileSlotState::GpuReady;
    }
    states[edge] = TileSlotState::UploadPending;
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 2, "three GPU-ready children cannot replace the parent");
    states[edge] = TileSlotState::GpuReady;
    screenError = 1.5;
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 5 && std::ranges::find(selection.visible, roots[0]) == selection.visible.end(),
          "all four children replace parent inside the hysteresis band");
    screenError = 2.0;
    selection = scheduler.select(roots, error, state);
    check(selection.requested.size() == 8, "requests both the deeper children and the coarse neighbor's children");
    for (const auto& child : selection.requested) {
        if (child.lod == 0) {
            states[child] = TileSlotState::GpuReady;
        }
    }
    selection = scheduler.select(roots, error, state);
    check(std::ranges::find(selection.visible, edge) != selection.visible.end(), "coarse neighbor prevents a two-level seam");
    for (const auto& child : selection.requested) {
        states[child] = TileSlotState::GpuReady;
    }
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 11 && std::ranges::find(selection.visible, edge) == selection.visible.end() &&
          std::ranges::find(selection.visible, roots[1]) == selection.visible.end(),
          "coarse neighbor refines before the deeper edge tile");
    screenError = 1.25;
    selection = scheduler.select(roots, error, state);
    check(selection.visible.size() == 2, "merge restores ready parents");
}

void testFrameProbe() {
    namespace probe = horizon::rd::probe;
    using namespace std::chrono_literals;

    const auto now = probe::stamp(0);
    const auto dir = std::filesystem::temp_directory_path() /
        ("horizon-m0-test-" + std::to_string(now.qpc) + "-" + std::to_string(now.threadId));
    check(std::filesystem::create_directory(dir), "create unique probe test directory");
    struct ScratchDirectory {
        const std::filesystem::path& path;
        ~ScratchDirectory() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } scratch{dir};

    probe::FrameProbe monitor;
    auto capture = [&](std::string_view reason, bool pix,
                       std::optional<probe::FrameProbe::CompletedLodDraw> draw = std::nullopt) {
        std::string id;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (id.empty() && std::chrono::steady_clock::now() < deadline) {
            id = monitor.requestCapture(reason, dir, pix, draw);
            if (id.empty()) {
                std::this_thread::sleep_for(5ms);
            }
        }
        check(!id.empty(), "capture request accepted");
        monitor.stop(); // The worker must write an accepted capture before returning from stop().
        std::ifstream input(dir / (id + "_cpu.json"));
        nlohmann::json json;
        input >> json;
        check(json.at("captureId") == id && json.at("reason").get_ref<const std::string&>() == reason,
              "JSON capture identity");
        check(json.at("gpuCaptureStatus") == "gpu_capture_unavailable", "CPU capture works without PIX");
        return json;
    };

    monitor.start();
    const auto empty = capture("clean", false);
    check(empty.at("captureComplete") == true && empty.at("cameraFrames").empty() &&
              !empty.contains("completedLodDraw"), "clean capture");

    monitor.start();
    const auto paired = capture("draw-metadata", false, probe::FrameProbe::CompletedLodDraw{
        123, 7, 9000, 9010, {3., 5., -9.}, 4, {4}});
    const auto& draw = paired.at("completedLodDraw");
    check(draw.at("fence") == 123 && draw.at("worldEpoch") == 7 && draw.at("depthCameraQpc") == 9000 &&
              draw.at("latestCameraQpc") == 9010 && draw.at("eye").at(1) == 5 &&
              draw.at("drawnNodes") == 4 && draw.at("selectedNodesByLod").at(0) == 4,
          "Completed draw and submitting camera should be saved in the same capture");

    const auto triggerFile = dir / "trigger_capture";
    {
        std::ofstream trigger(triggerFile);
        check(trigger.good(), "fixture trigger created");
    }
    monitor.start(triggerFile);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!monitor.fileTriggerPending() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    check(monitor.fileTriggerPending() && !std::filesystem::exists(triggerFile), "worker consumed one trigger file");
    monitor.acknowledgeFileTrigger();
    check(!monitor.fileTriggerPending(), "render side can acknowledge the file trigger");
    monitor.stop();
    monitor.start();
    // Let the worker enter its indefinite wait so the next records exercise eviction without polling contention.
    std::this_thread::sleep_for(10ms);

    probe::ModEnvironmentSnapshot environment;
    environment.arkeInstalled = true;
    environment.arkeEnabled = true;
    environment.arkeVersion = "1.2.3";
    monitor.setEnvironment(environment);
    const auto epoch = monitor.advanceWorldEpoch();
    for (std::uint64_t i = 1; i <= 64; ++i) {
        probe::CameraFrameSample frame;
        frame.frameSeq = i;
        frame.stamp = {static_cast<std::int64_t>(i), now.threadId, epoch};
        frame.mainViewIndex = 0;
        frame.views.push_back({.drawClouds = true});
        monitor.recordFrame(std::move(frame));
    }
    for (std::int64_t i = 256; i != 0; --i) {
        probe::HookEventSample event;
        event.stamp = {i, now.threadId, epoch};
        event.event = probe::HookEvent::SetupFog;
        event.skyIntensityOverride = 0.25F;
        monitor.recordEvent(std::move(event));
    }
    constexpr auto lastChunk = static_cast<std::int32_t>(probe::kSubChunkCapacity + 1);
    for (std::int32_t x = 0; x <= lastChunk; ++x) {
        auto sample = std::make_unique<probe::SampledSubChunk>();
        sample->snapshot = airSection(x, 0, -1);
        sample->stats.worldEpoch = epoch;
        sample->stats.revision = 1;
        sample->stats.initialized = true;
        sample->stats.hasMainLayer = true;
        sample->stats.knownAir = x != lastChunk;
        if (x == lastChunk) {
            sample->snapshot.mainLayer[SubChunkSnapshot::blockIndex(1, 0, 1)] = 1;
            sample->snapshot.extraLayer.emplace();
            (*sample->snapshot.extraLayer)[SubChunkSnapshot::blockIndex(3, 0, 1)] = 2;
            sample->stats.extraWaterBlocks = 1;
        }
        monitor.recordSubChunk(std::move(sample));
    }
    for (const auto x : {lastChunk, lastChunk + 1}) {
        auto placeholder = std::make_unique<probe::SampledSubChunk>();
        placeholder->snapshot = airSection(x, 0, -1);
        placeholder->snapshot.isPlaceholder = true;
        placeholder->stats.worldEpoch = epoch;
        monitor.recordSubChunk(std::move(placeholder));
    }

    const auto json = capture("trigger_file", true);
    check(json.at("captureId") > empty.at("captureId"), "IDs increase across capture and restart");
    check(json.at("captureComplete") == true && json.at("droppedRecords") == 0 &&
          json.at("evictedRecords") == 32 + 128 + 2, "normal ring rotation is disclosed as eviction");
    check(json.at("environment").at("arkeVersion") == "1.2.3", "environment snapshot preserved");
    const auto& frames = json.at("cameraFrames");
    check(frames.size() == probe::kFrameCapacity && frames.front().at("frameSeq") > 1 &&
          frames.back().at("views").at(0).at("drawClouds") == true, "latest frame window and view fields");
    const auto& events = json.at("hookEvents");
    check(events.size() == probe::kHookEventCapacity && events.front().at("qpc") < events.back().at("qpc") &&
          events.front().at("skyIntensityOverride") == 0.25F, "hook window sorted by entry QPC");
    const auto& report = json.at("subChunkProbe");
    check(report.at("total") == probe::kSubChunkCapacity && report.at("samples").size() == probe::kSubChunkCapacity &&
          report.at("negativeY") == probe::kSubChunkCapacity && report.at("waterExtraLayer") == 1 &&
          report.at("knownAir") == probe::kSubChunkCapacity - 1 && report.at("placeholders") == 0,
          "bounded terrain report retains populated samples over placeholders");
    check(report.at("totalSpans") == 2 && report.at("opaqueQuads") > 0 && report.at("waterQuads") > 0 &&
          report.at("estimatedVertexBytes") > 0 && report.at("estimatedIndexBytes") > 0, "real ingest and mesh sizes");
    monitor.start();
    monitor.recordDrop();
    const auto dropped = capture("explicit_drop", false);
    check(dropped.at("captureComplete") == false && dropped.at("droppedRecords") == 1 &&
          dropped.at("evictedRecords") == 0, "actual recording drops mark a capture incomplete");
}

void testBiomeAppearance() {
    namespace fs = std::filesystem;
    using namespace horizon::lod::v2;
    const auto root = fs::temp_directory_path() / ("3lr-biomes-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup { fs::path dir; ~Cleanup() { std::error_code ec; fs::remove_all(dir,ec); } } cleanup{root};
    const auto maps = root/"textures/colormap";
    fs::create_directories(maps);
    const auto png = fs::path(__FILE__).parent_path().parent_path()/"fixtures/biome-coordinates.png";
    fs::copy_file(png, maps/"grass.png");
    ColorLut colors;
    colors.loadResourcePack(root);
    const auto grassOnly = colors.meshFingerprint();
    // One archive entry, same coordinate-labelled PNG. Foliage must be read independently of grass.
    const auto archives = root/"__brarchive/textures";
    fs::create_directories(archives);
    {
        std::array<unsigned char,272> header{};
        const auto put = [&](int at, std::uint32_t n) {
            for (int b=0; b<4; ++b) header[at+b] = static_cast<unsigned char>(n >> (8*b));
        };
        put(0,0xb125277d); put(4,0x267052a0); put(8,1); put(12,1);
        const std::string name = "foliage.png";
        header[16] = static_cast<unsigned char>(name.size());
        std::copy(name.begin(),name.end(),header.begin()+17);
        put(268,static_cast<unsigned>(fs::file_size(png)));
        std::ofstream archive(archives/"colormap.brarchive",std::ios::binary);
        archive.write(reinterpret_cast<const char*>(header.data()),header.size());
        archive << std::ifstream(png,std::ios::binary).rdbuf();
    }
    colors.loadResourcePack(root);
    check(colors.meshFingerprint() != grassOnly, "Archive-only foliage palette participates in the mesh fingerprint");
    const auto rgb = [&](std::string_view material, std::string_view biome) {
        unsigned value = 0;
        for (float c : colors.tinted(material,biome).textureTint) {
            const float s = c <= 0.0031308F ? 12.92F*c : 1.055F*std::pow(c,1/2.4F)-0.055F;
            value = (value<<8) | static_cast<unsigned>(std::lround(255*s));
        }
        return value;
    };
    for (auto mat : {"minecraft:grass_block","minecraft:oak_leaves"}) {
        for (auto name : {"windswept_forest","windswept_hills","extreme_hills","stony_shore"})
            check(rgb(mat,name)==0xccef40,"Windy forest must sample the hills texel");
        check(rgb(mat,"forest")==0x4c7040 && rgb(mat,"grove")==0xffff40 && rgb(mat,"stony_peaks")==0x00b240,
              "Forest, grove and stony peaks climate coordinates");
        check(rgb(mat,"cherry_grove")==0xb6db61,"Fixed cherry grove tint");
    }
    check(rgb("minecraft:grass_block","badlands")==0x90814d && rgb("minecraft:oak_leaves","mesa")==0xaea42a,
          "Badlands uses its own fixed palette");
    check(rgb("minecraft:short_grass","mangrove_swamp")==rgb("minecraft:short_grass","swamp") &&
          rgb("minecraft:oak_leaves","mangrove_swamp")!=rgb("minecraft:oak_leaves","swamp"),"Swamp map selection");
    for (auto species : {"spruce_leaves","birch_leaves","cherry_leaves","pale_oak_leaves","azalea_leaves"})
        check(rgb("minecraft:"+std::string(species),"grove")==rgb("minecraft:"+std::string(species),"forest"),
              "Fixed species cannot pick up biome tint");

    const auto blocks = root/"textures/blocks";
    fs::create_directories(blocks);
    const std::array<unsigned char,22> white{0,0,2,0,0,0,0,0,0,0,0,0,1,0,1,0,32,40,255,255,255,255};
    std::ofstream(blocks/"grass_side_snowed.tga",std::ios::binary)
        .write(reinterpret_cast<const char*>(white.data()),white.size());
    colors.loadResourcePack(root);
    check(colors.snowyGrassFace()!=0,"Snowed grass texture must resolve without a blocks.json entry");
    auto grass = colors.lookup("minecraft:grass_block");
    grass.faces.fill(31 | kFaceTint | kFaceTintMask);
    grass.faces[3] = 32 | kFaceTint;
    colors.replaceOverrides({{"minecraft:grass_block",grass}});

    OwnedVoxelNode west;
    west.materialPalette.push_back("minecraft:grass_block");
    west.voxels.resize(kNodeVoxelCount);
    for (unsigned x=0;x<32;++x) for (unsigned z=0;z<32;++z) west.voxels[voxelIndex(x,4,z)].materialId=1;
    for (unsigned lod : {0u,1u}) {
        west.key.lod=static_cast<std::uint8_t>(lod);
        QuadStyleTable styles;
        const auto uniform=buildNodeQuadMesh(west.view(),colors,styles);
        unsigned tops=0;
        for (auto packed : uniform.channels[0]) {
            const auto q=unpackQuad(packed);
            if (q.face!=FaceDir::PosY) continue;
            ++tops;
            check(q.width==(lod ? 16 : 32) && q.height==q.width,"Uniform grass merges to its octant boundary");
        }
        check(tops==(lod ? 4u : 1u) && styles.entries().size()==2,"Uniform grass has no derived styles");
        auto east=west;
        east.biomePalette={"minecraft:grove"};
        const auto seam=[&](OwnedVoxelNode& a,const OwnedVoxelNode& b,unsigned face,unsigned edge) {
            auto view=a.view(), next=b.view();
            view.neighbors[face]=&next; view.neighborState[face]=BoundaryState::Occupied;
            const auto mesh=buildNodeQuadMesh(view,colors,styles);
            for (auto packed : mesh.channels[0]) {
                const auto q=unpackQuad(packed);
                if (q.face!=FaceDir::PosY || q.x!=edge || q.z!=12) continue;
                const auto& style=styles.entries()[q.styleId];
                check(q.width==1 && q.height==1 && style.faceTextures[3]==grass.faces[3] &&
                      style.channelAndFlags==(kStyleFlagNaturalTerrain|kStyleFlagWaterCorners)<<8,
                      "Only boundary grass splits, retaining the grass top and opaque pass");
                return style.faceTextures[edge==31 ? 2 : 0];
            }
            throw std::runtime_error("Missing grass boundary top");
        };
        check(seam(west,east,1,31)==seam(east,west,0,0),"Adjacent nodes share the same corner samples");
        const auto base=styles.intern("minecraft:oak_leaves","minecraft:plains",0,colors);
        const auto corner=styles.topCornerStyle(base,{1,2,3,4}), averaged=styles.tintedStyle(base,0xabcdef);
        check(styles.entries()[corner].shaderpackMaterialId()==5 && styles.entries()[averaged].shaderpackMaterialId()==5 &&
              averaged==styles.tintedStyle(base,0xffabcdef) &&
              averaged==styles.topCornerStyle(base,{0xffabcdef,0xe0abcdef,0x04abcdef,0xabcdef}),"Both tint paths preserve nonzero Photon material ID and deduplicate");
    }
    for (auto mat : {"minecraft:grass_block","minecraft:oak_leaves","minecraft:fern","minecraft:reeds"}) {
        OwnedVoxelNode page;
        page.materialPalette.push_back(mat);
        page.biomePalette.push_back("minecraft:grove");
        page.voxels.resize(kNodeVoxelCount);
        for (unsigned x=14;x<=16;++x) for (unsigned z=7;z<=9;++z)
            page.voxels[voxelIndex(x,4,z)].biomeId=x==16;
        page.voxels[voxelIndex(15,4,8)].materialId=1;
        QuadStyleTable styles;
        const auto base=styles.intern(mat,"minecraft:plains",0,colors);
        const auto original=styles.entries()[base];
        const auto mesh=buildNodeQuadMesh(page.view(),colors,styles);
        const bool isGrass=std::string_view{mat}=="minecraft:grass_block";
        const auto& quads=mesh.channels[unsigned(isGrass ? MaterialChannel::Opaque : MaterialChannel::Cutout)];
        bool blended=false;
        for (auto packed : quads) {
            const auto q=unpackQuad(packed);
            if (q.face==FaceDir::PosY || q.face==FaceDir::NegY) continue;
            const auto& style=styles.entries()[q.styleId];
            check(style.shaderpackMaterialId()==original.shaderpackMaterialId(),"Averaged foliage retains Photon ID");
            blended |= (style.textureTintRgb & 0xffffff)!=(original.textureTintRgb & 0xffffff);
        }
        check(blended,"Biome boundary should blend the grass fringe, leaves and crossed plant sprites");
    }
    for (auto cap : {"minecraft:snow_layer","minecraft:snow","minecraft:snow_block","minecraft:powder_snow"}) {
        for (unsigned y : {8u,31u}) {
            OwnedVoxelNode page, above;
            page.materialPalette={"minecraft:air","minecraft:grass_block",cap};
            above.materialPalette=page.materialPalette;
            page.voxels.resize(kNodeVoxelCount); above.voxels.resize(kNodeVoxelCount);
            for (unsigned x : {7u,8u}) {
                page.voxels[voxelIndex(x,y,8)].materialId=1;
                (y==31 ? above : page).voxels[voxelIndex(x,(y+1)%32,8)].materialId=2;
            }
            auto view=page.view(), next=above.view();
            view.neighbors[3]=&next; view.neighborState[3]=BoundaryState::Occupied;
            QuadStyleTable styles;
            const auto mesh=buildNodeQuadMesh(view,colors,styles);
            unsigned walls=0;
            for (auto packed : mesh.channels[0]) {
                const auto q=unpackQuad(packed);
                if (q.y!=y || q.face==FaceDir::NegY || q.face==FaceDir::PosY) continue;
                const auto& style=styles.entries()[q.styleId];
                check(style.faceTextures[unsigned(q.face)]==colors.snowyGrassFace() && style.faceTextures[3]==grass.faces[3],
                      "Snow switches only the lateral texture; no grass tint mask");
                ++walls;
            }
            check(walls==4,"Adjacent snowy sides still merge");
        }
    }
}

void testGroundCover() {
    using namespace horizon::lod::v2;
    for (auto name : {"pink_petals","wildflowers","leaf_litter","moss_carpet","pale_moss_carpet"}) {
        OwnedVoxelNode page;
        const std::string id="minecraft:"+std::string(name);
        page.materialPalette={"minecraft:air","minecraft:grass_block",id};
        page.voxels.resize(kNodeVoxelCount);
        page.voxels[voxelIndex(4,2,4)].materialId=1;
        page.voxels[voxelIndex(4,3,4)].materialId=2; // Old recording without a shape byte.
        QuadStyleTable styles;
        const auto mesh=buildNodeQuadMesh(page.view(),ColorLut{},styles);
        check(std::ranges::any_of(mesh.channels[0],[](auto q){return unpackQuad(q).face==FaceDir::PosY;}),
              "Cutout cover must preserve the grass beneath its transparent texels");
        const auto& quads=mesh.channels[unsigned(MaterialChannel::Cutout)];
        check(!quads.empty(),"Missing cutout ground cover");
        for (auto q : quads) {
            const auto& style=styles.entries()[unpackQuad(q).styleId];
            check(style.boxMinMax==packBoxSixteenths(0,0,0,16,1,16),"Ground cover must be one sixteenth tall");
            if (!id.ends_with("carpet")) check(style.shaderpackMaterialId()==15,"Photon ground cover material");
        }
        VoxelNode leaf;
        leaf.materialPalette=page.materialPalette;
        leaf.palette={{.materialId=1},{.materialId=2}};
        leaf.bits=1; leaf.words.assign(kNodeVoxelCount/64,0);
        const auto pos=voxelIndex(0,1,0);
        leaf.words[pos/64]|=std::uint64_t{1} << (pos%64);
        for (int lod=1;lod<=2;++lod) {
            leaf=downsample(parentKey(leaf.key),std::array<const VoxelNode*,8>{&leaf},1);
            check(leaf.materialPalette.at(leaf.at(0,0,0).materialId)=="minecraft:grass_block","Sparse cover cannot replace grass");
        }
    }
}

void testExposedCoarseSurfaces() {
    using namespace horizon::lod::v2;
    VoxelNode leaf;
    leaf.materialPalette = {"minecraft:air", "minecraft:dirt", "minecraft:grass_block",
                            "minecraft:oak_leaves", "minecraft:short_grass", "minecraft:snow", "minecraft:sand"};
    leaf.palette.clear();
    for (std::uint16_t id = 0; id < leaf.materialPalette.size(); ++id) leaf.palette.push_back({.materialId=id});
    leaf.bits = 4;
    leaf.words.assign(kNodeVoxelCount / 16, 0);
    const std::array<std::array<unsigned, 4>, 7> tops{{
        {2,2,2,2}, {2,0,2,0}, {3,3,0,0}, {4,0,0,0}, {2,4,0,0}, {5,0,0,0}, {0,6,0,0}
    }};
    const std::array<unsigned, 7> expected{2,2,3,1,2,5,6};
    for (unsigned col=0; col<tops.size(); ++col)
        for (unsigned i=0; i<8; ++i) {
            const auto pos = voxelIndex(2*col+(i&1), (i>>1)&1, i>>2);
            const auto id = (i&2) ? tops[col][(i&1)+2*(i>>2)] : 1u;
            leaf.words[pos / 16] |= std::uint64_t{id} << (4*(pos % 16));
        }
    std::array<const VoxelNode*, 8> children{&leaf};
    auto coarse = downsample(parentKey(leaf.key), children, 1);
    for (unsigned col=0; col<expected.size(); ++col)
        check(coarse.materialPalette.at(coarse.at(col,0,0).materialId) == leaf.materialPalette[expected[col]],
              "Coarse cell lost exposed soil cover or promoted a sparse plant");
}

void testWaterHeightAcrossLods() {
    using namespace horizon::lod::v2;
    {
        VoxelNode leaf;
        leaf.materialPalette = {"minecraft:air", "minecraft:stone", "minecraft:water"};
        leaf.palette = {{.materialId = 0}, {.materialId = 1}, {.materialId = 2}, {}};
        leaf.bits = 2;
        leaf.words.assign(kNodeVoxelCount / 32, 0);
        const auto set = [&](unsigned x, unsigned y, unsigned z, unsigned id) {
            const auto i = voxelIndex(x,y,z);
            leaf.words[i / 32] |= std::uint64_t{id} << (2 * (i % 32));
        };
        for (unsigned z = 0; z < 2; ++z) for (unsigned x = 0; x < 4; ++x)
            set(x,0,z,1);
        set(0,1,0,2); set(1,1,0,2);
        set(2,1,0,2); set(3,1,0,1); // 岸线优先于零星水样。
        for (unsigned x = 0; x < 4; ++x) for (unsigned z = 0; z < 2; ++z)
            for (unsigned y = 2; y < 4; ++y) set(x,y,z,3);
        auto const parent = downsample(parentKey(leaf.key), std::array<VoxelNode const*,8>{&leaf}, 1);
        check(parent.materialPalette.at(parent.at(0,0,0).materialId) == "minecraft:water",
              "A sampled upper water patch must survive coarse reduction above its bed");
        check(parent.materialPalette.at(parent.at(1,0,0).materialId) == "minecraft:stone",
              "Coarse water must not replace an exposed shore");
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(parent, {}, ColorLut{}, styles);
        const auto& water = mesh.channels[static_cast<unsigned>(MaterialChannel::Water)];
        check(std::ranges::any_of(water, [](auto q) { return unpackQuad(q).face == FaceDir::PosY; }),
              "A coarse water patch under unsampled space must retain its top");
        check(mesh.hasUnobservedBoundary && mesh.uncertainOctants,
              "Approximated water must not mark unknown coverage complete");
    }
    std::array<VoxelNode, 4> pages;
    auto& leaf = pages[0];
    leaf.materialPalette.push_back("minecraft:water");
    leaf.palette = {{.materialId = 0}, {.materialId = 1}};
    leaf.bits = 1;
    leaf.words.assign(kNodeVoxelCount / 64, 0);
    for (unsigned i = 0; i < 3 * 32 * 32; ++i) leaf.words[i / 64] |= 1ULL << (i % 64);
    const ColorLut colors;
    for (unsigned level = 0; level < pages.size(); ++level) {
        if (level) {
            std::array<const VoxelNode*, 8> children{};
            children[0] = &pages[level - 1];
            pages[level] = downsample(parentKey(children[0]->key), children, level);
        }
        NodeMeshOptions options;
        options.finerNode = [&](NodeKey key) -> const VoxelNode* {
            return pages[key.lod].key == key ? &pages[key.lod] : nullptr;
        };
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(pages[level], {}, colors, styles, options);
        bool found = false;
        for (auto quad : mesh.channels[static_cast<unsigned>(MaterialChannel::Water)]) {
            const auto q = unpackQuad(quad);
            if (q.face != FaceDir::PosY || q.x || q.z) continue;
            const auto vertices = expandQuadVerticesCpu(quad, styles.entries()[q.styleId], float(1u << level));
            check(std::abs(vertices[0].localPos[1] - 2.875F) < 0.001F,
                  "Still water must stay at the observed block height across LOD changes");
            found = true;
        }
        check(found, "Each LOD must draw the sampled water surface");
    }
}

void testStreamedPartialShapes() {
    using namespace horizon::lod::v2;
    OwnedVoxelNode page;
    page.voxels.resize(kNodeVoxelCount);
    struct Sample {
        std::string name;
        std::uint8_t shape;
        std::array<int,3> lo, hi;
    };
    const std::array<Sample,7> samples{{
        {"minecraft:oak_slab",0,{0,0,0},{16,8,16}}, {"minecraft:oak_slab",0x48,{0,8,0},{16,16,16}},
        {"minecraft:torch",0,{7,0,7},{9,10,9}}, {"minecraft:iron_chain",kChainShape+1,{0,7,7},{16,9,9}},
        {"minecraft:lantern",kHangingLanternShape,{5,1,5},{11,16,11}}, {"minecraft:anvil",kAnvilShape,{2,0,0},{14,16,16}},
        {"minecraft:ender_chest",0,{1,0,1},{15,14,15}}
    }};
    for (unsigned i=0; i<samples.size(); ++i) {
        page.materialPalette.push_back(samples[i].name);
        auto& cell=page.voxels[voxelIndex(2+2*i,2,2)];
        cell.materialId=i+1; cell.shape=samples[i].shape;
    }
    page.materialPalette.push_back("minecraft:stone");
    page.voxels[voxelIndex(2,3,2)].materialId=page.materialPalette.size()-1;
    const ColorLut colors;
    QuadStyleTable styles;
    const auto mesh=buildNodeQuadMesh(page.view(),colors,styles);
    for (unsigned i=0; i<samples.size(); ++i) {
        const std::array<int,3> origin{int(2+2*i),2,2};
        std::array<int,3> lo{16,16,16}, hi{};
        bool top=false;
        for (const auto& channel : mesh.channels) for (auto quad : channel) {
            const auto q=unpackQuad(quad);
            if (q.x!=origin[0] || q.y!=2 || q.z!=2) continue;
            top |= q.face==FaceDir::PosY;
            for (auto v : expandQuadVerticesCpu(quad,styles.entries()[q.styleId],1)) {
                for (unsigned a=0; a<3; ++a) {
                    const auto n=int(16*(v.localPos[a]-origin[a]));
                    lo[a]=std::min(lo[a],n); hi[a]=std::max(hi[a],n);
                }
            }
        }
        check(top && lo==samples[i].lo && hi==samples[i].hi,"Partial block bounds and exposed inset top must survive meshing");
    }
}

using BoxSet = std::set<std::uint32_t>;

BoxSet boxesAt(const v2::NodeQuadMesh& mesh, const v2::QuadStyleTable& styles, int x, int y, int z,
               v2::MaterialChannel channel = v2::MaterialChannel::Opaque) {
    BoxSet boxes;
    for (auto quad : mesh.channels[static_cast<unsigned>(channel)]) {
        const auto q = v2::unpackQuad(quad);
        if (q.x == x && q.y == y && q.z == z) boxes.insert(styles.entries()[q.styleId].boxMinMax);
    }
    return boxes;
}

void testDecorativeBoxes() {
    using namespace horizon::lod::v2;
    const auto opaque = MaterialChannel::Opaque, cutout = MaterialChannel::Cutout;
    const auto chest = packBoxSixteenths(1,0,1,15,14,15), bed = packBoxSixteenths(0,3,0,16,9,16);
    const auto fire = packBoxSixteenths(0,0,0,16,7,16), torch = packBoxSixteenths(7,0,7,9,10,9);
    struct Sample { const char* name; std::uint8_t shape; std::uint32_t box; MaterialChannel channel; unsigned light; };
    const Sample samples[]{
        {"minecraft:chest",0,chest,opaque,0}, {"minecraft:trapped_chest",0,chest,opaque,0},
        {"minecraft:bed",0,bed,opaque,0}, {"minecraft:red_bed",0,bed,opaque,0},
        {"minecraft:campfire",0,fire,opaque,15}, {"minecraft:soul_campfire",kCampfireShape,fire,opaque,10},
        {"minecraft:campfire",kExtinguishedCampfireShape,fire,opaque,0},
        {"minecraft:soul_campfire",kExtinguishedCampfireShape,fire,opaque,0},
        {"minecraft:waterlily",0,packBoxSixteenths(1,0,1,15,1,15),cutout,0},
        {"minecraft:redstone_torch",0,torch,opaque,7},
        {"minecraft:unlit_redstone_torch",torchShape("east"),packBoxSixteenths(12,3,7,14,13,9),opaque,0},
        {"minecraft:ladder",0,packBoxSixteenths(0,0,14,16,16,16),cutout,0},
        {"minecraft:ladder",ladderShape("south",2),packBoxSixteenths(0,0,0,16,16,2),cutout,0},
        {"minecraft:ladder",ladderShape("",4),packBoxSixteenths(14,0,0,16,16,16),cutout,0},
        {"minecraft:ladder",ladderShape("east",4),packBoxSixteenths(0,0,0,2,16,16),cutout,0}
    };
    OwnedVoxelNode page;
    page.voxels.resize(kNodeVoxelCount);
    page.materialPalette.emplace_back("minecraft:stone");
    for (unsigned i=0; i<std::size(samples); ++i) {
        const unsigned x=2+4*(i%7), z=2+4*(i/7);
        page.materialPalette.emplace_back(samples[i].name);
        page.voxels[voxelIndex(x,2,z)] = {.materialId=static_cast<std::uint16_t>(i+2), .shape=samples[i].shape};
        page.voxels[voxelIndex(x-1,2,z)].materialId = 1;
    }
    const ColorLut colors;
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(page.view(),colors,styles);
    for (unsigned i=0; i<std::size(samples); ++i) {
        const auto& s = samples[i];
        const unsigned x=2+4*(i%7), z=2+4*(i/7);
        check(boxesAt(mesh,styles,x,2,z,s.channel) == BoxSet{s.box}, s.name);
        check(std::ranges::any_of(mesh.channels[static_cast<unsigned>(opaque)],[&](auto quad) {
            const auto q = unpackQuad(quad);
            return q.x == x-1 && q.y == 2 && q.z == z && q.face == FaceDir::PosX;
        }), "A partial decoration cannot cull the neighboring stone face");
        const auto shape = s.shape ? s.shape : staticModelShape(s.name);
        const auto styleId = styles.intern(s.name,"minecraft:plains",shape,colors);
        const auto& style = styles.entries()[styleId];
        if (isTorch(s.name)) check(style.channelAndFlags & (kStyleFlagTorchUv << 8),"Wall torch needs sprite-local UVs");
        check(((style.channelAndFlags >> 20) & 15) == s.light && !isFullBlockShape(shape),
              "Decoration must retain its own emission level and non-full coverage");
    }
    // Coarsening a sparse attachment must preserve both the substrate and the shape
    // of a freestanding representative (including a state not derivable from its ID).
    auto section = airSection(0,0);
    section.materialPalette.insert(section.materialPalette.end(),{"minecraft:waterlily","minecraft:ladder"});
    section.materialShapes = {0,0,0,kLilyPadShape,ladderShape("east",0)};
    for (unsigned x=0; x<2; ++x) for (unsigned z=0; z<2; ++z)
        section.mainLayer[SubChunkSnapshot::blockIndex(x,0,z)] = 2;
    section.mainLayer[SubChunkSnapshot::blockIndex(0,1,0)] = 3;
    section.mainLayer[SubChunkSnapshot::blockIndex(2,1,0)] = 4;
    const auto leaf = ingestSections(leafKey(7,0,section),std::array<const SubChunkSnapshot*,1>{&section},1);
    const auto coarse = downsample(parentKey(leaf.key),std::array<const VoxelNode*,8>{&leaf},2);
    check(coarse.materialPalette[coarse.at(0,0,0).materialId] == "minecraft:water" &&
          coarse.at(1,0,0).shape == ladderShape("east",0),"Coarse water and freestanding ladder lost their silhouettes");
    const auto lily = colors.tinted("minecraft:waterlily","minecraft:plains");
    check(lily.textureTint[1] > lily.textureTint[0] && lily.textureTint[1] > lily.textureTint[2],
          "Vanilla lily pad texture needs its green tint");
}

void testEndPortalAndHopperRendering() {
    using namespace horizon::lod::v2;
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "horizon_portal_hopper_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "textures" / "blocks");
    const auto writeTga = [](const fs::path& path, int w, int h, auto pixel) {
        std::vector<std::uint8_t> bytes(18 + static_cast<std::size_t>(w) * h * 4, 0);
        bytes[2] = 2; // uncompressed true-color TGA
        bytes[12] = static_cast<std::uint8_t>(w & 255);
        bytes[13] = static_cast<std::uint8_t>(w >> 8);
        bytes[14] = static_cast<std::uint8_t>(h & 255);
        bytes[15] = static_cast<std::uint8_t>(h >> 8);
        bytes[16] = 32;
        bytes[17] = 0x28; // top-left origin, 8-bit alpha
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const auto [r, g, b, a] = pixel(x, y);
                const auto off = 18 + 4 * (static_cast<std::size_t>(y) * w + x);
                bytes[off + 0] = b;
                bytes[off + 1] = g;
                bytes[off + 2] = r;
                bytes[off + 3] = a;
            }
        }
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    // 16x17 oval icon with transparent corners (vanilla end_portal.png & end_gateway.png layout).
    writeTga(root / "textures" / "blocks" / "end_portal.tga", 16, 17, [](int x, int y) {
        const bool corner = (y < 3 || y >= 14) && (x < 4 || x >= 12);
        return std::array<std::uint8_t, 4>{10, 40, 50, corner ? std::uint8_t{0} : std::uint8_t{255}};
    });
    writeTga(root / "textures" / "blocks" / "end_gateway.tga", 16, 17, [](int x, int y) {
        const bool inside = x >= 3 && x < 13 && y >= 3 && y < 14;
        return std::array<std::uint8_t, 4>{12, 32, 64, inside ? std::uint8_t{255} : std::uint8_t{0}};
    });
    // 16x16 hopper_top with 10x10 transparent hole in center, plus solid inside/outside.
    writeTga(root / "textures" / "blocks" / "hopper_top.tga", 16, 16, [](int x, int y) {
        const bool hole = x >= 3 && x < 13 && y >= 3 && y < 13;
        return std::array<std::uint8_t, 4>{90, 90, 95, hole ? std::uint8_t{0} : std::uint8_t{255}};
    });
    writeTga(root / "textures" / "blocks" / "hopper_inside.tga", 16, 16, [](int, int) {
        return std::array<std::uint8_t, 4>{35, 35, 38, 255};
    });
    writeTga(root / "textures" / "blocks" / "hopper_outside.tga", 16, 16, [](int, int) {
        return std::array<std::uint8_t, 4>{72, 72, 76, 255};
    });
    writeTga(root / "textures" / "blocks" / "endframe_side.tga", 16, 16, [](int, int y) {
        return std::array<std::uint8_t, 4>{70, 120, 100, y < 3 ? std::uint8_t{0} : std::uint8_t{255}};
    });
    writeTga(root / "textures" / "blocks" / "cauldron_top.tga", 16, 16, [](int x, int y) {
        const bool hole = x >= 3 && x < 13 && y >= 3 && y < 13;
        return std::array<std::uint8_t, 4>{60, 60, 64, hole ? std::uint8_t{0} : std::uint8_t{255}};
    });
    writeTga(root / "textures" / "blocks" / "cauldron_inner.tga", 16, 16, [](int, int) {
        return std::array<std::uint8_t, 4>{30, 30, 32, 255};
    });
    std::ofstream(root / "textures" / "terrain_texture.json") << R"({"texture_data":{
        "end_portal":{"textures":"textures/blocks/end_portal"},
        "end_gateway":{"textures":"textures/blocks/end_gateway"},
        "hopper_top":{"textures":"textures/blocks/hopper_top"},
        "hopper_inside":{"textures":"textures/blocks/hopper_inside"},
        "hopper_outside":{"textures":"textures/blocks/hopper_outside"},
        "endframe_side":{"textures":"textures/blocks/endframe_side"},
        "cauldron_top":{"textures":"textures/blocks/cauldron_top"},
        "cauldron_bottom":{"textures":"textures/blocks/cauldron_top"},
        "cauldron_inner":{"textures":"textures/blocks/cauldron_inner"},
        "cauldron_side":{"textures":"textures/blocks/hopper_outside"}
    }})";
    std::ofstream(root / "blocks.json") << R"({
        "end_portal":{"textures":"end_portal"},
        "end_gateway":{"textures":"end_gateway"},
        "end_portal_frame":{"textures":{"up":"endframe_side","down":"endframe_side","side":"endframe_side"}},
        "hopper":{"textures":{"up":"hopper_top","down":"hopper_inside","side":"hopper_outside"}},
        "cauldron":{"textures":{"up":"cauldron_top","down":"cauldron_bottom","side":"cauldron_side"}}
    })";

    ColorLut colors;
    colors.loadResourcePack(root);
    for (const char* id : {"minecraft:end_portal", "minecraft:end_gateway", "minecraft:hopper",
                           "minecraft:end_portal_frame", "minecraft:cauldron"}) {
        const auto s = colors.lookup(id);
        check(std::ranges::all_of(s.faces, [](std::uint32_t f) { return f != 0 && (f & kFaceCutout) == 0; }),
              "End portal, gateway, hopper, frame and cauldron must stay opaque without kFaceCutout holes");
    }
    const auto hopperTopFace = colors.lookup("minecraft:hopper").faces[3] & 65535u;
    const auto& hopperTopMips = colors.atlas()->faces.at(hopperTopFace - 1);
    check(std::ranges::all_of(hopperTopMips, [](std::uint32_t px) { return (px >> 24) == 255; }),
          "Composited hopper top texture must have 100% opaque alpha across all mips");

    // Verify geometry: end_portal emits ONLY +Y face at y=11..12/16 (zero side/bottom quads),
    // hopper emits its 3-box tapered funnel with facing spout in Opaque, and frame is 13/16 tall.
    OwnedVoxelNode page;
    page.voxels.resize(kNodeVoxelCount);
    page.materialPalette = {"minecraft:air", "minecraft:end_portal", "minecraft:end_gateway",
                            "minecraft:hopper", "minecraft:end_portal_frame"};
    page.voxels[voxelIndex(4, 4, 4)] = {.materialId = 1, .shape = 0}; // end_portal (legacy shape=0 -> defaultShape)
    page.voxels[voxelIndex(8, 4, 4)] = {.materialId = 2, .shape = 0}; // end_gateway
    page.voxels[voxelIndex(12, 4, 4)] = {.materialId = 3, .shape = hopperShape(0)}; // hopper down
    page.voxels[voxelIndex(16, 4, 4)] = {.materialId = 3, .shape = hopperShape(5)}; // hopper east (+X)
    page.voxels[voxelIndex(20, 4, 4)] = {.materialId = 4, .shape = 0}; // end_portal_frame
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(page.view(), colors, styles);
    check(mesh.channels[static_cast<unsigned>(MaterialChannel::Cutout)].empty(),
          "None of end_portal, end_gateway, hopper or end_portal_frame may enter Cutout channel");

    unsigned portalQuads = 0;
    for (auto quad : mesh.channels[static_cast<unsigned>(MaterialChannel::Opaque)]) {
        const auto q = unpackQuad(quad);
        if (q.x == 4 && q.y == 4 && q.z == 4) {
            ++portalQuads;
            check(q.face == FaceDir::PosY && styles.entries()[q.styleId].boxMinMax == packBoxSixteenths(0, 11, 0, 16, 12, 16),
                  "end_portal must emit only its +Y top face at y=12/16");
        }
    }
    check(portalQuads == 1, "Isolated end_portal must emit exactly 1 quad (top face only, zero side/bottom faces)");
    check(boxesAt(mesh, styles, 8, 4, 4, MaterialChannel::Opaque) == BoxSet{packBoxSixteenths(0, 0, 0, 16, 16, 16)},
          "end_gateway must remain a solid full cube");
    check(boxesAt(mesh, styles, 12, 4, 4, MaterialChannel::Opaque) == BoxSet{
              packBoxSixteenths(0, 10, 0, 16, 16, 16),
              packBoxSixteenths(4, 4, 4, 12, 10, 12),
              packBoxSixteenths(6, 0, 6, 10, 4, 10)},
          "Downward hopper must emit 3-box tapered funnel");
    check(boxesAt(mesh, styles, 16, 4, 4, MaterialChannel::Opaque) == BoxSet{
              packBoxSixteenths(0, 10, 0, 16, 16, 16),
              packBoxSixteenths(4, 4, 4, 12, 10, 12),
              packBoxSixteenths(12, 4, 6, 16, 8, 10)},
          "East-facing hopper must orient its spout toward +X");
    check(boxesAt(mesh, styles, 20, 4, 4, MaterialChannel::Opaque) == BoxSet{packBoxSixteenths(0, 0, 0, 16, 13, 16)},
          "end_portal_frame must be 13/16 tall");
    fs::remove_all(root, ec);
    std::cout << "PASS end_portal (+Y only, opaque starry core), end_gateway, hopper funnel, frame and cauldron\n";
}

void testWallConnections() {
    using namespace horizon::lod::v2;
    OwnedVoxelNode page, east;
    page.materialPalette = {"minecraft:air","minecraft:cobblestone_wall","minecraft:stone","minecraft:oak_fence_gate"};
    east.materialPalette = page.materialPalette;
    page.voxels.resize(kNodeVoxelCount);
    east.voxels.resize(kNodeVoxelCount);
    const auto put = [&](unsigned x,unsigned y,unsigned z,std::uint16_t id,std::uint8_t shape=0) {
        page.voxels[voxelIndex(x,y,z)] = {.materialId=id,.shape=shape};
    };
    put(29,4,3,1); put(30,4,3,1); put(31,4,3,1);
    east.voxels[voxelIndex(0,4,3)].materialId=1;
    put(4,4,5,1); put(4,4,6,1); put(4,4,7,1); put(5,4,7,2);
    put(12,4,5,1); put(13,4,5,1); put(14,4,5,1); put(13,5,5,2);
    put(20,4,5,1); put(21,4,5,3,gateShape("south",0,false,true));
    put(20,4,10,1); put(21,4,10,3,gateShape("west",0,true,false));
    put(8,4,12,1); put(7,4,12,1); put(9,4,12,1); put(8,4,11,1); put(8,4,13,1);
    const auto next = east.view();
    std::array<const VoxelNodeView*,6> neighbors{};
    neighbors[1] = &next;
    page.neighborState[1] = BoundaryState::Occupied;
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(page.view(neighbors),ColorLut{},styles);
    const auto post = packBoxSixteenths(4,0,4,12,16,12);
    const auto west = packBoxSixteenths(0,0,5,4,14,11), right = packBoxSixteenths(12,0,5,16,14,11);
    const auto north = packBoxSixteenths(5,0,0,11,14,4), south = packBoxSixteenths(5,0,12,11,14,16);
    const auto parts = [&](int x,int z){return boxesAt(mesh,styles,x,4,z);};
    const BoxSet straightX{packBoxSixteenths(0,0,5,16,14,11)};
    check(parts(30,3)==straightX && parts(31,3)==straightX,"Wall must connect straight across a node seam");
    check(parts(4,6)==BoxSet{packBoxSixteenths(5,0,0,11,14,16)},"Straight north/south wall omits post");
    check(parts(29,3)==BoxSet{post,right} && parts(4,7)==BoxSet{post,north,right},"Wall ends and corners keep posts");
    check(parts(13,5)==BoxSet{post,west,right},"A cap restores the central post on a straight wall");
    check(parts(20,5)==BoxSet{post,right} && parts(20,10)==BoxSet{post},"Only the joining axis connects to a gate");
    check(parts(8,12)==BoxSet{post,west,right,north,south},"Four-way wall junction keeps post and four arms");
}

void testGateStates() {
    using namespace horizon::lod::v2;
    OwnedVoxelNode page;
    page.materialPalette.emplace_back("minecraft:oak_fence_gate");
    page.voxels.resize(kNodeVoxelCount);
    for (unsigned bits=0; bits<16; ++bits) {
        page.voxels[voxelIndex(2+4*(bits&3),4,2+4*(bits>>2))] = {
            .materialId=1, .shape=gateShape("",bits&3,bits&4,bits&8)};
    }
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(page.view(),ColorLut{},styles);
    for (unsigned bits=0; bits<16; ++bits) {
        const auto parts = boxesAt(mesh,styles,2+4*(bits&3),4,2+4*(bits>>2));
        const unsigned dir=bits&3, drop=(bits&8)?3:0;
        const auto hinge = dir&1 ? packBoxSixteenths(7,5-drop,0,9,16-drop,2) :
                                   packBoxSixteenths(0,5-drop,7,2,16-drop,9);
        check(parts.contains(hinge),"Gate hinge orientation and in-wall height");
        if (bits&4) {
            const std::uint32_t openStiles[]{packBoxSixteenths(0,6-drop,13,2,15-drop,15),
                packBoxSixteenths(1,6-drop,0,3,15-drop,2),packBoxSixteenths(0,6-drop,1,2,15-drop,3),
                packBoxSixteenths(13,6-drop,0,15,15-drop,2)};
            check(parts.size()==8 && parts.contains(openStiles[dir]),"Open leaves swing to the selected side");
        } else {
            const auto rail = dir&1 ? packBoxSixteenths(7,6-drop,2,9,9-drop,14) :
                                      packBoxSixteenths(2,6-drop,7,14,9-drop,9);
            check(parts.size()==5 && parts.contains(rail),"Closed gate has two hinges, two rails and a center stile");
        }
    }
}

void testEnclosedSolidCoverage() {
    using namespace horizon::lod::v2;
    VoxelNode stone;
    stone.materialPalette.push_back("minecraft:stone");
    stone.palette = {{.materialId = 1}};
    std::array<VoxelNode, 6> adjacent;
    adjacent.fill(stone);
    NodeNeighbors halo;
    for (unsigned i = 0; i < adjacent.size(); ++i) halo.faces[i] = &adjacent[i];
    QuadStyleTable styles;
    const ColorLut colors;
    const auto enclosed = buildNodeQuadMesh(stone, halo, colors, styles);
    check(enclosed.enclosedSolid && !enclosed.knownEmpty && !enclosed.hasGeometry(),
          "Sealed solid is resolved without being classified as air");
    auto mixed = stone;
    mixed.materialPalette.push_back("minecraft:deepslate");
    mixed.palette.push_back({.materialId = 2});
    mixed.bits = 1;
    mixed.words.assign(kNodeVoxelCount / 64, 0xAAAAAAAAAAAAAAAAULL);
    const auto enclosedMixed = buildNodeQuadMesh(mixed, halo, colors, styles);
    check(enclosedMixed.enclosedSolid && !enclosedMixed.knownEmpty && !enclosedMixed.hasGeometry(),
          "A buried leaf with multiple rock types must not block fine coverage");

    auto open = stone;
    open.knownEmpty = true;
    halo.faces[0] = &open;
    const auto exposed = buildNodeQuadMesh(mixed, halo, colors, styles);
    check(exposed.hasGeometry() && !exposed.enclosedSolid,
          "The same mixed leaf must still draw an exposed wall or cave entrance");
    halo.faces[0] = &adjacent[0];

    mixed.palette[1].materialId = kUnknownMaterialId;
    const auto incomplete = buildNodeQuadMesh(mixed, halo, colors, styles);
    check(!incomplete.enclosedSolid && !incomplete.knownEmpty,
          "Unsampled cells in a buried leaf must not count as resolved coverage");

    halo.faces[0] = nullptr;
    const auto unknown = buildNodeQuadMesh(stone, halo, colors, styles);
    check(!unknown.enclosedSolid && !unknown.knownEmpty && !unknown.hasGeometry(),
          "An unknown neighbor must not prove sealed coverage");
}

void testCoarseContactFacesRestored() {
    using namespace horizon::lod::v2;
    const ColorLut colors;
    OwnedVoxelNode node;
    node.key = {42, 0, 3, 0, -1, 0};
    node.materialPalette.insert(node.materialPalette.end(), {"minecraft:stone", "minecraft:water"});
    node.voxels.resize(kNodeVoxelCount);
    const auto setStone = [&](int x, int y, int z, std::uint8_t shape) {
        auto& cell = node.voxels[voxelIndex(x, y, z)];
        cell.materialId = 1;
        cell.shape = shape;
    };
    constexpr auto lower = std::uint8_t{0x04};
    constexpr auto upper = std::uint8_t{0x48};
    setStone(2, 2, 2, lower);
    setStone(3, 2, 2, lower); // 对照原来的相接半砖网格。
    setStone(2, 2, 6, 0);
    setStone(3, 2, 6, lower); // Half-covered cliff: retain the full-height wall.
    setStone(2, 2, 10, lower);
    setStone(2, 3, 10, lower); // A gap remains; the facing horizontal faces are not touching.
    setStone(2, 2, 13, upper);
    setStone(2, 3, 13, lower); // Upper + lower slab touch at the cell plane.
    setStone(15, 2, 2, lower);
    setStone(16, 2, 2, lower); // Across a child octant: no new culling.
    setStone(2, 2, 17, lower);
    setStone(3, 2, 17, lower);
    node.voxels[voxelIndex(3, 2, 17)].extraMaterialId = 2;
    node.voxels[voxelIndex(1, 2, 2)].materialId = kUnknownMaterialId;

    const auto hasFace = [](const NodeQuadMesh& mesh, MaterialChannel channel, int x, int y, int z, FaceDir face) {
        return std::ranges::any_of(mesh.channels[static_cast<unsigned>(channel)], [&](CompactQuad packed) {
            const auto q = unpackQuad(packed);
            return q.x == x && q.y == y && q.z == z && q.face == face;
        });
    };
    QuadStyleTable styles;
    const auto incomplete = buildNodeQuadMesh(node.view(), colors, styles);
    check(incomplete.hasGeometry() && incomplete.hasUnobservedBoundary,
          "A nonempty mesh with missing boundary samples must carry that information");
    node.voxels[voxelIndex(1, 2, 2)].materialId = kAirMaterialId;
    check(!buildNodeQuadMesh(node.view(), colors, styles).hasUnobservedBoundary,
          "A known-air update must clear the boundary flag when remeshed");
    node.voxels[voxelIndex(1, 2, 2)].materialId = kUnknownMaterialId;
    const auto coarse = buildNodeQuadMesh(node.view(), colors, styles, {.emitUnobservedBoundaries = true});
    constexpr auto opaque = MaterialChannel::Opaque;
    check(hasFace(coarse, opaque, 2, 2, 2, FaceDir::PosX) && hasFace(coarse, opaque, 3, 2, 2, FaceDir::NegX),
          "coarse adjacent slabs retain the original contact faces");
    check(hasFace(coarse, opaque, 2, 2, 6, FaceDir::PosX) && hasFace(coarse, opaque, 3, 2, 2, FaceDir::PosX) &&
          hasFace(coarse, opaque, 2, 2, 2, FaceDir::NegX),
          "partly exposed cliff and faces toward dark air or unresolved cells remain");
    check(hasFace(coarse, opaque, 2, 2, 10, FaceDir::PosY) && hasFace(coarse, opaque, 2, 3, 10, FaceDir::NegY) &&
          hasFace(coarse, opaque, 2, 2, 13, FaceDir::PosY) && hasFace(coarse, opaque, 2, 3, 13, FaceDir::NegY),
          "coarse slabs retain both separated and touching vertical faces");
    check(hasFace(coarse, opaque, 15, 2, 2, FaceDir::PosX) && hasFace(coarse, opaque, 16, 2, 2, FaceDir::NegX),
          "new culling does not cross child octants");
    check(hasFace(coarse, opaque, 2, 2, 17, FaceDir::PosX) && hasFace(coarse, opaque, 3, 2, 17, FaceDir::NegX) &&
          hasFace(coarse, MaterialChannel::Water, 3, 2, 17, FaceDir::PosY), "waterlogged geometry is unchanged");

    node.key.lod = 0;
    const auto fine = buildNodeQuadMesh(node.view(), colors, styles);
    check(hasFace(fine, opaque, 2, 2, 2, FaceDir::PosX) && hasFace(fine, opaque, 3, 2, 2, FaceDir::NegX),
          "leaf meshing is unchanged");

    // The live path uses palette-compressed cells, including the incomplete-coverage bit.
    VoxelNode packed;
    packed.key = coarse.key;
    packed.materialPalette.push_back("minecraft:stone");
    packed.palette = {{.materialId = 0}, {.materialId = 1, .shape = lower},
                      {.materialId = 1, .shape = lower, .partial = true}};
    packed.bits = 2;
    packed.words.resize(kNodeVoxelCount / 32);
    const auto setIndex = [&](int x, int y, int z, std::uint64_t index) {
        const auto i = voxelIndex(x,y,z);
        packed.words[i / 32] |= index << (2 * (i % 32));
    };
    setIndex(2, 2, 2, 1);
    setIndex(3, 2, 2, 1);
    setIndex(2, 2, 6, 1);
    setIndex(3, 2, 6, 2);
    const auto compressed = buildNodeQuadMesh(packed, NodeNeighbors{}, colors, styles);
    check(hasFace(compressed, opaque, 2, 2, 2, FaceDir::PosX) &&
          hasFace(compressed, opaque, 2, 2, 6, FaceDir::PosX) && hasFace(compressed, opaque, 3, 2, 6, FaceDir::NegX),
          "packed coarse slabs retain contact faces with or without partial coverage");

    // 面八分区遗漏会让粗页谎称没有覆盖（重复绘制），误标则让它挡住细页（露空）。
    // 这里只用整数格坐标推导“该面所在子区”，与生产端按扩展顶点算出的掩码独立。
    const auto minimumOctant = [](const NodeQuadMesh& mesh) {
        unsigned mask = 0;
        for (const auto& channel : mesh.channels) {
            for (const auto packedQuad : channel) {
                const auto q = unpackQuad(packedQuad);
                mask |= 1u << ((q.x >= 16 ? 1u : 0u) | (q.y >= 16 ? 2u : 0u) | (q.z >= 16 ? 4u : 0u));
            }
        }
        return mask;
    };
    const auto coarseMinimum = minimumOctant(coarse);
    check(coarseMinimum != 0 && (coarse.faceOctants & coarseMinimum) == coarseMinimum,
          "A coarse page must mark every octant that its own quads occupy");
    check(coarse.faceOctants != 0xff, "Local coarse geometry must not claim the whole node");
    check(fine.faceOctants == 0, "Leaf pages carry no sub-octant coverage");
    // 方向面分桶 + 逐簇绘制的前提：每个四边形恰好落在一个 (faceBucket, octant) 桶里，区间首尾相接、覆盖整个通道。
    check(coarse.faceBucketed && fine.faceBucketed, "Mesher must produce face-bucketed pages");
    for (std::size_t channel = 0; channel < coarse.channels.size(); ++channel) {
        const auto& faceStarts = coarse.faceQuadStarts[channel];
        const auto& subStarts = coarse.octantFaceQuadStarts[channel];
        check(faceStarts[0] == 0 && faceStarts[NodeQuadMesh::kFaceBucketCount] == coarse.channels[channel].size(),
              "面桶区间必须覆盖整个通道");
        check(subStarts[0] == 0 && subStarts[NodeQuadMesh::kFaceBucketCount * 8U] == coarse.channels[channel].size(),
              "混合 (面桶, 簇) 区间必须覆盖整个通道");
        for (unsigned b = 0; b < NodeQuadMesh::kFaceBucketCount; ++b) {
            check(faceStarts[b] == subStarts[b * 8U], "面桶起点必须与该面第 0 簇对齐");
            for (unsigned oct = 0; oct < 8; ++oct) {
                const unsigned idx = b * 8U + oct;
                check(subStarts[idx] <= subStarts[idx + 1], "簇区间必须单调");
                for (std::uint32_t i = subStarts[idx]; i < subStarts[idx + 1]; ++i) {
                    const auto q = unpackQuad(coarse.channels[channel][i]);
                    const unsigned expectedOct = (q.x >= 16 ? 1U : 0U) | (q.y >= 16 ? 2U : 0U) | (q.z >= 16 ? 4U : 0U);
                    check(expectedOct == oct, "簇内四边形必须归在同一八分区");
                    if (channel != static_cast<std::size_t>(MaterialChannel::Cutout) && b < 6) {
                        check(static_cast<unsigned>(q.face) == b, "方向面桶内四边形必须朝向一致");
                    }
                }
            }
        }
    }
    for (std::size_t channel = 0; channel < fine.channels.size(); ++channel) {
        const auto& faceStarts = fine.faceQuadStarts[channel];
        check(faceStarts[0] == 0 && faceStarts[NodeQuadMesh::kFaceBucketCount] == fine.channels[channel].size(),
              "叶页面桶区间必须覆盖整个通道");
        for (unsigned b = 0; b < NodeQuadMesh::kFaceBucketCount; ++b) {
            check(faceStarts[b] <= faceStarts[b + 1], "叶页面桶区间必须单调");
        }
    }
    std::uint64_t leafQuads = 0;
    for (const auto& starts : fine.octantQuadStarts) leafQuads += starts[8];
    check(leafQuads == 0, "叶页不参与簇划分");
}

} // namespace

static void testInvisibleTechnicalBlocks() {
    using namespace horizon::lod;
    using namespace horizon::lod::v2;
    ColorLut colors;
    colors.replaceOverrides({
        {"minecraft:barrier", MaterialStyle{{1, 0, 0}, {1, 0, 0}, SpanFlags::Opaque, 1.0F}},
        {"minecraft:structure_void", MaterialStyle{{0, 1, 0}, {0, 1, 0}, SpanFlags::Opaque, 1.0F}},
        {"minecraft:light_block_15", MaterialStyle{{1, 1, 0}, {1, 1, 0}, SpanFlags::Opaque, 1.0F}},
    });
    for (std::string_view name : {
             "minecraft:barrier", "minecraft:structure_void", "minecraft:invisible_bedrock",
             "minecraft:light_block", "minecraft:light_block_0", "minecraft:light_block_1",
             "minecraft:light_block_15", "minecraft:moving_block", "minecraft:movingBlock",
             "minecraft:piston_arm_collision", "minecraft:sticky_piston_arm_collision"}) {
        check(colors.lookup(name).surface == SpanFlags::None,
              "Invisible technical block must stay hidden even with overrides");
    }
    check(colors.lookup("minecraft:border_block").surface != SpanFlags::None,
          "Visible border_block must not be hidden");
    check(colors.emission("minecraft:light_block_0") == 0 &&
              colors.emission("minecraft:light_block_7") == 7 &&
              colors.emission("minecraft:light_block_15") == 15 &&
              colors.emission("minecraft:light_block_16") == 0,
          "Bedrock light_block_1..15 emission levels must parse cleanly");

    // Invisible blocks produce zero quads, waterlogged barriers emit water, and light_block_15 still lights neighbors.
    OwnedVoxelNode page;
    page.voxels.resize(kNodeVoxelCount);
    page.materialPalette = {
        "minecraft:air", "minecraft:barrier", "minecraft:structure_void",
        "minecraft:invisible_bedrock", "minecraft:light_block_15", "minecraft:stone", "minecraft:water"};
    page.voxels[voxelIndex(4, 4, 4)].materialId = 1;
    page.voxels[voxelIndex(6, 4, 4)].materialId = 2;
    page.voxels[voxelIndex(8, 4, 4)].materialId = 3;
    page.voxels[voxelIndex(10, 4, 4)].materialId = 4;
    page.voxels[voxelIndex(11, 4, 4)].materialId = 5; // stone beside light_block_15
    auto& wetBarrier = page.voxels[voxelIndex(14, 4, 4)];
    wetBarrier.materialId = 1;
    wetBarrier.extraMaterialId = 6;
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(page.view(), colors, styles);
    check(mesh.channels[unsigned(MaterialChannel::Opaque)].size() == 6,
          "Only the single stone block should emit opaque faces");
    check(mesh.channels[unsigned(MaterialChannel::Water)].size() == 6,
          "Waterlogged barrier should emit seamless water faces");
    check(mesh.channels[unsigned(MaterialChannel::Cutout)].empty() &&
              mesh.channels[unsigned(MaterialChannel::Translucent)].empty(),
          "Invisible technical blocks must not emit cutout or translucent faces");
    const bool litStoneFace = std::ranges::any_of(mesh.channels[0], [&](CompactQuad packed) {
        const auto q = unpackQuad(packed);
        return q.x == 11 && q.y == 4 && q.z == 4 && q.face == FaceDir::NegX && q.blockLight == 15;
    });
    check(litStoneFace, "light_block_15 must stay invisible while still illuminating adjacent faces");

    // Downsampling must not let barriers or light blocks above terrain punch holes in coarse LODs.
    SubChunkSnapshot section;
    section.materialPalette = {"minecraft:air", "minecraft:grass_block", "minecraft:barrier", "minecraft:light_block_15", "minecraft:water"};
    section.mainLayer.fill(0);
    section.extraLayer.emplace();
    section.extraLayer->fill(0);
    for (unsigned z = 0; z < 4; ++z) for (unsigned x = 0; x < 4; ++x) {
        section.mainLayer[SubChunkSnapshot::blockIndex(x, 0, z)] = 1; // grass
        section.mainLayer[SubChunkSnapshot::blockIndex(x, 1, z)] = (x < 2) ? 2 : 3; // barrier & light_block_15 on top
        section.blockLight[SubChunkSnapshot::blockIndex(x, 1, z)] = (x < 2) ? 0 : 15;
    }
    for (unsigned z = 8; z < 10; ++z) for (unsigned x = 8; x < 10; ++x) {
        section.mainLayer[SubChunkSnapshot::blockIndex(x, 0, z)] = 2;
        (*section.extraLayer)[SubChunkSnapshot::blockIndex(x, 0, z)] = 4;
        section.mainLayer[SubChunkSnapshot::blockIndex(x, 1, z)] = 2;
        (*section.extraLayer)[SubChunkSnapshot::blockIndex(x, 1, z)] = 4;
    }
    const auto leaf = ingestSections(leafKey(1, 0, section), std::array<const SubChunkSnapshot*, 1>{&section}, 1);
    std::array<const VoxelNode*, 8> children{};
    children[0] = &leaf;
    const auto coarse = downsample(parentKey(leaf.key), children, 2);
    const auto& groundCell = coarse.at(0, 0, 0);
    check(coarse.materialPalette.at(groundCell.materialId) == "minecraft:grass_block",
          "Barriers above grass must not replace terrain at coarse LOD");
    const auto& litGroundCell = coarse.at(1, 0, 0);
    check(coarse.materialPalette.at(litGroundCell.materialId) == "minecraft:grass_block" &&
              litGroundCell.blockLight == 15,
          "light_block_15 above grass must preserve terrain and propagate blockLight at coarse LOD");
    const auto& wetCell = coarse.at(4, 0, 4);
    check(coarse.materialPalette.at(wetCell.materialId) == "minecraft:water" &&
              wetCell.extraMaterialId == kAirMaterialId,
          "Waterlogged barriers must promote to plain water at coarse LOD");

    // Uniform barrier leaf should collapse to knownEmpty at LOD 1.
    SubChunkSnapshot barrierOnly;
    barrierOnly.materialPalette = {"minecraft:air", "minecraft:barrier"};
    barrierOnly.mainLayer.fill(1);
    const auto uniformLeaf = ingestSections(leafKey(1, 0, barrierOnly), std::array<const SubChunkSnapshot*, 1>{&barrierOnly}, 1);
    std::array<const VoxelNode*, 8> uniformChildren{};
    uniformChildren[0] = &uniformLeaf;
    const auto uniformCoarse = downsample(parentKey(uniformLeaf.key), uniformChildren, 2);
    check(uniformCoarse.at(0, 0, 0).coverage() == Coverage::KnownAir,
          "Uniform barrier octant must downsample to known air");
}

static void testLayerCoverageAndWaterDepth() {
    using namespace horizon::lod::v2;
    const horizon::lod::ColorLut colors;
    OwnedVoxelNode page;
    page.voxels.resize(kNodeVoxelCount);
    page.materialPalette = {"minecraft:air", "minecraft:grass_block", "minecraft:oak_slab", "minecraft:water"};
    for (unsigned x : {2u, 6u}) {
        page.voxels[voxelIndex(x, 1, 3)].materialId = 1;
        auto& slab = page.voxels[voxelIndex(x, 2, 3)];
        slab.materialId = 2;
        slab.shape = verticalShape("minecraft:oak_slab", x == 6, 0);
    }
    for (unsigned depth = 1; depth <= 9; ++depth)
        for (unsigned i = 0; i < depth; ++i)
            page.voxels[voxelIndex(depth * 2, 16 - i, 8)].materialId = 3;
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(page.view(), colors, styles);
    const auto grassTop = [&](unsigned x) {
        return std::ranges::any_of(mesh.channels[0], [&](CompactQuad packed) {
            const auto q = unpackQuad(packed);
            return q.x == x && q.y == 1 && q.z == 3 && q.face == FaceDir::PosY;
        });
    };
    check(!grassTop(2) && grassTop(6), "Bottom slab seals grass, elevated slab preserves the visible top");
    std::array<unsigned, 9> depths{};
    for (auto packed : mesh.channels[unsigned(MaterialChannel::Water)]) {
        const auto q = unpackQuad(packed);
        if (q.face == FaceDir::PosY)
            depths.at(q.x / 2 - 1) = (packed.hi >> 20) & 255u;
    }
    check(depths == std::array<unsigned, 9>{1,2,3,4,6,6,8,8,12}, "Shallow water stays exact and deep water merges by band");
}

static void meshBenchmark(bool verify) {
    using namespace horizon::lod::v2;
    const horizon::lod::ColorLut colors;
    for (std::string_view name : {"snow_layer", "oak_slab", "oak_leaves", "water"}) {
        for (const unsigned lod : {0u, 1u, 2u}) {
            OwnedVoxelNode node;
            node.key.lod = static_cast<uint8_t>(lod);
            node.materialPalette.push_back("minecraft:" + std::string(name));
            node.voxels.resize(kNodeVoxelCount);
            for (unsigned z = 0; z < 32; ++z) for (unsigned x = 0; x < 32; ++x) {
                const unsigned depth = name == "water" ? 1 + (x+z) % 16 : name == "oak_leaves" ? 12 : 1;
                for (unsigned d = 0; d < depth; ++d) {
                    auto& cell = node.voxels[voxelIndex(x,16-d,z)];
                    cell.materialId = 1;
                    cell.skyLight = 15;
                }
            }
            std::vector<double> samples;
            std::size_t count{};
            for (int run = 0; run < (verify ? 1 : 7); ++run) {
                QuadStyleTable styles;
                const auto start = std::chrono::steady_clock::now();
                count = buildNodeQuadMesh(node.view(),colors,styles).totalQuads();
                samples.push_back(std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count());
            }
            if (!verify) {
                std::ranges::sort(samples);
                std::cout << name << " " << lod << " " << count << " " << samples[samples.size()/2] << std::endl;
            } else if (lod == 0 && (name == "snow_layer" || name == "oak_slab")) {
                check(count == 6, "Flat fractional slab must have exactly six merged exterior faces");
            } else if (name == "oak_leaves") {
                check(count < 200, "Interior foliage is removed at every LOD");
            }
        }
    }
}

static void testNeighborLightSlices() {
    using namespace horizon::lod::v2;
    const ColorLut colors;
    const auto material = "minecraft:glowstone";
    check(colors.emission(material) == 15, "Light slice fixture needs an emission-15 block");
    for (unsigned lod = 0; lod < 4; ++lod) for (unsigned face = 0; face < 6; ++face) {
        OwnedVoxelNode center, neighbor;
        center.key.lod = neighbor.key.lod = static_cast<std::uint8_t>(lod);
        center.materialPalette.push_back("minecraft:stone");
        neighbor.materialPalette.push_back(material);
        center.voxels.resize(kNodeVoxelCount);
        neighbor.voxels.resize(kNodeVoxelCount);
        const auto axis = face / 2;
        const bool positive = (face & 1) != 0;
        std::array<unsigned, 3> rock{16, 16, 16}, lamp = rock;
        rock[axis] = positive ? 31 : 0;
        center.voxels[voxelIndex(rock[0], rock[1], rock[2])].materialId = 1;
        auto neighborView = neighbor.view();
        std::array<const VoxelNodeView*, 6> neighbors{};
        neighbors[face] = &neighborView;
        const unsigned step = 1u << lod;
        const unsigned depth = (15 + step - 1) / step;
        for (const unsigned distance : {1u, depth - 1, depth}) {
            lamp[axis] = positive ? distance : 31 - distance;
            auto& voxel = neighbor.voxels[voxelIndex(lamp[0], lamp[1], lamp[2])];
            voxel.materialId = 1;
            QuadStyleTable styles;
            const auto mesh = buildNodeQuadMesh(center.view(neighbors), colors, styles);
            voxel.materialId = 0;
            const auto& opaque = mesh.channels[unsigned(MaterialChannel::Opaque)];
            const auto quad = std::ranges::find_if(opaque, [&](CompactQuad q) { return unsigned(unpackQuad(q).face) == face; });
            check(quad != opaque.end(), "Boundary test stone must expose the facing quad");
            unsigned expected = distance < depth ? 15 - distance * step : 0;
            if (lod == 2) expected = (expected + 1) & ~1u;
            if (lod == 3) expected = (expected + 2) & ~3u;
            check(unpackQuad(*quad).blockLight == expected,
                  "Boundary light must match the original reach and quantization for this face and LOD");
        }
    }
    std::cout << "PASS neighbor light slice reach on all faces at LOD0-3\n";
}

static void testNativeLightAgainstThinWall() {
    using namespace horizon::lod::v2;
    const ColorLut colors;
    for (unsigned lod = 0; lod < 4; ++lod) {
        OwnedVoxelNode node;
        node.key.lod = static_cast<std::uint8_t>(lod);
        node.materialPalette.insert(node.materialPalette.end(),
            {"minecraft:stone", "minecraft:grass_block", "minecraft:glowstone", "minecraft:torch"});
        node.voxels.resize(kNodeVoxelCount);
        const auto set = [&](unsigned x, unsigned y, unsigned z, std::uint16_t id, bool lit) {
            auto& cell = node.voxels[voxelIndex(x, y, z)];
            cell.materialId = id;
            cell.skyLight = lit ? 15 : 0;
            cell.blockLight = lit ? 15 : 0;
        };
        for (unsigned y = 0; y < 32; ++y) for (unsigned z = 0; z < 32; ++z) {
            set(16, y, z, 1, false);
            for (unsigned x = 0; x < 16; ++x) set(x, y, z, 0, true);
        }
        // Leave native zeroes on the terrain and source. The sampled air carries both light channels.
        set(7, 10, 8, 2, false);
        set(10, 10, 8, 3, false);
        set(14, 10, 10, 4, false);
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(node.view(), colors, styles);
        unsigned exterior{}, interior{};
        bool grass = false, lamp = false;
        for (const auto packed : mesh.channels[unsigned(MaterialChannel::Opaque)]) {
            const auto q = unpackQuad(packed);
            if (q.x == 16 && q.face == FaceDir::NegX) {
                check(q.skyLight == 15 && q.blockLight == 15, "Exterior wall keeps native daylight and block light");
                ++exterior;
            }
            if (q.x == 16 && q.face == FaceDir::PosX) {
                check(q.skyLight == 0 && q.blockLight == 0, "A one-cell opaque wall does not pass either light channel");
                ++interior;
            }
            if (q.face == FaceDir::PosY && q.y == 10 && q.z == 8 && (q.x == 7 || q.x == 10)) {
                check(q.skyLight == 15 && q.blockLight == 15, "Exterior grass and light sources retain full brightness at LOD0-3");
                if (q.x == 7) grass = true;
                else lamp = true;
            }
        }
        check(exterior && interior && grass && lamp, "Native light fixture includes both sides and both exterior materials");
    }

    // An all-air neighbor can carry sunlight or darkness across a packed node
    // boundary even when it has no geometry of its own.
    VoxelNode wall, light, dark;
    wall.materialPalette.push_back("minecraft:stone");
    wall.palette[0].materialId = 1;
    light.knownEmpty = dark.knownEmpty = true;
    light.palette[0] = {0, 0, 0, 0, 0, 15, 15};
    dark.palette[0] = {0, 0, 0, 0, 0, 0, 0};
    NodeNeighbors halo;
    halo.faces[0] = &dark;
    halo.faces[1] = &light;
    for (unsigned lod = 0; lod < 4; ++lod) {
        wall.key.lod = light.key.lod = dark.key.lod = static_cast<std::uint8_t>(lod);
        QuadStyleTable styles;
        const auto mesh = buildNodeQuadMesh(wall, halo, colors, styles);
        unsigned lit = 0, unlit = 0;
        for (const auto packed : mesh.channels[unsigned(MaterialChannel::Opaque)]) {
            const auto q = unpackQuad(packed);
            if (q.face == FaceDir::NegX) {
                check(q.skyLight == 0 && q.blockLight == 0, "The dark all-air neighbor stays dark");
                ++unlit;
            } else if (q.face == FaceDir::PosX) {
                check(q.skyLight == 15 && q.blockLight == 15, "The lit all-air neighbor lights the exterior face");
                ++lit;
            }
        }
        check(lit && unlit, "The packed air halo fixture emits both test faces");
    }

    // The coarse sampler inherits the max light of the local samples even when
    // the winning opaque material originates in a zero-light solid cell.
    auto section = airSection(0, 0);
    for (unsigned z = 0; z < 16; ++z) for (unsigned x = 0; x < 16; ++x) {
        for (unsigned y = 0; y < 15; ++y) {
            const auto i = SubChunkSnapshot::blockIndex(x, y, z);
            section.mainLayer[i] = 1;
            section.skyLight[i] = 0;
        }
        section.blockLight[SubChunkSnapshot::blockIndex(x, 15, z)] = 15;
    }
    const std::array<const SubChunkSnapshot*, 1> input{&section};
    auto node = ingestSections(leafKey(13, 0, section), input, 1);
    for (unsigned lod = 1; lod < 4; ++lod) {
        const std::array<const VoxelNode*, 8> children{&node};
        node = downsample(parentKey(node.key), children, lod + 1);
        const auto surface = node.at(0, 15 >> lod, 0);
        check(surface.coverage() == Coverage::Occupied && surface.skyLight == 15 && surface.blockLight == 15,
              "Coarse surface keeps the exterior air light while retaining the solid representative");
    }
    std::cout << "PASS native one-cell wall isolates daylight and block light; exterior and coarse surfaces stay bright\n";
}

static void testStyleCacheGeneration() {
    using horizon::lod::v2::QuadStyleTable;
    const std::string material = "minecraft:stone";
    ColorLut colors;
    auto style = colors.lookup(material);
    style.faces[3] = 42;
    colors.replaceOverrides({{material, style}});
    QuadStyleTable first, second;
    const auto firstId = first.intern(material, "minecraft:plains", 0, colors);
    const auto cachedId = second.intern(material, "minecraft:plains", 0, colors);
    check(first.entries()[firstId].faceTextures[3] == 42 && second.entries()[cachedId].faceTextures[3] == 42,
          "Identical LUT generations can reuse their computed style in different tables");
    style.faces[3] = 43;
    colors.replaceOverrides({{material, style}});
    const auto changedId = second.intern(material, "minecraft:plains", 0, colors);
    check(second.entries()[changedId].faceTextures[3] == 43 && second.entries()[cachedId].faceTextures[3] == 42,
          "LUT mutation invalidates cached lookups without changing previously emitted styles");
    colors = ColorLut();
    const auto assignedId = second.intern(material, "minecraft:plains", 0, colors);
    check(second.entries()[assignedId].faceTextures[3] == colors.lookup(material).faces[3],
          "Assignment also invalidates the destination LUT's style cache");
    std::cout << "PASS mesh style cache generation and stable old indices\n";
}

static void hashResolvedQuads(const v2::NodeQuadMesh& mesh, const v2::QuadStyleTable& styles, std::uint64_t& hash) {
    const auto add = [&](std::uint32_t word) { hash = (hash ^ word) * 1099511628211ULL; };
    for (const auto& channel : mesh.channels) {
        add(static_cast<std::uint32_t>(channel.size()));
        for (const auto quad : channel) {
            const auto& style = styles.entries()[v2::unpackQuad(quad).styleId];
            // Keep every packed geometry, light and AO bit. Resolve mesh-local style IDs before comparing.
            add(quad.lo);
            add(quad.hi & ~0xffff0U);
            for (const auto face : style.faceTextures) add(face);
            add(style.boxMinMax);
            add(style.channelAndFlags);
            add(style.textureTintRgb);
            add(style.blockKey);
            for (const auto c : style.topColor) add(std::bit_cast<std::uint32_t>(c));
            for (const auto c : style.sideColor) add(std::bit_cast<std::uint32_t>(c));
        }
    }
}

static std::uint64_t greedyFixtureFingerprint() {
    using namespace horizon::lod::v2;
    const ColorLut colors;
    const std::vector<std::string> materials{"minecraft:air", "minecraft:stone", "minecraft:oak_slab",
        "minecraft:snow_layer", "minecraft:water", "minecraft:glass", "minecraft:oak_leaves", "minecraft:lava",
        "minecraft:glowstone", "minecraft:grass_block", "minecraft:short_grass", "minecraft:oak_stairs"};
    const std::vector<std::string> biomes{"minecraft:plains", "minecraft:swampland"};
    OwnedVoxelNode center;
    center.materialPalette = materials;
    center.biomePalette = biomes;
    center.voxels.resize(kNodeVoxelCount);
    const auto put = [&](unsigned x, unsigned y, unsigned z, unsigned material, unsigned shape = 0) {
        auto& cell = center.voxels[voxelIndex(x, y, z)];
        cell.materialId = static_cast<std::uint16_t>(material);
        cell.shape = static_cast<std::uint8_t>(shape);
        cell.skyLight = static_cast<std::uint8_t>(8 + (y & 7));
        // Grass uses the dense LUT fast path and the mixed boundary slow path.
        if (material == 9) cell.biomeId = x >= 20;
    };

    for (unsigned i = 0; i < 6; ++i) {
        std::array<unsigned, 3> pos{14, 14, 14};
        pos[i / 2] = i & 1 ? 31 : 0;
        const auto tangential = (i / 2 + 1) % 3;
        for (unsigned step = 0; step < 5; ++step) {
            put(pos[0], pos[1], pos[2], 1);
            ++pos[tangential];
        }
    }
    for (unsigned x = 3; x < 9; ++x) for (unsigned z = 3; z < 7; ++z) {
        put(x, 7, z, 2);
        put(x, 9, z, 3);
        put(x, 11, z, 4, 0xf0 | (z & 3));
        put(x, 13, z, 5);
        put(x, 16, z, 6);
    }
    const auto stairs = verticalShape("minecraft:oak_stairs", false, 0, 1);
    put(6, 19, 5, 10);
    put(9, 15, 7, 11, stairs);
    put(9, 15, 8, 11, stairs);
    put(11, 7, 11, 1);
    put(10, 8, 11, 1);
    put(10, 8, 10, 1);
    put(12, 8, 10, 1);
    put(1, 4, 1, 8);
    for (unsigned y = 9; y < 15; ++y)
        for (unsigned x = 15; x < 21; ++x)
            for (unsigned z = 20; z < 26; ++z) put(x, y, z, 7);
    for (unsigned x = 14; x < 28; ++x)
        for (unsigned z = 24; z < 30; ++z) put(x, 20, z, 9);

    center.neighborState.fill(BoundaryState::Occupied);
    const auto pack = [&](const OwnedVoxelNode& input) {
        std::array<SubChunkSnapshot, 8> sections;
        std::array<const SubChunkSnapshot*, 8> inputs{};
        for (unsigned i = 0; i < sections.size(); ++i) {
            auto& s = sections[i];
            inputs[i] = &s;
            s.chunkX = i & 1;
            s.sectionY = (i >> 1) & 1;
            s.chunkZ = i >> 2;
            s.materialPalette = materials;
            s.materialShapes.resize(materials.size());
            s.materialShapes[11] = stairs;
            s.biomePalette = biomes;
            for (unsigned y = 0; y < 16; ++y) for (unsigned z = 0; z < 16; ++z) for (unsigned x = 0; x < 16; ++x) {
                const auto& cell = input.voxels[voxelIndex(s.chunkX * 16 + x, s.sectionY * 16 + y, s.chunkZ * 16 + z)];
                const auto index = SubChunkSnapshot::blockIndex(x, y, z);
                s.mainLayer[index] = cell.materialId;
                s.skyLight[index] = cell.skyLight;
                s.blockLight[index] = cell.blockLight;
                s.biomeIds[z * 16 + x] = std::max(s.biomeIds[z * 16 + x], cell.biomeId);
            }
        }
        return ingestSections({}, inputs, 1);
    };
    auto packedCenter = pack(center);
    std::array<OwnedVoxelNode, 6> adjacent;
    std::array<VoxelNode, 6> packedAdjacent;
    std::array<VoxelNodeView, 6> views;
    std::array<const VoxelNodeView*, 6> viewHalos{};
    NodeNeighbors packedHalos;
    for (unsigned face = 0; face < 6; ++face) {
        auto& neighbor = adjacent[face];
        neighbor.materialPalette = materials;
        neighbor.biomePalette = biomes;
        neighbor.voxels.resize(kNodeVoxelCount);
        std::array<unsigned, 3> pos{14, 14, 14};
        pos[face / 2] = face & 1 ? 0 : 31;
        neighbor.voxels[voxelIndex(pos[0], pos[1], pos[2])].materialId = 1;
        pos[(face / 2 + 1) % 3] += 2;
        neighbor.voxels[voxelIndex(pos[0], pos[1], pos[2])].materialId = 8;
        packedAdjacent[face] = pack(neighbor);
        packedHalos.faces[face] = &packedAdjacent[face];
        views[face] = neighbor.view();
        viewHalos[face] = &views[face];
    }

    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned lod = 0; lod < 4; ++lod) {
        center.key.lod = packedCenter.key.lod = static_cast<std::uint8_t>(lod);
        for (unsigned face = 0; face < 6; ++face)
            views[face].key.lod = packedAdjacent[face].key.lod = static_cast<std::uint8_t>(lod);
        for (const bool packed : {false, true}) {
            QuadStyleTable styles;
            const auto mesh = packed ? buildNodeQuadMesh(packedCenter, packedHalos, colors, styles)
                                     : buildNodeQuadMesh(center.view(viewHalos), colors, styles);
            hashResolvedQuads(mesh, styles, hash);
            unsigned directions = 0;
            bool asymmetricAo = false;
            for (std::size_t pass = 0; pass < mesh.channels.size(); ++pass) {
                const auto& channel = mesh.channels[pass];
                if (lod < 2 || pass != unsigned(MaterialChannel::Cutout))
                    check(!channel.empty(), "Greedy reference covers the expected material pass");
                for (const auto quad : channel) {
                    const auto unpacked = unpackQuad(quad);
                    directions |= 1U << static_cast<unsigned>(unpacked.face);
                    const auto& ao = unpacked.cornerAo;
                    asymmetricAo |= pass == 0 && ao[0] + ao[3] != ao[1] + ao[2];
                }
            }
            check(directions == 63, "Greedy reference fixture exposes all six face directions");
            // Coarse LODs quantize AO. The near-field fixture still needs an asymmetric corner.
            if (lod == 0) check(asymmetricAo, "Greedy reference fixture must exercise AO-selected diagonals");
        }
    }
    return hash;
}

static void testUntintedStyleDeduplication() {
    using namespace horizon::lod::v2;
    const ColorLut colors;
    QuadStyleTable styles;
    const auto first = styles.intern("minecraft:stone", "minecraft:plains", 0, colors);
    const auto version = styles.version();
    for (const auto biome : {"minecraft:swampland", "minecraft:desert", "minecraft:taiga"})
        check(styles.intern("minecraft:stone", biome, 0, colors) == first &&
              styles.entries().size() == 2 && styles.version() == version,
              "Identical raw styles across biomes share an ID and keep the table version");

    OwnedVoxelNode node;
    node.materialPalette.push_back("minecraft:stone");
    node.biomePalette = {"minecraft:plains", "minecraft:swampland", "minecraft:desert"};
    node.voxels.resize(kNodeVoxelCount);
    for (unsigned x = 10; x < 16; ++x)
        for (unsigned z = 12; z < 15; ++z) {
            auto& cell = node.voxels[voxelIndex(x, 11, z)];
            cell.materialId = 1;
            cell.biomeId = (x - 10) / 2;
            cell.skyLight = 15;
        }
    const auto mesh = buildNodeQuadMesh(node.view(), colors, styles);
    unsigned top = 0;
    for (auto quad : mesh.channels[unsigned(MaterialChannel::Opaque)]) {
        const auto q = unpackQuad(quad);
        if (q.face != FaceDir::PosY) continue;
        check(q.x == 10 && q.y == 11 && q.z == 12 && q.width == 3 && q.height == 6 && q.styleId == first,
              "Untinted stone merges across both biome boundaries");
        ++top;
    }
    check(top == 1, "One greedy quad covers the entire stone top");
    std::cout << "PASS untinted style ID/version reuse and greedy merging across three biomes\n";
}

static void testPackedVoxelWorkspace() {
    using namespace horizon::lod::v2;
    auto section = airSection(0, 0);
    for (unsigned id = 0; id < 135; ++id)
        section.materialPalette.push_back("test:voxel_" + std::to_string(id));
    for (unsigned i = 0; i < section.mainLayer.size(); ++i) {
        section.mainLayer[i] = static_cast<std::uint16_t>(1 + i % (section.materialPalette.size() - 1));
        section.blockLight[i] = static_cast<std::uint8_t>((i / 64) & 15);
    }
    const std::array<const SubChunkSnapshot*, 1> sections{&section};
    const NodeKey key = leafKey(17, -1, section);
    const auto leaf = ingestSections(key, sections, 1);
    check(leaf.bits > 8 && 64 % leaf.bits != 0, "Fixture crosses packed word boundaries");
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned z = 0; z < 16; ++z)
            for (unsigned x = 0; x < 16; ++x) {
                const auto i = SubChunkSnapshot::blockIndex(x, y, z);
                const auto v = leaf.at(x, y, z);
                check(leaf.materialPalette[v.materialId] == section.materialPalette[section.mainLayer[i]] &&
                      v.blockLight == section.blockLight[i], "Flat packing preserves voxel IDs and light");
            }
    const NodeKey parent = parentKey(key);
    const std::array<const VoxelNode*, 8> children{&leaf};
    const auto coarse = downsample(parent, children, 2);
    auto malformed = leaf;
    malformed.words.pop_back();
    bool rejected = false;
    try {
        (void)downsample(parent, {&malformed}, 3);
    } catch (const std::out_of_range&) {
        rejected = true;
    }
    check(rejected, "Packed child is length-checked before reduction");
    const auto retried = downsample(parent, children, 4);
    const auto reused = downsample(parent, {}, 5, &coarse);
    for (const auto* result : {&retried, &reused})
        check(result->childMask == coarse.childMask && result->materialPalette == coarse.materialPalette &&
              result->biomePalette == coarse.biomePalette && result->palette == coarse.palette &&
              result->bits == coarse.bits && result->words == coarse.words,
              "Workspace reuse and an interrupted unpack preserve byte-stable coarse palettes and words");
    std::cout << "PASS packed voxel word crossings, invalid input and deterministic coarse rebuild\n";
}

static void testResourcePackWinners() {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("horizon-pack-winner-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{root};
    const auto base = root / "base", overlay = root / "overlay", behavior = root / "behavior";
    fs::create_directories(behavior / "blocks");
    std::ofstream(behavior / "blocks" / "half.json") << R"({"minecraft:block":{"description":{"identifier":"qa:half"},
        "components":{"minecraft:geometry":"minecraft:geometry.full_block","minecraft:transformation":{"scale":[1,0.5,1]},
          "minecraft:material_instances":{"*":{"texture":"used"}}}}})";
    const auto archiveDir = base / "__brarchive" / "textures";
    fs::create_directories(base / "textures");
    fs::create_directories(archiveDir);
    fs::create_directories(overlay / "textures" / "blocks");
    std::ofstream(base / "blocks.json") << R"({"stone":{"textures":"used"},"dirt":{"textures":"alias"}})";
    std::ofstream(base / "textures" / "terrain_texture.json") << R"({"texture_data":{
        "used":{"textures":"textures/blocks/used"},"alias":{"textures":"textures/blocks/used"},
        "unreferenced":{"textures":"textures/blocks/unused"}}})";
    const auto tga = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        return std::array<std::uint8_t, 22>{0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 32, 40, b, g, r, 255};
    };
    const auto red = tga(255, 0, 0), green = tga(0, 255, 0);
    constexpr std::size_t archiveIndex = 16 + 2 * 256;
    std::vector<std::uint8_t> archive(archiveIndex + 2 * red.size());
    const auto write32 = [&](unsigned offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) archive[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    write32(0, 0xb125277d);
    write32(4, 0x267052a0);
    write32(8, 2);
    write32(12, 1);
    for (const auto& [i, name] : {std::pair{0U, std::string_view{"used.tga"}}, {1U, std::string_view{"unused.tga"}}}) {
        const auto offset = 16 + 256 * i;
        archive[offset] = static_cast<std::uint8_t>(name.size());
        std::ranges::copy(name, archive.begin() + offset + 1);
        write32(offset + 248, static_cast<std::uint32_t>(i * red.size()));
        write32(offset + 252, static_cast<std::uint32_t>(red.size()));
        std::ranges::copy(red, archive.begin() + archiveIndex + i * red.size());
    }
    std::ofstream(archiveDir / "blocks.brarchive", std::ios::binary)
        .write(reinterpret_cast<const char*>(archive.data()), archive.size());
    const auto loose = overlay / "textures" / "blocks" / "used.tga";
    std::ofstream(loose, std::ios::binary).write(reinterpret_cast<const char*>(green.data()), green.size());

    ColorLut colors;
    ColorLut::ResourcePackLoadStats stats;
    const std::array overlays{overlay};
    const std::array behaviors{behavior};
    check(colors.loadResourcePack(base, overlays, behaviors, true, {}, &stats) == 3 &&
          stats.blockArchivesRead == 1 && stats.textureCandidatesTried == 1 && colors.model("qa:half"),
          "Two texture keys and a model UV crop share one winning decode; overridden and unused entries are skipped");
    const ColorLut copy = colors;
    const std::string_view substring = std::string_view{"!minecraft:stone!"}.substr(1, 15);
    const auto greenStyle = colors.lookup(substring);
    check(copy.atlas() == colors.atlas() && copy.styleGeneration() == colors.styleGeneration() &&
          greenStyle.topLinear == std::array{0.0F, 1.0F, 0.0F} && copy.blockKey(substring, 0) != 0 &&
          copy.describe(substring).style.faces == greenStyle.faces,
          "A shared LUT accepts a non-NUL-terminated string_view and preserves the winning atlas");
    const auto fingerprint = copy.meshFingerprint();
    std::ofstream(loose, std::ios::binary | std::ios::trunc) << "invalid texture";
    check(colors.loadResourcePack(base, overlays, behaviors, true, {}, &stats) == 3 &&
          stats.blockArchivesRead == 1 && stats.textureCandidatesTried == 2 &&
          colors.lookup(substring).topLinear == std::array{1.0F, 0.0F, 0.0F},
          "An unusable winning file falls back to the archived base");
    check(copy.meshFingerprint() == fingerprint && copy.lookup(substring).faces == greenStyle.faces &&
          colors.meshFingerprint() != fingerprint,
          "Reload publishes new immutable data and leaves existing copies valid");
    std::cout << "PASS winning resource-layer decode, corrupt override fallback and shared transparent LUT\n";
}

static void testTesseraCtm() {
    namespace fs = std::filesystem;
    using namespace horizon::lod::v2;
    const auto root =
        fs::temp_directory_path() /
        ("horizon-ctm-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } cleanup{root};
    const auto rp = root / "resources";
    fs::create_directories(rp / "textures" / "blocks");
    std::ofstream(rp / "blocks.json")
        << R"({"stone":{"textures":"plain"},"dirt":{"textures":"plain"},"deepslate":{"textures":"plain"}})";
    std::ofstream(rp / "textures" / "terrain_texture.json")
        << R"({"texture_data":{"plain":{"textures":"textures/blocks/plain"}}})";
    const auto makeTga = [](std::array<unsigned char, 16> rgba) {
        std::vector<unsigned char> bytes(18 + rgba.size());
        const std::array<unsigned char, 18> header{0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 32, 40};
        std::copy(header.begin(), header.end(), bytes.begin());
        for (int i = 0; i < 4; ++i) std::swap(rgba[4 * i], rgba[4 * i + 2]);
        std::copy(rgba.begin(), rgba.end(), bytes.begin() + 18);
        return bytes;
    };
    const auto writeTga = [&](const char* name, std::array<unsigned char, 16> rgba) {
        const auto bytes = makeTga(rgba);
        std::ofstream out(rp / "textures" / "blocks" / (std::string(name) + ".tga"), std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };
    writeTga("plain", {120, 120, 120, 255, 120, 120, 120, 255, 120, 120, 120, 255, 120, 120, 120, 255});
    const auto ctmA = makeTga({200, 60, 20, 255, 200, 60, 20, 255, 200, 60, 20, 255, 200, 60, 20, 255});
    const auto ctmB = makeTga({20, 60, 200, 255, 20, 60, 200, 255, 20, 60, 200, 255, 20, 60, 200, 255});
    auto visuals = std::make_shared<TesseraVisuals>();
    visuals->ctmTextures = [] { return std::vector<std::string>{"ctm_a", "ctm_b", "plain"}; };
    visuals->texture = [ctmA, ctmB](std::string_view name) -> std::vector<unsigned char> {
        check(name != "plain", "An existing terrain texture must not be decoded through Tessera again");
        if (name == "ctm_a") return ctmA;
        if (name == "ctm_b") return ctmB;
        return {};
    };
    visuals->faces = [](std::string_view) { return std::array<std::string, 6>{}; };
    visuals->ctm = [](std::string_view block, unsigned face, std::uint8_t neighbours, int x, int y, int z,
                      bool aboveSame) -> std::string {
        if (block == "minecraft:stone") return face == 3u && neighbours == 0xFFu ? "ctm_a" : "ctm_b";
        if (block == "minecraft:dirt" && face == 3u && neighbours == 0 && !aboveSame) return "plain";
        if (block == "minecraft:deepslate" && face == 3u)
            return x < 0 && x % 8 == -4 && y == 320 && z == 400 ? "ctm_b" : "ctm_a";
        return {};
    };
    ColorLut colors;
    colors.loadResourcePack(rp, {}, {}, true, visuals);
    const auto base = colors.lookup("minecraft:stone");
    check(colors.ctmEnabled() && colors.ctmId("minecraft:stone") != 0 && base.faces[3] != 0,
          "CTM materials are indexed and textured");
    OwnedVoxelNode node;
    node.materialPalette = {"minecraft:air", "minecraft:stone"};
    node.voxels.resize(kNodeVoxelCount);
    for (int z = 4; z < 8; ++z) {
        for (int x = 4; x < 8; ++x) {
            auto& cell = node.voxels[voxelIndex(x, 16, z)];
            cell.materialId = 1;
            cell.skyLight = 15;
        }
    }
    QuadStyleTable styles;
    const auto mesh = buildNodeQuadMesh(node.view(), colors, styles);
    std::uint64_t reference = 14695981039346656037ULL;
    hashResolvedQuads(mesh, styles, reference);
    check(reference == 0x7c810019a9669d9bULL, "The interior CTM mesh matches each resolved quad from a35bbe1");
    const auto plain = base.faces[3];
    const auto textureA = colors.ctmFace("minecraft:stone", 3, 0xFF, 5, 16, 5, false, plain);
    const auto textureB = colors.ctmFace("minecraft:stone", 3, 0x00, 5, 16, 5, false, plain);
    check(textureA && textureB && textureA != textureB, "CTM selects per-mask textures");
    int mergedInterior = 0, boundary = 0, other = 0;
    for (auto packed : mesh.channels[unsigned(MaterialChannel::Opaque)]) {
        const auto quad = unpackQuad(packed);
        if (quad.face != FaceDir::PosY) continue;
        const auto& style = styles.entries()[quad.styleId];
        if (style.faceTextures[3] == textureA) ++mergedInterior;
        else if (style.faceTextures[3] == textureB) ++boundary;
        else ++other;
    }
    check(other == 0 && boundary > 0 && mergedInterior == 1,
          "CTM neighbour masks and greedy merging agree: the 2x2 interior top merges to one quad");

    const auto dirtFace = colors.lookup("minecraft:dirt").faces[3];
    check(colors.ctmEnabledFor("minecraft:dirt") && dirtFace &&
              colors.ctmFace("minecraft:dirt", 3, 0, 0, 0, 0, false, dirtFace) == dirtFace &&
              !colors.ctmFace("minecraft:dirt", 3, 0, 0, 0, 0, true, dirtFace),
          "An isolated and uncovered rule may resolve an already registered texture");

    const auto deepFace = colors.lookup("minecraft:deepslate").faces[3];
    const auto stationary = colors.ctmFace("minecraft:deepslate", 3, 0, -240, 320, 400, false, deepFace);
    const auto positionVariant = colors.ctmFace("minecraft:deepslate", 3, 0, -236, 320, 400, false, deepFace);
    check(stationary && positionVariant && stationary != positionVariant &&
              colors.ctmFace("minecraft:deepslate", 3, 0, -240, 320, 400, false, deepFace) == stationary,
          "A rule that matches at the load probes must still see the actual coordinates");
    OwnedVoxelNode coarse;
    coarse.key = {42, 0, 2, -2, 2, 3};
    coarse.materialPalette = {"minecraft:air", "minecraft:deepslate"};
    coarse.voxels.resize(kNodeVoxelCount);
    for (auto x : {4, 5}) {
        auto& cell = coarse.voxels[voxelIndex(x, 16, 4)];
        cell.materialId = 1;
        cell.skyLight = 15;
    }
    QuadStyleTable coarseStyles;
    const auto coarseMesh = buildNodeQuadMesh(coarse.view(), colors, coarseStyles);
    unsigned worldMatches = 0;
    for (auto packed : coarseMesh.channels[unsigned(MaterialChannel::Opaque)]) {
        const auto quad = unpackQuad(packed);
        if (quad.face == FaceDir::PosY && (quad.x == 4 || quad.x == 5)) {
            const auto variant = quad.x == 4 ? stationary : positionVariant;
            check(coarseStyles.entries()[quad.styleId].faceTextures[3] == variant,
                  "Mesher must account for negative node origins and LOD scale in CTM coordinates");
            ++worldMatches;
        }
    }
    check(worldMatches == 2, "Coordinate-sensitive CTM variants must remain separate quads");

    auto raw = std::make_shared<TesseraVisuals>(*visuals);
    unsigned rawCalls{};
    raw->ctm = [](auto...) -> std::string {
        throw std::runtime_error("Raw CTM must bypass the legacy string callback");
    };
    raw->ctmRaw = [&](const char* id, unsigned face, std::uint8_t mask, int x, int y, int z, bool above,
                      char* buffer, int capacity) {
        ++rawCalls;
        check(capacity == 256, "Ordinary raw queries use the fixed-size output buffer");
        const std::string_view block(id);
        std::string_view target;
        if (block == "minecraft:stone") target = face == 3 && mask == 0xff ? "ctm_a" : "ctm_b";
        if (block == "minecraft:dirt" && face == 3 && !mask && !above) target = "plain";
        if (block == "minecraft:deepslate" && face == 3)
            target = x < 0 && x % 8 == -4 && y == 320 && z == 400 ? "ctm_b" : "ctm_a";
        std::ranges::copy(target, buffer);
        return static_cast<int>(target.size());
    };
    ColorLut rawColors;
    rawColors.loadResourcePack(rp, {}, {}, true, raw);
    QuadStyleTable rawStyles;
    const auto rawMesh = buildNodeQuadMesh(node.view(), rawColors, rawStyles);
    check(rawCalls != 0 && rawMesh.channels == mesh.channels && rawColors.meshFingerprint() == colors.meshFingerprint(),
          "Stack-buffer CTM matches the legacy mesh and keeps the cache fingerprint");
    OwnedVoxelNode noCtm = node;
    noCtm.materialPalette[1] = "minecraft:oak_planks";
    const auto previousCalls = rawCalls;
    const auto noCtmMesh = buildNodeQuadMesh(noCtm.view(), rawColors, rawStyles);
    check(noCtmMesh.hasGeometry() && rawCalls == previousCalls,
          "A center palette without CTM must skip all face queries after a CTM page");
    std::cout << "PASS raw CTM buffer, legacy parity and no-CTM page bypass\n";

    for (unsigned corner = 0; corner < 4; ++corner) {
        OwnedVoxelNode edge, sideX, sideZ;
        for (auto* page : {&edge, &sideX, &sideZ}) {
            page->materialPalette = node.materialPalette;
            page->voxels.resize(kNodeVoxelCount);
        }
        const unsigned x = (corner & 1) ? 31 : 0, z = (corner & 2) ? 31 : 0;
        const unsigned innerX = x ? 30 : 1, innerZ = z ? 30 : 1;
        constexpr unsigned y = 16;
        for (auto cx : {x, innerX})
            for (auto cz : {z, innerZ}) edge.voxels[voxelIndex(cx, y, cz)].materialId = 1;
        for (auto cz : {z, innerZ}) sideX.voxels[voxelIndex(31 - x, y, cz)].materialId = 1;
        for (auto cx : {x, innerX}) sideZ.voxels[voxelIndex(cx, y, 31 - z)].materialId = 1;
        const auto xView = sideX.view(), zView = sideZ.view();
        std::array<const VoxelNodeView*, 6> neighbors{};
        neighbors[x != 0] = &xView;
        neighbors[4 + (z != 0)] = &zView;
        auto view = edge.view(neighbors);
        view.neighborState[x != 0] = BoundaryState::Occupied;
        view.neighborState[4 + (z != 0)] = BoundaryState::Occupied;
        VoxelNode diagonal;
        diagonal.materialPalette = node.materialPalette;
        diagonal.palette[0].materialId = 1;
        const auto edgeTexture = [&](const VoxelNode* diagonalNode) {
            view.biomeDiagonals[corner] = diagonalNode;
            QuadStyleTable table;
            const auto page = buildNodeQuadMesh(view, colors, table);
            for (const auto quad : page.channels[unsigned(MaterialChannel::Opaque)]) {
                const auto q = unpackQuad(quad);
                if (q.face == FaceDir::PosY && q.x <= x && x < q.x + q.height &&
                    q.z <= z && z < q.z + q.width) return table.entries()[q.styleId].faceTextures[3];
            }
            return std::uint32_t{0};
        };
        check(edgeTexture(nullptr) == textureB && edgeTexture(&diagonal) == textureA,
              "Each XZ corner picks the fully connected tile only when its diagonal is observed");
    }
    auto staticRules = std::make_shared<TesseraVisuals>(*raw);
    staticRules->ctmPositionIndependent = [](std::string_view name) { return name == "minecraft:stone"; };
    ColorLut staticColors;
    staticColors.loadResourcePack(rp, {}, {}, true, staticRules);
    const auto beforeStatic = rawCalls;
    const auto staticTile = staticColors.ctmFace("minecraft:stone", 5, 46, 11, 21, 31, true, plain);
    check(staticTile != 0 && staticColors.ctmFace("minecraft:stone", 5, 46, -99, 21, -70, true, plain) == staticTile &&
          rawCalls == beforeStatic + 1, "Position-independent CTM consults Tessera once for the same mask");
    check(staticColors.ctmFace("minecraft:deepslate", 3, 0, -240, 320, 400, false, deepFace) == stationary &&
          staticColors.ctmFace("minecraft:deepslate", 3, 0, -236, 320, 400, false, deepFace) == positionVariant,
          "Repeat/random-capable rules still receive exact signed world coordinates");
    std::cout << "PASS four CTM diagonals, position-independent cache and exact coordinate variants\n";

    const auto fingerprint = colors.meshFingerprint();
    ColorLut reloaded;
    auto revised = std::make_shared<TesseraVisuals>(*visuals);
    ++revised->revision;
    reloaded.loadResourcePack(rp, {}, {}, true, revised);
    check(reloaded.meshFingerprint() != fingerprint, "Tessera revisions must invalidate persisted meshes");
    auto remapped = std::make_shared<TesseraVisuals>(*visuals);
    remapped->ctm = [ctm = visuals->ctm](std::string_view id, unsigned face, std::uint8_t mask,
                                      int x, int y, int z, bool above) {
        return id == "minecraft:dirt" ? std::string{} : ctm(id, face, mask, x, y, z, above);
    };
    reloaded.loadResourcePack(rp, {}, {}, true, remapped);
    check(!reloaded.ctmEnabledFor("minecraft:dirt") && reloaded.meshFingerprint() != fingerprint,
          "CTM material mappings must affect the fingerprint independently of Tessera's revision");
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--mesh-benchmark") { meshBenchmark(false); return 0; }
    try {
        meshBenchmark(true);
        testUntintedStyleDeduplication();
        check(greedyFixtureFingerprint() == 0x014e16a0d5483fe1ULL,
              "Resolved greedy geometry and styles match a35bbe1 at LOD0-3");
        std::cout << "PASS packed greedy match against a35bbe1 for all six faces at LOD0-3\n";
        testPackedVoxelWorkspace();
        testResourcePackWinners();
        testTesseraCtm();
        testNeighborLightSlices();
        testNativeLightAgainstThinWall();
        testStyleCacheGeneration();
        testInvisibleTechnicalBlocks();
        testLayerCoverageAndWaterDepth();
        testPhotonMaterials();
        testSnapshotExtraLayer();
        testIngest();
        testDownsample();
        testGreedyMeshing();
        testPartialBlocks();
        testPackBlockModels();
        testSoftwareBakery();
        testPackBakeryLods();
        std::cout << "PASS software model bakery, pack loading, atlas budget and greedy LOD transition\n";
        testStairsAndFences();
        testCameraRelative();
        testScheduler();
        testFrameProbe();
        horizon::tests::testVoxelRay();
        testBiomeAppearance();
        testGroundCover();
        std::cout << "PASS biome colormaps, shared tints, snowy grass and cutout ground cover\n";
        testExposedCoarseSurfaces();
        std::cout << "PASS exposed grass, sand, snow and canopy during voxel downsampling\n";
        testWaterHeightAcrossLods();
        testStreamedPartialShapes();
        testDecorativeBoxes();
        testEndPortalAndHopperRendering();
        testWallConnections();
        testGateStates();
        std::cout << "PASS decorative geometry, neighboring solid faces, wall connections and all 16 gate states\n";
        testEnclosedSolidCoverage();
        testCoarseContactFacesRestored();
        std::cout << "lod_core_tests: all suites passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
