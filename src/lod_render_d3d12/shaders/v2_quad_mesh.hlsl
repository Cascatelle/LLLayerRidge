#include "mesh_dispatch.hlsli"

struct GpuNodeRecord {
    int4 originBlockAndLod;
    uint4 boundsAndRanges;
    uint4 channelOffsets;
    uint4 channelCounts;
    uint4 hierarchy;
};

struct GpuQuadStyle {
    uint faceTextures[6];
    uint channelAndFlags;
    uint boxMinMax;
    float4 topColor;
    float3 sideColor;
    uint textureTintRgb;
    uint blockKey;
};

cbuffer DrawChannelConstants : register(b2) {
    uint channelIndex;
    uint metaBaseOffset;
    uint meshBin;
};

cbuffer FrameConstants : register(b1) {
    row_major float4x4 viewProjection;
    float4 fogColorStart;
    float4 fogEndPadding;
    float4 sunAndSkyLight;
    float3 reflectionSky;
    uint animationTick;
    float displayBrightness;
    float shaderpackRadius;
    float aoStrength;
    uint renderFlags;
    float4 skyLightColor;
    float4 sunriseColor;
    float4 cameraPhase;
    int4 cameraBlock;
    float4 cameraFrac;
    float4 lightingTint;
    float4 lightingSunAndIrradiance;
};

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
ByteAddressBuffer megaBuffer : register(t1);
StructuredBuffer<GpuQuadStyle> styleTable : register(t2);
StructuredBuffer<uint2> faceMeta : register(t3);
StructuredBuffer<uint3> drawMeta : register(t4);
Texture2D<float2> arkeJitter : register(t37);
ByteAddressBuffer meshDispatches : register(t39);

// 32-wide batched AS payload: packs up to 32 spans and their inclusive MS-group prefix sums
// into ~520 bytes, cutting AS wave launches and DispatchMesh commands by 32x.
struct MeshBatchPayload {
    uint4 spans[kSpansPerAsGroup]; // x = slot, y = firstQuad, z = quadCount, w = cumulativeMsGroups
    uint totalGroups;
    uint spanCount;
};

groupshared MeshBatchPayload batchPayload;
groupshared uint sGroupCounts[kSpansPerAsGroup];

[numthreads(kSpansPerAsGroup, 1, 1)]
void ASMain(uint3 gid : SV_GroupID, uint gtid : SV_GroupThreadID) {
    uint baseIndex = meshGroupIndex(gid) * kSpansPerAsGroup;
    uint totalSpans = meshDispatches.Load(meshDispatchOffset(meshBin) + kSpanCountOffset);
    uint validSpans = baseIndex < totalSpans ? min(kSpansPerAsGroup, totalSpans - baseIndex) : 0u;
    uint3 span = 0u;
    uint groups = 0u;
    [branch] if (gtid < validSpans) {
        span = drawMeta[metaBaseOffset + baseIndex + gtid];
        groups = (span.z + kQuadsPerGroup - 1u) / kQuadsPerGroup;
    }
    const uint waveBase = WaveReadLaneFirst(gtid);
    const bool ordered = WaveActiveAllTrue(gtid == waveBase + WaveGetLaneIndex());
    uint prefixEnd = WavePrefixSum(groups) + groups;
    if (WaveGetLaneCount() < kSpansPerAsGroup || !ordered) {
        // Merge the wave prefixes in group-index order, including Wave16.
        sGroupCounts[gtid] = groups;
        GroupMemoryBarrierWithGroupSync();
        const uint end = ordered ? waveBase : gtid;
        if (!ordered) prefixEnd = groups;
        for (uint i = 0u; i < end; ++i) prefixEnd += sGroupCounts[i];
    }
    batchPayload.spans[gtid] = uint4(span.x, span.y, span.z, prefixEnd);
    if (gtid == kSpansPerAsGroup - 1u) {
        batchPayload.totalGroups = prefixEnd;
        batchPayload.spanCount = validSpans;
    }
    GroupMemoryBarrierWithGroupSync();
    uint3 grid = meshGrid(max(1u, batchPayload.totalGroups));
    DispatchMesh(grid.x, grid.y, grid.z, batchPayload);
}

struct VSOutput {
    float4 position : SV_Position;
    float3 relativePosition : TEXCOORD0;
    nointerpolation float3 normal : TEXCOORD1;
    float3 voxelPosition : TEXCOORD2;
    nointerpolation uint faceTexture : TEXCOORD3;
    nointerpolation uint styleFlags : TEXCOORD4;
    nointerpolation uint packedLightAndFace : TEXCOORD5;
    float ao : TEXCOORD6;
    nointerpolation float lamp : TEXCOORD7;
    float4 color : COLOR;
};

