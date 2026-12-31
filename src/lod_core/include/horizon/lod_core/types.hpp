#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace horizon::lod {
class ColorLut;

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

inline bool isSingleSlab(std::string_view name) noexcept {
    return name.ends_with("_slab") && name.find("double") == name.npos;
}

// Zero is the historical full block. Slabs and snow store their lower/upper
// planes in eighths. Stairs store the Bedrock direction and upside-down bit.
inline bool isStairShape(std::uint8_t shape) noexcept { return (shape & 0xf8) == 0x80; }
// Explicit Bedrock state is optional. Historical snapshots only have facing or a generic fence.
inline bool hasStairCorner(unsigned shape) noexcept { return (shape >= 0x10 && shape < 0x30) || (shape & 0xf8) == 0xe8; }
inline std::uint8_t stairCornerShape(unsigned facing, std::string_view corner) noexcept {
    constexpr std::array<std::string_view,5> names{"inner_left","inner_right","outer_left","outer_right","none"};
    for (unsigned i=0;i<names.size();++i) {
        if (names[i]==corner) return static_cast<std::uint8_t>((i==4 ? 0xe8 : 0x10+8*i) | (facing&7));
    }
    return static_cast<std::uint8_t>(0x80 | (facing&7));
}
inline bool hasFenceConnections(unsigned shape) noexcept { return (shape & 0xf8) == 0xc8 || (shape & 0xf8) == 0xd8; }
inline std::uint8_t connectedFenceShape(unsigned mask) noexcept { return ((mask & 8) ? 0xd8 : 0xc8) | (mask & 7); }
inline unsigned fenceConnections(unsigned shape) noexcept { return ((shape & 0x10) >> 1) | (shape & 7); }
constexpr std::uint8_t kWallShape = 0x94;
inline bool isFenceShape(std::uint8_t shape) noexcept {
    return (shape & 0xfe) == 0x90 || shape == kWallShape || hasFenceConnections(shape);
}

inline bool isPortalShape(std::uint8_t shape) noexcept { return (shape & 0xfe) == 0x92; }

inline bool isLeafBlock(std::string_view name) noexcept {
    return name.ends_with("_leaves") || name.ends_with("_leaves_flowered") ||
           name == "minecraft:leaves" || name == "minecraft:leaves2";
}

inline bool isGroundCover(std::string_view name) noexcept {
    return name == "minecraft:pink_petals" || name == "minecraft:wildflowers" || name == "minecraft:leaf_litter" ||
           name == "minecraft:moss_carpet" || name == "minecraft:pale_moss_carpet";
}
inline bool biomeTintedLeaves(std::string_view name) noexcept {
    return isLeafBlock(name) && name.find("azalea") == name.npos && name != "minecraft:pale_oak_leaves" &&
           name != "minecraft:cherry_leaves" && name != "minecraft:spruce_leaves" && name != "minecraft:birch_leaves";
}
inline bool isGrassPlant(std::string_view name) noexcept {
    return name == "minecraft:short_grass" || name == "minecraft:tallgrass" || name == "minecraft:fern" ||
           name == "minecraft:tall_grass" || name == "minecraft:large_fern";
}
inline bool isTallFlower(std::string_view name) noexcept {
    return name == "minecraft:sunflower" || name == "minecraft:lilac" || name == "minecraft:rose_bush" ||
           name == "minecraft:peony" || name == "minecraft:pitcher_plant" || name == "minecraft:double_plant";
}
inline bool isWaterBlock(std::string_view name) noexcept {
    return name == "minecraft:water" || name == "minecraft:flowing_water" || name == "minecraft:bubble_column";
}
inline std::uint8_t lightBlockEmission(std::string_view name) noexcept {
    if (!name.starts_with("minecraft:light_block_")) return 0;
    const auto suffix = name.substr(22);
    if (suffix.empty() || suffix.size() > 2 || (suffix.size() == 2 && suffix[0] == '0')) return 0;
    unsigned value = 0;
    for (const char ch : suffix) {
        if (ch < '0' || ch > '9') return 0;
        value = value * 10u + static_cast<unsigned>(ch - '0');
    }
    return value <= 15u ? static_cast<std::uint8_t>(value) : std::uint8_t{0};
}
inline bool isInvisibleTechnicalBlock(std::string_view name) noexcept {
    return name == "minecraft:barrier" ||
           name == "minecraft:structure_void" ||
           name == "minecraft:invisible_bedrock" ||
           name == "minecraft:invisibleBedrock" ||
           name == "minecraft:light_block" ||
           name == "minecraft:light_block_0" ||
           lightBlockEmission(name) != 0 ||
           name == "minecraft:moving_block" ||
           name == "minecraft:movingBlock" ||
           name == "minecraft:piston_arm_collision" ||
           name == "minecraft:pistonArmCollision" ||
           name == "minecraft:sticky_piston_arm_collision" ||
           name == "minecraft:stickyPistonArmCollision" ||
           name == "minecraft:client_request_placeholder_block" ||
           name == "minecraft:unknown" ||
           name == "minecraft:reserved6" ||
           name == "minecraft:info_update" ||
           name == "minecraft:info_update2";
}
inline std::uint8_t waterShape(int level) noexcept {
    return level > 0 && level <= 15 ? static_cast<std::uint8_t>(0xf0 | level) : 0;
}

