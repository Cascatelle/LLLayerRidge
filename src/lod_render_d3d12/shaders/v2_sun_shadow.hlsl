#include "terrain_fog.hlsli"

Texture2D<float> lodDepth : register(t0);
Texture2D<float> sunMask : register(t1);
Texture2D<float> sceneDepth : register(t2);
RWTexture2D<unorm float> outShadowHalf : register(u0);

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
    float4 sunDirInView;
    row_major float4x4 lodProjection;
    uint shadowSteps;
    uint shadowFlags;
    float lodScaleX;
    float lodScaleY;
    float4 sunDirClip;
};

float viewSpaceZ(float2 ndc, float depth, float4x4 inverseProjection) {
    float4 view = mul(float4(ndc, depth, 1.0), inverseProjection);
    return view.w == 0.0 ? 3.402823e38 : abs(view.z / view.w);
}

float computeSunOcclusion(float3 receiver, int2 pixel, float2 fullSizeF, float dist) {
    float4 clip = mul(float4(receiver, 1.0), lodProjection);
    float footprint = max(0.05, 2.0 * abs(clip.w) * max(
        rcp(fullSizeF.x * abs(lodProjection[0][0])), rcp(fullSizeF.y * abs(lodProjection[1][1]))));
    float bias = clamp(0.75 * footprint, 0.09, 1.5);
    float3 origin = receiver - normalize(receiver) * bias;
    clip = mul(float4(origin, 1.0), lodProjection);
    float4 direction = sunDirClip;
    float reach = max(0.55, footprint);
    bool ultra = (shadowFlags & 1u) != 0u;
    if (ultra) {
        float noise = frac(52.9829189 * frac(dot(float2(pixel), float2(0.06711056, 0.00583715))));
        reach *= lerp(0.7, 1.3, noise);
    }
    uint maxSteps = dist > 1400.0 ? min(shadowSteps, 6u) : (dist > 850.0 ? min(shadowSteps, 10u) : shadowSteps);
    float strongest = 0.0, supported = 0.0;
    int2 lastHit = pixel;
    [loop] for (uint i = 0; i < maxSteps; ++i) {
        float4 probe = clip + reach * direction;
        if (probe.w <= 0.0 || probe.z <= 0.0 || probe.z >= probe.w) break;
        float3 ndc = probe.xyz / probe.w;
        float2 uv = ndc.xy * float2(0.5, -0.5) + 0.5;
        if (any(uv <= 0.0) || any(uv >= 1.0)) break;
        int2 at = int2(uv * fullSizeF);
        float depth = lodDepth.Load(int3(at, 0));
        if (depth > ndc.z && any(at != pixel)) {
            float axial = abs((depth * inverseLodProjection[2][2] + inverseLodProjection[3][2]) /
                              (depth * inverseLodProjection[2][3] + inverseLodProjection[3][3]));
            if ((shadowFlags & 2u) != 0u) {
                float2 sampleNdc = (float2(at) + 0.5) / fullSizeF * float2(2.0, -2.0) + float2(-1.0, 1.0);
                axial = viewSpaceZ(sampleNdc, depth, inverseLodProjection);
            }
            float gap = abs(origin.z + reach * sunDirInView.z) - axial;
            float width = max(0.4, footprint);
            float thickness = (ultra ? min(13.0, 1.0 + 0.22 * reach) : min(8.0, 1.0 + 0.27 * reach)) + bias;
            float hit = smoothstep(bias, bias + width, gap) * (1.0 - smoothstep(thickness, thickness + width, gap));
            if (hit > supported && any(at != lastHit) && sunMask.Load(int3(at, 0)) > 0.0) {
                float2 edge = min(uv, 1.0 - uv) * fullSizeF;
                hit *= saturate(min(edge.x, edge.y) * 0.25);
                lastHit = at;
                supported = max(supported, min(strongest, hit));
                strongest = max(strongest, hit);
                if (supported >= 0.995) break;
            }
        }
        reach = ultra ? reach * 1.24 + 0.48 : shadowSteps == 6u ? reach * 1.75 + 0.65 : reach * 1.28 + 0.38;
        if (ultra && reach > 192.0) break;
    }
    return lerp(strongest, supported, 0.35);
}

[numthreads(8, 8, 1)]
void CSHalfSunShadow(uint3 tid : SV_DispatchThreadID) {
    uint2 halfDims;
    outShadowHalf.GetDimensions(halfDims.x, halfDims.y);
    if (tid.x >= halfDims.x || tid.y >= halfDims.y) return;
    uint2 lodDims;
    lodDepth.GetDimensions(lodDims.x, lodDims.y);
    int2 fullSize = int2(lodDims);
    float2 fullSizeF = float2(lodDims);
    int2 pixel = min(int2(tid.xy) * 2, fullSize - 1);
    float depth = lodDepth.Load(int3(pixel, 0));
    if (depth <= 0.0 || shadowSteps == 0u) {
        outShadowHalf[tid.xy] = 0.0;
        return;
    }
    float share = (255.0 * sunMask.Load(int3(pixel, 0)) - 1.0) / 254.0;
    if (share <= 0.0) {
        outShadowHalf[tid.xy] = 0.0;
        return;
    }
    float2 ndc = (float2(pixel) + 0.5) / fullSizeF * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float4 view = mul(float4(ndc, depth, 1.0), inverseLodProjection);
    float3 viewPosition = view.xyz / view.w;
    if ((shadowFlags & 4u) != 0u) {
        uint sceneW, sceneH;
        sceneDepth.GetDimensions(sceneW, sceneH);
        const float2 uv = ndc * float2(0.5, -0.5) + 0.5;
        const bool scaled = (depthFlags & 1024u) != 0u;
        int2 samplePixel = scaled ? int2(uv * float2(sceneW, sceneH))
                                  : int2(viewport.xy + uv * viewport.zw);
        if ((depthFlags & 64u) != 0u) samplePixel.y = int(sceneH) - 1 - samplePixel.y;
        samplePixel = clamp(samplePixel, 0, int2(sceneW, sceneH) - 1);
        float scene = sceneDepth.Load(int3(samplePixel, 0));
        if (abs(scene - sceneClearValue) > 1e-6 && viewSpaceZ(ndc, scene, inverseSceneProjection) < abs(viewPosition.z)) {
            outShadowHalf[tid.xy] = 0.0;
            return;
        }
    }
    float dist = length(viewPosition);
    bool ultra = (shadowFlags & 1u) != 0u;
    float maxShadowDist = ultra ? 2600.0 : 1800.0;
    if (dist >= maxShadowDist) {
        outShadowHalf[tid.xy] = 0.0;
        return;
    }
    float fog = terrainFogRange(dist, fogColorStart.w, fogEnd, terrainRadius > 0.0);
    if (fog >= 1.0) {
        outShadowHalf[tid.xy] = 0.0;
        return;
    }
    float distFade = saturate((maxShadowDist - dist) / 350.0);
    outShadowHalf[tid.xy] = saturate(computeSunOcclusion(viewPosition, pixel, fullSizeF, dist) * distFade);
}
