"""Build a local Photon 1.4 variant that consumes LLLayerRidge's Arke terrain input."""
import argparse
from pathlib import Path
import os
import tempfile
import zipfile


GLSL = """uniform sampler2D colortex15;

// Terrain input v1: RGB24, octahedral normal + sky/block light, material or water, axial distance.
vec3 horizonAxis(vec4 row) {
    uint signs = uint(-1024.0 - row.w);
    return row.xyz * vec3((signs & 1u) != 0u ? -1.0 : 1.0,
                          (signs & 2u) != 0u ? -1.0 : 1.0,
                          (signs & 4u) != 0u ? -1.0 : 1.0);
}
vec4 horizonSurface(ivec2 pixel, out float axialScale) {
    axialScale = 1.0;
    ivec2 extent = textureSize(colortex15, 0);
    vec2 center = vec2(pixel) + 0.5;
#if defined TAA && defined TAAU
    center -= 0.5 * vec2(extent) * taa_offset;
#elif defined TAA
    center -= 0.33 * vec2(extent) * taa_offset;
#endif
    vec2 uv = center / (taau_render_scale * vec2(extent));
    if (extent.x >= 4) {
        vec4 clipX = texelFetch(colortex15, ivec2(1, 0), 0);
        if (clipX.w <= -1024.0 && clipX.w >= -1031.0) {
            vec3 viewRay = (gbufferProjectionInverse * vec4(uv * 2.0 - 1.0, 0.0, 1.0)).xyz;
            vec3 ray = mat3(gbufferModelViewInverse) * (viewRay / max(-viewRay.z, 0.00001));
            vec3 clipY = horizonAxis(texelFetch(colortex15, ivec2(2, 0), 0));
            vec3 clipW = horizonAxis(texelFetch(colortex15, ivec2(3, 0), 0));
            axialScale = dot(ray, clipW);
            if (axialScale <= 0.00001) return vec4(0.0);
            uv = 0.5 + 0.5 * vec2(dot(ray, horizonAxis(clipX)), dot(ray, clipY)) / axialScale;
        }
    }
    ivec2 p = ivec2(floor(uv * vec2(extent)));
    p.y = extent.y - 1 - p.y;
    if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, extent))) return vec4(0.0);
    vec4 sampleData = texelFetch(colortex15, p, 0);
    if (sampleData.w < 0.0) return vec4(0.0);
    sampleData.w /= axialScale;
    // Keep packed water tint and sky light untouched. Convert water distance separately.
    return sampleData;
}
vec4 horizonSurface(ivec2 pixel) {
    float axialScale;
    return horizonSurface(pixel, axialScale);
}
vec3 horizonAtZ(vec3 view, float axialZ) {
    return view * (axialZ / max(-view.z, 0.00001));
}
float horizonDepth(float scene, float distanceZ) {
    if (scene < 1.0 || distanceZ <= 0.0) return scene;
    vec4 clip = gbufferProjection * vec4(0.0, 0.0, -distanceZ, 1.0);
    return clamp(clip.z / clip.w * 0.5 + 0.5, 0.0, 0.99999994);
}
"""

BORDER_FOG_GLSL = """
#ifdef BORDER_FOG
float horizonBorderFog(vec3 scenePos, vec3 worldDir) {
    vec4 header = texelFetch(colortex15, ivec2(0), 0);
    if (header.r <= 1.0 || any(notEqual(header.gba, vec3(0.0))))
        return border_fog(scenePos, worldDir);

    // 近景和远景共用帧头半径，不能按像素归属切换雾曲线。
    float distanceXZ = length((scenePos - gbufferModelViewInverse[3].xyz).xz);
    float fog = 1.0 - smoothstep(0.70 * header.r, header.r, distanceXZ);
#if defined WORLD_OVERWORLD || defined WORLD_END
    fog = mix(fog, 1.0, 0.75 * dampen(linear_step(0.0, 0.2, worldDir.y)));
#endif
    return fog;
}
#endif
"""