float3 toSrgb(float3 v) {
    v = max(0.0, v);
    return select(v <= 0.0031308, v * 12.92, 1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static const float3 kFaceNormal[6] = {
    float3(-1.0, 0.0, 0.0),
    float3( 1.0, 0.0, 0.0),
    float3( 0.0,-1.0, 0.0),
    float3( 0.0, 1.0, 0.0),
    float3( 0.0, 0.0,-1.0),
    float3( 0.0, 0.0, 1.0),
};

static const uint kFaceAxis[6] = { 0u, 0u, 1u, 1u, 2u, 2u };
static const uint kFaceUIdx[6] = { 2u, 1u, 0u, 2u, 1u, 0u };
static const uint kFaceVIdx[6] = { 1u, 2u, 2u, 0u, 0u, 1u };
static const uint kFacePos[6]  = { 0u, 1u, 0u, 1u, 0u, 1u };
static const uint kFlipOrder[4] = { 1u, 3u, 0u, 2u };

struct ArkeVertex {
    float4 position : SV_Position;
    float4 tintAo : TEXCOORD0;
    float2 uv : TEXCOORD1;
    nointerpolation uint4 data : TEXCOORD2;
};

struct ArkeRadialVertex {
    float4 position : SV_Position;
    float4 tintAo : TEXCOORD0;
    float2 uv : TEXCOORD1;
    nointerpolation uint4 data : TEXCOORD2;
    float2 radial : TEXCOORD3;
};

float2 surfaceUV(float3 n, float3 p, uint styleFlags, uint faceTexture) {
    float2 uv = abs(n.y) > 0.5 ? float2(p.x, n.y > 0.0 ? p.z : -p.z) :
                abs(n.x) > 0.5 ? float2(n.x > 0.0 ? -p.z : p.z, -p.y) :
                                  float2(n.z > 0.0 ? p.x : -p.x, -p.y);
    if ((styleFlags & (32u | 512u)) != 0u) uv = p.xy;
    uint turn = (faceTexture >> 29u) & 3u;
    if (turn == 1u) uv = float2(uv.y, 1.0 - uv.x);
    else if (turn == 2u) uv = float2(1.0 - uv.x, 1.0 - uv.y);
    else if (turn == 3u) uv = float2(1.0 - uv.y, uv.x);
    return uv;
}

uint quadPlane(float3 normal, float3 voxelPosition) {
    return uint(max(0.0, floor(dot(abs(normal), voxelPosition) + 0.01)));
}

uint arkeFace(float3 n) {
    float3 a = abs(n);
    if (a.y >= a.x && a.y >= a.z) return n.y < 0.0 ? 0u : 1u;
    if (a.z >= a.x) return n.z < 0.0 ? 2u : 3u;
    return n.x < 0.0 ? 4u : 5u;
}

// Direct entry-point macro: avoids passing `in payload` array structs by value to a helper
// (works around DXC SM 6.5 payload-lowering ICE and eliminates payload stack copies).
#define RESOLVE_MESH_BATCH(gid, batch, outSpan, outGroupBase, outQuadsInGroup)         \
    uint groupIdx = meshGroupIndex(gid);                                                \
    uint3 outSpan = 0u;                                                                 \
    uint outGroupBase = 0u;                                                             \
    uint outQuadsInGroup = 0u;                                                          \
    if (groupIdx < (batch).totalGroups) {                                               \
        uint batchLo = 0u;                                                              \
        uint batchHi = (batch).spanCount - 1u;                                          \
        [unroll] for (uint batchStep = 0u; batchStep < 5u; ++batchStep) {               \
            uint batchMid = (batchLo + batchHi) >> 1u;                                  \
            if ((batch).spans[batchMid].w > groupIdx) batchHi = batchMid;               \
            else batchLo = batchMid + 1u;                                               \
        }                                                                               \
        uint4 resolvedSpan = (batch).spans[batchLo];                                    \
        uint prevEnd = batchLo > 0u ? (batch).spans[batchLo - 1u].w : 0u;               \
        outSpan = resolvedSpan.xyz;                                                     \
        outGroupBase = (groupIdx - prevEnd) * kQuadsPerGroup;                           \
        outQuadsInGroup = meshGroupSize(resolvedSpan.z, outGroupBase);                  \
    }                                                                                   \
    SetMeshOutputCounts((outQuadsInGroup) * 4u, (outQuadsInGroup) * 2u);                \
    if (gtid >= (outQuadsInGroup)) return

float4 vpRow(uint axis) {
    return axis == 0u ? viewProjection[0] : axis == 1u ? viewProjection[1] : viewProjection[2];
}

float3 addAxis(float3 v, uint axis, float delta) {
    return v + float3(axis == 0u ? delta : 0.0, axis == 1u ? delta : 0.0, axis == 2u ? delta : 0.0);
}

float axisComponent(float3 v, uint axis) {
    return axis == 0u ? v.x : axis == 1u ? v.y : v.z;
}

// Compact per-quad unpacked data: avoids allocating VSOutput quadVerts[4] (~88 VGPRs) on the stack
// and pre-computes axis-aligned clip base + basis increments (1 matrix mul instead of 4 per quad).
struct QuadSetup {
    uint4 cornerData;
    uint2 modelUv;
    uint lastCornerTint;
    uint blockKey;
    float3 originRel;
    float3 cell;
    float3 bMin;
    float3 local00;
    float4 clip00;
    float4 clipDu;
    float4 clipDv;
    float3 outNormal;
    float4 baseColor;
    float2 jitter;
    float scale;
    float du;
    float dv;
    float lamp;
    uint face;
    uint uIdx;
    uint vIdx;
    uint hi;
    uint ao0;
    uint ao1;
    uint ao2;
    uint ao3;
    uint aux;
    uint styleFlags;
    uint outStyleFlags;
    uint outFaceTexture;
    uint outPackedLightAndFace;
    bool flip;
    bool plant;
    bool model;
    bool head;
};

QuadSetup setupQuad(uint3 span, uint localQuad, bool encodeTerrainSrgb, bool encodeArkeSrgb) {
    QuadSetup q;
    GpuNodeRecord node = nodes[span.x];
    uint nodeLod = uint(node.originBlockAndLod.w);
    q.scale = float(1u << nodeLod);
    q.originRel = float3(node.originBlockAndLod.xyz - cameraBlock.xyz) - cameraFrac.xyz;
    uint baseQuad = channelIndex == 0u ? node.channelOffsets.x :
                    channelIndex == 1u ? node.channelOffsets.y :
                    channelIndex == 2u ? node.channelOffsets.z :
                                         node.channelOffsets.w;
    uint quadIdx = baseQuad + span.y + localQuad;
    uint2 packed = megaBuffer.Load2(quadIdx * 8u);
    uint lo = packed.x;
    q.hi = packed.y;

    q.cell = float3(float(lo & 31u), float((lo >> 5u) & 31u), float((lo >> 10u) & 31u));
    float w = float(((lo >> 15u) & 31u) + 1u);
    float h = float(((lo >> 20u) & 31u) + 1u);
    q.face = (lo >> 25u) & 7u;
    uint skyLight = (lo >> 28u) & 15u;

    uint blockLight = q.hi & 15u;
    uint styleId = (q.hi >> 4u) & 65535u;
    if (node.boundsAndRanges.w != 0u) styleId = megaBuffer.Load(node.boundsAndRanges.w + 4u * styleId);
    q.ao0 = (q.hi >> 20u) & 3u;
    q.ao1 = (q.hi >> 22u) & 3u;
    q.ao2 = (q.hi >> 24u) & 3u;
    q.ao3 = (q.hi >> 26u) & 3u;
    q.aux = (q.hi >> 28u) & 15u;

    GpuQuadStyle style = styleTable[styleId];
    q.styleFlags = style.channelAndFlags >> 8u;
    q.flip = (q.ao0 + q.ao3) < (q.ao1 + q.ao2);

    q.bMin = float3(
        float(style.boxMinMax & 15u),
        float((style.boxMinMax >> 4u) & 15u),
        float((style.boxMinMax >> 8u) & 15u)) / 16.0;
    float3 bMax = float3(
        float(((style.boxMinMax >> 12u) & 15u) + 1u),
        float(((style.boxMinMax >> 16u) & 15u) + 1u),
        float(((style.boxMinMax >> 20u) & 15u) + 1u)) / 16.0;

    if ((q.styleFlags & 128u) != 0u) {
        q.bMin = 0.5 * float3(q.aux & 1u, (q.aux >> 2u) & 1u, (q.aux >> 1u) & 1u);
        bMax = q.bMin + 0.5;
    } else if ((q.styleFlags & 1u) != 0u && q.face == 3u && q.aux > 0u) {
        bMax.y = 1.0 - float(q.aux) / (16.0 * q.scale);
    } else if ((q.styleFlags & 1u) != 0u) {
        bMax.y = 1.0 - (1.0 - bMax.y) / q.scale;
    }
    if ((q.styleFlags & 1u) != 0u) bMax.y -= float(style.channelAndFlags >> 20u) / q.scale;

    q.plant = (q.styleFlags & 32u) != 0u;
    q.model = (q.styleFlags & 512u) != 0u;
    q.head = q.plant && q.face == 1u;

    q.uIdx = kFaceUIdx[q.face];
    q.vIdx = kFaceVIdx[q.face];
    q.local00 = 0.0;
    q.clip00 = 0.0;
    q.clipDu = 0.0;
    q.clipDv = 0.0;
    q.du = 0.0;
    q.dv = 0.0;
    if (!q.plant && !q.model) {
        uint fAxis = kFaceAxis[q.face];
        float3 baseLocal = q.cell;
        baseLocal = addAxis(baseLocal, fAxis, kFacePos[q.face] != 0u ? axisComponent(bMax, fAxis) : axisComponent(q.bMin, fAxis));
        baseLocal = addAxis(baseLocal, q.uIdx, axisComponent(q.bMin, q.uIdx));
        baseLocal = addAxis(baseLocal, q.vIdx, axisComponent(q.bMin, q.vIdx));
        q.local00 = baseLocal * q.scale;
        q.du = ((w - 1.0) + axisComponent(bMax, q.uIdx) - axisComponent(q.bMin, q.uIdx)) * q.scale;
        q.dv = ((h - 1.0) + axisComponent(bMax, q.vIdx) - axisComponent(q.bMin, q.vIdx)) * q.scale;
        float3 rel00 = q.local00 + q.originRel;
        precise float4 clip00 = mul(float4(rel00, 1.0), viewProjection);
        q.clip00 = clip00;
        q.clipDu = vpRow(q.uIdx) * q.du;
        q.clipDv = vpRow(q.vIdx) * q.dv;
    }

    float3 modelNormal = 0.0;
    if (q.model) {
        uint normal = style.faceTextures[4];
        modelNormal = (float3(normal & 255u, (normal >> 8u) & 255u, (normal >> 16u) & 255u) - 127.0)
                    * (q.aux != 0u ? -1.0 / 127.0 : 1.0 / 127.0);
    }
    q.outNormal = q.model ? modelNormal : !q.plant ? kFaceNormal[q.face] : q.head ? float3(-1, 0, 0) :
        float3(q.face == 5u ? -0.70710678 : 0.70710678, 0, 0.70710678);

    uint effBlockLight = blockLight;
    if ((q.styleFlags & 16u) != 0u) effBlockLight = max(effBlockLight, (q.styleFlags >> 12u) & 15u);
    float classicNight = fogEndPadding.z > 0.0 ? lightingTint.w : 0.0;
    q.lamp = effBlockLight > 0u ? pow(float(effBlockLight) / 15.0, lerp(2.4, 1.5, classicNight)) : 0.0;

    uint faceId = (q.model || q.plant) ? 6u : q.face;
    q.outFaceTexture = style.faceTextures[q.model ? 5u : q.face];
    bool flatDistantTerrain = nodeLod >= 3u && channelIndex == 0u &&
                              (q.styleFlags & (1u | 2u | 4u | 32u | 64u | 512u | 262144u)) == 0u;
    if (flatDistantTerrain) q.outFaceTexture = 0u;
    uint materialId = (q.model ? style.faceTextures[4] : style.textureTintRgb) >> 24u;
    q.outStyleFlags = q.styleFlags | (materialId << 24u);

    q.baseColor = float4((q.face == 3u) ? style.topColor.rgb : style.sideColor, style.topColor.a);
    if ((q.outFaceTexture & 65535u) != 0u) {
        uint tint = style.textureTintRgb;
        q.baseColor.rgb = (q.outFaceTexture & (1u << 16u)) != 0u ?
            float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0 : 1.0;
    }
    bool preEncodeSrgb = encodeTerrainSrgb && (q.outFaceTexture & 65535u) != 0u &&
                         (q.outFaceTexture & (1u << 16u)) != 0u &&
                         (q.styleFlags & (1u | 64u)) == 0u;
    if (preEncodeSrgb) q.baseColor.rgb = toSrgb(q.baseColor.rgb);
    if (encodeArkeSrgb && (q.styleFlags & 64u) == 0u && any(q.baseColor.rgb != 1.0)) {
        q.baseColor.rgb = toSrgb(q.baseColor.rgb);
    }
    q.outPackedLightAndFace = (skyLight & 15u) | ((effBlockLight & 15u) << 4u) |
                              (faceId << 8u) | (preEncodeSrgb ? (1u << 11u) : 0u) |
                              ((nodeLod & 15u) << 12u);
    q.jitter = ((renderFlags & 1024u) != 0u) ? arkeJitter.Load(int3(0, 0, 0)) : float2(0.0, 0.0);
    q.cornerData = uint4(style.faceTextures[0], style.faceTextures[1], style.faceTextures[2], style.faceTextures[3]);
    q.modelUv = uint2(style.boxMinMax, style.textureTintRgb);
    q.lastCornerTint = style.faceTextures[4];
    q.blockKey = style.blockKey;
    return q;
}

void computeCornerGeometry(QuadSetup q, uint c, out float4 outPos, out float3 outRelPos, out float3 outVoxelPos,
                           out float outAo, out float4 outColor) {
    uint cornerIdx = q.flip ? kFlipOrder[c] : c;
    float cu = (cornerIdx & 1u) != 0u ? 1.0 : 0.0;
    float cv = (cornerIdx & 2u) != 0u ? 1.0 : 0.0;
    uint cornerAo = cornerIdx == 0u ? q.ao0 : cornerIdx == 1u ? q.ao1 : cornerIdx == 2u ? q.ao2 : q.ao3;

    float3 local;
    float2 modelUv = 0.0;
    if (!q.plant && !q.model) {
        local = addAxis(addAxis(q.local00, q.uIdx, cu * q.du), q.vIdx, cv * q.dv);
        precise float3 rel = local + q.originRel;
        outRelPos = rel;
        precise float4 clipDelta = cu * q.clipDu + cv * q.clipDv;
        precise float4 pos = q.clip00 + clipDelta;
        outPos = pos;
    } else {
        if (q.model) {
            uint modelCorner = cornerIdx ^ (q.aux & 1u);
            uint packedPosition = q.cornerData[modelCorner];
            float3 offset = float3(packedPosition & 1023u, (packedPosition >> 10u) & 1023u, (packedPosition >> 20u) & 1023u) - 256.0;
            local = (q.cell + offset / 16.0) * q.scale;
            uint uv = q.modelUv[modelCorner >> 1u] >> (16u * (modelCorner & 1u));
            modelUv = float2(uv & 255u, (uv >> 8u) & 255u) / 255.0;
        } else {
            float inset = (q.scale - 1.0) * 0.5;
            local = q.cell * q.scale + float3(inset, 0, inset)
                  + float3(q.head ? 0.55 : cu, cv, q.head ? cu : q.face == 5u ? cu : 1.0 - cu);
        }
        outRelPos = local + q.originRel;
        outPos = mul(float4(outRelPos, 1.0), viewProjection);
    }
    outPos.xy += q.jitter * outPos.w;

    outVoxelPos = q.model ? float3(modelUv, 0) : q.plant ? float3(cu, 1.0 - cv, 0) : local;
    if ((q.styleFlags & 262144u) != 0u) outVoxelPos = local / q.scale;
    if ((q.styleFlags & 131072u) != 0u) {
        float3 torchUv = local / q.scale - q.cell - q.bMin;
        outVoxelPos = torchUv + float3(7.0 / 16.0, 0, 7.0 / 16.0);
    }
    outAo = (q.styleFlags & 1u) != 0u ? float((q.hi >> 20u) & 255u) : float(cornerAo) / 3.0;
    if (q.plant) outAo = q.aux == 0u && !q.head ? 0.4 * (1.0 - cv) : 0.0;
    outColor = q.baseColor;
    if ((q.styleFlags & 64u) != 0u) {
        uint tint = (cornerIdx == 3u ? q.lastCornerTint : q.cornerData[cornerIdx]);
        outColor.rgb = float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0;
    }
}

[numthreads(kQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void MSMain(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload MeshBatchPayload batch,
            out vertices VSOutput verts[128], out indices uint3 tris[64]) {
    RESOLVE_MESH_BATCH(gid, batch, span, groupBase, quadsInGroup);
    QuadSetup q = setupQuad(span, groupBase + gtid, true, false);
    uint vBase = gtid * 4u;
    [unroll] for (uint c = 0u; c < 4u; ++c) {
        VSOutput o;
        computeCornerGeometry(q, c, o.position, o.relativePosition, o.voxelPosition, o.ao, o.color);
        o.normal = q.outNormal;
        o.faceTexture = q.outFaceTexture;
        o.styleFlags = q.outStyleFlags;
        o.packedLightAndFace = q.outPackedLightAndFace;
        o.lamp = q.lamp;
        verts[vBase + c] = o;
    }
    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}

[numthreads(kQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void MSMainArke(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload MeshBatchPayload batch,
                out vertices ArkeVertex verts[128], out indices uint3 tris[64]) {
    RESOLVE_MESH_BATCH(gid, batch, span, groupBase, quadsInGroup);
    QuadSetup q = setupQuad(span, groupBase + gtid, false, true);
    uint2 light = uint2(q.outPackedLightAndFace & 15u, (q.outPackedLightAndFace >> 4u) & 15u);
    uint nodeLod = (q.outPackedLightAndFace >> 12u) & 15u;
    uint baseDataZ = (q.blockKey & 65535u) | (light.y << 20u) | (light.x << 24u) | ((nodeLod & 15u) << 28u);
    uint defaultFace = arkeFace(q.outNormal);
    bool flipTwoSided = (q.outStyleFlags & 1024u) != 0u;
    uint vBase = gtid * 4u;
    [unroll] for (uint c = 0u; c < 4u; ++c) {
        float4 pos, color;
        float3 relPos, voxelPos;
        float ao;
        computeCornerGeometry(q, c, pos, relPos, voxelPos, ao, color);
        float3 normal = q.outNormal;
        uint faceIdx = defaultFace;
        if (flipTwoSided && dot(normal, relPos) > 0.0) {
            normal = -normal;
            faceIdx = arkeFace(normal);
        }
        ArkeVertex v;
        v.position = pos;
        v.tintAo = float4(color.rgb, ao);
        v.uv = surfaceUV(normal, voxelPos, q.outStyleFlags, q.outFaceTexture);
        v.data = uint4(q.outFaceTexture,
            (q.outStyleFlags & 0xFFFFFFu) | ((quadPlane(normal, voxelPos) & 15u) << 24u),
            baseDataZ | (faceIdx << 16u),
            asuint(color.a));
        verts[vBase + c] = v;
    }
    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}

[numthreads(kQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void MSMainArkeRadial(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload MeshBatchPayload batch,
                      out vertices ArkeRadialVertex verts[128], out indices uint3 tris[64]) {
    RESOLVE_MESH_BATCH(gid, batch, span, groupBase, quadsInGroup);
    QuadSetup q = setupQuad(span, groupBase + gtid, false, true);
    uint2 light = uint2(q.outPackedLightAndFace & 15u, (q.outPackedLightAndFace >> 4u) & 15u);
    uint nodeLod = (q.outPackedLightAndFace >> 12u) & 15u;
    uint baseDataZ = (q.blockKey & 65535u) | (light.y << 20u) | (light.x << 24u) | ((nodeLod & 15u) << 28u);
    uint defaultFace = arkeFace(q.outNormal);
    bool flipTwoSided = (q.outStyleFlags & 1024u) != 0u;
    uint vBase = gtid * 4u;
    [unroll] for (uint c = 0u; c < 4u; ++c) {
        float4 pos, color;
        float3 relPos, voxelPos;
        float ao;
        computeCornerGeometry(q, c, pos, relPos, voxelPos, ao, color);
        float3 normal = q.outNormal;
        uint faceIdx = defaultFace;
        if (flipTwoSided && dot(normal, relPos) > 0.0) {
            normal = -normal;
            faceIdx = arkeFace(normal);
        }
        ArkeRadialVertex r;
        r.position = pos;
        r.tintAo = float4(color.rgb, ao);
        r.uv = surfaceUV(normal, voxelPos, q.outStyleFlags, q.outFaceTexture);
        r.data = uint4(q.outFaceTexture,
            (q.outStyleFlags & 0xFFFFFFu) | ((quadPlane(normal, voxelPos) & 15u) << 24u),
            baseDataZ | (faceIdx << 16u),
            asuint(color.a));
        r.radial = relPos.xz;
        verts[vBase + c] = r;
    }
    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}
