"""Self-test of scripts/face/make_synthetic_inputs.py and compare_device_dump.py (the host side of the synthetic XT5 NPU smoke test). Generated tensors only; the 'device dump' is a SIMULATED
fp16-rounded copy of the reference outputs; no third-party weights, no face, no RKNN toolkit. Run: python3 -m unittest discover -s scripts/face/tests -v"""
import hashlib, os, struct, subprocess, sys, tempfile, unittest
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__)); FACE = os.path.dirname(HERE)
sys.path.insert(0, FACE)
import compare_device_dump as D

TMP = tempfile.mkdtemp(prefix="synth_selftest_")


class Generator(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run([sys.executable, os.path.join(FACE, "make_synthetic_inputs.py"), TMP], check=True, capture_output=True)

    def test_binary_layout_matches_the_device_reader_and_the_npz_holds_the_same_integers(self):
        b = open(os.path.join(TMP, "npu_synthetic_inputs.bin"), "rb").read()
        self.assertEqual(b[:8], b"NPUSYN01"); ny, ns = struct.unpack("<II", b[8:16]); self.assertEqual((ny, ns), (8, 8))
        self.assertEqual(len(b), 16 + ny * 3 * 384 * 640 + ns * 3 * 112 * 112)
        y = np.frombuffer(b, np.uint8, ny * 3 * 384 * 640, 16).reshape(ny, 3, 384, 640); s = np.frombuffer(b, np.uint8, ns * 3 * 112 * 112, 16 + ny * 3 * 384 * 640).reshape(ns, 3, 112, 112)
        zy, zs = np.load(os.path.join(TMP, "yunet_in.npz")), np.load(os.path.join(TMP, "sface_in.npz"))
        self.assertTrue((zy["x"] == y).all() and (zs["x"] == s).all())                              # ONNX float32 input == device uint8 input, value for value
        self.assertEqual(open(os.path.join(TMP, "npu_synthetic_inputs.sha256")).read().split()[0], hashlib.sha256(b).hexdigest())

    def test_yunet_frames_have_symmetric_twelve_pixel_zero_bars(self):
        x = np.load(os.path.join(TMP, "yunet_in.npz"))["x"]
        self.assertTrue((x[:, :, :12, :] == 0).all() and (x[:, :, 372:, :] == 0).all()); self.assertGreater(x[:, :, 12:372, :].max(), 0)
        self.assertEqual((int(np.load(os.path.join(TMP, "yunet_in.npz"))["src_w"]), int(np.load(os.path.join(TMP, "yunet_in.npz"))["src_h"])), (640, 360))


def fp16(a):
    return np.asarray(a, np.float32).astype(np.float16).astype(np.float32)


class Compare(unittest.TestCase):
    def setUp(self):
        r = np.random.default_rng(3)
        self.yin = {"x": np.zeros((2, 3, 384, 640), np.float32), "src_w": 640, "src_h": 360}
        self.ry = {}
        for k, w in (("cls", 1), ("obj", 1), ("bbox", 4), ("kps", 10)):
            for s in (8, 16, 32): self.ry[f"{k}_{s}"] = (r.normal(0, 1, (2, (384 // s) * (640 // s), w)) * (0.001 if k == "obj" else 1)).astype(np.float32) - (8 if k == "obj" else 0)
        self.rs = {"fc1": r.normal(0, 1, (8, 128)).astype(np.float32)}

    def test_fp16_rounded_device_dump_passes_and_names_are_explicit(self):
        got = {k: fp16(v) for k, v in self.ry.items()}; got["fc1"] = fp16(self.rs["fc1"])
        out = D.compare(self.ry, self.rs, got, self.yin, None); self.assertTrue(out["pass"], out)
        self.assertGreater(out["sface"]["sample_cosine_min"], 0.9999)

    def test_nan_wrong_embedding_missing_and_misshaped_arrays_fail(self):
        got = {k: fp16(v) for k, v in self.ry.items()}; got["fc1"] = fp16(self.rs["fc1"])
        bad = dict(got); bad["cls_8"] = got["cls_8"].copy(); bad["cls_8"][0, 0, 0] = np.nan
        self.assertFalse(D.compare(self.ry, self.rs, bad, self.yin, None)["pass"])
        bad = dict(got); bad["fc1"] = np.random.default_rng(9).normal(0, 1, (8, 128)).astype(np.float32)
        self.assertFalse(D.compare(self.ry, self.rs, bad, self.yin, None)["pass"])
        bad = dict(got); del bad["kps_32"]
        with self.assertRaises(SystemExit): D.compare(self.ry, self.rs, bad, self.yin, None)
        bad = dict(got); bad["fc1"] = got["fc1"][:4]
        with self.assertRaises(SystemExit): D.compare(self.ry, self.rs, bad, self.yin, None)
        bad = dict(got); bad["extra"] = got["fc1"]
        with self.assertRaises(SystemExit): D.compare(self.ry, self.rs, bad, self.yin, None)


if __name__ == "__main__":
    unittest.main()
