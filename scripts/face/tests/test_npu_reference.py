"""make_npu_reference.py with STAND-IN models and generated non-face 640x360 JPEGs (no real weights, no face, no approval involved).
    python3 -m unittest discover -s scripts/face/tests -v"""
import json, os, sys, unittest
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
FACE = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(FACE, "validation")); sys.path.insert(0, FACE); sys.path.insert(0, HERE)
import yunet_sface_host as H
import make_npu_reference as MR
import test_host_pipeline as T      # re-uses TMP, approvals_for, face, yunet_model, sface_model


class NpuReference(unittest.TestCase):
    def test_refuses_without_approval_and_writes_reference_with_it(self):
        from PIL import Image
        y = T.yunet_model("npu_y", [T.face(60, 40, 110, 130, 0.93), T.face(300, 90, 120, 140, 0.88), T.face(480, 150, 100, 120, 0.81)], in_w=640, in_h=384, dynamic=False)
        s = T.sface_model("npu_s")
        imgd = os.path.join(T.TMP, "npu_imgs"); os.makedirs(imgd, exist_ok=True)
        rng = np.random.default_rng(5)
        Image.fromarray(rng.integers(60, 160, (360, 640, 3), dtype=np.uint8)).save(os.path.join(imgd, "a.jpg"), quality=95)
        Image.fromarray(rng.integers(60, 160, (200, 300, 3), dtype=np.uint8)).save(os.path.join(imgd, "small.jpg"), quality=95)
        out = os.path.join(T.TMP, "npu_out")
        self.assertEqual(MR.main(["--yunet", y, "--sface", s, "--approvals", T.approvals_for(), "--images", imgd, "--out", out]), 3, "no approval record: refused")
        self.assertFalse(os.path.exists(os.path.join(out, "npu_reference.json")))
        ap = T.approvals_for(y, s)
        self.assertEqual(MR.main(["--yunet", y, "--sface", s, "--approvals", ap, "--images", imgd, "--out", out]), 4, "a non-640x360 image is refused")
        os.remove(os.path.join(imgd, "small.jpg"))
        self.assertEqual(MR.main(["--yunet", y, "--sface", s, "--approvals", ap, "--images", imgd, "--out", out]), 0)
        ref = json.load(open(os.path.join(out, "npu_reference.json")))
        self.assertEqual(ref["format"], "npu-smoke-reference-v1"); self.assertEqual(len(ref["images"]), 1); self.assertEqual(ref["dim"], 128)
        self.assertEqual(ref["images"][0]["sha256"], H.sha256_file(os.path.join(imgd, "a.jpg")))
        self.assertGreaterEqual(len(ref["images"][0]["faces"]), 1)
        tm = json.load(open(os.path.join(out, "npu_smoke_manifest.template.json")))
        self.assertEqual(tm["yunet_rknn"]["sha256"], "REPLACE_ME"); self.assertEqual(tm["npu_core"], 2)
        y640 = T.yunet_model("npu_y640", [T.face(60, 40, 110, 130)], in_w=640, in_h=640, dynamic=False)
        self.assertEqual(MR.main(["--yunet", y640, "--sface", s, "--approvals", T.approvals_for(y640, s), "--images", imgd, "--out", out]), 3, "a fixed 640x640 model is refused")


if __name__ == "__main__":
    unittest.main()
