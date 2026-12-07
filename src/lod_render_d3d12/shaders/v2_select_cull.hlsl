struct GpuNodeRecord {
    float4 originRelAndScale; // xyz = nodeOrigin - cameraPos, w = float(1 << lod)
    float4 boundsMinAndLod;   // xyz = tight AABB min (camera-relative), w = float(lod)
    float4 boundsMaxAndErrorPxSq;   // xyz = tight AABB max (camera-relative), w = radial pixel error squared
    uint4 channelOffsets;     // quad index offset in Mega-Buffer per channel (0..3)
    uint4 channelCounts;      // quad count per channel (0..3)
    uint4 hierarchy;          // x = flags (bit0=active, bit1=knownEmpty, bit2=parentActive,
                              //     bit3=hysteresisSubdivided, bit4=noFallback, bit6=clustered),
                              // y = childMask | (childrenReadyMask << 8) | (octantMaskInResidentParent << 16),
                              // z = parentSlot (0xFFFFFFFF if root),
                              // w = diagnostic node key hash
    uint clusterIndex;
    uint stylePaletteBytes;
};

struct IndirectDrawArgs {
    uint nodeSlot;
    uint firstQuad;
    uint vertexCountPerInstance;
    uint instanceCount;
    uint startVertexLocation;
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
};

cbuffer CullConstants : register(b0) {
    row_major float4x4 hiZViewProj;
    float4 frustumPlanes[6];
    float4 hiZSize;             // xy = hiZ base WH
    float4 lodParams;           // x = subdividePxSq, y = coarsenPxSq, z = maxRadiusBlocks
    uint4 configFlags;          // x = nodeCount, y = enableHiZ, z = hiZReverseZ, w = hiZMipCount
    uint4 limits;               // x = maxIndirectPerChannel, y = maxPageRequests, z = worldEpochLow, w = enableLodSelect
    uint requestWindowStart;
    uint requestWindowSize;
    uint waitForFineCoverage;
    uint squareTerrainRadius;
    uint traceSelectedKeys;
};

bool insideCullRadius(float2 nearestXZ) {
    float2 d = abs(nearestXZ);
    return lodParams.z <= 0.0 || (squareTerrainRadius != 0u ? max(d.x, d.y) : length(d)) <= lodParams.z;
}

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
StructuredBuffer<uint4> clusterStarts : register(t2);
Texture2D<float> hiZPyramid : register(t1);

RWStructuredBuffer<IndirectDrawArgs> argsOpaque : register(u0);
RWStructuredBuffer<IndirectDrawArgs> argsCutout : register(u1);
RWStructuredBuffer<IndirectDrawArgs> argsWater : register(u2);
RWStructuredBuffer<IndirectDrawArgs> argsTranslucent : register(u3);
RWByteAddressBuffer drawCounts : register(u4);          // 4 uints at byte offsets 0, 4, 8, 12
RWStructuredBuffer<PageMissRequest> pageRequests : register(u5);
RWStructuredBuffer<CullStats> cullStats : register(u6);

