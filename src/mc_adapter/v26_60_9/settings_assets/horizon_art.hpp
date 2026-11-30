#pragma once

#include <d2d1.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace horizon::ui::art {

using Microsoft::WRL::ComPtr;

// Logical layout dimensions in DIPs (96 DPI baseline).
inline constexpr float kWindowWidth = 500.0F;
inline constexpr float kWindowHeight = 484.0F;
inline constexpr float kBannerHeight = 146.0F;

[[nodiscard]] constexpr D2D1_COLOR_F rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b, float a = 1.0F) noexcept {
    return D2D1_COLOR_F{
        static_cast<float>(r) / 255.0F,
        static_cast<float>(g) / 255.0F,
        static_cast<float>(b) / 255.0F,
        a,
    };
}

[[nodiscard]] inline D2D1_COLOR_F lerpColor(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) noexcept {
    const float k = std::clamp(t, 0.0F, 1.0F);
    return D2D1_COLOR_F{
        a.r + (b.r - a.r) * k,
        a.g + (b.g - a.g) * k,
        a.b + (b.b - a.b) * k,
        a.a + (b.a - a.a) * k,
    };
}

// Inline rotation matrix builder to avoid any static import from d2d1.lib.
[[nodiscard]] inline D2D1_MATRIX_3X2_F makeRotationMatrix(float degrees, D2D1_POINT_2F center) noexcept {
    const float rad = degrees * (std::numbers::pi_v<float> / 180.0F);
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    D2D1_MATRIX_3X2_F m{};
    m._11 = c;
    m._12 = s;
    m._21 = -s;
    m._22 = c;
    m._31 = center.x - center.x * c + center.y * s;
    m._32 = center.y - center.x * s - center.y * c;
    return m;
}

// Curated HorizonBedrock color tokens ("Atmospheric Obsidian Slate & Horizon Sky").
struct Palette {
    static constexpr D2D1_COLOR_F canvasTop = rgba(13, 20, 29);
    static constexpr D2D1_COLOR_F canvasBottom = rgba(17, 25, 36);
    static constexpr D2D1_COLOR_F windowRim = rgba(148, 198, 232, 0.24F);
    static constexpr D2D1_COLOR_F windowInnerSheen = rgba(255, 255, 255, 0.07F);

    static constexpr D2D1_COLOR_F cardTop = rgba(23, 33, 45);
    static constexpr D2D1_COLOR_F cardBottom = rgba(19, 28, 39);
    static constexpr D2D1_COLOR_F cardBorder = rgba(148, 198, 232, 0.14F);
    static constexpr D2D1_COLOR_F cardTopSheen = rgba(255, 255, 255, 0.055F);
    static constexpr D2D1_COLOR_F cardDivider = rgba(148, 198, 232, 0.09F);

    static constexpr D2D1_COLOR_F textPrimary = rgba(242, 248, 253);
    static constexpr D2D1_COLOR_F textSecondary = rgba(169, 193, 214);
    static constexpr D2D1_COLOR_F textMuted = rgba(120, 147, 173);
    static constexpr D2D1_COLOR_F textSubtle = rgba(96, 121, 146);

    static constexpr D2D1_COLOR_F emerald = rgba(46, 204, 143);
    static constexpr D2D1_COLOR_F emeraldSoft = rgba(94, 234, 212);
    static constexpr D2D1_COLOR_F sky = rgba(56, 189, 248);
    static constexpr D2D1_COLOR_F skyLight = rgba(162, 222, 253);
    static constexpr D2D1_COLOR_F amber = rgba(246, 191, 79);
    static constexpr D2D1_COLOR_F coral = rgba(244, 132, 95);
    static constexpr D2D1_COLOR_F danger = rgba(224, 79, 95);

    static constexpr D2D1_COLOR_F trackRecess = rgba(10, 15, 23);
    static constexpr D2D1_COLOR_F trackBorder = rgba(148, 198, 232, 0.15F);
    static constexpr D2D1_COLOR_F focusRing = rgba(125, 211, 252, 0.90F);

