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
};

cbuffer DrawChannelConstants : register(b2) {
    uint channelIndex;
    uint metaBaseOffset;
    uint meshDrawId;
    uint meshQuadCount;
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
StructuredBuffer<uint2> drawMeta : register(t4);
Texture2D<float2> arkeJitter : register(t37);

struct VSOutput {
    float4 position : SV_Position;
    float3 relativePosition : TEXCOORD0;
    nointerpolation float3 normal : TEXCOORD1;
    float3 voxelPosition : TEXCOORD2;
    nointerpolation uint faceTexture : TEXCOORD3;
    nointerpolation uint styleFlags : TEXCOORD4;
    nointerpolation uint packedLightAndFace : TEXCOORD5;
    float ao : TEXCOORD6;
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

// WO-P10C: SM 6.5 Mesh Shader (32 quads = 128 verts, 64 tris per threadgroup).
// Each thread unpacks 1 CompactQuad & 1 GpuQuadStyle ONCE (4x fewer memory loads & ALU than VS)
// and emits all 4 vertices + 2 triangles directly to the rasterizer without an Index Buffer or IA!
[numthreads(32, 1, 1)]
[outputtopology("triangle")]
void MSMain(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID,
            out vertices VSOutput verts[128], out indices uint3 tris[64]) {
    uint groupBase = gid.x * 32u;
    uint quadsInGroup = (groupBase < meshQuadCount) ? min(32u, meshQuadCount - groupBase) : 0u;
    SetMeshOutputCounts(quadsInGroup * 4u, quadsInGroup * 2u);
    if (gtid >= quadsInGroup) return;

    uint2 meta = drawMeta[metaBaseOffset + meshDrawId];
    uint nodeSlot = meta.x;
    uint firstQuad = meta.y;
    GpuNodeRecord node = nodes[nodeSlot];
    uint nodeLod = uint(node.originBlockAndLod.w);
    float scale = float(1u << nodeLod);
    float3 originRel = float3(node.originBlockAndLod.xyz - cameraBlock.xyz) - cameraFrac.xyz;
    uint baseQuad = channelIndex == 0u ? node.channelOffsets.x :
                    channelIndex == 1u ? node.channelOffsets.y :
                    channelIndex == 2u ? node.channelOffsets.z :
                                         node.channelOffsets.w;
    uint quadIdx = baseQuad + firstQuad + groupBase + gtid;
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
    uint vBase = gtid * 4u;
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
        if (channelIndex == 1u && !model && (styleFlags & 1024u) && viewProjection[3][3] == 0.0 &&
            dot(o.normal, o.relativePosition) > 0.0) {
            o.position = float4(0, 0, -1, 1);
        }
        o.voxelPosition = model ? float3(modelUv, 0) : plant ? float3(cu, 1.0 - cv, 0) : local;
        if ((styleFlags & 262144u) != 0u) o.voxelPosition = local / scale;
        if ((styleFlags & 131072u) != 0u) {
            float3 torchUv = local / scale - cell - bMin;
            o.voxelPosition = torchUv + float3(7.0 / 16.0, 0, 7.0 / 16.0);
        }
        o.faceTexture = outFaceTexture;
        o.styleFlags = outStyleFlags;
        o.ao = (styleFlags & 1u) != 0u ? float((hi >> 20u) & 255u) : float(cornerAo) / 3.0;
        if (plant) o.ao = aux == 0u && !head ? 0.4 * (1.0 - cv) : 0.0;
        o.color = baseColor;
        if ((styleFlags & 64u) != 0u) {
            uint tint = style.faceTextures[cornerIdx == 3u ? 4u : cornerIdx];
            o.color.rgb = float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0;
        }
        o.packedLightAndFace = outPackedLightAndFace;
        verts[vBase + c] = o;
    }

    tris[gtid * 2u + 0u] = uint3(vBase + 0u, vBase + 1u, vBase + 2u);
    tris[gtid * 2u + 1u] = uint3(vBase + 2u, vBase + 1u, vBase + 3u);
}
