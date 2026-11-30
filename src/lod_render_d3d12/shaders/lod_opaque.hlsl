cbuffer FrameConstants : register(b0) {
    row_major float4x4 viewProjection;
    float4 fogColorStart;
    float4 fogEndPadding;
    float4 sunAndSkyLight;
    float3 reflectionSky;
    uint animationTick;
    float beamPixelScale;
    float displayBrightness;
};

cbuffer TileConstants : register(b1) {
    float4 originAndScale;
};

ByteAddressBuffer faceAtlas : register(t0);

struct VertexInput {
    int4 positionAndLight : POSITION;
    float4 normal : NORMAL;
    float4 color : COLOR;
    uint faceTexture : TEXCOORD0;
};

struct VertexOutput {
    float4 position : SV_Position;
    float detailClip : SV_ClipDistance0;
    float3 relativePosition : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 light : TEXCOORD2;
    float3 voxelPosition : TEXCOORD3;
    nointerpolation uint isWater : TEXCOORD4;
    nointerpolation uint faceTexture : TEXCOORD5;
    float occlusion : TEXCOORD6;
    nointerpolation uint submerged : TEXCOORD7;
    float viewDepth : TEXCOORD8;
    float4 color : COLOR;
};

VertexOutput VSMain(VertexInput input) {
    VertexOutput output;
    float3 local = float3(input.positionAndLight.xyz);
    uint packed = uint(input.positionAndLight.w);
    local.y += float((packed >> 9u) & 7u) / 8.0 + float((packed >> 12u) & 1u) / 16.0;
    local.xz += float2((input.faceTexture >> 20u) & 15u, (input.faceTexture >> 24u) & 15u) / 16.0;
    // Negative markers store real block coordinates for details on a coarse tile.
    if (input.normal.w >= 0.0) local.xz *= originAndScale.w;
    const bool modelUv = (input.faceTexture & (1u << 31)) != 0;
    // Tile origins align to whole blocks. Preserve the pack texel size at every LOD.
    output.voxelPosition = modelUv ? float3(input.color.rg,0.0) : local;
    // A shifted crossed sprite still covers one full texture period.
    if (!modelUv && abs(input.normal.x) > 0.5 && abs(input.normal.z) > 0.5)
        output.voxelPosition.x = floor(local.x);
    output.relativePosition = local + originAndScale.xyz;
    output.position = mul(float4(output.relativePosition, 1.0), viewProjection);
    output.detailClip = 1.0;
    // Bedrock's distant chunk mesh omits wheat, even through a spyglass. The model's
    // unused blue channel identifies its 16-block section within the LOD0 tile.
    if (modelUv && input.color.b < 3.5 / 255.0) {
        uint section = (uint)round(input.color.b * 255.0);
        float3 center = float3(8u + 16u*(section & 1u), local.y, 8u + 16u*(section >> 1u)) + originAndScale.xyz;
        output.detailClip = 160.0 - length(center);
    }
    const bool beam = input.normal.w < -0.75;
    if (beam) {
        // Once the half-block halo is subpixel, keep it about one pixel wide.
        // The same projection drives the spyglass so zoom restores the true width.
        float spread = max(1.0, 2.4 * beamPixelScale * abs(output.position.w));
        float2 offset = frac(local.xz) - 0.5;
        output.relativePosition.xz += offset * (spread - 1.0);
        output.position = mul(float4(output.relativePosition, 1.0), viewProjection);
    }
    // A filtered grating drawn over its own water occupies the same voxel face.
    // Resolve that depth tie in reverse Z without moving the underlying water.
    if ((input.faceTexture & (1u << 19u)) && !modelUv && output.position.z > 0.0)
        output.position.z *= 1.000002;
    output.normal = input.normal.xyz;
    output.occlusion = (packed & 256u) ? input.normal.w * 127.0 : input.normal.w / originAndScale.w;
    if (!beam && input.normal.w < 0.0) output.occlusion = 0.0;
    output.isWater = packed & 256u;
    output.light = float2(packed & 15u, (packed >> 4u) & 15u) / 15.0;
    output.submerged = (packed >> 13u) & 7u;
    output.color = modelUv ? float4(1,1,1,input.color.a) : input.color;
    output.faceTexture = input.faceTexture & 0xf00fffffu;
    output.viewDepth = abs(output.position.w);
    return output;
}

