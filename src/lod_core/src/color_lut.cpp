#include "biome_climate.hpp"
#include "horizon/lod_core/color_lut.hpp"
#include "block_light.hpp"
#include "photon_material.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <span>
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

constexpr std::uint32_t kBlockVariantBits = 3;
constexpr std::uint32_t kBlockKeyNames = 1u << (16 - kBlockVariantBits);

enum class BlockFamily { Plain, Pillar, TallPlant, Seagrass, Campfire };

BlockFamily blockFamily(std::string_view material) noexcept {
    if (isPillar(material)) return BlockFamily::Pillar;
    if (isTallFlower(material) || material == "minecraft:tall_grass" || material == "minecraft:large_fern")
        return BlockFamily::TallPlant;
    if (material == "minecraft:seagrass") return BlockFamily::Seagrass;
    if (material == "minecraft:campfire" || material == "minecraft:soul_campfire") return BlockFamily::Campfire;
    return BlockFamily::Plain;
}

std::span<const std::string_view> blockStates(BlockFamily family) noexcept {
    static constexpr std::string_view plain[]{""};
    static constexpr std::string_view pillar[]{"pillar_axis=y", "pillar_axis=x", "pillar_axis=z"};
    static constexpr std::string_view tallPlant[]{"upper_block_bit=0", "upper_block_bit=1"};
    static constexpr std::string_view seagrass[]{"", "sea_grass_type=double_bot", "sea_grass_type=double_top"};
    static constexpr std::string_view campfire[]{"extinguished=0", "extinguished=1"};
    switch (family) {
    case BlockFamily::Pillar: return pillar;
    case BlockFamily::TallPlant: return tallPlant;
    case BlockFamily::Seagrass: return seagrass;
    case BlockFamily::Campfire: return campfire;
    case BlockFamily::Plain: break;
    }
    return plain;
}

std::uint32_t blockVariant(BlockFamily family, std::uint8_t shape) noexcept {
    switch (family) {
    case BlockFamily::Pillar: return shape == 0xe1 ? 1u : shape == 0xe2 ? 2u : 0u;
    case BlockFamily::TallPlant: return shape == 0xc1 ? 1u : 0u;
    case BlockFamily::Seagrass: return shape == kLowerSeagrassShape ? 1u : shape == kUpperSeagrassShape ? 2u : 0u;
    case BlockFamily::Campfire: return shape == kExtinguishedCampfireShape ? 1u : 0u;
    case BlockFamily::Plain: break;
    }
    return 0u;
}

MaterialStyle style(std::uint32_t top, std::uint32_t side,
                    SpanFlags surface = SpanFlags::Opaque, float alpha = 1.0F) {
    return {linearRgb(top), linearRgb(side), surface, alpha};
}

} // namespace

