"""Self-tests of scripts/face/stage_b_host_run.py with GENERATED non-face images and STAND-IN ONNX models only (no real person, no real weights). Real-model code paths on non-face data are exercised
by hand (docs/FACE_STAGE_B_PREPARATION.md section 6). Covers: the gates refuse before any image is decoded or model opened; the synthetic end-to-end run writes every output with 0600 files."""
import copy, datetime, json, os, struct, subprocess, sys, tempfile, unittest
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__)); FACE = os.path.dirname(HERE); ROOT = os.path.abspath(os.path.join(FACE, "..", ".."))
sys.path.insert(0, HERE); sys.path.insert(0, FACE); sys.path.insert(0, os.path.join(FACE, "validation"))
import standin_models as SM
from test_prepare_smoke_dataset import make_dataset, TEMPLATE

TMP = tempfile.mkdtemp(prefix="stage_b_selftest_")
CLI = os.path.join(FACE, "stage_b_host_run.py")
APPROVALS_TEMPLATE = os.path.join(ROOT, "docs", "approvals", "model_use_approval.TEMPLATE.json")


def models():
    face = {"x": 260, "y": 40 + 12, "w": 120, "h": 150, "score": 0.95, "landmarks": [[290, 90], [350, 90], [320, 120], [295, 150], [345, 150]]}
    y, s = os.path.join(TMP, "yunet.onnx"), os.path.join(TMP, "sface.onnx")
    SM.make_yunet(y, [face], 640, 384); SM.make_sface(s)
    return y, s


def cli(args):
    return subprocess.run([sys.executable, CLI] + args, capture_output=True, text=True)


class Gates(unittest.TestCase):
    def test_unsigned_template_manifest_is_refused_before_anything(self):
        y, s = models(); out = os.path.join(TMP, "tpl_out")
        r = cli(["--manifest", TEMPLATE, "--images", "/nonexistent", "--out", out, "--yunet", y, "--sface", s, "--approvals", APPROVALS_TEMPLATE])
        self.assertEqual(r.returncode, 2, r.stderr); self.assertIn("REFUSED", r.stderr); self.assertFalse(os.path.exists(out))

    def real_manifest(self, root, storage):
        m, imgs = make_dataset(root); m["synthetic"] = False
        today = datetime.date.today()
        m["approval"] = {"approved_by": "Reviewer R", "approval_ref": "REF-1", "date": today.isoformat(), "consent_basis": "explicit written consent", "permitted_use": "internal offline evaluation",
                         "retention_days": 14, "delete_by": (today + datetime.timedelta(days=14)).isoformat(), "storage_path": storage, "access_list": ["Custodian C"], "encrypted_storage": True, "custodian": "Custodian C"}
        for p in m["participants"]:
            p.update({"adult_confirmed": True, "consent_ref": "CF-" + p["identity"], "consent_date": today.isoformat(), "withdrawn": False})
        mp = os.path.join(root, "m.json"); json.dump(m, open(mp, "w"))
        return mp, imgs

    def test_complete_manifest_but_unsigned_model_approval_refuses_with_exit_3(self):
        root = tempfile.mkdtemp(dir=TMP); storage = os.path.join(root, "secure"); mp, imgs = self.real_manifest(root, storage)
        y, s = models(); out = os.path.join(storage, "run")
        r = cli(["--manifest", mp, "--images", imgs, "--out", out, "--yunet", y, "--sface", s, "--approvals", APPROVALS_TEMPLATE])
        self.assertEqual(r.returncode, 3, r.stderr); self.assertIn("model approval", r.stderr); self.assertFalse(os.path.exists(out))

    def test_out_outside_approved_storage_path_refused(self):
        root = tempfile.mkdtemp(dir=TMP); mp, imgs = self.real_manifest(root, os.path.join(root, "secure"))
        y, s = models(); out = os.path.join(root, "elsewhere")
        r = cli(["--manifest", mp, "--images", imgs, "--out", out, "--yunet", y, "--sface", s, "--approvals", APPROVALS_TEMPLATE])
        self.assertEqual(r.returncode, 2); self.assertIn("storage_path", r.stderr); self.assertFalse(os.path.exists(out))

    def test_out_inside_repo_refused(self):
        root = tempfile.mkdtemp(dir=TMP); m, imgs = make_dataset(root); mp = os.path.join(root, "m.json"); json.dump(m, open(mp, "w"))
        y, s = models(); out = os.path.join(ROOT, "tmp_stage_b_must_not_exist")
        r = cli(["--manifest", mp, "--images", imgs, "--out", out, "--yunet", y, "--sface", s, "--approvals", APPROVALS_TEMPLATE, "--synthetic-selftest"])
        self.assertNotEqual(r.returncode, 0); self.assertFalse(os.path.exists(out))

    def test_real_run_refuses_synthetic_manifest(self):
        root = tempfile.mkdtemp(dir=TMP); m, imgs = make_dataset(root); mp = os.path.join(root, "m.json"); json.dump(m, open(mp, "w"))
        y, s = models(); out = os.path.join(root, "o")
        r = cli(["--manifest", mp, "--images", imgs, "--out", out, "--yunet", y, "--sface", s, "--approvals", APPROVALS_TEMPLATE])
        self.assertEqual(r.returncode, 2); self.assertFalse(os.path.exists(out))


