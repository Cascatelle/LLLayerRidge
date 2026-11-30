"""Build a local Photon 1.4 variant that consumes HorizonBedrock's Arke terrain input."""
import argparse
from pathlib import Path
import os
import re
import tempfile
import zipfile


GLSL = """uniform sampler2D colortex15;

// HorizonBedrock v1: RGB24, octahedral normal + sky/block light, material or water, axial distance.
vec3 horizonAxis(vec4 row) {
    uint signs = uint(-1024.0 - row.w);
    return row.xyz * vec3((signs & 1u) != 0u ? -1.0 : 1.0,
                          (signs & 2u) != 0u ? -1.0 : 1.0,
                          (signs & 4u) != 0u ? -1.0 : 1.0);
}
vec4 horizonSurface(ivec2 pixel) {
    ivec2 extent = textureSize(colortex15, 0);
    vec2 center = vec2(pixel) + 0.5;
#if defined TAA && defined TAAU
    center -= 0.5 * vec2(extent) * taa_offset;
#elif defined TAA
    center -= 0.33 * vec2(extent) * taa_offset;
#endif
    vec2 uv = center / (taau_render_scale * vec2(extent));
    float axialScale = 1.0;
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
    if (sampleData.z < 0.0 && abs(axialScale - 1.0) > 0.00001) {
        uint waterBits = uint(-sampleData.z);
        uint distance = uint(clamp(round(float(waterBits >> 10) / axialScale), 1.0, 16383.0));
        uint updated = (distance << 10) | (waterBits & 1023u);
        // The fractional light field depends on the exponent of its packed integer.
        float skyBits = findMSB(updated) == findMSB(waterBits) ? fract(-sampleData.z) : 0.0;
        sampleData.z = -(float(updated) + skyBits);
    }
    return sampleData;
}
float horizonWaterZ(vec4 surface) {
    return surface.z < 0.0 ? float(uint(-surface.z) >> 10) * 0.5 : 0.0;
}
float horizonFrontZ(vec4 surface) {
    return surface.z < 0.0 ? horizonWaterZ(surface) : surface.w;
}
float horizonBorder(float nativeFog, vec3 scene) {
    float radius = texelFetch(colortex15, ivec2(0), 0).x;
    return radius > 1.0 ? exp2(-2.4 * dot(scene.xz, scene.xz) / (radius * radius)) : nativeFog;
}
float horizonDepth(float scene, float distanceZ) {
    if (scene < 1.0 || distanceZ <= 0.0) return scene;
    vec4 clip = gbufferProjection * vec4(0.0, 0.0, -distanceZ, 1.0);
    return clamp(clip.z / clip.w * 0.5 + 0.5, 0.0, 0.99999994);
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
    if name == "program/gbuffers_all_translucent.fsh":
        # The native water mesh can extend past the native opaque bed at a chunk boundary.
        fetch = GLSL.split("float horizonWaterZ", 1)[0]
        source = replace_one(source, "void main() {", "#define HORIZON_TERRAIN_INPUT\n" + fetch + "\nvoid main() {")
        source = replace_one(source, "    vec3 scene_back_pos = view_to_scene_space(view_back_pos);", """    if (depth1 >= 1.0) {
        float bedZ = horizonSurface(ivec2(gl_FragCoord.xy)).w;
        if (bedZ > -position_view.z) view_back_pos *= bedZ / max(-view_back_pos.z, 0.00001);
    }
    vec3 scene_back_pos = view_to_scene_space(view_back_pos);""")
        return replace_one(source, "#ifdef LOD_MOD_ACTIVE\n            mat3 tbn_fixed", "#if defined(LOD_MOD_ACTIVE) || defined(HORIZON_TERRAIN_INPUT)\n            mat3 tbn_fixed")
    if name == "include/lighting/shadows/ssrt.glsl":
        return replace_one(source, "        float z_ray = screen_to_view_space_depth(", """#ifdef HORIZON_TERRAIN_INPUT
        ivec2 hbTexel = ivec2(dithered_pos.xy * view_res * taau_render_scale);
        depth = horizonDepth(depth, horizonSurface(hbTexel).w);
