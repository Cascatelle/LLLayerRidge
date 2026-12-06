"""Set PHOTON_14_ZIP to the original Photon 1.4 archive for integration checks."""
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
import unittest
from zipfile import ZipFile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import prepare_photon_arke as photon


class PhotonFogTests(unittest.TestCase):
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
        photon.build_variant(original, output)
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
        self.assertIn("bool hbVegetation = hbVisible && (hbKind == 1u || hbKind == 4u);", d4)
        self.assertIn("sss_depth,\n            hbVegetation,", d4)
        self.assertIn("hbLeaf ? 5u : hbKind == 1u ? 2u : hbKind == 3u ? 36u : 0u", d4)
        self.assertIn("if (hbVegetation) sss_depth_distant = horizonPlantSssDepth(shadow_distant);", d4)
        self.assertIn("else shadow_distant = get_screen_space_shadows(", d4)


if __name__ == "__main__":
    unittest.main()