# These native depth snapshots are both available only after translucents.
# Deferred uses solid depth alone (depthtex0 is its atmosphere LUT).
LAYER_GLSL = """
struct HorizonLayers {
    float frontZ; // 0 means use Photon's native front, including sky
    float solidZ; // 0 means use Photon's native solid, including sky
    bool water;
    float waterError;
};
HorizonLayers horizonLayers(float nativeFront, float nativeSolid, vec4 surface, float axialScale) {
    HorizonLayers result = HorizonLayers(0.0, 0.0, false, 0.0);
    if (nativeSolid >= 1.0) result.solidZ = surface.w;
    // Never replace a native translucent fragment, hand, or nearer solid.
    // Packed water was rounded in the producer's view, so compare its far edge.
    float waterZ = surface.z < 0.0 ? float(uint(-surface.z) >> 10) * 0.5 / axialScale : 0.0;
    result.waterError = 0.26 / axialScale;
    if (waterZ > 0.0 && (result.solidZ <= 0.0 || waterZ <= result.solidZ + result.waterError)) {
        result.water = nativeFront >= 1.0 || (nativeFront == nativeSolid &&
            nativeFront > hand_depth &&
            waterZ + result.waterError < screen_to_view_space_depth(gbufferProjectionInverse, nativeFront));
    }
    if (result.water) result.frontZ = result.solidZ > 0.0 ? min(waterZ, result.solidZ) : waterZ;
    else if (nativeFront >= 1.0) result.frontZ = result.solidZ;
    return result;
}
bool horizonFarWaterFormat(uint word) {
    return findMSB(word) >= 21 && textureSize(colortex15, 0).x >= 5 &&
           texelFetch(colortex15, ivec2(4,0), 0).w == -2048.0;
}
vec2 horizonWaterLight(vec4 surface) {
    uint nl = uint(surface.y);
    vec2 light = surface.w > 0.0 ? vec2((nl >> 20) & 15u, (nl >> 16) & 15u) / 15.0 : vec2(0.0, 1.0);
    uint packedWater = uint(-surface.z);
    float bins = exp2(min(5.0, 23.0 - float(findMSB(packedWater))));
    float fraction = fract(-surface.z);
    if (fraction > 0.0 && bins >= 8.0)
        light.y = clamp((round(fraction * bins) - 1.0) / (0.5 * bins - 2.0), 0.0, 1.0);
    else if (horizonFarWaterFormat(packedWater))
        light.y = float((packedWater & 1u) | ((packedWater >> 2) & 2u) | ((packedWater >> 5) & 4u)) / 7.0;
    return light;
}
"""


def replace_one(source, before, after):
    if source.count(before) != 1:
        raise ValueError("Unrecognized Photon 1.4 shader at " + before[:65])
    return source.replace(before, after, 1)