    static constexpr D2D1_COLOR_F chipBg = rgba(17, 26, 37);
    static constexpr D2D1_COLOR_F chipHover = rgba(26, 39, 55);
    static constexpr D2D1_COLOR_F chipSelectedTop = rgba(22, 57, 74);
    static constexpr D2D1_COLOR_F chipSelectedBottom = rgba(19, 46, 61);

    static constexpr D2D1_COLOR_F secondaryBtnTop = rgba(29, 42, 58);
    static constexpr D2D1_COLOR_F secondaryBtnBottom = rgba(22, 33, 46);
    static constexpr D2D1_COLOR_F secondaryBtnHoverTop = rgba(37, 54, 74);
    static constexpr D2D1_COLOR_F secondaryBtnHoverBottom = rgba(28, 42, 58);
    static constexpr D2D1_COLOR_F secondaryBtnPress = rgba(18, 27, 39);

    static constexpr D2D1_COLOR_F primaryBtnTop = rgba(35, 166, 114);
    static constexpr D2D1_COLOR_F primaryBtnBottom = rgba(22, 134, 132);
    static constexpr D2D1_COLOR_F primaryBtnHoverTop = rgba(45, 189, 132);
    static constexpr D2D1_COLOR_F primaryBtnHoverBottom = rgba(29, 156, 152);
    static constexpr D2D1_COLOR_F primaryBtnPressTop = rgba(26, 132, 91);
    static constexpr D2D1_COLOR_F primaryBtnPressBottom = rgba(18, 108, 106);
};

// Draws a voxel-stepped mountain ridge polygon using crisp horizontal/vertical Minecraft terraces.
inline void fillVoxelRidge(ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1Brush* brush,
                           const std::array<float, 26>& heights, float left, float width, float baseY) {
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(geo.GetAddressOf()))) {
        return;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(sink.GetAddressOf()))) {
        return;
    }
    const float stepW = width / static_cast<float>(heights.size());
    sink->BeginFigure(D2D1::Point2F(left, baseY), D2D1_FIGURE_BEGIN_FILLED);
    for (std::size_t i = 0; i < heights.size(); ++i) {
        const float x0 = left + static_cast<float>(i) * stepW;
        const float x1 = x0 + stepW;
        const float y = baseY - heights[i];
        sink->AddLine(D2D1::Point2F(x0, y));
        sink->AddLine(D2D1::Point2F(x1, y));
    }
    sink->AddLine(D2D1::Point2F(left + width, baseY));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (SUCCEEDED(sink->Close())) {
        rt->FillGeometry(geo.Get(), brush);
    }
}

// Draws a tiny blocky Minecraft spruce tree silhouette anchored at (cx, baseY).
inline void drawVoxelPine(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                          float cx, float baseY, float scale, D2D1_COLOR_F color) {
    brush->SetColor(color);
    // Trunk
    rt->FillRectangle(D2D1::RectF(cx - 1.2F * scale, baseY - 4.0F * scale, cx + 1.2F * scale, baseY), brush);
    // Three stepped foliage tiers
    rt->FillRectangle(D2D1::RectF(cx - 5.2F * scale, baseY - 7.5F * scale, cx + 5.2F * scale, baseY - 3.5F * scale), brush);
    rt->FillRectangle(D2D1::RectF(cx - 3.8F * scale, baseY - 11.5F * scale, cx + 3.8F * scale, baseY - 7.5F * scale), brush);
    rt->FillRectangle(D2D1::RectF(cx - 2.0F * scale, baseY - 15.0F * scale, cx + 2.0F * scale, baseY - 11.5F * scale), brush);
}