#endif
        float z_ray = screen_to_view_space_depth(""")
    anchor = "void main() {"
    if name == "program/c4_taa_exposure.fsh":
        anchor = "vec3 get_closest_fragment("
    elif name == "program/d4_deferred_shading.fsh":
        anchor = '#include "/include/lighting/shadows/ssrt.glsl"'
    source = replace_one(source, anchor, "#define HORIZON_TERRAIN_INPUT\n" + GLSL + "\n" + anchor)
    if name == "program/c4_taa_exposure.fsh":
        # Keep Photon's closest native fragment (including silhouette dilation).
        # Arke stores axial block distance, including terrain past the native far plane.
        return replace_one(source, "    vec3 closest_scene = view_to_scene_space(closest_view);", """    if (!is_lod && closest.z >= 1.0) {
        float terrainZ = horizonFrontZ(horizonSurface(texel));
        if (terrainZ > 0.0) {
            closest.xy = (vec2(texel) + 0.5) * view_pixel_size / taau_render_scale;
            closest_view = screen_to_view_space(vec3(closest.xy, 0.5), false, false);
            closest_view *= terrainZ / max(-closest_view.z, 0.00001);
        }
    }
    vec3 closest_scene = view_to_scene_space(closest_view);""")
    if name == "program/d4_deferred_shading.fsh":
        source = replace_one(source, "    // Check for LoD terrain", """    vec4 hb = horizonSurface(texel);
    bool hbVisible = depth >= 1.0 && hb.w > 0.0;
    if (hbVisible) depth = horizonDepth(depth, hb.w);

    // Check for LoD terrain""")
        source = replace_one(source, "    vec3 position_scene = view_to_scene_space(position_view);", """    if (hbVisible) position_view *= hb.w / max(-position_view.z, 0.00001);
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
        source = replace_one(source, "        // Rain puddles", "        }\n\n        // Rain puddles")
        source = replace_one(source, "= border_fog(position_scene, direction_world);",
                             "= horizonBorder(border_fog(position_scene, direction_world), position_scene);")
        source = replace_one(source, "        if (is_hand) {\n            ao = 1.0;", """        if (is_hand || hbVisible) {
            ao = hbVisible ? 1.0 - 0.58 * float(uint(max(hb.z, 0.0)) >> 16) / 255.0 : 1.0;""")
        return source
    if name == "program/c1_blend_layers.fsh":
        # Decide ownership using the native transparent and solid depths before injecting LOD depth.
        source = replace_one(source, "    float front_depth = texelFetch(depthtex0, texel, 0).x;", """    vec4 hbWater = horizonSurface(texel);
    float nativeFront = texelFetch(depthtex0, texel, 0).r;
    float nativeBack = texelFetch(depthtex1, texel, 0).r;
    float waterZ = horizonWaterZ(hbWater);
    bool hbWaterVisible = waterZ > 0.0 && (nativeFront >= 1.0 ||
        (nativeFront == nativeBack && horizonDepth(1.0, waterZ + 0.26) < nativeFront));
    float front_depth = hbWaterVisible ? horizonDepth(1.0, waterZ) : horizonDepth(nativeFront, hbWater.w);""")
        source = replace_one(source, "#define SSRT_LOD", "// Reflections use Arke's scene depth.")
        source = replace_one(source, "#ifdef LOD_MOD_ACTIVE\nuniform sampler2D colortex8;",
                             "uniform sampler2D colortex8;")
        source = replace_one(source, 'cloud_shadows.glsl"\n#endif\n#endif', 'cloud_shadows.glsl"\n#endif')
        source = replace_one(source, '#ifdef LOD_MOD_ACTIVE\n#include "/include/misc/distant_water.glsl"\n#endif',
                             '#include "/include/misc/distant_water.glsl"')
        source = replace_one(source, "    // Blend layers", """    if (hbWaterVisible) {
        uint packedWater = uint(-hbWater.z);
        vec3 tint = vec3(packedWater & 7u, (packedWater >> 3) & 15u, (packedWater >> 7) & 7u) / vec3(7.0,15.0,7.0);
        vec3 waterView = front_position_view * (horizonWaterZ(hbWater) / max(-front_position_view.z, 0.00001));
        vec3 waterWorld = view_to_scene_space(waterView) + cameraPosition;
        float bedZ = nativeBack < 1.0 ? -back_position_view.z : hbWater.w;
        float thickness = bedZ > 0.0 ? max(0.0, bedZ - waterZ) *
            length(waterView) / max(-waterView.z, 0.00001) : 64.0;
        uint nl = uint(hbWater.y);
        vec2 light = hbWater.w > 0.0 ? vec2((nl >> 20) & 15u, (nl >> 16) & 15u) / 15.0 : vec2(0.0, 1.0);
        float bins = exp2(min(5.0, 23.0 - float(findMSB(packedWater))));
        float fraction = fract(-hbWater.z);
        if (fraction > 0.0 && bins >= 8.0)
            light.y = clamp((round(fraction * bins) - 1.0) / (0.5 * bins - 2.0), 0.0, 1.0);
        vec4 water = draw_distant_water(front_position_screen, waterView, waterWorld,
            direction_world, vec3(0.0,1.0,0.0), tint, light, length(waterView), thickness);
        translucent_color = water;
    }

    // Blend layers""")
        source = replace_one(source, "    vec3 front_position_scene = view_to_scene_space(front_position_view);", """    if (hbWaterVisible) front_position_view *= waterZ / max(-front_position_view.z, 0.00001);
    vec3 front_position_scene = view_to_scene_space(front_position_view);""")
        source = replace_one(source, "    vec3 back_position_world\n        = view_to_scene_space(back_position_view)", """    if (nativeBack >= 1.0 && hbWater.w > 0.0)
        back_position_view *= hbWater.w / max(-back_position_view.z, 0.00001);
    vec3 back_position_world
        = view_to_scene_space(back_position_view)""")
        source = replace_one(source, "        border_fog(front_position_scene, direction_world)",
                             "        horizonBorder(border_fog(front_position_scene, direction_world), front_position_scene)")
    # Pass front and solid depth separately so water keeps its thickness.
    pattern = r"texelFetch\((depthtex[01]|depth_sampler), (\w+), 0\)\.x"
    def replace_depth(match):
        sample = f"horizonSurface({match[2]})"
        depth = sample + ".w" if match[1] == "depthtex1" else f"horizonFrontZ({sample})"
        return f"horizonDepth({match[0]}, {depth})"
    source, count = re.subn(pattern, replace_depth, source)
    if not count:
        raise ValueError("Missing depth reads in " + name)
    return source


FILES = {"include/misc/distant_water.glsl", "program/gbuffers_all_translucent.fsh", "include/buffers.glsl", "include/lighting/shadows/ssrt.glsl", "program/d4_deferred_shading.fsh", "program/c0_vl.fsh",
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