def patch_shader(name, source):
    if name == "include/buffers.glsl":
        source = replace_one(source, "colortex15Format = R32F;", "colortex15Format = RGBA32F;")
        return replace_one(source, "colortex15Clear = false;", """colortex15Clear = true;
const vec4 colortex15ClearColor = vec4(0.125, 0.25, 0.5, 0.0);""")
    if name == "include/misc/distant_water.glsl":
        # Horizon's surface already includes the Bedrock fluid height offset.
        source = replace_one(source, "position_world - vec3(0.0, rcp(8.0), 0.0)", "position_world")
        return replace_one(source, "(1.0 - light_levels.y) + brightness_control * light_levels.y",
                           "brightness_control * max(light_levels.x, light_levels.y)")
    if name == "include/lighting/specular_lighting.glsl":
        return replace_one(source, "    vec3 hit_pos;\n    bool hit = raymarch_depth_buffer(",
                           "    vec3 hit_pos = vec3(0.0);\n    bool hit = screen_pos.z < 1.0 && raymarch_depth_buffer(")
    if name == "program/gbuffers_all_translucent.fsh":
        # The native water mesh can extend past the native opaque bed at a chunk boundary.
        fetch = GLSL
        source = replace_one(source, "void main() {", "#define HORIZON_TERRAIN_INPUT\n" + fetch + "\nvoid main() {")
        source = replace_one(source, "    vec3 scene_back_pos = view_to_scene_space(view_back_pos);", """    if (depth1 >= 1.0) {
        float bedZ = horizonSurface(ivec2(gl_FragCoord.xy)).w;
        if (bedZ > -position_view.z) view_back_pos *= bedZ / max(-view_back_pos.z, 0.00001);
    }
    vec3 scene_back_pos = view_to_scene_space(view_back_pos);""")
        return replace_one(source, "#ifdef LOD_MOD_ACTIVE\n            mat3 tbn_fixed", "#if defined(LOD_MOD_ACTIVE) || defined(HORIZON_TERRAIN_INPUT)\n            mat3 tbn_fixed")
    if name == "include/lighting/shadows/ssrt.glsl":
        return replace_one(source, "        bool inside = depth != 0.0 && depth < dithered_pos.z", """#ifdef HORIZON_TERRAIN_INPUT
        ivec2 hbTexel = ivec2(dithered_pos.xy * view_res * taau_render_scale);
        float hbSampleZ = depth >= 1.0 ? horizonSurface(hbTexel).w : 0.0;
        if (hbSampleZ > 0.0) z_sample = hbSampleZ;
        bool inside = depth != 0.0 && z_sample < z_ray
#else
        bool inside = depth != 0.0 && depth < dithered_pos.z
#endif
""".rstrip())
    anchor = "void main() {"
    if name == "program/c4_taa_exposure.fsh":
        anchor = "vec3 get_closest_fragment("
    elif name == "program/d4_deferred_shading.fsh":
        anchor = '#include "/include/lighting/shadows/ssrt.glsl"'
    post_translucent = name != "program/d4_deferred_shading.fsh"
    layers = LAYER_GLSL if post_translucent else ""
    border_fog = BORDER_FOG_GLSL if name in {"program/d4_deferred_shading.fsh", "program/c1_blend_layers.fsh"} else ""
    source = replace_one(source, anchor, "#define HORIZON_TERRAIN_INPUT\n" + GLSL + layers + border_fog + "\n" + anchor)
    if name in {"program/c2_dof.fsh", "program/c4_taa_exposure.fsh"}:
        source = replace_one(source, "uniform sampler2D depthtex0;",
                             "uniform sampler2D depthtex0;\nuniform sampler2D depthtex1;")
    if name == "program/c4_taa_exposure.fsh":
        # Keep native silhouette dilation; use the winning center layer when
        # it is distant water over a native bed or there is no native sample.
        source = replace_one(source, "    vec3 closest_scene = view_to_scene_space(closest_view);", """    bool horizonCurrentFrame = false;
    float horizonDepthTag = 0.0;
    ivec2 horizonColorTexel = texel;
#if defined TAAU
    // 与原版 TAAU 取当前帧的中心位置一致，且不采到未绘制的低分辨率视口外。
    vec2 horizonExtent = vec2(textureSize(colortex0, 0));
    vec2 horizonPos = uv * taau_render_scale + 0.5 * taa_offset;
    ivec2 horizonLast = max(ivec2(0), ivec2(ceil(horizonExtent * taau_render_scale - 0.5)) - 1);
    horizonColorTexel = clamp(ivec2(floor(horizonPos * horizonExtent)), ivec2(0), horizonLast);
#endif
    if (!is_lod) {
        float axialScale;
        vec4 surface = horizonSurface(horizonColorTexel, axialScale);
        float nativeFront = texelFetch(depthtex0, horizonColorTexel, 0).x;
        float nativeSolid = texelFetch(depthtex1, horizonColorTexel, 0).x;
        HorizonLayers hb = horizonLayers(nativeFront, nativeSolid, surface, axialScale);
        horizonCurrentFrame = hb.frontZ > 0.0;
        if (horizonCurrentFrame) {
            // Alpha >= 0 belongs to Photon. Negative reciprocal depths distinguish water from solids.
            horizonDepthTag = hb.water ? -1.0 / (1.0 + hb.frontZ) : -max(1.0, hb.frontZ);
            closest.xy = (vec2(horizonColorTexel) + 0.5) * view_pixel_size / taau_render_scale;
            closest.z = max(hand_depth, horizonDepth(1.0, hb.frontZ));
            closest_view = horizonAtZ(screen_to_view_space(vec3(closest.xy, 0.5), false), hb.frontZ);
        }
    }
    vec3 closest_scene = view_to_scene_space(closest_view);""")
        source = replace_one(source, "    float pixel_age = texelFetch(colortex5, ivec2(previous_uv * view_res), 0).a;", """    // Preserve ownership in the history alpha sign. When camera motion exposes
    // native terrain or sky, don't blend a stale 3LR edge into that pixel.
    ivec2 historyExtent = textureSize(colortex5, 0);
    vec2 historyPos = clamp(previous_uv, vec2(0.0), vec2(1.0)) * vec2(historyExtent);
    ivec2 historyCenter = clamp(ivec2(historyPos), ivec2(0), historyExtent - 1);
    float pixel_age = max0(texelFetch(colortex5, historyCenter, 0).a);
    bool horizonHistory = false;
    bool onScreenLod = horizonCurrentFrame && all(greaterThanEqual(previous_uv, vec2(0.0))) &&
        all(lessThan(previous_uv, vec2(1.0)));
    bool validLodHistory = onScreenLod;
    vec4 matchingHistory = vec4(0.0);
    if (onScreenLod || !horizonCurrentFrame) {
        float expectedZ = -transform(gbufferPreviousModelView, closest_scene + cameraPosition - previousCameraPosition).z;
        // Catmull-Rom reads a 4x4 footprint, not just the reprojected center.
        ivec2 base = ivec2(floor(historyPos - 0.5));
        for (int y = -1; y <= 2; ++y) {
            for (int x = -1; x <= 2; ++x) {
                ivec2 p = clamp(base + ivec2(x,y), ivec2(0), historyExtent - 1);
                vec4 previousSample = texelFetch(colortex5, p, 0);
                float tag = previousSample.a;
                horizonHistory = horizonHistory || tag < 0.0;
                if (onScreenLod) {
                    bool water = horizonDepthTag > -1.0;
                    float prevZ = water ? 1.0 / max(-tag, 0.000001) - 1.0 : -tag;
                    bool matches = tag < 0.0 && (tag > -1.0) == water &&
                        abs(prevZ - expectedZ) <= max(1.0, expectedZ * 0.015);
                    validLodHistory = validLodHistory && matches;
                    if (matches && x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                        vec2 weight = 1.0 - abs(fract(historyPos - 0.5) - vec2(x,y));
                        matchingHistory += vec4(previousSample.rgb, 1.0) * (weight.x * weight.y);
                    }
                }
            }
        }
    }""")
        source = replace_one(source, "    current_color = mix(history_color, current_color, alpha);", """    if (horizonCurrentFrame) {
        if (validLodHistory)
            current_color = mix(history_color, current_color, 1.0 - 0.80 * offcenter_rejection);
        else if (matchingHistory.a > 0.0) {
            // On silhouettes only reuse the bilinear taps on this surface. A full Catmull-Rom footprint crosses layers.
            vec3 edge = reinhard(max0(matchingHistory.rgb / matchingHistory.a));
            edge = clamp(edge, current_color - 0.10, current_color + 0.10);
            current_color = mix(current_color, edge, 0.60 * matchingHistory.a * offcenter_rejection);
        } else
            current_color = reinhard(texelFetch(colortex0, horizonColorTexel, 0).rgb);
        pixel_age = horizonDepthTag;
        offcenter_rejection = 1.0;
    } else if (horizonHistory) {
        pixel_age = 1.0;
        offcenter_rejection = 1.0;
    } else {
        current_color = mix(history_color, current_color, alpha);
    }""")
        return source
    if name == "program/c2_dof.fsh":
        source = replace_one(source, "    float depth = texelFetch(depthtex0, texel, 0).x;", """    float axialScale;
    vec4 surface = horizonSurface(texel, axialScale);
    HorizonLayers hb = horizonLayers(texelFetch(depthtex0, texel, 0).x,
        texelFetch(depthtex1, texel, 0).x, surface, axialScale);
    float depth = texelFetch(depthtex0, texel, 0).x;""")
        return replace_one(source, "    if (depth < hand_depth) {", "    if (hb.frontZ > 0.0 || depth < hand_depth) {")
    if name == "program/c0_vl.fsh":
        source = replace_one(source, "    vec4 gbuffer_data_0 =", """    float axialScale;
    vec4 surface = horizonSurface(view_texel, axialScale);
    HorizonLayers hb = horizonLayers(depth0, depth1, surface, axialScale);
    if (hb.frontZ > 0.0) depth0 = horizonDepth(1.0, hb.frontZ);
    if (hb.solidZ > 0.0) depth1 = horizonDepth(1.0, hb.solidZ);
    vec4 gbuffer_data_0 =""")
        source = replace_one(source, "    vec3 scene_pos = view_to_scene_space(view_pos);", """    if (hb.frontZ > 0.0) {
        view_pos = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.frontZ);
        skylight = hb.water ? horizonWaterLight(surface).y : float((uint(surface.y) >> 16) & 15u) / 15.0;
    }
    vec3 scene_pos = view_to_scene_space(view_pos);""")
        return replace_one(source, "    vec3 scene_back_pos = view_to_scene_space(view_back_pos);", """    if (hb.solidZ > 0.0)
        view_back_pos = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.solidZ);
    vec3 scene_back_pos = view_to_scene_space(view_back_pos);""")
    if name == "program/d4_deferred_shading.fsh":
        source = replace_one(source, "    // Check for LoD terrain", """    vec4 hb = horizonSurface(texel);
    bool hbVisible = depth >= 1.0 && hb.w > 0.0;
    if (hbVisible) depth = max(hand_depth, horizonDepth(depth, hb.w));

    // Check for LoD terrain""")
        source = replace_one(source, "    vec3 position_scene = view_to_scene_space(position_view);", """    if (hbVisible) position_view = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.w);
    vec3 position_scene = view_to_scene_space(position_view);""")
        source = replace_one(source, "        uint overlay_id =", """        if (hbVisible) {
            uint rgb = uint(hb.x), nl = uint(hb.y), kind = uint(max(hb.z, 0.0)) & 255u;
            albedo = vec3(rgb & 255u, (rgb >> 8) & 255u, rgb >> 16) / 255.0;
            flat_normal = decode_unit_vector(vec2(nl & 255u, (nl >> 8) & 255u) / 255.0);
            light_levels = vec2((nl >> 20) & 15u, (nl >> 16) & 15u) / 15.0;
            material_mask = kind == 1u ? 5u : kind == 3u ? 36u : 0u;
            overlays = vec4(0.0);
        }
        uint overlay_id =""")
        source = replace_one(source, "        bool parallax_shadow = false;", "        bool parallax_shadow = false;\n        if (!hbVisible) {")
        source = replace_one(source, "        // Rain puddles", """        } else if ((uint(max(hb.z, 0.0)) & 255u) == 3u) {
            material.emission = max(material.emission, material.albedo * light_levels.x * light_levels.x);
        }

        // Rain puddles""")
        source = replace_one(source, "= border_fog(position_scene, direction_world);",
                             "= horizonBorderFog(position_scene, direction_world);")
        source = replace_one(source, "        if (is_hand) {\n            ao = 1.0;", """        if (is_hand || hbVisible) {
            ao = hbVisible ? 1.0 - 0.58 * float(uint(max(hb.z, 0.0)) >> 16) / 255.0 : 1.0;""")
        return source
    if name == "program/c1_blend_layers.fsh":
        # Decide ownership using the native transparent and solid depths before injecting LOD depth.
        source = replace_one(source, "    float front_depth = texelFetch(depthtex0, texel, 0).x;\n    float back_depth = texelFetch(depthtex1, texel, 0).x;", """    float axialScale;
    vec4 surface = horizonSurface(texel, axialScale);
    float nativeFront = texelFetch(depthtex0, texel, 0).x;
    float nativeSolid = texelFetch(depthtex1, texel, 0).x;
    HorizonLayers hb = horizonLayers(nativeFront, nativeSolid, surface, axialScale);
    float front_depth = max(hand_depth, horizonDepth(1.0, hb.frontZ));
    if (hb.frontZ <= 0.0) front_depth = nativeFront;
    float back_depth = max(hand_depth, horizonDepth(1.0, hb.solidZ));
    if (hb.solidZ <= 0.0) back_depth = nativeSolid;""")
        source = replace_one(source, "    bool is_translucent = front_depth != back_depth;", """    // Depth values can coincide after projection, particularly beyond the far plane.
    bool is_translucent = hb.water || nativeFront != nativeSolid;""")
        source = replace_one(source, "            front_position_world,\n            is_sky,", "            front_position_world,\n            front_depth == 1.0 && front_depth_lod == 1.0,")
        source = replace_one(source, "    if (is_translucent && refraction_data != vec4(0.0)) {",
                             "    if (!hb.water && is_translucent && refraction_data != vec4(0.0)) {")
        source = replace_one(source, "#define SSRT_LOD", "// Reflections use Arke's scene depth.")
        source = replace_one(source, "#ifdef LOD_MOD_ACTIVE\nuniform sampler2D colortex8;",
                             "uniform sampler2D colortex8;")
        source = replace_one(source, 'cloud_shadows.glsl"\n#endif\n#endif', 'cloud_shadows.glsl"\n#endif')
        source = replace_one(source, '#ifdef LOD_MOD_ACTIVE\n#include "/include/misc/distant_water.glsl"\n#endif',
                             '#include "/include/misc/distant_water.glsl"')
        source = replace_one(source, "    // Blend layers", """    if (hb.water) {
        uint packedWater = uint(-surface.z);
        vec3 tint = vec3(packedWater & 7u, (packedWater >> 3) & 15u, (packedWater >> 7) & 7u) / vec3(7.0,15.0,7.0);
        if (horizonFarWaterFormat(packedWater))
            tint = vec3((packedWater >> 1) & 3u, (packedWater >> 4) & 7u, (packedWater >> 8) & 3u) / vec3(3.0,7.0,3.0);
        float thickness = is_sky ? 64.0 : max(0.0, length(back_position_view) - view_distance);
        vec3 reflectionScreen = front_position_screen;
        if (-front_position_view.z >= far) reflectionScreen.z = 1.0;
        vec4 water = draw_distant_water(reflectionScreen, front_position_view, front_position_world,
            direction_world, vec3(0.0,1.0,0.0), tint, horizonWaterLight(surface), view_distance, thickness);
        // Retain native translucent contributions that do not write depth (e.g. weather).
        translucent_color = water * (1.0 - translucent_color.a) + translucent_color;
    }

    // Blend layers""")
        source = replace_one(source, "    vec3 front_position_scene = view_to_scene_space(front_position_view);", """    if (hb.frontZ > 0.0)
        front_position_view = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.frontZ);
    vec3 front_position_scene = view_to_scene_space(front_position_view);""")
        source = replace_one(source, "    vec3 back_position_world\n        = view_to_scene_space(back_position_view)", """    if (hb.solidZ > 0.0)
        back_position_view = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.solidZ);
    vec3 back_position_world
        = view_to_scene_space(back_position_view)""")
        # c0 已使用远景深度，保留 c1 原版大气／体积光混合，不按像素归属跳过。
        return replace_one(source, "        border_fog(front_position_scene, direction_world)",
                           "        horizonBorderFog(front_position_scene, direction_world)")
    raise ValueError("Unsupported shader " + name)


