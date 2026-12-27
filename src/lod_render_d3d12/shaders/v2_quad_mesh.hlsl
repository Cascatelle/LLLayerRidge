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
};

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
ByteAddressBuffer megaBuffer : register(t1);
StructuredBuffer<GpuQuadStyle> styleTable : register(t2);
StructuredBuffer<uint2> faceMeta : register(t3);
StructuredBuffer<uint3> drawMeta : register(t4);
Texture2D<float2> arkeJitter : register(t37);
ByteAddressBuffer meshDispatches : register(t39);

struct MeshSpan {
    uint slot;
    uint first;
    uint count;
};

// 每个放大着色器组对应一个连续区间；组间保留绘制顺序。只在此处读取区间表。
groupshared MeshSpan spanPayload;
[numthreads(1, 1, 1)]
void ASMain(uint3 gid : SV_GroupID) {
    uint index = meshGroupIndex(gid);
    uint spans = meshDispatches.Load(meshDispatchOffset(meshBin) + kSpanCountOffset);
    uint3 span = 0u;
    [branch] if (index < spans) span = drawMeta[metaBaseOffset + index];
    spanPayload.slot = span.x;
    spanPayload.first = span.y;
    spanPayload.count = span.z;
    uint3 grid = meshGrid((span.z + kQuadsPerGroup - 1u) / kQuadsPerGroup);
    DispatchMesh(grid.x, grid.y, grid.z, spanPayload);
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
    nointerpolation uint blockKey : TEXCOORD7;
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

static const float3 kFaceU[6] = {
    float3(0.0, 0.0, 1.0),
    float3(0.0, 1.0, 0.0),
    float3(1.0, 0.0, 0.0),
    float3(0.0, 0.0, 1.0),
    float3(0.0, 1.0, 0.0),
    float3(1.0, 0.0, 0.0),
};

static const float3 kFaceV[6] = {
    float3(0.0, 1.0, 0.0),
    float3(0.0, 0.0, 1.0),
    float3(0.0, 0.0, 1.0),
    float3(1.0, 0.0, 0.0),
    float3(1.0, 0.0, 0.0),
    float3(0.0, 1.0, 0.0),
};

static const uint kFaceAxis[6] = { 0u, 0u, 1u, 1u, 2u, 2u };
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

float3 fromSrgb(float3 v) {
    return select(v <= 0.04045, v / 12.92, pow((v + 0.055) / 1.055, 2.4));
}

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

ArkeVertex arkeVertexFromVS(VSOutput v) {
    float3 normal = v.normal;
    if ((v.styleFlags & 1024u) != 0u && dot(normal, v.relativePosition) > 0.0) normal = -normal;
    uint2 light = uint2(v.packedLightAndFace & 15u, (v.packedLightAndFace >> 4u) & 15u);
    uint nodeLod = (v.packedLightAndFace >> 12u) & 15u;
    float3 color = v.color.rgb;
    if ((v.packedLightAndFace & (1u << 11u)) != 0u) color = fromSrgb(color);
    ArkeVertex output;
    output.position = v.position;
    output.tintAo = float4(color, v.ao);
    output.uv = surfaceUV(normal, v.voxelPosition, v.styleFlags, v.faceTexture);
    output.data = uint4(v.faceTexture,
        (v.styleFlags & 0xFFFFFFu) | ((quadPlane(normal, v.voxelPosition) & 15u) << 24u),
        (v.blockKey & 65535u) | (arkeFace(normalize(normal)) << 16u) | (light.y << 20u) | (light.x << 24u) |
            ((nodeLod & 15u) << 28u),
        asuint(v.color.a));
    return output;
}

// WO-P10C: SM 6.5 Mesh Shader (32 quads = 128 verts, 64 tris per threadgroup).
// Each thread unpacks 1 CompactQuad & 1 GpuQuadStyle ONCE (4x fewer memory loads & ALU than VS)
// and emits all 4 vertices + 2 triangles directly to the rasterizer without an Index Buffer or IA!
void buildQuadOutputs(MeshSpan span, uint localQuad, out VSOutput outVerts[4]) {
    GpuNodeRecord node = nodes[span.slot];
    uint nodeLod = uint(node.originBlockAndLod.w);
    float scale = float(1u << nodeLod);
    float3 originRel = float3(node.originBlockAndLod.xyz - cameraBlock.xyz) - cameraFrac.xyz;
    uint baseQuad = channelIndex == 0u ? node.channelOffsets.x :
                    channelIndex == 1u ? node.channelOffsets.y :
                    channelIndex == 2u ? node.channelOffsets.z :
                                         node.channelOffsets.w;
    uint quadIdx = baseQuad + span.first + localQuad;
    uint2 packed = megaBuffer.Load2(quadIdx * 8u);
    uint lo = packed.x;
    uint hi = packed.y;

    float3 cell = float3(float(lo & 31u), float((lo >> 5u) & 31u), float((lo >> 10u) & 31u));
    float w = float(((lo >> 15u) & 31u) + 1u);
    float h = float(((lo >> 20u) & 31u) + 1u);
    uint face = (lo >> 25u) & 7u;
    uint skyLight = (lo >> 28u) & 15u;

    uint blockLight = hi & 15u;
    uint styleId = (hi >> 4u) & 65535u;
    if (node.boundsAndRanges.w != 0u) styleId = megaBuffer.Load(node.boundsAndRanges.w + 4u * styleId);
    uint ao0 = (hi >> 20u) & 3u;
    uint ao1 = (hi >> 22u) & 3u;
    uint ao2 = (hi >> 24u) & 3u;
    uint ao3 = (hi >> 26u) & 3u;
    uint aux = (hi >> 28u) & 15u;

    GpuQuadStyle style = styleTable[styleId];
    uint styleFlags = style.channelAndFlags >> 8u;
    bool flip = (ao0 + ao3) < (ao1 + ao2);

    float3 bMin = float3(
        float(style.boxMinMax & 15u),
        float((style.boxMinMax >> 4u) & 15u),
        float((style.boxMinMax >> 8u) & 15u)) / 16.0;
    float3 bMax = float3(
        float(((style.boxMinMax >> 12u) & 15u) + 1u),
        float(((style.boxMinMax >> 16u) & 15u) + 1u),
        float(((style.boxMinMax >> 20u) & 15u) + 1u)) / 16.0;

    if ((styleFlags & 128u) != 0u) {
        bMin = 0.5 * float3(aux & 1u, (aux >> 2u) & 1u, (aux >> 1u) & 1u);
        bMax = bMin + 0.5;
    } else if ((styleFlags & 1u) != 0u && face == 3u && aux > 0u) {
        bMax.y = 1.0 - float(aux) / (16.0 * scale);
    } else if ((styleFlags & 1u) != 0u) {
        bMax.y = 1.0 - (1.0 - bMax.y) / scale;
    }
    if ((styleFlags & 1u) != 0u) bMax.y -= float(style.channelAndFlags >> 20u) / scale;

    float3 uAxis = kFaceU[face];
    float3 vAxis = kFaceV[face];
    bool plant = (styleFlags & 32u) != 0u;
    bool model = (styleFlags & 512u) != 0u;
    bool head = plant && face == 1u;

    float3 modelNormal = 0;
    if (model) {
        uint normal = style.faceTextures[4];
        modelNormal = (float3(normal & 255u, (normal >> 8u) & 255u, (normal >> 16u) & 255u) - 127.0)
                    * (aux != 0u ? -1.0 / 127.0 : 1.0 / 127.0);
    }
    float3 outNormal = model ? modelNormal : !plant ? kFaceNormal[face] : head ? float3(-1, 0, 0) :
        float3(face == 5u ? -0.70710678 : 0.70710678, 0, 0.70710678);

    uint effBlockLight = blockLight;
    if ((styleFlags & 16u) != 0u) effBlockLight = max(effBlockLight, (styleFlags >> 12u) & 15u);
    uint faceId = (model || plant) ? 6u : face;
    uint outFaceTexture = style.faceTextures[model ? 5u : face];
    bool flatDistantTerrain = nodeLod >= 3u && channelIndex == 0u &&
                              (styleFlags & (1u | 2u | 4u | 32u | 64u | 512u | 262144u)) == 0u;
    if (flatDistantTerrain) outFaceTexture = 0u;
    uint materialId = (model ? style.faceTextures[4] : style.textureTintRgb) >> 24u;
    uint outStyleFlags = styleFlags | (materialId << 24u);

    float4 baseColor = float4((face == 3u) ? style.topColor.rgb : style.sideColor, style.topColor.a);
    if ((outFaceTexture & 65535u) != 0u) {
        uint tint = style.textureTintRgb;
        baseColor.rgb = (outFaceTexture & (1u << 16u)) != 0u ?
            float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0 : 1.0;
    }
    bool preEncodeSrgb = (outFaceTexture & 65535u) != 0u &&
                         (outFaceTexture & (1u << 16u)) != 0u &&
                         (styleFlags & (1u | 64u)) == 0u;
    if (preEncodeSrgb) baseColor.rgb = toSrgb(baseColor.rgb);
    uint outPackedLightAndFace = (skyLight & 15u) | ((effBlockLight & 15u) << 4u) |
                                 (faceId << 8u) | (preEncodeSrgb ? (1u << 11u) : 0u) |
                                 ((nodeLod & 15u) << 12u);

    float2 jitter = ((renderFlags & 1024u) != 0u) ? arkeJitter.Load(int3(0, 0, 0)) : float2(0.0, 0.0);
    [unroll]
    for (uint c = 0u; c < 4u; ++c) {
        uint cornerIdx = flip ? kFlipOrder[c] : c;
        float cu = (cornerIdx & 1u) != 0u ? 1.0 : 0.0;
        float cv = (cornerIdx & 2u) != 0u ? 1.0 : 0.0;
        uint cornerAo = cornerIdx == 0u ? ao0 : cornerIdx == 1u ? ao1 : cornerIdx == 2u ? ao2 : ao3;

        float3 local = cell;
        [unroll]
        for (uint axis = 0u; axis < 3u; ++axis) {
            if (axis == kFaceAxis[face]) {
                local[axis] += kFacePos[face] != 0u ? bMax[axis] : bMin[axis];
            } else if (uAxis[axis] > 0.5) {
                local[axis] += cu > 0.5 ? ((w - 1.0) + bMax[axis]) : bMin[axis];
            } else if (vAxis[axis] > 0.5) {
                local[axis] += cv > 0.5 ? ((h - 1.0) + bMax[axis]) : bMin[axis];
            }
        }
        local *= scale;
        if (plant) {
            float inset = (scale - 1.0) * 0.5;
            local = cell * scale + float3(inset, 0, inset)
                  + float3(head ? 0.55 : cu, cv, head ? cu : face == 5u ? cu : 1.0 - cu);
        }
        float2 modelUv = 0;
        if (model) {
            uint modelCorner = cornerIdx ^ (aux & 1u);
            uint packedPosition = style.faceTextures[modelCorner];
            float3 offset = float3(packedPosition & 1023u, (packedPosition >> 10u) & 1023u, (packedPosition >> 20u) & 1023u) - 256.0;
            local = (cell + offset / 16.0) * scale;
            uint uv = (modelCorner < 2u ? style.boxMinMax : style.textureTintRgb) >> (16u * (modelCorner & 1u));
            modelUv = float2(uv & 255u, (uv >> 8u) & 255u) / 255.0;
        }

        VSOutput o;
        o.relativePosition = local + originRel;
        o.position = mul(float4(o.relativePosition, 1.0), viewProjection);
        o.position.xy += jitter * o.position.w;
        o.normal = outNormal;
        o.voxelPosition = model ? float3(modelUv, 0) : plant ? float3(cu, 1.0 - cv, 0) : local;
        if ((styleFlags & 262144u) != 0u) o.voxelPosition = local / scale;
        if ((styleFlags & 131072u) != 0u) {
            float3 torchUv = local / scale - cell - bMin;
            o.voxelPosition = torchUv + float3(7.0 / 16.0, 0, 7.0 / 16.0);
        }
        o.faceTexture = outFaceTexture;
        o.styleFlags = outStyleFlags;
        o.blockKey = style.blockKey;
        o.ao = (styleFlags & 1u) != 0u ? float((hi >> 20u) & 255u) : float(cornerAo) / 3.0;
        if (plant) o.ao = aux == 0u && !head ? 0.4 * (1.0 - cv) : 0.0;
        o.color = baseColor;
        if ((styleFlags & 64u) != 0u) {
            uint tint = style.faceTextures[cornerIdx == 3u ? 4u : cornerIdx];
            o.color.rgb = float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0;
        }
        o.packedLightAndFace = outPackedLightAndFace;
        outVerts[c] = o;
    }
}

[numthreads(kQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void MSMain(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload MeshSpan span,
            out vertices VSOutput verts[128], out indices uint3 tris[64]) {
    uint groupBase = meshGroupIndex(gid) * kQuadsPerGroup;
    uint quadsInGroup = meshGroupSize(span.count, groupBase);
    SetMeshOutputCounts(quadsInGroup * 4u, quadsInGroup * 2u);
    if (gtid >= quadsInGroup) return;
    VSOutput quadVerts[4];
    buildQuadOutputs(span, groupBase + gtid, quadVerts);
    uint vBase = gtid * 4u;
    [unroll] for (uint c = 0u; c < 4u; ++c) verts[vBase + c] = quadVerts[c];
    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}

[numthreads(kQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void MSMainArke(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload MeshSpan span,
                out vertices ArkeVertex verts[128], out indices uint3 tris[64]) {
    uint groupBase = meshGroupIndex(gid) * kQuadsPerGroup;
    uint quadsInGroup = meshGroupSize(span.count, groupBase);
    SetMeshOutputCounts(quadsInGroup * 4u, quadsInGroup * 2u);
    if (gtid >= quadsInGroup) return;
    VSOutput quadVerts[4];
    buildQuadOutputs(span, groupBase + gtid, quadVerts);
    uint vBase = gtid * 4u;
    [unroll] for (uint c = 0u; c < 4u; ++c) verts[vBase + c] = arkeVertexFromVS(quadVerts[c]);
    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}

[numthreads(kQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void MSMainArkeRadial(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload MeshSpan span,
                      out vertices ArkeRadialVertex verts[128], out indices uint3 tris[64]) {
    uint groupBase = meshGroupIndex(gid) * kQuadsPerGroup;
    uint quadsInGroup = meshGroupSize(span.count, groupBase);
    SetMeshOutputCounts(quadsInGroup * 4u, quadsInGroup * 2u);
    if (gtid >= quadsInGroup) return;
    VSOutput quadVerts[4];
    buildQuadOutputs(span, groupBase + gtid, quadVerts);
    uint vBase = gtid * 4u;
    [unroll] for (uint c = 0u; c < 4u; ++c) {
        ArkeVertex v = arkeVertexFromVS(quadVerts[c]);
        ArkeRadialVertex r;
        r.position = v.position;
        r.tintAo = v.tintAo;
        r.uv = v.uv;
        r.data = v.data;
        r.radial = quadVerts[c].relativePosition.xz;
        verts[vBase + c] = r;
    }
    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}
