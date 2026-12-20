#include "terrain_fog.hlsli"

struct GpuNodeRecord {
    float4 originRelAndScale;
    float4 boundsMinAndLod;
    float4 boundsMaxAndErrorPxSq;
    uint4 channelOffsets;
    uint4 channelCounts;
    uint4 hierarchy;
    uint clusterIndex;
    uint stylePaletteBytes;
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

cbuffer DrawNodeConstants : register(b0) {
    uint nodeSlot;
    uint firstQuad;
};

cbuffer DrawChannelConstants : register(b2) {
    uint channelIndex;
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
    float4 cameraPhase; // camera world position modulo 1024 blocks
};

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
ByteAddressBuffer megaBuffer : register(t1);
StructuredBuffer<GpuQuadStyle> styleTable : register(t2);
StructuredBuffer<uint2> faceMeta : register(t3);
Texture2DArray<float4> faceAtlasPages[32] : register(t4);
Texture2D<float2> arkeJitter : register(t36);
Texture2D<float> arkeOcclusion : register(t37);
SamplerState pointWrap : register(s0);
SamplerState fastWrap : register(s1);
SamplerState aniso4Wrap : register(s2);
SamplerState aniso8Wrap : register(s3);

struct VSOutput {
    float4 position : SV_Position;
    float3 relativePosition : TEXCOORD0;
    nointerpolation float3 normal : TEXCOORD1;
    nointerpolation float2 light : TEXCOORD2;
    float3 voxelPosition : TEXCOORD3;
    nointerpolation uint faceTexture : TEXCOORD4;
    nointerpolation uint styleFlags : TEXCOORD5;
    float ao : TEXCOORD6;
    float viewDepth : TEXCOORD7;
    float3 worldPhase : TEXCOORD8;
    nointerpolation uint blockKey : TEXCOORD9;
    float4 color : COLOR;
};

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

static const uint kFlipOrder[4] = {1u, 3u, 0u, 2u};

struct QuadVertex {
    float4 position;
    float3 relativePosition;
    float3 normal;
    float2 light;
    float3 voxelPosition;
    uint faceTexture;
    uint styleFlags;
    uint blockKey;
    float ao;
    float3 worldPhase;
    float4 color;
};

QuadVertex buildQuadVertex(uint vertexId) {
    GpuNodeRecord node = nodes[nodeSlot];
    uint baseQuad = channelIndex == 0u ? node.channelOffsets.x :
                    channelIndex == 1u ? node.channelOffsets.y :
                    channelIndex == 2u ? node.channelOffsets.z :
                                         node.channelOffsets.w;
    uint quadIdx = baseQuad + firstQuad + (vertexId / 4u);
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
    if (node.stylePaletteBytes != 0u) styleId = megaBuffer.Load(node.stylePaletteBytes + 4u * styleId);
    uint ao0 = (hi >> 20u) & 3u;
    uint ao1 = (hi >> 22u) & 3u;
    uint ao2 = (hi >> 24u) & 3u;
    uint ao3 = (hi >> 26u) & 3u;
    uint aux = (hi >> 28u) & 15u;

    GpuQuadStyle style = styleTable[styleId];
    uint styleFlags = style.channelAndFlags >> 8u;

    bool flip = (ao0 + ao3) < (ao1 + ao2);
    uint cornerIdx = flip ? kFlipOrder[vertexId & 3u] : (vertexId & 3u);
    float cu = (cornerIdx & 1u) != 0u ? 1.0 : 0.0;
    float cv = (cornerIdx & 2u) != 0u ? 1.0 : 0.0;
    uint cornerAo = cornerIdx == 0u ? ao0 : cornerIdx == 1u ? ao1 : cornerIdx == 2u ? ao2 : ao3;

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
        bMax.y = 1.0 - float(aux) / (16.0 * node.originRelAndScale.w);
    } else if ((styleFlags & 1u) != 0u) {
        bMax.y = 1.0 - (1.0 - bMax.y) / node.originRelAndScale.w;
    }

    if ((styleFlags & 1u) != 0u) bMax.y -= float(style.channelAndFlags >> 20u) / node.originRelAndScale.w;
    float3 uAxis = kFaceU[face];
    float3 vAxis = kFaceV[face];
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
    bool plant = (styleFlags & 32u) != 0u;
    bool model = (styleFlags & 512u) != 0u;
    bool head = plant && face == 1u;
    float scale = node.originRelAndScale.w;
    local *= scale;
    if (plant) {
        float inset = (scale - 1.0) * 0.5;
        local = cell * scale + float3(inset, 0, inset)
              + float3(head ? 0.55 : cu, cv, head ? cu : face == 5u ? cu : 1.0 - cu);
    }
    uint modelCorner = cornerIdx ^ (aux & 1u);
    float2 modelUv = 0;
    float3 modelNormal = 0;
    if (model) {
        uint packedPosition = style.faceTextures[modelCorner];
        float3 offset = float3(packedPosition & 1023u, (packedPosition >> 10u) & 1023u, (packedPosition >> 20u) & 1023u) - 256.0;
        local = (cell + offset / 16.0) * scale;
        uint uv = (modelCorner < 2u ? style.boxMinMax : style.textureTintRgb) >> (16u*(modelCorner & 1u));
        modelUv = float2(uv & 255u, (uv >> 8u) & 255u) / 255.0;
        uint normal = style.faceTextures[4];
        modelNormal = (float3(normal & 255u, (normal >> 8u) & 255u, (normal >> 16u) & 255u) - 127.0)
                    * (aux != 0u ? -1.0 / 127.0 : 1.0 / 127.0);
    }