inline bool isPillar(std::string_view name) noexcept {
    return name.ends_with("_log") || name == "minecraft:log" || name == "minecraft:log2" ||
        name == "minecraft:crimson_stem" || name == "minecraft:warped_stem" || name.ends_with("_crimson_stem") ||
        name.ends_with("_warped_stem") || name == "minecraft:hay_block" || name == "minecraft:bone_block" ||
        name == "minecraft:basalt" || name == "minecraft:polished_basalt" || name == "minecraft:quartz_pillar" ||
        name == "minecraft:purpur_pillar" || name == "minecraft:bamboo_block" ||
        name == "minecraft:stripped_bamboo_block" || name == "minecraft:deepslate";
}
inline bool isFullBlockShape(std::uint8_t shape) noexcept {
    return shape == 0 || shape == 8 || shape == 0xe1 || shape == 0xe2;
}
inline std::uint8_t pillarShape(std::string_view axis) noexcept {
    return axis == "x" ? 0xe1 : axis == "z" ? 0xe2 : 0;
}

// 水平原木的贴图面映射：竖轴原木的顶/底面纹理在横放后落到 ±X 或 ±Z。
struct PillarFaceMap {
    std::array<unsigned, 6> faces;
    std::array<unsigned, 6> turns;
};
inline constexpr PillarFaceMap kPillarAlongX{{2, 3, 1, 0, 4, 5}, {1, 1, 1, 1, 3, 1}};
inline constexpr PillarFaceMap kPillarAlongZ{{0, 1, 5, 4, 2, 3}, {1, 3, 0, 2, 2, 0}};
inline constexpr std::uint8_t kPillarTurnShift = 29;
inline constexpr std::uint32_t kPillarTurnMask = 3u << kPillarTurnShift;
inline PillarFaceMap const* horizontalPillarMap(std::uint8_t shape) noexcept {
    return shape == 0xe1 ? &kPillarAlongX : shape == 0xe2 ? &kPillarAlongZ : nullptr;
}
inline std::array<std::uint32_t, 6> horizontalPillarFaces(std::uint8_t shape,
                                                          std::array<std::uint32_t, 6> const& faces) {
    auto const* map = horizontalPillarMap(shape);
    if (!map) return faces;
    std::array<std::uint32_t, 6> result{};
    for (unsigned d = 0; d < 6; ++d) {
        const auto source = faces[map->faces[d]];
        result[d] = source ? (source & ~kPillarTurnMask) |
            (static_cast<std::uint32_t>(map->turns[d]) << kPillarTurnShift) : 0u;
    }
    return result;
}