// Draws the live-reactive HorizonBedrock panoramic diorama in the top banner.
// radiusNorm in [0.0, 1.0] maps 16..256 chunks and dynamically clears atmospheric mist
// to reveal distant voxel ridges, lake reflections, castle towers, and alpine peaks.
inline void drawHorizonBanner(ID2D1Factory* factory, ID2D1RenderTarget* rt,
                              ID2D1SolidColorBrush* brush, float width, float height,
                              float radiusNorm, float appliedNorm, bool hasUnsaved) {
    const float t = std::clamp(radiusNorm, 0.0F, 1.0F);
    const D2D1_RECT_F bannerRect = D2D1::RectF(0.0F, 0.0F, width, height);

    rt->PushAxisAlignedClip(bannerRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // 1. Atmospheric dawn-to-daylight sky gradient (opens up subtly at higher radius).
    {
        const D2D1_GRADIENT_STOP stops[4] = {
            {0.00F, lerpColor(rgba(10, 24, 42), rgba(13, 35, 62), t)},
            {0.44F, lerpColor(rgba(25, 58, 90), rgba(38, 86, 128), t)},
            {0.78F, lerpColor(rgba(68, 121, 148), rgba(95, 160, 186), t)},
            {1.00F, lerpColor(rgba(128, 165, 174), rgba(196, 186, 152), t)},
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        ComPtr<ID2D1LinearGradientBrush> skyBrush;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 4, coll.GetAddressOf())) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, 0.0F), D2D1::Point2F(0.0F, height)),
                coll.Get(), skyBrush.GetAddressOf()))) {
            rt->FillRectangle(bannerRect, skyBrush.Get());
        }
    }

    // 2. Warm horizon sun bloom positioned cleanly above the central lake valley.
    {
        const D2D1_POINT_2F sunCenter = D2D1::Point2F(width * 0.56F, height * 0.58F);
        const D2D1_GRADIENT_STOP stops[3] = {
            {0.00F, rgba(252, 232, 182, 0.34F + 0.26F * t)},
            {0.48F, rgba(162, 219, 232, 0.16F + 0.12F * t)},
            {1.00F, rgba(162, 219, 232, 0.00F)},
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        ComPtr<ID2D1RadialGradientBrush> glowBrush;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, coll.GetAddressOf())) &&
            SUCCEEDED(rt->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(sunCenter, D2D1::Point2F(0.0F, 0.0F), 176.0F, 90.0F),
                coll.Get(), glowBrush.GetAddressOf()))) {
            rt->FillRectangle(bannerRect, glowBrush.Get());
        }

        // Crisp square Minecraft-style distant sun disc glowing in the open sky above the bay.
        const float sunSize = 11.5F;
        brush->SetColor(rgba(255, 244, 210, 0.24F + 0.54F * t));
        rt->FillRectangle(D2D1::RectF(
            sunCenter.x - sunSize * 0.5F,
            sunCenter.y - 10.0F - sunSize * 0.5F,
            sunCenter.x + sunSize * 0.5F,
            sunCenter.y - 10.0F + sunSize * 0.5F), brush);
        // Subtle outer sun halo square
        brush->SetColor(rgba(255, 238, 188, 0.12F + 0.18F * t));
        rt->FillRectangle(D2D1::RectF(
            sunCenter.x - sunSize * 0.85F,
            sunCenter.y - 10.0F - sunSize * 0.85F,
            sunCenter.x + sunSize * 0.85F,
            sunCenter.y - 10.0F + sunSize * 0.85F), brush);
    }

    // 3. Subtle upper-sky voxel stars.
    {
        struct Star { float x, y, s, a; };
        constexpr std::array<Star, 9> kStars{{
            {218.0F, 18.0F, 1.5F, 0.36F}, {258.0F, 30.0F, 1.2F, 0.26F}, {296.0F, 16.0F, 1.8F, 0.42F},
            {338.0F, 26.0F, 1.4F, 0.32F}, {382.0F, 14.0F, 1.6F, 0.38F}, {416.0F, 32.0F, 1.2F, 0.24F},
            {442.0F, 20.0F, 1.5F, 0.30F}, {184.0F, 24.0F, 1.2F, 0.20F}, {314.0F, 38.0F, 1.2F, 0.20F},
        }};
        for (const auto& star : kStars) {
            brush->SetColor(rgba(225, 242, 255, star.a * (1.0F - 0.35F * t)));
            rt->FillRectangle(D2D1::RectF(star.x, star.y, star.x + star.s, star.y + star.s), brush);
        }
    }

    // 4. Flat layered Minecraft voxel clouds.
    {
        struct Cloud { float x, y, w, h, a; };
        constexpr std::array<Cloud, 4> kClouds{{
            {226.0F, 48.0F, 56.0F, 5.0F, 0.24F},
            {304.0F, 37.0F, 72.0F, 5.5F, 0.28F},
            {392.0F, 52.0F, 50.0F, 4.5F, 0.22F},
            {154.0F, 58.0F, 42.0F, 4.0F, 0.16F},
        }};
        for (const auto& c : kClouds) {
            brush->SetColor(rgba(232, 245, 255, c.a));
            rt->FillRectangle(D2D1::RectF(c.x, c.y, c.x + c.w, c.y + c.h), brush);
            brush->SetColor(rgba(148, 189, 216, c.a * 0.55F));
            rt->FillRectangle(D2D1::RectF(c.x + 2.0F, c.y + c.h, c.x + c.w - 2.0F, c.y + c.h + 2.0F), brush);
        }
    }

    const float horizonY = height - 18.0F;
    const D2D1_COLOR_F mistTint = lerpColor(rgba(82, 134, 158), rgba(145, 188, 200), t);

    // 5. Layer 4 — Far Horizon Alpine Peaks (160–256 chunks visibility).
    {
        const float farReveal = std::clamp((t - 0.30F) / 0.70F, 0.0F, 1.0F);
        constexpr std::array<float, 26> kFarPeaks{
            14, 18, 22, 20, 27, 35, 42, 46, 38, 30, 23, 20, 22,
            25, 29, 34, 41, 48, 43, 36, 30, 34, 42, 37, 29, 21,
        };
        const D2D1_COLOR_F ridgeColor = lerpColor(
            D2D1_COLOR_F{mistTint.r, mistTint.g, mistTint.b, 0.18F},
            rgba(74, 118, 146, 0.80F),
            farReveal);
        brush->SetColor(ridgeColor);
        fillVoxelRidge(factory, rt, brush, kFarPeaks, 0.0F, width, horizonY);

        // Delicate sunlit snow caps on the highest far peaks when radius is high.
        if (farReveal > 0.25F) {
            const float snowAlpha = (farReveal - 0.25F) * 0.70F;
            brush->SetColor(rgba(235, 245, 252, snowAlpha));
            const float stepW = width / static_cast<float>(kFarPeaks.size());
            for (const std::size_t idx : {6U, 7U, 16U, 17U, 18U, 22U}) {
                const float x0 = static_cast<float>(idx) * stepW;
                const float topY = horizonY - kFarPeaks[idx];
                rt->FillRectangle(D2D1::RectF(x0, topY, x0 + stepW, topY + 3.5F), brush);
            }
        }
    }

    // 6. Layer 3 — Mid-Far Ridge & Silhouetted Voxel Castle (96–192 chunks visibility).
    {
        const float midFarReveal = std::clamp((t - 0.12F) / 0.65F, 0.0F, 1.0F);
        constexpr std::array<float, 26> kMidFarRidge{
            22, 25, 29, 27, 23, 19, 16, 14, 15, 18, 21, 23, 21,
            18, 15, 16, 19, 23, 28, 32, 34, 33, 29, 25, 23, 26,
        };
        brush->SetColor(lerpColor(
            D2D1_COLOR_F{mistTint.r, mistTint.g, mistTint.b, 0.34F},
            rgba(45, 81, 108, 0.90F),
            midFarReveal));
        fillVoxelRidge(factory, rt, brush, kMidFarRidge, 0.0F, width, horizonY + 2.0F);

        // Distant voxel castle silhouette perched cleanly on the right-side bluff (clear of sun).
        if (midFarReveal > 0.05F) {
            const float cx = 398.0F;
            const float cy = horizonY - 29.0F;
            brush->SetColor(lerpColor(rgba(74, 117, 142, 0.35F), rgba(33, 62, 86, 0.95F), midFarReveal));
            // Keep body + 3 voxel spires
            rt->FillRectangle(D2D1::RectF(cx - 14.0F, cy - 11.0F, cx + 14.0F, cy + 5.0F), brush);
            rt->FillRectangle(D2D1::RectF(cx - 12.0F, cy - 20.0F, cx - 6.0F, cy - 11.0F), brush);
            rt->FillRectangle(D2D1::RectF(cx - 3.5F, cy - 26.0F, cx + 3.5F, cy - 11.0F), brush);
            rt->FillRectangle(D2D1::RectF(cx + 6.0F, cy - 19.0F, cx + 12.0F, cy - 11.0F), brush);
            // Tiny spire flags
            rt->FillRectangle(D2D1::RectF(cx - 1.0F, cy - 30.0F, cx + 1.0F, cy - 26.0F), brush);
            rt->FillRectangle(D2D1::RectF(cx - 10.0F, cy - 23.0F, cx - 8.0F, cy - 20.0F), brush);
            // Warm tiny castle window glow
            brush->SetColor(rgba(250, 214, 128, 0.55F * midFarReveal));
            rt->FillRectangle(D2D1::RectF(cx - 1.0F, cy - 18.0F, cx + 1.0F, cy - 15.0F), brush);
            rt->FillRectangle(D2D1::RectF(cx + 7.5F, cy - 15.0F, cx + 9.5F, cy - 13.0F), brush);
            rt->FillRectangle(D2D1::RectF(cx - 9.5F, cy - 15.0F, cx - 7.5F, cy - 13.0F), brush);
        }
    }

    // 7. Distant voxel lake surface & shimmering sky reflection (center-right bay).
    {
        const float lakeReveal = std::clamp(0.30F + t * 0.70F, 0.0F, 1.0F);
        const D2D1_RECT_F lakeRect = D2D1::RectF(175.0F, horizonY - 12.0F, width, height);
        const D2D1_GRADIENT_STOP stops[2] = {
            {0.0F, lerpColor(rgba(40, 96, 124, 0.75F), rgba(42, 118, 152, 0.92F), lakeReveal)},
            {1.0F, rgba(16, 41, 61, 0.96F)},
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        ComPtr<ID2D1LinearGradientBrush> waterBrush;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, coll.GetAddressOf())) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, horizonY - 12.0F), D2D1::Point2F(0.0F, height)),
                coll.Get(), waterBrush.GetAddressOf()))) {
            rt->FillRectangle(lakeRect, waterBrush.Get());
        }

        // Crisp horizontal voxel water reflections beneath the central sun
        brush->SetColor(rgba(246, 238, 212, 0.16F + 0.22F * lakeReveal));
        rt->FillRectangle(D2D1::RectF(256.0F, horizonY - 8.5F, 304.0F, horizonY - 6.8F), brush);
        rt->FillRectangle(D2D1::RectF(264.0F, horizonY - 4.2F, 296.0F, horizonY - 2.6F), brush);
        brush->SetColor(rgba(210, 236, 248, 0.14F + 0.12F * lakeReveal));
        rt->FillRectangle(D2D1::RectF(336.0F, horizonY - 5.5F, 376.0F, horizonY - 4.0F), brush);
    }

    // 8. Layer 2 — Midground Emerald-Slate Shoreline & Hills (32–96 chunks).
    {
        const float nearMidReveal = std::clamp(0.45F + t * 0.55F, 0.0F, 1.0F);
        constexpr std::array<float, 26> kMidShore{
            30, 32, 30, 27, 23, 20, 18, 15, 13, 10, 7, 4, 2,
            0, 0, 0, 0, 2, 5, 9, 13, 16, 19, 22, 25, 28,
        };
        brush->SetColor(lerpColor(rgba(34, 66, 84, 0.82F), rgba(24, 54, 68, 0.96F), nearMidReveal));
        fillVoxelRidge(factory, rt, brush, kMidShore, 0.0F, width, horizonY + 8.0F);
    }

    // 9. Atmospheric Mist Curtain — recedes as radius increases from 16 -> 256!
    {
        const float fogStrength = (1.0F - t) * 0.62F;
        if (fogStrength > 0.01F) {
            const D2D1_GRADIENT_STOP stops[3] = {
                {0.00F, D2D1_COLOR_F{mistTint.r, mistTint.g, mistTint.b, 0.00F}},
                {0.58F, D2D1_COLOR_F{mistTint.r, mistTint.g, mistTint.b, fogStrength * 0.72F}},
                {1.00F, D2D1_COLOR_F{mistTint.r, mistTint.g, mistTint.b, fogStrength}},
            };
            ComPtr<ID2D1GradientStopCollection> coll;
            ComPtr<ID2D1LinearGradientBrush> fogBrush;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, coll.GetAddressOf())) &&
                SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, 34.0F), D2D1::Point2F(0.0F, horizonY + 8.0F)),
                    coll.Get(), fogBrush.GetAddressOf()))) {
                rt->FillRectangle(D2D1::RectF(0.0F, 34.0F, width, horizonY + 8.0F), fogBrush.Get());
            }
        }
    }

    // 10. Layer 1 — Crisp Foreground Vanilla Terrain & Voxel Pines (always clear!).
    {
        constexpr std::array<float, 26> kForeground{
            24, 22, 20, 17, 15, 13, 10, 8, 5, 3, 2, 0, 0,
            0, 0, 0, 0, 0, 0, 2, 4, 7, 10, 13, 16, 19,
        };
        brush->SetColor(rgba(16, 29, 39, 0.98F));
        fillVoxelRidge(factory, rt, brush, kForeground, 0.0F, width, height);

        // Crisp emerald grass top edge along the left foreground cliff
        brush->SetColor(rgba(52, 168, 122, 0.48F));
        const float stepW = width / static_cast<float>(kForeground.size());
        for (std::size_t i = 0; i < 8; ++i) {
            const float x0 = static_cast<float>(i) * stepW;
            const float y = height - kForeground[i];
            rt->FillRectangle(D2D1::RectF(x0, y, x0 + stepW, y + 2.0F), brush);
        }

        // Foreground blocky spruce trees
        const D2D1_COLOR_F pineDark = rgba(15, 34, 42, 0.96F);
        const D2D1_COLOR_F pineMid = rgba(21, 47, 56, 0.94F);
        drawVoxelPine(rt, brush, 28.0F, height - 22.0F, 1.05F, pineDark);
        drawVoxelPine(rt, brush, 48.0F, height - 19.0F, 0.85F, pineMid);
        drawVoxelPine(rt, brush, 96.0F, height - 14.0F, 0.78F, pineDark);
        drawVoxelPine(rt, brush, 456.0F, height - 13.0F, 0.88F, pineMid);
        drawVoxelPine(rt, brush, 478.0F, height - 17.0F, 1.08F, pineDark);

        // Cozy foreground voxel cottage with warm lantern window
        const float hx = 68.0F;
        const float hy = height - 16.0F;
        brush->SetColor(rgba(22, 34, 46, 0.98F));
        rt->FillRectangle(D2D1::RectF(hx - 8.0F, hy - 8.0F, hx + 8.0F, hy), brush);
        brush->SetColor(rgba(30, 48, 62, 0.98F));
        rt->FillRectangle(D2D1::RectF(hx - 10.0F, hy - 11.0F, hx + 10.0F, hy - 8.0F), brush);
        rt->FillRectangle(D2D1::RectF(hx - 6.0F, hy - 14.0F, hx + 6.0F, hy - 11.0F), brush);
        brush->SetColor(rgba(251, 206, 108, 0.92F));
        rt->FillRectangle(D2D1::RectF(hx - 4.0F, hy - 6.0F, hx - 1.5F, hy - 3.5F), brush);
        rt->FillRectangle(D2D1::RectF(hx + 1.5F, hy - 6.0F, hx + 4.0F, hy - 3.5F), brush);
    }

    // 11. Subtle bottom dark-slate vignette so the banner merges seamlessly into the canvas.
    {
        const D2D1_GRADIENT_STOP stops[3] = {
            {0.00F, rgba(13, 20, 29, 0.00F)},
            {0.62F, rgba(13, 20, 29, 0.45F)},
            {1.00F, Palette::canvasTop},
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        ComPtr<ID2D1LinearGradientBrush> fadeBrush;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, coll.GetAddressOf())) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, height - 36.0F), D2D1::Point2F(0.0F, height)),
                coll.Get(), fadeBrush.GetAddressOf()))) {
            rt->FillRectangle(D2D1::RectF(0.0F, height - 36.0F, width, height), fadeBrush.Get());
        }
    }

    // 12. Delicate Horizon Sightline Range Bar along the bottom of the diorama.
    {
        const float barLeft = 22.0F;
        const float barRight = width - 22.0F;
        const float barW = barRight - barLeft;
        const float barY = height - 8.5F;

        // Track rail
        brush->SetColor(rgba(162, 212, 240, 0.16F));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barLeft, barY - 1.2F, barRight, barY + 1.2F), 1.2F, 1.2F), brush);

        // Active sightline beam proportional to radius (starts at min fraction so even 16 chunks shows a clear segment)
        const float visualFrac = 0.0625F + t * 0.9375F; // 16/256 .. 256/256
        const float tipX = barLeft + barW * visualFrac;
        {
            const D2D1_GRADIENT_STOP stops[3] = {
                {0.00F, Palette::emerald},
                {0.72F, Palette::sky},
                {1.00F, t > 0.72F ? Palette::amber : Palette::skyLight},
            };
            ComPtr<ID2D1GradientStopCollection> coll;
            ComPtr<ID2D1LinearGradientBrush> beamBrush;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, coll.GetAddressOf())) &&
                SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(barLeft, barY), D2D1::Point2F(barRight, barY)),
                    coll.Get(), beamBrush.GetAddressOf()))) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barLeft, barY - 1.6F, tipX, barY + 1.6F), 1.6F, 1.6F), beamBrush.Get());
            }
        }

        // Applied ghost mark on horizon bar when unsaved
        if (hasUnsaved) {
            const float appliedFrac = 0.0625F + std::clamp(appliedNorm, 0.0F, 1.0F) * 0.9375F;
            const float ax = barLeft + barW * appliedFrac;
            brush->SetColor(rgba(246, 191, 79, 0.85F));
            rt->FillRectangle(D2D1::RectF(ax - 1.0F, barY - 4.0F, ax + 1.0F, barY + 4.0F), brush);
        }

        // Glowing horizon beacon tip
        brush->SetColor(rgba(125, 211, 252, 0.34F));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tipX, barY), 6.0F, 6.0F), brush);
        brush->SetColor(rgba(235, 250, 255, 0.96F));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tipX, barY), 2.5F, 2.5F), brush);
    }

    rt->PopAxisAlignedClip();
}

