"""Self-tests of scripts/face/prepare_smoke_dataset.py with GENERATED, NON-FACE images only (coloured patterns standing in for 'faces'). No real person, no consent, no model.
    python3 -m unittest discover -s scripts/face/tests -v
Real runs can never use the synthetic mode and the synthetic mode refuses a real manifest: both directions are tested."""
import copy, datetime, json, os, subprocess, sys, tempfile, unittest
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
FACE = os.path.dirname(HERE)
ROOT = os.path.abspath(os.path.join(FACE, "..", ".."))
sys.path.insert(0, os.path.join(FACE, "validation")); sys.path.insert(0, FACE)
import prepare_smoke_dataset as PS, manifest_check

TEMPLATE = os.path.join(ROOT, "docs", "templates", "face_eval_manifest.TEMPLATE.json")
TMP = tempfile.mkdtemp(prefix="smoke_selftest_")


def pattern_photo(path, colour, faces, size=(800, 600), seed=1):
    """A noisy background with a coloured rounded square per 'face' (a stand-in, NOT a face). Returns the face annotations."""
    import cv2
    r = np.random.RandomState(seed)
    im = (r.rand(size[1], size[0], 3) * 80 + 90).astype(np.uint8)
    ann = []
    for (x, y, w, h, ident) in faces:
        cv2.rectangle(im, (x, y), (x + w, y + h), colour[ident], -1)
        for (fx, fy) in ((.3, .38), (.7, .38), (.5, .58), (.35, .78), (.65, .78)):
            cv2.circle(im, (int(x + fx * w), int(y + fy * h)), max(2, w // 20), (255, 255, 255), -1)
        ann.append({"identity": ident, "bucket": "medium", "box": [x, y, w, h], "landmarks": [[x + fx * w, y + fy * h] for fx, fy in ((.3, .38), (.7, .38), (.5, .58), (.35, .78), (.65, .78))]})
    os.makedirs(os.path.dirname(path), exist_ok=True)
    cv2.imwrite(path, im)
    return ann


def make_dataset(root, synthetic=True):
    colour = {"P001": (200, 40, 40), "P002": (40, 40, 200)}
    imgs = os.path.join(root, "imgs")
    specs = [("A1", "smoke/A_01.jpg", [(250, 150, 220, 260, "P001")]), ("A2", "smoke/A_02.jpg", [(300, 120, 200, 240, "P001")]),
             ("B1", "smoke/B_01.jpg", [(260, 160, 230, 270, "P002")]), ("B2", "smoke/B_02.jpg", [(280, 140, 210, 250, "P002")]),
             ("AB", "smoke/AB_01.jpg", [(120, 150, 200, 240, "P001"), (480, 160, 190, 230, "P002")]), ("NONE", "smoke/NONE_01.jpg", [])]
    items = []
    for k, (sc, rel, faces) in enumerate(specs):
        ann = pattern_photo(os.path.join(imgs, rel), colour, faces, seed=k + 1)
        items.append({"image": rel, "sha256": PS.sha256_file(os.path.join(imgs, rel)), "scenario": sc, "identities": sorted({f["identity"] for f in ann}), "source": "generated pattern",
                      "subset": "smoke", "width": 800, "height": 600, "faces": ann})
    m = {"dataset_id": "synthetic-smoke-1", "kind": "smoke_functional", "synthetic": synthetic,
         "approval": {"approved_by": "SYNTHETIC", "approval_ref": "none", "date": "2026-01-01", "consent_basis": "SYNTHETIC", "permitted_use": "synthetic self-test evaluation", "retention_days": 1, "delete_by": "2099-01-01",
                      "storage_path": "/tmp/x", "access_list": ["selftest"], "encrypted_storage": True, "custodian": "selftest"},
         "participants": [{"identity": "P001"}, {"identity": "P002"}], "items": items}
    return m, imgs


def run_cli(args):
    return subprocess.run([sys.executable, os.path.join(FACE, "prepare_smoke_dataset.py")] + args, capture_output=True, text=True)


class Template(unittest.TestCase):
    def test_template_is_refused_everywhere(self):
        m = json.load(open(TEMPLATE))
        self.assertFalse(manifest_check.eligible(m))
        r = subprocess.run([sys.executable, os.path.join(FACE, "validation", "manifest_check.py"), TEMPLATE], capture_output=True, text=True)
        self.assertEqual(r.returncode, 1); self.assertIn("NOT ELIGIBLE", r.stdout)
        r = subprocess.run([sys.executable, os.path.join(FACE, "eval_face_matching.py"), "--manifest", TEMPLATE, "--images", "/nonexistent", "--yunet", "x", "--sface", "y", "--approvals", "z"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 2); self.assertIn("REFUSED", r.stdout)
        r = run_cli(["--manifest", TEMPLATE, "--images", "/nonexistent", "--out", os.path.join(TMP, "tpl_out")])
        self.assertEqual(r.returncode, 2, r.stderr); self.assertIn("REFUSED", r.stderr); self.assertFalse(os.path.exists(os.path.join(TMP, "tpl_out")))

    def test_a_smoke_manifest_can_never_satisfy_the_evaluation_gate(self):
        m, _ = make_dataset(os.path.join(TMP, "gate"), synthetic=False)
        self.assertFalse(manifest_check.eligible(m), "two people can not meet the minimum dataset: the eval driver must refuse a smoke manifest")


class Gate(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(dir=TMP); self.m, self.imgs = make_dataset(self.root)

    def problems(self, m=None, synth=True, out=None):
        return PS.validate(m or self.m, self.imgs, out or os.path.join(self.root, "out"), synth)

    def test_synthetic_ok(self):
        self.assertEqual(self.problems(), [])

    def test_real_run_refuses_synthetic_and_selftest_refuses_real(self):
        self.assertTrue(any("flagged synthetic" in p for p in self.problems(synth=False)))
        real = copy.deepcopy(self.m); real["synthetic"] = False
        self.assertTrue(any("accepts only a manifest flagged synthetic" in p for p in self.problems(real, synth=True)))

    def real_manifest(self):
        m = copy.deepcopy(self.m); m["synthetic"] = False
        today = datetime.date.today()
        m["approval"] = {"approved_by": "Reviewer R", "approval_ref": "REF-1", "date": today.isoformat(), "consent_basis": "explicit written consent", "permitted_use": "internal offline evaluation",
                         "retention_days": 14, "delete_by": (today + datetime.timedelta(days=14)).isoformat(), "storage_path": "/srv/secure/face_eval", "access_list": ["Custodian C"], "encrypted_storage": True, "custodian": "Custodian C"}
        for p in m["participants"]:
            p.update({"adult_confirmed": True, "consent_ref": "CF-" + p["identity"], "consent_date": today.isoformat(), "withdrawn": False})
        return m

    def test_real_manifest_gates(self):
        outside = tempfile.mkdtemp(dir=TMP)
        m = self.real_manifest()
        self.assertEqual(PS.validate(m, self.imgs, outside, False), [])      # complete record, outside the repo: eligible
        for mut, needle in (
            (lambda x: x["approval"].update(approved_by="______"), "approved_by"),
            (lambda x: x["approval"].update(encrypted_storage=False), "encrypted_storage"),
            (lambda x: x["approval"].update(retention_days=90, delete_by=(datetime.date.today() + datetime.timedelta(days=90)).isoformat()), "delete_by"),
            (lambda x: x["approval"].update(storage_path=os.path.join(ROOT, "face_data")), "storage_path"),
            (lambda x: x["participants"][0].update(consent_ref=""), "consent_ref"),
            (lambda x: x["participants"][1].update(adult_confirmed=False), "adult_confirmed"),
            (lambda x: x["participants"][0].update(withdrawn=True), "withdrawn"),
            (lambda x: x["participants"][0].update(name="Jane"), "personal identifiers"),
            (lambda x: x["items"][0].update(source=""), "source"),
        ):
            mm = copy.deepcopy(m); mut(mm)
            self.assertTrue(any(needle in p for p in PS.validate(mm, self.imgs, outside, False)), needle)
        self.assertTrue(any("inside the repository" in p for p in PS.validate(m, self.imgs, os.path.join(ROOT, "tmp_face_out"), False)))

    def test_structural_refusals(self):
        for mut, needle in (
            (lambda x: x["items"].pop(0), "scenario A1"),
            (lambda x: x["items"][4]["faces"].pop(), "do not match"),
            (lambda x: x["items"][5].update(faces=x["items"][0]["faces"]), "do not match"),
            (lambda x: x["items"][0].update(sha256="0" * 64), "sha256"),
            (lambda x: x["items"][0].update(image="smoke/missing.jpg"), "not found"),
            (lambda x: x["items"][0].update(image="../etc/passwd"), "unsafe"),
            (lambda x: x["participants"][1].update(identity="Alice"), "pseudonymous"),
            (lambda x: x["participants"].pop(), "exactly two"),
            (lambda x: x.update(kind="other"), "kind"),
            (lambda x: x["items"][0]["faces"][0].update(landmarks=[]), "landmarks"),
        ):
            mm = copy.deepcopy(self.m); mut(mm)
            self.assertTrue(any(needle in p for p in self.problems(mm)), (needle, self.problems(mm)))


class EndToEnd(unittest.TestCase):
    def test_synthetic_end_to_end(self):
        root = tempfile.mkdtemp(dir=TMP); m, imgs = make_dataset(root)
        mp = os.path.join(root, "manifest.json"); json.dump(m, open(mp, "w"))
        out = os.path.join(root, "out")
        r = run_cli(["--manifest", mp, "--images", imgs, "--out", out, "--synthetic-selftest"])
        self.assertEqual(r.returncode, 0, r.stderr); self.assertIn("SYNTHETIC", r.stderr)
        fm = json.load(open(os.path.join(out, "smoke_frames_manifest.json"))); self.assertIn("WATERMARK", fm); self.assertTrue(fm["synthetic"])
        self.assertIn("functional smoke test only", fm["SCOPE"])
        import cv2
        ladder = [i for i in fm["items"] if i.get("kind") == "photo_window"]
        self.assertEqual(len(ladder), 4 * 6, "A1, A2, B1, B2 (1 face each) + AB (2 faces) = 6 faces x 4 sizes")
        for it in fm["items"]:
            im = cv2.imread(os.path.join(out, "frames", it["image"])); self.assertEqual(im.shape[:2], (360, 640), it["image"])
            for f in it["faces"]:
                x, y, w, h = f["box"]; self.assertTrue(x >= 0 and y >= 0 and x + w <= 640 and y + h <= 360, (it["image"], f))
        for it in ladder:
            self.assertIn(it["target_face_px"], (30, 50, 80, 120))
            primary = min(it["faces"], key=lambda f: abs(f["face_px"] - it["target_face_px"]))
            self.assertAlmostEqual(primary["face_px"], it["target_face_px"], delta=1.5)
        scenes = {i["scene"]: i for i in fm["items"] if i.get("kind") == "ad_composite"}
        self.assertEqual(set(scenes), {"ad-1-both", "ad-2-both", "ad-3-B-only", "ad-4-A-only", "ad-5-together-photo", "ad-6-no-people"})
        self.assertEqual({f["face_px"] for f in scenes["ad-1-both"]["faces"]}, {120.0, 50.0}); self.assertEqual({f["face_px"] for f in scenes["ad-2-both"]["faces"]}, {80.0, 30.0})
        self.assertEqual(scenes["ad-6-no-people"]["faces"], [])
        idx = json.load(open(os.path.join(out, "scene_index.json")))["persons"]
        for p in ("P001", "P002"):
            ads = {s["ad"] for s in idx[p]}; srcs = {s["source_image"] for s in idx[p]}
            self.assertGreaterEqual(len(ads), 2, "each person appears in two different advertisements"); self.assertGreaterEqual(len(srcs), 2, "from different photographs")
        self.assertNotIn("ad-3", {s["ad"] for s in idx["P001"]}); self.assertNotIn("ad-4", {s["ad"] for s in idx["P002"]})     # absent-person scenes
        self.assertTrue(any(i["kind"] == "no_face_photo" for i in fm["items"]))
        log = json.load(open(os.path.join(out, "custody_log.json")))
        self.assertIsNone(log["deletion"]["deleted_utc"]); self.assertEqual(log["access_events"], []); self.assertIn("WATERMARK", log)
        listed = {f["path"] for f in log["derived_files"]}; self.assertIn("smoke_frames_manifest.json", listed); self.assertTrue(any(p.startswith("frames/") for p in listed))
        for f in log["derived_files"]:
            self.assertEqual(PS.sha256_file(os.path.join(out, f["path"])), f["sha256"])
        self.assertEqual(oct(os.stat(out).st_mode & 0o777), "0o700"); self.assertEqual(oct(os.stat(os.path.join(out, "frames")).st_mode & 0o777), "0o700")
        # the produced manifest is still not an evaluation manifest
        self.assertFalse(manifest_check.eligible(fm))

    def test_real_flagged_manifest_refused_in_selftest_mode_and_nothing_written(self):
        root = tempfile.mkdtemp(dir=TMP); m, imgs = make_dataset(root, synthetic=False)
        mp = os.path.join(root, "manifest.json"); json.dump(m, open(mp, "w")); out = os.path.join(root, "out")
        r = run_cli(["--manifest", mp, "--images", imgs, "--out", out, "--synthetic-selftest"])
        self.assertEqual(r.returncode, 2); self.assertFalse(os.path.exists(out))


if __name__ == "__main__":
    unittest.main()