    QuadVertex output;
    output.relativePosition = local + node.originRelAndScale.xyz;
    // Node origins are integral. Wrap the origin before interpolation, never the individual corners.
    float3 origin = round(node.originRelAndScale.xyz + cameraPhase.xyz);
    output.worldPhase = local + (origin - 1024.0 * floor(origin / 1024.0));
    output.position = mul(float4(output.relativePosition, 1.0), viewProjection);
    if ((renderFlags & 1024u) != 0u) output.position.xy += arkeJitter.Load(int3(0, 0, 0)) * output.position.w;
    output.normal = model ? modelNormal : !plant ? kFaceNormal[face] : head ? float3(-1, 0, 0) :
        float3(face == 5u ? -0.70710678 : 0.70710678, 0, 0.70710678);
    output.light = float2(float(skyLight), float(blockLight)) / 15.0;
    if ((styleFlags & 16u) != 0u) output.light.y = max(output.light.y, float((styleFlags >> 12u) & 15u) / 15.0);
    output.voxelPosition = model ? float3(modelUv,0) : plant ? float3(cu, 1.0 - cv, 0) : local;
    if ((styleFlags & 262144u) != 0u) output.voxelPosition = local / scale; // Baked silhouette tiles per voxel.
    if ((styleFlags & 131072u) != 0u) {
        // The wall offset moves the torch within its voxel, but not within the authored sprite.
        float3 torchUv = local / scale - cell - bMin;
        output.voxelPosition = torchUv + float3(7.0 / 16.0, 0, 7.0 / 16.0);
    }
    output.faceTexture = style.faceTextures[model ? 5u : face];
    // Water uses a separate signed payload. For solids the high interpolator byte
    // is free, including for models whose tint word is occupied by packed UVs.
    uint materialId = (model ? style.faceTextures[4] : style.textureTintRgb) >> 24u;
    output.styleFlags = styleFlags | (materialId << 24u);
    output.blockKey = style.blockKey;
    output.ao = (styleFlags & 1u) != 0u ? float((hi >> 20u) & 255u) : float(cornerAo) / 3.0;
    if (plant) output.ao = aux == 0u && !head ? 0.4 * (1.0 - cv) : 0.0;
    output.color = float4((face == 3u) ? style.topColor.rgb : style.sideColor, style.topColor.a);
    if ((output.faceTexture & 65535u) != 0u) {
        uint tint = style.textureTintRgb;
        output.color.rgb = (output.faceTexture & (1u << 16u)) != 0u ?
            float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0 : 1.0;
    }
    if ((styleFlags & 64u) != 0u) {
        uint tint = style.faceTextures[cornerIdx == 3u ? 4u : cornerIdx];
        output.color.rgb = float3(tint & 255u, (tint >> 8u) & 255u, (tint >> 16u) & 255u) / 255.0;
    }
    return output;
}

VSOutput VSMain(uint vertexId : SV_VertexID) {
    QuadVertex v = buildQuadVertex(vertexId);
    VSOutput output;
    output.position = v.position;
    output.relativePosition = v.relativePosition;
    output.normal = v.normal;
    output.light = v.light;
    output.voxelPosition = v.voxelPosition;
    output.faceTexture = v.faceTexture;
    output.styleFlags = v.styleFlags;
    output.ao = v.ao;
    output.viewDepth = abs(v.position.w);
    output.worldPhase = v.worldPhase;
    output.blockKey = v.blockKey;
    output.color = v.color;
    return output;
}

float3 fromSrgb(float3 v) {
    return select(v <= 0.04045, v / 12.92, pow((v + 0.055) / 1.055, 2.4));
}

