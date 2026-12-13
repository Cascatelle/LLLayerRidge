#include "../../src/mc_adapter/v26_60_9/pre_generation_path.hpp"

#include <array>
#include <cstdlib>
#include <limits>

namespace {
using namespace horizon::mc::v26_60_9::pre_generation_detail;

constexpr unsigned kTicketLimit = 20; // 生产路径每张临时票据的最大列数。
constexpr unsigned kExhaustiveRadius = 128; // 默认视距：验证每个起点。
constexpr unsigned kMaxRadius = 4096; // 生产支持的最大半径。

RingOffset previousTarget(unsigned index, unsigned firstSide) {
    if (!index) return {};
    const int r = (static_cast<int>(std::sqrt(index)) + 1) / 2;
    const int side = 2 * r;
    const int offset = static_cast<int>(index) - (side - 1) * (side - 1);
    const int t = offset % side;
    switch ((offset / side + firstSide) % 4) {
    case 0: return {-r + t, -r};
    case 1: return {r, -r + t};
    case 2: return {r - t, r};
    default: return {-r, r - t};
    }
}

TicketRun previousRun(unsigned index, unsigned total, unsigned firstSide, unsigned limit) {
    const auto start = previousTarget(index, firstSide);
    auto previous = start;
    unsigned end = index + 1;
    for (; end < std::min(total, index + limit); ++end) {
        const auto p = previousTarget(end, firstSide);
        if ((p.x != start.x && p.z != start.z) || std::abs(p.x - previous.x) + std::abs(p.z - previous.z) != 1) break;
        previous = p;
    }
    return {end, previous};
}

constexpr unsigned area(unsigned radius) {
    const auto width = 2 * radius + 1;
    return width * width;
}

void verify(unsigned index, unsigned total, unsigned firstSide, unsigned limit = kTicketLimit) {
    const auto target = ringOffset(locateOnRing(index), firstSide);
    const auto reference = previousTarget(index, firstSide);
    if (target.x != reference.x || target.z != reference.z) std::abort();

    const auto run = ticketRun(index, total, firstSide, limit);
    const auto expected = previousRun(index, total, firstSide, limit);
    if (run.end != expected.end || run.last.x != expected.last.x || run.last.z != expected.last.z) std::abort();
}

void verifyNearCorners(unsigned radius, unsigned firstSide) {
    const unsigned start = area(radius - 1);
    const unsigned total = area(radius);
    for (unsigned side = 1; side <= 4; ++side) {
        const unsigned corner = start + side * 2 * radius;
        for (unsigned i = std::max(start, corner - std::min(corner, kTicketLimit)); i < corner; ++i) {
            verify(i, total, firstSide);
            // 允许探测下一环时，最后一条边也不能跨环。
            if (radius < kMaxRadius) verify(i, area(radius + 1), firstSide);
        }
        if (corner < total) verify(corner, total, firstSide);
    }
}
} // namespace

int main() {
    constexpr std::array rotations{0u, 1u, 2u, 3u, std::numeric_limits<unsigned>::max()};
    for (unsigned side : rotations) {
        verify(0, area(0), side);
        for (unsigned i = 0; i < area(kExhaustiveRadius); ++i) {
            verify(i, area(kExhaustiveRadius), side);
            verify(i, i + 1, side);
            verify(i, area(kExhaustiveRadius), side, 1);
        }
        for (unsigned radius = 1; radius <= kMaxRadius; ++radius) {
            verifyNearCorners(radius, side);
        }
    }
}