bool aabbInFrustum(float3 bmin, float3 bmax) {
    [unroll]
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

bool wantsSubdivide(GpuNodeRecord node, float errPxSq) {
    uint lod = uint(node.boundsMinAndLod.w + 0.5);
    if (lod == 0u) return false;
    if ((node.hierarchy.x & (16u | 128u)) != 0u) return true;
    bool wasSubdivided = (node.hierarchy.x & 8u) != 0u;
    float threshold = wasSubdivided ? lodParams.y : lodParams.x;
    return errPxSq > threshold;
}

bool hiZOccluded(float3 bmin, float3 bmax) {
    if (configFlags.y == 0u || configFlags.w == 0u) return false;
    float2 minUv = float2(1.0, 1.0);
    float2 maxUv = float2(0.0, 0.0);
    float nearestZ = configFlags.z != 0u ? 0.0 : 1.0;

    [unroll]
    for (uint i = 0u; i < 8u; ++i) {
        float3 corner = float3(
            (i & 1u) ? bmax.x : bmin.x,
            (i & 2u) ? bmax.y : bmin.y,
            (i & 4u) ? bmax.z : bmin.z);
        float4 clip = mul(float4(corner, 1.0), hiZViewProj);
        // Never cull any node touching or crossing the camera near plane.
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

    minUv = saturate(minUv);
    maxUv = saturate(maxUv);
    if (maxUv.x <= minUv.x || maxUv.y <= minUv.y) return false;

    float2 sizePx = (maxUv - minUv) * hiZSize.xy;
    float maxExtent = max(sizePx.x, sizePx.y);
    uint mip = min(configFlags.w - 1u, uint(ceil(log2(max(1.0, maxExtent)))));
    uint2 mipDims = max(uint2(1u, 1u), uint2(hiZSize.xy) >> mip);
    uint2 p0 = min(uint2(minUv * float2(mipDims)), mipDims - 1u);
    uint2 p1 = min(uint2(maxUv * float2(mipDims)), mipDims - 1u);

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

void appendDraw(uint channel, uint nodeSlot, uint quadCount, uint startQuad) {
    if (quadCount == 0u) return;
    uint index = 0u;
    // Separate opaque disk-edge commands without changing material channel statistics.
    bool edge = false;
    if (channel == 0u && lodParams.w > 0) {
        GpuNodeRecord node = nodes[nodeSlot];
        float2 farthest = max(abs(node.boundsMinAndLod.xz),abs(node.boundsMaxAndErrorPxSq.xz));
        edge = dot(farthest,farthest) >= lodParams.w * lodParams.w;
    }
    uint counter = edge ? 4u : channel;
    drawCounts.InterlockedAdd(counter * 4u, 1u, index);
    if (index >= limits.x) {
        // Clamp drawCount back down if overflowed.
        uint dummy = 0u;
        drawCounts.InterlockedMin(counter * 4u, limits.x, dummy);
        return;
    }
    IndirectDrawArgs cmd;
    cmd.nodeSlot = nodeSlot;
    cmd.firstQuad = startQuad;
    cmd.vertexCountPerInstance = quadCount * 6u;
    cmd.instanceCount = 1u;
    cmd.startVertexLocation = 0u;
    cmd.startInstanceLocation = 0u;
    if (channel == 0u) argsOpaque[index + (edge ? limits.x : 0u)] = cmd;
    else if (channel == 1u) argsCutout[index] = cmd;
    else if (channel == 2u) argsWater[index] = cmd;
    else argsTranslucent[index] = cmd;

    InterlockedAdd(cullStats[0].indirectDraws[channel], 1u);
    InterlockedAdd(cullStats[0].drawnQuads[channel], quadCount);
}

[numthreads(64, 1, 1)]
void CSSelectAndCull(uint3 tid : SV_DispatchThreadID) {
    uint slot = tid.x;
    if (slot >= configFlags.x) return;

    GpuNodeRecord node = nodes[slot];
    uint flags = node.hierarchy.x;
    if ((flags & 1u) == 0u) return;
    const bool watched = (flags & 32u) != 0u;
    const uint watchedOctant = (flags >> 8u) & 255u;
    if (watchedOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedOctant);
    if (watched) InterlockedOr(cullStats[0].watchedFlags, 1u | ((node.hierarchy.y & 65535u) << 8u));
    if ((flags & 2u) != 0u) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 1u << 2u);
        return;
    }

    InterlockedAdd(cullStats[0].candidateNodes, 1u);

    float3 bmin = node.boundsMinAndLod.xyz;
    float3 bmax = node.boundsMaxAndErrorPxSq.xyz;

    // Horizontal radius check (supports up to 4096 chunks = 65536 blocks).
    float2 clampedXZ = clamp(float2(0.0, 0.0), bmin.xz, bmax.xz);
    if (!insideCullRadius(clampedXZ)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 2u << 2u);
        InterlockedAdd(cullStats[0].frustumCulled, 1u);
        return;
    }

    // Hierarchical LOD selection: walk all resident ancestors (max 9 hops for LOD 0..9)
    // so parent and descendants never double-draw and never punch holes.
    const bool inView = aabbInFrustum(bmin, bmax);
    // Prepare a nearby ring for turns, progressively coarser coverage farther away.
    const float prefetchReach = lodParams.z > 0.0 ? 256.0 * node.originRelAndScale.w : 256.0;
    if (!inView && ((node.hierarchy.y & 255u) == 0u || dot(clampedXZ, clampedXZ) > prefetchReach * prefetchReach)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 7u << 2u);
        InterlockedAdd(cullStats[0].frustumCulled, 1u);
        return;
    }
    uint yieldedOctants = 0u; // 已由可画细页接管的子区，本页不再绘制
    if (limits.w != 0u) {
        bool coveredByAncestor = false;
        uint ancSlot = node.hierarchy.z;
        uint ownOctant = (node.hierarchy.y >> 16u) & 255u;
        for (uint hop = 0u; hop < 9u && ancSlot != 0xFFFFFFFFu && ancSlot < configFlags.x; ++hop) {
            GpuNodeRecord anc = nodes[ancSlot];
            // A meshless ancestor supplies no fallback; only a later drawable
            // ancestor (or explicit emptiness) may suppress available descendants.
            float3 ancMin = anc.boundsMinAndLod.xyz;
            float3 ancMax = anc.boundsMaxAndErrorPxSq.xyz;
            // 不可见的祖先不能挡住屏幕内已经可绘制的细页。
            if ((((anc.hierarchy.y >> 24u) & ownOctant) != 0u) && (anc.hierarchy.x & 17u) == 1u &&
                insideCullRadius(clamp(float2(0.0, 0.0), ancMin.xz, ancMax.xz)) &&
                aabbInFrustum(ancMin, ancMax)) {
                uint aChildMask = anc.hierarchy.y & 255u;
                uint aReadyMask = (anc.hierarchy.y >> 8u) & 255u;
                float aErr = anc.boundsMaxAndErrorPxSq.w;
                const bool retainsCoarse = aChildMask == 0u || !wantsSubdivide(anc, aErr);
                const bool needsFallback = waitForFineCoverage == 0u &&
                    (aReadyMask & aChildMask) != aChildMask &&
                    ((anc.hierarchy.x & 64u) == 0u || (aReadyMask & ownOctant) == 0u);
                // 已让位的祖先无需重复采样 Hi-Z；已确认的兜底也不必重复确认。
                [branch]
                if (retainsCoarse || (needsFallback && !coveredByAncestor)) {
                    if (!hiZOccluded(ancMin, ancMax)) {
                        if (retainsCoarse) {
                            if (watched) InterlockedOr(cullStats[0].watchedFlags, 3u << 2u);
                            InterlockedAdd(cullStats[0].lodSkipped, 1u);
                            return;
                        }
                        // 兜底只抑制绘制，不阻断已驻留分支准备细节。
                        coveredByAncestor = true;
                    }
                }
            }
            ownOctant = (anc.hierarchy.y >> 16u) & 255u;
            ancSlot = anc.hierarchy.z;
        }

        float errPxSq = node.boundsMaxAndErrorPxSq.w;
        uint childMask = node.hierarchy.y & 255u;
        uint readyMask = (node.hierarchy.y >> 8u) & 255u;
        if (childMask != 0u && wantsSubdivide(node, errPxSq)) {
            // 需要细化的八分区里，凡是已有可画细页的就让位；其余继续由本页兜底。
            // 只有已按簇排序的页面才能局部让位；其余保持整页对整页的旧语义。
            yieldedOctants = (flags & 64u) != 0u ? (readyMask & childMask) : 0u;
            if ((readyMask & childMask) == childMask) {
                // All required children (or known-empty octants) are resident; yield to children.
                if (watched) InterlockedOr(cullStats[0].watchedFlags, 4u << 2u);
                InterlockedAdd(cullStats[0].lodSkipped, 1u);
                return;
            }
            const uint windowOffset = slot >= requestWindowStart ? slot - requestWindowStart
                : configFlags.x - requestWindowStart + slot;
            // 被父级覆盖的零面分支仍由既有 CPU 缺页转发处理，避免重复请求。
            const bool mayRequest = !coveredByAncestor || (flags & 16u) == 0u;
            if (mayRequest && windowOffset < requestWindowSize) {
                uint reqIdx = 0u;
                InterlockedAdd(cullStats[0].pageMissCount, 1u, reqIdx);
                if (reqIdx < limits.y) {
                    PageMissRequest req;
                    req.nodeSlot = slot;
                    // Bits 0..7 identify children. Bit 8 marks speculative off-screen work.
                    req.missingChildMask = (childMask & (~readyMask)) | (inView ? 0u : 256u);
                    req.priorityBits = asuint(errPxSq);
                    req.worldEpochLow = limits.z;
                    pageRequests[reqIdx] = req;
                }
            }
            // 仍反馈缺页，但不提交已经判定过粗的父网格。
            if (waitForFineCoverage != 0u) {
                if (watched) InterlockedOr(cullStats[0].watchedFlags, 5u << 2u);
                InterlockedAdd(cullStats[0].lodSkipped, 1u);
                return;
            }
        }
        if (coveredByAncestor) {
            if (watched) InterlockedOr(cullStats[0].watchedFlags, 6u << 2u);
            InterlockedAdd(cullStats[0].lodSkipped, 1u);
            return;
        }
    }

    if (!inView) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 7u << 2u);
        InterlockedAdd(cullStats[0].frustumCulled, 1u);
        return;
    }

    if (hiZOccluded(bmin, bmax)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 8u << 2u);
        InterlockedAdd(cullStats[0].hiZCulled, 1u);
        return;
    }

    uint totalQuads = node.channelCounts.x + node.channelCounts.y + node.channelCounts.z + node.channelCounts.w;
    if (totalQuads == 0u) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 9u << 2u);
        return;
    }
    if (watched) InterlockedOr(cullStats[0].watchedFlags, 2u);
    if (watchedOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedOctant << 8u);
    const uint watchedDeeperOctant = (flags >> 16u) & 255u;
    if (watchedDeeperOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedDeeperOctant << 16u);

    if (traceSelectedKeys != 0u) {
        // XOR 与模加法无关线程调度顺序，使用节点键而不是可复用的 GPU 槽号。
        uint key = node.hierarchy.w;
        InterlockedXor(cullStats[0].selectedKeyFingerprint[0], key);
        InterlockedAdd(cullStats[0].selectedKeyFingerprint[1], key * (key | 1u));
    }
    InterlockedAdd(cullStats[0].drawnNodes, 1u);
    InterlockedAdd(cullStats[0].selectedNodesByLod[uint(node.boundsMinAndLod.w)], 1u);
    // 逐簇上台：已由细页接管的八分区不再画粗页，只画还没被替换的簇。
    // bit6 表示该页确实按八分区排好序；手工构造或旧缓存的页面退回整通道绘制。
    // An intact page needs only one indirect draw per nonempty channel.
    if (yieldedOctants != 0u) {
        const uint firstRange = 9u * node.clusterIndex;
        [loop]
        for (uint oct = 0u; oct < 8u; ++oct) {
            if (yieldedOctants & (1u << oct)) continue;
            const uint4 starts = clusterStarts[firstRange + oct];
            const uint4 ends = clusterStarts[firstRange + oct + 1u];
            [unroll]
            for (uint channel = 0u; channel < 4u; ++channel) {
                appendDraw(channel, slot, ends[channel] - starts[channel], starts[channel]);
            }
        }
    } else {
        appendDraw(0u, slot, node.channelCounts.x, 0u);
        appendDraw(1u, slot, node.channelCounts.y, 0u);
        appendDraw(2u, slot, node.channelCounts.z, 0u);
        appendDraw(3u, slot, node.channelCounts.w, 0u);
    }
}