float3 toSrgb(float3 v) {
    v = max(0.0, v);
    return select(v <= 0.0031308, v * 12.92, 1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

float4 sampleFace(uint face, float2 uv, float2 dx, float2 dy, SamplerState filtering) {
    uint index = face - 1u;
    float3 coord = float3(uv, index & 2047u);
    if (index < 2048u) return faceAtlasPages[0].SampleGrad(filtering, coord, dx, dy);
    return faceAtlasPages[NonUniformResourceIndex(index >> 11u)].SampleGrad(filtering, coord, dx, dy);
}

float4 filteredFace(uint face, float2 uv, float2 dx, float2 dy, float footprint) {
    if (footprint <= 1.0) return sampleFace(face, uv, dx, dy, pointWrap);
    if ((renderFlags & 1u) != 0u) return sampleFace(face, uv, dx, dy, fastWrap);
    if ((renderFlags & 32u) != 0u) return sampleFace(face, uv, dx, dy, aniso8Wrap);
    return sampleFace(face, uv, dx, dy, aniso4Wrap);
}

// A packed Arke pixel holds one surface and one depth. Ordered coverage keeps
// the background color and depth in uncovered pixels, including the native sky.
float coverageThreshold(float2 position) {
    static const uint bayer[16] = {0,8,2,10, 12,4,14,6, 3,11,1,9, 15,7,13,5};
    uint2 xy = uint2(position) & 3u;
    return (float(bayer[4u*xy.y + xy.x]) + 0.5) / 16.0;
}

// Periodic, band-limited value noise. Integer periods divide the 1024-block world phase.
float terrainHash(int2 cell, uint period) {
    uint2 xy = uint2(cell) & (period - 1u);
    uint h = xy.x * 1597334677u ^ xy.y * 3812015801u;
    h = (h ^ (h >> 16u)) * 2246822519u;
    return float(h >> 8u) * (2.0 / 16777216.0) - 1.0;
}

float terrainNoise(float2 uv, uint period) {
    int2 cell = int2(floor(uv));
    float2 t = frac(uv);
    t = t * t * (3.0 - 2.0 * t);
    return lerp(lerp(terrainHash(cell, period), terrainHash(cell + int2(1,0), period), t.x),
                lerp(terrainHash(cell + int2(0,1), period), terrainHash(cell + 1, period), t.x), t.y);
}

float2 surfaceUV(float3 n, float3 p, uint styleFlags, uint faceTexture) {
    float2 uv = abs(n.y) > 0.5 ? float2(p.x, n.y > 0.0 ? p.z : -p.z) :
                abs(n.x) > 0.5 ? float2(n.x > 0.0 ? -p.z : p.z, -p.y) :
                                  float2(n.z > 0.0 ? p.x : -p.x, -p.y);
    if ((styleFlags & (32u | 512u)) != 0u) uv = p.xy;
    // 横放原木的贴图随轴向转 90 度，转数在面纹理字 29..30 位。
    uint turn = (faceTexture >> 29u) & 3u;
    if (turn == 1u) uv = float2(uv.y, 1.0 - uv.x);
    else if (turn == 2u) uv = float2(1.0 - uv.x, 1.0 - uv.y);
    else if (turn == 3u) uv = float2(1.0 - uv.y, uv.x);
    return uv;
}

float2 quadSurfaceUV(VSOutput input) {
    return surfaceUV(input.normal, input.voxelPosition, input.styleFlags, input.faceTexture);
}

struct FaceTexel {
    float4 value;
    float mip;
};

FaceTexel sampleFaceTexel(uint faceTexture, uint styleFlags, float2 uv, bool isCutout, bool isTranslucent) {
    uint face = faceTexture & 65535u;
    float2 dx = ddx(uv), dy = ddy(uv);
    float footprint = 16.0 * max(length(dx), length(dy));
    FaceTexel texel;
    texel.mip = clamp(log2(max(1.0, footprint)), 0.0, 4.0);
    bool terrain = !isCutout && !isTranslucent && (styleFlags & (1u | 32u)) == 0u;
    float bias = terrain ? exp2(-0.72 * smoothstep(1.3, 3.5, footprint)) : 1.0;
    dx *= bias;
    dy *= bias;
    float blend = 0.0;
    uint next = face;
    if ((faceTexture & (1u << 28u)) != 0u) {
        uint anim = faceMeta[face - 1u].x;
        uint count = max(1u, anim & 65535u);
        uint duration = max(1u, (anim >> 16u) & 32767u);
        uint frame = (animationTick / duration) % count;
        next = face + (frame + 1u) % count;
        face += frame;
        if ((anim >> 31u) != 0u && ((renderFlags & 2u) == 0u || (styleFlags & 1u) == 0u)) blend = float(animationTick % duration) / float(duration);
    }
    texel.value = filteredFace(face, uv, dx, dy, footprint);
    if (blend > 0.0) texel.value = lerp(texel.value, filteredFace(next, uv, dx, dy, footprint), blend);
    return texel;
}

FaceTexel sampleQuadFace(VSOutput input, bool isCutout, bool isTranslucent) {
    return sampleFaceTexel(input.faceTexture, input.styleFlags, quadSurfaceUV(input), isCutout, isTranslucent);
}

uint quadPlane(float3 normal, float3 voxelPosition) {
    return uint(max(0.0, floor(dot(abs(normal), voxelPosition) + 0.01)));
}

void clipFaceCutout(uint faceTexture, uint styleFlags, uint plane, float2 position, FaceTexel texel) {
    uint dense = faceMeta[(faceTexture & 65535u) - 1u].y;
    // Ease the grass cutoff with mip size while leaving gaps between distant blades.
    const bool grass = (styleFlags & 256u) != 0u;
    const float alphaRef = grass ? lerp(0.45, 0.25, saturate((texel.mip - 1.0) / 3.0)) : 0.35;
    // The paired leaf atlas marks transparent foliage. Preserve its filtered
    // coverage at a distance even when a whole sprite occupies one pixel.
    // Offset consecutive leaf planes so gaps don't line up through the whole canopy.
    float2 phase = float2(plane & 3u, (plane >> 2u) & 3u);
    float ref = dense != 0u ? lerp(alphaRef, coverageThreshold(position + phase), smoothstep(1.0, 3.0, texel.mip)) : alphaRef;
    clip(texel.value.a - ref);
}

void clipQuadCutout(VSOutput input, FaceTexel texel) {
    clipFaceCutout(input.faceTexture, input.styleFlags, quadPlane(input.normal, input.voxelPosition), input.position.xy, texel);
}

float faceAlpha(uint faceTexture, float alpha, float texelAlpha, bool isTranslucent) {
    // Textured glass has authored opacity (including opaque borders). The
    // material's flat-color alpha is only the fallback for a missing atlas face.
    if (isTranslucent && ((faceTexture & (1u << 19u)) != 0u)) return texelAlpha;
    if (isTranslucent || ((faceTexture & (1u << 19u)) != 0u)) return alpha * texelAlpha;
    return alpha;
}

float quadAlpha(VSOutput input, float alpha, float texelAlpha, bool isTranslucent) {
    return faceAlpha(input.faceTexture, alpha, texelAlpha, isTranslucent);
}

float4 sampleQuadAlbedo(VSOutput input, bool isCutout, bool isTranslucent, bool alphaClip) {
    float4 albedo = input.color;
    if ((input.faceTexture & 65535u) != 0u) {
        FaceTexel texel = sampleQuadFace(input, isCutout, isTranslucent);
        float4 tex = texel.value;
        bool maskedTint = (input.faceTexture & (1u << 17u)) != 0u;
        albedo.rgb = tex.rgb * lerp(1.0, input.color.rgb, maskedTint ? tex.a : 1.0);
        if ((input.faceTexture & (1u << 16u)) != 0u && (input.styleFlags & 1u) == 0u) {
            // Bedrock multiplies vegetation sprites and the (possibly masked) biome tint in sRGB.
            float3 tint = lerp(1.0, toSrgb(input.color.rgb), maskedTint ? tex.a : 1.0);
            albedo.rgb = fromSrgb(toSrgb(tex.rgb) * tint);
        }
        if (isCutout) clipQuadCutout(input, texel);
        albedo.a = quadAlpha(input, albedo.a, tex.a, isTranslucent);
    }
    if ((renderFlags & 128u) != 0u && (input.styleFlags & 65536u) != 0u) {
        float3 w = input.worldPhase;
        float2 broad = (w.xz + float2(w.y, -w.y)) / 32.0;
        float2 fine = float2(w.z + w.x, w.y - w.x) / 8.0;
        float2 broadWidth = fwidth(broad), fineWidth = fwidth(fine);
        float fade = smoothstep(120.0, 360.0, length(input.relativePosition));
        if (fade > 0.0) {
            float a = terrainNoise(broad, 32u) * saturate(1.0 - max(broadWidth.x, broadWidth.y));
            float b = terrainNoise(fine, 128u) * saturate(1.0 - max(fineWidth.x, fineWidth.y));
            albedo.rgb *= 1.0 + fade * (0.034 * a + 0.020 * b);
        }
    }
    if (alphaClip) clip(albedo.a - 0.5 / 255.0);
    return albedo;
}

float4 shadeQuad(VSOutput input, bool isCutout, bool isWater, bool isTranslucent, out float sunMask) {
    sunMask = 0.0;
    float4 albedo = sampleQuadAlbedo(input, isCutout, isTranslucent, isCutout || isWater || isTranslucent);
    float3 n = input.normal;

    float3 sunDir = sunAndSkyLight.xyz;
    float sun = saturate(dot(n, sunDir));
    float dirShade = dot(abs(n.xz), float2(0.42, 0.74)) + max(n.y, 0.0) + max(-n.y, 0.0) * 0.55;
    if ((input.styleFlags & 32u) != 0u) { dirShade = 1.0; sun = saturate(sunDir.y); }
    float hemi = 0.5 + 0.5 * n.y;
    float3 sky = lerp(float3(0.48, 0.52, 0.60), float3(0.60, 0.64, 0.70), hemi);
    if ((input.styleFlags & 32u) != 0u) sky = float3(0.60,0.64,0.70);
    float3 sunTintWeight = float3(0.33,0.30,0.25);
    float3 daylight = input.light.x * sunAndSkyLight.w *
        (sky + sunTintWeight * sun * step(0.0, sunDir.y));
    float rain = saturate(fogEndPadding.w);
    if ((renderFlags & 8u) != 0u && (skyLightColor.a > 0 || sunriseColor.a > 0)) {
        // Keep the engine's daylight intensity; use the measured sky for its chromaticity.
        float3 skyTint = skyLightColor.rgb / max(dot(skyLightColor.rgb, float3(0.2126,0.7152,0.0722)), 0.04);
        sky *= lerp(1.0, clamp(skyTint, 0.60, 1.45), 0.32 * skyLightColor.a);
        float twilight = (1.0 - smoothstep(0.03, 0.48, abs(sunDir.y))) * (1.0 - rain);
        float3 warm = sunriseColor.rgb / max(max(sunriseColor.r, sunriseColor.g), max(sunriseColor.b, 0.001));
        float3 sunTint = lerp(1.0, lerp(float3(1.0,0.62,0.34), warm, sunriseColor.a), twilight * 0.8);
        sunTintWeight = float3(0.38,0.35,0.30) * sunTint;
        sky *= lerp(0.88, 1.0, sun);
        daylight = input.light.x * sunAndSkyLight.w *
            (sky + sunTintWeight * sun * step(0.0, sunDir.y));
    }
    daylight *= lerp(1.0, float3(0.48,0.51,0.70), rain);
    float night = 1.0 - smoothstep(0.05, 0.28, sunAndSkyLight.w);
    float classicNight = fogEndPadding.z > 0.0 ? night : 0.0;
    float classicDay = fogEndPadding.z > 0.0 ? (1.0 - night) * sunAndSkyLight.w : 0.0;
    if (!isWater) daylight *= 1.0 - 0.14 * classicDay;
    // 树叶以前被强行拉向"无阴影"（0.45 权重），结果远景树冠永远是全亮、没有体积。
    // 现在只保留很弱的透光（0.12），阴影由下面的阴影环境光兜底，不会变死黑。
    if ((input.styleFlags & 2048u) != 0u)
        dirShade = lerp(dirShade, 1.0, 0.12 * classicDay * input.light.x);
    float lamp = input.light.y > 0.0 ? pow(input.light.y, lerp(2.4,1.5,classicNight)) : 0.0;
    float3 blockLight = lamp * lerp(float3(0.92,0.68,0.43),float3(1.02,0.87,0.66),classicNight);
    if (!isWater) blockLight *= 1.0 + 0.24 * classicNight * (1.0 - input.light.y * input.light.y);
    float3 moonTint = lerp(1.0, float3(0.82,0.92,1.38), night);
    // Match Classic's SDR night light on sky-lit terrain. Keep block light,
    // underground ambient and the deferred renderer on their own light curves.
    float skyGain = fogEndPadding.z > 0.0 ? 1.0 + 2.0 * night * input.light.x : 1.0;
    // Match the host's scene-referred HDR illumination before its tone mapping. Keep
    // the menu's radiance multiplier downstream and keep the exposure gain off local lamps.
    float irradiance = (renderFlags & 8u) != 0u && skyLightColor.a > 0
        ? lerp(1.45, 6.0, night) : 1.0;
    float3 skyLight = daylight * moonTint * skyGain * irradiance;
    float3 direct = lerp(max(skyLight,blockLight),skyLight + blockLight * (1.0 - saturate(skyLight)),classicNight);
    float3 ambient = moonTint * fogEndPadding.y * skyGain * lerp(1.0, irradiance, input.light.x);
    // 阴影里不能把环境光和方块光一起乘没：只有直射项吃 dirShade。
    // 阴影区保留 60% 环境光（通透的阴影），受光像素逐字节不变。
    float3 lighting = dirShade * (ambient + direct) + (1.0 - saturate(dirShade)) * ambient * 0.6;
    if (!isWater) lighting *= 1.0 - aoStrength * input.ao;
    float3 surface = albedo.rgb * lighting;
    // 远景缓存里的天空光/方块光可能整格为 0（导入或粗节点没有逐格亮度），
    // 掠射角再乘上去就是死黑剪影。给一个"天空色 × 反照率"的下限，
    // 只会抬暗部，不会压低亮部。
    if (!isWater) surface = max(surface, sky * albedo.rgb * 0.5 * (1.0 - saturate(aoStrength * input.ao)));
    // The Classic lightmap modulates display-space color. On open ground its
    // midnight/noon ratio is linear in the user's brightness setting.
    float3 moonlightRatio = lerp(float3(0.167,0.167,0.283),float3(0.468,0.468,0.710),displayBrightness);
    if (classicNight > 0.0 && !isWater) {
        float3 noonSky = (sky + float3(0.33,0.30,0.25) * ((input.styleFlags & 32u) != 0u ? 1.0 : saturate(n.y))) * 0.86;
        float3 noonSurface = albedo.rgb * dirShade * (0.18 + noonSky) * (1.0 - aoStrength * input.ao);
        float skylit = input.light.x * input.light.x;
        float3 moonlit = fromSrgb(toSrgb(noonSurface) * moonlightRatio) * skylit;
        float3 directLamp = albedo.rgb * dirShade * blockLight * (1.0 - aoStrength * input.ao);
        surface = lerp(surface, moonlit + directLamp * (1.0 - saturate(moonlit)), classicNight * skylit);
    }

    if ((input.styleFlags & 16u) != 0u)
        surface = max(surface, albedo.rgb * (float((input.styleFlags >> 12u) & 15u) / 15.0));

    float distanceBlocks = length(input.relativePosition);
    float fogRange = terrainFogRange(distanceBlocks, fogColorStart.w, fogEndPadding.x, (renderFlags & 16u) != 0u);
    float fog = terrainFogOpacity(fogRange);
    // 超出近水波纹范围后只保留低频表面，避免计算折射、反光和高光。
    const float cheapWaterStartBlocks = 2200.0;
    const float cheapWaterFullBlocks = 3000.0;
    float cheapWaterWeight = 0.0;
    float4 cheapWater = 0.0;
    if (isWater && n.y > 0.5 && distanceBlocks > cheapWaterStartBlocks) {
        cheapWaterWeight = smoothstep(cheapWaterStartBlocks, cheapWaterFullBlocks, distanceBlocks);
        float2 worldCell = floor(input.worldPhase.xz / 32.0);
        float noise = frac(dot(worldCell, float2(0.06711056, 0.00583715))) - 0.5;
        float3 baseTint = fogEndPadding.z > 0.0 ? float3(0.18, 0.68, 0.52) : float3(0.62, 0.82, 0.92);
        float3 rgb = lerp(surface * baseTint * (1.0 + 0.07 * noise), fogColorStart.rgb, fog);
        float alpha = max(albedo.a, 0.58);
        cheapWater = float4(rgb * alpha, alpha);
        // 这里以前是"到 3000 格直接 return"，会跳过后面的水体着色尾部
        // （法线/反射/雾/色调），于是恰好在 3000 格出现一条横贯视距的黑线。
        // 权重到 1 后 lerp 已经等价于结果，不需要提前返回。
    }
    if (isWater && (renderFlags & 2u) == 0u) {
        float3 eye = -input.relativePosition / max(length(input.relativePosition), 0.001);
        float3 waterNormal = n;
        bool ripples = (renderFlags & 64u) != 0u && n.y > 0.5;
        if (ripples) {
            float2 p = input.worldPhase.xz;
            float2 phase = float2(dot(p, float2(61, 23)), dot(p, float2(-29, 47))) / 1024.0;
            float2 band = saturate(1.0 - 2.0 * fwidth(phase));
            float time = float(animationTick & 4095u) / 4096.0;
            float2 wave = cos(6.2831853 * frac(phase + time * float2(37, -27))) * band;
            float fade = 1.0 - smoothstep(480.0, 2200.0, length(input.relativePosition));
            waterNormal = normalize(n + fade * float3(0.045 * wave.x - 0.022 * wave.y, 0, 0.018 * wave.x + 0.038 * wave.y));
        }
        float cosine = saturate(dot(waterNormal, eye));
        float fresnel = 0.02 + 0.98 * pow(1.0 - cosine, 5.0);
        // The biome value is a tint. At grazing angles the longer optical path
        // hides the bed; blending a fixed alpha over the sky bleaches deep water.
        surface *= (input.faceTexture & 65535u) != 0u ? float3(1.45, 0.75, 1.10) : float3(0.52, 0.27, 0.40);
        surface *= lerp(1.0, float3(1.22,1.03,1.24), night);
        float thickness = max(1.0, input.ao);
        // Snell's law bounds the length of the light path beneath a flat water
        // surface. Even at a grazing view the refracted ray can reach submerged leaves.
        float refractedCosine = sqrt(1.0 - (1.0 - cosine*cosine) * (1.0 / (1.333 * 1.333)));
        // Even one source block has a colored surface. A shallow pond
        // must not expose the dry bed, while deeper water retains seabed detail.
        bool classicWater = fogEndPadding.z > 0.0;
        float opticalDepth = classicWater ? 0.21 * thickness + 1.30 * exp2(-0.36 * (thickness - 1.0)) : 0.10 * thickness;
        float transmission = pow(max(0.001, 1.0 - albedo.a), opticalDepth / refractedCosine);
        albedo.a = 1.0 - transmission;
        // Classic blends into its more saturated native water at the near range.
        float farWater = fogEndPadding.z > 0 ? smoothstep(0.8, 1.8,
            length(input.relativePosition.xz) / fogEndPadding.z) : 1.0;
        if (classicWater) {
            float3 tint = lerp(float3(0.13,0.98,0.68),float3(0.20,0.98,0.70),farWater);
            surface *= tint * lerp(1.0,1.35,night);
            // The reference night water retains a small red component even away from lamp light.
            surface.r += classicNight * 0.005 * surface.b;
            // Keep local lamps visible through the biome tint at night.
            surface += night * albedo.rgb * dirShade * blockLight * (1.0 - tint);
            float3 waterGain = moonlightRatio / float3(0.3175,0.3175,0.4965);
            if (waterGain.b > 1.0) waterGain.b = lerp(1.0,waterGain.b,0.7);
            surface = lerp(surface,fromSrgb(toSrgb(surface) * waterGain),classicNight * input.light.x * (1.0 - lamp));
        }
        float reflectionStrength = classicWater ? lerp(0.002, lerp(0.018,0.005,classicDay), farWater) : 0.075;
        surface = lerp(surface, reflectionSky.rgb, reflectionStrength * fresnel);
        if (ripples) {
            float glint = pow(saturate(dot(reflect(-sunDir, waterNormal), eye)), 44.0);
            glint *= smoothstep(0.0, 0.20, sunDir.y) * input.light.x * sunAndSkyLight.w * (1.0 - rain) * (1.0 - rain);
            surface += float3(0.12, 0.105, 0.085) * glint;
        }
    } else if (!isWater && (renderFlags & 4u) == 0u) {
        float distanceWeight = smoothstep(max(240.0, fogColorStart.w), max(1024.0, 2.0 * fogColorStart.w), length(input.relativePosition));
        float aerial = 0.011 * distanceWeight * ((renderFlags & 16u) != 0u ? fogRange : 1.0);
        surface *= 1.0 + 0.10 * distanceWeight * sunAndSkyLight.w;
        surface = lerp(surface, fogColorStart.rgb,
                       1.0 - (1.0 - aerial) * exp2(-0.36 * fogRange));
    }
    float3 rgb = lerp(surface, fogColorStart.rgb, fog);
#ifdef WRITE_SUN_MASK
    if (!isWater && !isTranslucent) {
        // Derive the direct share from this material's lighting before compositing.
        // Preserve the hemisphere, block light, emission floor and fog radiance.
        float3 sunPart = input.light.x * sunAndSkyLight.w * sunTintWeight * sun *
            lerp(1.0, float3(0.48,0.51,0.70), rain) * (1.0 - 0.14 * classicDay) * moonTint * skyGain * irradiance;
        float3 removable = min(sunPart, max(skyLight - blockLight, 0.0)) * albedo.rgb *
            dirShade * (1.0 - aoStrength * input.ao) * (1.0 - classicNight) * (1.0 - fog);
        float emission = (input.styleFlags & 16u) != 0u ? float((input.styleFlags >> 12u) & 15u) / 15.0 : 0.0;
        float3 share = min(removable, max(rgb - albedo.rgb * emission, 0.0)) / max(rgb, 1e-5);
        // A black albedo channel contributes no radiance to protect.
        share = select(rgb > 1e-5, share, 1.0);
        float fraction = saturate(min(share.r, min(share.g, share.b)));
        // Code 1 still casts shadows even if this receiver has no direct sun.
        sunMask = (1.0 + 254.0 * min(0.42, fraction)) / 255.0;
    }
#endif
    return lerp(float4(rgb * albedo.a, albedo.a), cheapWater, cheapWaterWeight);
}

struct TerrainOutput {
    float4 color : SV_Target0;
#ifdef WRITE_SUN_MASK
    float sunMask : SV_Target1;
#endif
};

TerrainOutput terrainOutput(VSOutput input, bool cutout, bool water) {
    TerrainOutput output;
    float mask;
    output.color = shadeQuad(input, cutout, water, false, mask);
#ifdef WRITE_SUN_MASK
    output.sunMask = mask;
#endif
    return output;
}

TerrainOutput PSOpaque(VSOutput input) { return terrainOutput(input, false, false); }

TerrainOutput PSCutout(VSOutput input, bool front : SV_IsFrontFace) {
    if (!front && (input.styleFlags & 1024u) != 0u) input.normal = -input.normal;
    return terrainOutput(input, true, false);
}

TerrainOutput PSWater(VSOutput input) { return terrainOutput(input, false, true); }

struct TranslucentOutput {
    float4 color : SV_Target0;
    float depth : SV_Target1;
};

TranslucentOutput PSTranslucent(VSOutput input) {
    TranslucentOutput o;
    float unusedMask;
    o.color = shadeQuad(input, false, false, true, unusedMask);
    o.depth = input.position.z;
    return o;
}

// ArkeShaderpack RGBA32F export ABI (matches docs/ARKE_SHADERPACK.md & lod_opaque.hlsl bit-for-bit).
void clipShaderpackRadius(float2 relativeXZ) {
    // A coarse page can span thousands of blocks past the streamable disk.
    if (shaderpackRadius > 0.0) clip(shaderpackRadius * shaderpackRadius - dot(relativeXZ, relativeXZ));
}

float4 packShaderpackSurface(VSOutput input, bool isCutout, bool alphaPass) {
    bool isTranslucent = alphaPass && (input.styleFlags & 4u) != 0u;
    float4 albedo = sampleQuadAlbedo(input, isCutout, isTranslucent, alphaPass);
    bool dual = (renderFlags & 512u) != 0u;
    if (isTranslucent && !dual) clip(albedo.a - coverageThreshold(input.position.xy));
    if (isTranslucent && dual) clip(albedo.a - 0.5 / 255.0);
    bool water = (input.styleFlags & 1u) != 0u;
    if (dual && water) albedo = input.color;
    uint3 rgb = uint3(round(saturate(toSrgb(albedo.rgb)) * 255.0));
    float3 n = normalize(input.normal);
    float2 oct = n.xy / max(dot(abs(n), 1.0.xxx), 1e-6);
    if (n.z < 0.0) {
        oct = (1.0 - abs(oct.yx)) * select(oct >= 0.0, 1.0, -1.0);
    }
    uint2 normalEnc = uint2(round(saturate(oct * 0.5 + 0.5) * 255.0));
    uint2 lightEnc = uint2(round(saturate(input.light) * 15.0));
    uint material = (input.styleFlags & 16u) != 0u ? 3u :
                    (input.styleFlags & 2048u) != 0u ? 4u :
                    (isCutout || ((input.styleFlags & 2u) != 0u) || ((input.faceTexture & (1u << 18u)) != 0u)) ? 1u : 0u;
    if ((renderFlags & 256u) != 0u) material = input.styleFlags >> 24u;
    uint coverage = uint(round(saturate(albedo.a) * 255.0));
    // Default strength exports the original AO byte. Only the blue word's high byte is scaled.
    uint occlusion = uint(round(saturate(input.ao * (aoStrength / 0.58)) * 255.0));
    uint surface = material | (coverage << 8u) | (occlusion << 16u);
    if (dual) {
        // A: mask, AO, flags (bit 0 = cutout). B: mask, alpha, flags (bit 1 = water).
        surface = water ? 1u | (coverage << 8u) | (2u << 16u) :
                  isTranslucent ? material | (coverage << 8u) :
                  material | (occlusion << 8u) | (uint(isCutout) << 16u);
    }
    return float4(
        float(rgb.x | (rgb.y << 8u) | (rgb.z << 16u)),
        float(normalEnc.x | (normalEnc.y << 8u) | (lightEnc.x << 16u) | (lightEnc.y << 20u)),
        float(surface),
        input.viewDepth);
}

float4 PSShaderpackOpaque(VSOutput input) : SV_Target0 {
    return packShaderpackSurface(input, false, false);
}

float4 PSShaderpackEdge(VSOutput input) : SV_Target0 {
    clipShaderpackRadius(input.relativePosition.xz);
    return packShaderpackSurface(input, false, true);
}

float4 PSShaderpackCutout(VSOutput input, bool front : SV_IsFrontFace) : SV_Target0 {
    if (!front && (input.styleFlags & 1024u) != 0u) input.normal = -input.normal;
    clipShaderpackRadius(input.relativePosition.xz);
    return packShaderpackSurface(input, true, true);
}

struct ArkeOutput {
    uint4 surface : SV_Target0;
    float depth : SV_Target1;
};

struct ArkeOpaqueOutput {
    uint4 surface : SV_Target0;
    float depth : SV_Target1;
    float nearest : SV_Target2;
};

uint arkeFace(float3 n) {
    float3 a = abs(n);
    if (a.y >= a.x && a.y >= a.z) return n.y < 0.0 ? 0u : 1u;
    if (a.z >= a.x) return n.z < 0.0 ? 2u : 3u;
    return n.x < 0.0 ? 4u : 5u;
}

uint arkeColor(float4 c) {
    uint4 b = uint4(round(saturate(c) * 255.0));
    return b.x | (b.y << 8u) | (b.z << 16u) | (b.w << 24u);
}

struct ArkeAlbedo {
    float4 colour;
    float3 tint;
};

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

ArkeVertex arkeVertex(QuadVertex v) {
    float3 normal = v.normal;
    if ((v.styleFlags & 1024u) != 0u && dot(normal, v.relativePosition) > 0.0) normal = -normal;
    uint2 light = uint2(round(saturate(v.light) * 15.0));
    ArkeVertex output;
    output.position = v.position;
    output.tintAo = float4(v.color.rgb, v.ao);
    output.uv = surfaceUV(normal, v.voxelPosition, v.styleFlags, v.faceTexture);
    output.data = uint4(v.faceTexture,
        (v.styleFlags & 0xFFFFFFu) | ((quadPlane(normal, v.voxelPosition) & 15u) << 24u),
        (v.blockKey & 65535u) | (arkeFace(normalize(normal)) << 16u) | (light.y << 20u) | (light.x << 24u),
        asuint(v.color.a));
    return output;
}

ArkeVertex VSArke(uint vertexId : SV_VertexID) {
    return arkeVertex(buildQuadVertex(vertexId));
}

ArkeRadialVertex VSArkeRadial(uint vertexId : SV_VertexID) {
    QuadVertex quad = buildQuadVertex(vertexId);
    ArkeVertex v = arkeVertex(quad);
    ArkeRadialVertex output;
    output.position = v.position;
    output.tintAo = v.tintAo;
    output.uv = v.uv;
    output.data = v.data;
    output.radial = quad.relativePosition.xz;
    return output;
}

ArkeVertex withoutRadius(ArkeRadialVertex input) {
    ArkeVertex output;
    output.position = input.position;
    output.tintAo = input.tintAo;
    output.uv = input.uv;
    output.data = input.data;
    return output;
}

ArkeAlbedo arkeAlbedo(ArkeVertex input, uint styleFlags, float alpha, bool isCutout, bool isTranslucent, bool alphaClip) {
    uint faceTexture = input.data.x;
    ArkeAlbedo albedo;
    albedo.colour = float4(input.tintAo.rgb, alpha);
    albedo.tint = 1.0;
    if ((faceTexture & 65535u) != 0u) {
        FaceTexel texel = sampleFaceTexel(faceTexture, styleFlags, input.uv, isCutout, isTranslucent);
        float3 tint = 1.0;
        [branch] if (any(input.tintAo.rgb != 1.0)) tint = toSrgb(input.tintAo.rgb);
        if ((faceTexture & (1u << 17u)) != 0u) {
            albedo.colour.rgb = texel.value.rgb * lerp(1.0, tint, texel.value.a);
        } else {
            albedo.colour.rgb = texel.value.rgb;
            albedo.tint = tint;
        }
        if (isCutout) clipFaceCutout(faceTexture, styleFlags, (input.data.y >> 24u) & 15u, input.position.xy, texel);
        albedo.colour.a = faceAlpha(faceTexture, albedo.colour.a, texel.value.a, isTranslucent);
    } else {
        albedo.colour.rgb = toSrgb(albedo.colour.rgb);
    }
    if (alphaClip) clip(albedo.colour.a - 0.5 / 255.0);
    return albedo;
}

ArkeOutput arkeSurface(ArkeVertex input, bool isCutout, bool alphaPass) {
    uint styleFlags = input.data.y & 0xFFFFFFu;
    float alpha = asfloat(input.data.w);
    bool water = (styleFlags & 1u) != 0u;
    bool isTranslucent = alphaPass && (styleFlags & 4u) != 0u;
    float4 sampled;
    float4 tint = 1.0;
    if (water) {
        float3 color = saturate(toSrgb(input.tintAo.rgb));
        float value = max(color.r, max(color.g, color.b));
        sampled = float4(value.xxx, alpha);
        tint = float4(color / max(value, 1.0 / 255.0), 1.0);
    } else {
        ArkeAlbedo albedo = arkeAlbedo(input, styleFlags, alpha, isCutout, isTranslucent, alphaPass);
        float shade = pow(saturate(1.0 - aoStrength * input.tintAo.a), 1.0 / 2.2);
        sampled = float4(saturate(albedo.colour.rgb) * shade, isTranslucent ? albedo.colour.a : 1.0);
        tint = float4(albedo.tint, 1.0);
    }
    uint2 uvBits = uint2(round(frac(input.uv) * 65535.0));
    ArkeOutput output;
    output.surface = uint4(arkeColor(sampled), arkeColor(tint), input.data.z, uvBits.x | (uvBits.y << 16u));
    output.depth = 1.0 - input.position.z;
    return output;
}

ArkeOpaqueOutput arkeOpaque(ArkeOutput surface) {
    ArkeOpaqueOutput output;
    output.surface = surface.surface;
    output.depth = surface.depth;
    output.nearest = surface.depth;
    return output;
}

ArkeOpaqueOutput PSArkeOpaque(ArkeVertex input) {
    return arkeOpaque(arkeSurface(input, false, false));
}

ArkeOpaqueOutput PSArkeCutout(ArkeRadialVertex input) {
    clipShaderpackRadius(input.radial);
    return arkeOpaque(arkeSurface(withoutRadius(input), true, true));
}

ArkeOpaqueOutput PSArkeEdge(ArkeRadialVertex input) {
    clipShaderpackRadius(input.radial);
    return arkeOpaque(arkeSurface(withoutRadius(input), false, true));
}

ArkeOutput PSArkeAlpha(ArkeRadialVertex input) {
    clipShaderpackRadius(input.radial);
    return arkeSurface(withoutRadius(input), false, true);
}

float4 VSArkeOcclusion(uint vertexId : SV_VertexID) : SV_Position {
    float2 corner = float2((vertexId << 1u) & 2u, vertexId & 2u);
    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 1.0, 1.0);
}

void PSArkeOcclusion(float4 position : SV_Position) {
    if (arkeOcclusion.Load(int3(position.xy, 0)) != 0.0) discard;
}

// Only blue is written (D3D12_COLOR_WRITE_ENABLE_BLUE) so the submerged bed's R/G/A survive.
float4 PSShaderpackWater(VSOutput input) : SV_Target0 {
    clipShaderpackRadius(input.relativePosition.xz);
    float3 tint = saturate(toSrgb(input.color.rgb));
    uint3 rgb = uint3(round(tint * float3(7.0, 15.0, 7.0)));
    uint tint10 = rgb.x | (rgb.y << 3u) | (rgb.z << 7u);
    uint distance = uint(clamp(round(2.0 * input.viewDepth), 1.0, 16383.0));
    uint word = (distance << 10u) | tint10;
    // Nearby samples have enough fractional precision to carry skylight alongside full tint.
    uint bins = 1u << min(5u, 23u - uint(firstbithigh(word)));
    if (bins < 8u) {
        // Far depths leave too few fractional bits. Use one low tint bit per channel for surface sky.
        uint3 coarse = uint3(round(tint * float3(3.0, 7.0, 3.0)));
        uint sky = uint(round(saturate(input.light.x) * 7.0));
        word = (distance << 10u) | (coarse.x << 1u) | (coarse.y << 4u) | (coarse.z << 8u)
            | (sky & 1u) | ((sky & 2u) << 2u) | ((sky & 4u) << 5u);
    }
    // Limit fractions to [0, 0.5) so older readers may round or truncate the packed word.
    float fraction = bins >= 8u ? (1.0 + round(saturate(input.light.x) * float(bins / 2u - 2u))) / float(bins) : 0.0;
    return float4(0.0, 0.0, -(float(word) + fraction), 0.0);
}
