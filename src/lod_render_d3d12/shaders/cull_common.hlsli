#ifndef HORIZON_CULL_COMMON
#define HORIZON_CULL_COMMON

cbuffer CullConstants : register(b0) {
    row_major float4x4 hiZViewProj;
    row_major float4x4 legacyClipViewProj;
    float4 frustumPlanes[6];
    float4 hiZSize;             // xy = hiZ base WH, zw = motion UV margin
    float4 lodParams;           // x = subdividePxSq, y = coarsenPxSq, z = maxRadiusBlocks, w = shaderpackEdgeRadius
    uint4 configFlags;          // x = nodeCount, y = enableHiZ, z = hiZReverseZ, w = hiZMipCount
    uint4 limits;               // x = maxIndirectPerChannel, y = maxPageRequests, z = worldEpochLow, w = enableLodSelect
    int4 cameraBlockAndFlags;   // xyz = int3(floor(cameraPos)), w = bit0:legacyError
    float4 cameraFracAndFocal;  // xyz = float3(cameraPos - cameraBlock), w = focalLengthPx
    float4 detailParams;        // x = blockDetailDistance, y = innerNativeRelaxRadius, zw = reserved
    uint requestWindowStart;
    uint requestWindowSize;
    uint waitForFineCoverage;
    uint squareTerrainRadius;
    uint traceSelectedKeys;
    uint focusedRequestLimit;
    uint centerRequestLimit;
    uint _pad;
    float4 crosshairRay;        // xyz = unit camera forward, w = cos(centerConeHalfAngle)
    float nativeTerrainDistance;
};

Texture2D<float> hiZPyramid : register(t1);

bool hiZOccluded(float3 bmin, float3 bmax) {
    if (configFlags.y == 0u || configFlags.w == 0u) return false;
    // Keep LOD coverage available on both sides of the native chunk boundary.
    if (nativeTerrainDistance > 0.0) {
        const float edgeMargin = 32.0;
        float2 nearest = clamp(0.0, bmin.xz, bmax.xz);
        float2 farthest = max(abs(bmin.xz), abs(bmax.xz));
        float inner = max(0.0, nativeTerrainDistance - edgeMargin);
        float outer = nativeTerrainDistance + edgeMargin;
        if (dot(nearest, nearest) <= outer * outer && dot(farthest, farthest) >= inner * inner) return false;
    }
    float2 minUv = float2(1.0, 1.0);
    float2 maxUv = float2(0.0, 0.0);
    float nearestZ = configFlags.z != 0u ? 0.0 : 1.0;

    [loop]
    for (uint i = 0u; i < 8u; ++i) {
        float3 corner = float3(
            (i & 1u) ? bmax.x : bmin.x,
            (i & 2u) ? bmax.y : bmin.y,
            (i & 4u) ? bmax.z : bmin.z);
        float4 clip = mul(float4(corner, 1.0), hiZViewProj);
        if (clip.w <= 0.05) return false;
        float invW = rcp(clip.w);
        float3 ndc = clip.xyz * invW;
        if (configFlags.z != 0u) {
            if (ndc.z >= 1.0) return false;
            nearestZ = max(nearestZ, saturate(ndc.z));
        } else {
            if (ndc.z <= 0.0) return false;
            nearestZ = min(nearestZ, saturate(ndc.z));
        }
        float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        minUv = min(minUv, uv);
        maxUv = max(maxUv, uv);
    }

    if (hiZSize.z > 0) {
        minUv -= hiZSize.zw;
        maxUv += hiZSize.zw;
        if (any(minUv < 0) || any(maxUv > 1)) return false;
    }
    minUv = saturate(minUv);
    maxUv = saturate(maxUv);
    if (maxUv.x <= minUv.x || maxUv.y <= minUv.y) return false;

    float2 baseExtent = 0.5 * hiZSize.xy;
    float2 sizePx = (maxUv - minUv) * baseExtent;
    float maxExtent = max(sizePx.x, sizePx.y);
    uint mip = min(configFlags.w - 1u, uint(ceil(log2(max(1.0, maxExtent)))));
    float2 extent = baseExtent / float(1u << mip);
    uint mipWidth, mipHeight, mipLevels;
    hiZPyramid.GetDimensions(mip, mipWidth, mipHeight, mipLevels);
    uint2 last = uint2(mipWidth, mipHeight) - 1u;
    uint2 p0 = min(uint2(minUv * extent), last);
    uint2 p1 = min(uint2(maxUv * extent), last);

    float d00 = hiZPyramid.Load(int3(p0.x, p0.y, mip));
    float d10 = hiZPyramid.Load(int3(p1.x, p0.y, mip));
    float d01 = hiZPyramid.Load(int3(p0.x, p1.y, mip));
    float d11 = hiZPyramid.Load(int3(p1.x, p1.y, mip));

    if (configFlags.z != 0u) {
        float farthest = min(min(d00, d10), min(d01, d11));
        return nearestZ < farthest - 1e-5;
    }
    float farthest = max(max(d00, d10), max(d01, d11));
    return nearestZ > farthest + 1e-5;
}

#endif