class EndToEnd(unittest.TestCase):
    def test_synthetic_selftest_runs_every_stage(self):
        root = tempfile.mkdtemp(dir=TMP); m, imgs = make_dataset(root); mp = os.path.join(root, "m.json"); json.dump(m, open(mp, "w"))
        y, s = models(); out = os.path.join(root, "out")
        r = cli(["--manifest", mp, "--images", imgs, "--out", out, "--yunet", y, "--sface", s, "--approvals", APPROVALS_TEMPLATE, "--synthetic-selftest"])
        self.assertEqual(r.returncode, 0, r.stderr); self.assertIn("SYNTHETIC", r.stderr)
        rep = json.load(open(os.path.join(out, "stage_b_report.json")))
        self.assertIn("WATERMARK", rep); self.assertTrue(rep["synthetic"]); self.assertGreater(rep["faces"]["detected_candidates"], 0)
        for f in ("analysis/detections.json", "analysis/similarity.json", "analysis/margin_report.json", "analysis/opencv_reference.json", "analysis/embeddings.npz",
                  "xt5_inputs/npu_realface_inputs.bin", "xt5_inputs/yunet_in.npz", "xt5_inputs/sface_in.npz", "xt5_inputs/input_index.json", "custody_log.json"):
            self.assertTrue(os.path.exists(os.path.join(out, f)), f)
            self.assertEqual(os.stat(os.path.join(out, f)).st_mode & 0o777, 0o600, f)
        b = open(os.path.join(out, "xt5_inputs", "npu_realface_inputs.bin"), "rb").read()
        self.assertEqual(b[:8], b"NPUFAC01"); ny, ns = struct.unpack("<II", b[8:16])
        self.assertEqual(len(b), 16 + ny * 3 * 384 * 640 + ns * 3 * 112 * 112)
        self.assertEqual(ny, len(json.load(open(os.path.join(out, "frames", "..", "smoke_frames_manifest.json")))["items"]))
        yn = np.load(os.path.join(out, "xt5_inputs", "yunet_in.npz"))["x"]
        self.assertTrue((yn[:, :, :12] == 0).all() and (yn[:, :, 372:] == 0).all())               # symmetric 12 px bars
        self.assertTrue((yn == np.rint(yn)).all() and yn.max() <= 255)
        self.assertIn(rep["opencv_reference"]["status"], ("UNAVAILABLE", "ERROR", "NOT_EXERCISED", "MEASURED"))
        sim = json.load(open(os.path.join(out, "analysis", "similarity.json"))); self.assertIn("no accuracy claim", sim["SCOPE"])
        self.assertNotIn("threshold", json.dumps({k: v for k, v in sim.items() if k not in ("SCOPE",)}).lower())


if __name__ == "__main__":
    unittest.main()