// Custom geometric HorizonBedrock emblem (layered voxel sun rising over distant blocks).
inline void drawHorizonEmblem(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                              float x, float y, float size) {
    const D2D1_ROUNDED_RECT badge = D2D1::RoundedRect(D2D1::RectF(x, y, x + size, y + size), 7.5F, 7.5F);
    brush->SetColor(rgba(11, 24, 38, 0.78F));
    rt->FillRoundedRectangle(badge, brush);
    brush->SetColor(rgba(125, 211, 252, 0.38F));
    rt->DrawRoundedRectangle(badge, brush, 1.0F);

    const float cx = x + size * 0.5F;
    const float cy = y + size * 0.54F;

    // Warm horizon sun square
    brush->SetColor(rgba(250, 214, 128, 0.95F));
    rt->FillRectangle(D2D1::RectF(cx - 3.2F, cy - 8.2F, cx + 3.2F, cy - 1.8F), brush);

    // Distant sky ridge (cyan)
    brush->SetColor(Palette::sky);
    rt->FillRectangle(D2D1::RectF(x + 5.5F, cy - 1.0F, x + size - 5.5F, cy + 2.5F), brush);
    rt->FillRectangle(D2D1::RectF(cx - 2.0F, cy - 3.5F, cx + 6.5F, cy - 0.5F), brush);

    // Near emerald voxel foreground
    brush->SetColor(Palette::emerald);
    rt->FillRectangle(D2D1::RectF(x + 5.5F, cy + 2.2F, x + size - 5.5F, y + size - 5.0F), brush);
    rt->FillRectangle(D2D1::RectF(x + 7.5F, cy + 0.2F, cx + 1.5F, cy + 2.6F), brush);
}

