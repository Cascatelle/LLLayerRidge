struct GpuNodeRecord {
    int4 originBlockAndLod;
    uint4 boundsAndRanges;
    uint4 channelOffsets;
    uint4 channelCounts;
    uint4 hierarchy;
};

cbuffer CullConstants : register(b0) {
    row_major float4x4 hiZViewProj;
    row_major float4x4 legacyClipViewProj;
    float4 frustumPlanes[6];
    float4 hiZSize;
    float4 lodParams;           // x = subdividePxSq, y = coarsenPxSq, z = maxRadiusBlocks, w = shaderpackEdgeRadius
    uint4 configFlags;          // x = nodeCount, y = enableHiZ, z = hiZReverseZ, w = hiZMipCount
    uint4 limits;               // x = maxIndirectPerChannel, y = maxPageRequests, z = worldEpochLow, w = enableLodSelect
    int4 cameraBlockAndFlags;   // xyz = int3(floor(cameraPos)), w = bit0:legacyError, bits1..2:twoPhaseMode, bit3:useCandidateList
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
    float4 crosshairRay;
};

cbuffer HierarchyStepConstants : register(b1) {
    uint srcQueueIdx;           // 0 = queue0, 1 = queue1, 2 = candidateCount (for CSPrepareDispatch)
    uint dstQueueIdx;           // 0 = queue0, 1 = queue1, >=2 = none
    uint nodeCapacity;
    uint queueCapacity;
};

struct CullStats {
    uint candidateNodes;
    uint frustumCulled;
    uint lodSkipped;
    uint hiZCulled;
    uint drawnNodes;
    uint pageMissCount;
    uint indirectDraws[4];
    uint drawnQuads[4];
    uint selectedNodesByLod[10];
    uint selectedKeyFingerprint[2];
    uint watchedFlags;
    uint watchedChildren;
    uint focusedMissCount;
    uint centerMissCount;
};

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
Texture2D<float> hiZPyramid : register(t1);
StructuredBuffer<uint3> nodeChildRanges : register(t2); // x=start, y=count, z=subtreeActiveCount
StructuredBuffer<uint> childSlots : register(t3);

RWStructuredBuffer<uint> queue0 : register(u0);
RWStructuredBuffer<uint> queue1 : register(u1);
RWStructuredBuffer<uint> candidateSlots : register(u2);
RWByteAddressBuffer counters : register(u3);     // [0]=q0Count, [4]=q1Count, [8]=candidateCount
RWByteAddressBuffer dispatchArgs : register(u4); // [0..11] = {groupsX, 1, 1}
RWStructuredBuffer<CullStats> cullStats : register(u5);

#define WAVE_ADD(field, value) { uint sum = WaveActiveSum(value); if (sum && WaveIsFirstLane()) InterlockedAdd(cullStats[0].field, sum); }

bool insideCullRadius(float2 nearestXZ) {
    float2 d = abs(nearestXZ);
    return lodParams.z <= 0.0 || (squareTerrainRadius != 0u ? max(d.x, d.y) : length(d)) <= lodParams.z;
}

bool aabbInFrustum(float3 bmin, float3 bmax) {
    [loop]
    for (uint i = 0u; i < 6u; ++i) {
        float4 p = frustumPlanes[i];
        float3 positive = float3(
            p.x >= 0.0 ? bmax.x : bmin.x,
            p.y >= 0.0 ? bmax.y : bmin.y,
            p.z >= 0.0 ? bmax.z : bmin.z);
        if (dot(p.xyz, positive) + p.w < 0.0) return false;
    }
    return true;
}

