#include "model_bakery.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace horizon::lod::detail {
namespace {
constexpr int samples = 2, resolution = 16 * samples;
using Rgba = std::array<double, 4>; // Premultiplied linear RGB, coverage in alpha.
struct Point {
    double x, y, depth;
    std::array<float, 2> uv;
};

Point project(const BakeVertex& v, unsigned face) {
    const auto [x, y, z] = v.position;
    // Same texel axes as sampleQuadAlbedo(), including the downward face.
    switch (face) {
    case 0:
        return {z, 16 - y, x, v.uv};
    case 1:
        return {16 - z, 16 - y, 16 - x, v.uv};
    case 2:
        return {x, 16 - z, y, v.uv};
    case 3:
        return {x, z, 16 - y, v.uv};
    case 4:
        return {16 - x, 16 - y, z, v.uv};
    default:
        return {x, 16 - y, 16 - z, v.uv};
    }
}

double edge(const Point& a, const Point& b, double x, double y) {
    return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}
bool inclusive(const Point& a, const Point& b) { return b.y < a.y || (b.y == a.y && b.x > a.x); }
int sampleBound(double coordinate, bool upper) {
    const double p = coordinate * samples - 0.5;
    return static_cast<int>(std::clamp(upper ? std::floor(p) + 1 : std::ceil(p), 0.0, double(resolution)));
}
struct Triangle {
    Point a, b, c;
    const BakePolygon* material;
    double area;
    int x0, x1, y0, y1;
};
std::vector<Triangle> projectTriangles(std::span<const BakePolygon> polygons, unsigned face) {
    std::vector<Triangle> result;
    for (const auto& p : polygons) {
        if ((p.count != 3 && p.count != 4) || !p.image)
            continue;
        const float facing = p.normal[face / 2] * (face % 2 ? 1.f : -1.f);
        if (!p.doubleSided && facing <= 0)
            continue;
        for (unsigned i = 1; i + 1 < p.count; ++i) {
            auto a = project(p.vertices[0], face), b = project(p.vertices[i], face),
                 c = project(p.vertices[i + 1], face);
            auto area = edge(a, b, c.x, c.y);
            if (!std::isfinite(area) || std::abs(area) < 1e-12)
                continue;
            if (area < 0) {
                std::swap(b, c);
                area = -area;
            }
            result.push_back({a, b, c, &p, area, sampleBound(std::min({a.x, b.x, c.x}), false),
                              sampleBound(std::max({a.x, b.x, c.x}), true),
                              sampleBound(std::min({a.y, b.y, c.y}), false),
                              sampleBound(std::max({a.y, b.y, c.y}), true)});
        }
    }
    return result;
}

const auto linear = [] {
    std::array<double, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        const double s = i / 255.0;
        table[i] = s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    }
    return table;
}();
std::uint8_t srgb(double value) {
    value = std::clamp(value, 0.0, 1.0);
    return static_cast<std::uint8_t>(
        std::lround(255 * (value <= 0.0031308 ? 12.92 * value : 1.055 * std::pow(value, 1 / 2.4) - 0.055)));
}
Rgba sample(const BakePolygon& material, double u, double v) {
    const auto wrap = [](double coord, int size) {
        return std::min(int((coord - std::floor(coord)) * size), size - 1);
    };
    const auto& image = material.image;
    const auto offset = 4 * (std::size_t(wrap(v, image.height)) * image.width + wrap(u, image.width));
    const auto* pixel = image.rgba.data() + offset;
    double alpha = 1;
    if (material.mode == BakeMode::Cutout && pixel[3] < 128)
        return {};
    if (material.mode == BakeMode::Blend)
        alpha = pixel[3] / 255.0;
    return {alpha * linear[pixel[0]], alpha * linear[pixel[1]], alpha * linear[pixel[2]], alpha};
}

