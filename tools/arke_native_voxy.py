"""Native Voxy fragment adapters for the two pinned forward-shaded packs."""
import re
import zipfile

from arke_dual_common import (FEEDBACK_SIZE, FORMATS, VERTEX, archive_digest, asset,
                              dual_sources, shift_programs, shift_properties)
from arke_dual_variants import runtime_variants
from arke_latest import once

COMPLEMENTARY = "fed6c879e732cf7fc7bc6570ebb1def43235aa7e96f62859fbdbdbfa0b484b38"
BSL = "131ca6b56b100e60577ffdb0dd51bfab2ee6e334564eeee324e5422026891668"
DIMS = ("world0", "world-1", "world1")
PREFIX = "include/horizon/"
BINDINGS = '#include "/include/horizon/bindings.glsl"\n'
STRUCT = """struct VoxyFragmentParameters {
    vec4 sampledColour,tinting;
    vec3 position,normal;
    vec2 lightMap;
    uint customId;
    float thickness;
};
"""
UNIFORMS = re.compile(r"\buniform\s+(\w+)\s+([\w,\s]+)\s*;")
MATRICES = ("gbufferModelView", "gbufferModelViewInverse", "gbufferPreviousModelView",
            "gbufferProjection", "gbufferProjectionInverse", "gbufferPreviousProjection")


def move_resources(source):
    """Complementary uses 18 for shadow history and 19 for reflection color."""
    def targets(m):
        return m[1] + re.sub(r"\b(18|19)\b", lambda t: str(int(t[0])+6), m[2])
    source = re.sub(r"\b(colortex|colorimg)(18|19)(?=\b|Format\b|Clear\b|ClearColor\b)",
                    lambda m: m[1] + str(int(m[2])+6), source)
    return re.sub(r"(RENDERTARGETS\s*:\s*)([\d, ]+)", targets, source)


def custom_ids(properties):
    # Modern branch first in both pinned files. BSL's general materials intentionally
    # share one ID; its Voxy shader interprets customId / 100.
    names = {}
    for row in re.finditer(r"(?m)^block\.(\d+)\s*=\s*([^\n]*)", properties.replace("\\\n", " ")):
        for name in row[2].split():
            names.setdefault(name.removeprefix("minecraft:").split(":")[0], int(row[1]))
    colors = "red orange yellow brown green lime blue light_blue cyan purple magenta pink black white gray light_gray".split()
    by_semantic = dict(WATER="water", PLANT="short_grass", LEAF="oak_leaves", SAND="sand",
                       ICE="ice", METAL="iron_block", WOOD="oak_log", LAVA="lava",
                       EMISSIVE="glowstone", SNOW="snow_block")
    specific = {9:"sandstone",27:"copper_block",28:"lightning_rod",32:"sea_lantern",
                38:"redstone_torch",40:"magma_block",43:"soul_torch",62:"nether_portal"}
    # BSL leaves lightning rods in the same regular-material class as the copper block.
    names.setdefault("lightning_rod", names["copper_block"])
    lines = ["uint hbCustomId(uint id) {", "    switch (id) {"]
    for id_, name in sorted({**specific, **{81+i:c+"_stained_glass" for i,c in enumerate(colors)}}.items()):
        lines.append(f"    case {id_}u: return {names[name]}u;")
    lines += ["    }", "    switch (hbSemantic(id)) {"]
    for semantic, name in by_semantic.items():
        lines.append(f"    case HB_{semantic}: return {names[name]}u;")
    return "\n".join(lines + [f"    default: return {names['stone']}u;", "    }", "}"])


def bindings_for_program(native, targets):
    # Iris normally injects the uniform list in voxy.json into these fragments.
    # Use the pack's own GLSL declarations for their types, including option uniforms.
    types = {"cloudHeight":"float"}  # Complementary declares an initializer.
    for name, shader in native.items():
        if name.startswith(("lib/", "program/")) and name.endswith(".glsl"):
            for typ, variables in UNIFORMS.findall(shader):
                for var in variables.split(","):
                    types[var.strip()] = typ
    spec = native["program/voxy.json"]
    listed, samplers = spec.split('"uniforms":',1)[1].split('"samplers":',1)
    uniforms = {}
    for var in re.findall(r'"(\w+)"',listed):
        if var.startswith(("vx","dh")):
            continue
        uniforms[var] = types[var]
    for var, typ in re.findall(r'"(\w+)"\s*:\s*"(\w+)"',samplers):
        if not var.startswith(("vx","dh")):
            uniforms[var] = typ
    uniforms.update(dict.fromkeys(MATRICES,"mat4"))
    for var in ("depthtex0", "depthtex1",*("colortex"+str(i) for i in targets)):
        uniforms[var] = "sampler2D"
    return "".join(f"uniform {typ} {var};\n" for var, typ in uniforms.items())


