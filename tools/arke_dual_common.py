"""Arke 0.1.9 dual-target ABI. Shader entry point edits belong to versioned adapters."""
import hashlib
import re
from pathlib import Path

ASSETS = Path(__file__).with_name("arke_dual")


def asset(name):
    return (ASSETS / name).read_text(encoding="utf-8")


def archive_digest(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


FORMATS = asset("buffers.glsl")
FEEDBACK_SIZE = "\nsize.buffer.colortex21 = 1 1\n"
VERTEX = """#version 400 compatibility
void main() { gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0); }
"""


def sample_shader(jitter="vec2 hbJitter() { return vec2(0.0); }", render_scale="1.0"):
    """Pack jitter is in NDC; render_scale is the fraction of the full texture in use."""
    return asset("sample.glsl").replace("@HB_JITTER@", jitter).replace("@HB_SCALE@", render_scale)


def feedback_shader(settings="", mode="    float mode = 0.0;"):
    """Non-Photon adapters acknowledge the paired frame without enabling the Photon R2 clock."""
    return asset("feedback.glsl").replace("@HB_SETTINGS@", settings).replace("@HB_MODE@", mode)


def dual_sources():
    """Default includes for a fullscreen adapter using the unjittered 1:1 export."""
    return {"include/horizon/" + name + ".glsl": source for name, source in {
        "format": asset("format.glsl"), "sample": sample_shader(), "depth": asset("depth.glsl"),
        "geometry": asset("geometry.glsl"), "material": asset("material.glsl"), "timing": feedback_shader(),
    }.items()}


# Only program property keys move; stage-scoped texture declarations, option values and paths do not.
_PROPERTY = re.compile(
    r"^([ \t]*(?:#[ \t]*)?(?:flip|scale|blend|program)\.(?:world-?\d+/)?)"
    r"(deferred|composite)(\d*)((?:_\w+)?(?:\.[\w.]+)?[ \t]*=)", re.MULTILINE)
_STAGE = re.compile(r"((?:world-?\d+/)?)(deferred|composite)(\d*)((?:_\w+)?\.(?:vsh|fsh|gsh|tcs|tes|csh))$")


def shifted(group, index, offsets):
    slot = int(index or 0) + offsets.get(group, 0)
    return group + (str(slot) if slot else "")


def shift_properties(source, offsets):
    return _PROPERTY.sub(lambda m: m[1] + shifted(m[2], m[3], offsets) + m[4], source)


def shift_programs(native, offsets, transform=None):
    """Return replacements and vacated names. Read every source from the original namespace."""
    output = {}
    moved = set()
    for name, source in native.items():
        match = _STAGE.fullmatch(name)
        if not match:
            continue
        world, group, index, suffix = match.groups()
        if not offsets.get(group):
            continue
        target = world + shifted(group, index, offsets) + suffix
        if target in output:
            raise ValueError("Aliased shader program slot: " + target)
        output[target] = transform(name, group, index, source) if transform else source
        moved.add(name)
    return output, moved - output.keys()