// Crisp vector Close ("×") glyph.
inline void drawCloseIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                          ID2D1StrokeStyle* roundStroke, D2D1_POINT_2F center, float radius, D2D1_COLOR_F color) {
    brush->SetColor(color);
    rt->DrawLine(D2D1::Point2F(center.x - radius, center.y - radius),
                 D2D1::Point2F(center.x + radius, center.y + radius), brush, 1.7F, roundStroke);
    rt->DrawLine(D2D1::Point2F(center.x + radius, center.y - radius),
                 D2D1::Point2F(center.x - radius, center.y + radius), brush, 1.7F, roundStroke);
}

// Crisp vector Minus / Plus stepper glyphs.
inline void drawStepperIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                            ID2D1StrokeStyle* roundStroke, D2D1_POINT_2F center, bool isPlus, D2D1_COLOR_F color) {
    brush->SetColor(color);
    const float r = 4.6F;
    rt->DrawLine(D2D1::Point2F(center.x - r, center.y),
                 D2D1::Point2F(center.x + r, center.y), brush, 1.8F, roundStroke);
    if (isPlus) {
        rt->DrawLine(D2D1::Point2F(center.x, center.y - r),
                     D2D1::Point2F(center.x, center.y + r), brush, 1.8F, roundStroke);
    }
}