def native_fragment(native, kind, water):
    tag = "translucent" if water else "opaque"
    shader = native[f"program/voxy_{tag}.glsl"]
    shader = re.sub(r"(?m)^mat4 gbuffer\w+ = vx\w+;\n", "", shader)
    # Pass the exported smooth normal and direct view position to the native material function.
    start = shader.index("switch (uint(parameters.face)")
    end = shader.index("}", shader.index("normal = -normal;", start)) + 1
    shader = shader[:start] + "normal = parameters.normal;" + shader[end:]
    shader, count = re.subn(r"#ifdef TAA\s+vec3 viewPos = [^\n]+\n\s*#else\s+vec3 viewPos = [^\n]+\n\s*#endif",
                            "vec3 viewPos = parameters.position;", shader)
    if count != 1:
        raise ValueError("Unexpected native Voxy view reconstruction")
    shader = shader.replace("gl_FragCoord.z", "hbDepth(-parameters.position.z,hbRadius())")
    if kind == "complementary":
        shader = once(shader, "//Common Functions//",
                      "// The export already contains the filtered albedo.\n"
                      "float miplevel;\n"
                      "//Common Functions//")
    targets = ([0] if water else [0,6]) if kind == "complementary" else ([16,1,8] if water else [0,6,8])
    names = re.findall(r"layout\(location = \d\) out vec4 (\w+);", shader)
    if len(names) != len(targets):
        raise ValueError("Voxy MRT signature changed")
    copy = []
    for i,(name,target) in enumerate(zip(names, targets)):
        line = f"{name} = texelFetch(colortex{target},p,0);"
        if kind == "bsl" and i == 2:
            line = "\n#ifdef MCBL_SS\n    "+line+"\n#endif\n"
        copy.append(line)
    if kind == "bsl" and water:
        # deferred1 un-premultiplies colortex16 before blending it over the opaque scene.
        blend = "gbufferData0.rgb *= gbufferData0.a;"
        shader = once(shader,"vlAlbedo = sqrt(albedo.rgb);", """vec4 fog = GetWaterFog(vec3(0,0,parameters.thickness), albedo.rgb);
            albedo.rgb = mix(albedo.rgb, fog.rgb, fog.a);
            albedo.a = mix(albedo.a, 1.0, fog.a);
            vlAlbedo = sqrt(albedo.rgb);""")
    elif water:
        blend = """vec4 bedColor = texelFetch(colortex0,p,0);
    gbufferData0 = vec4(mix(bedColor.rgb,gbufferData0.rgb,gbufferData0.a),
                        gbufferData0.a + bedColor.a*(1.0-gbufferData0.a));"""
    else:
        blend = ""
    main = asset("native_voxy_main.glsl").replace("@COPY_TARGETS@", "\n    ".join(copy)).replace("@BLEND_OUTPUT@", blend)
    if kind == "complementary":
        main = once(main,"voxy_emitFragment(sampleData);",
                    "miplevel = max(0.0, log2(max(1.0, 32.0*layer.w/(viewHeight*abs(gbufferProjection[1][1])))));\n    voxy_emitFragment(sampleData);")
        if water:
            shader = once(shader, "//Common Functions//", "vec2 texCoord = gl_FragCoord.xy/vec2(viewWidth,viewHeight);\n//Common Functions//")
    directives = "/* RENDERTARGETS: "+",".join(map(str,targets))+" */\n"
    if kind == "bsl":
        directives = "#ifdef MCBL_SS\n"+directives+"#else\n/* RENDERTARGETS: "+",".join(map(str,targets[:2]))+" */\n#endif\n"
    return (bindings_for_program(native, targets) + BINDINGS + STRUCT +
            '#include "/include/horizon/depth.glsl"\n' + shader + "\n" + directives + main)


def post_program(source):
    # Keep nested DH/option arms intact when specializing '#elif defined VOXY'.
    # Express elif as nested ifs for runtime_variants' binary conditional parser.
    lines, nesting = [], []
    for line in source.splitlines(True):
        m = re.match(r"^(\s*)#\s*(if|ifdef|ifndef|elif|endif)\b(.*)",line)
        if m:
            if m[2] in ("if","ifdef","ifndef"):
                nesting.append(0)
            elif m[2] == "elif":
                nesting[-1] += 1
                line = m[1]+"#else\n"+m[1]+"#if"+m[3]+"\n"
            else:
                line = "#endif\n"*nesting.pop()+line
        lines.append(line)
    return runtime_variants("".join(lines), ("VOXY",))


def build(source, output, digest):
    if digest not in (COMPLEMENTARY, BSL) or archive_digest(source) != digest:
        raise ValueError("Unrecognized original native Voxy shaderpack SHA-256")
    kind = "bsl" if digest == BSL else "complementary"
    with zipfile.ZipFile(source) as original:
        native = {n[8:]:original.read(n).decode("utf-8-sig").replace("\r\n","\n")
                  for n in original.namelist() if n.startswith("shaders/") and
                  n.endswith((".glsl",".json",".properties",".vsh",".fsh",".gsh",".csh"))}
        edits, removed = adapt(native, kind)
        with zipfile.ZipFile(output,"x",zipfile.ZIP_DEFLATED) as result:
            for info in original.infolist():
                local = info.filename.removeprefix("shaders/") if info.filename.startswith("shaders/") else None
                if local in removed and local not in edits:
                    continue
                result.writestr(info, edits.pop(local).encode() if local in edits else original.read(info))
            for name, shader in edits.items():
                result.writestr("shaders/"+name,shader.encode())


