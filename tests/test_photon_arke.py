"""Set PHOTON_14_ZIP to the original Photon 1.4 archive for integration checks."""
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
import unittest
from zipfile import ZipFile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import arke_dual_common as dual_common
import prepare_photon_arke as photon
import import_photon_materials as materials


class PhotonFogTests(unittest.TestCase):
    def test_material_rules(self):
        rules = materials.parse_properties("""#if MC_VERSION >= 11300
block.10002 = wheat minecraft:poppy %flowers tags_leaves other:alien
block.10003 = tall_grass:half=lower
block.10004 = minecraft:tall_grass:half=upper
block.10036 = campfire:lit=true
block.10255 = example
block.10256 = overflow
#else
block.10009 = wheat
#endif""")
        self.assertEqual(rules, {("wheat", "Any"): 2, ("poppy", "Any"): 2,
                                 ("tall_grass", "Lower"): 3, ("tall_grass", "Upper"): 4,
                                 ("campfire", "Lit"): 36, ("example", "Any"): 255})

    def test_shared_curve_and_header_fallback(self):
        fog = photon.BORDER_FOG_GLSL
        self.assertIn("float horizonBorderFog(vec3 scenePos, vec3 worldDir)", fog)
        self.assertNotIn("exportedFront", fog)
        self.assertRegex(fog, r"header\.r <= 1\.0 \|\| any\(notEqual\(header\.gba, vec3\(0\.0\)\)\)\)\s+return border_fog")
        self.assertIn("exp2(-2.4 * distanceXZ * distanceXZ / (header.r * header.r))", fog)
        self.assertEqual(fog.count("return border_fog("), 1)