struct TerrainOutput {
    float4 color : SV_Target0;
    float reflection : SV_Target1;
};

float3 fromSrgb(float3 value) {
    return select(value <= 0.04045, value / 12.92, pow((value + 0.055) / 1.055, 2.4));
}

float3 toSrgb(float3 value) {
    value = max(0.0, value);
    return select(value <= 0.0031308, value * 12.92, 1.055 * pow(value, 1.0 / 2.4) - 0.055);
}

// Each atlas face has two header words followed by all five mip levels.
static const uint faceStride = 343u;
float4 faceTexel(uint face, int2 pixel, uint level) {
    uint width = 16u >> level;
    uint offset = (1024u - 4u * width * width) / 3u;
    uint2 p = uint2(pixel) & (width - 1u);
    uint packed = faceAtlas.Load(4u * ((face - 1u) * faceStride + 2u + offset + p.y * width + p.x));
    float4 texel = float4(packed & 255u, (packed >> 8u) & 255u, (packed >> 16u) & 255u, packed >> 24u) / 255.0;
    texel.rgb = fromSrgb(texel.rgb);
    return texel;
}

float4 faceMip(uint face, float2 uv, uint level) {
    return faceTexel(face,int2(frac(uv) * (16u >> level)),level);
}

float4 bilinearFaceMip(uint face, float2 uv, uint level) {
    if (level == 4u) return faceTexel(face,0,level);
    float2 pixel = frac(uv) * (16u >> level) - 0.5;
    int2 base = int2(floor(pixel));
    float2 f = frac(pixel);
    return lerp(lerp(faceTexel(face,base,level),faceTexel(face,base+int2(1,0),level),f.x),
                lerp(faceTexel(face,base+int2(0,1),level),faceTexel(face,base+1,level),f.x),f.y);
}

float4 bilinearFace(uint face, float2 uv, float level) {
    uint lo = uint(level);
    float4 sample = bilinearFaceMip(face,uv,lo);
    if (lo < 4u) sample = lerp(sample,bilinearFaceMip(face,uv,lo+1u),frac(level));
    return sample;
}

float4 filteredFace(uint face, float2 uv, float level) {
    uint lo = uint(level);
    float4 sample = faceMip(face, uv, lo);
    if (lo < 4u) sample = lerp(sample, faceMip(face, uv, lo + 1u), frac(level));
    return sample;
}

float4 sampleFrames(uint face, uint next, float blend, float2 uv, float mip, bool linearFilter) {
    float4 sample = linearFilter ? bilinearFace(face,uv,mip) : filteredFace(face,uv,mip);
    if (blend > 0.0)
        sample = lerp(sample,linearFilter ? bilinearFace(next,uv,mip) : filteredFace(next,uv,mip),blend);
    return sample;
}

