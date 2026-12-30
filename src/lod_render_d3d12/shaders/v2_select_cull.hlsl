#include "mesh_dispatch.hlsli"

struct GpuNodeRecord {
    int4 originBlockAndLod;   // xyz = world origin in blocks, w = lod (0..9)
    uint4 boundsAndRanges;    // x = minX|(minY<<8)|(minZ<<16), y = maxX|(maxY<<8)|(maxZ<<16),
                              // z = rangeOffset (0xFFFFFFFF if none), w = stylePaletteBytes
    uint4 channelOffsets;     // quad index offset in Mega-Buffer per channel (0..3)
    uint4 channelCounts;      // quad count per channel (0..3)
    uint4 hierarchy;          // x = static flags (bit0=active, bit1=knownEmpty, bit2=parentActive,
                              //     bit4=noFallback, bit5=watched, bit6=clustered,
                              //     bit7=hasUnobservedBoundary, bits8..15=watchedDirectOctant,
                              //     bits16..23=watchedDeeperOctant, bit24=shoreline, bit25=faceBucketed),
                              // y = childMask | (childrenReadyMask << 8) | (octantMaskInResidentParent << 16) | (faceOctants << 24),
                              // z = parentSlot (0xFFFFFFFF if root),
                              // w = diagnostic node key hash
};

struct DrawIndexedArgs {
    uint indexCountPerInstance;
    uint instanceCount;
    uint startIndexLocation;
    int baseVertexLocation;
    uint startInstanceLocation;
};

