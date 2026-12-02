"""Self-test of scripts/face/compare_onnx_rknn.py with SYNTHETIC stand-in models, synthetic tensors and a SIMULATED 'RKNN' side (the reference outputs rounded to float16 plus noise).
No third-party weights, no face, no RKNN toolkit. Says nothing about real conversion quality. Run: python3 -m unittest discover -s scripts/face/tests -v"""
import json, os, sys, tempfile, unittest
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__)); FACE = os.path.dirname(HERE)
sys.path.insert(0, FACE); sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(FACE, "validation"))
import compare_onnx_rknn as C, standin_models as S

TMP = tempfile.mkdtemp(prefix="cmp_selftest_")


def fp16(a):
    return np.asarray(a, np.float32).astype(np.float16).astype(np.float32)


def lm(x, y, w, h):
    return [[x + .30 * w, y + .38 * h], [x + .70 * w, y + .38 * h], [x + .50 * w, y + .58 * h], [x + .35 * w, y + .78 * h], [x + .65 * w, y + .78 * h]]


class SFaceCompare(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.onnx = os.path.join(TMP, "sface.onnx"); S.make_sface(cls.onnx)
        rng = np.random.default_rng(1)
        cls.x = rng.integers(0, 256, (12, 3, 112, 112)).astype(np.float32)
        cls.ref = C.run_onnx(cls.onnx, cls.x)

    def test_fp16_like_noise_passes(self):
        got = fp16(self.ref["fc1"] + np.random.default_rng(2).normal(0, 1e-3, self.ref["fc1"].shape))
        r = C.sface_compare(self.ref["fc1"], got)
        self.assertTrue(r["ok"], r); self.assertGreater(r["kendall_tau"], 0.98)

    def test_scrambled_output_fails(self):
        got = np.random.default_rng(3).normal(0, 1, self.ref["fc1"].shape).astype(np.float32)
        self.assertFalse(C.sface_compare(self.ref["fc1"], got)["ok"])

    def test_nan_and_zero_rejected(self):
        bad = self.ref["fc1"].copy(); bad[2, 5] = np.nan
        self.assertFalse(C.sface_compare(self.ref["fc1"], bad)["ok"])
        z = self.ref["fc1"].copy(); z[4] = 0
        r = C.sface_compare(self.ref["fc1"], z); self.assertFalse(r["ok"]); self.assertIn("zero or non-finite", r["reason"])

    def test_rank_swap_detected(self):
        got = self.ref["fc1"].copy(); got[[0, 1]] = got[[1, 0]]      # two samples swapped: pair structure changes
        self.assertFalse(C.sface_compare(self.ref["fc1"], got)["ok"])

    def test_kendall_basics(self):
        self.assertAlmostEqual(C.kendall_tau([1, 2, 3, 4], [10, 20, 30, 40]), 1.0)
        self.assertAlmostEqual(C.kendall_tau([1, 2, 3, 4], [4, 3, 2, 1]), -1.0)

    def test_cli_with_precomputed_npz(self):
        inp, out = os.path.join(TMP, "in.npz"), os.path.join(TMP, "out.npz")
        np.savez(inp, x=self.x); np.savez(out, fc1=fp16(self.ref["fc1"]))
        self.assertEqual(C.main(["--task", "sface", "--onnx", self.onnx, "--inputs", inp, "--rknn-out", out, "--json", os.path.join(TMP, "r.json")]), 0)
        self.assertTrue(json.load(open(os.path.join(TMP, "r.json")))["ok"])
        np.savez(out, fc1=np.zeros_like(self.ref["fc1"]) + 1.0)     # every embedding identical: rank structure lost
        self.assertEqual(C.main(["--task", "sface", "--onnx", self.onnx, "--inputs", inp, "--rknn-out", out]), 1)

    def test_no_rknn_source_is_an_error(self):
        inp = os.path.join(TMP, "in2.npz"); np.savez(inp, x=self.x)
        with self.assertRaises(SystemExit):
            C.main(["--task", "sface", "--onnx", self.onnx, "--inputs", inp])


class YuNetCompare(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.faces = [dict(x=100, y=120, w=64, h=64, score=0.9, landmarks=lm(100, 120, 64, 64)), dict(x=380, y=200, w=48, h=48, score=0.8, landmarks=lm(380, 200, 48, 48))]
        cls.onnx = os.path.join(TMP, "yunet.onnx"); S.make_yunet(cls.onnx, cls.faces)
        cls.x = np.random.default_rng(4).uniform(0, 255, (2, 3, 640, 640)).astype(np.float32)
        cls.ref = C.run_onnx(cls.onnx, cls.x)

    def test_identical_and_fp16_pass(self):
        r = C.yunet_compare(self.ref, {k: fp16(v) for k, v in self.ref.items()}, [(640, 640)] * 2, 640, 640)
        self.assertTrue(r["ok"], r); self.assertEqual(r["reference_faces"], 4); self.assertEqual(r["missed"], 0)

    def test_missed_face_fails(self):
        got = {k: v.copy() for k, v in self.ref.items()}
        for k in got:
            if k.startswith("cls_") or k.startswith("obj_"):
                got[k][1] = 0                                           # second image loses all faces
        r = C.yunet_compare(self.ref, got, [(640, 640)] * 2, 640, 640)
        self.assertFalse(r["ok"]); self.assertEqual(r["missed"], 2)

    def test_landmark_shift_fails(self):
        got = {k: v.copy() for k, v in self.ref.items()}
        for k in got:
            if k.startswith("kps_"):
                got[k] = got[k] + 0.5                                   # 0.5 cell = several px
        r = C.yunet_compare(self.ref, got, [(640, 640)] * 2, 640, 640)
        self.assertFalse(r["ok"]); self.assertGreater(r["landmark_err_px_max"], C.THRESHOLDS["yunet_landmark_err_px_max"])

    def test_missing_tensor_reported(self):
        got = {k: v for k, v in self.ref.items() if k != "kps_8"}
        r = C.yunet_compare(self.ref, got, [(640, 640)] * 2, 640, 640)
        self.assertFalse(r["ok"]); self.assertIn("kps_8", r["reason"])

    def test_cli_with_geometry(self):
        inp, out = os.path.join(TMP, "yin.npz"), os.path.join(TMP, "yout.npz")
        np.savez(inp, x=self.x, src_w=640, src_h=640); np.savez(out, **{k: fp16(v) for k, v in self.ref.items()})
        self.assertEqual(C.main(["--task", "yunet", "--onnx", self.onnx, "--inputs", inp, "--rknn-out", out]), 0)

    def test_match_faces_extra(self):
        a = [{"box": [0, 0, 10, 10], "score": .9, "landmarks": []}]
        b = a + [{"box": [50, 50, 10, 10], "score": .8, "landmarks": []}]
        pairs, missed, extra = C.match_faces(a, b); self.assertEqual((len(pairs), missed, extra), (1, 0, 1))


if __name__ == "__main__":
    unittest.main()
