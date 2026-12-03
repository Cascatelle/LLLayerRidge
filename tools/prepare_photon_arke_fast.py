"""Build a performance-test derivative of the pinned Photon 3LR motion pack."""
import argparse
from copy import copy
import hashlib
from pathlib import Path
from zipfile import ZipFile

EXPECTED = '01d9aa0b102a05ebd58de11479e412a1c5d56e854d3b37ce61d96794e7873395'
SSRT = '''#ifdef HORIZON_TERRAIN_INPUT
        ivec2 hbTexel = ivec2(dithered_pos.xy * view_res * taau_render_scale);
        depth = horizonDepth(depth, horizonSurface(hbTexel).w);
#endif
'''
OLD = '    vec4 hb = horizonSurface(texel);\n    bool hbVisible = depth >= 1.0 && hb.w > 0.0;'
NEW = '''    // A native opaque surface wins without sampling or reprojecting 3LR.
    vec4 hb = vec4(0.0);
    if (depth >= 1.0) hb = horizonSurface(texel);
    bool hbVisible = depth >= 1.0 && hb.w > 0.0;'''


# Keep sampling where an opaque LOD bed or distant water could win. This mirrors
# HorizonLayers, without assuming that a native solid always hides distant water.
LAYER_ANCHOR = 'struct HorizonLayers {'
LAYER_GUARD = '''vec4 horizonSurfaceForLayers(ivec2 pixel, float front, float solid, out float axialScale) {
    axialScale = 1.0;
    if (solid >= 1.0 || front >= 1.0 || (front == solid && front > hand_depth))
        return horizonSurface(pixel, axialScale);
    return vec4(0.0);
}

'''
LAYER_EDITS = {
    'c0_vl.fsh': (
        'vec4 surface = horizonSurface(view_texel, axialScale);',
        'vec4 surface = horizonSurfaceForLayers(view_texel, depth0, depth1, axialScale);'),
    'c1_blend_layers.fsh': (
        '''    vec4 surface = horizonSurface(texel, axialScale);
    float nativeFront = texelFetch(depthtex0, texel, 0).x;
    float nativeSolid = texelFetch(depthtex1, texel, 0).x;''',
        '''    float nativeFront = texelFetch(depthtex0, texel, 0).x;
    float nativeSolid = texelFetch(depthtex1, texel, 0).x;
    vec4 surface = horizonSurfaceForLayers(texel, nativeFront, nativeSolid, axialScale);'''),
    'c2_dof.fsh': (
        '''    vec4 surface = horizonSurface(texel, axialScale);
    HorizonLayers hb = horizonLayers(texelFetch(depthtex0, texel, 0).x,
        texelFetch(depthtex1, texel, 0).x, surface, axialScale);
    float depth = texelFetch(depthtex0, texel, 0).x;''',
        '''    float depth = texelFetch(depthtex0, texel, 0).x;
    float solid = texelFetch(depthtex1, texel, 0).x;
    vec4 surface = horizonSurfaceForLayers(texel, depth, solid, axialScale);
    HorizonLayers hb = horizonLayers(depth, solid, surface, axialScale);'''),
    'c4_taa_exposure.fsh': (
        '''        vec4 surface = horizonSurface(horizonColorTexel, axialScale);
        float nativeFront = texelFetch(depthtex0, horizonColorTexel, 0).x;
        float nativeSolid = texelFetch(depthtex1, horizonColorTexel, 0).x;''',
        '''        float nativeFront = texelFetch(depthtex0, horizonColorTexel, 0).x;
        float nativeSolid = texelFetch(depthtex1, horizonColorTexel, 0).x;
        vec4 surface = horizonSurfaceForLayers(horizonColorTexel, nativeFront, nativeSolid, axialScale);'''),
}


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def build(source, output, *, gate_layers=False):
    if digest(source) != EXPECTED:
        raise ValueError('Expected the original Photon 1.4 3LR motion-edges derivative')
    changes = {}
    with ZipFile(source) as z:
        if z.testzip() is not None or len(set(z.namelist())) != len(z.namelist()):
            raise ValueError('Invalid shader archive')
        edits = [
            ('include/lighting/shadows/ssrt.glsl', SSRT,
             '        // Keep native SSRT; avoid repeated 3LR reprojection per ray step.\n'),
            ('program/d4_deferred_shading.fsh', OLD, NEW),
        ]
        if gate_layers:
            edits.extend(('program/' + name, old, new) for name, (old, new) in LAYER_EDITS.items())
        for suffix, old, new in edits:
            path, = [n for n in z.namelist() if n.endswith('shaders/' + suffix)]
            src = z.read(path).decode('utf-8')
            if src.count(old) != 1:
                raise ValueError(f'Shader anchor did not match: {path}')
            src = src.replace(old, new, 1)
            if gate_layers and Path(suffix).name in LAYER_EDITS:
                if src.count(LAYER_ANCHOR) != 1:
                    raise ValueError(f'Layer declaration did not match: {path}')
                src = src.replace(LAYER_ANCHOR, LAYER_GUARD + LAYER_ANCHOR, 1)
            changes[path] = src.encode('utf-8')
        with output.open('xb') as f, ZipFile(f, 'w') as out:
            for entry in z.infolist():
                out.writestr(copy(entry), changes[entry.filename] if entry.filename in changes else z.read(entry))
        with ZipFile(output) as out:
            if out.testzip() is not None or out.namelist() != z.namelist():
                raise ValueError('Failed archive integrity verification')
            modified = {n for n in out.namelist() if out.read(n) != z.read(n)}
            if modified != changes.keys() or any(out.read(n) != b for n, b in changes.items()):
                raise ValueError('Unexpected shader changes')
    print(f'PASS: only the {len(changes)} expected shader sources changed')
    print(digest(output), output)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('source', type=Path)
    ap.add_argument('output', type=Path)
    ap.add_argument('--gate-layers', action='store_true', help='Also skip layer sampling where neither remote solid nor water can contribute')
    args = ap.parse_args()
    build(args.source, args.output, gate_layers=args.gate_layers)