struct PageMissRequest {
    uint nodeSlot;
    uint missingChildMask;
    uint priorityBits;
    uint worldEpochLow;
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

bool insideCullRadius(float2 nearestXZ) {
    float2 d = abs(nearestXZ);
    return lodParams.z <= 0.0 || (squareTerrainRadius != 0u ? max(d.x, d.y) : length(d)) <= lodParams.z;
}

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
Texture2D<float> hiZPyramid : register(t1);
StructuredBuffer<uint4> rangeStarts : register(t2);
StructuredBuffer<uint> prevHysteresis : register(t3);
StructuredBuffer<uint> candidateSlots : register(t4);
ByteAddressBuffer candidateCount : register(t5);

RWStructuredBuffer<DrawIndexedArgs> argsOpaque : register(u0);
RWStructuredBuffer<DrawIndexedArgs> argsCutout : register(u1);
RWStructuredBuffer<DrawIndexedArgs> argsWater : register(u2);
RWStructuredBuffer<DrawIndexedArgs> argsTranslucent : register(u3);
RWByteAddressBuffer drawCounts : register(u4);          // 前 8 个 uint 为计数，其后是 8 组 {X,Y,Z,有效区间数}。
RWStructuredBuffer<PageMissRequest> pageRequests : register(u5);
RWStructuredBuffer<CullStats> cullStats : register(u6);
RWStructuredBuffer<uint> nextHysteresis : register(u7);
RWStructuredBuffer<uint3> drawMeta : register(u8);      // slot、首个四边形、四边形数量；不透明 5 桶，其余各 1 桶。

void computeBoundsAndError(GpuNodeRecord node, out float3 bmin, out float3 bmax, out float scale, out float errPxSq) {
    uint lod = uint(node.originBlockAndLod.w);
    scale = float(1u << lod);
    float3 originRel = float3(node.originBlockAndLod.xyz - cameraBlockAndFlags.xyz) - cameraFracAndFocal.xyz;
    uint loPack = node.boundsAndRanges.x;
    uint hiPack = node.boundsAndRanges.y;
    float3 minCell = float3(float(loPack & 255u), float((loPack >> 8u) & 255u), float((loPack >> 16u) & 255u));
    float3 maxCell = float3(float(hiPack & 255u), float((hiPack >> 8u) & 255u), float((hiPack >> 16u) & 255u));
    bmin = originRel + minCell * scale;
    bmax = originRel + maxCell * scale;

    float3 nearest = clamp(0.0, bmin, bmax);
    float distanceSq = dot(nearest, nearest);
    float errorNumerator = scale * cameraFracAndFocal.w;
    errPxSq = (errorNumerator * errorNumerator) / max(1.0, distanceSq);
    if ((cameraBlockAndFlags.w & 1) != 0) {
        float closestW = legacyClipViewProj[3][3]
            + legacyClipViewProj[0][3] * (legacyClipViewProj[0][3] >= 0.0 ? bmin.x : bmax.x)
            + legacyClipViewProj[1][3] * (legacyClipViewProj[1][3] >= 0.0 ? bmin.y : bmax.y)
            + legacyClipViewProj[2][3] * (legacyClipViewProj[2][3] >= 0.0 ? bmin.z : bmax.z);
        float pixels = errorNumerator / max(1.0, closestW);
        errPxSq = pixels * pixels;
    } else if (detailParams.x > 0.0) {
        bool shoreline = (node.hierarchy.x & (1u << 24u)) != 0u;
        float reach = detailParams.x * ((shoreline && lod <= 2u) ? 1.25 : 1.0);
        float detailErr = scale * reach;
        errPxSq = max(errPxSq, (detailErr * detailErr) / max(1.0, distanceSq));
    }
    if (detailParams.y > 0.0 && lod <= 1u) {
        float2 farXZ = max(abs(bmin.xz), abs(bmax.xz));
        if (dot(farXZ, farXZ) < detailParams.y * detailParams.y) {
            errPxSq *= 0.25;
        }
    }
}

bool aabbInFrustum(float3 bmin, float3 bmax) {
    [loop]
    for (uint i = 0u; i < 6u; ++i) {
        float4 p = frustumPlanes[i];
        float3 positive = float3(
            p.x >= 0.0 ? bmax.x : bmin.x,
            p.y >= 0.0 ? bmax.y : bmin.y,
            p.z >= 0.0 ? bmax.z : bmin.z);
        if (dot(p.xyz, positive) + p.w < 0.0) {
            return false;
        }
    }
    return true;
}

bool wantsSubdivide(GpuNodeRecord node, uint slot, float errPxSq, out bool outNextSubdivided) {
    uint lod = uint(node.originBlockAndLod.w);
    uint childMask = node.hierarchy.y & 255u;
    if (lod == 0u || childMask == 0u) {
        outNextSubdivided = false;
        return false;
    }
    uint readyMask = (node.hierarchy.y >> 8u) & 255u;
    bool coveredSubtree = (readyMask & childMask) == childMask;
    bool noFallback = (node.hierarchy.x & 16u) != 0u;
    bool wasSubdivided = (prevHysteresis[slot] & 1u) != 0u;
    float threshold = wasSubdivided ? lodParams.y : lodParams.x;
    bool wanted = noFallback || (errPxSq > threshold);
    // Voxy-style post-spyglass retention: keep rendering already-resident fine subtrees without popping
    // back to coarse LODs when lowering the spyglass, while never requesting new missing pages.
    if (!wanted && coveredSubtree && detailParams.z > 1.0) {
        wanted = (errPxSq * detailParams.z) > lodParams.y;
    }
    outNextSubdivided = (limits.w != 0u) && wanted && coveredSubtree;
    return wanted;
}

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

#define WAVE_ADD(field, value) { uint sum = WaveActiveSum(value); if (sum && WaveIsFirstLane()) InterlockedAdd(cullStats[0].field, sum); }

uint opaqueRange(float3 bmin, float3 bmax) {
    float2 farthest = max(abs(bmin.xz), abs(bmax.xz));
    if (lodParams.w > 0 && dot(farthest, farthest) >= lodParams.w * lodParams.w) return 1u;
    float3 nearest = clamp(0.0, bmin, bmax);
    float d2 = dot(nearest, nearest);
    return d2 < 128.0*128.0 ? 0u : d2 < 384.0*384.0 ? 2u : d2 < 1024.0*1024.0 ? 3u : 4u;
}

uint reserveDraws(uint counter, uint localCount) {
    uint total = WaveActiveSum(localCount);
    uint base = 0u;
    if (total && WaveIsFirstLane()) drawCounts.InterlockedAdd(counter * 4u, total, base);
    return WaveReadLaneFirst(base) + WavePrefixSum(localCount);
}

static const uint kSkip = 0u, kFrustum = 1u, kLod = 2u, kHiZ = 3u, kMeshless = 4u, kDraw = 5u;

uint selectNode(uint slot, GpuNodeRecord node, bool skipHiZ, out float3 bmin, out float3 bmax, out float errPxSq,
                out uint yieldedOctants, out uint missing, out bool outNextSub) {
    bmin = 0.0;
    bmax = 0.0;
    errPxSq = 0.0;
    yieldedOctants = 0u;
    missing = 0u;
    outNextSub = false;
    uint flags = node.hierarchy.x;
    if ((flags & 1u) == 0u) {
        nextHysteresis[slot] = 0u;
        return kSkip;
    }
    const bool watched = (flags & 32u) != 0u;
    const uint watchedOctant = (flags >> 8u) & 255u;
    if (watchedOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedOctant);
    if (watched) InterlockedOr(cullStats[0].watchedFlags, 1u | ((node.hierarchy.y & 65535u) << 8u));
    if ((flags & 2u) != 0u) {
        nextHysteresis[slot] = 0u;
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 1u << 2u);
        return kSkip;
    }

