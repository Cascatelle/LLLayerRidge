#pragma once

#include <memory>
#include <string_view>
#include <zstd.h>

namespace horizon::lod_storage::detail {

// Fixed shared raw-content dictionary for HBN3 VoxelNode payloads (common Bedrock block/biome names & headers).
// Immutable across releases so HBN3 records remain permanently readable.
inline constexpr std::string_view kVoxelNodeDictData =
    "HBN1"
    "minecraft:airminecraft:stoneminecraft:deepslateminecraft:grass_blockminecraft:dirt"
    "minecraft:coarse_dirtminecraft:podzolminecraft:waterminecraft:flowing_water"
    "minecraft:sandminecraft:red_sandminecraft:sandstoneminecraft:gravelminecraft:clay"
    "minecraft:graniteminecraft:dioriteminecraft:andesiteminecraft:tuffminecraft:calcite"
    "minecraft:bedrockminecraft:coal_oreminecraft:iron_oreminecraft:copper_ore"
    "minecraft:gold_oreminecraft:redstone_oreminecraft:lapis_oreminecraft:diamond_ore"
    "minecraft:oak_logminecraft:spruce_logminecraft:birch_logminecraft:jungle_log"
    "minecraft:acacia_logminecraft:dark_oak_logminecraft:mangrove_logminecraft:cherry_log"
    "minecraft:oak_leavesminecraft:spruce_leavesminecraft:birch_leavesminecraft:jungle_leaves"
    "minecraft:acacia_leavesminecraft:dark_oak_leavesminecraft:mangrove_leavesminecraft:cherry_leaves"
    "minecraft:azalea_leavesminecraft:leavesminecraft:leaves2minecraft:tallgrass"
    "minecraft:short_grassminecraft:fernminecraft:large_fernminecraft:double_plant"
    "minecraft:snow_layerminecraft:snowminecraft:snow_blockminecraft:powder_snow"
    "minecraft:iceminecraft:packed_iceminecraft:blue_iceminecraft:terracotta"
    "minecraft:netherrackminecraft:soul_sandminecraft:soul_soilminecraft:basalt"
    "minecraft:blackstoneminecraft:end_stoneminecraft:lavaminecraft:obsidian"
    "minecraft:oak_planksminecraft:cobblestoneminecraft:mossy_cobblestoneminecraft:stonebrick"
    "minecraft:glassminecraft:oak_fenceminecraft:oak_slabminecraft:oak_stairs"
    "minecraft:seagrassminecraft:kelpminecraft:sugar_caneminecraft:reeds"
    "minecraft:plainsminecraft:forestminecraft:flower_forestminecraft:birch_forest"
    "minecraft:dark_forestminecraft:taigaminecraft:old_growth_pine_taigaminecraft:snowy_taiga"
    "minecraft:savannaminecraft:desertminecraft:jungleminecraft:bamboo_jungle"
    "minecraft:swampminecraft:mangrove_swampminecraft:riverminecraft:frozen_river"
    "minecraft:beachminecraft:snowy_beachminecraft:stony_shoreminecraft:ocean"
    "minecraft:deep_oceanminecraft:lukewarm_oceanminecraft:warm_oceanminecraft:cold_ocean"
    "minecraft:frozen_oceanminecraft:meadowminecraft:cherry_groveminecraft:grove"
    "minecraft:snowy_slopesminecraft:jagged_peaksminecraft:frozen_peaksminecraft:stony_peaks"
    "minecraft:windswept_hillsminecraft:windswept_forestminecraft:windswept_gravelly_hills"
    "minecraft:badlandsminecraft:wooded_badlandsminecraft:lush_cavesminecraft:dripstone_caves"
    "minecraft:nether_wastesminecraft:crimson_forestminecraft:warped_forestminecraft:the_end";

inline ZSTD_CCtx* compressor() {
    thread_local const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx{ZSTD_createCCtx(), ZSTD_freeCCtx};
    if (!ctx) throw std::bad_alloc{};
    return ctx.get();
}
inline ZSTD_DCtx* decompressor() {
    thread_local const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx{ZSTD_createDCtx(), ZSTD_freeDCtx};
    if (!ctx) throw std::bad_alloc{};
    return ctx.get();
}
inline const ZSTD_CDict* voxelCDict() {
    static const std::unique_ptr<ZSTD_CDict, decltype(&ZSTD_freeCDict)> dict{
        ZSTD_createCDict(kVoxelNodeDictData.data(), kVoxelNodeDictData.size(), 1), ZSTD_freeCDict};
    if (!dict) throw std::bad_alloc{};
    return dict.get();
}
inline const ZSTD_DDict* voxelDDict() {
    static const std::unique_ptr<ZSTD_DDict, decltype(&ZSTD_freeDDict)> dict{
        ZSTD_createDDict(kVoxelNodeDictData.data(), kVoxelNodeDictData.size()), ZSTD_freeDDict};
    if (!dict) throw std::bad_alloc{};
    return dict.get();
}
}