inline bool isSingleFlower(std::string_view name) noexcept {
    if (!name.starts_with("minecraft:")) return false;
    name.remove_prefix(10);
    return name.ends_with("_tulip") || name.ends_with("_sapling") || name == "poppy" ||
        name == "dandelion" || name == "blue_orchid" || name == "allium" || name == "azure_bluet" ||
        name == "oxeye_daisy" || name == "cornflower" || name == "lily_of_the_valley" ||
        name == "wither_rose" || name == "brown_mushroom" || name == "red_mushroom" || name == "torchflower" ||
        name == "deadbush" || name == "dead_bush" || name == "cactus_flower" || name == "short_dry_grass" || name == "tall_dry_grass" ||
        name == "crimson_roots" || name == "warped_roots" || name == "nether_sprouts" ||
        name == "crimson_fungus" || name == "warped_fungus" || name == "open_eyeblossom" ||
        name == "closed_eyeblossom" || name == "mangrove_propagule" ||
        name == "weeping_vines" || name == "twisting_vines" || name == "pale_hanging_moss" ||
        name == "cave_vines" || name.starts_with("cave_vines_") || name == "spore_blossom" ||
        name == "small_dripleaf_block" || name == "potatoes" || name == "melon_stem";
}

constexpr std::uint8_t kWheatShape = 0xa8;
inline std::uint8_t wheatShape(int growth) noexcept { return kWheatShape + std::clamp(growth, 0, 7); }
inline bool isWheatShape(unsigned shape) noexcept { return shape >= kWheatShape && shape <= kWheatShape + 7; }
constexpr std::uint8_t kKelpShape = 0xc2, kSeagrassShape = 0xc3;
constexpr std::uint8_t kLowerSeagrassShape = 0xc4, kUpperSeagrassShape = 0xc5;
inline std::uint8_t seagrassShape(std::string_view type) noexcept {
    return type == "double_top" ? kUpperSeagrassShape : type == "double_bot" ? kLowerSeagrassShape : kSeagrassShape;
}
constexpr std::uint8_t kReedsShape = 0xc6, kChorusStem = 0xd3, kChorusFlower = 0xd4, kDeadChorusFlower = 0xd5;
inline bool isChorus(std::string_view name) noexcept {
    return name == "minecraft:chorus_plant" || name == "minecraft:chorus_flower";
}
inline bool isReeds(std::string_view name) noexcept {
    return name == "minecraft:reeds" || name == "minecraft:sugar_cane";
}
constexpr std::array<std::string_view,6> chorusConnections{
    "minecraft:connection_west","minecraft:connection_east","minecraft:connection_down",
    "minecraft:connection_up","minecraft:connection_north","minecraft:connection_south"};