    float scale = 1.0;
    computeBoundsAndError(node, bmin, bmax, scale, errPxSq);
    bool nextSub = false;
    const bool selfWantsSub = wantsSubdivide(node, slot, errPxSq, nextSub);
    outNextSub = nextSub;
    nextHysteresis[slot] = nextSub ? 1u : 0u;

    float2 clampedXZ = clamp(float2(0.0, 0.0), bmin.xz, bmax.xz);
    if (!insideCullRadius(clampedXZ)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 2u << 2u);
        return kFrustum;
    }

    const bool inView = aabbInFrustum(bmin, bmax);
    const float prefetchReach = lodParams.z > 0.0
        ? min(lodParams.z, min(1536.0, 192.0 * scale)) : 256.0;
    if (!inView && ((node.hierarchy.y & 255u) == 0u || dot(clampedXZ, clampedXZ) > prefetchReach * prefetchReach)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 7u << 2u);
        return kFrustum;
    }

    uint childMask = node.hierarchy.y & 255u;
    // Fast early-out for Hi-Z occluded leaves (LOD 0 has childMask == 0): skip the 9-hop ancestor walk.
    if (!skipHiZ && inView && childMask == 0u && hiZOccluded(bmin, bmax)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 8u << 2u);
        return kHiZ;
    }

    if (limits.w != 0u) {
        uint readyMask = (node.hierarchy.y >> 8u) & 255u;
        // Fast early-out for fully subdivided interior nodes: skip the 9-hop ancestor VRAM walk.
        if (childMask != 0u && selfWantsSub && (readyMask & childMask) == childMask) {
            if (watched) InterlockedOr(cullStats[0].watchedFlags, 4u << 2u);
            return kLod;
        }
        bool coveredByAncestor = false;
        uint ancSlot = node.hierarchy.z;
        uint ownOctant = (node.hierarchy.y >> 16u) & 255u;
        [loop] for (uint hop = 0u; hop < 9u && ancSlot != 0xFFFFFFFFu && ancSlot < configFlags.x; ++hop) {
            GpuNodeRecord anc = nodes[ancSlot];
            if ((((anc.hierarchy.y >> 24u) & ownOctant) != 0u) && (anc.hierarchy.x & 17u) == 1u) {
                float3 ancMin, ancMax;
                float ancScale, aErr;
                computeBoundsAndError(anc, ancMin, ancMax, ancScale, aErr);
                if (insideCullRadius(clamp(float2(0.0, 0.0), ancMin.xz, ancMax.xz)) &&
                    aabbInFrustum(ancMin, ancMax)) {
                    uint aChildMask = anc.hierarchy.y & 255u;
                    uint aReadyMask = (anc.hierarchy.y >> 8u) & 255u;
                    bool dummyNext = false;
                    const bool aWants = wantsSubdivide(anc, ancSlot, aErr, dummyNext);
                    const bool retainsCoarse = aChildMask == 0u || !aWants;
                    const bool needsFallback = waitForFineCoverage == 0u &&
                        (aReadyMask & aChildMask) != aChildMask &&
                        ((anc.hierarchy.x & 64u) == 0u || (aReadyMask & ownOctant) == 0u);
                    [branch]
                    if (retainsCoarse || (needsFallback && !coveredByAncestor)) {
                        if (!hiZOccluded(ancMin, ancMax)) {
                            if (retainsCoarse) {
                                if (watched) InterlockedOr(cullStats[0].watchedFlags, 3u << 2u);
                                return kLod;
                            }
                            coveredByAncestor = true;
                        }
                    }
                }
            }
            ownOctant = (anc.hierarchy.y >> 16u) & 255u;
            ancSlot = anc.hierarchy.z;
        }

        if (childMask != 0u && selfWantsSub) {
            yieldedOctants = (flags & 64u) != 0u ? (readyMask & childMask) : 0u;
            const uint windowOffset = slot >= requestWindowStart ? slot - requestWindowStart
                : configFlags.x - requestWindowStart + slot;
            const bool mayRequest = !coveredByAncestor || (flags & 16u) == 0u;
            if (mayRequest) {
                bool isCenter = false;
                if (centerRequestLimit != 0u && inView) {
                    float3 mid = 0.5 * (bmin + bmax);
                    float len = max(1e-3, length(mid));
                    float cosAng = dot(mid, crosshairRay.xyz) / len;
                    float sinRad = min(1.0, 0.8660254 * length(bmax - bmin) / len);
                    isCenter = (cosAng + sinRad) >= crosshairRay.w;
                }
                if (isCenter) {
                    missing = (childMask & (~readyMask)) | 1024u;
                } else if (windowOffset < requestWindowSize) {
                    missing = (childMask & (~readyMask)) | (inView ? 0u : 256u);
                } else if (focusedRequestLimit > centerRequestLimit && inView) {
                    missing = (childMask & (~readyMask)) | 512u;
                }
            }
            if (waitForFineCoverage != 0u) {
                if (watched) InterlockedOr(cullStats[0].watchedFlags, 5u << 2u);
                return kLod;
            }
        }
        if (coveredByAncestor) {
            if (watched) InterlockedOr(cullStats[0].watchedFlags, 6u << 2u);
            return kLod;
        }
    }

    if (!inView) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 7u << 2u);
        return kFrustum;
    }

    if (!skipHiZ && childMask != 0u && hiZOccluded(bmin, bmax)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 8u << 2u);
        return kHiZ;
    }

    uint totalQuads = node.channelCounts.x + node.channelCounts.y + node.channelCounts.z + node.channelCounts.w;
    if (totalQuads == 0u) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 9u << 2u);
        return kMeshless;
    }
    if (watched) InterlockedOr(cullStats[0].watchedFlags, 2u);
    if (watchedOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedOctant << 8u);
    const uint watchedDeeperOctant = (flags >> 16u) & 255u;
    if (watchedDeeperOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedDeeperOctant << 16u);

    return kDraw;
}