float4 sampleAlbedo(VertexOutput input) {
    float4 albedo = input.color;
    float3 n = input.normal, p = input.voxelPosition;
    float2 uv = abs(n.y) > 0.5 ? float2(p.x, n.y > 0 ? p.z : -p.z) :
                abs(n.x) > 0.5 ? float2(n.x > 0 ? -p.z : p.z, -p.y) :
                                  float2(n.z > 0 ? p.x : -p.x, -p.y);
    const bool modelUv = (input.faceTexture & (1u << 31)) != 0;
    if (modelUv) uv = p.xy;
    const bool crossedPlant = !modelUv && abs(n.x) > 0.5 && abs(n.z) > 0.5;
    if (crossedPlant) uv = float2(p.x, -p.y);
    uint turns = input.faceTexture >> 29u;
    if (turns & 1u) uv = float2(uv.y, -uv.x);
    if (turns & 2u) uv = -uv;
    // Derivatives before wrapping keep the filter stable at block and greedy-quad boundaries.
    float2 dx = ddx(uv) * 16.0, dy = ddy(uv) * 16.0;
    float2 major = dot(dx,dx) > dot(dy,dy) ? dx : dy;
    float footprint = max(1.0, length(major));
    float minor = max(1.0, abs(dx.x * dy.y - dx.y * dy.x) / footprint);
    uint taps = uint(clamp(ceil(footprint / minor), 1.0, 4.0));
    float mip = clamp(log2(max(minor, footprint / float(taps))), 0.0, 4.0);
    // Keep a fractional mip of headroom for stone grain on minifying terrain;
    // the anisotropic footprint and trilinear transition still filter grazing surfaces.
    bool blendTexture = (input.faceTexture & (1u << 19u)) != 0u;
    bool cutout = (input.faceTexture & (1u << 18u)) != 0u;
    if (!input.isWater && !modelUv && !blendTexture && !cutout) mip = max(0.0, mip - 0.72 * smoothstep(1.3,3.5,footprint));
    uint face = input.faceTexture & 65535u;
    if (face != 0u) {
        const uint header = (face - 1u) * faceStride * 4u;
        const uint dense = cutout ? faceAtlas.Load(header + 4u) : 0u;
        // The native Fancy renderer still shows leaf holes at 9 chunks and is solid at 10.
        float denseWeight = dense ? smoothstep(144.0, 160.0, length(input.relativePosition)) : 0.0;
        uint denseOffset = dense ? dense - face : 0u;
        uint second = face;
        float blend = 0;
        if (input.faceTexture & (1u << 28u)) {
            uint info = faceAtlas.Load(header);
            uint count = max(1u, info & 65535u);
            uint duration = max(1u, (info >> 16u) & 32767u);
            uint frame = (animationTick / duration) % count;
            second = face + (frame + 1u) % count;
            face += frame;
            if (info >> 31u) blend = float(animationTick % duration) / float(duration);
        }
        if (denseWeight >= 1.0) {
            face += denseOffset;
            second += denseOffset;
        }
        float4 texel = 0;
        for (uint i = 0; i < taps; ++i) {
            float2 sampleUV = uv + (major / 16.0) * ((i + 0.5) / float(taps) - 0.5);
            bool minifiedBlend = (input.isWater || blendTexture || cutout) && footprint > 1.0;
            float4 sample = sampleFrames(face,second,blend,sampleUV,mip,minifiedBlend);
            if (denseWeight > 0.0 && denseWeight < 1.0) {
                float4 opaque = sampleFrames(face+denseOffset,second+denseOffset,blend,sampleUV,mip,minifiedBlend);
                sample = lerp(sample,opaque,denseWeight);
            }
            texel += sample;
        }
        texel /= float(taps);
        bool maskedTint = (input.faceTexture & (1u << 17u)) != 0u;
        albedo.rgb = texel.rgb * lerp(1.0, input.color.rgb, maskedTint ? texel.a : 1.0);
        // Alpha follows the same pixel footprint and animation frame as the visible face.
        if (cutout) clip(texel.a - (dense ? 0.45 : 0.35));
        if (input.faceTexture & (1u << 19u)) albedo.a *= texel.a;
    }
    clip(albedo.a - 0.5 / 255.0);
    return albedo;
}

// Exact integer fields fit the 24-bit significand of an RGBA32F surface.
float4 PSShaderpack(VertexOutput input) : SV_Target0 {
    float4 albedo = sampleAlbedo(input);
    if (input.isWater) discard;
    uint3 rgb = uint3(round(saturate(toSrgb(albedo.rgb)) * 255.0));
    float3 n = normalize(input.normal);
    float2 oct = n.xy / max(dot(abs(n), 1.0.xxx), 1e-6);
    if (n.z < 0) oct = (1.0 - abs(oct.yx)) * select(oct >= 0.0, 1.0, -1.0);
    uint2 normal = uint2(round(saturate(oct * 0.5 + 0.5) * 255.0));
    uint2 light = uint2(round(saturate(input.light) * 15.0));
    uint material = input.isWater ? 2u : input.occlusion < 0.0 ? 3u :
        (input.faceTexture & (1u << 18u)) ? 1u : 0u;
    return float4(rgb.x | (rgb.y << 8) | (rgb.z << 16),
        normal.x | (normal.y << 8) | (light.x << 16) | (light.y << 20),
        material | (uint(round(saturate(albedo.a) * 255.0)) << 8) |
        (uint(round(saturate(input.occlusion) * 255.0)) << 16), input.viewDepth);
}