constexpr std::uint8_t kBambooShape = 0x98, kBeaconShape = 0xd6;
constexpr std::uint8_t kAddonModelShape = 0xd7;
constexpr std::uint8_t kChainShape = 0xb6, kLanternShape = 0xb9;
constexpr std::uint8_t kHangingLanternShape = 0xbf;
inline bool isLantern(std::string_view name) noexcept {
    return name == "minecraft:lantern" || name == "minecraft:soul_lantern";
}
inline std::uint8_t bambooShape(bool thick, std::string_view leaves) noexcept {
    return kBambooShape + (thick ? 1 : 0) + (leaves == "small_leaves" ? 2 : leaves == "large_leaves" ? 4 : 0);
}
inline bool isBambooShape(std::uint8_t s) noexcept { return s >= kBambooShape && s <= kBambooShape + 5; }
inline bool isChain(std::string_view n) noexcept { return n == "minecraft:chain" || n == "minecraft:iron_chain"; }
constexpr std::uint8_t kAnvilShape = 0x88, kTorchShape = 0xba;
inline bool isAnvil(std::string_view n) noexcept {
    return n == "minecraft:anvil" || n == "minecraft:chipped_anvil" || n == "minecraft:damaged_anvil";
}
inline bool isTorch(std::string_view n) noexcept {
    return n == "minecraft:torch" || n == "minecraft:wall_torch" || n == "minecraft:soul_torch" ||
           n == "minecraft:redstone_torch" || n == "minecraft:unlit_redstone_torch";
}
inline std::uint8_t torchShape(std::string_view facing) noexcept {
    return kTorchShape + (facing == "west" ? 1 : facing == "east" ? 2 : facing == "north" ? 3 : facing == "south" ? 4 : 0);
}
inline bool isFenceGate(std::string_view name) noexcept {
    return name == "minecraft:fence_gate" || name.ends_with("_fence_gate");
}
constexpr std::uint8_t kGateShape = 0x30;
inline bool isGateShape(std::uint8_t shape) noexcept { return (shape & 0xf0) == kGateShape; }
inline std::uint8_t gateShape(std::string_view facing, int legacy, bool open, bool inWall) noexcept {
    const int dir = facing == "south" ? 0 : facing == "west" ? 1 : facing == "north" ? 2 :
                    facing == "east" ? 3 : (legacy & 3);
    return static_cast<std::uint8_t>(kGateShape | dir | (open ? 4 : 0) | (inWall ? 8 : 0));
}
// Persistent shape bytes. A zero in an older node uses the material's default shape.
constexpr std::uint8_t kEndPortalFrameShape = 0x8a, kEnchantingTableShape = 0x8b;
constexpr std::uint8_t kLadderShape = 0x8c; // north, south, west, east (outward facing)
constexpr std::uint8_t kChestShape = 0x95, kBedShape = 0x96, kLilyPadShape = 0x97;
constexpr std::uint8_t kCampfireShape = 0x9e, kExtinguishedCampfireShape = 0x9f;
constexpr std::uint8_t kStonecutterShape = 0xa6, kDaylightDetectorShape = 0xa7;
constexpr std::uint8_t kConduitShape = 0xc7;
constexpr std::uint8_t kEndPortalShape = 0xe0;
constexpr std::uint8_t kHopperShape = 0xe3; // down, north, south, west, east

