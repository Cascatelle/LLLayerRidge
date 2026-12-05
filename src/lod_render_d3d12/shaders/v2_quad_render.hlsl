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
};

StructuredBuffer<GpuNodeRecord> nodes : register(t0);
ByteAddressBuffer megaBuffer : register(t1);
StructuredBuffer<GpuQuadStyle> styleTable : register(t2);
ByteAddressBuffer faceAtlas : register(t3);

struct VSOutput {
    float4 position : SV_Position;
    float3 relativePosition : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 light : TEXCOORD2;
    float3 voxelPosition : TEXCOORD3;
    nointerpolation uint faceTexture : TEXCOORD4;
    nointerpolation uint styleFlags : TEXCOORD5;
    float ao : TEXCOORD6;
    float viewDepth : TEXCOORD7;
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

static const uint kNormalOrder[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
static const uint kFlipOrder[6]   = { 0u, 1u, 3u, 0u, 3u, 2u };

VSOutput VSMain(uint vertexId : SV_VertexID) {
    GpuNodeRecord node = nodes[nodeSlot];
    uint baseQuad = channelIndex == 0u ? node.channelOffsets.x :
                    channelIndex == 1u ? node.channelOffsets.y :
                    channelIndex == 2u ? node.channelOffsets.z :
                                         node.channelOffsets.w;
    uint quadIdx = baseQuad + firstQuad + (vertexId / 6u);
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
    uint cornerIdx = flip ? kFlipOrder[vertexId % 6u] : kNormalOrder[vertexId % 6u];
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

    VSOutput output;
    output.relativePosition = local + node.originRelAndScale.xyz;
    output.position = mul(float4(output.relativePosition, 1.0), viewProjection);
    output.normal = model ? modelNormal : !plant ? kFaceNormal[face] : head ? float3(-1, 0, 0) :
        float3(face == 5u ? -0.70710678 : 0.70710678, 0, 0.70710678);
    output.light = float2(float(skyLight), float(blockLight)) / 15.0;
    if ((styleFlags & 16u) != 0u) output.light.y = max(output.light.y, float((styleFlags >> 12u) & 15u) / 15.0);
    output.voxelPosition = model ? float3(modelUv,0) : plant ? float3(cu, 1.0 - cv, 0) : local;
    output.faceTexture = style.faceTextures[model ? 5u : face];
    output.styleFlags = styleFlags;
    output.ao = (styleFlags & 1u) != 0u ? float((hi >> 20u) & 255u) : float(cornerAo) / 3.0;
    output.viewDepth = abs(output.position.w);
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

static const uint kFaceStride = 343u;

float3 fromSrgb(float3 v) {
    return select(v <= 0.04045, v / 12.92, pow((v + 0.055) / 1.055, 2.4));
}

float3 toSrgb(float3 v) {
    v = max(0.0, v);
    return select(v <= 0.0031308, v * 12.92, 1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

float4 sampleAtlasTexel(uint face, int2 pixel, uint level) {
    uint width = 16u >> level;
    uint offset = (1024u - 4u * width * width) / 3u;
    uint2 p = uint2(pixel) & (width - 1u);
    uint packed = faceAtlas.Load(4u * ((face - 1u) * kFaceStride + 2u + offset + p.y * width + p.x));
    float4 texel = float4(packed & 255u, (packed >> 8u) & 255u, (packed >> 16u) & 255u, packed >> 24u) / 255.0;
    texel.rgb = fromSrgb(texel.rgb);
    return texel;
}

float4 sampleAtlasLevel(uint face, float2 uv, uint level, float smoothness) {
    float2 pos = frac(uv) * float(16u >> level);
    if (smoothness <= 0.0 || level == 4u)
        return sampleAtlasTexel(face, int2(pos), level);
    int2 corner = int2(floor(pos - 0.5));
    float2 f = frac(pos - 0.5);
    // Preserve the pixel art under magnification and filter continuously as it recedes.
    f = lerp(step(0.5, f), f, smoothness);
    float4 top = lerp(sampleAtlasTexel(face, corner, level),
                      sampleAtlasTexel(face, corner + int2(1, 0), level), f.x);
    float4 bottom = lerp(sampleAtlasTexel(face, corner + int2(0, 1), level),
                         sampleAtlasTexel(face, corner + int2(1, 1), level), f.x);
    return lerp(top, bottom, f.y);
}

float4 sampleAtlasTrilinear(uint face, float2 uv, float mip) {
    uint lo = uint(mip);
    float4 base = sampleAtlasLevel(face, uv, lo, saturate(mip));
    float blend = frac(mip);
    if (blend > 0.0)
        base = lerp(base, sampleAtlasLevel(face, uv, lo + 1u, 1.0), blend);
    return base;
}

// A packed Arke pixel holds one surface and one depth. Ordered coverage keeps
// the background color and depth in uncovered pixels, including the native sky.
float coverageThreshold(float2 position) {
    static const uint bayer[16] = {0,8,2,10, 12,4,14,6, 3,11,1,9, 15,7,13,5};
    uint2 xy = uint2(position) & 3u;
    return (float(bayer[4u*xy.y + xy.x]) + 0.5) / 16.0;
}

float4 sampleQuadAlbedo(VSOutput input, bool isCutout, bool isTranslucent) {
    float4 albedo = input.color;
    float3 n = input.normal;
    float3 p = input.voxelPosition;
    float2 uv = abs(n.y) > 0.5 ? float2(p.x, n.y > 0.0 ? p.z : -p.z) :
                abs(n.x) > 0.5 ? float2(n.x > 0.0 ? -p.z : p.z, -p.y) :
                                  float2(n.z > 0.0 ? p.x : -p.x, -p.y);
    if ((input.styleFlags & (32u | 512u)) != 0u) uv = p.xy;
    uint face = input.faceTexture & 65535u;
    if (face != 0u) {
        float2 dx = ddx(uv) * 16.0;
        float2 dy = ddy(uv) * 16.0;
        float2 major = dot(dx, dx) > dot(dy, dy) ? dx : dy;
        float footprint = max(1.0, length(major));
        float minor = max(1.0, abs(dx.x * dy.y - dx.y * dy.x) / footprint);
        bool terrain = !isCutout && !isTranslucent && (input.styleFlags & (1u | 32u)) == 0u;
        bool twoTaps = (renderFlags & 1u) == 0u && terrain && (input.faceTexture & (1u << 28u)) == 0u && footprint > 2.0 * minor && minor < 16.0 && footprint < 32.0;
        float mip = log2(twoTaps ? max(minor, footprint * 0.5) : footprint);
        if (terrain) mip -= 0.72 * smoothstep(1.3, 3.5, footprint);
        mip = clamp(mip, 0.0, 4.0);
        uint dense = isCutout ? faceAtlas.Load(((face - 1u) * kFaceStride + 1u) * 4u) : 0u;
        float blend = 0.0;
        uint next = face;
        if ((input.faceTexture & (1u << 28u)) != 0u) {
            uint anim = faceAtlas.Load((face - 1u) * kFaceStride * 4u);
            uint count = max(1u, anim & 65535u);
            uint duration = max(1u, (anim >> 16u) & 32767u);
            uint frame = (animationTick / duration) % count;
            next = face + (frame + 1u) % count;
            face += frame;
            if ((anim >> 31u) != 0u && ((renderFlags & 2u) == 0u || (input.styleFlags & 1u) == 0u)) blend = float(animationTick % duration) / float(duration);
        }
        float2 offset = twoTaps ? major / 64.0 : 0.0;
        float4 tex = sampleAtlasTrilinear(face, uv - offset, mip);
        if (twoTaps) tex = 0.5 * (tex + sampleAtlasTrilinear(face, uv + offset, mip));
        if (blend > 0.0) tex = lerp(tex, sampleAtlasTrilinear(next, uv, mip), blend);
        bool maskedTint = (input.faceTexture & (1u << 17u)) != 0u;
        albedo.rgb = tex.rgb * lerp(1.0, input.color.rgb, maskedTint ? tex.a : 1.0);
        if ((input.styleFlags & 2048u) != 0u) {
            // The native terrain pass multiplies the leaf sprite and biome tint before sRGB decoding.
            float3 tint = lerp(1.0, toSrgb(input.color.rgb), maskedTint ? tex.a : 1.0);
            albedo.rgb = fromSrgb(toSrgb(tex.rgb) * tint);
        }
        if (isCutout) {
            // 草叶缩成少量像素时，mip 平均透明度会吞掉整株；近处保持原阈值。
            const bool grass = (input.styleFlags & 256u) != 0u;
            const float alphaRef = grass ? lerp(0.35, 0.10, saturate((mip - 1.0) / 3.0)) : 0.35;
            // The paired leaf atlas marks transparent foliage. Preserve its filtered
            // coverage at a distance even when a whole sprite occupies one pixel.
            // Offset consecutive leaf planes so gaps don't line up through the whole canopy.
            uint plane = uint(max(0.0, floor(dot(abs(n), p) + 0.01)));
            float2 phase = float2(plane & 3u, (plane >> 2u) & 3u);
            float ref = dense != 0u ? lerp(alphaRef, coverageThreshold(input.position.xy + phase), smoothstep(1.0, 3.0, mip)) : alphaRef;
            clip(tex.a - ref);
        }
        // Textured glass has authored opacity (including opaque borders). The
        // material's flat-color alpha is only the fallback for a missing atlas face.
        if (isTranslucent && ((input.faceTexture & (1u << 19u)) != 0u)) {
            albedo.a = tex.a;
        } else if (isTranslucent || ((input.faceTexture & (1u << 19u)) != 0u)) {
            albedo.a *= tex.a;
        }
    }
    clip(albedo.a - 0.5 / 255.0);
    return albedo;
}

float4 shadeQuad(VSOutput input, bool isCutout, bool isWater, bool isTranslucent) {
    float4 albedo = sampleQuadAlbedo(input, isCutout, isTranslucent);
    float3 n = input.normal;

    float3 sunDir = normalize(sunAndSkyLight.xyz);
    float sun = saturate(dot(n, sunDir));
    float dirShade = dot(abs(n.xz), float2(0.42, 0.74)) + max(n.y, 0.0) + max(-n.y, 0.0) * 0.55;
    if ((input.styleFlags & 32u) != 0u) { dirShade = 1.0; sun = saturate(sunDir.y); }
    float hemi = 0.5 + 0.5 * n.y;
    float3 sky = lerp(float3(0.48, 0.52, 0.60), float3(0.60, 0.64, 0.70), hemi);
    float3 daylight = input.light.x * sunAndSkyLight.w * (sky + float3(0.33, 0.30, 0.25) * sun * step(0.0, sunDir.y));
    if (isWater && fogEndPadding.z > 0.0) daylight *= lerp(1.0, float3(0.48,0.51,0.70), saturate(fogEndPadding.w));
    float3 blockLight = pow(input.light.y, 2.0) * float3(0.96, 0.76, 0.52);
    float3 lighting = dirShade * (fogEndPadding.y + max(daylight, blockLight));
    if (!isWater) {
        lighting *= 1.0 - aoStrength * input.ao;
    }

    float3 surface = albedo.rgb * lighting;
    if ((input.styleFlags & 16u) != 0u)
        surface = max(surface, albedo.rgb * (float((input.styleFlags >> 12u) & 15u) / 15.0));
    if (isWater && (renderFlags & 2u) == 0u) {
        float dist = max(length(input.relativePosition), 0.001);
        float cosine = saturate(dot(n, -input.relativePosition / dist));
        float fresnel = 0.02 + 0.98 * pow(1.0 - cosine, 5.0);
        bool classic = fogEndPadding.z > 0.0;
        float thickness = max(1.0, input.ao);
        float refractedCosine = sqrt(1.0 - (1.0 - cosine*cosine) / (1.333*1.333));
        float opticalDepth = classic ? 0.21 * thickness + 1.30 * exp2(-0.36 * (thickness - 1.0)) : 0.10 * thickness;
        albedo.a = 1.0 - pow(max(0.001, 1.0 - albedo.a), opticalDepth / refractedCosine);
        // A deep column loses the bed contribution, but still reflects the sky at the air/water interface.
        float reflectionStrength = 0.075;
        if (classic) {
            float rain = saturate(fogEndPadding.w);
            float farWeight = smoothstep(0.8, 1.8, length(input.relativePosition.xz) / fogEndPadding.z);
            float3 tint = lerp(float3(0.13,0.98,0.68), float3(0.20,0.98,0.70), farWeight);
            float3 clearGain = (input.faceTexture & 65535u) != 0u ? float3(1.45,0.75,1.10) : float3(0.52,0.27,0.40);
            surface *= lerp(clearGain * tint, 0.80, rain);
            reflectionStrength = lerp(0.005, 1.0, rain);
        }
        surface = lerp(surface, reflectionSky, reflectionStrength * fresnel);
    }

    float fogRange = saturate((length(input.relativePosition) - fogColorStart.w) /
                              max(fogEndPadding.x - fogColorStart.w, 0.001));
    float fog = 1.0 - exp2(-5.5 * fogRange * fogRange);
    float3 rgb = lerp(surface, fogColorStart.rgb, fog);
    return float4(rgb * albedo.a, albedo.a);
}

float4 PSOpaque(VSOutput input) : SV_Target0 {
    return shadeQuad(input, false, false, false);
}

float4 PSCutout(VSOutput input, bool front : SV_IsFrontFace) : SV_Target0 {
    if (!front && (input.styleFlags & 1024u) != 0u) discard;
    return shadeQuad(input, true, false, false);
}

float4 PSWater(VSOutput input) : SV_Target0 {
    return shadeQuad(input, false, true, false);
}

struct TranslucentOutput {
    float4 color : SV_Target0;
    float depth : SV_Target1;
};

TranslucentOutput PSTranslucent(VSOutput input) {
    TranslucentOutput o;
    o.color = shadeQuad(input, false, false, true);
    o.depth = input.position.z;
    return o;
}

// ArkeShaderpack RGBA32F export ABI (matches docs/ARKE_SHADERPACK.md & lod_opaque.hlsl bit-for-bit).
void clipShaderpackRadius(float2 relativeXZ) {
    // A coarse page can span thousands of blocks past the streamable disk.
    if (shaderpackRadius > 0.0) clip(shaderpackRadius * shaderpackRadius - dot(relativeXZ, relativeXZ));
}

float4 packShaderpackSurface(VSOutput input, bool isCutout) {
    clipShaderpackRadius(input.relativePosition.xz);
    bool isTranslucent = (input.styleFlags & 4u) != 0u;
    float4 albedo = sampleQuadAlbedo(input, isCutout, isTranslucent);
    if (isTranslucent) clip(albedo.a - coverageThreshold(input.position.xy));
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
    uint coverage = uint(round(saturate(albedo.a) * 255.0));
    uint occlusion = uint(round(saturate(input.ao) * 255.0));
    return float4(
        float(rgb.x | (rgb.y << 8u) | (rgb.z << 16u)),
        float(normalEnc.x | (normalEnc.y << 8u) | (lightEnc.x << 16u) | (lightEnc.y << 20u)),
        float(material | (coverage << 8u) | (occlusion << 16u)),
        input.viewDepth);
}

float4 PSShaderpackOpaque(VSOutput input) : SV_Target0 {
    return packShaderpackSurface(input, false);
}

float4 PSShaderpackCutout(VSOutput input, bool front : SV_IsFrontFace) : SV_Target0 {
    if (!front && (input.styleFlags & 1024u) != 0u) discard;
    return packShaderpackSurface(input, true);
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
