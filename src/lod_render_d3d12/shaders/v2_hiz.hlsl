cbuffer HiZConstants : register(b0) {
    uint2 srcSize;
    uint2 baseSize;
    uint reverseZ;
    uint flipY;
    uint mipCount;
    float maxHistoryDepth;
};

Texture2D<float> srcDepth : register(t0);
Texture2D<float2> srcHalfMinMax : register(t1);
RWTexture2D<float> pyramid[14] : register(u0);
RWTexture2D<float2> dstHalfMinMax : register(u14);
groupshared float tile[256];

float farthest(float a, float b) { return reverseZ ? min(a,b) : max(a,b); }

float source(uint2 p) {
    p = min(p, srcSize - 1u);
    if (flipY) p.y = srcSize.y - 1u - p.y;
    float d = srcDepth.Load(int3(p, 0));
    return d > maxHistoryDepth ? 0.0 : d;
}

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

// A group owns a 32x32 source footprint and all five of its first reductions.
[numthreads(16,16,1)]
void CSHiZTiles(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 xy = group.xy * 16u + local.xy;
    uint2 p = xy * 2u;
    float value = farthest(farthest(source(p), source(p + uint2(1,0))),
                           farthest(source(p + uint2(0,1)), source(p + 1u)));
    reduceTileMips(xy, local.xy, lane, value);
}

// Captures opaque Reverse-Z depth directly into half-res (min, max) history AND builds mips 0..4
// in a single pass, eliminating the full-resolution D32 opaqueHistory CopyResource.
[numthreads(16,16,1)]
void CSHiZCaptureHalf(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 xy = group.xy * 16u + local.xy;
    uint2 p = xy * 2u;
    float d00 = sourceRaw(p);
    float d10 = sourceRaw(p + uint2(1,0));
    float d01 = sourceRaw(p + uint2(0,1));
    float d11 = sourceRaw(p + 1u);
    float minD = min(min(d00, d10), min(d01, d11));
    float maxD = max(max(d00, d10), max(d01, d11));
    if (all(xy < baseSize)) dstHalfMinMax[xy] = float2(minD, maxD);
    reduceTileMips(xy, local.xy, lane, minD);
}

// Moving-camera capture: writes only half-res (min, max) opaque history without building the
// 12-level Hi-Z pyramid that the next moving frame would immediately discard and rebuild.
[numthreads(16,16,1)]
void CSHiZCaptureHalfOnly(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID) {
    uint2 xy = group.xy * 16u + local.xy;
    if (any(xy >= baseSize)) return;
    uint2 p = xy * 2u;
    float d00 = sourceRaw(p);
    float d10 = sourceRaw(p + uint2(1,0));
    float d01 = sourceRaw(p + uint2(0,1));
    float d11 = sourceRaw(p + 1u);
    float minD = min(min(d00, d10), min(d01, d11));
    float maxD = max(max(d00, d10), max(d01, d11));
    dstHalfMinMax[xy] = float2(minD, maxD);
}

// Re-filters half-res opaque history (min, max) with motion maxHistoryDepth (bit-exact to full-res clamp).
[numthreads(16,16,1)]
void CSHiZFilterHalf(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 xy = group.xy * 16u + local.xy;
    float2 mm = srcHalfMinMax.Load(int3(min(xy, baseSize - 1u), 0));
    float value = mm.y > maxHistoryDepth ? 0.0 : mm.x;
    reduceTileMips(xy, local.xy, lane, value);
}

// Each remaining texel independently reduces its footprint in mip 4. No inter-group
// synchronization or reads from mips being produced in this dispatch.
[numthreads(64,1,1)]
void CSHiZTail(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint index = group.x + 1024u * group.y;
    uint mip = 5u;
    for (; mip < mipCount; ++mip) {
        uint2 dims = max(1u, baseSize >> mip);
        uint count = dims.x * dims.y;
        if (index < count) break;
        index -= count;
    }
    if (mip == mipCount) return;
    uint width = max(1u, baseSize.x >> mip);
    uint2 dst = uint2(index % width, index / width);
    uint size = 1u << (mip - 4u);
    uint2 extent = min(size, max(1u, baseSize >> 4u));
    float value = reverseZ ? 1.0 : 0.0;
    for (uint i = lane; i < extent.x * extent.y; i += 64u)
        value = farthest(value, pyramid[4][dst * size + uint2(i % extent.x, i / extent.x)]);
    tile[lane] = value;
    [unroll] for (uint stride = 32u; stride; stride >>= 1u) {
        GroupMemoryBarrierWithGroupSync();
        if (lane < stride) tile[lane] = farthest(tile[lane], tile[lane + stride]);
    }
    if (lane == 0) pyramid[mip][dst] = tile[0];
}
