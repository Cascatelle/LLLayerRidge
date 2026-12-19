#include "block_light.hpp"
#include "tile_util.hpp"

#include <algorithm>
#include <array>
#include <memory>

namespace horizon::lod::detail {

std::uint8_t vanillaEmission(std::string_view n) noexcept {
    if (const auto light = lightBlockEmission(n)) return light;
    if (n == "minecraft:lava" || n == "minecraft:flowing_lava" || n == "minecraft:fire" ||
        n == "minecraft:campfire" || n == "minecraft:lit_campfire") return 15;
    if (n == "minecraft:crying_obsidian" || n == "minecraft:soul_fire" ||
        n == "minecraft:soul_campfire" || n == "minecraft:lit_soul_campfire") return 10;
    if (n == "minecraft:lit_furnace" || n == "minecraft:lit_smoker" || n == "minecraft:lit_blast_furnace") return 13;
    if (n == "minecraft:lit_redstone_ore" || n == "minecraft:lit_deepslate_redstone_ore") return 9;
    if (n == "minecraft:redstone_torch" || n == "minecraft:redstone_wall_torch") return 7;
    if (n == "minecraft:magma" || n == "minecraft:magma_block") return 3;
    if (n == "minecraft:sea_lantern" || n == "minecraft:glowstone" || n == "minecraft:shroomlight" ||
        n == "minecraft:lantern" || n == "minecraft:beacon" || n == "minecraft:lit_pumpkin" ||
        n == "minecraft:jack_o_lantern" || n.ends_with("_froglight") || n == "minecraft:lit_redstone_lamp") return 15;
    if (n == "minecraft:end_rod" || n == "minecraft:torch" || n == "minecraft:wall_torch") return 14;
    if (n == "minecraft:portal" || n == "minecraft:nether_portal") return 11;
    if (n == "minecraft:soul_lantern" || n == "minecraft:soul_torch" || n == "minecraft:soul_wall_torch") return 10;
    return 0;
}

namespace {
constexpr int halo = 15, width = kTileCols + 2*halo, plane = width*width;
constexpr std::uint8_t blocked = 0x80;
struct Position { int x,y,z; };
struct Source { Position p; int level; };
struct Region { const LodTile* tile; int x,z; };
}

LodTile withBlockLight(const LodTile& tile, const TileNeighbors& neighbors) {
    constexpr int w = kTileCols;
    std::array<Region,9> regions{{{&tile,0,0},{neighbors[0],-w,0},{neighbors[1],w,0},
        {neighbors[2],0,-w},{neighbors[3],0,w},{neighbors[4],-w,-w},{neighbors[5],w,-w},
        {neighbors[6],-w,w},{neighbors[7],w,w}}};
    std::vector<Source> lamps;
    auto visit = [&](const Region& r, const auto& fn) {
        for (int z=std::max(0,-halo-r.z); z<std::min(w,w+halo-r.z); ++z)
            for (int x=std::max(0,-halo-r.x); x<std::min(w,w+halo-r.x); ++x)
                fn(x+r.x+halo,z+r.z+halo,r.tile->columnSpans(z*w+x));
    };
    for (const auto& region : regions) {
        if (!region.tile) continue;
        std::vector<int> levels;
        for (const auto& name : region.tile->materialPalette) levels.push_back(vanillaEmission(name));
        if (std::ranges::none_of(levels, [](int v){return v>0;})) continue;
        visit(region,[&](int x,int z,auto spans) {
            for (const auto& s : spans) if (const int level = levels[s.materialId]; level && s.shape != kExtinguishedCampfireShape)
                for (int y=s.y0; y<s.y1; ++y) lamps.push_back({{x,y,z},level});
        });
    }
    if (lamps.empty()) return {};
    using Slab = std::array<std::uint8_t,plane * 16>;
    auto section = [](int y){return static_cast<int>(floorDiv(y,16));};
    int low = 2048, high = -2049;
    for (const auto& lamp : lamps) {
        low = std::min(low,section(lamp.p.y-15));
        high = std::max(high,section(lamp.p.y+15));
    }
    std::vector<std::unique_ptr<Slab>> slabs(high-low+1);
    for (const auto& lamp : lamps) for (int s=section(lamp.p.y-15); s<=section(lamp.p.y+15); ++s)
        if (!slabs[s-low]) slabs[s-low] = std::make_unique<Slab>();
    auto voxel = [&](int x,int y,int z) -> std::uint8_t* {
        const int s=section(y)-low;
        if (s<0 || s>=int(slabs.size()) || !slabs[s]) return nullptr;
        return &(*slabs[s])[(unsigned(y)&15)*plane + z*width + x];
    };
    for (const auto& region : regions) if (region.tile) {
        std::vector<bool> partial;
        for (const auto& name : region.tile->materialPalette)
            partial.push_back(name.ends_with("_leaves") || name=="minecraft:leaves" || isGrassPlant(name) ||
                              staticModelShape(name) || fenceShape(name));
        visit(region,[&](int x,int z,auto spans) {
            for (const auto& s : spans) if (s.flags == std::uint8_t(SpanFlags::Opaque) && isFullBlockShape(s.shape) && !partial[s.materialId])
                for (int y=std::max<int>(s.y0,low*16); y<std::min<int>(s.y1,(high+1)*16); ++y)
                    if (auto* v=voxel(x,y,z)) *v=blocked;
        });
    }
    std::array<std::vector<Position>,16> buckets;
    for (const auto& lamp : lamps) {
        auto& value=*voxel(lamp.p.x,lamp.p.y,lamp.p.z);
        value = std::max<int>(value&15,lamp.level);
        buckets[lamp.level].push_back(lamp.p);
    }
    constexpr Position steps[]{{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
    for (int level=15; level>1; --level) for (const auto p : buckets[level]) {
        for (const auto step : steps) {
            Position n{p.x+step.x,p.y+step.y,p.z+step.z};
            if (unsigned(n.x)>=width || unsigned(n.z)>=width) continue;
            auto* v=voxel(n.x,n.y,n.z);
            if (!v || (*v&15)>=level-1) continue;
            *v=(*v&blocked)|(level-1);
            if (!(*v&blocked)) buckets[level-1].push_back(n);
        }
    }
    LodTile result=tile;
    result.spans.clear();
    for (int col=0;col<w*w;++col) {
        const int x=col%w+halo,z=col/w+halo;
        result.columnSpanOffset[col]=static_cast<std::uint32_t>(result.spans.size());
        for (auto span : tile.columnSpans(col)) {
            const int end=span.y1;
            for (int y=span.y0;y<end;) {
                const auto brightness = [&](int h) {
                    const auto* v=voxel(x,h,z);
                    return std::max<int>(span.blockLight,v?(*v&15):0);
                };
                const int level=brightness(y), start=y++;
                while (y<end && brightness(y)==level) ++y;
                auto part=span;
                part.y0=start; part.y1=y; part.blockLight=level;
                result.spans.push_back(part);
            }
        }
    }
    result.columnSpanOffset.back()=static_cast<std::uint32_t>(result.spans.size());
    return result;
}
} // namespace horizon::lod::detail