// 只在选择阶段写完计数后执行。每桶仅一条不带根参数的间接命令，
// 不再让驱动根据所有驻留页的最坏情况预留数十万条命令。
[numthreads(kDrawBins, 1, 1)]
void CSMeshDispatch(uint bin : SV_GroupIndex) {
    uint spans = min(drawCounts.Load(bin * 4u), limits.x);
    uint asGroups = (spans + kSpansPerAsGroup - 1u) / kSpansPerAsGroup;
    drawCounts.Store4(meshDispatchOffset(bin), uint4(meshGrid(asGroups), spans));
}

void writeDraw(uint ch, uint slot, uint start, uint count, uint index, uint range) {
    uint metaBase = (ch == 0u ? range : (ch + 4u)) * limits.x;
    drawMeta[metaBase + index] = uint3(slot, start, count);
    if ((cameraBlockAndFlags.w & 16) != 0) return;
    DrawIndexedArgs cmd = {count * 6u, 1u, 0u, 0, index};
    if (ch == 0u) argsOpaque[index + range * limits.x] = cmd;
    else if (ch == 1u) argsCutout[index] = cmd;
    else if (ch == 2u) argsWater[index] = cmd;
    else argsTranslucent[index] = cmd;
}

void countSelection(uint slot, float errPxSq, uint result, uint missing) {
    WAVE_ADD(candidateNodes, uint(result != kSkip));
    WAVE_ADD(frustumCulled, uint(result == kFrustum));
    WAVE_ADD(lodSkipped, uint(result == kLod));
    WAVE_ADD(hiZCulled, uint(result == kHiZ));
    const bool center = (missing & 1024u) != 0u;
    const bool focused = (missing & 512u) != 0u;
    const bool regular = missing != 0u && !center && !focused;
    const uint regularLimit = limits.y - focusedRequestLimit;
    uint requests = WaveActiveCountBits(regular);
    if (requests) {
        uint base = 0u;
        if (WaveIsFirstLane()) InterlockedAdd(cullStats[0].pageMissCount, requests, base);
        uint index = WaveReadLaneFirst(base) + WavePrefixCountBits(regular);
        if (regular && index < regularLimit) {
            PageMissRequest req = { slot, missing, asuint(errPxSq), limits.z };
            pageRequests[index] = req;
        }
    }
    if (centerRequestLimit != 0u) {
        requests = WaveActiveCountBits(center);
        if (requests) {
            uint base = 0u;
            if (WaveIsFirstLane()) InterlockedAdd(cullStats[0].centerMissCount, requests, base);
            uint index = WaveReadLaneFirst(base) + WavePrefixCountBits(center);
            if (center && index < centerRequestLimit) {
                PageMissRequest req = { slot, missing & 255u, asuint(errPxSq * 16.0), limits.z };
                pageRequests[regularLimit + index] = req;
            }
        }
    }
    const uint peripheralLimit = focusedRequestLimit - centerRequestLimit;
    if (peripheralLimit != 0u) {
        requests = WaveActiveCountBits(focused);
        if (requests) {
            uint base = 0u;
            if (WaveIsFirstLane()) InterlockedAdd(cullStats[0].focusedMissCount, requests, base);
            uint index = WaveReadLaneFirst(base) + WavePrefixCountBits(focused);
            if (focused && index < peripheralLimit) {
                PageMissRequest req = { slot, missing & 255u, asuint(errPxSq), limits.z };
                pageRequests[regularLimit + centerRequestLimit + index] = req;
            }
        }
    }
}

