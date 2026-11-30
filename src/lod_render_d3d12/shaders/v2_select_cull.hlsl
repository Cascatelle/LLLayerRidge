struct GpuNodeRecord {
    float4 originRelAndScale; // xyz = nodeOrigin - cameraPos, w = float(1 << lod)
    float4 boundsMinAndLod;   // xyz = tight AABB min (camera-relative), w = float(lod)
    float4 boundsMaxAndErr;   // xyz = tight AABB max (camera-relative), w = geometric error in blocks
    uint4 channelOffsets;     // quad index offset in Mega-Buffer per channel (0..3)
    uint4 channelCounts;      // quad count per channel (0..3)
    uint4 hierarchy;          // x = flags (bit0=active, bit1=knownEmpty, bit2=parentActive, bit3=hysteresisSubdivided),
                              // y = childMask (8 bits) | (childrenReadyMask << 8),
                              // z = parentSlot (0xFFFFFFFF if root),
                              // w = nodeEpochLow
};

struct IndirectDrawArgs {
    uint nodeSlot;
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
};

cbuffer CullConstants : register(b0) {
    row_major float4x4 viewProj;
    row_major float4x4 hiZViewProj;
    float4 frustumPlanes[6];
    float4 viewportAndHiZ;      // xy = viewport WH, zw = hiZ base WH
    float4 lodParams;           // x = projScaleY, y = subdividePxSq, z = coarsenPxSq, w = maxRadiusBlocks
    uint4 configFlags;          // x = nodeCount, y = enableHiZ, z = hiZReverseZ, w = hiZMipCount
    uint4 limits;               // x = maxIndirectPerChannel, y = maxPageRequests, z = worldEpochLow, w = enableLodSelect
};

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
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

float nodeProjectedErrorPxSq(float3 bmin, float3 bmax, float geomError) {
    // Clip W governs projected size, including at the sides of a wide viewport.
    float3 wAxis = float3(viewProj[0][3], viewProj[1][3], viewProj[2][3]);
    float closestW = viewProj[3][3] + dot(wAxis, select(wAxis >= 0.0, bmin, bmax));
    float px = (geomError * lodParams.x * viewportAndHiZ.y * 0.5) / max(1.0, closestW);
    return px * px;
}

bool wantsSubdivide(GpuNodeRecord node, float errPxSq) {
    uint lod = uint(node.boundsMinAndLod.w + 0.5);
    if (lod == 0u) return false;
    bool wasSubdivided = (node.hierarchy.x & 8u) != 0u;
    float threshold = wasSubdivided ? lodParams.z : lodParams.y;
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

    float2 sizePx = (maxUv - minUv) * viewportAndHiZ.zw;
    float maxExtent = max(sizePx.x, sizePx.y);
    uint mip = min(configFlags.w - 1u, uint(ceil(log2(max(1.0, maxExtent)))));
    uint2 mipDims = max(uint2(1u, 1u), uint2(viewportAndHiZ.zw) >> mip);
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

void appendDraw(uint channel, uint nodeSlot, uint quadCount) {
    if (quadCount == 0u) return;
    uint index = 0u;
    drawCounts.InterlockedAdd(channel * 4u, 1u, index);
    if (index >= limits.x) {
        // Clamp drawCount back down if overflowed.
        uint dummy = 0u;
        drawCounts.InterlockedMin(channel * 4u, limits.x, dummy);
        return;
    }
    IndirectDrawArgs cmd;
    cmd.nodeSlot = nodeSlot;
    cmd.vertexCountPerInstance = quadCount * 6u;
    cmd.instanceCount = 1u;
    cmd.startVertexLocation = 0u;
    cmd.startInstanceLocation = 0u;
    if (channel == 0u) argsOpaque[index] = cmd;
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
    if ((flags & 1u) == 0u || (flags & 2u) != 0u) return;

    InterlockedAdd(cullStats[0].candidateNodes, 1u);

    float3 bmin = node.boundsMinAndLod.xyz;
    float3 bmax = node.boundsMaxAndErr.xyz;

    // Horizontal radius check (supports up to 4096 chunks = 65536 blocks).
    float2 clampedXZ = clamp(float2(0.0, 0.0), bmin.xz, bmax.xz);
    if (lodParams.w > 0.0 && length(clampedXZ) > lodParams.w) {
        InterlockedAdd(cullStats[0].frustumCulled, 1u);
        return;
    }

    // Hierarchical LOD selection: walk all resident ancestors (max 9 hops for LOD 0..9)
    // so parent and descendants never double-draw and never punch holes.
    if (limits.w != 0u) {
        uint ancSlot = node.hierarchy.z;
        for (uint hop = 0u; hop < 9u && ancSlot != 0xFFFFFFFFu && ancSlot < configFlags.x; ++hop) {
            GpuNodeRecord anc = nodes[ancSlot];
            if ((anc.hierarchy.x & 1u) != 0u) {
                uint aChildMask = anc.hierarchy.y & 255u;
                uint aReadyMask = (anc.hierarchy.y >> 8u) & 255u;
                float aErr = nodeProjectedErrorPxSq(anc.boundsMinAndLod.xyz, anc.boundsMaxAndErr.xyz, anc.boundsMaxAndErr.w);
                bool ancYields = (aChildMask != 0u) && wantsSubdivide(anc, aErr) && ((aReadyMask & aChildMask) == aChildMask);
                if (!ancYields) {
                    InterlockedAdd(cullStats[0].lodSkipped, 1u);
                    return;
                }
            }
            ancSlot = anc.hierarchy.z;
        }

        float errPxSq = nodeProjectedErrorPxSq(bmin, bmax, node.boundsMaxAndErr.w);
        uint childMask = node.hierarchy.y & 255u;
        uint readyMask = (node.hierarchy.y >> 8u) & 255u;
        if (childMask != 0u && wantsSubdivide(node, errPxSq)) {
            if ((readyMask & childMask) == childMask) {
                // All required children (or known-empty octants) are resident; yield to children.
                InterlockedAdd(cullStats[0].lodSkipped, 1u);
                return;
            }
            // Keep parent visible as fallback and request missing children from CPU.
            if (aabbInFrustum(bmin, bmax)) {
                uint reqIdx = 0u;
                InterlockedAdd(cullStats[0].pageMissCount, 1u, reqIdx);
                if (reqIdx < limits.y) {
                    PageMissRequest req;
                    req.nodeSlot = slot;
                    req.missingChildMask = childMask & (~readyMask);
                    req.priorityBits = asuint(errPxSq);
                    req.worldEpochLow = limits.z;
                    pageRequests[reqIdx] = req;
                }
            }
        }
    }

    if (!aabbInFrustum(bmin, bmax)) {
        InterlockedAdd(cullStats[0].frustumCulled, 1u);
        return;
    }

    if (hiZOccluded(bmin, bmax)) {
        InterlockedAdd(cullStats[0].hiZCulled, 1u);
        return;
    }

    uint totalQuads = node.channelCounts.x + node.channelCounts.y + node.channelCounts.z + node.channelCounts.w;
    if (totalQuads == 0u) return;

    InterlockedAdd(cullStats[0].drawnNodes, 1u);
    appendDraw(0u, slot, node.channelCounts.x);
    appendDraw(1u, slot, node.channelCounts.y);
    appendDraw(2u, slot, node.channelCounts.z);
    appendDraw(3u, slot, node.channelCounts.w);
}
