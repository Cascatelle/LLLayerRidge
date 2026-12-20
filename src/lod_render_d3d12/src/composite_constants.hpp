#pragma once

#include "horizon/lod_render_d3d12/quality_options.hpp"
#include "horizon/lod_render_d3d12/render_bridge.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace horizon::render::v2 {

// b0 in the V2 composite shaders. Each pass uses its own fence-owned CBV slice.
struct alignas(16) CompositeConstants {
    Matrix4 inverseSceneProjection{};
    Matrix4 inverseLodProjection{};
    std::array<float, 4> sceneDepthProjection{};
    std::array<float, 4> worldUpInView{};
    std::array<float, 4> viewport{};
    float sceneClearValue{1.0F};
    float viewEpsilon{0.05F};
    std::uint32_t depthFlags{};
    float fogEnd{512.0F};
    std::array<float, 4> fogColorStart{};
    float outputRadianceScale{1.0F};
    float classicFogDistance{};
    float skyLightScale{1.0F};
    float terrainRadius{};
    std::array<float, 4> worldXInView{};
    std::array<float, 4> sunDirInView{};
    Matrix4 lodProjection{};
    std::uint32_t shadowSteps{};
    std::uint32_t shadowFlags{};
    float lodScaleX{1.0F};
    float lodScaleY{1.0F};
    alignas(16) std::array<float,4> sunDirClip{};
};
static_assert(offsetof(CompositeConstants, sunDirInView) == 240);
static_assert(offsetof(CompositeConstants, lodProjection) == 256);
static_assert(offsetof(CompositeConstants, shadowSteps) == 320);
static_assert(offsetof(CompositeConstants, shadowFlags) == 324);
static_assert(offsetof(CompositeConstants, lodScaleX) == 328);
static_assert(offsetof(CompositeConstants, lodScaleY) == 332);
static_assert(offsetof(CompositeConstants, sunDirClip) == 336);
static_assert(sizeof(CompositeConstants) == 352);

inline void setCompositeSun(CompositeConstants& c, const FrameViewContext& frame, RenderMode mode,
                            SunShadowQuality quality) {
    c.sunDirInView = {};
    c.shadowSteps = 0;
    c.shadowFlags = 0;
    if (quality == SunShadowQuality::Off || mode == RenderMode::ArkeShaderpack || mode == RenderMode::ArkeL1Composite)
        return;
    const auto [x, y, z] = frame.sunDirection;
    const float worldLength = std::sqrt(x*x + y*y + z*z);
    // The adapter gives the Nether and End a below-horizon sun.
    if (!(y > 0 && worldLength > 0 && frame.rain < 1 && frame.skyLightScale > 0)) return;
    const auto& m = frame.view;
    std::array direction{x*m[0] + y*m[4] + z*m[8], x*m[1] + y*m[5] + z*m[9], x*m[2] + y*m[6] + z*m[10]};
    const float length = std::hypot(direction[0], direction[1], direction[2]);
    if (!std::isfinite(length) || length < 1e-6F) return;
    const float elevation = std::clamp(y / (0.24F * worldLength), 0.0F, 1.0F);
    const float clear = 1.0F - std::clamp(frame.rain, 0.0F, 1.0F);
    c.sunDirInView = {direction[0]/length, direction[1]/length, direction[2]/length,
                      elevation * elevation * (3 - 2 * elevation) * clear * clear};
    const bool ultra = quality == SunShadowQuality::Ultra;
    c.shadowSteps = ultra ? 20u : quality == SunShadowQuality::High ? 12u : 6u;
    c.shadowFlags = ultra ? 1u : 0u;
}

} // namespace horizon::render::v2
