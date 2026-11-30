#pragma once

#include "horizon/lod_core/types.hpp"

#include <algorithm>
#include <limits>
#include <tuple>
#include <unordered_map>

namespace horizon::lod::detail {

inline constexpr std::size_t kSurfaceCount = 3;
using SurfaceSpans = std::array<std::vector<HeightSpan>, kSurfaceCount>;

// Opaque, water, translucent, in that order.
inline std::size_t surfaceIndex(std::uint8_t flags) {
    switch (static_cast<SpanFlags>(flags)) {
    case SpanFlags::Opaque: return 0;
    case SpanFlags::Water: return 1;
    case SpanFlags::Translucent: return 2;
    default: throw std::invalid_argument("HeightSpan must have one surface class");
    }
}

inline bool sameSurface(const HeightSpan& a, const HeightSpan& b) noexcept {
    return a.materialId == b.materialId && a.biomeId == b.biomeId && a.skyLight == b.skyLight
        && a.blockLight == b.blockLight && a.flags == b.flags && a.shape == b.shape;
}

inline void appendSpan(std::vector<HeightSpan>& spans, HeightSpan span) {
    if (!spans.empty() && spans.back().y1 == span.y0 && sameSurface(spans.back(), span)) {
        spans.back().y1 = span.y1;
    } else {
        spans.push_back(span);
    }
}

inline void appendColumn(LodTile& tile, std::size_t column, const SurfaceSpans& surfaces, bool complete) {
    const auto first = tile.spans.size();
    unsigned populated = 0;
    for (const auto& spans : surfaces) {
        if (spans.empty()) continue;
        ++populated;
        tile.spans.insert(tile.spans.end(), spans.begin(), spans.end());
    }
    if (tile.spans.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("Too many spans for LodTile offsets");
    }
    // Each individual surface is already ordered by height.
    if (populated > 1) {
        std::ranges::sort(std::span{tile.spans}.subspan(first), [](const HeightSpan& a, const HeightSpan& b) {
            return std::tie(a.y0, a.y1, a.flags) < std::tie(b.y0, b.y1, b.flags);
        });
    }
    tile.columnSpanOffset[column + 1] = static_cast<std::uint32_t>(tile.spans.size());
    if (complete) {
        tile.coverage[column] = tile.spans.size() == first ? ColumnCoverage::KnownAir : ColumnCoverage::Occupied;
    }
}

class PaletteBuilder {
public:
    explicit PaletteBuilder(std::vector<std::string>& palette) : palette_(palette) {
        for (std::size_t index = 0; index < palette.size(); ++index) {
            ids_.emplace(palette[index], static_cast<std::uint16_t>(index));
        }
    }

    std::uint16_t intern(const std::string& name) {
        if (const auto found = ids_.find(name); found != ids_.end()) {
            return found->second;
        }
        if (palette_.size() >= kUnknownMaterialId) {
            throw std::length_error("LodTile palette exhausted");
        }
        const auto id = static_cast<std::uint16_t>(palette_.size());
        palette_.push_back(name);
        ids_.emplace(name, id);
        return id;
    }

private:
    std::vector<std::string>& palette_;
    std::unordered_map<std::string, std::uint16_t> ids_;
};

inline std::int64_t floorDiv(std::int64_t value, std::int64_t divisor) noexcept {
    return value / divisor - (value % divisor < 0 ? 1 : 0);
}

} // namespace horizon::lod::detail