void countDrawn(GpuNodeRecord node) {
    if (traceSelectedKeys != 0u) {
        uint key = node.hierarchy.w;
        uint keys = WaveActiveBitXor(key);
        if (WaveIsFirstLane()) InterlockedXor(cullStats[0].selectedKeyFingerprint[0], keys);
        WAVE_ADD(selectedKeyFingerprint[1], key * (key | 1u));
    }
    WAVE_ADD(drawnNodes, 1u);
}

// Compute 7-bit visible face bucket mask from camera-relative AABB [bmin, bmax].
// Bits 0..5 = NegX, PosX, NegY, PosY, NegZ, PosZ; Bit 6 = Unculled (always 1).
uint computeVisibleFaceMask(float3 bmin, float3 bmax) {
    return (bmax.x > -1e-4 ? 1u  : 0u) |
           (bmin.x <  1e-4 ? 2u  : 0u) |
           (bmax.y > -1e-4 ? 4u  : 0u) |
           (bmin.y <  1e-4 ? 8u  : 0u) |
           (bmax.z > -1e-4 ? 16u : 0u) |
           (bmin.z <  1e-4 ? 32u : 0u) |
           64u;
}

// Count or emit merged contiguous quad spans for channel `ch` across visible face buckets & unyielded octants.
uint emitOrCountSpans(bool emit, uint ch, uint slot, GpuNodeRecord node, uint range,
                      uint visibleFaceMask, uint yieldedOctants, inout uint cursor, out uint outQuads) {
    outQuads = 0u;
    uint totalCount = node.channelCounts[ch];
    if (totalCount == 0u) return 0u;

    uint flags = node.hierarchy.x;
    bool clustered = (flags & 64u) != 0u;
    bool faceBucketed = (flags & (1u << 25u)) != 0u;
    uint rangeBase = node.boundsAndRanges.z;
    uint spans = 0u;

    // Cutout (ch == 1) is rendered two-sided (D3D12_CULL_MODE_NONE), so never face-cull it.
    uint faceMask = (ch == 1u) ? 127u : visibleFaceMask;

    // Fast 0-read path: unbucketed whole node, OR Cutout (ch == 1, two-sided) whole node.
    if (rangeBase == 0xFFFFFFFFu || ((!faceBucketed || ch == 1u) && (yieldedOctants == 0u || !clustered))) {
        if (emit && cursor < limits.x) {
            writeDraw(ch, slot, 0u, totalCount, cursor++, range);
            outQuads = totalCount;
        }
        return 1u;
    }

    if (!faceBucketed) {
        // Legacy clustered-only layout (9 uint4s: octant 0..7).
        uint runStart = 0u;
        uint runEnd = 0u;
        bool inRun = false;
        [loop] for (uint oct = 0u; oct < 8u; ++oct) {
            uint s = rangeStarts[rangeBase + oct][ch];
            uint e = rangeStarts[rangeBase + oct + 1u][ch];
            bool active = (e > s) && ((yieldedOctants & (1u << oct)) == 0u);
            if (active) {
                if (inRun && s == runEnd) {
                    runEnd = e;
                } else {
                    if (inRun) {
                        if (emit && cursor < limits.x) {
                            writeDraw(ch, slot, runStart, runEnd - runStart, cursor++, range);
                            outQuads += runEnd - runStart;
                        }
                        ++spans;
                    }
                    runStart = s;
                    runEnd = e;
                    inRun = true;
                }
            }
        }
        if (inRun) {
            if (emit && cursor < limits.x) {
                writeDraw(ch, slot, runStart, runEnd - runStart, cursor++, range);
                outQuads += runEnd - runStart;
            }
            ++spans;
        }
        return spans;
    }

    if (yieldedOctants == 0u || !clustered) {
        // Whole-node 6-direction face culling with adjacent visible bucket merging!
        uint bucketStride = clustered ? 8u : 1u;
        uint runStart = 0u;
        uint runEnd = 0u;
        bool inRun = false;
        [loop] for (uint b = 0u; b < 7u; ++b) {
            if ((faceMask & (1u << b)) == 0u) continue;
            uint s = rangeStarts[rangeBase + b * bucketStride][ch];
            uint e = rangeStarts[rangeBase + (b + 1u) * bucketStride][ch];
            if (e <= s) continue;
            if (inRun && s == runEnd) {
                runEnd = e;
            } else {
                if (inRun) {
                    if (emit && cursor < limits.x) {
                        writeDraw(ch, slot, runStart, runEnd - runStart, cursor++, range);
                        outQuads += runEnd - runStart;
                    }
                    ++spans;
                }
                runStart = s;
                runEnd = e;
                inRun = true;
            }
        }
        if (inRun) {
            if (emit && cursor < limits.x) {
                writeDraw(ch, slot, runStart, runEnd - runStart, cursor++, range);
                outQuads += runEnd - runStart;
            }
            ++spans;
        }
        return spans;
    }

    // Partial-handoff LOD > 0 with both 6-direction face culling AND octant yield + span merging!
    uint runStart = 0u;
    uint runEnd = 0u;
    bool inRun = false;
    [loop] for (uint b = 0u; b < 7u; ++b) {
        if ((faceMask & (1u << b)) == 0u) continue;
        uint baseIdx = rangeBase + b * 8u;
        [loop] for (uint oct = 0u; oct < 8u; ++oct) {
            if ((yieldedOctants & (1u << oct)) != 0u) continue;
            uint s = rangeStarts[baseIdx + oct][ch];
            uint e = rangeStarts[baseIdx + oct + 1u][ch];
            if (e <= s) continue;
            if (inRun && s == runEnd) {
                runEnd = e;
            } else {
                if (inRun) {
                    if (emit && cursor < limits.x) {
                        writeDraw(ch, slot, runStart, runEnd - runStart, cursor++, range);
                        outQuads += runEnd - runStart;
                    }
                    ++spans;
                }
                runStart = s;
                runEnd = e;
                inRun = true;
            }
        }
    }
    if (inRun) {
        if (emit && cursor < limits.x) {
            writeDraw(ch, slot, runStart, runEnd - runStart, cursor++, range);
            outQuads += runEnd - runStart;
        }
        ++spans;
    }
    return spans;
}