bool hiZOccluded(float3 bmin, float3 bmax) {
    if (configFlags.y == 0u || configFlags.w == 0u) return false;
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
    uint2 last = uint2(ceil(extent)) - 1u;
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

[numthreads(1, 1, 1)]
void CSPrepareDispatch(uint3 tid : SV_DispatchThreadID) {
    uint count = counters.Load(srcQueueIdx * 4u);
    uint groups = (count + 63u) / 64u;
    dispatchArgs.Store3(0u, uint3(groups, 1u, 1u));
    if (dstQueueIdx < 2u) {
        counters.Store(dstQueueIdx * 4u, 0u);
    }
}

[numthreads(64, 1, 1)]
void CSHierarchyStep(uint3 tid : SV_DispatchThreadID) {
    uint inCount = counters.Load(srcQueueIdx * 4u);
    bool activeLane = tid.x < inCount;
    uint slot = 0u;
    bool emitCandidate = false;
    uint childStart = 0u;
    uint childCount = 0u;
    uint prunedFrustum = 0u;
    uint prunedHiZ = 0u;
    uint prunedLod = 0u;

    if (activeLane) {
        slot = (srcQueueIdx == 0u) ? queue0[tid.x] : queue1[tid.x];
        if (slot < nodeCapacity) {
            GpuNodeRecord node = nodes[slot];
            uint flags = node.hierarchy.x;
            uint3 range = nodeChildRanges[slot];
            uint subtreeCount = max(1u, range.z);
            uint lod = uint(node.originBlockAndLod.w);
            float scale = float(1u << lod);
            float3 originRel = float3(node.originBlockAndLod.xyz - cameraBlockAndFlags.xyz) - cameraFracAndFocal.xyz;
            float3 cellMin = originRel;
            float3 cellMax = originRel + 32.0 * scale;

            float2 clampedCellXZ = clamp(float2(0.0, 0.0), cellMin.xz, cellMax.xz);
            bool inRadius = insideCullRadius(clampedCellXZ);
            bool cellInView = inRadius && aabbInFrustum(cellMin, cellMax);
            float prefetchReach = lodParams.z > 0.0 ? min(lodParams.z, 1536.0) : 256.0;
            bool keepOffscreen = inRadius && !cellInView && (dot(clampedCellXZ, clampedCellXZ) <= prefetchReach * prefetchReach);
            bool cellAlive = cellInView || keepOffscreen;
            bool cellHiZCulled = false;
            if (cellInView && hiZOccluded(cellMin, cellMax)) {
                cellAlive = false;
                cellHiZCulled = true;
            }

            if (!cellAlive) {
                if (cellHiZCulled) prunedHiZ = subtreeCount;
                else prunedFrustum = subtreeCount;
            } else {
                emitCandidate = (flags & 1u) != 0u;
                if (range.y > 0u) {
                    // Check if this node strictly covers all descendants without wanting subdivision.
                    uint loPack = node.boundsAndRanges.x;
                    uint hiPack = node.boundsAndRanges.y;
                    float3 minCell = float3(float(loPack & 255u), float((loPack >> 8u) & 255u), float((loPack >> 16u) & 255u));
                    float3 maxCell = float3(float(hiPack & 255u), float((hiPack >> 8u) & 255u), float((hiPack >> 16u) & 255u));
                    float3 bmin = originRel + minCell * scale;
                    float3 bmax = originRel + maxCell * scale;
                    float3 nearest = clamp(0.0, bmin, bmax);
                    float distanceSq = max(1.0, dot(nearest, nearest));
                    float errorNumerator = scale * cameraFracAndFocal.w;
                    float errPxSq = (errorNumerator * errorNumerator) / distanceSq;
                    if (detailParams.x > 0.0 && (cameraBlockAndFlags.w & 1) == 0) {
                        bool shoreline = (flags & (1u << 24u)) != 0u;
                        float reach = detailParams.x * ((shoreline && lod <= 2u) ? 1.25 : 1.0);
                        float detailErr = scale * reach;
                        errPxSq = max(errPxSq, (detailErr * detailErr) / distanceSq);
                    }
                    uint childMask = node.hierarchy.y & 255u;
                    uint readyMask = (node.hierarchy.y >> 8u) & 255u;
                    bool coveredSubtree = childMask != 0u && (readyMask & childMask) == childMask;
                    float effErrPxSq = (coveredSubtree && detailParams.z > 1.0) ? (errPxSq * detailParams.z) : errPxSq;
                    bool conservativeWantsSub = (flags & 16u) != 0u || (effErrPxSq > lodParams.y);
                    uint totalQuads = node.channelCounts.x + node.channelCounts.y + node.channelCounts.z + node.channelCounts.w;
                    uint faceOctants = (node.hierarchy.y >> 24u) & 255u;
                    bool coversAllChildren = (limits.w != 0u) && (flags & 17u) == 1u && (flags & 2u) == 0u &&
                        totalQuads > 0u && faceOctants == 255u && cellInView &&
                        insideCullRadius(clamp(float2(0.0, 0.0), bmin.xz, bmax.xz)) &&
                        aabbInFrustum(bmin, bmax) && !hiZOccluded(bmin, bmax) &&
                        ((cameraBlockAndFlags.w & 1) == 0) &&
                        !conservativeWantsSub && (waitForFineCoverage == 0u);
                    if (!coversAllChildren) {
                        childStart = range.x;
                        childCount = range.y;
                    } else if (subtreeCount > 1u) {
                        prunedLod = subtreeCount - 1u;
                    }
                }
            }
        }
    }

    WAVE_ADD(candidateNodes, prunedFrustum + prunedHiZ + prunedLod);
    WAVE_ADD(frustumCulled, prunedFrustum);
    WAVE_ADD(hiZCulled, prunedHiZ);
    WAVE_ADD(lodSkipped, prunedLod);

    // Wave-aggregated append to candidateSlots[]
    uint candTotal = WaveActiveCountBits(emitCandidate);
    uint candBase = 0u;
    if (candTotal && WaveIsFirstLane()) counters.InterlockedAdd(8u, candTotal, candBase);
    uint candIdx = WaveReadLaneFirst(candBase) + WavePrefixCountBits(emitCandidate);
    if (emitCandidate && candIdx < queueCapacity) {
        candidateSlots[candIdx] = slot;
    }

    // Wave-aggregated push of resident children into next-level queue
    if (dstQueueIdx < 2u) {
        uint pushTotal = WaveActiveSum(childCount);
        uint pushBase = 0u;
        if (pushTotal && WaveIsFirstLane()) counters.InterlockedAdd(dstQueueIdx * 4u, pushTotal, pushBase);
        uint dstIdx = WaveReadLaneFirst(pushBase) + WavePrefixSum(childCount);
        [loop] for (uint i = 0u; i < childCount; ++i) {
            uint outPos = dstIdx + i;
            if (outPos < queueCapacity) {
                uint cSlot = childSlots[childStart + i];
                if (dstQueueIdx == 0u) queue0[outPos] = cSlot;
                else queue1[outPos] = cSlot;
            }
        }
    }
}
