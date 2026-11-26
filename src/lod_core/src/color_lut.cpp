#include "horizon/lod_core/color_lut.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace horizon::lod {
namespace {

float srgbToLinear(std::uint32_t channel) {
    const auto srgb = static_cast<float>(channel) / 255.0F;
    return srgb <= 0.04045F ? srgb / 12.92F : std::pow((srgb + 0.055F) / 1.055F, 2.4F);
}

std::array<float, 3> linearRgb(std::uint32_t rgb) {
    return {srgbToLinear((rgb >> 16U) & 0xffU),
            srgbToLinear((rgb >> 8U) & 0xffU),
            srgbToLinear(rgb & 0xffU)};
}

MaterialStyle style(std::uint32_t top, std::uint32_t side,
                    SpanFlags surface = SpanFlags::Opaque, float alpha = 1.0F) {
    return {linearRgb(top), linearRgb(side), surface, alpha};
}

} // namespace

ColorLut::ColorLut()
    : defaults_{
        {"minecraft:air", style(0, 0, SpanFlags::None, 0.0F)},
        {"minecraft:cave_air", style(0, 0, SpanFlags::None, 0.0F)},
        {"minecraft:void_air", style(0, 0, SpanFlags::None, 0.0F)},
        {"minecraft:grass", style(0x82b348, 0x86633e)},
        {"minecraft:grass_block", style(0x82b348, 0x86633e)},
        {"minecraft:dirt", style(0x946c4d, 0x7a5339)},
        {"minecraft:stone", style(0x91949b, 0x7c828b)},
        {"minecraft:cobblestone", style(0x85868c, 0x74767e)},
        {"minecraft:deepslate", style(0x626470, 0x4d505b)},
        {"minecraft:bedrock", style(0x53545a, 0x44454b)},
        {"minecraft:sand", style(0xe1ce93, 0xc8b17a)},
        {"minecraft:sandstone", style(0xdcc78a, 0xbea676)},
        {"minecraft:gravel", style(0xa49792, 0x918783)},
        {"minecraft:snow", style(0xf5faff, 0xc4d5e2)},
        {"minecraft:snow_layer", style(0xf5faff, 0xc4d5e2)},
        {"minecraft:oak_log", style(0xb08d5b, 0x755634)},
        {"minecraft:oak_planks", style(0xbe9a60, 0xa5814f)},
        {"minecraft:oak_leaves", style(0x648f36, 0x4a702f)},
        {"minecraft:water", style(0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F)},
        {"minecraft:flowing_water", style(0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F)},
        {"minecraft:glass", style(0xb4dae5, 0x98c1c9, SpanFlags::Translucent, 0.32F)},
        {"minecraft:ice", style(0x9cc8fa, 0x82b0e9, SpanFlags::Translucent, 0.72F)},
        {"minecraft:lava", style(0xff8b22, 0xe95115)}
    },
      fallback_(style(0xab9b91, 0x8a7b74)) {
    const auto add = [&](std::string_view name, std::uint32_t top, std::uint32_t side,
                         SpanFlags surface = SpanFlags::Opaque, float alpha = 1.0F) {
        defaults_.try_emplace("minecraft:" + std::string(name), style(top, side, surface, alpha));
    };
    struct Wood {
        std::string_view name;
        std::uint32_t end, bark, boards, leaves;
    };
    constexpr Wood woods[]{
        {"oak", 0xb08d5b, 0x755634, 0xbe9a60, 0x648f36},
        {"spruce", 0x947349, 0x433221, 0x775631, 0x436640},
        {"birch", 0xd9c774, 0xd5d0be, 0xd5bd7e, 0x7da64a},
        {"jungle", 0xad7853, 0x574526, 0xad794e, 0x37872d},
        {"acacia", 0xc27747, 0x6b6256, 0xb56138, 0x759744},
        {"dark_oak", 0x74512f, 0x402d1d, 0x523719, 0x4e7433},
        {"mangrove", 0x9c513e, 0x554731, 0x793827, 0x4a742c},
        {"cherry", 0xe6a29d, 0x4c2a37, 0xd99a93, 0xed9fb8},
        {"pale_oak", 0xd0c5b7, 0x565450, 0xc5beb4, 0x6d756a},
        {"crimson", 0xa34d63, 0x5b283c, 0x803e5b, 0},
        {"warped", 0x429f9a, 0x3a333c, 0x3a807c, 0},
    };
    for (const auto& wood : woods) {
        const std::string name(wood.name);
        const bool fungus = wood.leaves == 0;
        const auto log = name + (fungus ? "_stem" : "_log");
        const auto bark = name + (fungus ? "_hyphae" : "_wood");
        add(log, wood.end, wood.bark);
        add(bark, wood.bark, wood.bark);
        add("stripped_" + log, wood.end, wood.boards);
        add("stripped_" + bark, wood.boards, wood.boards);
        add(name + "_planks", wood.boards, wood.boards);
        if (!fungus) add(name + "_leaves", wood.leaves, wood.leaves);
    }
    struct Solid {
        std::string_view name;
        std::uint32_t top, side;
    };
    constexpr Solid solids[]{
        {"granite", 0x9a6c5c, 0x895c4d}, {"polished_granite", 0xa47263, 0x946656},
        {"diorite", 0xbcbcbc, 0xa7a6a6}, {"polished_diorite", 0xc8c6c7, 0xb7b5b6},
        {"andesite", 0x878989, 0x777a7a}, {"polished_andesite", 0x96999b, 0x83878a},
        {"tuff", 0x6f7268, 0x5d6157}, {"polished_tuff", 0x73766e, 0x686a62},
        {"tuff_bricks", 0x696d63, 0x5e6157}, {"calcite", 0xdfdfd5, 0xd1d2c8},
        {"dripstone_block", 0x866b5b, 0x75594b}, {"smooth_basalt", 0x515158, 0x45454c},
        {"cobbled_deepslate", 0x51515b, 0x44444f}, {"deepslate_bricks", 0x4b4a52, 0x424148},
        {"deepslate_tiles", 0x3d3b43, 0x36353b}, {"stone_bricks", 0x858887, 0x767977},
        {"stonebrick", 0x858887, 0x767977}, {"mossy_cobblestone", 0x727b56, 0x626b49},
        {"moss_block", 0x657b30, 0x576c2c}, {"pale_moss_block", 0x777b69, 0x686c5c},
        {"clay", 0xa2a8b6, 0x9399a8}, {"terracotta", 0x985c43, 0x88523c},
        {"hardened_clay", 0x985c43, 0x88523c}, {"white_terracotta", 0xd4b3a2, 0xc7a595},
        {"orange_terracotta", 0xa7592b, 0x994e25}, {"yellow_terracotta", 0xbc8731, 0xae792b},
        {"red_terracotta", 0x963e32, 0x87352c}, {"brown_terracotta", 0x674936, 0x5a3e2e},
        {"light_gray_terracotta", 0x87716a, 0x79635e}, {"bricks", 0xa46a56, 0x8d5847},
        {"brick_block", 0xa46a56, 0x8d5847}, {"mud", 0x403e43, 0x36353c},
        {"packed_mud", 0x947155, 0x836348}, {"mud_bricks", 0x9a7a62, 0x8a6b54},
        {"muddy_mangrove_roots", 0x634f3b, 0x544434}, {"mangrove_roots", 0x5c472e, 0x4f3d26},
        {"dirt_with_roots", 0x8d654a, 0x78543d}, {"coarse_dirt", 0x7c5b41, 0x6c4d37},
        {"podzol", 0x644925, 0x805c40}, {"mycelium", 0x886e82, 0x805c40},
        {"grass_path", 0x957742, 0x805c40}, {"dirt_path", 0x957742, 0x805c40},
        {"farmland", 0x775437, 0x805c40}, {"red_sand", 0xc37139, 0xaf6130},
        {"red_sandstone", 0xb96630, 0xa25a2b}, {"packed_ice", 0x8faff2, 0x7799dc},
        {"blue_ice", 0x70a1ec, 0x598ad9}, {"iron_ore", 0x9c8b82, 0x897a71},
        {"gold_ore", 0xaa9664, 0x988455}, {"coal_ore", 0x67676a, 0x56575a},
        {"copper_ore", 0x8b8978, 0x787a6c}, {"redstone_ore", 0xa16e70, 0x8d5f61},
        {"lapis_ore", 0x6d7899, 0x5b678d}, {"diamond_ore", 0x779c9e, 0x68898b},
        {"emerald_ore", 0x779b83, 0x668872}, {"deepslate_coal_ore", 0x4c4d53, 0x404147},
        {"deepslate_iron_ore", 0x695c59, 0x584e4d}, {"deepslate_gold_ore", 0x7d704e, 0x6b5e42},
        {"deepslate_copper_ore", 0x68665b, 0x55574e}, {"deepslate_redstone_ore", 0x745153, 0x624447},
        {"deepslate_lapis_ore", 0x515a77, 0x454c68}, {"deepslate_diamond_ore", 0x537579, 0x496367},
        {"deepslate_emerald_ore", 0x557764, 0x496454}, {"bamboo_block", 0xb49b55, 0x6d8436},
        {"stripped_bamboo_block", 0xc2ac67, 0xb7a051}, {"bamboo_planks", 0xc7ab5a, 0xb2974d},
        {"bamboo_mosaic", 0xbf9e4c, 0xac9146}, {"cactus", 0x689136, 0x4e752a},
        {"netherrack", 0x72383a, 0x642d31}, {"crimson_nylium", 0x943a40, 0x6a3036},
        {"warped_nylium", 0x3b8983, 0x703c42}, {"nether_wart_block", 0x8e2024, 0x801d21},
        {"warped_wart_block", 0x197b78, 0x166c68}, {"basalt", 0x616069, 0x4f4e54},
        {"blackstone", 0x38313c, 0x2f2831}, {"gilded_blackstone", 0x524238, 0x463830},
        {"soul_sand", 0x514035, 0x433329}, {"soul_soil", 0x49382f, 0x3e3029},
        {"magma", 0xab4a24, 0x953b20}, {"glowstone", 0xd8a463, 0xc08b4d},
        {"shroomlight", 0xf5a242, 0xdf8734}, {"nether_gold_ore", 0x895037, 0x763f31},
        {"quartz_ore", 0x9a6960, 0x875852}, {"nether_quartz_ore", 0x9a6960, 0x875852},
        {"ancient_debris", 0x64433a, 0x55403a}, {"nether_brick", 0x46262d, 0x3c2027},
        {"red_nether_brick", 0x562027, 0x491920}, {"end_stone", 0xdcdca1, 0xcac98c},
        {"end_bricks", 0xd5d2a0, 0xc4c18e}, {"purpur_block", 0xab80ab, 0x986f9b},
        {"purpur_pillar", 0xb28ab4, 0xa37aa6}, {"obsidian", 0x221b33, 0x1a1529},
        {"crying_obsidian", 0x38244b, 0x2c1c3e}, {"azalea_leaves", 0x638a39, 0x527532},
        {"flowering_azalea_leaves", 0x83724b, 0x607a35}, {"azalea_leaves_flowered", 0x83724b, 0x607a35},
        {"amethyst_block", 0x8c63c4, 0x7750ad}, {"budding_amethyst", 0x8a5ec2, 0x754aa9},
        {"sculk", 0x102127, 0x0b181d}, {"pumpkin", 0xc67618, 0xb86614},
        {"melon_block", 0x779325, 0x678321}, {"hay_block", 0xc4a42c, 0xb08f24},
        {"bee_nest", 0xd4a94c, 0xc3963c}, {"raw_copper_block", 0x9c6a4f, 0x8a5b42},
        {"raw_iron_block", 0xa68970, 0x91755d}, {"waxed_copper", 0xc06b4f, 0xae5d43},
        {"waxed_cut_copper", 0xbf6a4e, 0xad5c42}, {"waxed_oxidized_copper", 0x52a384, 0x458e72},
    };
    for (const auto& solid : solids) add(solid.name, solid.top, solid.side);
    for (const auto name : {"seagrass", "tall_seagrass", "kelp", "kelp_plant"}) {
        add(name, 0x4f7533, 0x3f6229, SpanFlags::Translucent, 0.55F);
    }
    for (const auto name : {"reeds", "sugar_cane", "bamboo"}) {
        add(name, 0x769e44, 0x648739, SpanFlags::Translucent, 0.65F);
    }
    for (const auto name : {
        "short_grass", "tall_grass", "tallgrass", "fern", "large_fern", "double_plant",
        "leaf_litter", "bush", "firefly_bush", "wildflowers", "pink_petals", "deadbush",
        "poppy", "dandelion", "yellow_flower", "red_flower", "blue_orchid", "allium",
        "azure_bluet", "red_tulip", "orange_tulip", "white_tulip", "pink_tulip",
        "oxeye_daisy", "cornflower", "lily_of_the_valley", "sunflower", "lilac",
        "rose_bush", "peony", "brown_mushroom", "red_mushroom", "sweet_berry_bush",
        "glow_lichen", "vine", "hanging_roots", "sculk_vein", "cocoa", "web",
        "torch", "wall_torch", "soul_torch", "redstone_torch", "rail", "golden_rail",
        "detector_rail", "activator_rail", "ladder", "wooden_button", "stone_button",
        "lever", "moss_carpet", "waterlily", "small_amethyst_bud", "medium_amethyst_bud",
        "large_amethyst_bud", "amethyst_cluster", "pointed_dripstone", "oak_fence"
    }) {
        add(name, 0, 0, SpanFlags::None, 0.0F);
    }
    add("bubble_column", 0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F);
    add("frosted_ice", 0xa5c9f8, 0x86ace1, SpanFlags::Translucent, 0.76F);
    add("flowing_lava", 0xff8b22, 0xe95115);
}

MaterialStyle ColorLut::lookup(std::string_view material) const {
    if (const auto it = overrides_.find(material); it != overrides_.end()) {
        return it->second;
    }
    if (const auto it = defaults_.find(material); it != defaults_.end()) {
        return it->second;
    }
    return fallback_;
}

void ColorLut::replaceOverrides(Table overrides) {
    for (const auto& [name, value] : overrides) {
        const auto validChannel = [](float channel) { return channel >= 0.0F && channel <= 1.0F; };
        const bool validSurface = value.surface == SpanFlags::None || value.surface == SpanFlags::Opaque
            || value.surface == SpanFlags::Water || value.surface == SpanFlags::Translucent;
        if (name.empty() || !validSurface || !validChannel(value.alpha) ||
            !std::ranges::all_of(value.topLinear, validChannel) ||
            !std::ranges::all_of(value.sideLinear, validChannel)) {
            throw std::invalid_argument("Invalid material color override");
        }
    }
    overrides_ = std::move(overrides);
}

} // namespace horizon::lod