// Collect up to 4 contiguous quad spans into registers in a single pass over rangeStarts[]
// (>95% of drawn nodes fit in <=4 spans, eliminating the second rangeStarts[] VRAM read).
uint collectSpans(uint ch, GpuNodeRecord node, uint visibleFaceMask, uint yieldedOctants,
                  out uint2 cached[4]) {
    cached[0] = 0u; cached[1] = 0u; cached[2] = 0u; cached[3] = 0u;
    uint totalCount = node.channelCounts[ch];
    if (totalCount == 0u) return 0u;

    uint flags = node.hierarchy.x;
    bool clustered = (flags & 64u) != 0u;
    bool faceBucketed = (flags & (1u << 25u)) != 0u;
    uint rangeBase = node.boundsAndRanges.z;
    uint faceMask = (ch == 1u) ? 127u : visibleFaceMask;

    if (rangeBase == 0xFFFFFFFFu || ((!faceBucketed || ch == 1u) && (yieldedOctants == 0u || !clustered))) {
        cached[0] = uint2(0u, totalCount);
        return 1u;
    }

    uint spans = 0u;
    uint runStart = 0u;
    uint runEnd = 0u;
    bool inRun = false;

    if (!faceBucketed) {
        [loop] for (uint oct = 0u; oct < 8u; ++oct) {
            uint s = rangeStarts[rangeBase + oct][ch];
            uint e = rangeStarts[rangeBase + oct + 1u][ch];
            if ((e > s) && ((yieldedOctants & (1u << oct)) == 0u)) {
                if (inRun && s == runEnd) {
                    runEnd = e;
                } else {
                    if (inRun) {
                        if (spans < 4u) cached[spans] = uint2(runStart, runEnd - runStart);
                        ++spans;
                    }
                    runStart = s;
                    runEnd = e;
                    inRun = true;
                }
            }
        }
    } else if (yieldedOctants == 0u || !clustered) {
        uint bucketStride = clustered ? 8u : 1u;
        [loop] for (uint b = 0u; b < 7u; ++b) {
            if ((faceMask & (1u << b)) == 0u) continue;
            uint s = rangeStarts[rangeBase + b * bucketStride][ch];
            uint e = rangeStarts[rangeBase + (b + 1u) * bucketStride][ch];
            if (e <= s) continue;
            if (inRun && s == runEnd) {
                runEnd = e;
            } else {
                if (inRun) {
                    if (spans < 4u) cached[spans] = uint2(runStart, runEnd - runStart);
                    ++spans;
                }
                runStart = s;
                runEnd = e;
                inRun = true;
            }
        }
    } else {
        [loop] for (uint b = 0u; b < 7u; ++b) {
            if ((faceMask & (1u << b)) == 0u) continue;
            uint baseIdx = rangeBase + b * 8u;
            [loop] for (uint oct = 0u; oct < 8u; ++oct) {
                if ((yieldedOctants & (1u << oct)) != 0u) continue;
                uint s = rangeStarts[baseIdx + oct][ch];
                uint e = rangeStarts[baseIdx + oct + 1u][ch];
                if (e <= s) continue;
                if (inRun && s == runEnd) {
                    runEnd = e;
                } else {
                    if (inRun) {
                        if (spans < 4u) cached[spans] = uint2(runStart, runEnd - runStart);
                        ++spans;
                    }
                    runStart = s;
                    runEnd = e;
                    inRun = true;
                }
            }
        }
    }
    if (inRun) {
        if (spans < 4u) cached[spans] = uint2(runStart, runEnd - runStart);
        ++spans;
    }
    return spans;
}

