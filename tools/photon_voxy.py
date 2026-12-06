"""Adapt the pinned Photon 1.4 native Voxy pipeline to Arke's fullscreen passes."""
import re
from pathlib import Path

ASSETS = Path(__file__).with_name("photon_voxy")
WORLDS = {"world0": "WORLD_OVERWORLD", "world-1": "WORLD_NETHER", "world1": "WORLD_END"}
VERTEX = """#version 400 compatibility
void main() { gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0); }
"""
FORMATS = """
const int colortex21Format = RGBA32F;
const bool colortex21Clear = false;
const int colortex17Format = RGBA32F;
const int colortex18Format = RGBA32F;
const int colortex19Format = R32F;
const int colortex20Format = R32F;
const bool colortex17Clear = true;
const bool colortex18Clear = true;
const bool colortex19Clear = true;
const bool colortex20Clear = true;
const vec4 colortex19ClearColor = vec4(1.0, 1.0, 1.0, 1.0);
const vec4 colortex20ClearColor = vec4(1.0, 1.0, 1.0, 1.0);
const vec4 colortex17ClearColor = vec4(0.125, 0.25, 0.5, 0.0);
const vec4 colortex18ClearColor = vec4(0.125, 0.25, 0.75, 0.0);
"""
VOXY_UNIFORMS = """
#include "/include/horizon/format.glsl"
uniform sampler2D colortex19;
uniform sampler2D colortex20;
#define vxDepthTexOpaque colortex19
#define vxDepthTexTrans colortex20
#define vxProj hbProjection(gbufferProjection,1.0,max(2.0,hbRadius()))
#define vxProjInv inverse(vxProj)
#define vxProjPrev hbProjection(gbufferPreviousProjection,1.0,max(2.0,texelFetch(colortex17,ivec2(4,0),0).y))
#define combined_near near
#define combined_far (hbActive() ? hbRadius() : far)
#define combined_projection_matrix (hbActive() ? hbProjection(gbufferProjection,near,combined_far) : gbufferProjection)
#define combined_projection_matrix_inverse (hbActive() ? inverse(combined_projection_matrix) : gbufferProjectionInverse)
"""

def replace(s, old, new):
    if s.count(old) != 1:
        raise ValueError("Unexpected Photon 1.4 source at " + old[:80])
    return s.replace(old, new)


def translucent_shader(source):
    uniforms = """
uniform sampler2D depthtex0, depthtex1, noisetex, colortex4, colortex5, colortex7, colortex8, colortex13;
uniform mat4 gbufferModelView, gbufferModelViewInverse, gbufferProjection, gbufferProjectionInverse;
uniform mat4 gbufferPreviousModelView, gbufferPreviousProjection, shadowModelView, shadowModelViewInverse;
uniform mat4 shadowProjection, shadowProjectionInverse;
uniform vec3 cameraPosition, previousCameraPosition, light_dir, sun_dir, moon_dir;
uniform vec2 view_res, view_pixel_size, taa_offset;
uniform float near, far, frameTimeCounter, rainStrength, wetness, sunAngle, blindness, nightVision;
uniform float darknessFactor, eyeAltitude, eye_skylight, biome_cave, biome_may_rain, biome_may_snow;
uniform float time_sunrise, time_noon, time_sunset, time_midnight;
uniform int worldTime, moonPhase, frameCounter, isEyeInWater;
struct VoxyFragmentParameters {
    vec4 sampledColour, tinting;
    vec3 normal, positionView;
    vec2 lightMap;
    uint customId;
    float thickness;
};
#include "/include/horizon/sample.glsl"
"""
    s = replace(source, '#include "/include/global.glsl"', '#include "/include/global.glsl"\n' + uniforms)
    start = s.index("    // Discard if vanilla opaque")
    end = s.index("    // Get light colors", start)
    s = s[:start] + s[end:]
    start = s.index("    // from Cortex")
    end = s.index("    uint material_mask", start)
    s = s[:start] + "    vec3 normal = parameters.normal;\n" + s[end:]
    start = s.index("    vec3 pos_screen")
    end = s.index("    vec3 pos_scene", start)
    s = s[:start] + "    vec3 pos_view = parameters.positionView;\n" + s[end:]
    start = s.index("    vec3 back_pos_view")
    end = s.index("    // Get material", start)
    s = s[:start] + "    float layer_dist = parameters.thickness;\n" + s[end:]
    return "/* RENDERTARGETS: 13,16 */\n" + s + (ASSETS/"translucent_main.glsl").read_text()