// Only blue is written. The bottom's color, lighting and distance survive the water pass.
float4 PSShaderpackWater(VertexOutput input) : SV_Target0 {
    if (!input.isWater) discard;
    float3 tint = saturate(toSrgb(input.color.rgb));
    uint3 rgb = uint3(round(tint * float3(7,15,7)));
    uint tint10 = rgb.x | (rgb.y << 3u) | (rgb.z << 7u);
    uint distance = uint(clamp(round(2.0 * input.viewDepth), 1.0, 16383.0));
    return float4(0, 0, -float((distance << 10u) | tint10), 0);
}

TerrainOutput PSMain(VertexOutput input) {
    float4 albedo = sampleAlbedo(input);
    bool crossedPlant = (input.faceTexture & (1u << 31)) == 0 &&
        abs(input.normal.x) > 0.5 && abs(input.normal.z) > 0.5;
    uint face = input.faceTexture & 65535u;
    const float3 sunDirection = normalize(sunAndSkyLight.xyz);
    float sun = saturate(dot(input.normal, sunDirection));
    float direction = dot(abs(input.normal.xz), float2(0.42, 0.74)) +
                      max(input.normal.y, 0.0) + max(-input.normal.y, 0.0) * 0.55;
    float hemi = 0.5 + 0.5 * input.normal.y;
    float3 sky = lerp(float3(0.48,0.52,0.60), float3(0.60,0.64,0.70), hemi);
    // Crossed sprites receive the same skylight on both sides of a blade.
    if (crossedPlant) { direction = 1.0; sky = float3(0.60,0.64,0.70); sun = saturate(sunDirection.y); }
    float3 daylight = input.light.x * sunAndSkyLight.w *
        (sky + float3(0.33,0.30,0.25) * sun * step(0.0, sunDirection.y));
    float rain = fogEndPadding.w;
    daylight *= lerp(1.0, float3(0.48,0.51,0.70), rain);
    float night = 1.0 - smoothstep(0.05, 0.28, sunAndSkyLight.w);
    float classicNight = fogEndPadding.z > 0.0 ? night : 0.0;
    float classicDay = fogEndPadding.z > 0.0 ? (1.0 - night) * sunAndSkyLight.w : 0.0;
    if (!input.isWater) daylight *= 1.0 - 0.14 * classicDay;
    float lamp = pow(input.light.y, lerp(2.4,1.5,classicNight));
    float3 blockLight = lamp * lerp(float3(0.92,0.68,0.43),float3(1.02,0.87,0.66),classicNight);
    if (!input.isWater) blockLight *= 1.0 + 0.24 * classicNight * (1.0 - input.light.y * input.light.y);
    float3 moonTint = lerp(1.0, float3(0.82,0.92,1.38), night);
    // Match Classic's SDR night light on sky-lit terrain. Keep block light,
    // underground ambient and the deferred renderer on their own light curves.
    float skyGain = fogEndPadding.z > 0.0 ? 1.0 + 2.0 * night * input.light.x : 1.0;
    skyGain = lerp(skyGain,1.0,classicNight * saturate(input.submerged / 7.0));
    float3 skyLight = daylight * moonTint * skyGain;
    float3 direct = lerp(max(skyLight,blockLight),skyLight + blockLight * (1.0 - saturate(skyLight)),classicNight);
    float3 lighting = direction * (moonTint * fogEndPadding.y * skyGain + direct);
    if (input.occlusion < 0.0) lighting = 1.0; // Unlit beacon beam.
    else if (!input.isWater) lighting *= 1.0 - 0.58 * input.occlusion;
    float fogRange = saturate((length(input.relativePosition) - fogColorStart.w) /
                         max(fogEndPadding.x - fogColorStart.w, 0.001));
    float fog = 1.0 - exp2(-5.5 * fogRange * fogRange);
    float cosine = saturate(dot(input.normal, -input.relativePosition / max(length(input.relativePosition),0.001)));
    float fresnel = input.isWater ? 0.02 + 0.98 * pow(1.0 - cosine, 5.0) : 0.0;
    float3 surface = albedo.rgb * lighting;
    // The Classic lightmap modulates display-space color. On open ground its
    // midnight/noon ratio is linear in the user's brightness setting.
    float3 moonlightRatio = lerp(float3(0.167,0.167,0.283),float3(0.468,0.468,0.710),displayBrightness);
    if (classicNight > 0.0 && !input.isWater && input.occlusion >= 0.0) {
        float3 noonSky = (sky + float3(0.33,0.30,0.25) * (crossedPlant ? 1.0 : saturate(input.normal.y))) * 0.86;
        float3 noonSurface = albedo.rgb * direction * (0.18 + noonSky) * (1.0 - 0.58 * input.occlusion);
        float skylit = input.light.x * input.light.x;
        float3 moonlit = fromSrgb(toSrgb(noonSurface) * moonlightRatio) * skylit;
        float3 directLamp = albedo.rgb * direction * blockLight * (1.0 - 0.58 * input.occlusion);
        surface = lerp(surface, moonlit + directLamp * (1.0 - saturate(moonlit)), classicNight * skylit);
    }

    float3 weatherFog = fogColorStart.rgb;
    if (input.submerged) surface *= exp2(-float3(0.50 + 0.12 * classicDay,0.22,0.08) * input.submerged);
    if (input.isWater) {
        // The biome value is a tint. At grazing angles the longer optical path
        // hides the bed; blending a fixed alpha over the sky bleaches deep water.
        surface *= face != 0u ? float3(1.45, 0.75, 1.10) : float3(0.52, 0.27, 0.40);
        surface *= lerp(1.0, float3(1.22,1.03,1.24), night);
        float thickness = input.occlusion > 0.0 ? input.occlusion : 8.0;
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
            surface += night * albedo.rgb * direction * blockLight * (1.0 - tint);
            float3 waterGain = moonlightRatio / float3(0.3175,0.3175,0.4965);
            if (waterGain.b > 1.0) waterGain.b = lerp(1.0,waterGain.b,0.7);
            surface = lerp(surface,fromSrgb(toSrgb(surface) * waterGain),classicNight * input.light.x * (1.0 - lamp));
        }
        float reflectionStrength = classicWater ? lerp(0.002, lerp(0.018,0.005,classicDay), farWater) : 0.075;
        surface = lerp(surface, reflectionSky.rgb, reflectionStrength * fresnel);
    } else {
        float distanceWeight = smoothstep(240.0, 1024.0, length(input.relativePosition));
        float aerial = 0.011 * distanceWeight;
        surface *= 1.0 + 0.10 * distanceWeight * sunAndSkyLight.w;
        surface = lerp(surface, weatherFog,
                       1.0 - (1.0 - aerial) * exp2(-0.36 * fogRange));
    }
    // Preserve emission along a distant beacon while terrain takes full fog.
    if (input.occlusion < 0.0) fog *= 0.55;
    float3 rgb = lerp(surface, weatherFog, fog);
    TerrainOutput output;
    output.color = float4(rgb * albedo.a, albedo.a);
    output.reflection = fresnel * albedo.a;
    return output;
}

float4 PSOpaque(VertexOutput input) : SV_Target0 {
    return PSMain(input).color;
}

// Collect all translucent fragments in front of opaque terrain, independent of mesh order.
struct TransparentOutput {
    float4 accumulation : SV_Target0;
    float4 coverage : SV_Target1;
    float nearestDepth : SV_Target2;
};

TransparentOutput PSTransparent(VertexOutput input) {
    TerrainOutput layer = PSMain(input);
    clip(layer.color.a - 0.0001);
    float weight = max(0.05, layer.color.a) / (1.0 + 0.002 * length(input.relativePosition));
    TransparentOutput output;
    output.accumulation = layer.color * weight;
    output.coverage = float4(layer.reflection, 0, 0, layer.color.a);
    output.nearestDepth = input.position.z;
    return output;
}
