#pragma once

#include <algorithm>
#include <array>

namespace horizon::rd::live {

using Matrix4 = std::array<float, 16>;

/**
 * @brief Builds the projection 3LR renders distant terrain with.
 * @details Keeps every host coefficient except the Z row, so the X/Y mapping (including asymmetric frusta and
 * host sub-pixel offsets) stays identical to native terrain; only near/far are replaced. Row-vector convention:
 * clip = v * P. The result maps @p lodNear to 1 and @p lodFar to 0 (reverse-Z).
 * @param sceneProj Host projection of the same frame.
 */
inline Matrix4 makeLodProjReverseZ(const Matrix4& sceneProj, float lodNear, float lodFar) {
    Matrix4 out = sceneProj;
    const auto denom = std::max(lodFar - lodNear, 1.0F);
    // [11] is the w row's z factor: +1 for left-handed (w = +z), -1 for right-handed (w = -z).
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
} // namespace horizon::rd::live
