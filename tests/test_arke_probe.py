import os
from pathlib import Path
import sys
import tempfile
import unittest
from zipfile import ZipFile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from prepare_arke_probe import build_probe, stages
from read_arke_probe import check_counts, read_counts


class ArkeProbeTests(unittest.TestCase):
    def test_gate_and_v1_clear_are_opt_in(self):
        split = stages([16, 17, 18, 19], live=False)
        live = stages([16, 17, 18, 19], live=True)
        self.assertNotIn("colortex15", "".join(split.values()))
        self.assertIn("texelFetch(colortex15, ivec2(0), 0)", live["deferred"])
        self.assertIn("header.r > 1.0 && all(equal(header.gba, vec3(0.0)))", live["deferred"])
        self.assertIn("const vec4 colortex15ClearColor = vec4(0.125, 0.25, 0.5, 0.0)", live["final"])
        self.assertIn("RENDERTARGETS: 5,11,14,16,17,18,19", live["deferred"])
        self.assertNotIn("#define VOXY", "".join(live.values()))

    def test_reject_inconclusive_or_mismatched_frames(self):
        off = dict(native=10, skyWritten=0, skyPreserved=5, mismatches=0)
        self.assertTrue(check_counts(off, "off"))
        self.assertFalse(check_counts(off, "on"))
        self.assertFalse(check_counts(dict(off, native=0), "off"))
        self.assertFalse(check_counts(dict(off, mismatches=1), "off"))
        self.assertTrue(check_counts(dict(off, skyWritten=2), "split"))
        self.assertFalse(check_counts(dict(off, skyWritten=2), "off"))

    def test_full_frame_readout_cannot_hide_missing_pixels(self):
        try:
            from PIL import Image
        except ImportError:
            self.skipTest("Pillow required for lossless screenshot decoding")
        signature = [(0,255,255), (255,0,255), (255,255,0), (255,255,255)]
        image = Image.new("RGB", (160, 150))
        for row, count in enumerate([0, 10000, 0, 14000]):
            for x, color in enumerate(signature):
                image.putpixel((80+x, 96+row), color)
            for bit in range(24):
                image.putpixel((84+bit, 96+row), (255,) * 3 if count & (1 << bit) else (0,) * 3)
        counts, flipped = read_counts(image)
        self.assertFalse(flipped)
        self.assertTrue(check_counts(counts, "off"))
        self.assertEqual(read_counts(image.transpose(Image.Transpose.FLIP_TOP_BOTTOM)), (counts, True))
        image.putpixel((84, 96), (255,255,255))
        with self.assertRaises(ValueError):
            read_counts(image)

    @unittest.skipUnless(os.environ.get("PHOTON_14_ZIP"), "requires native Photon 1.4")
    def test_original_pack_and_native_geometry_are_preserved(self):
        original = Path(os.environ["PHOTON_14_ZIP"])
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "probe.zip"
            build_probe(original, dest, [16, 17, 18, 19, 31], live=True)
            with ZipFile(dest) as probe, ZipFile(original) as native:
                self.assertIsNone(probe.testzip())
                self.assertEqual(len(probe.namelist()), len(set(probe.namelist())))
                geometry = [n for n in native.namelist() if "gbuffers" in n and n.endswith((".fsh", ".vsh"))]
                self.assertTrue(geometry)
                for name in geometry:
                    self.assertEqual(native.read(name), probe.read(name), name)
                for ext in ("vsh", "fsh"):
                    self.assertEqual(native.read(f"shaders/world0/deferred.{ext}"), probe.read(f"shaders/world0/deferred2.{ext}"))
                props = probe.read("shaders/shaders.properties")
                self.assertNotIn(b"flip.deferred1.colortex1", props)
                self.assertIn(b"size.buffer.colortex14 = 1.0 1.0", props)
            with self.assertRaises(FileExistsError):
                build_probe(original, dest, [31])
            with self.assertRaises(ValueError):
                build_probe(original, dest, [16, 17, 18, 19, 20, 21])


if __name__ == "__main__":
    unittest.main()
