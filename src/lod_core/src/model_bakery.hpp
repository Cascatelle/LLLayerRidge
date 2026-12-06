#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace horizon::lod::detail {

struct ImageView {
    std::span<const std::uint8_t> rgba;
    int width{}, height{};
    explicit operator bool() const noexcept {
        return width > 0 && height > 0 && rgba.size() / 4 / width >= static_cast<unsigned>(height);
    }
};

enum class BakeMode { Opaque, Cutout, Blend };
struct BakeVertex {
    std::array<float, 3> position;
    std::array<float, 2> uv; // Normalized texture coordinates, top-left origin.
};
struct BakePolygon {
    std::array<BakeVertex, 4> vertices{};
    unsigned count{4};
    std::array<float, 3> normal{};
    ImageView image;
    BakeMode mode{};
    bool doubleSided{};
};
struct BakedFace {
    std::array<std::uint8_t, 16 * 16 * 4> rgba{};
    bool empty{true}, hasHoles{}, translucent{}, cutout{}, sealsBoundary{true};
};
struct BakedModel {
    std::array<BakedFace, 6> faces;
    std::array<float, 3> topLinear{}, sideLinear{};
};

BakedModel bakeSixFaces(std::span<const BakePolygon> polygons);
} // namespace horizon::lod::detail