def virtual_sources(native):
    """All names relative to shaders/. Preserve original shader code and feature options."""
    changes = {}
    def edit(name, old, new):
        changes[name] = replace(changes.get(name, native[name]), old, new)

    buffers = native["include/buffers.glsl"]
    # The Arke pack loader reads declarations from final even if no Iris mod is present.
    changes["include/buffers.glsl"] = replace(replace(buffers, "#ifdef VOXY", "#if 1"), "#endif\n*/", "#endif\n" + FORMATS + "*/")
    path = "include/misc/lod_mod_support.glsl"
    s = native[path]
    start = s.index("uniform sampler2D vxDepthTexOpaque;")
    end = s.index("#define combined_depth_tex", start)
    s = s[:start] + VOXY_UNIFORMS + "\n" + s[end:]
    s = replace(s, "#define lod_depth_tex_scale 1.0", "#define lod_depth_tex_scale taau_render_scale")
    changes[path] = replace(s, "(vxRenderDistance * 16)", "combined_far")
    # Runtime gates for compile-time Voxy branches that would otherwise affect native pixels at F9.
    path = "include/fog/simple_fog.glsl"
    s = native[path]
    start = s.index("float border_fog(")
    end = s.index("vec4 common_fog(", start)
    function = s[start:end]
    native_fog = function.replace("#ifndef LOD_MOD_ACTIVE", "#if 1").replace("float border_fog(", "float hbNativeBorderFog(")
    changes[path] = s[:start] + native_fog + function.replace("#ifndef LOD_MOD_ACTIVE",
        "#ifdef VOXY\n    if (!hbActive()) return hbNativeBorderFog(scene_pos,world_dir);\n#endif\n#ifndef LOD_MOD_ACTIVE",1) + s[end:]
    path = "include/lighting/shadows/ssrt.glsl"
    old = "    bool hit = raymarch_shadow(\n        depthtex1,"
    start = native[path].index(old)
    end = native[path].index(");", start)+2
    vanilla_ray = native[path][start:end].replace("bool hit =", "bool nativeHit =")
    edit(path, "    // Which depth map", "    if (!hbActive()) {\n" + vanilla_ray +
         "\n        return float(!nativeHit) * get_lightmap_light_leak_prevention(skylight);\n    }\n    // Which depth map")
    edit(path,"if (dithered_pos.z < 0.0)", "if (hbActive() && dithered_pos.z < 0.0)")
    edit("include/misc/raytracer.glsl","if (ray_pos.z < 0.0)", "if (hbActive() && ray_pos.z < 0.0)")
    edit("include/lighting/specular_lighting.glsl", "    screen_pos = view_to_screen_space(SSRT_PROJECTION_MATRIX",
         "    if (hbActive()) screen_pos = view_to_screen_space(SSRT_PROJECTION_MATRIX")
    path = "program/d2_clouds_upscaling.fsh"
    edit(path,"/* RENDERTARGETS: 11,12 */", "// The virtual Voxy variant also writes combined depth.")
    edit(path,"    if (depth >= 1.0 && !is_lod) {","    if (!hbActive()) combined_depth = texelFetch(depthtex1,dst_texel,0).r;\n    else if (depth >= 1.0 && !is_lod) {")
    for path in ("program/d3_ao.fsh","program/d4_deferred_shading.fsh"):
        edit(path,"    fix_hand_depth(depth_mc, is_hand);","    fix_hand_depth(depth_mc, is_hand);\n#ifdef VOXY\n    if (!hbActive()) depth = depth_mc;\n#endif")
    path = "program/d4_deferred_shading.fsh"
    edit(path,"void main() {",'#include "/include/horizon/sample.glsl"\nvoid main() {')
    edit(path,"        // No AO/bent normal on hand","""        if (is_lod) {
            vec4 bed, front;
            if (hbLayers(texel,bed,front)) ao *= 1.0 - 0.58 * float((uint(bed.z)>>8)&255u)/255.0;
        }
        // No AO/bent normal on hand""")
    edit("program/c0_vl.fsh","    if (depth0 == 1.0) {","    if (is_lod_terrain(depth0,depth_lod)) {")
    path = "program/c1_blend_layers.fsh"
    edit(path,"void main() {",'#include "/include/horizon/sample.glsl"\nvoid main() {')
    edit(path,"    bool is_translucent_lod = front_depth_lod != back_depth_lod;", """    vec4 hbBed = vec4(0.0), hbFront = vec4(0.0);
    bool is_translucent_lod = false;
    if (back_depth == 1.0) {
        hbLayers(texel,hbBed,hbFront);
        is_translucent_lod = hbFront.w > 0.0;
    }""")
    edit(path,"    if (front_depth_lod != back_depth_lod) {","    if (is_translucent_lod) {")
    edit(path,"bool is_water = min_of(gbuffer_data) > eps;", "bool is_water = (uint(hbFront.z) & (2u<<16)) != 0u;")
    edit(path,"length_knowing_direction(\n                        lod_position_world - back_position_world,\n                        direction_world\n                    )",
         "max(0.0, (hbBed.w > 0.0 ? hbBed.w : hbRadius()) - hbFront.w) / max(0.0001,-normalize(lod_position_view).z)")
    # Recover the positions on the current ray before refraction and fog consume them.
    # Two distinct raw axial depths can share the same R32F projected depth.
    edit(path, "    vec3 front_position_scene =", """    if (front_is_lod_terrain) {
        float axial = hbFront.w > 0.0 ? hbFront.w : hbBed.w;
        front_position_view *= axial / max(-front_position_view.z, 0.00001);
    }
    vec3 front_position_scene =""")
    edit(path, "    vec3 back_position_world\n", """    if (back_is_lod_terrain && hbBed.w > 0.0)
        back_position_view *= hbBed.w / max(-back_position_view.z, 0.00001);
    vec3 back_position_world
""")
    edit(path, "        float z_lod = screen_to_view_space_depth(\n            lod_projection_matrix_inverse,\n            front_depth_lod\n        );",
         "        float z_lod = hbFront.w;")
    edit(path, "                lod_position_world\n", """                lod_position_view *= hbFront.w / max(-lod_position_view.z, 0.00001);
                lod_position_world
""")
    edit("program/gbuffers_all_translucent.fsh", "if (normal.y > 0.99)", "if (hbActive() && normal.y > 0.99)")
    edit("program/final.fsh", "            dhProjectionInverse,", "            lod_projection_matrix_inverse,")
    changes["program/horizon_translucent.glsl"] = translucent_shader(native["program/voxy_translucent.glsl"])
    for name in ("format","sample","unpack","timing"):
        changes["include/horizon/"+name+".glsl"] = (ASSETS/(name+".glsl")).read_text()
    # Arke automatically flips post-pass outputs. Shift program-specific settings with their programs.
    def shift(m):
        return m[1]+str(int(m[2] or "0")+1)
    changes["shaders.properties"] = re.sub(
        r"(?:(?<=/)|(?<=flip\.)|(?<=scale\.)|(?<=blend\.))(deferred|composite)(\d*)(?=[_.])",
        shift, native["shaders.properties"])
    changes["shaders.properties"] += "\nsize.buffer.colortex21 = 1 1\n"
    for world, define in WORLDS.items():
        for name,source in native.items():
            match = re.fullmatch(world+r"/(deferred|composite)(\d*)(_.*)?\.(fsh|vsh|csh)",name)
            if not match:
                if name in (f"{world}/final.fsh", f"{world}/gbuffers_water.fsh"):
                    changes[name] = replace(source, "#version 400 compatibility", "#version 400 compatibility\n#define VOXY")
                continue
            group, index, suffix, stage = match.groups()
            dest = f"{world}/{group}{int(index or 0)+1}{suffix or ''}.{stage}"
            enabled = (group == "deferred" and index in ("1","2","3","4") or
                       group == "composite" and index in ("","1","2","4"))
            if enabled and stage == "fsh":
                source = replace(source,"#version 400 compatibility","#version 400 compatibility\n#define VOXY")
            changes[dest] = source
        for stage,inc in (("deferred","include/horizon/unpack.glsl"),("composite","program/horizon_translucent.glsl"),
                          ("deferred6","include/horizon/timing.glsl")):
            changes[f"{world}/{stage}.vsh"] = VERTEX
            changes[f"{world}/{stage}.fsh"] = f'#version 400 compatibility\n#define {define}\n#define fsh\n#define VOXY\n#include "/{inc}"\n'
    return changes
