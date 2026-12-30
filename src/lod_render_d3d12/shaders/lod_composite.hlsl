#include "terrain_fog.hlsli"

Texture2D<float4> lodColor : register(t0);
Texture2D<float> lodDepth : register(t1);
Texture2D<float> sceneDepth : register(t2);
Texture2D<float4> hostColor : register(t3);

Texture2D<float4> waterReflection : register(t4);
Texture2D<float4> transparentAccumulation : register(t5);
Texture2D<float> transparentDepth : register(t6);

#ifdef V2_SUN_SHADOWS
Texture2D<float> sunMask : register(t7);
Texture2D<float> sunShadowHalf : register(t8);
#endif

cbuffer CompositeConstants : register(b0) {
    row_major float4x4 inverseSceneProjection;
    row_major float4x4 inverseLodProjection;
    float4 sceneDepthProjection;
    float4 worldUpInView;
    float4 viewport;
    float sceneClearValue;
    float viewEpsilon;
    uint depthFlags;
    float fogEnd;
    float4 fogColorStart;
    float outputRadianceScale;
    float classicFogDistance;
    float skyLightScale;
    float terrainRadius;
    float4 worldXInView;
#ifdef V2_SUN_SHADOWS
    float4 sunDirInView;
    row_major float4x4 lodProjection;
    uint shadowSteps;
    uint shadowFlags;
    float lodScaleX;
    float lodScaleY;
    float4 sunDirClip;
#endif
};

static const uint HasSceneDepth = 1u;
static const uint SceneReverseZ = 2u;
static const uint ClearDepthOnly = 4u;
static const uint RightHanded = 8u;
static const uint OutputSrgbEncode = 16u;
static const uint UseHostSkyFog = 32u;
static const uint FlipHostTexturesY = 64u;
static const uint ClassicSkyRemainder = 128u;
static const uint OutputHdr10 = 256u;
static const uint HostSkySrgb = 512u;
static const uint ScaledSceneDepth = 1024u;
static const uint ShadedFogBand = 2048u;
static const uint DisableDetailSharpen = 4096u;
static const uint DisableWaterReflection = 8192u;

static const uint NoWaterLayers = 16384u;
static const uint NoTransparentDepth = 32768u;
static const uint DisableNativeEdgeBlend = 65536u;

bool blendNativeEdge() {
    return classicFogDistance > 0.0 && (depthFlags & DisableNativeEdgeBlend) == 0u;
}

float4 waterAt(int3 at) {
    [branch] if ((depthFlags & NoWaterLayers) != 0u) return 0;
    return waterReflection.Load(at);
}

float frontDepth(int2 pixel) {
    [branch] if ((depthFlags & NoTransparentDepth) != 0u) return 0;
    return transparentDepth.Load(int3(pixel, 0));
}

float4 VSMain(uint index : SV_VertexID) : SV_Position {
    float2 uv = float2((index << 1u) & 2u, index & 2u);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 VSMainFarDepth(uint index : SV_VertexID) : SV_Position {
    float2 uv = float2((index << 1u) & 2u, index & 2u);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), asfloat(asuint(1.0f) - 1u), 1.0);
}

float viewSpaceZ(float2 ndc, float depth, float4x4 inverseProjection) {
    float4 view = mul(float4(ndc, depth, 1.0), inverseProjection);
    return view.w == 0.0 ? 3.402823e38 : abs(view.z / view.w);
}

float4 encodeOutput(float4 color) {
    color.rgb *= outputRadianceScale;
    if ((depthFlags & OutputHdr10) != 0u && color.a > 0.0) {
        // scRGB (80 nit reference white) to Rec.2020 / ST.2084.
        float3 linear709 = max(color.rgb / color.a, 0.0);
        float3 linear2020 = mul(float3x3(0.627404,0.329283,0.043313,
            0.069097,0.919540,0.011363, 0.016391,0.088013,0.895596), linear709);
        float3 p = pow(saturate(linear2020 * 0.008), 2610.0/16384.0);
        color.rgb = pow((3424.0/4096.0 + 2413.0/128.0*p)/(1.0 + 2392.0/128.0*p), 2523.0/32.0) * color.a;
    } else if ((depthFlags & OutputSrgbEncode) != 0u && color.a > 0.0) {
        float3 rgb = max(color.rgb / color.a, 0.0);
        color.rgb = lerp(12.92 * rgb, 1.055 * pow(rgb,1.0/2.4) - 0.055, step(0.0031308,rgb)) * color.a;
    }
    return color;
}

