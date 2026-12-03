"""Build a local iterationRP Alpha 0.8.15 opaque 3LR/Arke compatibility variant."""

import argparse
from copy import copy
import hashlib
import os
from pathlib import Path
import tempfile
import zipfile


SOURCE_SHA256 = "717d0b7211bef3894a35b2f9632a318b3661c9f1fceed9003d35c86d0dbcc433"
BUFFER = "shaders/Lib/Programs/Composite/Soild_FS.glsl"
FINAL = "shaders/Lib/Programs/Final_FS.glsl"
# Arke reads the directives as metadata even inside comments.
MARKER = """/* 3LR terrain input metadata
const int colortex15Format = RGBA32F;
const bool colortex15Clear = true;
const vec4 colortex15ClearColor = vec4(0.125, 0.25, 0.5, 0.0);
*/"""
GUARD = "#if defined DIMENSION_OVERWORLD && !defined SUPER_RESOLUTION && !defined CUSTOM_RENDER_RESOLUTION"
GLSL = """uniform sampler2D colortex15;

// 世界视线重投影到 3LR 的当前帧纹理；该纹理按左上角起算。
vec3 horizonAxis(vec4 row){
    uint bits = uint(-1024.0 - row.w);
    return row.xyz * vec3((bits & 1u) != 0u ? -1.0 : 1.0,
                          (bits & 2u) != 0u ? -1.0 : 1.0,
                          (bits & 4u) != 0u ? -1.0 : 1.0);
}

vec3 horizonNormal(uint bits){
    vec2 oct = vec2(bits & 255u, (bits >> 8u) & 255u) * (2.0 / 255.0) - 1.0;
    vec3 n = vec3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    n.xy -= mix(vec2(-1.0), vec2(1.0), greaterThanEqual(n.xy, vec2(0.0))) * clamp(-n.z, 0.0, 1.0);
    return normalize(n);
}

vec3 horizonOpaque(vec3 background, ivec2 p){
    ivec2 extent = textureSize(colortex15, 0);
    if (extent.x < 4 || extent.y < 1 || any(notEqual(extent, textureSize(depthtex0, 0))) ||
        any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, extent))) return background;

    vec4 header = texelFetch(colortex15, ivec2(0), 0);
    if (!(header.r > 1.0) || any(notEqual(header.gba, vec3(0.0)))) return background;

    // 末端颜色已消除抖动；只在当前前景深度为空时替换天空。
    vec2 uv = (vec2(p) + 0.5) / vec2(extent);
    ivec2 nativePixel = p;
#ifdef TAA
    nativePixel = clamp(ivec2(floor((uv + 0.5 * taaJitter) * vec2(extent))), ivec2(0), extent - 1);
#endif
    if (texelFetch(depthtex0, p, 0).x != 1.0 || texelFetch(depthtex0, nativePixel, 0).x != 1.0)
        return background;

    vec4 x = texelFetch(colortex15, ivec2(1, 0), 0);
    vec4 y = texelFetch(colortex15, ivec2(2, 0), 0);
    vec4 w = texelFetch(colortex15, ivec2(3, 0), 0);
    float axialScale = 1.0;
    if (x.w <= -1024.0 && x.w >= -1031.0 && y.w <= -1024.0 && y.w >= -1031.0 &&
        w.w <= -1024.0 && w.w >= -1031.0) {
        vec3 viewRay = ViewPos_From_ScreenPos_Raw(uv, 0.5);
        if (!(viewRay.z < -0.00001)) return background;
        vec3 ray = mat3(gbufferModelViewInverse) * (viewRay / -viewRay.z);
        axialScale = dot(ray, horizonAxis(w));
        if (!(axialScale > 0.00001)) return background;
        uv = 0.5 + 0.5 * vec2(dot(ray, horizonAxis(x)), dot(ray, horizonAxis(y))) / axialScale;
    }
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) return background;
    ivec2 source = ivec2(floor(uv * vec2(extent)));
    source.y = extent.y - 1 - source.y;
    if (source.y == 0 && source.x < 4) return background;
    vec4 surface = texelFetch(colortex15, source, 0);
    // 此试验不显示远水，也不把带水像素的水底当作地面。
    if (!(surface.w > 0.0) || surface.z < 0.0) return background;

    uint rgb = uint(surface.x);
    uint nl = uint(surface.y);
    uint mask = uint(surface.z);
    vec3 albedo = vec3(rgb & 255u, (rgb >> 8u) & 255u, (rgb >> 16u) & 255u) / 255.0;
    vec3 normal = horizonNormal(nl);
    float sky = float((nl >> 16u) & 15u) / 15.0;
    float block = float((nl >> 20u) & 15u) / 15.0;
    float ao = float((mask >> 16u) & 255u) / 255.0;
    // 在原版色调映射之后补远景：以下是近似光照，不写 G-buffer/深度。
    float day = smoothstep(-0.12, 0.18, sin(sunAngle * 6.2831853));
    float ambient = mix(0.16, 1.0, day) * sky;
    float face = 0.67 + 0.33 * max(dot(normal, normalize(vec3(0.35, 0.9, 0.26))), 0.0);
    float light = max(0.055, max(ambient, 0.85 * block) * face * ao);
    vec3 terrain = (mask & 255u) == 3u ? albedo : albedo * pow(light, 1.0 / 2.2);
    return mix(terrain, background, smoothstep(0.65 * header.r, header.r, surface.w / axialScale));
}"""