std::uint64_t ColorLut::nextStyleGeneration() noexcept {
    static std::atomic_uint64_t next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

bool TesseraVisuals::probesCtm(const std::string& material, unsigned face, std::uint8_t mask,
                              int x, int y, int z, bool above) const {
    if (ctmRaw) {
        std::array<char, 256> buffer;
        return ctmRaw(material.c_str(), face, mask, x, y, z, above, buffer.data(), int(buffer.size())) > 0;
    }
    return ctm && !ctm(material, face, mask, x, y, z, above).empty();
}

ColorLut::ColorLut() {
    static const auto defaults = makeDefaults();
    data_ = defaults;
}

std::shared_ptr<const ColorLut::Data> ColorLut::makeDefaults() {
    auto data = std::make_shared<Data>();
    Table defaults_{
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
        {"minecraft:bubble_column", style(0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F)},
        {"minecraft:glass", style(0xb4dae5, 0x98c1c9, SpanFlags::Translucent, 0.32F)},
        {"minecraft:tinted_glass", style(0x302c31, 0x29252b, SpanFlags::Translucent, 0.65F)},
        {"minecraft:stained_glass", style(0xdadada, 0xc4c4c4, SpanFlags::Translucent, 0.42F)},
        {"minecraft:stained_glass_pane", style(0xdadada, 0xc4c4c4, SpanFlags::Translucent, 0.42F)},
        {"minecraft:ice", style(0x9cc8fa, 0x82b0e9, SpanFlags::Translucent, 0.72F)},
        {"minecraft:lava", style(0xff8b22, 0xe95115)}
    };
    data->fallback = style(0xab9b91, 0x8a7b74);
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
    for (const auto name : {"bamboo"}) {
        add(name, 0x769e44, 0x648739);
    }
    for (const auto name : {"short_grass", "tall_grass", "tallgrass", "fern", "large_fern"})
        add(name, 0x79a753, 0x79a753);
    for (const auto name : {
        "double_plant",
        "bush", "firefly_bush",
        "poppy", "dandelion", "yellow_flower", "red_flower", "blue_orchid", "allium",
        "azure_bluet", "red_tulip", "orange_tulip", "white_tulip", "pink_tulip",
        "oxeye_daisy", "cornflower", "lily_of_the_valley", "sunflower", "lilac",
        "rose_bush", "peony", "brown_mushroom", "red_mushroom", "sweet_berry_bush",
        "glow_lichen", "vine", "hanging_roots", "sculk_vein", "cocoa", "web",
        "torch", "wall_torch", "soul_torch", "rail", "golden_rail",
        "detector_rail", "activator_rail", "wooden_button", "stone_button",
        "lever", "small_amethyst_bud", "medium_amethyst_bud",
        "large_amethyst_bud", "amethyst_cluster", "pointed_dripstone"
    }) {
        add(name, 0, 0, SpanFlags::None, 0.0F);
    }
    add("glass_pane", 0xb4dae5, 0x98c1c9, SpanFlags::Translucent, 0.32F);
    add("pink_petals", 0xeaa1bc, 0xd890a9);
    add("wildflowers", 0xe8c54c, 0xcfad42);
    add("leaf_litter", 0xa37546, 0x896039);
    add("pale_moss_carpet", 0x77806c, 0x707965);
    add("carpet", 0xe9ecec, 0xe9ecec);
    add("chorus_plant",0x604260,0x513650);
    add("chorus_flower",0x976f99,0x805983);
    add("reeds",0x91ba58,0x91ba58);
    add("sugar_cane",0x91ba58,0x91ba58);
    add("waterlily",0x208030,0x208030);
    add("ladder",0xa78450,0xa78450);
    add("campfire",0xc97732,0x674a33);
    add("soul_campfire",0x52bfc1,0x674a33);
    add("trapped_chest",0xaa7a38,0x996c30);
    add("end_rod", 0xeee7db, 0xeae4da);
    add("portal", 0x7123b7, 0x7123b7, SpanFlags::Translucent, 0.83F);
    add("bubble_column", 0x4380cf, 0x366bb6, SpanFlags::Water, 0.65F);
    add("frosted_ice", 0xa5c9f8, 0x86ace1, SpanFlags::Translucent, 0.76F);
    add("flowing_lava", 0xff8b22, 0xe95115);
    struct Dye { const char* name; unsigned dye, clay; };
    constexpr Dye dyes[]{
        {"white",0xe9ecec,0xd1b2a1},{"orange",0xf07613,0xa25428},{"magenta",0xbd44b3,0x95586c},
        {"light_blue",0x3aafd9,0x716c89},{"yellow",0xf8c627,0xba8524},{"lime",0x70b919,0x677535},
        {"pink",0xed8dac,0xa14e4e},{"gray",0x404549,0x392a23},{"light_gray",0x989da0,0x876b62},
        {"cyan",0x158991,0x565b5b},{"purple",0x792aac,0x764656},{"blue",0x35399d,0x4a3b5b},
        {"brown",0x724728,0x4d3323},{"green",0x546d1b,0x4c532a},{"red",0xa12722,0x8f3d2f},
        {"black",0x141519,0x251710}};
    constexpr unsigned concrete[]{0xcfd5d6,0xe06101,0xa9309f,0x2389c6,0xf0af15,0x5ea818,0xd5658e,0x36393d,
        0x7d7d73,0x157788,0x641f9c,0x2c2e8f,0x603b1f,0x495b24,0x8e2020,0x080a0f};
    constexpr unsigned powder[]{0xe1e3e3,0xe3831f,0xc053b8,0x4ab4d5,0xe8c736,0x7ebd2a,0xe69ab5,0x4c5154,
        0x9a9a94,0x24939d,0x8337b1,0x46499e,0x7e5536,0x61772e,0xa83732,0x191b20};
    for (std::size_t i = 0; i < std::size(dyes); ++i) {
        const auto& dye = dyes[i];
        for (const auto suffix : {"wool","carpet","concrete","concrete_powder","terracotta","stained_glass","stained_glass_pane",
                                  "glazed_terracotta","shulker_box","bed"}) {
            const std::string_view type(suffix);
            auto rgb = dye.dye;
            if (type == "terracotta") rgb = dye.clay;
            else if (type == "concrete") rgb = concrete[i];
            else if (type == "concrete_powder") rgb = powder[i];
            const bool glass = type.starts_with("stained_glass");
            add(std::string(dye.name) + "_" + suffix, rgb, rgb,
                glass ? SpanFlags::Translucent : SpanFlags::Opaque, glass ? 0.42F : 1.0F);
        }
    }
    constexpr Solid furniture[]{
        {"daylight_detector",0xab987e,0x796043},{"nether_bricks",0x46262d,0x3c2027},
        {"barrel",0x896636,0x705330},{"bookshelf",0xa78652,0x846541},{"crafting_table",0x98683c,0x835f3c},
        {"bed",0xb34338,0x976d41},{"beehive",0xb99559,0xad8346},{"beacon",0x93dbd8,0x77b7b5},
        {"blast_furnace",0x565654,0x5d5857},{"bone_block",0xd6cfaa,0xe5dec5},{"brain_coral_block",0xd45ba2,0xc44d94},
        {"dead_brain_coral_block",0x81796e,0x746c62},{"cake",0xe8d5be,0xb77655},{"cartography_table",0x8f7854,0x705031},
        {"cauldron",0x393939,0x444444},{"chest",0xaa7a38,0x996c30},{"coal_block",0x181818,0x191919},
        {"composter",0x775630,0x986a36},{"conduit",0x9d9275,0xa69b82},{"decorated_pot",0x95583f,0x935037},
        {"dispenser",0x777777,0x797979},{"dropper",0x777777,0x777777},{"dragon_egg",0x241b2d,0x231b2d},
        {"dried_kelp_block",0x3c4633,0x3a422f},{"emerald_block",0x32bd64,0x25ad58},
        {"enchanting_table",0x8a4845,0x342736},{"ender_chest",0x293b36,0x263532},
        {"fletching_table",0xb7a57c,0xb69967},{"furnace",0x777777,0x696969},{"gold_block",0xf7d742,0xecc736},
        {"grindstone",0x939492,0x868784},{"hopper",0x474747,0x454545},{"iron_block",0xd8d8d8,0xcdcdcd},
        {"iron",0xc4c4c4,0xbcbcbc},{"jukebox",0x794935,0x88573d},{"lectern",0xb28b57,0x997349},
        {"lodestone",0x939594,0x808183},{"loom",0xa38966,0x96714b},{"mob_spawner",0x354448,0x303d42},
        {"observer",0x626262,0x676767},{"ochre_froglight",0xf6d993,0xedca7f},
        {"pearlescent_froglight",0xf0c9e5,0xe6c3df},{"piston",0xa18c61,0x827b6c},{"sticky_piston",0x89a36a,0x827b6c},
        {"prismarine",0x639f91,0x60988d},{"quartz",0xe7e0d7,0xdfd9cd},{"quartz_block",0xe7e0d7,0xdfd9cd},
        {"quartz_pillar",0xe7e0d7,0xdddad1},{"redstone_block",0xb52009,0xab1c07},{"redstone_lamp",0x76502f,0x785131},
        {"sea_lantern",0xb4d2c7,0xa9cdc2},{"smithing_table",0x423d42,0x46352c},{"smoker",0x68513d,0x5b5550},
        {"stonecutter_block",0x808080,0x74706a},{"undyed_shulker_box",0x956899,0x916495},
        {"copper",0xc47754,0xb96d4b},{"copper_block",0xc47754,0xb96d4b},{"exposed_copper",0xa27e68,0x94715e},
        {"weathered_copper",0x6b997c,0x628b72},{"oxidized_copper",0x529d83,0x498e77}};
    for (const auto& item : furniture) add(item.name,item.top,item.side);
    add("wheat",0xc3a649,0xb3953c);
    for (const auto name : {"chain","lantern","candle","flower_pot","skull","anvil","bell",
        "beetroot","big_dripleaf","brewing_stand","carrots","fire",
        "frame","glow_frame","nether_wart","piston_arm_collision","pumpkin_stem","redstone_wire",
        "scaffolding","sea_pickle","torchflower","trip_wire","tripwire_hook","turtle_egg","wall_sign"}) add(name,0,0,SpanFlags::None,0.0F);
    data->blocks.reserve(defaults_.size());
    for (const auto& [name, value] : defaults_) data->blocks[name].defaults = value;
    data->indexBlocks();
    return data;
}

std::uint32_t ColorLut::MaterialLookup::blockKey(std::string_view material, std::uint8_t shape) const noexcept {
    return index == 0 ? 0u : index << kBlockVariantBits | blockVariant(blockFamily(material), shape);
}

std::uint8_t ColorLut::MaterialLookup::emission(std::string_view material, std::uint8_t shape) const noexcept {
    if (shape == kExtinguishedCampfireShape) return 0;
    return emissionOverride ? *emissionOverride : detail::vanillaEmission(material);
}

std::uint32_t ColorLut::blockKey(std::string_view material, std::uint8_t shape) const noexcept {
    MaterialLookup value{};
    if (const auto* entry = data_->find(material)) value.index = entry->index;
    return value.blockKey(material, shape);
}

std::vector<std::pair<std::string, std::uint32_t>> ColorLut::blockKeys() const {
    std::vector<std::pair<std::string, std::uint32_t>> keys;
    std::vector<const decltype(Data::blocks)::value_type*> indexed;
    for (const auto& block : data_->blocks)
        if (block.second.index) indexed.push_back(&block);
    std::ranges::sort(indexed, {}, [](const auto* block) { return block->second.index; });
    for (const auto* block : indexed) {
        const auto& [name, entry] = *block;
        const auto states = blockStates(blockFamily(name));
        for (std::uint32_t variant = 0; variant < states.size(); ++variant)
            keys.emplace_back(states[variant].empty() ? name : name + "[" + std::string(states[variant]) + "]",
                              entry.index << kBlockVariantBits | variant);
    }
    return keys;
}

void ColorLut::Data::indexBlocks() {
    longestBlockName = 0;
    std::vector<decltype(blocks)::value_type*> indexed;
    indexed.reserve(blocks.size());
    for (auto& block : blocks) {
        longestBlockName = std::max(longestBlockName, block.first.size());
        block.second.index = 0;
        if (block.second.defaults || block.second.overrideStyle) indexed.push_back(&block);
    }
    std::ranges::sort(indexed, {}, [](const auto* block) -> const std::string& { return block->first; });
    for (std::uint32_t index = 1; index < kBlockKeyNames && index <= indexed.size(); ++index)
        indexed[index - 1]->second.index = index;
}

std::uint8_t ColorLut::emission(std::string_view material, std::uint8_t shape) const noexcept {
    MaterialLookup value{};
    if (const auto* entry = data_->find(material)) value.emissionOverride = entry->emission;
    return value.emission(material, shape);
}

const BlockModel* ColorLut::model(std::string_view name) const noexcept {
    const auto* entry = data_->find(name);
    return entry ? entry->model.get() : nullptr;
}

ColorLut::MaterialLookup ColorLut::describe(std::string_view material) const {
    const auto* entry = data_->find(material);
    auto value = lookup(*data_, entry, material);
    return {value, entry ? entry->model.get() : nullptr, entry ? entry->emission : std::nullopt, entry ? entry->index : 0};
}

MaterialStyle ColorLut::lookup(std::string_view material) const {
    return lookup(*data_, data_->find(material), material);
}

MaterialStyle ColorLut::lookup(const Data& data, const BlockEntry* entry, std::string_view material) {
    if (isInvisibleTechnicalBlock(material)) return style(0, 0, SpanFlags::None, 0.0F);
    if (entry && entry->overrideStyle) return *entry->overrideStyle;
    if (isAnvil(material)) return style(0x525253,0x484849);
    if (material == "minecraft:redstone_torch") return style(0xff4433,0x966327);
    if (material == "minecraft:unlit_redstone_torch") return style(0x762820,0x715133);
    if (isTorch(material)) return style(0xffc868,0x966327);
    if (isChain(material)) return style(0x626575, 0x484b56);
    if (material == "minecraft:lantern") return style(0xefaa54, 0xe99a40);
    if (material == "minecraft:soul_lantern") return style(0x66dada, 0x37bcca);
    if (material == "minecraft:deadbush" || material == "minecraft:dead_bush") return style(0x997037, 0x997037);
    if (isSingleFlower(material) || isTallFlower(material)) return style(0x839858, 0x839858);
    if (material == "minecraft:iron_bars") return style(0x898b8b, 0x898b8b);
    if (material == "minecraft:moss_carpet") return style(0x627a32, 0x627a32);
    if (material == "minecraft:end_portal" || material == "minecraft:end_gateway") return style(0x060b10, 0x060b10);
    if (material == "minecraft:end_portal_frame") return style(0x4b7766, 0x5c806a);
    if (material == "minecraft:daylight_detector_inverted") return style(0x8798a8, 0x796043);
    if (material == "minecraft:lava_cauldron") return style(0xe95115, 0x444444);
    if (entry && entry->defaults) return *entry->defaults;
    const auto colon = material.find(':');
    auto name = material.substr(colon == material.npos ? 0 : colon + 1);
    if (name.empty()) return data.fallback;
    for (auto suffix : {"_carpet","_banner","_sign","_button","_pressure_plate","_pane","_chain",
                        "_lantern","_candle","_skull","_head","_anvil","_torch","_rail","_sapling","_coral",
                        "_coral_fan","_wall_fan","_lightning_rod","_repeater","_comparator","_campfire","_fire"}) {
        if (name.ends_with(suffix)) return style(0,0,SpanFlags::None,0);
    }
    for (;;) {
        constexpr std::string_view prefix = "minecraft:";
        for (std::string_view ending : {"", "s", "_planks"}) {
            const auto length = prefix.size() + name.size() + ending.size();
            if (length > data.longestBlockName) continue;
            // Resource identifiers are almost always short. A long registered alias
            // still resolves without creating a temporary owning lookup key.
            if (const auto* alias = data.findAlias(prefix, name, ending)) {
                if (alias->overrideStyle) return *alias->overrideStyle;
                if (alias->defaults) return *alias->defaults;
            }
        }
        const auto before = name;
        for (std::string_view suffix : {"_double_slab","_slab","_stairs","_wall","_fence_gate","_fence","_trapdoor","_door","_shelf"}) {
            if (name.ends_with(suffix)) { name.remove_suffix(suffix.size()); break; }
        }
        if (before != name) continue;
        for (std::string_view prefix : {"waxed_","polished_","chiseled_","smooth_","cut_","cracked_","mossy_",
                                        "infested_","stripped_","lit_","normal_","suspicious_"}) {
            if (name.starts_with(prefix)) { name.remove_prefix(prefix.size()); break; }
        }
        if (before != name) continue;
        if (name == "powder_snow") name = "snow";
        else if (name == "wooden" || name == "fence" || name == "fence_gate" || name == "trapdoor") name = "oak_planks";
        else break;
    }
    return data.fallback;
}

std::uint16_t ColorLut::ctmId(std::string_view material) const noexcept {
    const auto* entry = data_->find(material);
    return entry ? entry->ctmId : 0;
}

std::uint32_t ColorLut::ctmFaceId(std::uint16_t ctmId, unsigned face, std::uint8_t neighbours,
                                  int x, int y, int z, bool aboveSame, std::uint32_t original) const {
    if (!ctmEnabled() || !original || face >= 6 || ctmId == 0 || ctmId > data_->ctmIdNames.size()) return 0;

    // Cache full coordinates unless the provider explicitly certifies all rules
    // for this material. Negative results are cached in the same bounded table.
    struct Entry {
        std::uint64_t generation{};
        std::uint32_t context{}, atlasFace{};
        std::array<int, 3> position{};
    };
    static thread_local std::array<Entry, 4096> cache;
    const std::uint32_t context = (std::uint32_t{ctmId} << 12u) | (face << 9u) |
                                  (aboveSame ? 256u : 0u) | neighbours;
    const auto position = data_->ctmPositionIndependent[ctmId - 1] ? std::array{0, 0, 0} : std::array{x, y, z};
    std::uint32_t hash = context;
    for (const auto axis : position) hash = (hash ^ static_cast<std::uint32_t>(axis)) * 0x9e3779b1u;
    hash ^= hash >> 16u;
    auto& entry = cache[hash % cache.size()];
    if (entry.generation != data_->ctmCacheGeneration || entry.context != context || entry.position != position) {
        const auto findFace = [&](std::string_view name) {
            const auto found = data_->ctmFaces.find(name);
            return found == data_->ctmFaces.end() ? 0u : found->second;
        };
        const auto& material = data_->ctmIdNames[ctmId - 1];
        std::uint32_t atlasFace{};
        if (data_->tesseraVisuals->ctmRaw) {
            const auto query = [&](char* out, int capacity) {
                return data_->tesseraVisuals->ctmRaw(material.c_str(), face, neighbours, x, y, z, aboveSame, out, capacity);
            };
            std::array<char, 256> buffer;
            const auto length = query(buffer.data(), int(buffer.size()));
            if (length > 0 && length <= int(buffer.size())) {
                atlasFace = findFace({buffer.data(), static_cast<std::size_t>(length)});
            } else if (length > int(buffer.size())) {
                // Preserve long registered texture names without paying for storage on ordinary queries.
                thread_local std::vector<char> longName;
                longName.resize(length);
                const auto written = query(longName.data(), length);
                if (written > 0 && written <= length)
                    atlasFace = findFace({longName.data(), static_cast<std::size_t>(written)});
            }
        } else {
            atlasFace = findFace(data_->tesseraVisuals->ctm(material, face, neighbours, x, y, z, aboveSame));
        }
        entry = {data_->ctmCacheGeneration, context, atlasFace, position};
    }
    return entry.atlasFace == 0 ? 0 : (original & ~0xFFFFU) | entry.atlasFace;
}

std::uint32_t ColorLut::ctmFace(std::string_view material, unsigned face, std::uint8_t neighbours,
                                int x, int y, int z, bool aboveSame, std::uint32_t original) const {
    return ctmFaceId(ctmId(material), face, neighbours, x, y, z, aboveSame, original);
}

MaterialStyle ColorLut::tinted(std::string_view material, std::string_view biome) const {
    return tinted(lookup(material), material, biome);
}

MaterialStyle ColorLut::tinted(MaterialStyle result, std::string_view material, std::string_view biome) const {
    if (result.bakedFaces >= 0) return result;
    if (material == "minecraft:waterlily") {
        result.textureTint = linearRgb(data_->lilyPadTint);
        return result;
    }
    const bool grass = material == "minecraft:grass" || material == "minecraft:grass_block";
    const bool leaves = biomeTintedLeaves(material) || material == "minecraft:spruce_leaves" ||
                        material == "minecraft:birch_leaves";
    if (!grass && !leaves && !isGrassPlant(material) && !isReeds(material) && material != "minecraft:leaf_litter" && result.surface != SpanFlags::Water) return result;
    if (biome.starts_with("minecraft:")) biome.remove_prefix(10);
    const auto index = detail::biomeClimateIndex(biome);
    const auto& palette = data_->biomeColors.empty() ? detail::biomeClimates[index].fallback : data_->biomeColors[index];
    unsigned vegetation = palette[leaves ? 1 : material == "minecraft:leaf_litter" ? 2 : 0];
    unsigned water = 0x448bca;
    const auto has = [&](std::string_view part) { return biome.find(part) != biome.npos; };
    if (has("swamp")) water = 0x617b64;
    else if (has("ice_plains") || has("taiga") || has("snow") || has("frozen")) water = 0x435eaf;
    else if (has("warm_ocean")) water = has("lukewarm") ? 0x45a4bd : 0x43c5bc;
    else if (has("cold_ocean")) water = 0x405ead;
    if (result.surface == SpanFlags::Water) {
        auto it = data_->waterColors.find(biome);
        if (it == data_->waterColors.end()) it = data_->waterColors.find("default");
        if (it != data_->waterColors.end()) water = it->second;
        result.textureTint = result.topLinear = linearRgb(water);
        result.sideLinear = result.topLinear;
    } else {
        if (material == "minecraft:spruce_leaves") vegetation = 0x619961;
        if (material == "minecraft:birch_leaves") vegetation = 0x80a755;
        const auto tint = linearRgb(vegetation);
        result.textureTint = tint;
        const auto plains = linearRgb(0x91bd59);
        for (int i = 0; i < 3; ++i) {
            const float multiplier = tint[i] / plains[i];
            result.topLinear[i] = std::min(1.0F, result.topLinear[i] * multiplier);
            if (leaves) result.sideLinear[i] = std::min(1.0F, result.sideLinear[i] * multiplier);
        }
    }
    return result;
}

std::uint64_t ColorLut::meshFingerprint() const {
    std::uint64_t hash = 14695981039346656037ULL;
    // 固定字节序，不依赖对象布局。
    const auto add = [&](auto value) {
        for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
            hash ^= static_cast<std::uint8_t>(value >> (byte * 8U));
            hash *= 1099511628211ULL;
        }
    };
    const auto size = [&](const auto& items) { add(static_cast<std::uint64_t>(items.size())); };
    const auto text = [&](std::string_view name) {
        size(name);
        for (const auto byte : name) add(static_cast<std::uint8_t>(byte));
    };
    const auto real = [&](float value) { add(std::bit_cast<std::uint32_t>(value)); };
    const auto material = [&](const MaterialStyle& value) {
        for (const auto c : value.topLinear) real(c);
        for (const auto c : value.sideLinear) real(c);
        add(static_cast<std::uint8_t>(value.surface));
        add(static_cast<std::uint8_t>(value.bakedFaces));
        add(static_cast<std::uint8_t>(value.bakedOpaqueBoundary));
        real(value.alpha);
        for (const auto face : value.faces) add(face);
        for (const auto c : value.textureTint) real(c);
    };
    const auto visitSorted = [&](const auto& entries, const auto& select, const auto& emit) {
        using Entry = typename std::remove_cvref_t<decltype(entries)>::value_type;
        std::vector<const Entry*> ordered;
        for (const auto& entry : entries)
            if (select(entry.second)) ordered.push_back(&entry);
        std::ranges::sort(ordered, {}, [](const auto* entry) -> const std::string& { return entry->first; });
        size(ordered);
        for (const auto* entry : ordered) {
            text(entry->first);
            emit(entry->second);
        }
    };
    const auto field = [&](auto member, const auto& emit) {
        visitSorted(data_->blocks, [&](const BlockEntry& value) { return bool(value.*member); },
                    [&](const BlockEntry& value) { emit(value.*member); });
    };
    const auto model = [&](const BlockModel& faces) {
        size(faces);
        for (const auto& face : faces) {
            for (const auto& corner : face.corners)
                for (const auto coord : corner) add(static_cast<std::uint16_t>(coord));
            for (const auto axis : face.normal) add(static_cast<std::uint8_t>(axis));
            add(face.texture);
            add(static_cast<std::uint8_t>(face.doubleSided));
            for (const auto& uv : face.uv)
                for (const auto coord : uv) add(coord);
        }
    };

    // Mesh generation revision. Rebuild derived pages while retaining recorded voxels.
    add(std::uint32_t{28}); // Meshing uses native light from observed all-air halos.
    add(v2::photonMaterialFingerprint());
    add(data_->lilyPadTint);
    field(&BlockEntry::emission, [&](auto value) { add(*value); });
    field(&BlockEntry::defaults, [&](const auto& value) { material(*value); });
    field(&BlockEntry::overrideStyle, [&](const auto& value) { material(*value); });
    material(data_->fallback);
    add(data_->snowyGrassFace);
    size(data_->biomeColors);
    for (const auto& palette : data_->biomeColors) for (auto rgb : palette) add(rgb);
    visitSorted(data_->waterColors, [](auto) { return true; }, add);
    for (const auto face : data_->wheatFaces) add(face);
    add(data_->tesseraVisuals ? data_->tesseraVisuals->revision : std::uint64_t{});
    field(&BlockEntry::ctmId, add);
    visitSorted(data_->ctmFaces, [](auto) { return true; }, add);

    add(static_cast<std::uint32_t>(FaceTextureAtlas::width));
    add(static_cast<std::uint32_t>(FaceTextureAtlas::texelsPerFace));
    add(static_cast<std::uint8_t>(data_->atlas != nullptr));
    if (data_->atlas) {
        size(data_->atlas->faces);
        for (const auto& face : data_->atlas->faces)
            for (const auto pixel : face) add(pixel);
        const auto index = [&](const auto& entries) {
            size(entries);
            for (const auto& [face, value] : entries) {
                add(face);
                add(value);
            }
        };
        index(data_->atlas->animations);
        index(data_->atlas->distantLeaves);
    }

    field(&BlockEntry::model, [&](const auto& faces) { model(*faces); });
    add(static_cast<std::uint8_t>(nativeModels != nullptr));
    if (nativeModels) {
        for (const auto occupancy : nativeModels->stairOccupancy) add(occupancy);
    }
    return hash == 0 ? 1 : hash;
}

void ColorLut::Data::setOverrides(const Table& overrides) {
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
    for (auto& [name, entry] : blocks) entry.overrideStyle.reset();
    std::erase_if(blocks, [](const auto& pair) {
        const auto& entry = pair.second;
        return !entry.defaults && !entry.model && !entry.emission && !entry.ctmId;
    });
    for (const auto& [name, value] : overrides) blocks[name].overrideStyle = value;
    indexBlocks();
}

void ColorLut::replaceOverrides(Table overrides) {
    auto data = std::make_shared<Data>(*data_);
    data->styleGeneration = nextStyleGeneration();
    data->setOverrides(overrides);
    data->atlas.reset();
    data_ = std::move(data);
}

} // namespace horizon::lod