#ifdef V2_SUN_SHADOWS
float4 sampleScaledLodColor(float2 local, float centerDepth, int2 lodSize) {
    float2 coord = local * float2(lodScaleX, lodScaleY) - 0.5;
    int2 base = int2(floor(coord));
    float2 f = saturate(coord - float2(base));
    int2 maxP = max(lodSize - 1, int2(0, 0));
    float4 sum = 0.0;
    float wSum = 0.0;
    [unroll] for (int dy = 0; dy <= 1; ++dy) {
        float wy = dy == 0 ? (1.0 - f.y) : f.y;
        [unroll] for (int dx = 0; dx <= 1; ++dx) {
            float wx = dx == 0 ? (1.0 - f.x) : f.x;
            int2 p = clamp(base + int2(dx, dy), int2(0, 0), maxP);
            float d = max(lodDepth.Load(int3(p, 0)), frontDepth(p));
            float relDiff = abs(d - centerDepth) / max(centerDepth, 1e-6);
            float w = wx * wy * (d > 0.0 ? exp2(-relDiff * 64.0) : 0.0);
            sum += lodColor.Load(int3(p, 0)) * w;
            wSum += w;
        }
    }
    if (wSum > 1e-5) return sum / wSum;
    int2 nearest = clamp(int2(local * float2(lodScaleX, lodScaleY)), int2(0, 0), maxP);
    return lodColor.Load(int3(nearest, 0));
}
#endif

float4 terrainColor(int2 pixel, float2 local, float depth, float fogRange, bool scaledLod, int2 lodSize, out bool layered) {
#ifdef V2_SUN_SHADOWS
    float4 center = scaledLod ? sampleScaledLodColor(local, depth, lodSize) : lodColor.Load(int3(pixel, 0));
#else
    float4 center = lodColor.Load(int3(pixel, 0));
#endif
    float4 mask = waterAt(int3(pixel, 0));
    layered = mask.a > 0;
    if (layered) {
        float4 layers = transparentAccumulation.Load(int3(pixel, 0));
        float3 rgb = layers.rgb / max(layers.a, 1e-6);
        return float4(rgb * mask.a, mask.a) + center * (1.0 - mask.a);
    }
    if (scaledLod || center.a < 0.995 || (depthFlags & DisableDetailSharpen) != 0u || fogRange > 0.85) return center;
    // Retain one-pixel stone and grass detail after mip filtering. Never borrow
    // contrast from the sky, an object at another depth, or a water silhouette.
    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    float value = dot(center.rgb,luma);
    float strength = smoothstep(0.012,0.08,value);
    // Moonlit stone lies below the daylight threshold in linear color. Preserve
    // its texture while fading the filter to zero in complete darkness.
    float moonlight = 1.0 - smoothstep(0.05, 0.24, skyLightScale);
    if (classicFogDistance > 0.0 && (depthFlags & ShadedFogBand) == 0u) strength *= 1.0 - moonlight;
    else strength = max(strength, moonlight * smoothstep(0.00045, 0.0028, value));
    if (strength == 0) return center;
    const int2 offsets[4] = {int2(-1,0),int2(1,0),int2(0,-1),int2(0,1)};
    float difference = 0;
    [unroll] for (uint i=0; i<4; ++i) {
        int3 at = int3(pixel + offsets[i], 0);
        float4 neighbor = lodColor.Load(at);
        float depthGap = abs(lodDepth.Load(at) - depth) / depth;
        float weight = (neighbor.a >= 0.995 && waterAt(at).a == 0)
            ? 1.0 - smoothstep(0.025, 0.07, depthGap) : 0.0;
        difference += (value - dot(neighbor.rgb,luma)) * weight;
    }
    center.rgb *= 1.0 + strength * clamp(0.52 * difference / value, -0.48, 0.60);
    return center;
}

