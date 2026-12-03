"""Create a local 3LR terrain composite for the exact Bliss + Clrwl archive."""
import argparse
import hashlib
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED

EXPECTED = '3eccc8a5b38894073df31e237075045f851eacefcb6eff0d60db76c3f97f3f1e'
# Arke scans these directives in comments (as in Photon); RGBA32F is not a GLSL variable.
SETUP = '''
/* 3LR opt-in attachment. Keep colortex15 (flat normal + AO) intact.
const int colortex16Format = RGBA32F;
const bool colortex16Clear = true;
const vec4 colortex16ClearColor = vec4(0.125, 0.25, 0.5, 0.0);
*/
'''
INPUT = '''
uniform sampler2D colortex16;

// Bliss 的入口是 GLSL 1.20：没有整数取纹素或取尺寸的内建，只能用 texture2D 取中心。
vec4 horizonTexel(ivec2 p) {
    return texture2D(colortex16, (vec2(p) + 0.5) / vec2(viewWidth, viewHeight));
}

vec3 horizonAxis(vec4 row) {
    float signs = -1024.0 - row.w;
    return row.xyz * (vec3(1.0) - 2.0 * mod(floor(signs / vec3(1.0, 2.0, 4.0)), 2.0));
}

vec3 horizonComposite(vec3 nativeColor, vec2 uv, float nativeDepth) {
    if (nativeDepth < 1.0) return nativeColor;
    ivec2 extentI = ivec2(viewWidth, viewHeight);
    if (extentI.x < 4 || extentI.y < 1) return nativeColor;
    vec2 extent = vec2(extentI);
    vec4 header = horizonTexel(ivec2(0));
    if (header.r <= 1.0 || any(notEqual(header.gba, vec3(0.0)))) return nativeColor;
    vec4 clipX = horizonTexel(ivec2(1, 0));
    if (clipX.w <= -1024.0 && clipX.w >= -1031.0) {
        vec3 viewRay = (gbufferProjectionInverse * vec4(uv * 2.0 - 1.0, 0.0, 1.0)).xyz;
        vec3 ray = mat3(gbufferModelViewInverse) * viewRay;
        float axial = dot(ray, horizonAxis(horizonTexel(ivec2(3, 0))));
        if (axial <= 0.00001) return nativeColor;
        vec3 clipY = horizonAxis(horizonTexel(ivec2(2, 0)));
        uv = 0.5 + 0.5 * vec2(dot(ray, horizonAxis(clipX)), dot(ray, clipY)) / axial;
    }
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) return nativeColor;
    ivec2 px = ivec2(floor(uv * extent));
    px.y = extentI.y - 1 - px.y;
    if (px.y == 0 && px.x < 4) return nativeColor;
    vec4 surface = horizonTexel(px);
    if (surface.w <= 0.0) return nativeColor;
    // RGB24 is exact in float32; do not round by adding 0.5.
    float packedRgb = floor(surface.r);
    vec3 albedo = mod(floor(packedRgb / vec3(1.0, 256.0, 65536.0)), 256.0) / 255.0;
    float light = floor(surface.g);
    float sky = mod(floor(light / 65536.0), 16.0) / 15.0;
    float block = mod(floor(light / 1048576.0), 16.0) / 15.0;
    return albedo * max(0.22 + 0.78 * sky, 0.9 * block);
}
'''


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Unexpected shader layout: {old!r}')
    return source.replace(old, new, 1)


def build(original: Path, output: Path):
    if original.resolve() == output.resolve() or output.exists():
        raise FileExistsError(output)
    with original.open('rb') as f:
        if hashlib.file_digest(f, 'sha256').hexdigest() != EXPECTED:
            raise ValueError('Expected the original Bliss v2.1.2 + Clrwl 1.0.5 archive')
    with ZipFile(original) as source:
        if source.testzip() is not None:
            raise ValueError('Invalid source ZIP')
        changes = {}
        path = 'shaders/dimensions/composite5.fsh'
        text = source.read(path).decode('utf-8')
        changes[path] = once(text, 'const bool colortex15Clear = false;', 'const bool colortex15Clear = false;' + SETUP)
        path = 'shaders/dimensions/final.fsh'
        text = source.read(path).decode('utf-8')
        changes[path] = once(text, 'void main() {', INPUT + '\nvoid main() {')
        changes[path] = once(changes[path], '  #if defined LOW_HEALTH_EFFECT',
            '  COLOR = horizonComposite(COLOR, texcoord, depth);\n\n  #if defined LOW_HEALTH_EFFECT')
        with output.open('xb') as f, ZipFile(f, 'w', compression=ZIP_DEFLATED) as dest:
            for entry in source.infolist():
                payload = changes.pop(entry.filename).encode('utf-8') if entry.filename in changes else source.read(entry)
                dest.writestr(entry.filename, payload)
            assert not changes
    with ZipFile(output) as z:
        assert z.testzip() is None
        assert b'COLOR = horizonComposite' in z.read('shaders/dimensions/final.fsh')
        assert b'colortex16ClearColor = vec4(0.125, 0.25, 0.5, 0.0)' in z.read('shaders/dimensions/composite5.fsh')
        injected = z.read('shaders/dimensions/final.fsh').decode('utf-8')
        # 注入代码必须留在 GLSL 1.20 的能力内，且不得改动入口的 #version。
        for forbidden in ('texelFetch', 'textureSize', 'uint', '#version 130'):
            assert forbidden not in injected, forbidden
        for dim in ('world0', 'world-1', 'world1'):
            assert b'#version 120' in z.read(f'shaders/{dim}/final.fsh')
    print(output)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('original', type=Path); ap.add_argument('output', type=Path)
    a = ap.parse_args(); build(a.original, a.output)