struct Fragment {
    double depth;
    Rgba color;
};
Rgba rasterFace(std::span<const BakePolygon> polygons, unsigned face, BakedFace& output) {
    auto triangles = projectTriangles(polygons, face);
    std::array<Rgba, 16 * 16> texels{};
    // Bound transparent fragment storage to one scanline even for overlapping high-poly models.
    std::array<std::vector<Fragment>, resolution> layers;
    for (int sy = 0; sy < resolution; ++sy) {
        std::array<Rgba, resolution> row{};
        std::array<double, resolution> depth;
        depth.fill(std::numeric_limits<double>::infinity());
        const double y = (sy + 0.5) / samples;
        for (bool blend : {false, true})
            for (const auto& tri : triangles) {
                const auto& m = *tri.material;
                if (sy < tri.y0 || sy >= tri.y1 || (m.mode == BakeMode::Blend) != blend)
                    continue;
                const auto &a = tri.a, &b = tri.b, &c = tri.c;
                for (int sx = tri.x0; sx < tri.x1; ++sx) {
                    const double x = (sx + 0.5) / samples;
                    const auto wa = edge(b, c, x, y), wb = edge(c, a, x, y), wc = edge(a, b, x, y);
                    if (wa < 0 || (wa == 0 && !inclusive(b, c)) || wb < 0 || (wb == 0 && !inclusive(c, a)) ||
                        wc < 0 || (wc == 0 && !inclusive(a, b)))
                        continue;
                    const double z = (wa * a.depth + wb * b.depth + wc * c.depth) / tri.area;
                    if (z < 0 || z > 16 || z >= depth[sx])
                        continue;
                    const auto uv = [&](int k) { return (wa * a.uv[k] + wb * b.uv[k] + wc * c.uv[k]) / tri.area; };
                    auto color = sample(m, uv(0), uv(1));
                    if (!color[3])
                        continue;
                    if (blend)
                        layers[sx].push_back({z, color});
                    else {
                        row[sx] = color;
                        depth[sx] = z;
                        output.cutout |= m.mode == BakeMode::Cutout;
                    }
                }
            }
        for (int sx = 0; sx < resolution; ++sx) {
            auto& fragments = layers[sx];
            std::stable_sort(fragments.begin(), fragments.end(),
                             [](const auto& a, const auto& b) { return a.depth > b.depth; });
            for (const auto& f : fragments)
                for (int k = 0; k < 4; ++k)
                    row[sx][k] = f.color[k] + (1 - f.color[3]) * row[sx][k];
            output.translucent |= row[sx][3] > 0 && row[sx][3] < 1;
            output.hasHoles |= row[sx][3] == 0;
            output.sealsBoundary &= depth[sx] <= 1e-6;
            auto& pixel = texels[(sy / samples) * 16 + sx / samples];
            for (int k = 0; k < 4; ++k)
                pixel[k] += row[sx][k];
            fragments.clear();
        }
    }
    Rgba total{};
    for (std::size_t i = 0; i < texels.size(); ++i) {
        const auto& p = texels[i];
        if (p[3] <= 0)
            continue;
        const auto alpha = static_cast<std::uint8_t>(std::lround(255 * p[3] / (samples * samples)));
        output.empty &= alpha == 0;
        output.rgba[4 * i + 3] = alpha;
        for (int k = 0; k < 3; ++k)
            output.rgba[4 * i + k] = alpha ? srgb(p[k] / p[3]) : 0;
        for (int k = 0; k < 4; ++k)
            total[k] += p[k];
    }
    return total;
}
} // namespace

BakedModel bakeSixFaces(std::span<const BakePolygon> polygons) {
    BakedModel result;
    Rgba all{}, sides{}, top{};
    for (unsigned d = 0; d < 6; ++d) {
        auto sum = rasterFace(polygons, d, result.faces[d]);
        if (d == 3)
            top = sum;
        for (int k = 0; k < 4; ++k) {
            all[k] += sum[k];
            if (d / 2 != 1)
                sides[k] += sum[k];
        }
    }
    if (top[3] == 0)
        top = all;
    if (sides[3] == 0)
        sides = top;
    for (int k = 0; k < 3; ++k) {
        if (top[3] > 0)
            result.topLinear[k] = static_cast<float>(top[k] / top[3]);
        if (sides[3] > 0)
            result.sideLinear[k] = static_cast<float>(sides[k] / sides[3]);
    }
    return result;
}
} // namespace horizon::lod::detail
