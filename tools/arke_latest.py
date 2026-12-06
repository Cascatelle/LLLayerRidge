"""Audited original Bliss 2.1.2 (Chocapic13 edit) and iterationRP Alpha 0.8.31."""
import re
import zipfile

from arke_dual_common import (FEEDBACK_SIZE, FORMATS, VERTEX, archive_digest, asset,
                              dual_sources, shift_programs, shift_properties)
from arke_dual_variants import runtime_variants

BLISS = "f41db92acc585fe9ffe0cc124d6ecaea27cef9ded91129ebc2a8e60226947b2c"
ITERATION = "334d0b0dadb5e2b927b992f2b93596c4cc1a518305c1e2a9b175c754a4d946e8"
INCLUDE = '#include "/include/horizon/bindings.glsl"\n'
SUFFIXES = (".glsl", ".fsh", ".vsh", ".csh", ".gsh", ".properties")


def once(s, anchor, replacement):
    if s.count(anchor) != 1:
        raise ValueError("Expected one original shader anchor: " + anchor[:64])
    return s.replace(anchor, replacement, 1)


def entry(source, addition):
    line = re.search(r"(?m)^#version[^\n]*\n", source)
    if not line:
        raise ValueError("Missing GLSL version")
    return source[:line.end()] + addition + source[line.end():]


def wrappers(out, worlds, slot, include, extra=""):
    for prefix, dimension in worlds.items():
        out[prefix + slot + ".vsh"] = VERTEX
        out[prefix + slot + ".fsh"] = ("#version 400 compatibility\n" + dimension + "\n" + extra
                                      + '#include "/include/horizon/' + include + '.glsl"\n')


def bliss(native):
    worlds = {"world0/": "#define OVERWORLD_SHADER", "world-1/": "#define NETHER_SHADER",
              "world1/": "#define END_SHADER"}
    out = {}
    # The original entries are GLSL 120. Use their existing EXT_gpu_shader4 fetch spelling.
    fmt = asset("format.glsl").replace("texelFetch(", "hbFetch(")
    out["include/horizon/bindings.glsl"] = (
        "#ifndef HB_BLISS_BINDINGS\n#define HB_BLISS_BINDINGS\n"
        "#if __VERSION__ < 130\n#define hbFetch texelFetch2D\n#else\n#define hbFetch texelFetch\n#endif\n"
        + fmt + """
uniform mat4 gbufferProjection,gbufferProjectionInverse,gbufferPreviousProjection;
uniform sampler2D colortex19,colortex20;
#define dhDepthTex colortex20
#define dhDepthTex1 colortex19
#define dhNearPlane 1.0
#define dhFarPlane max(2.0,hbRadius())
#define dhRenderDistance int(dhFarPlane)
#define dhProjection hbProjection(gbufferProjection,1.0,dhFarPlane)
#define dhPreviousProjection hbProjection(gbufferPreviousProjection,1.0,max(2.0,hbFetch(colortex17,ivec2(4,0),0).y))
mat4 hbInverseProjection(mat4 p, float f) {
    p[2][3]=(1.0-f)/(2.0*f); p[3][3]=(1.0+f)/(2.0*f); return p;
}
#define dhProjectionInverse hbInverseProjection(gbufferProjectionInverse,dhFarPlane)
#endif
""")
    decl = re.compile(r"(?m)^[ \t]*uniform\s+(?:sampler2D|mat4|float|int)\s+(?:dh(?:DepthTex1?|NearPlane|FarPlane|RenderDistance|ProjectionInverse|Projection|PreviousProjection)|gbuffer(?:PreviousProjection|ProjectionInverse|Projection))\s*;")
    for name, s in native.items():
        if name.endswith(".properties"): continue
        if name == "dimensions/DH_translucent.fsh":
            s = once(s, "const in float dhNearPlane, const in float far", "const in float localNear, const in float far")
            s = once(s, "(dhNearPlane * far) / (depth * (dhNearPlane - far) + far)", "(localNear * far) / (depth * (localNear - far) + far)")
        s = decl.sub("", s)
        if name.startswith(("world0/", "world1/", "world-1/")) and name.endswith((".fsh", ".vsh")):
            s = entry(s, INCLUDE)
        if re.search(r"(?m)^\s*#\s*(?:if|elif)[^\n]*\bDISTANT_HORIZONS\b", s):
            s = runtime_variants(s, ("DISTANT_HORIZONS",))
        if s != native[name]: out[name] = s
    offsets = {"deferred": 1, "composite": 1}
    moved, removed = shift_programs({**native, **out}, offsets)
    out.update(moved)
    trans = out["dimensions/DH_translucent.fsh"]
    trans = re.sub(r"(?m)^(?:flat )?varying ", "", trans)
    trans = once(trans, "void main() {", "void hbShadeWater() {")
    trans = once(trans, '#include "/lib/settings.glsl"', '#include "/lib/settings.glsl"\n#undef DH_OVERDRAW_PREVENTION')
    # The original writes blended draw buffers. Fullscreen writes happen after the host water draw.
    trans = trans.replace("gl_FragData[0]", "hbShaded").replace("gl_FragData[1]", "hbMask")
    trans = once(trans, "void hbShadeWater() {", "vec4 hbShaded, hbMask;\nvoid hbShadeWater() {")
    main = asset("bliss_water_main.glsl").replace("    vec4 shaded=gl_FragData[0];", "    gl_FragData[1]=hbMask;\n    vec4 shaded=hbShaded;")
    out["include/horizon/bliss_water.glsl"] = "#define varying in\n#define texelFetch2D texelFetch\n#define texture2DLod textureLod\n" + INCLUDE + trans + "\n" + main
    out["include/horizon/bliss_opaque.glsl"] = asset("bliss_opaque.glsl")
    wrappers(out, worlds, "deferred", "bliss_opaque", "/*\n" + FORMATS + "*/\n")
    wrappers(out, worlds, "composite", "bliss_water")
    for world in worlds:
        out[world + "composite.vsh"] = VERTEX.replace("void main() {", """uniform sampler2D colortex4;
flat out vec4 dailyWeatherParams0,dailyWeatherParams1;
void main() {
    dailyWeatherParams0=vec4(texelFetch(colortex4,ivec2(1,1),0).rgb/300.0,0);
    dailyWeatherParams1=vec4(texelFetch(colortex4,ivec2(2,1),0).rgb/300.0,0);""")
    wrappers(out, worlds, "composite15", "timing")
    out["shaders.properties"] = shift_properties(native["shaders.properties"], offsets) + FEEDBACK_SIZE
    return out, removed


