#include "biomes.hpp"
#include "offline_io/binary.hpp"
#include <algorithm>

namespace horizon::leveldb_importer {
namespace {
std::string_view biomeName(std::uint32_t id) {
    // BDS legacy biome IDs (pmmp/BedrockData, biome_id_map.json).
    switch (id) {
    case 0: return "minecraft:ocean";
    case 1: return "minecraft:plains";
    case 2: return "minecraft:desert";
    case 3: return "minecraft:extreme_hills";
    case 4: return "minecraft:forest";
    case 5: return "minecraft:taiga";
    case 6: return "minecraft:swampland";
    case 7: return "minecraft:river";
    case 8: return "minecraft:hell";
    case 9: return "minecraft:the_end";
    case 10: return "minecraft:legacy_frozen_ocean";
    case 11: return "minecraft:frozen_river";
    case 12: return "minecraft:ice_plains";
    case 13: return "minecraft:ice_mountains";
    case 14: return "minecraft:mushroom_island";
    case 15: return "minecraft:mushroom_island_shore";
    case 16: return "minecraft:beach";
    case 17: return "minecraft:desert_hills";
    case 18: return "minecraft:forest_hills";
    case 19: return "minecraft:taiga_hills";
    case 20: return "minecraft:extreme_hills_edge";
    case 21: return "minecraft:jungle";
    case 22: return "minecraft:jungle_hills";
    case 23: return "minecraft:jungle_edge";
    case 24: return "minecraft:deep_ocean";
    case 25: return "minecraft:stone_beach";
    case 26: return "minecraft:cold_beach";
    case 27: return "minecraft:birch_forest";
    case 28: return "minecraft:birch_forest_hills";
    case 29: return "minecraft:roofed_forest";
    case 30: return "minecraft:cold_taiga";
    case 31: return "minecraft:cold_taiga_hills";
    case 32: return "minecraft:mega_taiga";
    case 33: return "minecraft:mega_taiga_hills";
    case 34: return "minecraft:extreme_hills_plus_trees";
    case 35: return "minecraft:savanna";
    case 36: return "minecraft:savanna_plateau";
    case 37: return "minecraft:mesa";
    case 38: return "minecraft:mesa_plateau_stone";
    case 39: return "minecraft:mesa_plateau";
    case 40: return "minecraft:warm_ocean";
    case 41: return "minecraft:deep_warm_ocean";
    case 42: return "minecraft:lukewarm_ocean";
    case 43: return "minecraft:deep_lukewarm_ocean";
    case 44: return "minecraft:cold_ocean";
    case 45: return "minecraft:deep_cold_ocean";
    case 46: return "minecraft:frozen_ocean";
    case 47: return "minecraft:deep_frozen_ocean";
    case 48: return "minecraft:bamboo_jungle";
    case 49: return "minecraft:bamboo_jungle_hills";
    case 129: return "minecraft:sunflower_plains";
    case 130: return "minecraft:desert_mutated";
    case 131: return "minecraft:extreme_hills_mutated";
    case 132: return "minecraft:flower_forest";
    case 133: return "minecraft:taiga_mutated";
    case 134: return "minecraft:swampland_mutated";
    case 140: return "minecraft:ice_plains_spikes";
    case 149: return "minecraft:jungle_mutated";
    case 151: return "minecraft:jungle_edge_mutated";
    case 155: return "minecraft:birch_forest_mutated";
    case 156: return "minecraft:birch_forest_hills_mutated";
    case 157: return "minecraft:roofed_forest_mutated";
    case 158: return "minecraft:cold_taiga_mutated";
    case 160: return "minecraft:redwood_taiga_mutated";
    case 161: return "minecraft:redwood_taiga_hills_mutated";
    case 162: return "minecraft:extreme_hills_plus_trees_mutated";
    case 163: return "minecraft:savanna_mutated";
    case 164: return "minecraft:savanna_plateau_mutated";
    case 165: return "minecraft:mesa_bryce";
    case 166: return "minecraft:mesa_plateau_stone_mutated";
    case 167: return "minecraft:mesa_plateau_mutated";
    case 178: return "minecraft:soulsand_valley";
    case 179: return "minecraft:crimson_forest";
    case 180: return "minecraft:warped_forest";
    case 181: return "minecraft:basalt_deltas";
    case 182: return "minecraft:jagged_peaks";
    case 183: return "minecraft:frozen_peaks";
    case 184: return "minecraft:snowy_slopes";
    case 185: return "minecraft:grove";
    case 186: return "minecraft:meadow";
    case 187: return "minecraft:lush_caves";
    case 188: return "minecraft:dripstone_caves";
    case 189: return "minecraft:stony_peaks";
    case 190: return "minecraft:deep_dark";
    case 191: return "minecraft:mangrove_swamp";
    case 192: return "minecraft:cherry_grove";
    case 193: return "minecraft:pale_garden";
    case 194: return "minecraft:sulfur_caves";
    default: return "minecraft:unknown";
    }
}
}

ChunkBiomes decodeBiomes(unsigned tag, std::span<const std::uint8_t> payload) {
    ChunkBiomes out;
    if (payload.size() < 512) return {};
    offline_io::Cursor in(payload.subspan(512));
    try {
        if (tag == 45) {
            if (in.remaining() != 256) return {};
            auto& grid = out.sections.emplace_back();
            out.flat = true;
            for (auto& id : grid) id = in.le<std::uint8_t>();
            return out;
        }
        if (tag != 43) return {};
        while (in.remaining()) {
            if (out.sections.size() >= 256) return {};
            const auto header = in.le<std::uint8_t>();
            if ((header >> 1) == 127) {
                if (out.sections.empty()) return {};
                auto previous = out.sections.back();
                out.sections.push_back(previous);
                continue;
            }
            const unsigned bits = header >> 1;
            auto& grid = out.sections.emplace_back();
            if (!bits) {
                grid.fill(in.le<std::uint32_t>());
                continue;
            }
            if (bits > 6 && bits != 8 && bits != 16) return {};
            const unsigned perWord = 32 / bits;
            const auto words = in.take(4*((4096+perWord-1)/perWord));
            const auto count = in.le<std::uint32_t>();
            if (!count || count > (1U << bits)) return {};
            const auto palette = in.take(count*4);
            const auto word = [](auto data, unsigned n) {
                offline_io::Cursor value(data.subspan(4*n,4));
                return value.le<std::uint32_t>();
            };
            for (unsigned x = 0; x < 16; ++x) for (unsigned z = 0; z < 16; ++z) {
                const auto pos = (x*16+z)*16+8; // Same vertical sample as the live snapshot.
                const auto id = (word(words,pos/perWord) >> (bits*(pos%perWord))) & ((1U<<bits)-1);
                if (id >= count) return {};
                grid[z*16+x] = word(palette,id);
            }
        }
    } catch (const std::runtime_error&) { return {}; }
    return out;
}

void ChunkBiomes::apply(lod::SubChunkSnapshot& snapshot, int dimension) const {
    const int index = flat ? 0 : snapshot.sectionY + (dimension == 0 ? 4 : 0);
    if (index < 0 || static_cast<std::size_t>(index) >= sections.size()) return;
    for (std::size_t i=0; i<256; ++i) {
        const auto name = biomeName(sections[index][i]);
        const auto it = std::ranges::find(snapshot.biomePalette,name);
        snapshot.biomeIds[i] = static_cast<std::uint16_t>(it-snapshot.biomePalette.begin());
        if (it == snapshot.biomePalette.end()) snapshot.biomePalette.emplace_back(name);
    }
}
}