def insert(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise ValueError(f"Expected one iterationRP source anchor: {anchor!r}")
    return source.replace(anchor, replacement, 1)


def patch(name, data):
    if name not in (BUFFER, FINAL):
        return data
    source = data.decode("utf-8")
    newline = "\r\n" if "\r\n" in source else "\n"
    source = source.replace("\r\n", "\n")
    if name == BUFFER:
        anchor = "/* RENDERTARGETS: 1 */"
        source = insert(source, anchor, MARKER + "\n\n" + anchor)
    else:
        source = insert(source, "//uniform sampler2D colortex15;", GUARD + "\n" + GLSL + "\n#endif")
        anchor = "\tFinalDither(color);"
        source = insert(source, anchor, GUARD + "\n\tcolor = horizonOpaque(color, texelCoord);\n#endif\n" + anchor)
    return source.replace("\n", newline).encode("utf-8")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def build(source, output):
    if source.resolve() == output.resolve() or (output.exists() and output.samefile(source)):
        raise ValueError("Source and output must be different files")
    if digest(source) != SOURCE_SHA256:
        raise ValueError("Input does not match the audited iterationRP Alpha 0.8.15 archive SHA-256")
    if output.exists():
        raise FileExistsError(f"Refusing to overwrite {output}")
    with tempfile.NamedTemporaryFile(dir=output.parent, suffix=".zip", delete=False) as stream:
        temp = Path(stream.name)
    try:
        with zipfile.ZipFile(source) as original, zipfile.ZipFile(temp, "w", compresslevel=6) as derivative:
            derivative.comment = original.comment
            for info in original.infolist():
                derivative.writestr(copy(info), patch(info.filename, original.read(info)))
        with zipfile.ZipFile(source) as original, zipfile.ZipFile(temp) as derivative:
            if derivative.testzip() is not None or derivative.namelist() != original.namelist():
                raise ValueError("Derivative archive failed ZIP integrity or membership check")
            changed = {name for name in derivative.namelist() if derivative.read(name) != original.read(name)}
            if changed != {BUFFER, FINAL}:
                raise ValueError(f"Unexpected changed archive members: {sorted(changed)}")
            if MARKER not in derivative.read(BUFFER).decode().replace("\r\n", "\n"):
                raise ValueError("Missing marked input declaration")
            if b"horizonOpaque(color, texelCoord)" not in derivative.read(FINAL):
                raise ValueError("Missing presentation-stage terrain consumer")
        # Exclusive publication: do not overwrite a pack created by another run.
        os.link(temp, output)
    finally:
        temp.unlink(missing_ok=True)
    print(f"{output} sha256={digest(output)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        build(args.source, args.output)
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        parser.exit(1, f"{exc}\n")