#ifdef V2_SUN_SHADOWS
float sampleBilateralSunShadow(int2 pixel, float centerDepth, int2 lodSize) {
    uint2 halfDims;
    sunShadowHalf.GetDimensions(halfDims.x, halfDims.y);
    int2 maxHalf = max(int2(halfDims) - 1, int2(0, 0));
    int2 baseHalf = pixel >> 1;
    int2 stepDir = (pixel & 1) * 2 - 1;
    int2 h00 = clamp(baseHalf, int2(0, 0), maxHalf);
    int2 h10 = clamp(baseHalf + int2(stepDir.x, 0), int2(0, 0), maxHalf);
    int2 h01 = clamp(baseHalf + int2(0, stepDir.y), int2(0, 0), maxHalf);
    int2 h11 = clamp(baseHalf + stepDir, int2(0, 0), maxHalf);
    float s00 = sunShadowHalf.Load(int3(h00, 0));
    float s10 = sunShadowHalf.Load(int3(h10, 0));
    float s01 = sunShadowHalf.Load(int3(h01, 0));
    float s11 = sunShadowHalf.Load(int3(h11, 0));
    // Uniform 2x2 shadow neighborhood (~85-95% of pixels): exact result without 4 full-res D32 loads + 4 exp2().
    [branch] if (s00 == s10 && s00 == s01 && s00 == s11) return s00;
    int2 fullSize = lodSize;
    int2 hCoords[4] = { h00, h10, h01, h11 };
    float sVals[4] = { s00, s10, s01, s11 };
    float wx0 = (pixel.x & 1) != 0 ? 0.5 : 0.75;
    float wx1 = (pixel.x & 1) != 0 ? 0.5 : 0.25;
    float wy0 = (pixel.y & 1) != 0 ? 0.5 : 0.75;
    float wy1 = (pixel.y & 1) != 0 ? 0.5 : 0.25;
    float weights[4] = { wx0 * wy0, wx1 * wy0, wx0 * wy1, wx1 * wy1 };
    float sum = 0.0;
    float wSum = 0.0;
    [unroll] for (uint i = 0u; i < 4u; ++i) {
        int2 p = min(hCoords[i] * 2, fullSize - 1);
        float sDepth = lodDepth.Load(int3(p, 0));
        float relDiff = abs(sDepth - centerDepth) / max(centerDepth, 1e-6);
        float depthW = sDepth > 0.0 ? exp2(-relDiff * 64.0) : 0.0;
        float w = weights[i] * depthW;
        sum += sVals[i] * w;
        wSum += w;
    }
    return wSum > 1e-5 ? (sum / wSum) : s00;
}

float4 shadowTerrain(float4 color, int2 pixel, float centerDepth, float fogRange, int2 lodSize, bool layered) {
    [branch] if (shadowSteps == 0 || layered || color.a < 0.995) return color;
    // Water writes zero to sunMask even over an opaque seabed.
    float share = (255.0 * sunMask.Load(int3(pixel, 0)) - 1.0) / 254.0;
    [branch] if (share <= 0) return color;
    float weight = share * sunDirInView.w * (1.0 - smoothstep(0.35, 1.0, fogRange));
    [branch] if (weight > 0.001) color.rgb *= 1.0 - weight * sampleBilateralSunShadow(pixel, centerDepth, lodSize);
    return color;
}
#endif

bool insideTerrainRadius(float3 pos) {
    if (terrainRadius <= 0.0) return true;
    float x = dot(pos,worldXInView.xyz);
    float z = dot(pos,cross(worldXInView.xyz,worldUpInView.xyz));
    return max(abs(x),abs(z)) <= terrainRadius;
}

float classicCoverage(float3 viewPosition) {
    // Hold the foreground at native depth, then crossfade before the final fogged samples.
    float fraction = length(viewPosition) / classicFogDistance;
    if ((depthFlags & ShadedFogBand) != 0u) return smoothstep(0.38, 0.68, fraction);
    return smoothstep(0.72, 0.97, fraction);
}

