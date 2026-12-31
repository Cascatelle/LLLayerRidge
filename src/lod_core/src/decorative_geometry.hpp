#pragma once

#include "horizon/lod_core/color_lut.hpp"

namespace horizon::lod::detail {

struct DecorBox { int x0, y0, z0, x1, y1, z1; };

// Called only for isDecorBoxShape(). Ladder facing points away from its support.
inline DecorBox decorBox(std::uint8_t shape) noexcept {
    switch (shape) {
    case kChestShape: return {1,0,1,15,14,15};
    case kBedShape: return {0,3,0,16,9,16};
    case kLilyPadShape: return {1,0,1,15,1,15};
    case kLadderShape:   return {0,0,14,16,16,16};
    case kLadderShape+1: return {0,0,0,16,16,2};
    case kLadderShape+2: return {14,0,0,16,16,16};
    case kLadderShape+3: return {0,0,0,2,16,16};
    case kEndPortalShape: return {0,11,0,16,12,16};
    case kEndPortalFrameShape: return {0,0,0,16,13,16};
    case kEnchantingTableShape: return {0,0,0,16,12,16};
    case kStonecutterShape: return {0,0,0,16,9,16};
    case kDaylightDetectorShape: return {0,0,0,16,6,16};
    case kConduitShape: return {5,5,5,11,11,11};
    default: return {0,0,0,16,7,16}; // campfire, lit or extinguished
    }
}

template<class Emit>
void forEachHopperBox(std::uint8_t shape, Emit emit) {
    emit(0, 10, 0, 16, 16, 16);
    emit(4, 4, 4, 12, 10, 12);
    switch (shape - kHopperShape) {
    case 1: emit(6, 4, 0, 10, 8, 4); break;   // north (-Z)
    case 2: emit(6, 4, 12, 10, 8, 16); break; // south (+Z)
    case 3: emit(0, 4, 6, 4, 8, 10); break;   // west (-X)
    case 4: emit(12, 4, 6, 16, 8, 10); break; // east (+X)
    default: emit(6, 0, 6, 10, 4, 10); break; // down (-Y)
    }
}

// The down face in Bedrock's campfire material is the plain log, without flames.
inline void useUnlitLogs(MaterialStyle& style) {
    style.faces.fill(style.faces[2]);
    style.topLinear = style.sideLinear;
}

template<class Emit>
void forEachGateBox(std::uint8_t shape, Emit emit) {
    const int direction = shape & 3;
    const int offset = (shape & 8) ? -3 : 0;
    const auto part = [&](int x0,int y0,int z0,int x1,int y1,int z1) {
        if (direction == 1 || direction == 2) { const int old = z0; z0=16-z1; z1=16-old; }
        if (direction & 1) { std::swap(x0,z0); std::swap(x1,z1); }
        emit(x0,y0+offset,z0,x1,y1+offset,z1);
    };
    for (int post : {0,14}) part(post,5,7,post+2,16,9);
    if (shape & 4) {
        for (int post : {0,14}) {
            part(post,6,13,post+2,15,15);
            for (int h : {6,12}) part(post,h,9,post+2,h+3,13);
        }
    } else {
        for (int h : {6,12}) part(2,h,7,14,h+3,9);
        part(6,9,7,10,12,9);
    }
}

} // namespace horizon::lod::detail
