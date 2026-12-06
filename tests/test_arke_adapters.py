"""Set the versioned *_ZIP variables in ArchiveTests to run integration tests on local originals."""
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
import arke_native_voxy as native_voxy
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


    def test_bliss_normal_and_foreground(self):
        opaque = common.asset("bliss_opaque.glsl")
        self.assertIn("greaterThanEqual(n.xy,vec2(0.0))", opaque)
        self.assertNotIn("sign(n.xy)", opaque)
        water = common.asset("bliss_water_main.glsl")
        self.assertIn("base.rgb+(1.0-base.a)*shaded.a*shaded.rgb", water)
        self.assertNotIn("mix(base.rgb,shaded.rgb", water)

    def test_native_slot_move_and_runtime_branch(self):
        src = "colortex18Format colorimg19 colortex180 /* RENDERTARGETS: 0,19,18 */"
        self.assertEqual(native_voxy.move_resources(src),
                         "colortex24Format colorimg25 colortex180 /* RENDERTARGETS: 0,25,24 */")
        src = "float fog() {\n#ifdef DH\nreturn d;\n#elif defined VOXY\nreturn v;\n#else\nreturn n;\n#endif\n}\n"
        result = native_voxy.post_program(src)
        self.assertIn("if (hbActive())", result)
        self.assertIn("return n;", result)
        self.assertIn("return v;", result)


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
                self.assertIn("size.buffer.colortex21 = 2 1",shader(z,"shaders.properties"))
                timing = shader(z,"include/horizon/timing.glsl")
                self.assertIn("int(gl_FragCoord.x) == 1",timing)
                self.assertIn("gbufferProjection[0][0],gbufferProjection[1][1]",timing)
                self.assertIn("float(frameCounter), mode, -8192.0",timing)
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

    def check_native_voxy(self, env, pack, material_ids):
        def inspect(z):
            mask = shader(z,"include/horizon/custom_id.glsl")
            for semantic, value in material_ids.items():
                self.assertIn(f"case {semantic}: return {value}u;",mask)
            solid = shader(z,"include/horizon/opaque.glsl")
            water = shader(z,"include/horizon/translucent.glsl")
            self.assertIn("pow(1.0 - 0.58*coverage,1.0/2.2)",solid)
            self.assertIn("voxy_emitFragment(sampleData);",solid)
            self.assertLess(solid.index("gbufferData0 = texelFetch("),solid.index("if (layer.w <= 0.0) return;"))
            self.assertIn("sampleData.thickness",water)
            self.assertIn("-layer.w)",water)
            self.assertIn("if (hbActive())",shader(z,"include/horizon/deferred1.glsl"))
            if pack == "bsl":
                self.assertIn("gbufferData0.rgb *= gbufferData0.a",water)
                self.assertIn("GetWaterFog(vec3(0,0,parameters.thickness)",water)
            else:
                deferred = shader(z,"include/horizon/deferred1.glsl")
                self.assertNotIn("DRAWBUFFERS:",deferred)
                self.assertEqual(deferred.count("RENDERTARGETS:"),4)
                self.assertIn("RENDERTARGETS: 0,5,25,24",deferred)
                self.assertIn("hbActive() ? max(far,hbRadius()) : far",shader(z,"lib/common.glsl"))
                self.assertIn("-parameters.thickness",shader(z,"lib/materials/specificMaterials/translucents/water.glsl"))
            for world in ("world0/","world-1/","world1/"):
                for slot, include in (("deferred","unpack"),("deferred1","opaque"),("deferred2","translucent"),
                                      ("deferred4","deferred1"),("composite91","timing")):
                    self.assertIn(f'"/include/horizon/{include}.glsl"',shader(z,world+slot+".fsh"))
                self.assertIn("shaders/"+world+"shadowcomp.csh", z.namelist())
                compile_if_available(z, [world+"deferred.fsh",world+"composite91.fsh"])
            with ZipFile(os.environ[env]) as original:
                expected = common.shift_properties(shader(original,"shaders.properties"), {"deferred":3})
                self.assertEqual(shader(z,"shaders.properties"), expected + common.FEEDBACK_SIZE)
        self.audit(env,pack,inspect)

    def test_complementary_original(self):
        self.check_native_voxy("COMPLEMENTARY_593_ZIP","complementary",
            {"HB_WATER":32000,"HB_PLANT":10005,"HB_LEAF":10009,"HB_SAND":10232,"HB_ICE":32004,
             "HB_METAL":10264,"HB_WOOD":10160,"HB_LAVA":10068,"HB_EMISSIVE":10412,"HB_SNOW":10380,
             "27u":10292,"32u":10448,"81u":31028})

    def test_bsl_original(self):
        self.check_native_voxy("BSL_1011_ZIP","bsl",
            {"HB_WATER":20000,"HB_PLANT":10000,"HB_LEAF":10500,"HB_SAND":25099,"HB_ICE":20270,
             "HB_METAL":25099,"HB_WOOD":25099,"HB_LAVA":15302,"HB_EMISSIVE":15114,"HB_SNOW":25099,
             "32u":15119,"81u":20151})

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
