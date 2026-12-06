#pragma once

#include <array>
#include <map>
#include <string_view>

namespace horizon::lod::detail {

// Bedrock 1.26.60 vanilla biome climate and client appearance. Names sharing
// a climate include legacy Bedrock save IDs and their modern equivalents.
struct BiomeClimate {
    std::string_view names;
    float temperature, downfall;
    std::array<unsigned,3> fallback; // sRGB grass, foliage and dry foliage
    std::array<std::string_view,3> maps; // Empty for a fixed client color.
    bool shadedGrass{};
};
inline constexpr BiomeClimate biomeClimates[] = {
    {"beach deep_dark plains sunflower_plains", 0.8F, 0.4F,
     {0x92bc58, 0x77ab2f, 0xa37546}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"badlands eroded_badlands mesa mesa_bryce mesa_plateau mesa_plateau_mutated mesa_plateau_stone "
     "mesa_plateau_stone_mutated wooded_badlands", 1.0F, 0.0F,
     {0x90814d, 0xaea42a, 0xa38046}, {"", "", "dry_foliage.png"}},
    {"bamboo_jungle bamboo_jungle_hills jungle jungle_hills jungle_mutated", 0.95F, 0.9F,
     {0x58cb3c, 0x30bb0b, 0xa36346}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"basalt_deltas crimson_forest desert desert_hills desert_mutated hell savanna savanna_mutated "
     "savanna_plateau soulsand_valley warped_forest windswept_savanna", 1.0F, 0.0F,
     {0xbeb654, 0xaea42a, 0xa38046}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"birch_forest birch_forest_hills birch_forest_mutated old_growth_birch_forest", 0.6F, 0.6F,
     {0x88ba66, 0x6ba940, 0xa37246}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"birch_forest_hills_mutated flower_forest forest forest_hills", 0.7F, 0.8F,
     {0x79bf5a, 0x59ae30, 0xa36d46}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"cherry_grove", 0.3F, 0.8F,
     {0xb6db61, 0xb6db61, 0x9c754d}, {"", "", "dry_foliage.png"}},
    {"cold_beach snowy_beach", 0.05F, 0.3F,
     {0x82b493, 0x64a278, 0x917958}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"cold_ocean deep_cold_ocean deep_frozen_ocean deep_lukewarm_ocean deep_ocean deep_warm_ocean "
     "lukewarm_ocean ocean river the_end warm_ocean", 0.5F, 0.5F,
     {0x8db870, 0x71a74d, 0xa17448}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"cold_taiga cold_taiga_hills cold_taiga_mutated snowy_taiga", 0.0F, 0.4F,
     {0x80b496, 0x60a17b, 0x8f7a5a}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"dappled_forest", 0.6F, 0.6F,
     {0xdf6827, 0xe68e30, 0x8c3a04}, {"", "", ""}},
    {"dark_forest roofed_forest roofed_forest_mutated", 0.7F, 0.8F,
     {0x507932, 0x59ae30, 0x7b5334}, {"grass.png", "foliage.png", ""}, true},
    {"dripstone_caves", 0.2F, 0.0F,
     {0x8cb489, 0x70a26c, 0x957754}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"extreme_hills extreme_hills_edge extreme_hills_mutated extreme_hills_plus_trees "
     "extreme_hills_plus_trees_mutated stone_beach stony_shore windswept_forest windswept_gravelly_hills "
     "windswept_hills", 0.2F, 0.3F,
     {0x8ab488, 0x6da36b, 0x967753}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"frozen_ocean frozen_river ice_mountains ice_plains legacy_frozen_ocean snowy_mountains "
     "snowy_plains", 0.0F, 0.5F,
     {0x80b496, 0x60a17b, 0x8f7a5a}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"frozen_peaks jagged_peaks snowy_slopes", 0.0F, 0.9F,
     {0x80b496, 0x60a17b, 0x8f7a5a}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"grove", 0.0F, 0.8F,
     {0x80b496, 0x60a17b, 0x8f7a5a}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"ice_plains_spikes ice_spikes", 0.0F, 1.0F,
     {0x80b496, 0x60a17b, 0x8f7a5a}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"jungle_edge jungle_edge_mutated sparse_jungle", 0.95F, 0.8F,
     {0x64c83f, 0x3eb80f, 0xa36646}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"lush_caves", 0.9F, 0.0F,
     {0xb8b55b, 0xa6a432, 0xa37e46}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"mangrove_swamp", 0.8F, 0.9F,
     {0x4c763c, 0x8db127, 0x7b5334}, {"swamp_grass.png", "mangrove_swamp_foliage.png", ""}},
    {"meadow mega_taiga mega_taiga_hills old_growth_pine_taiga redwood_taiga_hills_mutated", 0.3F, 0.8F,
     {0x86b67f, 0x68a55f, 0x9c754d}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"mushroom_fields mushroom_island mushroom_island_shore", 0.9F, 1.0F,
     {0x55ca3f, 0x2bbb0f, 0xa36246}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"old_growth_spruce_taiga redwood_taiga_mutated taiga taiga_hills taiga_mutated", 0.25F, 0.8F,
     {0x86b583, 0x68a464, 0x9a764f}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"pale_garden", 0.7F, 0.8F,
     {0x778272, 0x878d76, 0xa0a69c}, {"", "", ""}},
    {"savanna_plateau_mutated", 1.0F, 0.5F,
     {0x82c343, 0x64b216, 0xa37146}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"stony_peaks", 1.0F, 0.3F,
     {0x9abd4a, 0x82ac1e, 0xa37946}, {"grass.png", "foliage.png", "dry_foliage.png"}},
    {"sulfur_caves", 0.8F, 0.4F,
     {0x92bc58, 0x77ab2f, 0xaba64f}, {"grass.png", "foliage.png", ""}},
    {"swamp swampland", 0.8F, 0.9F,
     {0x4c763c, 0x6a7039, 0x7b5334}, {"swamp_grass.png", "swamp_foliage.png", ""}},
    {"swampland_mutated", 0.8F, 0.5F,
     {0x4c763c, 0x6a7039, 0x7b5334}, {"swamp_grass.png", "swamp_foliage.png", ""}},
};

inline std::size_t biomeClimateIndex(std::string_view name) {
    static const auto indices = [] {
        std::map<std::string_view,std::size_t,std::less<>> result;
        for (std::size_t i = 0; i < std::size(biomeClimates); ++i) {
            auto names = biomeClimates[i].names;
            while (!names.empty()) {
                const auto end = names.find(' ');
                result.emplace(names.substr(0,end), i);
                if (end == names.npos) break;
                names.remove_prefix(end + 1);
            }
        }
        return result;
    }();
    const auto it = indices.find(name);
    return it == indices.end() ? 0 : it->second; // Unknown biome uses plains.
}

} // namespace horizon::lod::detail
