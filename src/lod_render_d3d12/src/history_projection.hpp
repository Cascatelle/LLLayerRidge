#pragma once

#include "horizon/lod_render_d3d12/render_bridge.hpp"

namespace horizon::render::v2 {

// Row-vector Translate(currentEye - previousEye) * previousViewProjection.
// Subtract in double precision before converting large world coordinates to float.
inline Matrix4 historyProjection(Matrix4 previous, const std::array<double,3>& currentEye,
                                 const std::array<double,3>& previousEye) {
    for (unsigned col = 0; col < 4; ++col)
        for (unsigned axis = 0; axis < 3; ++axis)
            previous[12 + col] += static_cast<float>(currentEye[axis] - previousEye[axis]) * previous[4 * axis + col];
    return previous;
}

} // namespace horizon::render::v2
