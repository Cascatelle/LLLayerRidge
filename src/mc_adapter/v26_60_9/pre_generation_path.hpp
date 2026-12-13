#pragma once

#include <algorithm>
#include <cmath>

namespace horizon::mc::v26_60_9::pre_generation_detail {

struct RingOffset {
    int x;
    int z;
};

struct RingPosition {
    int radius;
    unsigned side;
    int step;
};

inline RingPosition locateOnRing(unsigned index) {
    if (!index) return {};
    const int radius = (static_cast<int>(std::sqrt(index)) + 1) / 2;
    const int sideLength = 2 * radius;
    const int withinRing = static_cast<int>(index) - (sideLength - 1) * (sideLength - 1);
    return {radius, static_cast<unsigned>(withinRing / sideLength), withinRing % sideLength};
}

constexpr RingOffset ringOffset(RingPosition position, unsigned firstSide) {
    const int r = position.radius;
    const int t = position.step;
    switch ((position.side + firstSide) % 4) {
    case 0: return {-r + t, -r};
    case 1: return {r, -r + t};
    case 2: return {r - t, r};
    default: return {-r, r - t};
    }
}

struct TicketRun {
    unsigned end;
    RingOffset last;
};

// 前提：index < total，且 limit 至少为 1 列。
inline TicketRun ticketRun(unsigned index, unsigned total, unsigned firstSide, unsigned limit) {
    auto position = locateOnRing(index);
    unsigned length = 1;
    if (index) {
        // 同一环下一条边的首个角点仍与当前边共线；最后一边则跳到外环。
        const auto remaining = static_cast<unsigned>(2 * position.radius - position.step);
        length = remaining + (position.side != 3);
    }
    length = std::min({length, total - index, limit});
    position.step += static_cast<int>(length - 1);
    return {index + length, ringOffset(position, firstSide)};
}

} // namespace horizon::mc::v26_60_9::pre_generation_detail
