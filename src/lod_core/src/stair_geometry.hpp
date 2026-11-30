#pragma once

#include "horizon/lod_core/types.hpp"
#include <array>

namespace horizon::lod::detail {

// Bits 0..3 are the NW, NE, SW, SE quarters of the narrow stair tread.
template <class FindStair>
unsigned stairVoxels(int x, int y, int z, unsigned shape, const FindStair& findStair) {
    constexpr std::array<int,4> dx{1,-1,0,0}, dz{0,0,1,-1};
    constexpr std::array<unsigned,4> treads{0xa,0x5,0xc,0x3};
    const unsigned facing = shape & 3;
    const auto adjacent = [&](unsigned d) { return findStair(x + dx[d], y, z + dz[d]); };
    auto tread = treads[facing];
    for (const bool front : {true, false}) {
        const unsigned neighbor = adjacent(front ? facing : facing ^ 1u);
        if ((!isStairShape(neighbor) && !hasStairCorner(neighbor)) || ((shape ^ neighbor) & 4) || !((facing ^ neighbor) & 2)) continue;
        const unsigned turn = neighbor & 3;
        const auto side = adjacent(front ? turn ^ 1u : turn);
        if ((isStairShape(side) || hasStairCorner(side)) && (side & 7) == (shape & 7)) continue;
        tread = front ? tread & treads[turn] : tread | treads[turn];
        break;
    }
    return (shape & 4) ? tread | 0xf0u : 0xfu | (tread << 4);
}

} // namespace horizon::lod::detail