void emitCollectedSpans(uint ch, uint slot, GpuNodeRecord node, uint range, uint visibleFaceMask,
                        uint yieldedOctants, uint spanCount, uint2 cached[4], uint cursor,
                        out uint outSubmitted, out uint outQuads) {
    outSubmitted = 0u;
    outQuads = 0u;
    if (spanCount == 0u) return;
    uint c = cursor;
    if (spanCount <= 4u) {
        [loop] for (uint i = 0u; i < spanCount; ++i) {
            if (c < limits.x) {
                writeDraw(ch, slot, cached[i].x, cached[i].y, c++, range);
                outQuads += cached[i].y;
            }
        }
        outSubmitted = c - cursor;
        return;
    }
    emitOrCountSpans(true, ch, slot, node, range, visibleFaceMask, yieldedOctants, c, outQuads);
    outSubmitted = c - cursor;
}

[numthreads(64,1,1)]
void CSSelectAndCull(uint3 tid : SV_DispatchThreadID) {
    uint limit = (cameraBlockAndFlags.w & 8) != 0 ? candidateCount.Load(8u) : configFlags.x;
    if (tid.x >= limit) return;
    uint slot = (cameraBlockAndFlags.w & 8) != 0 ? candidateSlots[tid.x] : tid.x;
    if (slot >= configFlags.x) return;

    const bool phase2SkipOpaque = ((cameraBlockAndFlags.w & 4) != 0) && ((nextHysteresis[slot] & 4u) != 0u);
    GpuNodeRecord node = nodes[slot];
    float3 bmin, bmax;
    float errPxSq;
    uint yieldedOctants, missing;
    bool nextSub = false;
    uint result = selectNode(slot, node, phase2SkipOpaque, bmin, bmax, errPxSq, yieldedOctants, missing, nextSub);
    countSelection(slot, errPxSq, result, missing);
    if (result != kDraw) return;

    nextHysteresis[slot] = (nextSub ? 1u : 0u) | (node.channelCounts.x > 0u ? 2u : 0u);
    countDrawn(node);
    uint lod = uint(node.originBlockAndLod.w);
    bool lodDone = lod >= 10u;
    [loop] while (WaveActiveAnyTrue(!lodDone)) {
        uint targetLod = WaveActiveMin(lodDone ? 10u : lod);
        bool mine = !lodDone && lod == targetLod;
        uint count = WaveActiveCountBits(mine);
        if (count && WaveIsFirstLane()) InterlockedAdd(cullStats[0].selectedNodesByLod[targetLod], count);
        if (mine) lodDone = true;
    }
    uint range = opaqueRange(bmin, bmax);
    uint visibleFaceMask = computeVisibleFaceMask(bmin, bmax);

    uint2 cached[4];
    uint span0 = phase2SkipOpaque ? 0u : collectSpans(0u, node, visibleFaceMask, yieldedOctants, cached);
    uint cursor0 = 0u;
    [loop] for (uint bin = 0u; bin < 5u; ++bin) {
        uint offset = reserveDraws(bin ? bin + 3u : 0u, bin == range ? span0 : 0u);
        if (bin == range) cursor0 = offset;
    }
    uint sub0 = 0u, q0 = 0u;
    emitCollectedSpans(0u, slot, node, range, visibleFaceMask, yieldedOctants, span0, cached, cursor0, sub0, q0);
    WAVE_ADD(indirectDraws[0], sub0);
    WAVE_ADD(drawnQuads[0], q0);

    [unroll] for (uint ch = 1u; ch < 4u; ++ch) {
        uint spanCh = collectSpans(ch, node, visibleFaceMask, yieldedOctants, cached);
        uint cursorCh = reserveDraws(ch, spanCh);
        uint subCh = 0u, qCh = 0u;
        emitCollectedSpans(ch, slot, node, range, visibleFaceMask, yieldedOctants, spanCh, cached, cursorCh, subCh, qCh);
        WAVE_ADD(indirectDraws[ch], subCh);
        WAVE_ADD(drawnQuads[ch], qCh);
    }
}

