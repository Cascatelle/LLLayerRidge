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
    uint focusedRequestLimit;
    float nativeTerrainDistance;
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
RWByteAddressBuffer drawCounts : register(u4);          // Channels 0..3, Arke edge at 4, other opaque distance bins at 5..7.
RWStructuredBuffer<PageMissRequest> pageRequests : register(u5);
RWStructuredBuffer<CullStats> cullStats : register(u6);

// Keep the frustum and corner loops compact: both can run inside the ancestor walk.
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

// Each invocation is reached by precisely the lanes contributing to this counter.
#define WAVE_ADD(field, value) { uint sum = WaveActiveSum(value); if (sum && WaveIsFirstLane()) InterlockedAdd(cullStats[0].field, sum); }

uint opaqueRange(GpuNodeRecord node) {
    float2 farthest = max(abs(node.boundsMinAndLod.xz), abs(node.boundsMaxAndErrorPxSq.xz));
    if (lodParams.w > 0 && dot(farthest,farthest) >= lodParams.w * lodParams.w) return 1u;
    float3 nearest = clamp(0.0, node.boundsMinAndLod.xyz, node.boundsMaxAndErrorPxSq.xyz);
    float d2 = dot(nearest, nearest);
    return d2 < 128.0*128.0 ? 0u : d2 < 384.0*384.0 ? 2u : d2 < 1024.0*1024.0 ? 3u : 4u;
}

// Reserve all retained octants together, with one atomic per occupied wave/bucket.
uint reserveDraws(uint counter, uint localCount) {
    uint total = WaveActiveSum(localCount);
    uint base = 0u;
    if (total && WaveIsFirstLane()) drawCounts.InterlockedAdd(counter * 4u, total, base);
    return WaveReadLaneFirst(base) + WavePrefixSum(localCount);
}

static const uint kSkip = 0u, kFrustum = 1u, kLod = 2u, kHiZ = 3u, kMeshless = 4u, kDraw = 5u;

