cbuffer HiZConstants : register(b0) {
    uint2 srcSize;
    uint2 dstSize;
    uint reverseZ;
    uint flipY;
    uint2 padding;
};

Texture2D<float> srcDepth : register(t0);
RWTexture2D<float> dstDepth : register(u0);

float combineDepth(float a, float b) {
    // Keep the farthest depth conservatively: Standard-Z -> max, Reverse-Z -> min.
    return reverseZ != 0u ? min(a, b) : max(a, b);
}

[numthreads(8, 8, 1)]
void CSHiZCopy(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= dstSize.x || tid.y >= dstSize.y) return;
    uint2 samplePos = min(tid.xy, srcSize - 1u);
    if (flipY != 0u) {
        samplePos.y = (srcSize.y - 1u) - samplePos.y;
    }
    dstDepth[tid.xy] = srcDepth.Load(int3(samplePos, 0));
}

[numthreads(8, 8, 1)]
void CSHiZReduce(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= dstSize.x || tid.y >= dstSize.y) return;
    uint2 base = tid.xy * 2u;
    uint2 p00 = min(base, srcSize - 1u);
    uint2 p10 = min(base + uint2(1u, 0u), srcSize - 1u);
    uint2 p01 = min(base + uint2(0u, 1u), srcSize - 1u);
    uint2 p11 = min(base + uint2(1u, 1u), srcSize - 1u);
    float d = combineDepth(
        combineDepth(srcDepth.Load(int3(p00, 0)), srcDepth.Load(int3(p10, 0))),
        combineDepth(srcDepth.Load(int3(p01, 0)), srcDepth.Load(int3(p11, 0))));
    // Conservative 3rd texel tap when source dimension is odd so no pixel is dropped.
    bool extraX = ((srcSize.x & 1u) != 0u) && (tid.x + 1u == dstSize.x) && (base.x + 2u < srcSize.x);
    bool extraY = ((srcSize.y & 1u) != 0u) && (tid.y + 1u == dstSize.y) && (base.y + 2u < srcSize.y);
    if (extraX) {
        uint2 p20 = uint2(base.x + 2u, p00.y);
        uint2 p21 = uint2(base.x + 2u, p01.y);
        d = combineDepth(d, combineDepth(srcDepth.Load(int3(p20, 0)), srcDepth.Load(int3(p21, 0))));
    }
    if (extraY) {
        uint2 p02 = uint2(p00.x, base.y + 2u);
        uint2 p12 = uint2(p10.x, base.y + 2u);
        d = combineDepth(d, combineDepth(srcDepth.Load(int3(p02, 0)), srcDepth.Load(int3(p12, 0))));
    }
    if (extraX && extraY) {
        d = combineDepth(d, srcDepth.Load(int3(base.x + 2u, base.y + 2u, 0)));
    }
    dstDepth[tid.xy] = d;
}
