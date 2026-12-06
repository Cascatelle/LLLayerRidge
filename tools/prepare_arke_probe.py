"""Build a diagnostic-only Photon 1.4 pack. Run it in a separate Arke test instance."""
import argparse
from pathlib import Path
import re
from zipfile import ZipFile, ZIP_DEFLATED


WORLD_STAGE = re.compile(r"(?:world(?:0|1|-1)/)?(?:deferred|composite|final|prepare|setup|shadowcomp)[0-9_a-z]*\.(?:fsh|vsh|csh)$")
VERTEX = """#version 400 compatibility
void main() { gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0); }
"""
PIXEL = "ivec2 p = ivec2(gl_FragCoord.xy);"
HEADER = """vec4 header = texelFetch(colortex15, ivec2(0), 0);
    bool activeHeader = header.r > 1.0 && all(equal(header.gba, vec3(0.0)));"""
SPLIT = "bool activeHeader = (p.x / 32) % 2 == 0;"
MARK = "vec4(1.0, 0.0, 1.0, 0.0)"


# Compare successive sixteenths in a forward projection (near 1, far 8192).
DEPTH_RAMP = """float probeDepth(int x) {
    const float distance[6] = float[6](256, 1024, 2048, 4096, 6000, 8191);
    float z = distance[x / 2] + float(x % 2) / 16.0;
    return (8192.0 / 8191.0) * (1.0 - 1.0 / z);
}
"""

def fragment(targets, inputs, body, helpers=""):
    uniforms = "".join(f"uniform sampler2D {name};\n" for name in inputs)
    outputs = "".join(f"layout(location = {i}) out vec4 value{slot};\n" for i, slot in enumerate(targets))
    numbers = ",".join(map(str, targets))
    return (f"#version 400 compatibility\n/* RENDERTARGETS: {numbers} */\n"
            + uniforms + outputs + helpers + "void main() {\n    " + PIXEL + "\n    " + body + "\n}\n")


def stages(slots, live):
    # 14 is an independent R32F control even if none of the high slots work.
    # Values above FP16 range, asymmetric across channels and adjacent pixels,
    # also catch clamping, aliases, stale clears and reads of pixel zero.
    samples = {14: "vec4(p.y == 0 && p.x < 12 ? probeDepth(p.x) : 70000.25 + float(p.x % 2), 0.0, 0.0, 1.0)"}
    for n in slots:
        r = f"{70000 + 8 * n}.25 + float(p.x % 2)"
        samples[n] = f"vec4({r}, 0.25, 0.75, 1.0)" if n in (17, 18) else f"vec4({r}, 0.0, 0.0, 1.0)"
    gate = HEADER if live else SPLIT
    save = fragment([5, 11, *samples], ["colortex1", "depthtex1", *(["colortex15"] if live else [])],
                    gate + """
    value5 = texelFetch(colortex1, p, 0);
    value11 = vec4(texelFetch(depthtex1, p, 0).r >= 1.0 ? 1.0 : 0.0,
                   activeHeader ? 1.0 : 0.0, 1.0, 0.0);
    """ + "\n    ".join(f"value{n} = {v};" for n, v in samples.items()), DEPTH_RAMP)
    write = fragment([1, 7], ["colortex5", "colortex11"], """
    vec2 mask = texelFetch(colortex11, p, 0).rg;
    value1 = all(equal(mask, vec2(1.0))) ? """ + MARK + """ : texelFetch(colortex5, p, 0);
    value7 = value1;""")
    predicates = []
    for n, v in samples.items():
        # R32F only promises the red component. Verify the full vector on raw slots 17 and 18.
        swizzle = "rgba" if n in (17, 18) else "r"
        predicates.append(f"texelFetch(colortex{n}, p, 0).{swizzle} == ({v}).{swizzle}")
    check = fragment([12], ["colortex7", "colortex1", "colortex5", "colortex11", *[f"colortex{n}" for n in samples]], """
    vec4 mask = texelFetch(colortex11, p, 0);
    vec4 orig = texelFetch(colortex5, p, 0);
    bool sky = mask.r == 1.0;
    bool writeSky = sky && mask.g == 1.0;
    vec4 expected = writeSky ? """ + MARK + """ : orig;
    bool same = all(equal(texelFetch(colortex1, p, 0), expected));
    bool textures = """ + " &&\n        ".join(predicates) + """;
    vec3 ok = sky ? vec3(0, int(writeSky), 1) : vec3(0, any(notEqual(orig, vec4(0))) ? 1.0 : 0.5, 0);
    value12 = vec4(mask.b != 1.0 ? vec3(1,0,1) : !textures ? vec3(1,1,0) : !same ? (texelFetch(colortex7, p, 0) == expected ? vec3(1,0,0) : vec3(1,0.5,0)) : ok, 1);
""", DEPTH_RAMP)
    # Reduce the entire pre-HUD image on the GPU. A screenshot histogram alone
    # misses the G-buffer pixels behind the crosshair, hand UI and hotbar.
    rows = fragment([5], ["colortex12"], """
    value5 = vec4(0.0);
    if (p.x != 0) return;
    for (int x = 0; x < textureSize(colortex12, 0).x; ++x) {
        vec3 c = texelFetch(colortex12, ivec2(x, p.y), 0).rgb;
        if (c.r == 0.0 && c.b == 0.0 && c.g > 0.0) value5.g++;
        else if (c == vec3(0,1,1)) value5.b++;
        else if (c == vec3(0,0,1)) value5.a++;
        else value5.r++;
    }""")
    final = fragment([0], ["colortex12", "colortex5", "colortex14"], """
    value0 = texelFetch(colortex12, p, 0);
    ivec2 depthCell = p - ivec2(80, 120);
    if (all(greaterThanEqual(depthCell, ivec2(0))) && all(lessThan(depthCell, ivec2(32,12)))) {
        uint word = floatBitsToUint(texelFetch(colortex14, ivec2(depthCell.y, 0), 0).r);
        value0 = vec4(vec3(float((word >> uint(depthCell.x)) & 1u)), 1);
        return;
    }
    ivec2 cell = p - ivec2(80, 96);
    if (any(lessThan(cell, ivec2(0))) || any(greaterThanEqual(cell, ivec2(28, 4)))) return;
    if (cell.x < 4) {
        value0 = vec4(cell.x == 0 ? vec3(0,1,1) : cell.x == 1 ? vec3(1,0,1) :
                      cell.x == 2 ? vec3(1,1,0) : vec3(1), 1);
        return;
    }
    uint count = 0u;
    for (int y = 0; y < textureSize(colortex5, 0).y; ++y)
        count += uint(texelFetch(colortex5, ivec2(0,y), 0)[cell.y]);
    value0 = vec4(vec3(float((count >> uint(cell.x - 4)) & 1u)), 1);
""")
    formats = {1: "RGBA16", 5: "RGBA32F", 7: "RGBA16", 11: "RGBA8", 12: "RGBA8", 14: "R32F"}
    formats.update({n: "RGBA32F" if n in (17, 18) else "R32F" for n in slots})
    if live:
        formats[15] = "RGBA32F"
    constants = [f"const int colortex{n}Format = {fmt};" for n, fmt in formats.items()]
    constants.append("const bool colortex1Clear = false;")
    if live:
        constants += ["const bool colortex15Clear = true;",
                      "const vec4 colortex15ClearColor = vec4(0.125, 0.25, 0.5, 0.0);"]
    final += "\n/*\n" + "\n".join(constants) + "\n*/\n"
    return {"deferred": save, "deferred1": write, "deferred3": check, "deferred4": rows, "final": final}