float4 PSMain(float4 position : SV_Position) : SV_Target0 {
    float2 local = position.xy - viewport.xy;
    int2 pixel = int2(local);
#ifdef V2_SUN_SHADOWS
    uint2 lodDims;
    lodDepth.GetDimensions(lodDims.x, lodDims.y);
    int2 lodSize = int2(lodDims);
    bool scaledLod = (lodScaleX < 0.999 || lodScaleY < 0.999);
    int2 lodPixel = scaledLod ? clamp(int2(local * float2(lodScaleX, lodScaleY)), int2(0, 0), max(lodSize - 1, int2(0, 0))) : pixel;
#else
    int2 lodSize = int2(viewport.zw);
    bool scaledLod = false;
    int2 lodPixel = pixel;
#endif
    float translucent = frontDepth(lodPixel);
    float lod = max(lodDepth.Load(int3(lodPixel, 0)), translucent);
    if (lod <= 0.0) {
        discard;
    }
    bool background = false;
    float coverage = 1.0;
    float2 ndc = local / viewport.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float4 view = mul(float4(ndc, lod, 1.0), inverseLodProjection);
    float3 viewPosition = view.xyz / view.w;
    if (!insideTerrainRadius(viewPosition)) discard;
    int2 hostPixel = int2(position.xy);
    if ((depthFlags & FlipHostTexturesY) != 0u) {
        hostPixel.y = int(viewport.y + viewport.w) - 1 - int(local.y);
    }
    if ((depthFlags & HasSceneDepth) != 0u) {
        int2 depthPixel = hostPixel;
        if ((depthFlags & ScaledSceneDepth) != 0u) {
            uint width, height;
            sceneDepth.GetDimensions(width, height);
            depthPixel = min(int2(local / viewport.zw * float2(width, height)), int2(width, height) - 1);
            if ((depthFlags & FlipHostTexturesY) != 0u) depthPixel.y = int(height) - 1 - depthPixel.y;
        }
        float scene = sceneDepth.Load(int3(depthPixel, 0));
        // 本帧原版已写入的最远深度也属于原版。实时覆盖必须与硬件深度路径一致，
        // 不能把清屏值附近的一整段 D24 深度当成天空。
        if ((depthFlags & ClearDepthOnly) != 0u) {
            background = scene == sceneClearValue;
        } else {
            background = (depthFlags & SceneReverseZ) != 0u
                ? scene <= sceneClearValue + 1e-6 : scene >= sceneClearValue - 1e-6;
        }
        if (!background) {
            float zLod = abs(viewPosition.z);
            if ((depthFlags & ClearDepthOnly) != 0u) {
                if (!blendNativeEdge()) discard;
                float zScene = viewSpaceZ(ndc, scene, inverseSceneProjection);
                if (zLod + min(0.125, viewEpsilon) >= zScene) discard;
                coverage = classicCoverage(viewPosition);
                if (coverage <= 0.0) discard;
            } else if (!(zLod < viewSpaceZ(ndc, scene, inverseSceneProjection) - viewEpsilon)) discard;
        }
    }
    float distance = length(viewPosition);
    float fogRange = terrainFogRange(distance, fogColorStart.w, fogEnd, terrainRadius > 0.0);
    bool layered;
    float4 color = terrainColor(lodPixel, local, lod, fogRange, scaledLod, lodSize, layered);
#ifdef V2_SUN_SHADOWS
    color = shadowTerrain(color, lodPixel, lod, fogRange, lodSize, layered || translucent > 0);
#endif
    if (background && (depthFlags & UseHostSkyFog) != 0u) {
        float fog = terrainFogOpacity(fogRange);
        float3 sky = hostColor.Load(int3(hostPixel, 0)).rgb;
        if ((depthFlags & HostSkySrgb) != 0u) {
            sky = max(sky,0.0);
            sky = lerp(sky / 12.92,pow((sky+0.055)/1.055,2.4),step(0.04045,sky));
        }
        color.rgb = max(color.rgb + (sky - fogColorStart.rgb) * (fog * color.a), 0.0);
        float aerial = 0.10 * smoothstep(fogColorStart.w, max(fogEnd, fogColorStart.w + 0.001), distance);
        if ((depthFlags & (DisableWaterReflection | NoWaterLayers)) == 0u) {
            float reflection = waterReflection.Load(int3(lodPixel, 0)).r;
            aerial += (1.0 - aerial) * reflection * lerp(0.34, 0.72, smoothstep(64.0, 480.0, distance));
        }
        color.rgb = lerp(color.rgb, sky * color.a, aerial);
    }
    return encodeOutput(color) * coverage;
}

struct HwDepthOut {
    float4 color : SV_Target0;
    float depth : SV_Depth;
};