// Per-lane traversal has variable length. Reconverge before touching wave counters.
uint selectNode(uint slot, GpuNodeRecord node, out uint yieldedOctants, out uint missing) {
    yieldedOctants = 0u;
    missing = 0u;
    uint flags = node.hierarchy.x;
    if ((flags & 1u) == 0u) return kSkip;
    const bool watched = (flags & 32u) != 0u;
    const uint watchedOctant = (flags >> 8u) & 255u;
    if (watchedOctant != 0u) InterlockedOr(cullStats[0].watchedChildren, watchedOctant);
    if (watched) InterlockedOr(cullStats[0].watchedFlags, 1u | ((node.hierarchy.y & 65535u) << 8u));
    if ((flags & 2u) != 0u) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 1u << 2u);
        return kSkip;
    }

    float3 bmin = node.boundsMinAndLod.xyz;
    float3 bmax = node.boundsMaxAndErrorPxSq.xyz;

    // Horizontal radius check (supports up to 4096 chunks = 65536 blocks).
    float2 clampedXZ = clamp(float2(0.0, 0.0), bmin.xz, bmax.xz);
    if (!insideCullRadius(clampedXZ)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 2u << 2u);
        return kFrustum;
    }

    // Hierarchical LOD selection: walk all resident ancestors (max 9 hops for LOD 0..9)
    // so parent and descendants never double-draw and never punch holes.
    const bool inView = aabbInFrustum(bmin, bmax);
    // Prepare a nearby ring for turns, progressively coarser coverage farther away.
    const float prefetchReach = lodParams.z > 0.0 ? min(lodParams.z, 256.0 * node.originRelAndScale.w) : 256.0;
    if (!inView && ((node.hierarchy.y & 255u) == 0u || dot(clampedXZ, clampedXZ) > prefetchReach * prefetchReach)) {
        if (watched) InterlockedOr(cullStats[0].watchedFlags, 7u << 2u);
        return kFrustum;
    }
    if (limits.w != 0u) {
        bool coveredByAncestor = false;
        uint ancSlot = node.hierarchy.z;
        uint ownOctant = (node.hierarchy.y >> 16u) & 255u;
        [loop] for (uint hop = 0u; hop < 9u && ancSlot != 0xFFFFFFFFu && ancSlot < configFlags.x; ++hop) {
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
                            return kLod;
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
                return kLod;
            }
            const uint windowOffset = slot >= requestWindowStart ? slot - requestWindowStart
                : configFlags.x - requestWindowStart + slot;
            // 被父级覆盖的零面分支仍由既有 CPU 缺页转发处理，避免重复请求。
            const bool mayRequest = !coveredByAncestor || (flags & 16u) == 0u;
            if (mayRequest) {
                if (windowOffset < requestWindowSize) {
                    missing = (childMask & (~readyMask)) | (inView ? 0u : 256u);
                } else if (focusedRequestLimit != 0u && inView) {
                    missing = (childMask & (~readyMask)) | 512u;
                }
            }
            // 仍反馈缺页，但不提交已经判定过粗的父网格。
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

    if (hiZOccluded(bmin, bmax)) {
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

void writeDraw(uint ch, uint slot, uint start, uint count, uint index, uint range) {
    IndirectDrawArgs cmd = {slot,start,count * 6u,1u,0u,0,0u};
    if (ch == 0u) argsOpaque[index + range * limits.x] = cmd;
    else if (ch == 1u) argsCutout[index] = cmd;
    else if (ch == 2u) argsWater[index] = cmd;
    else argsTranslucent[index] = cmd;
}

void countSelection(uint slot, GpuNodeRecord node, uint result, uint missing) {
    WAVE_ADD(candidateNodes, uint(result != kSkip));
    WAVE_ADD(frustumCulled, uint(result == kFrustum));
    WAVE_ADD(lodSkipped, uint(result == kLod));
    WAVE_ADD(hiZCulled, uint(result == kHiZ));
    const bool focused = (missing & 512u) != 0u;
    const bool regular = missing != 0u && !focused;
    const uint regularLimit = limits.y - focusedRequestLimit;
    uint requests = WaveActiveCountBits(regular);
    if (requests) {
        uint base = 0u;
        if (WaveIsFirstLane()) InterlockedAdd(cullStats[0].pageMissCount, requests, base);
        uint index = WaveReadLaneFirst(base) + WavePrefixCountBits(regular);
        if (regular && index < regularLimit) {
            PageMissRequest req = {slot, missing, asuint(node.boundsMaxAndErrorPxSq.w), limits.z};
            pageRequests[index] = req;
        }
    }
    if (focusedRequestLimit != 0u) {
        requests = WaveActiveCountBits(focused);
        if (requests) {
            uint base = 0u;
            if (WaveIsFirstLane()) InterlockedAdd(cullStats[0].focusedMissCount, requests, base);
            uint index = WaveReadLaneFirst(base) + WavePrefixCountBits(focused);
            if (focused && index < focusedRequestLimit) {
                PageMissRequest req = {slot, missing & 255u, asuint(node.boundsMaxAndErrorPxSq.w), limits.z};
                pageRequests[regularLimit + index] = req;
            }
        }
    }
}

void countDrawn(GpuNodeRecord node) {
    if (traceSelectedKeys != 0u) {
        // XOR 与模加法无关线程调度顺序，使用节点键而不是可复用的 GPU 槽号。
        uint key = node.hierarchy.w;
        uint keys = WaveActiveBitXor(key);
        if (WaveIsFirstLane()) InterlockedXor(cullStats[0].selectedKeyFingerprint[0], keys);
        WAVE_ADD(selectedKeyFingerprint[1], key * (key | 1u));
    }
    WAVE_ADD(drawnNodes, 1u);
}

[numthreads(64,1,1)]
void CSSelectAndCull(uint3 tid : SV_DispatchThreadID) {
    uint slot = tid.x;
    if (slot >= configFlags.x) return;
    GpuNodeRecord node = nodes[slot];
    uint yieldedOctants, missing;
    uint result = selectNode(slot, node, yieldedOctants, missing);
    countSelection(slot,node,result,missing);
    if (result != kDraw) return;
    countDrawn(node);
    uint lod = uint(node.boundsMinAndLod.w);
    [loop] for (uint level = 0; level < 10; ++level) {
        uint count = WaveActiveCountBits(lod == level);
        if (count && WaveIsFirstLane()) InterlockedAdd(cullStats[0].selectedNodesByLod[level], count);
    }
    uint range = opaqueRange(node);
    uint4 spans = uint4(node.channelCounts != 0u);
    uint firstCluster = 9u * node.clusterIndex;
    if (yieldedOctants != 0u) {
        spans = 0u;
        [loop] for (uint oct = 0; oct < 8u; ++oct) {
            if (!(yieldedOctants & (1u << oct)))
                spans += uint4(clusterStarts[firstCluster + oct + 1u] != clusterStarts[firstCluster + oct]);
        }
    }
    uint4 cursor = 0u;
    [loop] for (uint bin = 0u; bin < 5u; ++bin) {
        uint offset = reserveDraws(bin ? bin + 3u : 0u, bin == range ? spans.x : 0u);
        if (bin == range) cursor.x = offset;
    }
    [loop] for (uint ch = 1u; ch < 4u; ++ch) cursor[ch] = reserveDraws(ch, spans[ch]);

    uint4 submitted = 0u, quads = 0u;
    uint ranges = yieldedOctants ? 8u : 1u;
    [loop] for (uint oct = 0; oct < ranges; ++oct) {
        if (yieldedOctants & (1u << oct)) continue;
        uint4 starts = 0u, counts = node.channelCounts;
        if (yieldedOctants) {
            starts = clusterStarts[firstCluster + oct];
            counts = clusterStarts[firstCluster + oct + 1u] - starts;
        }
        [unroll] for (uint ch = 0; ch < 4; ++ch) {
            if (!counts[ch] || cursor[ch] >= limits.x) continue;
            writeDraw(ch, slot, starts[ch], counts[ch], cursor[ch]++, range);
            submitted[ch]++;
            quads[ch] += counts[ch];
        }
    }
    [loop] for (uint ch = 0; ch < 4; ++ch) {
        WAVE_ADD(indirectDraws[ch], submitted[ch]);
        WAVE_ADD(drawnQuads[ch], quads[ch]);
    }
}