def iteration(native):
    worlds = {"": "#define DIMENSION_OVERWORLD", "world-1/": "#define DIMENSION_NETHER",
              "world1/": "#define DIMENSION_END"}
    # Upstream SR/DLSS uses 17..22, including compute imageStore() and the exposure size property.
    # The original contains no usages of 24..29. Move complete resources including format/clear.
    slot = re.compile(r"\b(colortex|colorimg)(17|18|19|20|21|22)(?=\b|Format\b|Clear\b|ClearColor\b)")
    out = {n:slot.sub(lambda m:m[1]+str(int(m[2])+7),s) for n,s in native.items() if slot.search(s)}
    files = {**native, **out}
    binds = asset("format.glsl") + """
uniform sampler2D colortex19,colortex20;
#define vxDepthTexOpaque colortex19
#define vxDepthTexTrans colortex20
#define LOD_DEPTH_TEX_0 colortex20
#define LOD_DEPTH_TEX_1 colortex19
#define LOD_FAR_PLANE max(2.0,hbRadius())
#define LOD_RENDER_DISTANCE int(LOD_FAR_PLANE)
#define lodProjection0 vec4(0.0,0.0,-2.0*LOD_FAR_PLANE/(LOD_FAR_PLANE-1.0),-(LOD_FAR_PLANE+1.0)/(LOD_FAR_PLANE-1.0))
#define lodProjectionInverse0 vec2((1.0-LOD_FAR_PLANE)/(2.0*LOD_FAR_PLANE),(1.0+LOD_FAR_PLANE)/(2.0*LOD_FAR_PLANE))
#define lodProjectionInverse1 vec3(0,0,-1)
#define hbPrevRadius max(2.0,texelFetch(colortex17,ivec2(4,0),0).y)
#define lodPreviousProjection0 vec2(-(hbPrevRadius+1.0)/(hbPrevRadius-1.0),-2.0*hbPrevRadius/(hbPrevRadius-1.0))
"""
    out["include/horizon/bindings.glsl"] = "#ifndef HB_ITER_BINDS\n#define HB_ITER_BINDS\n"+binds+"\n#endif\n"
    # Native no-LOD and Voxy variants of functions share a runtime branch. Stock compute,
    # geometry and post-processing still execute their original bodies when headers are absent.
    for n,s in files.items():
        if not n.startswith("Lib/") or n in ("Lib/Settings.glsl","Lib/UniformDeclare.glsl"): continue
        if re.search(r"(?m)^\s*#\s*(?:if|elif)[^\n]*\b(?:LOD_RENDERING|VOXY)\b",s):
            out[n] = runtime_variants(s, ("VOXY","LOD_RENDERING"))
    for n,s in files.items():
        if n.endswith((".vsh",".fsh",".csh",".gsh")) and re.search(r"(?m)^#version ",s):
            out[n] = entry(s, INCLUDE)
    struct = """struct VoxyFragmentParameters {
    vec4 sampledColour,tinting;
    float customId,thickness;
    vec2 lightMap;
    vec3 normal,position;
};
uniform vec2 taaJitterVX;
"""
    for tag, normal in (("Terrain","vertexNormal"),("Water","N")):
        s = files["Lib/Programs/Gbuffers/VX_" + tag + "_FS.glsl"]
        s = once(s,'#include "/Lib/Settings.glsl"', INCLUDE + '#include "/Lib/UniformDeclare.glsl"\n' + struct)
        start = s.index("vec3 " + normal + " = vec3(")
        end = s.index(";",start)
        s = s[:start] + "vec3 " + normal + " = parameters.normal" + s[end:]
        s = re.sub(r"ViewPos_From_ScreenPos_LOD\(gl_FragCoord\.xy \* UNIFORM_PIXEL_SIZE - 0\.5 \* taaJitterVX, gl_FragCoord\.z\)", "parameters.position",s)
        if tag == "Water":
            start=s.index("float opaqueDist ="); end=s.index("dist = opaqueDist - dist;", start)+len("dist = opaqueDist - dist;")
            s=s[:start]+"dist = parameters.thickness;"+s[end:]
        # UniformDeclare already sets these defaults for regular raster passes.
        s=once(s, "#define UNIFORM_TAA_JITTER taaJitterVX", "#undef UNIFORM_PIXEL_SIZE\n#undef UNIFORM_TAA_JITTER\n#define UNIFORM_TAA_JITTER taaJitterVX")
        main = asset("iteration_main.glsl")
        unused = "/* RENDERTARGETS: 0,1,2,19,20 */" if tag == "Water" else "/* RENDERTARGETS: 3,4,5 */"
        main = once(main, unused, "")
        out["include/horizon/iteration_"+tag.lower()+".glsl"] = s + "\n" + main
    wrappers(out, worlds, "deferred", "iteration_terrain", "/*\n" + FORMATS + "*/\n")
    # Native Composite_Copy_CS reads the translucent material and both depths.
    # Move just that compute dispatch into the original vacant slot after the water pass.
    removed = set()
    for world in worlds:
        first, later = world + "composite.csh", world + "composite1.csh"
        if first not in out or later in native:
            raise ValueError("Unexpected iterationRP compute schedule: " + first)
        out[later] = out.pop(first)
        removed.add(first)
    wrappers(out, worlds, "composite", "iteration_water", "#define HB_TRANSLUCENT\n")
    for world in worlds:
        for slot_name in ("deferred", "composite"):
            for ext in (".vsh", ".fsh"):
                key = world + slot_name + ext
                out[key] = out[key].replace("#version 400", "#version 430", 1)
    wrappers(out, worlds, "composite91", "timing")
    out["shaders.properties"] = files["shaders.properties"] + FEEDBACK_SIZE
    return out, removed


def build(source, output, digest):
    if digest not in (BLISS, ITERATION) or archive_digest(source) != digest:
        raise ValueError("Unrecognized original Bliss/iterationRP SHA-256")
    with zipfile.ZipFile(source) as original:
        native = {n[8:]:original.read(n).decode("utf-8-sig").replace("\r\n","\n")
                  for n in original.namelist() if n.startswith("shaders/") and n.endswith(SUFFIXES)}
        edits, removed = (bliss if digest == BLISS else iteration)(native)
        edits.update(dual_sources())
        edits["include/horizon/layers.glsl"] = asset("layers.glsl")
        with zipfile.ZipFile(output,"x",zipfile.ZIP_DEFLATED) as result:
            for info in original.infolist():
                local = info.filename[8:] if info.filename.startswith("shaders/") else None
                if local in removed and local not in edits: continue
                data = edits.pop(local).encode("utf-8") if local in edits else original.read(info)
                result.writestr(info,data)
            for n,s in edits.items():
                result.writestr("shaders/"+n,s.encode("utf-8"))