inline bool isHopperShape(std::uint8_t shape) noexcept { return shape >= kHopperShape && shape <= kHopperShape + 4; }
inline std::uint8_t hopperShape(int facing) noexcept {
    return facing >= 2 && facing <= 5 ? static_cast<std::uint8_t>(kHopperShape + facing - 1) : kHopperShape;
}
inline bool isLadderShape(std::uint8_t shape) noexcept { return (shape & 0xfc) == kLadderShape; }
inline bool isDecorBoxShape(std::uint8_t shape) noexcept {
    return isLadderShape(shape) || (shape >= kChestShape && shape <= kLilyPadShape) ||
           shape == kCampfireShape || shape == kExtinguishedCampfireShape ||
           shape == kEndPortalFrameShape || shape == kEnchantingTableShape ||
           shape == kStonecutterShape || shape == kDaylightDetectorShape ||
           shape == kConduitShape || shape == kEndPortalShape;
}
inline std::uint8_t ladderShape(std::string_view cardinal, int facing) noexcept {
    if (cardinal == "north") return kLadderShape;
    if (cardinal == "south") return kLadderShape + 1;
    if (cardinal == "west") return kLadderShape + 2;
    if (cardinal == "east") return kLadderShape + 3;
    return facing >= 2 && facing <= 5 ? kLadderShape + facing - 2 : kLadderShape;
}
inline std::uint8_t decorBoxShape(std::string_view name) noexcept {
    if (name == "minecraft:chest" || name == "minecraft:trapped_chest" || name == "minecraft:ender_chest") return kChestShape;
    if (name == "minecraft:bed" || name.ends_with("_bed")) return kBedShape;
    if (name == "minecraft:waterlily") return kLilyPadShape;
    if (name == "minecraft:ladder") return kLadderShape;
    if (name == "minecraft:campfire" || name == "minecraft:soul_campfire") return kCampfireShape;
    if (name == "minecraft:end_portal") return kEndPortalShape;
    if (name == "minecraft:end_portal_frame") return kEndPortalFrameShape;
    if (name == "minecraft:enchanting_table") return kEnchantingTableShape;
    if (name == "minecraft:stonecutter_block") return kStonecutterShape;
    if (name == "minecraft:daylight_detector" || name == "minecraft:daylight_detector_inverted") return kDaylightDetectorShape;
    if (name == "minecraft:conduit") return kConduitShape;
    return 0;
}
inline std::uint8_t staticModelShape(std::string_view name) noexcept {
    if (const auto shape = decorBoxShape(name)) return shape;
    if (name == "minecraft:hopper") return kHopperShape;
    if (name.ends_with("_wall")) return kWallShape;
    if (isFenceGate(name)) return kGateShape;
    if (name == "minecraft:wheat") return kWheatShape;
    if (name == "minecraft:bamboo") return kBambooShape;
    if (name == "minecraft:beacon") return kBeaconShape;
    if (isChain(name)) return kChainShape;
    if (isTorch(name)) return kTorchShape;
    if (isAnvil(name)) return kAnvilShape;
    if (name == "minecraft:lantern" || name == "minecraft:soul_lantern") return kLanternShape;
    if (isReeds(name)) return kReedsShape;
    if (name == "minecraft:chorus_plant") return kChorusStem;
    if (name == "minecraft:chorus_flower") return kChorusFlower;
    if (name == "minecraft:kelp" || name == "minecraft:kelp_plant") return kKelpShape;
    if (name == "minecraft:seagrass" || name == "minecraft:tall_seagrass") return kSeagrassShape;
    if (name == "minecraft:glass_pane" || name == "minecraft:stained_glass_pane" || name.ends_with("_stained_glass_pane")) return 0xd0;
    if (name == "minecraft:iron_bars") return 0xd1;
    if (isGroundCover(name) || name == "minecraft:carpet" || name.ends_with("_carpet")) return 0xd2;
    if (isSingleFlower(name)) return 0xc0;
    return 0;
}

inline bool isPaneShape(std::uint8_t shape) noexcept { return shape == 0xd0 || shape == 0xd1; }
inline bool crossedPlant(std::string_view name) noexcept {
    return name == "minecraft:wheat" || isGrassPlant(name) || isTallFlower(name) || isSingleFlower(name) || isReeds(name) ||
           name == "minecraft:seagrass" || name == "minecraft:tall_seagrass" ||
           name == "minecraft:kelp" || name == "minecraft:kelp_plant";
}

inline bool isPlantShape(std::uint8_t shape) noexcept { return isWheatShape(shape) || (shape >= 0xc0 && shape <= kReedsShape); }

inline bool isTrapdoor(std::string_view name) noexcept {
    return name == "minecraft:trapdoor" || name.ends_with("_trapdoor");
}
inline bool isThinBoxShape(std::uint8_t shape) noexcept {
    return (shape >= 0xa0 && shape <= 0xa5) || (shape >= 0xb0 && shape <= 0xb5);
}
inline std::uint8_t trapdoorShape(bool open, bool upper, int direction) noexcept {
    return open ? static_cast<std::uint8_t>(0xa2 + (direction & 3)) : static_cast<std::uint8_t>(0xa0 + upper);
}

inline std::uint8_t fenceShape(std::string_view name) noexcept {
    if (name.ends_with("_wall")) return kWallShape;
    if (name == "minecraft:fence" || name.ends_with("_fence"))
        return name == "minecraft:nether_brick_fence" ? 0x91 : 0x90;
    return 0;
}

