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
vec4 horizonSurface(ivec2 pixel, out float axialScale, out vec2 exportTexel) {
    axialScale = 1.0;
    exportTexel = vec2(0.0);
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
    exportTexel = vec2(uv.x, 1.0 - uv.y) * vec2(extent) - 0.5;
    if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, extent))) return vec4(0.0);
    vec4 sampleData = texelFetch(colortex15, p, 0);
    if (sampleData.w < 0.0) return vec4(0.0);
    sampleData.w /= axialScale;
    // Keep packed water tint and sky light untouched. Convert water distance separately.
    return sampleData;
}
vec4 horizonSurface(ivec2 pixel, out float axialScale) {
    vec2 exportTexel;
    return horizonSurface(pixel, axialScale, exportTexel);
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

# Probe actual axial depth, which stays valid beyond the native far plane.
RAY_GLSL = """
bool horizonRaySample(vec3 p, out vec2 uv, out float gap, out bool dry) {
    gap = -1.0;
    dry = false;
    if (p.z >= -near) return false;
    uv = view_to_screen_space(gbufferProjection, p, true).xy;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) return false;
    ivec2 pixel = ivec2(uv * view_res * taau_render_scale);
    float native = texelFetch(depthtex1, pixel, 0).r;
    float z;
    if (native < 1.0) {
        z = screen_to_view_space_depth(gbufferProjectionInverse, native);
        dry = true;
    } else {
        float scale;
        vec4 surface = horizonSurface(pixel, scale);
        z = surface.w;
        dry = surface.z >= 0.0;
    }
    if (z > 0.0) gap = -p.z - z;
    return true;
}
"""

REFLECTION_GLSL = """
#define HORIZON_WATER_REFLECTIONS
vec4 horizonReflectedScene(vec3 origin, vec3 worldDir) {
    if (worldDir.y <= 0.0) return vec4(0.0);
    vec3 dir = mat3(gbufferModelView) * worldDir;
    origin += mat3(gbufferModelView) * vec3(0.0, 0.4, 0.0);
    float lo = 0.0, hi = max(1.0, -origin.z * 0.003);
    vec2 uv;
    float gap;
    bool dry;
    for (int i = 0; i < 17; ++i) {
        if (!horizonRaySample(origin + hi * dir, uv, gap, dry)) break;
        if (dry && gap >= 0.0) {
            for (int j = 0; j < 5; ++j) {
                float mid = 0.5 * (lo + hi);
                horizonRaySample(origin + mid * dir, uv, gap, dry);
                if (dry && gap >= 0.0) hi = mid; else lo = mid;
            }
            horizonRaySample(origin + hi * dir, uv, gap, dry);
            float thickness = max(1.0, -(origin.z + hi * dir.z) * 0.004);
            float border = min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y));
            float confidence = (1.0 - smoothstep(thickness, 3.0 * thickness, gap)) * smoothstep(0.0, 0.025, border);
            return vec4(textureLod(colortex0, uv * taau_render_scale, 0.0).rgb, confidence);
        }
        lo = hi;
        hi = 1.48 * hi + 1.0;
    }
    return vec4(0.0);
}
"""

SHADOW_GLSL = """
vec3 horizonAlbedo(vec4 center, vec2 pos, float scale) {
    // Decode each tap independently. Never blend depth, material IDs, or the integer-packed RGB word.
    ivec2 base = ivec2(floor(pos)), extent = textureSize(colortex15, 0);
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int y = 0; y <= 1; ++y) for (int x = 0; x <= 1; ++x) {
        ivec2 p = clamp(base + ivec2(x,y), ivec2(0), extent - 1);
        vec4 tap = texelFetch(colortex15, p, 0);
        if (tap.w <= 0.0 || abs(tap.w - center.w * scale) > max(0.4, tap.w * 0.0015) ||
            (uint(tap.y) & 65535u) != (uint(center.y) & 65535u) ||
            (tap.z < 0.0) != (center.z < 0.0) ||
            (uint(max(tap.z,0.0)) & 65535u) != (uint(max(center.z,0.0)) & 65535u)) continue;
        vec2 w = 1.0 - abs(fract(pos) - vec2(x,y));
        uint rgb = uint(tap.x);
        sum += (w.x * w.y) * vec3(rgb & 255u, (rgb >> 8) & 255u, rgb >> 16);
        total += w.x * w.y;
    }
    return sum / max(255.0 * total, 0.00001);
}

// A stable finite footprint in world units avoids flickering binary contact shadows
// when the host projection can no longer represent the exported depth.
float horizonContactShadow(vec3 origin, vec3 worldNormal, vec3 rayDir) {
    float footprint = max(0.15, -origin.z * view_pixel_size.y / abs(gbufferProjection[1][1]));
    origin += mat3(gbufferModelView) * worldNormal * clamp(footprint, 0.18, 1.25);
    float shade = 0.0;
    float reach = max(0.45, footprint);
    for (int i = 0; i < 16; ++i) {
        vec2 uv; float gap; bool dry;
        if (!horizonRaySample(origin + reach * rayDir, uv, gap, dry)) break;
        float bias = clamp(footprint, 0.12, 1.25);
        float thickness = max(1.6, min(9.0, reach * 0.34) + footprint);
        if (dry) shade = max(shade, smoothstep(bias, bias + max(0.65, footprint), gap) *
                                    (1.0 - smoothstep(thickness, thickness + max(1.5, footprint), gap)));
        if (shade > 0.995) break;
        reach = reach * 1.26 + 0.44;
    }
    return 1.0 - shade;
}

// Follow the initial translucent leaf layer separately from the next blocker,
// as Photon does for native foliage. Distances here are in view-space blocks.
float horizonLeafShadow(vec3 origin, vec3 lightRay, out float sssDepth) {
    float pixel = max(0.10, -origin.z * 2.0 * view_pixel_size.y / abs(gbufferProjection[1][1]));
    float reach = max(0.25, pixel);
    bool leftSurface = false;
    float transmissionPath = 0.0;
    float occlusion = 0.0;
    for (int i = 0; i < 9; ++i) {
        vec2 uv; float gap; bool dry;
        if (!horizonRaySample(origin + reach * lightRay, uv, gap, dry)) break;
        float inside = dry ? smoothstep(0.0, pixel, gap) * (1.0 - smoothstep(16.0, 20.0, gap)) : 0.0;
        occlusion = max(occlusion, inside);
        if (leftSurface && inside > 0.5) {
            sssDepth = -1.0;
            return 1.0 - occlusion;
        }
        if (!leftSurface) {
            transmissionPath = reach;
            leftSurface = inside < 0.5;
        }
        reach = reach * 1.65 + 0.25;
    }
    sssDepth = transmissionPath * 0.2;
    return 1.0 - occlusion;
}
"""

ZOOM_AA_GLSL = """
// Filter diagonal high-contrast features in the shaded image. Packed material IDs and depths
// are discrete and must never be interpolated. Work in bounded colour space to retain lit edges.
vec3 horizonZoomEdge(ivec2 pixel, vec3 center) {
    vec2 size = vec2(textureSize(colortex0, 0));
    vec2 hi = (ceil(size * taau_render_scale - 0.5) - 0.5) / size;
    vec2 uv = (vec2(pixel) + 0.5) / size, px = 1.0 / size;
    vec2 lo = 0.5 * px;
    vec3 lum = vec3(0.299,0.587,0.114);
    float nw = dot(reinhard(textureLod(colortex0, clamp(uv - px, lo, hi), 0.0).rgb), lum);
    float se = dot(reinhard(textureLod(colortex0, clamp(uv + px, lo, hi), 0.0).rgb), lum);
    float ne = dot(reinhard(textureLod(colortex0, clamp(uv + vec2(px.x,-px.y), lo, hi), 0.0).rgb), lum);
    float sw = dot(reinhard(textureLod(colortex0, clamp(uv + vec2(-px.x,px.y), lo, hi), 0.0).rgb), lum);
    float low = min(min(nw,se), min(ne,sw)), high = max(max(nw,se), max(ne,sw));
    if (high - low < max(0.025, 0.1 * high)) return center;
    vec2 dir = vec2(sw + se - nw - ne, nw + sw - ne - se);
    dir = clamp(dir / (min(abs(dir.x),abs(dir.y)) + 0.04), vec2(-4.0), vec2(4.0)) * px / 3.0;
    vec3 a = reinhard(textureLod(colortex0, clamp(uv + dir,lo,hi), 0.0).rgb);
    vec3 b = reinhard(textureLod(colortex0, clamp(uv - dir,lo,hi), 0.0).rgb);
    return mix(center, 0.5 * (a + b), 0.5);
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
        source = replace_one(source, "    mat3 new_tbn = get_tbn_matrix(normal);", """    mat3 new_tbn = get_tbn_matrix(normal);
    vec4 reflected = vec4(0.0);
#if defined HORIZON_WATER_REFLECTIONS && defined ENVIRONMENT_REFLECTIONS
    if (position_screen.z < 0.0) {
        reflected = horizonReflectedScene(position_view, reflect(direction_world, normal));
        reflected.rgb *= fresnel_dielectric(clamp01(dot(normal, -direction_world)), water_material.f0.x);
        position_screen.z = view_to_screen_space(gbufferProjection, position_view, true).z;
    }
#endif""")
        source = replace_one(source, "        += get_specular_reflections(", "        += mix(get_specular_reflections(")
        source = replace_one(source, "               true\n           )", "               true\n           ), reflected.rgb, reflected.a)")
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
    if name == "include/fog/overworld/raymarched.glsl":
        # Native lookups use the host's far plane. Exported terrain has a known endpoint beyond it.
        source = replace_one(source, "    bool sky,\n    float skylight,", "    bool sky,\n    bool exportedSurface,\n    float skylight,")
        return replace_one(source, "    float fog_end = far;", "    float fog_end = exportedSurface ? max(far, ray_length) : far;")
    if name == "program/d3_ao.fsh":
        anchor = "#if SHADER_AO == SHADER_AO_SSAO"
        source = replace_one(source, anchor + '\n#include "/include/lighting/ao/ssao.glsl"',
                             GLSL + '\n' + anchor + '\n#include "/include/lighting/ao/ssao.glsl"')
        anchor = "    float depth = texelFetch(combined_depth_tex, view_texel, 0).x;"
        source = replace_one(source, anchor, anchor + """
    vec4 hb = depth >= 1.0 ? horizonSurface(view_texel) : vec4(0.0);
    if (hb.w > 0.0) depth = max(hand_depth, horizonDepth(depth, hb.w));""")
        source = replace_one(source, "    vec3 scene_pos = view_to_scene_space(view_pos);",
                             "    if (hb.w > 0.0) view_pos = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.w);\n    vec3 scene_pos = view_to_scene_space(view_pos);")
        source = replace_one(source, "    vec3 view_normal =", """    if (hb.w > 0.0) {
        uint nl = uint(hb.y);
        world_normal = decode_unit_vector(vec2(nl & 255u, (nl >> 8) & 255u) / 255.0);
    }
    vec3 view_normal =""")
        anchor = "    vec2 history_data = max0(texture(colortex14, previous_screen_pos.xy).xy);"
        source = replace_one(source, anchor, anchor + """
    // Age is signed only for a 3LR surface. Preserve Photon filtering on native history.
    ivec2 historySize = textureSize(colortex14, 0);
    vec2 hbHistory = texelFetch(colortex14, clamp(ivec2(previous_screen_pos.xy * historySize),
                                                 ivec2(0), historySize - 1), 0).xy;
    if (hb.w > 0.0 || hbHistory.y < 0.0) history_data = hbHistory;""")
        source = replace_one(source, "        float history_weight = pixel_age / (pixel_age + 1.0);", """        float history_weight = pixel_age / (pixel_age + 1.0);
        if (hb.w > 0.0 || history_data.y < 0.0) {
            history_weight = hb.w > 0.0 && history_data.y < 0.0
                ? 0.72 * exp2(-abs(hb.w + history_data.y) / max(0.25, hb.w * 0.002)) : 0.0;
        }""")
        return replace_one(source, "    if (is_hand) {", """    if (hb.w > 0.0) ambient_history_data = vec2(1.0 - depth, -hb.w);
    if (is_hand) {""")
    if name in {"include/lighting/ao/gtao.glsl", "include/lighting/ao/ssao.glsl"}:
        gtao = name.endswith("/gtao.glsl")
        uv, center, screen, offset = (("ray_pos", "view_pos", "screen_pos", "offset") if gtao else
                                      ("sample_uv", "position_view", "position_screen", "offset_view"))
        start = "        if (depth == 1.0 || depth < hand_depth || depth == " + screen + ".z)"
        end = "            - " + center + ";"
        a = source.index(start)
        b = source.index(end, a) + len(end)
        original = source[a:b]
        return replace_one(source, original, f"""        vec3 {offset};
        if (depth == 1.0) {{
            float axial = horizonSurface(texel).w;
            if (axial <= 0.0) continue;
            {offset} = horizonAtZ(screen_to_view_space(vec3({uv}, 0.5), true), axial) - {center};
        }} else {{
            if (depth < hand_depth || depth == {screen}.z) continue;
            {offset} = screen_to_view_space(combined_projection_matrix_inverse, vec3({uv}, depth), true) - {center};
        }}
        if (dot({offset}, {offset}) < 1e-6) continue;""")
    anchor = "void main() {"
    if name == "program/c4_taa_exposure.fsh":
        anchor = "vec3 get_closest_fragment("
    elif name == "program/d4_deferred_shading.fsh":
        anchor = '#include "/include/lighting/shadows/ssrt.glsl"'
    elif name == "program/c1_blend_layers.fsh":
        anchor = '#ifdef LOD_MOD_ACTIVE\n#include "/include/misc/distant_water.glsl"'
    post_translucent = name != "program/d4_deferred_shading.fsh"
    layers = LAYER_GLSL if post_translucent else ""
    border_fog = BORDER_FOG_GLSL if name in {"program/d4_deferred_shading.fsh", "program/c1_blend_layers.fsh"} else ""
    rays = {"program/c1_blend_layers.fsh": RAY_GLSL + REFLECTION_GLSL,
            "program/d4_deferred_shading.fsh": RAY_GLSL + SHADOW_GLSL,
            "program/c4_taa_exposure.fsh": ZOOM_AA_GLSL}.get(name, "")
    source = replace_one(source, anchor, "#define HORIZON_TERRAIN_INPUT\n" + GLSL + layers + border_fog + rays + "\n" + anchor)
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
    bool centerMatches = false;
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
                    if (all(equal(p, historyCenter))) centerMatches = matches;
                    if (matches && x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                        vec2 weight = 1.0 - abs(fract(historyPos - 0.5) - vec2(x,y));
                        matchingHistory += vec4(previousSample.rgb, 1.0) * (weight.x * weight.y);
                    }
                }
            }
        }
    }""")
        source = replace_one(source, "    current_color = mix(history_color, current_color, alpha);", """    if (horizonCurrentFrame) {
        if (abs(gbufferProjection[1][1]) > 4.0 && horizonDepthTag <= -1.0)
            current_color = horizonZoomEdge(horizonColorTexel, current_color);
        bool stationary = length((previous_uv - uv) * view_res) < 0.2;
        if (validLodHistory || (stationary && centerMatches))
            current_color = mix(history_color, current_color, 1.0 - (stationary ? 0.90 : 0.80) * offcenter_rejection);
        else if (matchingHistory.a > 0.0) {
            // On silhouettes only reuse the bilinear taps on this surface. A full Catmull-Rom footprint crosses layers.
            vec3 edge = reinhard(max0(matchingHistory.rgb / matchingHistory.a));
            edge = clamp(edge, current_color - 0.10, current_color + 0.10);
            current_color = mix(current_color, edge, 0.60 * matchingHistory.a * offcenter_rejection);
        } else if (abs(gbufferProjection[1][1]) <= 4.0 || horizonDepthTag > -1.0)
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
        source = replace_one(source, "                depth0 == 1.0,\n                skylight,", "                depth0 == 1.0,\n                hb.frontZ > 0.0,\n                skylight,")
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
        source = replace_one(source, "            // Calculate distant shadows",
                             "#ifdef SHADOW_SSRT\n            if (hbVisible) shadow_distance_fade = 1.0;\n#endif\n            // Calculate distant shadows")
        source = replace_one(source, "                shadow_distant = get_screen_space_shadows(", """                if (hbLeaf) {
                    shadow_distant = horizonLeafShadow(position_view, view_light_dir, sss_depth_distant)
                        * get_lightmap_light_leak_prevention(light_levels.y);
                } else if (hbVisible) {
                    shadow_distant = horizonContactShadow(position_view, flat_normal, view_light_dir)
                        * get_lightmap_light_leak_prevention(light_levels.y);
                } else shadow_distant = get_screen_space_shadows(""")
        source = replace_one(source, "    // Check for LoD terrain", """    float hbScale;
    vec2 hbTexel;
    vec4 hb = vec4(0.0);
    if (depth >= 1.0) hb = horizonSurface(texel, hbScale, hbTexel);
    bool hbVisible = depth >= 1.0 && hb.w > 0.0;
    bool hbLeaf = hbVisible && (uint(max(hb.z, 0.0)) & 255u) == 4u;
    if (hbVisible) depth = max(hand_depth, horizonDepth(depth, hb.w));

    // Check for LoD terrain""")
        source = replace_one(source, "    vec3 position_scene = view_to_scene_space(position_view);", """    if (hbVisible) position_view = horizonAtZ(screen_to_view_space(vec3(uv, 0.5), true), hb.w);
    vec3 position_scene = view_to_scene_space(position_view);""")
        source = replace_one(source, "        uint overlay_id =", """        if (hbVisible) {
            uint nl = uint(hb.y), kind = uint(max(hb.z, 0.0)) & 255u;
            albedo = horizonAlbedo(hb, hbTexel, hbScale);
            flat_normal = decode_unit_vector(vec2(nl & 255u, (nl >> 8) & 255u) / 255.0);
            light_levels = vec2((nl >> 20) & 15u, (nl >> 16) & 15u) / 15.0;
            material_mask = (kind == 1u || hbLeaf) ? 5u : kind == 3u ? 36u : 0u;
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
        # The AO pass tags exported samples with negative axial distance in history.y.
        # Reject sky and unrelated depths when upsampling across the native/LOD silhouette.
        for suffix, coord in (("00", "i"), ("10", "p10"), ("01", "p01"), ("11", "p11")):
            before = f"float ambient_depth_{suffix} = texelFetch(colortex14, {coord}, 0).x;"
            source = replace_one(source, before, before.replace("float ", "vec2 ").replace(".x;", ".xy;"))
            weight = f"depth_weight(ambient_depth_{suffix})"
            tap = f"ambient_depth_{suffix}"
            source = replace_one(source, weight,
                f"(hbVisible ? ({tap}.y < 0.0 ? exp2(-abs(-{tap}.y - hb.w) / max(0.25, hb.w * 0.002)) : 0.0)"
                f" : ({tap}.y < 0.0 ? 0.0 : depth_weight({tap}.x)))")
        source = replace_one(source, "            ambient_upscaled = ambient_00;",
                             "            ambient_upscaled = hbVisible || ambient_depth_00.y < 0.0 ? vec4(1.0, 0.0, 0.5, 0.5) : ambient_00;")
        source = replace_one(source, "        // No AO/bent normal on hand", """        if (hbVisible) {
            ao *= 1.0 - 0.58 * float(uint(max(hb.z, 0.0)) >> 16) / 255.0;
            if (weight_sum <= eps) bent_normal = normal;
        }
        // No AO/bent normal on hand""")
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
        reflectionScreen.z = -1.0; // This water has a valid exported ray origin.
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


FILES = {"program/d3_ao.fsh", "include/lighting/ao/gtao.glsl", "include/lighting/ao/ssao.glsl",
         "include/misc/distant_water.glsl", "include/lighting/specular_lighting.glsl", "program/gbuffers_all_translucent.fsh", "include/buffers.glsl", "include/lighting/shadows/ssrt.glsl", "include/fog/overworld/raymarched.glsl", "program/d4_deferred_shading.fsh", "program/c0_vl.fsh",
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