[numthreads(64,1,1)]
void CSSelectPhase1(uint3 tid : SV_DispatchThreadID) {
    uint limit = (cameraBlockAndFlags.w & 8) != 0 ? candidateCount.Load(8u) : configFlags.x;
    if (tid.x >= limit) return;
    uint slot = (cameraBlockAndFlags.w & 8) != 0 ? candidateSlots[tid.x] : tid.x;
    if (slot >= configFlags.x) return;
    if ((prevHysteresis[slot] & 2u) == 0u) return;

    GpuNodeRecord node = nodes[slot];
    if (node.channelCounts.x == 0u) return;
    float3 bmin, bmax;
    float errPxSq;
    uint yieldedOctants = 0u;
    bool nextSub = false;
    uint flags = node.hierarchy.x;
    if ((flags & 1u) == 0u || (flags & 2u) != 0u) return;
    float scale = 1.0;
    computeBoundsAndError(node, bmin, bmax, scale, errPxSq);
    if (!insideCullRadius(clamp(float2(0.0, 0.0), bmin.xz, bmax.xz)) || !aabbInFrustum(bmin, bmax)) return;
    const bool selfWantsSub = wantsSubdivide(node, slot, errPxSq, nextSub);
    uint childMask = node.hierarchy.y & 255u;
    uint readyMask = (node.hierarchy.y >> 8u) & 255u;
    if (limits.w != 0u) {
        if (childMask != 0u && selfWantsSub) {
            if ((readyMask & childMask) == childMask || waitForFineCoverage != 0u) return;
            yieldedOctants = (flags & 64u) != 0u ? (readyMask & childMask) : 0u;
        }
        uint ancSlot = node.hierarchy.z;
        uint ownOctant = (node.hierarchy.y >> 16u) & 255u;
        [loop] for (uint hop = 0u; hop < 9u && ancSlot != 0xFFFFFFFFu && ancSlot < configFlags.x; ++hop) {
            GpuNodeRecord anc = nodes[ancSlot];
            if ((((anc.hierarchy.y >> 24u) & ownOctant) != 0u) && (anc.hierarchy.x & 17u) == 1u) {
                float3 ancMin, ancMax;
                float ancScale, aErr;
                computeBoundsAndError(anc, ancMin, ancMax, ancScale, aErr);
                if (insideCullRadius(clamp(float2(0.0, 0.0), ancMin.xz, ancMax.xz)) &&
                    aabbInFrustum(ancMin, ancMax)) {
                    uint aChildMask = anc.hierarchy.y & 255u;
                    uint aReadyMask = (anc.hierarchy.y >> 8u) & 255u;
                    bool dummyNext = false;
                    const bool aWants = wantsSubdivide(anc, ancSlot, aErr, dummyNext);
                    const bool retainsCoarse = aChildMask == 0u || !aWants;
                    const bool needsFallback = waitForFineCoverage == 0u &&
                        (aReadyMask & aChildMask) != aChildMask &&
                        ((anc.hierarchy.x & 64u) == 0u || (aReadyMask & ownOctant) == 0u);
                    if (retainsCoarse || needsFallback) return;
                }
            }
            ownOctant = (anc.hierarchy.y >> 16u) & 255u;
            ancSlot = anc.hierarchy.z;
        }
    }

    uint range = opaqueRange(bmin, bmax);
    uint visibleFaceMask = computeVisibleFaceMask(bmin, bmax);
    uint2 cached0[4];
    uint span0 = collectSpans(0u, node, visibleFaceMask, yieldedOctants, cached0);
    uint cursor0 = 0u;
    [loop] for (uint bin = 0u; bin < 5u; ++bin) {
        uint offset = reserveDraws(bin ? bin + 3u : 0u, bin == range ? span0 : 0u);
        if (bin == range) cursor0 = offset;
    }
    if (span0 == 0u) return;
    nextHysteresis[slot] = 4u;
    uint sub0 = 0u, q0 = 0u;
    emitCollectedSpans(0u, slot, node, range, visibleFaceMask, yieldedOctants, span0, cached0, cursor0, sub0, q0);
    WAVE_ADD(indirectDraws[0], sub0);
    WAVE_ADD(drawnQuads[0], q0);
}