def build_probe(original, output, slots, live=False, flip="auto"):
    if len(slots) > 5 or len(set(slots)) != len(slots) or any(n < 16 or n > 63 for n in slots):
        raise ValueError("Choose up to five distinct diagnostic slots in 16..63 (eight MRTs including controls)")
    programs = stages(slots, live)
    with ZipFile(original) as source:
        [root] = [n[:-len("world0/deferred.fsh")] for n in source.namelist() if n.endswith("shaders/world0/deferred.fsh")]
        # Preserve Photon's native geometry passes, textures and uniforms. Only this disposable pack
        # replaces the fullscreen programs. Verify against the pinned Photon 1.4 layout before writing.
        for name in ["program/d0_sky_map.fsh", "program/d4_deferred_shading.fsh", "include/buffers.glsl"]:
            source.getinfo(root + name)
        with ZipFile(output, "x", compression=ZIP_DEFLATED) as target:
            for entry in source.infolist():
                name = entry.filename.removeprefix(root)
                if WORLD_STAGE.fullmatch(name):
                    continue
                data = source.read(entry)
                if name == "shaders.properties":
                    # Photon uses a half-resolution AO history in slot 14. Every MRT in
                    # the probe's first pass must instead have the same full resolution.
                    data = re.sub(rb"(?m)^size\.buffer\.colortex(7|14)\s*=.*$", rb"size.buffer.colortex\1 = 1.0 1.0", data)
                    if flip != "auto":
                        data += f"\nflip.deferred1.colortex1={flip}\n".encode()
                target.writestr(entry, data)
            for world in ("world0", "world-1", "world1"):
                # Arke starts the deferred chain at "deferred". Re-slot Photon's original
                # sky-map program after the probe write to test ordering with the real pass.
                for ext in ("vsh", "fsh"):
                    target.writestr(f"{root}{world}/deferred2.{ext}", source.read(f"{root}{world}/deferred.{ext}"))
                for stage, code in programs.items():
                    target.writestr(f"{root}{world}/{stage}.vsh", VERTEX)
                    target.writestr(f"{root}{world}/{stage}.fsh", code)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--slots", type=int, nargs="*", default=[16, 17, 18, 19])
    parser.add_argument("--live-header", action="store_true", help="use the real v1 frame header instead of alternating test columns")
    parser.add_argument("--flip", choices=["auto", "true", "false"], default="auto")
    args = parser.parse_args()
    build_probe(args.original, args.output, args.slots, args.live_header, args.flip)