def adapt(native, kind):
    changes = {}
    if kind == "complementary":
        for name, source in native.items():
            relocated = move_resources(source)
            if relocated != source:
                changes[name] = relocated
    files = {**native, **changes}
    offsets = {"deferred":3}
    shifted, removed = shift_programs(files, offsets)
    changes.update(shifted)
    changes.update(dual_sources())
    changes[PREFIX+"layers.glsl"] = asset("layers.glsl")
    changes[PREFIX+"depth.glsl"] = "#ifndef HB_NATIVE_DEPTH\n#define HB_NATIVE_DEPTH\n"+asset("depth.glsl")+"#endif\n"
    changes[PREFIX+"bindings.glsl"] = asset("native_voxy_bindings.glsl")
    changes[PREFIX+"custom_id.glsl"] = custom_ids(files["block.properties"])
    changes[PREFIX+"unpack.glsl"] = asset("native_voxy_depth.glsl")
    for water, tag in ((False,"opaque"),(True,"translucent")):
        changes[PREFIX+tag+".glsl"] = native_fragment(files, kind, water)
    if kind == "complementary":
        # The native fog pass uses renderDistance even for sky/LOD pixels. Using the
        # five-chunk host far plane here erases the entire exported opaque surface.
        common = "lib/common.glsl"
        changes[common] = once(files[common],"float renderDistance = far;",
            "#ifdef HB_NATIVE_POST\nfloat renderDistance = hbActive() ? max(far,hbRadius()) : far;\n#else\nfloat renderDistance = far;\n#endif")
        glass = "lib/materials/specificMaterials/translucents/glass.glsl"
        changes[glass] = once(files[glass],"#ifndef IPBR_COMPAT_MODE","#if !defined IPBR_COMPAT_MODE && !defined HB_TRANSLUCENT")
        name = "lib/materials/specificMaterials/translucents/water.glsl"
        changes[name] = once(files[name],"float lViewPosDifM = lViewPos - lViewPosT;",
            "#ifdef HB_TRANSLUCENT\nfloat lViewPosDifM = -parameters.thickness;\n#else\nfloat lViewPosDifM = lViewPos - lViewPosT;\n#endif")
    for dim in DIMS:
        for slot, include in (("deferred","unpack"),("deferred1","opaque"),
                             ("deferred2","translucent"),("composite91","timing")):
            header = "#version 400 compatibility\n"
            if include == "unpack":
                header += "/*\n"+FORMATS+"*/\n"
            if include in ("opaque","translucent"):
                header += "#define VOXY\n"
                # Use the original dimension and material switches.
                prologue = files[f"{dim}/voxy_{include}.glsl"].split("#include")[0]
                header += prologue
                if include == "translucent":
                    header += "#define HB_TRANSLUCENT\n"
            changes[f"{dim}/{slot}.vsh"] = VERTEX
            changes[f"{dim}/{slot}.fsh"] = header+f'#include "/{PREFIX}{include}.glsl"\n'
    # Native deferred lighting, AO, clouds and reflection resolve consume the virtual depths.
    stages = ("deferred","deferred1") if kind == "bsl" else ("deferred1",)
    for stage in stages:
        n = f"program/{stage}.glsl"
        s = post_program(files[n])
        s = re.sub(r"(?m)^[ \t]*uniform [^;\n]+\bvx\w+[^;\n]*;","",s)
        s = s.replace("float vxNear = 16.0;", "float vxNear = 1.0;").replace("float vxFar = 48000.0;","float vxFar = max(2.0,hbRadius());")
        s = s.replace("float farLod = 16*20, nearLod = 4;", "float farLod = max(2.0,hbRadius()), nearLod = 1.0;")
        if kind == "complementary":
            # Arke reads the last enabled target declaration at compile time. The
            # stock half of runtime_variants must not drop Voxy's two history outputs.
            s = re.sub(r"/\*\s*(?:DRAWBUFFERS|RENDERTARGETS)\s*:[^*]+\*/","",s)
            s += "\n"+asset("complementary_targets.glsl")
        changes[PREFIX+stage+".glsl"] = s
        for dim in DIMS:
            i = int(stage.removeprefix("deferred") or 0) + offsets["deferred"]
            name = f"{dim}/deferred{i}.fsh"
            s = changes[name]
            s = re.sub(r"#version \d+(?: compatibility)?", "#version 400 compatibility",s, count=1)
            changes[name] = once(s, f'#include "/{n}"', "#define HB_NATIVE_POST\n"+BINDINGS+f'#include "/{PREFIX}{stage}.glsl"')
    changes["shaders.properties"] = shift_properties(files["shaders.properties"], offsets) + FEEDBACK_SIZE
    return changes, removed