HwDepthOut PSMainHwDepth(float4 position : SV_Position) {
    float2 local = position.xy - viewport.xy;
    int2 pixel = int2(local);
#ifdef V2_SUN_SHADOWS
    uint2 lodDims;
    lodDepth.GetDimensions(lodDims.x, lodDims.y);
    int2 lodSize = int2(lodDims);
    bool scaledLod = (lodScaleX < 0.999 || lodScaleY < 0.999);
    int2 lodPixel = scaledLod ? clamp(int2(local * float2(lodScaleX, lodScaleY)), int2(0, 0), max(lodSize - 1, int2(0, 0))) : pixel;
#else
    int2 lodSize = int2(viewport.zw);
    bool scaledLod = false;
    int2 lodPixel = pixel;
#endif
    float translucent = frontDepth(lodPixel);
    float lod = max(lodDepth.Load(int3(lodPixel, 0)), translucent);
    if (lod <= 0.0) {
        discard;
    }
    HwDepthOut output;
    float2 ndc = local / viewport.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float4 view = mul(float4(ndc, lod, 1.0), inverseLodProjection);
    float3 viewPosition = view.xyz / view.w;
    if (!insideTerrainRadius(viewPosition)) discard;
    float coverage = 1.0;
    bool remainder = (depthFlags & ClassicSkyRemainder) != 0u;
    if ((depthFlags & ClearDepthOnly) != 0u && blendNativeEdge()) {
        coverage = classicCoverage(viewPosition);
        if (remainder ? coverage >= 1.0 : coverage <= 0.0) discard;
    }
    float fogRange = terrainFogRange(length(viewPosition), fogColorStart.w, fogEnd, terrainRadius > 0.0);
    bool layered;
    float4 color = terrainColor(lodPixel, local, lod, fogRange, scaledLod, lodSize, layered);
#ifdef V2_SUN_SHADOWS
    color = shadowTerrain(color, lodPixel, lod, fogRange, lodSize, layered || translucent > 0);
#endif
    output.color = encodeOutput(color);
    if ((depthFlags & ClearDepthOnly) != 0u) {
        if (!blendNativeEdge()) {
            output.depth = asfloat(asuint(1.0f) - 1u);
            return output;
        }
        if (remainder) {
            // Over clear samples both passes must sum to the original premultiplied
            // LOD contribution, including partial water and glass coverage.
            output.color *= (1.0 - coverage) / (1.0 - output.color.a * coverage);
            output.depth = asfloat(asuint(1.0f) - 1u);
            return output;
        }
        output.color *= coverage;
    }
    float zLod = max(0.01, abs(viewPosition.z) +
        ((depthFlags & ClearDepthOnly) != 0u ? min(0.125, viewEpsilon) : viewEpsilon));
    float depthSign = (depthFlags & RightHanded) != 0u ? -1.0 : 1.0;
    float2 depthInput = float2(depthSign * zLod, 1.0);
    output.depth = clamp(dot(depthInput, sceneDepthProjection.xy) / dot(depthInput, sceneDepthProjection.zw), 0.0, asfloat(asuint(1.0f)-1u));
    return output;
}

// Constant-far-depth path without SV_Depth output: restores 4x MSAA hardware Early-Z culling
// for ClearDepthOnly (!blendNativeEdge) and ClassicSkyRemainder sky-only passes.
float4 PSMainHwFarDepth(float4 position : SV_Position) : SV_Target0 {
    float2 local = position.xy - viewport.xy;
    int2 pixel = int2(local);
#ifdef V2_SUN_SHADOWS
    uint2 lodDims;
    lodDepth.GetDimensions(lodDims.x, lodDims.y);
    int2 lodSize = int2(lodDims);
    bool scaledLod = (lodScaleX < 0.999 || lodScaleY < 0.999);
    int2 lodPixel = scaledLod ? clamp(int2(local * float2(lodScaleX, lodScaleY)), int2(0, 0), max(lodSize - 1, int2(0, 0))) : pixel;
#else
    int2 lodSize = int2(viewport.zw);
    bool scaledLod = false;
    int2 lodPixel = pixel;
#endif
    float translucent = frontDepth(lodPixel);
    float lod = max(lodDepth.Load(int3(lodPixel, 0)), translucent);
    if (lod <= 0.0) discard;
    float2 ndc = local / viewport.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float4 view = mul(float4(ndc, lod, 1.0), inverseLodProjection);
    float3 viewPosition = view.xyz / view.w;
    if (!insideTerrainRadius(viewPosition)) discard;
    float coverage = 1.0;
    bool remainder = (depthFlags & ClassicSkyRemainder) != 0u;
    if (remainder && blendNativeEdge()) {
        coverage = classicCoverage(viewPosition);
        if (coverage >= 1.0) discard;
    }
    float fogRange = terrainFogRange(length(viewPosition), fogColorStart.w, fogEnd, terrainRadius > 0.0);
    bool layered;
    float4 color = terrainColor(lodPixel, local, lod, fogRange, scaledLod, lodSize, layered);
#ifdef V2_SUN_SHADOWS
    color = shadowTerrain(color, lodPixel, lod, fogRange, lodSize, layered || translucent > 0);
#endif
    float4 outColor = encodeOutput(color);
    if (remainder && blendNativeEdge()) {
        outColor *= (1.0 - coverage) / (1.0 - outColor.a * coverage);
    }
    return outColor;
}