FILES = {"include/misc/distant_water.glsl", "include/lighting/specular_lighting.glsl", "program/gbuffers_all_translucent.fsh", "include/buffers.glsl", "include/lighting/shadows/ssrt.glsl", "program/d4_deferred_shading.fsh", "program/c0_vl.fsh",
         "program/c1_blend_layers.fsh", "program/c2_dof.fsh", "program/c4_taa_exposure.fsh"}


def build_variant(original, output):
    if output.exists() or original.resolve() == output.resolve():
        raise ValueError("Choose an unused output filename. The input pack is preserved.")
    with zipfile.ZipFile(original) as source:
        changes = {}
        for suffix in FILES:
            paths = [p for p in source.namelist() if p.endswith("shaders/" + suffix)]
            if len(paths) != 1:
                raise ValueError("Expected Photon 1.4 file " + suffix)
            path = paths[0]
            changes[path] = patch_shader(suffix, source.read(path).decode("utf-8").replace("\r\n", "\n")).encode()
        with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as temp:
            filename = temp.name
        try:
            with zipfile.ZipFile(filename, "w", compression=zipfile.ZIP_DEFLATED) as target:
                for entry in source.infolist():
                    target.writestr(entry, changes.get(entry.filename) if entry.filename in changes else source.read(entry))
            # On Windows rename will also refuse a racing output file.
            os.rename(filename, output)
        finally:
            Path(filename).unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build_variant(args.original, args.output)
