#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace horizon::mc::v26_60_9 {

struct NativeFogRange {
    float start{};
    float end{};
    bool operator==(const NativeFogRange&) const = default;
};

inline std::optional<NativeFogRange> fogBeyondNativeView(NativeFogRange fog, float viewLimit) noexcept {
    if (!std::isfinite(viewLimit) || viewLimit <= 0.0F || !std::isfinite(fog.start) ||
        !std::isfinite(fog.end) || fog.end <= 0.0F || fog.start >= fog.end || fog.start >= viewLimit)
        return std::nullopt;
    const float start = std::max(fog.end, viewLimit);
    const float end = start + start / 16.0F;
    if (!std::isfinite(end) || end <= start) return std::nullopt;
    return NativeFogRange{start, end};
}

inline float nativeFogDrawLimit(float renderBlocks, const std::array<float, 16>& inverseProjection) noexcept {
    if (!std::isfinite(renderBlocks) || renderBlocks <= 0.0F) return 0.0F;
    const float fallback = 4.0F * renderBlocks + 256.0F;
    float limit = renderBlocks;
    for (const float x : {-1.0F, 1.0F}) {
        for (const float y : {-1.0F, 1.0F}) {
            const auto component = [&](unsigned column) {
                return x * inverseProjection[column] + y * inverseProjection[4 + column] +
                    inverseProjection[8 + column] + inverseProjection[12 + column];
            };
            const float w = component(3);
            if (!(w > 0.0F) || !std::isfinite(w)) return fallback;
            const float corner = std::hypot(component(0) / w, component(1) / w, component(2) / w);
            if (!std::isfinite(corner)) return fallback;
            limit = std::max(limit, corner);
        }
    }
    return limit;
}

} // namespace horizon::mc::v26_60_9