inline std::uint8_t verticalShape(std::string_view name, bool upperSlab, int snowHeight,
                                 int stairDirection = -1) noexcept {
    if (name.ends_with("_stairs") && stairDirection >= 0 && stairDirection <= 3)
        return static_cast<std::uint8_t>(0x80 | (upperSlab ? 4 : 0) | stairDirection);
    if (isSingleSlab(name)) return upperSlab ? 0x48 : 0x04;
    if (name == "minecraft:snow_layer" && snowHeight >= 0 && snowHeight <= 7)
        return static_cast<std::uint8_t>(snowHeight + 1);
    return 0;
}

struct HeightSpan {
    std::int16_t y0{};
    std::int16_t y1{};
    std::uint16_t materialId{};
    std::uint16_t biomeId{};
    std::uint8_t skyLight{};
    std::uint8_t blockLight{};
    std::uint8_t flags{};
    std::uint8_t shape{};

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
    [[nodiscard]] bool missingColumn(std::size_t index) const noexcept {
        return coverage[index] == ColumnCoverage::Unknown && columnSpanOffset[index] == columnSpanOffset[index + 1];
    }
    [[nodiscard]] bool hasMissingColumns() const noexcept {
        for (std::size_t i = 0; i < coverage.size(); ++i)
            if (missingColumn(i)) return true;
        return false;
    }
    [[nodiscard]] bool hasSurfaceDetail(const ColorLut* resources = nullptr) const;
    [[nodiscard]] bool hasBeacon() const;
    [[nodiscard]] bool hasBamboo() const;
};

class SnapshotExtraLayer {
public:
    using Blocks = std::array<std::uint16_t, kSectionBlockCount>;

    SnapshotExtraLayer() noexcept = default;
    SnapshotExtraLayer(const SnapshotExtraLayer& other)
        : blocks_(other ? std::make_unique<Blocks>(*other) : nullptr) {}
    SnapshotExtraLayer& operator=(const SnapshotExtraLayer& other) {
        if (this != &other) {
            if (!other) reset();
            else if (blocks_) *blocks_ = *other;
            else blocks_ = std::make_unique<Blocks>(*other);
        }
        return *this;
    }
    SnapshotExtraLayer(SnapshotExtraLayer&&) noexcept = default;
    SnapshotExtraLayer& operator=(SnapshotExtraLayer&&) noexcept = default;

    [[nodiscard]] bool has_value() const noexcept { return bool(blocks_); }
    explicit operator bool() const noexcept { return has_value(); }
    Blocks& operator*() noexcept { return *blocks_; }
    const Blocks& operator*() const noexcept { return *blocks_; }
    Blocks* operator->() noexcept { return blocks_.get(); }
    const Blocks* operator->() const noexcept { return blocks_.get(); }
    Blocks& emplace() {
        if (blocks_) blocks_->fill(0);
        else blocks_ = std::make_unique<Blocks>();
        return *blocks_;
    }
    void reset() noexcept { blocks_.reset(); }

private:
    std::unique_ptr<Blocks> blocks_;
};

struct SubChunkSnapshot {
    std::int32_t chunkX{};
    std::int32_t chunkZ{};
    std::int16_t sectionY{};
    bool isPlaceholder{};
    std::array<std::uint16_t, kSectionBlockCount> mainLayer;
    SubChunkSnapshot() { mainLayer.fill(kUnknownMaterialId); }
    struct OverwriteMainLayer {};
    // Used by a persistent decoder that fully overwrites this layer before publishing the snapshot.
    explicit SubChunkSnapshot(OverwriteMainLayer) {}
    SnapshotExtraLayer extraLayer;
    std::array<std::uint8_t, kSectionBlockCount> skyLight{};
    std::array<std::uint8_t, kSectionBlockCount> blockLight{};
    std::array<std::uint16_t, kSectionColumnCount> biomeIds{};
    std::vector<std::string> materialPalette{"minecraft:air"};
    std::vector<std::uint8_t> materialShapes{0}; // Parallel to the palette when state is available.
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