@unittest.skipUnless(os.environ.get("PHOTON_14_ZIP"), "requires the original Photon 1.4 ZIP")
class PhotonPackTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        output = Path(temp.name) / "adapted.zip"
        original = Path(os.environ["PHOTON_14_ZIP"])
        photon.build_variant(original, output, mode="legacy")
        dual = Path(temp.name) / "voxy.zip"
        photon.build_variant(original, dual)
        cls.dual = ZipFile(dual)
        cls.addClassCleanup(cls.dual.close)
        cls.native = ZipFile(original)
        cls.addClassCleanup(cls.native.close)
        cls.adapted = ZipFile(output)
        cls.addClassCleanup(cls.adapted.close)
        [cls.prefix] = [n[:-len("program/d4_deferred_shading.fsh")] for n in cls.native.namelist()
                        if n.endswith("shaders/program/d4_deferred_shading.fsh")]

    def shader(self, archive, suffix):
        return archive.read(self.prefix + suffix).decode().replace("\r\n", "\n")

    def test_patched_files_and_fog_call_sites(self):
        self.assertIsNone(self.adapted.testzip())
        self.assertEqual(self.native.namelist(), self.adapted.namelist())
        changed = {n for n in self.native.namelist() if self.native.read(n) != self.adapted.read(n)}
        self.assertEqual(changed, {self.prefix + suffix for suffix in photon.FILES})
        for stage, position in [("d4_deferred_shading", "position_scene"), ("c1_blend_layers", "front_position_scene")]:
            shader = self.shader(self.adapted, "program/" + stage + ".fsh")
            self.assertIn(photon.BORDER_FOG_GLSL, shader)
            self.assertEqual(shader.count(f"horizonBorderFog({position}, direction_world)"), 1)

    def test_virtual_voxy_passes_and_formats(self):
        self.assertIsNone(self.dual.testzip())
        buffers = self.shader(self.dual, "include/buffers.glsl")
        for slot, fmt in ((15,"R32F"),(16,"RGBA16"),(17,"RGBA32F"),(18,"RGBA32F"),(19,"R32F"),(20,"R32F")):
            self.assertIn(f"colortex{slot}Format = {fmt};", buffers)
        self.assertIn("vec4(0.125, 0.25, 0.5, 0.0)", buffers)
        self.assertIn("vec4(0.125, 0.25, 0.75, 0.0)", buffers)
        self.assertNotRegex(self.shader(self.dual,"shaders.properties"), r"flip\.deferred\d*\.colortex1\s*=")
        for world in ("world0","world-1","world1"):
            for name, include in (("deferred","horizon/unpack"),("deferred1","d0_sky_map"),
                                  ("deferred4","d3_ao"),("deferred5","d4_deferred_shading"),
                                  ("composite","horizon_translucent"),("composite2","c1_blend_layers")):
                self.assertIn(include, self.shader(self.dual,f"{world}/{name}.fsh"))
        unpack = self.shader(self.dual,"include/horizon/unpack.glsl")
        self.assertLess(unpack.index("gbuffer = texelFetch(colortex1"), unpack.index("if (!hbLayers"))
        self.assertLess(unpack.index("opaqueDepth = translucentDepth = 1.0;"), unpack.index("if (!hbLayers"))
        self.assertEqual(self.shader(self.dual,"include/lighting/diffuse_lighting.glsl"),
                         self.shader(self.native,"include/lighting/diffuse_lighting.glsl"))
        trans = self.shader(self.dual,"program/horizon_translucent.glsl")
        self.assertIn("voxy_emitFragment(p)", trans)
        self.assertIn("bed.w : hbRadius())-front.w", trans)
        self.assertNotIn("horizonContactShadow", self.shader(self.dual,"program/d4_deferred_shading.fsh"))

    def test_shared_abi_retains_photon_feedback(self):
        self.assertEqual(self.shader(self.dual, "include/horizon/format.glsl"),
                         dual_common.asset("format.glsl"))
        feedback = self.shader(self.dual, "include/horizon/timing.glsl")
        self.assertIn("mode = -taau_render_scale;", feedback)
        self.assertIn("mode = 1.0;", feedback)
        self.assertNotIn("taau_render_scale", dual_common.feedback_shader())

    def test_same_frame_raster_contract(self):
        properties = self.shader(self.dual, "shaders.properties")
        self.assertIn("size.buffer.colortex21 = 2 1", properties)
        self.assertIn("vec2(jitter_x / viewWidth, jitter_y / viewWidth)", properties)
        timing = self.shader(self.dual, "include/horizon/timing.glsl")
        self.assertIn("mode = -taau_render_scale", timing)
        self.assertIn("hbActive() ? vec4", timing)
        sample = self.shader(self.dual, "include/horizon/sample.glsl")
        self.assertIn("return taa_offset / taau_render_scale", sample)
        self.assertIn("return 0.66 * taa_offset", sample)
        self.assertLess(sample.index("if (!hbActive()) return false"), sample.index("if (direct)"))
        self.assertIn("extent.y-1-pixel.y", sample)
        self.assertIn("extended ? 7 : 5", sample)
        # The history projection belongs to Photon. It takes previous FOV and eye,
        # independently of the current jitter or raw export guard.
        self.assertIn("hbProjection(gbufferPreviousProjection", self.shader(self.dual, "include/misc/lod_mod_support.glsl"))
        for name in ("program/c4_taa_exposure.fsh", "include/utility/space_conversion.glsl"):
            self.assertEqual(self.shader(self.dual, name), self.shader(self.native, name))
        self.assertNotIn("colortex21", self.shader(self.adapted, "include/buffers.glsl"))

    def test_virtual_voxy_native_pass_order(self):
        for world in ("world0", "world-1", "world1"):
            wrappers = re.compile(re.escape(self.prefix + world) + r"/(deferred|composite)(\d*)(_\w+)?\.(fsh|vsh|csh)$")
            expected = {self.prefix + world + "/" + group + "." + stage
                        for group in ("deferred","deferred6","composite") for stage in ("fsh","vsh")}
            for filename in self.native.namelist():
                match = wrappers.fullmatch(filename)
                if match:
                    group, index, suffix, stage = match.groups()
                    dest = f"{self.prefix}{world}/{group}{int(index or 0)+1}{suffix or ''}.{stage}"
                    expected.add(dest)
                    source = self.dual.read(dest).decode().replace("\r\n","\n")
                    source = source.replace("#version 400 compatibility\n#define VOXY", "#version 400 compatibility")
                    self.assertEqual(source, self.native.read(filename).decode().replace("\r\n","\n"), filename)
            self.assertEqual(expected, {n for n in self.dual.namelist() if wrappers.fullmatch(n)})

    def test_photon_material_table_and_opt_in(self):
        raw = self.shader(self.native, "block.properties")
        table = Path(__file__).resolve().parents[1] / "src/lod_core/src/photon_materials.inc"
        self.assertEqual(materials.render_table(materials.parse_properties(raw)), table.read_text(encoding="utf8"))
        path = "include/buffers.glsl"
        buffers = self.shader(self.adapted, path)
        legacy = photon.patch_shader(path, self.shader(self.native, path), legacy_materials=True)
        self.assertIn("vec4(0.125, 0.375, 0.5, 0.0)", buffers)
        self.assertEqual(buffers.replace("0.125, 0.375", "0.125, 0.25"), legacy)

    def test_only_exported_vegetation_overrides_native_diffuse(self):
        path = "include/lighting/diffuse_lighting.glsl"
        native = self.shader(self.native, path)
        adapted = self.shader(self.adapted, path)
        # All opt-in blocks are unnested. Programs without the d4 macro see the exact upstream function.
        stripped = re.sub(r"^#ifdef HORIZON_DEFERRED_SSS\n.*?^#endif\n", "", adapted, flags=re.M | re.S)
        self.assertEqual(stripped, native)
        self.assertIn("horizonVegetation ? sss_depth :", adapted)
        self.assertIn("if (horizonVegetation) sss *= smoothstep(0.45, 1.0, shadows.x);", adapted)
        d4 = self.shader(self.adapted, "program/d4_deferred_shading.fsh")
        self.assertIn('#define HORIZON_DEFERRED_SSS\n#include "/include/lighting/diffuse_lighting.glsl"', d4)
        self.assertLess(d4.index('#include "/include/utility/space_conversion.glsl"'), d4.index("bool horizonRaySample("))
        self.assertIn("bool hbVisible = depth >= 1.0 && hb.w > 0.0;", d4)
        self.assertIn("bool hbVegetation = hbVisible && hbMaterial >= 2u && hbMaterial <= 5u;", d4)
        self.assertIn("sss_depth,\n            hbVegetation,", d4)
        self.assertIn("bool hbLeaf = hbVisible && hbMaterial == 5u;", d4)
        self.assertIn("if (hbVisible && hb.z >= 0.0)", d4)
        self.assertIn("format.x == 1.0 && format.w == -2048.0 ? kind", d4)
        self.assertIn("kind == 1u ? 2u : kind == 3u ? 36u : kind == 4u ? 5u : 0u", d4)
        self.assertIn("material_mask = hbMaterial;", d4)
        self.assertIn("else if (hbMaterial >= 32u && hbMaterial <= 63u && hbMaterial != 46u)", d4)
        self.assertIn("if (hbVegetation) sss_depth_distant = horizonPlantSssDepth(shadow_distant);", d4)
        self.assertIn("else shadow_distant = get_screen_space_shadows(", d4)

    def test_virtual_translucency_ownership(self):
        shader = self.shader(self.dual, "program/horizon_translucent.glsl").split("void main() {")[1]
        # All early exits must preserve native color and leave the virtual water G-buffer empty.
        ordered = [
            "fragment_color = native;", "gbuffer_data = vec4(0);",
            "texelFetch(depthtex1,pixel,0).r < 1.0", "float depth0 = texelFetch(depthtex0,pixel,0).r;",
            "if (depth0 < 1.0 && front.w <= screen_to_view_space_depth(gbufferProjectionInverse, depth0) + 1.0) return;",
            "voxy_emitFragment(p);", "native + fragment_color * (1.0-native.a)",
        ]
        offsets = [shader.index(anchor) for anchor in ordered]
        self.assertEqual(offsets, sorted(offsets))
        blend = self.shader(self.dual, "program/c1_blend_layers.fsh")
        self.assertIn("float z_lod = hbFront.w;", blend)
        self.assertIn("const float error_margin = 1.0;", blend)
        self.assertIn("z_lod > z_mc + error_margin && back_depth == 1.0", blend)


if __name__ == "__main__":
    unittest.main()
