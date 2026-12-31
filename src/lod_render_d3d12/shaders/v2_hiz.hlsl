cbuffer HiZConstants : register(b0) {
    uint2 srcSize;
    uint2 baseSize;
    uint reverseZ;
    uint flipY;
    uint mipCount;
    float maxHistoryDepth;
    uint firstTailMip;
};

Texture2D<float> srcDepth : register(t0);
Texture2D<float2> srcHalfMinMax : register(t1);
RWTexture2D<float> pyramid[14] : register(u0);
RWTexture2D<float2> dstHalfMinMax : register(u14);
groupshared float tile[256];

float farthest(float a, float b) { return reverseZ ? min(a,b) : max(a,b); }

float sourceRaw(uint2 p) {
    p = min(p, srcSize - 1u);
    if (flipY) p.y = srcSize.y - 1u - p.y;
    return srcDepth.Load(int3(p, 0));
}

void reduceTileMips(uint2 xy, uint2 localXy, uint lane, float value) {
    if (all(xy < baseSize)) pyramid[0][xy] = value;
    tile[lane] = value;
    [unroll] for (uint m = 1u; m <= 4u; ++m) {
        GroupMemoryBarrierWithGroupSync();
        uint step = 1u << (m - 1u);
        if (all((localXy & (2u * step - 1u)) == 0u)) {
            value = farthest(farthest(tile[lane], tile[lane + step]),
                             farthest(tile[lane + 16u*step], tile[lane + 17u*step]));
            tile[lane] = value;
            uint2 dest = xy >> m;
            if (m < mipCount && all(dest < max(1u, baseSize >> m))) pyramid[m][dest] = value;
        }
    }
}

// Overlap the last complete pair with the odd edge. Padded texels clamp
// to the same edge, so no source texel is lost even at very small sizes.
uint2 sourceFootprint(uint2 p) {
    return uint2(2u, 2u) + ((srcSize & 1u) & uint2(p + 3u == srcSize));
}

float2 includeDepth(float2 mm, float depth) {
    return float2(min(mm.x, depth), max(mm.y, depth));
}

float2 sourceMinMax(uint2 p) {
    float d00 = sourceRaw(p);
    float d10 = sourceRaw(p + uint2(1, 0));
    float d01 = sourceRaw(p + uint2(0, 1));
    float d11 = sourceRaw(p + 1u);
    float2 mm = float2(min(min(d00, d10), min(d01, d11)), max(max(d00, d10), max(d01, d11)));
    uint2 footprint = sourceFootprint(p);
    if (footprint.x == 3u) {
        mm = includeDepth(mm, sourceRaw(p + uint2(2, 0)));
        mm = includeDepth(mm, sourceRaw(p + uint2(2, 1)));
    }
    if (footprint.y == 3u) {
        mm = includeDepth(mm, sourceRaw(p + uint2(0, 2)));
        mm = includeDepth(mm, sourceRaw(p + uint2(1, 2)));
        if (footprint.x == 3u) mm = includeDepth(mm, sourceRaw(p + 2u));
    }
    return mm;
}

[numthreads(16,16,1)]
void CSHiZTiles(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 xy = group.xy * 16u + local.xy;
    float2 mm = sourceMinMax(xy * 2u);
    float value = reverseZ ? (mm.y > maxHistoryDepth ? 0.0 : mm.x) : mm.y;
    reduceTileMips(xy, local.xy, lane, value);
}

[numthreads(16,16,1)]
void CSHiZCaptureHalf(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 xy = group.xy * 16u + local.xy;
    float2 mm = sourceMinMax(xy * 2u);
    if (all(xy < baseSize)) dstHalfMinMax[xy] = mm;
    reduceTileMips(xy, local.xy, lane, mm.x);
}

[numthreads(16,16,1)]
void CSHiZCaptureHalfOnly(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID) {
    uint2 xy = group.xy * 16u + local.xy;
    if (all(xy < baseSize)) dstHalfMinMax[xy] = sourceMinMax(xy * 2u);
}

// Re-filters half-res opaque history (min, max) with motion maxHistoryDepth (bit-exact to full-res clamp).
[numthreads(16,16,1)]
void CSHiZFilterHalf(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 xy = group.xy * 16u + local.xy;
    float2 mm = srcHalfMinMax.Load(int3(min(xy, baseSize - 1u), 0));
    float value = mm.y > maxHistoryDepth ? 0.0 : mm.x;
    reduceTileMips(xy, local.xy, lane, value);
}

// Dispatch 5..8 from mip 4, then 9..N from mip 8 after a UAV barrier.
// The last texel on each axis absorbs any odd tail of the input mip.
[numthreads(64,1,1)]
void CSHiZTail(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint index = group.x + 1024u * group.y;
    uint lastMip = firstTailMip == 5u ? min(mipCount, 9u) : mipCount;
    uint mip = firstTailMip;
    uint2 dims;
    for (; mip < lastMip; ++mip) {
        dims = max(1u, baseSize >> mip);
        uint count = dims.x * dims.y;
        if (index < count) break;
        index -= count;
    }
    if (mip == lastMip) return;
    uint2 dst = uint2(index % dims.x, index / dims.x);
    uint srcMip = firstTailMip - 1u;
    uint2 srcDims = max(1u, baseSize >> srcMip);
    uint stride = 1u << (mip - srcMip);
    uint2 begin = dst * stride;
    uint2 end = min(begin + stride, srcDims);
    if (dst.x + 1u == dims.x) end.x = srcDims.x;
    if (dst.y + 1u == dims.y) end.y = srcDims.y;
    uint2 extent = end - begin;
    float value = reverseZ ? 1.0 : 0.0;
    for (uint i = lane; i < extent.x * extent.y; i += 64u)
        value = farthest(value, pyramid[srcMip][begin + uint2(i % extent.x, i / extent.x)]);
    tile[lane] = value;
    [unroll] for (uint offset = 32u; offset; offset >>= 1u) {
        GroupMemoryBarrierWithGroupSync();
        if (lane < offset) tile[lane] = farthest(tile[lane], tile[lane + offset]);
    }
    if (lane == 0) pyramid[mip][dst] = tile[0];
}