// Crisp vector Checkmark icon for "保存应用".
inline void drawCheckIcon(ID2D1Factory* factory, ID2D1RenderTarget* rt,
                          ID2D1SolidColorBrush* brush, ID2D1StrokeStyle* roundStroke,
                          D2D1_POINT_2F center, float scale, D2D1_COLOR_F color) {
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(geo.GetAddressOf())) || FAILED(geo->Open(sink.GetAddressOf()))) {
        return;
    }
    sink->BeginFigure(D2D1::Point2F(center.x - 5.2F * scale, center.y + 0.4F * scale), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine(D2D1::Point2F(center.x - 1.4F * scale, center.y + 4.3F * scale));
    sink->AddLine(D2D1::Point2F(center.x + 5.6F * scale, center.y - 4.0F * scale));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (SUCCEEDED(sink->Close())) {
        brush->SetColor(color);
        rt->DrawGeometry(geo.Get(), brush, 2.0F * scale, roundStroke);
    }
}

// Crisp vector Circular Refresh icon with optional spin animation angle (degrees).
inline void drawRefreshIcon(ID2D1Factory* factory, ID2D1RenderTarget* rt,
                            ID2D1SolidColorBrush* brush, ID2D1StrokeStyle* roundStroke,
                            D2D1_POINT_2F center, float scale, float spinDegrees, D2D1_COLOR_F color) {
    D2D1_MATRIX_3X2_F prevTransform{};
    rt->GetTransform(&prevTransform);
    if (std::abs(spinDegrees) > 0.01F) {
        rt->SetTransform(makeRotationMatrix(spinDegrees, center));
    }

    const float r = 5.8F * scale;
    const auto pt = [&](float deg) {
        const float rad = deg * (std::numbers::pi_v<float> / 180.0F);
        return D2D1::Point2F(center.x + r * std::cos(rad), center.y + r * std::sin(rad));
    };

    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(factory->CreatePathGeometry(geo.GetAddressOf())) && SUCCEEDED(geo->Open(sink.GetAddressOf()))) {
        // Upper clockwise arc (-150° to -20°)
        sink->BeginFigure(pt(-150.0F), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(
            pt(-20.0F), D2D1::SizeF(r, r), 0.0F,
            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        // Lower clockwise arc (30° to 160°)
        sink->BeginFigure(pt(30.0F), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(
            pt(160.0F), D2D1::SizeF(r, r), 0.0F,
            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        // Upper-right arrowhead
        const D2D1_POINT_2F tip1 = pt(-20.0F);
        sink->BeginFigure(D2D1::Point2F(tip1.x - 3.6F * scale, tip1.y - 0.6F * scale), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(tip1);
        sink->AddLine(D2D1::Point2F(tip1.x + 0.5F * scale, tip1.y - 3.7F * scale));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        // Lower-left arrowhead
        const D2D1_POINT_2F tip2 = pt(160.0F);
        sink->BeginFigure(D2D1::Point2F(tip2.x + 3.6F * scale, tip2.y + 0.6F * scale), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(tip2);
        sink->AddLine(D2D1::Point2F(tip2.x - 0.5F * scale, tip2.y + 3.7F * scale));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        if (SUCCEEDED(sink->Close())) {
            brush->SetColor(color);
            rt->DrawGeometry(geo.Get(), brush, 1.75F * scale, roundStroke);
        }
    }

    rt->SetTransform(prevTransform);
}

} // namespace horizon::ui::art
