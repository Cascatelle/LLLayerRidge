#pragma once

#include <algorithm>
#include <array>

namespace horizon::rd::live {

using Matrix4 = std::array<float, 16>;

inline Matrix4 makeLodProjReverseZ(const Matrix4& sceneProj, float lodNear, float lodFar) {
    Matrix4 out = sceneProj;
    const auto denom = std::max(lodFar - lodNear, 1.0F);

    if (out[11] < 0.0F) {
        out[10] = lodNear / denom;
        out[11] = -1.0F;
    } else {
        out[10] = -lodNear / denom;
        out[11] = 1.0F;
    }
    out[14] = (lodFar * lodNear) / denom;
    out[15] = 0.0F;
    return out;
}
}
