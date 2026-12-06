"""Optional original ZIPs: PHOTON_14_ZIP, BLISS_212_ZIP and ITERATIONRP_0831_ZIP."""
import os
import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path, PurePosixPath
from tempfile import TemporaryDirectory
from zipfile import ZipFile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import arke_dual_common as common
import arke_dual_variants as variants
import arke_latest
import prepare_arke_shader as adapter
import prepare_iterationrp_arke as iteration


class AdapterTests(unittest.TestCase):
    def test_original_hashes_and_manual_pack(self):
        for name, (_, digest, _, family) in adapter.PACKS.items():
            self.assertEqual(adapter.identify(digest), name)
            self.assertEqual(adapter.identify(digest, family), name)
            with self.assertRaises(ValueError):
                adapter.identify(digest, "unrelated")
        with TemporaryDirectory() as d:
            src, dst = Path(d)/"photon_v1.4.zip", Path(d)/"result.zip"
            with ZipFile(src, "w") as z:
                z.writestr("shaders/shaders.properties", "")
            with self.assertRaisesRegex(ValueError, "Unsupported original"):
                adapter.build(src, dst)
            self.assertFalse(dst.exists())

    def test_legacy_occlusion(self):
        self.assertIn("float occ = float((mask >> 16u) & 255u) / 255.0;", iteration.GLSL)
        factor = float(re.search(r"float ao = 1\.0 - ([0-9.]+) \* occ;", iteration.GLSL)[1])
        self.assertAlmostEqual(1 - factor * 0, 1.0)
        self.assertAlmostEqual(1 - factor * 255 / 255, 0.42)
        self.assertIn("face * ao", iteration.GLSL)

    def test_semantics_and_feedback(self):
        s = common.asset("material.glsl")
        for semantic, ids in {"PLANT": (2,3,4,15), "METAL": (13,27,28), "SAND": (7,9),
                              "ICE": (8,), "WATER": (1,), "LEAF": (5,), "WOOD": (30,),
                              "LAVA": (39,), "SNOW": (80,)}.items():
            line = next(l for l in s.splitlines() if "return HB_" + semantic + ";" in l)
            self.assertEqual(tuple(map(int, re.findall(r"id == (\d+)u", line))), ids)
        self.assertIn("id >= 32u && id <= 63u && id != 46u", s)
        self.assertIn("id >= 81u && id <= 96u", s)
        self.assertIn("float mode = 0.0;", common.feedback_shader())
        self.assertNotIn("@HB_", common.sample_shader())
        self.assertIn("format == texelFetch(colortex18", common.asset("format.glsl"))

    def test_stage_shift_moves_compute_and_only_program_properties(self):
        programs = {"world0/deferred.csh":"compute", "world0/deferred1_a.csh":"extra",
                    "composite.fsh":"root", "lib/deferred.fsh":"include"}
        out, obsolete = common.shift_programs(programs, {"deferred":1, "composite":2})
        self.assertEqual(out, {"world0/deferred1.csh":"compute", "world0/deferred2_a.csh":"extra",
                               "composite2.fsh":"root"})
        self.assertEqual(obsolete, set(programs) - {"lib/deferred.fsh"})
        settings = ("texture.deferred.colortex0 = deferred.png\ntexture.composite.noisetex = X\n"
                    "flip.world-1/deferred.colortex0=false\nscale.deferred1=1.0\n"
                    "blend.composite.colortex3=off\nprogram.world1/composite.enabled=TEST\n")
        self.assertEqual(common.shift_properties(settings, {"deferred":1, "composite":2}),
                         settings.replace("/deferred.", "/deferred1.").replace("scale.deferred1","scale.deferred2")
                         .replace("blend.composite.", "blend.composite2.").replace("/composite.", "/composite2."))

    def test_runtime_dispatch_preserves_option_and_native_body(self):
        src = """#ifdef EXTRA
float light(float a, float b){
#else
float light(float a){
#endif
#ifdef VOXY
    return a * 0.25;
#else
    return a;
#endif
}
"""
        s = variants.runtime_variants(src, ("VOXY",))
        self.assertEqual(s.count("if (hbActive())"), 1)
        self.assertIn("#ifdef EXTRA", s)
        self.assertIn("return a;", s.split("} else {")[1])


def shader(z, name):
    return z.read("shaders/" + name).decode("utf-8-sig").replace("\r\n","\n")


def compile_if_available(z, stages):
    compiler = shutil.which("glslangValidator")
    if not compiler:
        return
    def expand(name):
        def include(m):
            n = m[1]
            return expand(n.lstrip("/") if n.startswith("/") else str(PurePosixPath(name).parent / n))
        return re.sub(r'^[ \t]*#include\s+"([^"]+)"[^\n]*', include, shader(z,name), flags=re.M)
    with TemporaryDirectory() as tmp:
        for stage in stages:
            path = Path(tmp) / "stage.frag"
            path.write_text(expand(stage).replace("\n", "\n#define MC_VERSION 12104\n#define MC_HAND_DEPTH 0.125\n",1),encoding="utf-8")
            subprocess.run([compiler,"-S","frag",str(path)],check=True,capture_output=True,text=True)


class ArchiveTests(unittest.TestCase):
    def audit(self, env, family, inspect):
        raw = os.environ.get(env)
        if not raw:
            self.skipTest("Set " + env + " to the original ZIP")
        with TemporaryDirectory() as temp:
            out = Path(temp)/"out.zip"
            self.assertEqual(adapter.build(Path(raw),out), (family,"voxy"))
            with ZipFile(out) as z:
                self.assertIsNone(z.testzip())
                self.assertEqual(len(z.namelist()),len(set(z.namelist())))
                self.assertIn("size.buffer.colortex21 = 1 1",shader(z,"shaders.properties"))
                inspect(z)
            with self.assertRaisesRegex(ValueError,"unused output"):
                adapter.build(Path(raw),out)

    def test_bliss_original(self):
        def inspect(z):
            for world in ("world0/","world-1/","world1/"):
                self.assertTrue(shader(z,world+"composite2.fsh").startswith("#version 120"))
                self.assertIn("bliss_opaque",shader(z,world+"deferred.fsh"))
                self.assertIn("bliss_water",shader(z,world+"composite.fsh"))
            self.assertIn("if (hbActive())",shader(z,"dimensions/composite1.fsh"))
            self.assertIn("hbShadeWater()",shader(z,"include/horizon/bliss_water.glsl"))
            self.assertIn("hbDepth(bed.w",shader(z,"include/horizon/bliss_opaque.glsl"))
            compile_if_available(z,["world0/deferred.fsh","world0/composite.fsh","world0/composite15.fsh"])
        self.audit("BLISS_212_ZIP","bliss",inspect)

    def test_iteration_original(self):
        def inspect(z):
            for world in ("","world-1/","world1/"):
                self.assertNotIn("shaders/"+world+"composite.csh",z.namelist())
                self.assertIn("Composite_Copy_CS",shader(z,world+"composite1.csh"))
                self.assertIn("iteration_water",shader(z,world+"composite.fsh"))
            self.assertIn("size.buffer.colortex24 = 1 1",shader(z,"shaders.properties"))
            self.assertIn("imageStore(colorimg24",shader(z,"Lib/Programs/Composite/Exposure_CS.glsl"))
            for tag,targets in (("terrain","0,1,2,19,20"),("water","3,4,5")):
                src=shader(z,"include/horizon/iteration_"+tag+".glsl")
                self.assertEqual(re.findall(r"RENDERTARGETS:\s*([\d,]+)",src),[targets])
                self.assertIn("voxy_emitFragment(v);",src)
            compile_if_available(z,["deferred.fsh","composite.fsh","composite91.fsh"])
        self.audit("ITERATIONRP_0831_ZIP","iterationrp",inspect)


if __name__ == "__main__":
    unittest.main()
