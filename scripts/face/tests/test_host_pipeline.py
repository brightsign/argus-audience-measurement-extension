"""Self-tests of the host real-face pipeline machinery with SYNTHETIC stand-in models and non-face images only. Run:
    python3 -m unittest discover -s scripts/face/tests -v
Nothing here uses third-party weights, a real face or an approved dataset, and nothing here says anything about real detection or recognition accuracy."""
import datetime, json, math, os, subprocess, sys, tempfile, unittest
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
FACE = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(FACE, "validation")); sys.path.insert(0, FACE); sys.path.insert(0, HERE)
import yunet_sface_host as H, facelib, standin_models as S, eval_face_matching as EV, make_scale_fixtures as MS, manifest_check

TMP = tempfile.mkdtemp(prefix="face_selftest_")
TODAY = datetime.date.today().isoformat()


def approvals_for(*paths, **over):
    recs = []
    for p in paths:
        r = {"model_name": os.path.basename(p), "sha256": H.sha256_file(p), "scope": ["host_evaluation"], "approved_by": "TEST ONLY (self-test record, not an approval)", "reference": "selftest", "date": TODAY}
        r.update(over); recs.append(r)
    path = os.path.join(TMP, "approvals_%d.json" % len(os.listdir(TMP))); json.dump({"approvals": recs}, open(path, "w")); return path


def face(x, y, w, h, score=0.9, order_ok=True):
    lm = [[x + .30 * w, y + .38 * h], [x + .70 * w, y + .38 * h], [x + .50 * w, y + .58 * h], [x + .35 * w, y + .78 * h], [x + .65 * w, y + .78 * h]]
    if not order_ok:
        lm[0], lm[1] = lm[1], lm[0]; lm[3], lm[4] = lm[4], lm[3]
    return {"x": x, "y": y, "w": w, "h": h, "score": score, "landmarks": lm}


def yunet_model(name, faces, **kw):
    p = os.path.join(TMP, name + ".onnx"); S.make_yunet(p, faces, **kw); return p


def sface_model(name, **kw):
    p = os.path.join(TMP, name + ".onnx"); S.make_sface(p, **kw); return p


class ApprovalGate(unittest.TestCase):
    def test_gate(self):
        m = sface_model("g_sface"); other = sface_model("g_other", seed=9)
        with self.assertRaises(H.ApprovalError): H.ModelApprovals(None).require(m)                                   # no record at all
        with self.assertRaises(H.ApprovalError): H.ModelApprovals(approvals_for(other)).require(m)                 # record for another file's hash
        for bad in ({"approved_by": "______"}, {"approved_by": ""}, {"reference": " "}, {"scope": ["deployment"]}, {"date": "2999-01-01"}, {"date": "not-a-date"}):
            with self.assertRaises(H.ApprovalError, msg=str(bad)): H.ModelApprovals(approvals_for(m, **bad)).require(m)
        ok = H.ModelApprovals(approvals_for(m)).require(m); self.assertTrue(ok["approved"]); self.assertEqual(ok["sha256"], H.sha256_file(m))
        sm = H.ModelApprovals(None).require(m, smoke_nonface=True); self.assertFalse(sm["approved"]); self.assertIn("NON-BIOMETRIC", sm["watermark"])

    def test_models_refuse_without_approval(self):
        with self.assertRaises(H.ApprovalError): H.SFaceOnnx(sface_model("r_sface"), H.ModelApprovals(None))
        with self.assertRaises(H.ApprovalError): H.YuNetOnnx(yunet_model("r_yunet", []), H.ModelApprovals(None))

    def test_cli_gates(self):
        m = sface_model("c_sface"); y = yunet_model("c_yunet", [])
        r = subprocess.run([sys.executable, os.path.join(FACE, "host_face_pipeline.py"), "analyze", "--yunet", y, "--sface", m, "--approvals", approvals_for(m), "/nonexistent.jpg"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 3, r.stderr); self.assertIn("REFUSED", r.stderr)                           # YuNet has no record: stops before reading the image
        r = subprocess.run([sys.executable, os.path.join(FACE, "host_face_pipeline.py"), "smoke", "--sface", m], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)                                                                         # smoke without --smoke-test-nonface
        r = subprocess.run([sys.executable, os.path.join(FACE, "host_face_pipeline.py"), "smoke", "--sface", m, "--smoke-test-nonface", "--count", "2"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr); j = json.loads(r.stdout); self.assertIn("NON-BIOMETRIC", j["WATERMARK"]); self.assertEqual(j["embedder"]["dim"], 128)
        self.assertEqual(j["embedder"]["input"]["shape"], [1, 3, 112, 112]); self.assertEqual(j["embedder"]["output"]["shape"], [1, 128])
        r = subprocess.run([sys.executable, os.path.join(FACE, "host_face_pipeline.py"), "smoke", "--sface", m, "--smoke-test-nonface", "/some/photo.jpg"], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0, "smoke mode accepts no image files")


class YuNetPath(unittest.TestCase):
    def test_input_tensor_bgr_zero_pad(self):
        im = np.zeros((4, 8, 3), np.uint8); im[..., 0], im[..., 1], im[..., 2] = 10, 20, 30
        g = H.yunet_geometry(8, 4, 32, 32); x = H.yunet_input_bgr(im, g)
        self.assertEqual(x.shape, (1, 3, 32, 32)); self.assertEqual(x.dtype, np.float32)
        self.assertEqual(x[0, 0, 0, 0], 30); self.assertEqual(x[0, 1, 0, 0], 20); self.assertEqual(x[0, 2, 0, 0], 10)       # plane 0 = blue
        self.assertEqual(x[0, 0, 0, 8], 0); self.assertEqual(x[0, 0, 4, 0], 0)                                           # zero padding right and below
        self.assertEqual(H.yunet_geometry(320, 180, 640, 640)["scale"], 1.0); self.assertEqual(H.yunet_geometry(1280, 720, 640, 640)["scale"], 0.5)

    def test_onnx_round_trip_multi_face_order_and_downscale(self):
        truth = [face(40, 30, 32, 40), face(200, 100, 70, 90), face(400, 50, 150, 190)]
        det = H.YuNetOnnx(yunet_model("y3", truth), H.ModelApprovals(approvals_for(yunet_model("y3", truth))))
        faces = det.detect(np.full((360, 640, 3), 90, np.uint8)); self.assertEqual(len(faces), 3)
        for f in faces:
            t = min(truth, key=lambda c: abs(c["x"] - f["box"][0]) + abs(c["y"] - f["box"][1]))
            self.assertLess(abs(f["box"][2] - t["w"]), 1.5); self.assertLess(abs(f["box"][3] - t["h"]), 1.5)
            self.assertLess(f["landmarks"][0][0], f["landmarks"][1][0], "landmark 0 = eye at the image's LEFT")
            self.assertTrue(np.allclose(f["landmarks"], t["landmarks"], atol=0.05))
        self.assertEqual(det.mode_tag(), "yunet-fixed640x640-bgr255")
        d2 = H.YuNetOnnx(yunet_model("y1", [face(100, 80, 60, 80)]), H.ModelApprovals(None), smoke_nonface=True)       # 1280x720 source: scale 0.5
        f = d2.detect(np.full((720, 1280, 3), 90, np.uint8))[0]; self.assertAlmostEqual(f["box"][0], 200, delta=2); self.assertAlmostEqual(f["box"][2], 120, delta=2)

    def test_dynamic_graph_pads_to_multiple_of_32(self):
        p = yunet_model("ydyn", [face(100, 100, 80, 100)], in_w=640, in_h=384, dynamic=True)
        det = H.YuNetOnnx(p, H.ModelApprovals(None), smoke_nonface=True)
        self.assertEqual(det.mode_tag(), "yunet-dynamic-bgr255")
        fs = det.detect(np.full((360, 640, 3), 90, np.uint8)); self.assertEqual(len(fs), 1)                                # 640x360 -> 640x384 canvas

    def test_symmetric_12px_padding_geometry_input_and_mapping_back(self):
        g = H.yunet_geometry(640, 360, 640, 384, pad="symmetric")
        self.assertEqual((g["pad_x"], g["pad_y"], g["scale"]), (0, 12, 1.0)); self.assertEqual(H.yunet_geometry(640, 360, 640, 384)["pad_y"], 0)
        self.assertEqual((H.yunet_geometry(8, 4, 32, 32, pad="symmetric")["pad_x"], H.yunet_geometry(8, 4, 32, 32, pad="symmetric")["pad_y"]), (12, 14))
        im = np.zeros((360, 640, 3), np.uint8); im[..., 0] = 10; im[..., 1] = 20; im[..., 2] = 30; x = H.yunet_input_bgr(im, g)
        self.assertEqual(x.shape, (1, 3, 384, 640)); self.assertTrue((x[0, :, :12] == 0).all() and (x[0, :, 372:] == 0).all(), "12 zero rows top and bottom")
        self.assertEqual(list(x[0, :, 12, 0]), [30.0, 20.0, 10.0], "BGR raw values start at input row 12"); self.assertEqual(list(x[0, :, 371, 639]), [30.0, 20.0, 10.0])
        # stand-in fixed 640x384 graph emitting faces in INPUT coordinates (= source + 12 px vertically); the reference must map them back with (v - pad)/scale
        src = [face(100, 0, 60, 40, 0.95), face(300, 320, 60, 40, 0.90), face(500, 150, 80, 100, 0.85), face(20, -30, 70, 70, 0.80)]     # edges + a face starting above the picture
        shifted = [{**f, "y": f["y"] + 12, "landmarks": [[px, py + 12] for px, py in f["landmarks"]]} for f in src]
        p = yunet_model("ysym", shifted, in_w=640, in_h=384)
        det = H.YuNetOnnx(p, H.ModelApprovals(None), smoke_nonface=True, pad="symmetric")
        self.assertEqual(det.mode_tag(), "yunet-fixed640x384-padsym-bgr255")
        got = det.detect(np.full((360, 640, 3), 90, np.uint8)); self.assertEqual(len(got), 4)
        for t in src:                                   # the C++-equivalent mapping, written out independently: source = input - 12, box clipped to the image
            f = min(got, key=lambda c: abs(c["score"] - t["score"]))
            x0, y0, x1, y1 = max(0, t["x"]), max(0, t["y"]), min(640, t["x"] + t["w"]), min(360, t["y"] + t["h"])
            self.assertLess(max(abs(f["box"][0] - x0), abs(f["box"][1] - y0), abs(f["box"][2] - (x1 - x0)), abs(f["box"][3] - (y1 - y0))), 1.01)
            self.assertTrue(np.allclose(f["landmarks"], t["landmarks"], atol=0.05), "landmarks (may be in the padding) map back unclamped")
        self.assertLess(min(got, key=lambda c: abs(c["score"] - 0.80))["landmarks"][0][1], 0, "a padding landmark keeps its negative source coordinate")
        # the same tensors read as top-left are off by exactly 12 px
        tl = H.YuNetOnnx(p, H.ModelApprovals(None), smoke_nonface=True).detect(np.full((360, 640, 3), 90, np.uint8))
        m = min(tl, key=lambda c: abs(c["score"] - 0.85)); self.assertAlmostEqual(m["box"][1], 162, delta=1)

    def test_decode_edge_cases(self):
        g = H.yunet_geometry(640, 640, 640, 640)
        t = S.yunet_tensors([face(300, 100, 2, 2), face(100, 100, 60, 60, 0.3)], 640, 640)                                # tiny face, low score
        faces, rej, err = H.yunet_decode(t, g, score_thr=0.6); self.assertEqual((faces, err), ([], "")); self.assertTrue(any(r["reason"] == "box_too_small" for r in rej))
        t = S.yunet_tensors([face(100, 100, 60, 60)], 640, 640); t["bbox_16"][0, :, 2][t["cls_16"][0, :, 0] > 0] = np.inf
        faces, rej, err = H.yunet_decode(t, g); self.assertEqual(faces, []); self.assertTrue(any(r["reason"] == "non_finite_output" for r in rej))
        t = S.yunet_tensors([], 640, 640); t["kps_32"] = t["kps_32"][:, :10]
        _, _, err = H.yunet_decode(t, g); self.assertIn("tensor sizes", err)
        t = S.yunet_tensors([face(100, 100, 80, 100, 0.95), face(104, 102, 80, 100, 0.8), face(400, 100, 80, 100, 0.65)], 640, 640)
        faces, _, _ = H.yunet_decode(t, g); self.assertEqual(len(faces), 2); self.assertAlmostEqual(faces[0]["score"], 0.95, places=4)


class Alignment(unittest.TestCase):
    def test_template_math_and_independent_closed_form(self):
        import cv2
        rng = np.random.default_rng(5)
        for _ in range(20):                                                       # random similarity transform of the template -> landmarks; the alignment must undo it
            s, th = rng.uniform(0.5, 3), math.radians(rng.uniform(-40, 40)); R = np.array([[math.cos(th), -math.sin(th)], [math.sin(th), math.cos(th)]]) * s
            L = (R @ facelib.TPL.T).T + rng.uniform(50, 200, 2)
            M = facelib.umeyama(L); mapped = (M[:, :2] @ L.T).T + M[:, 2]
            self.assertTrue(np.allclose(mapped, facelib.TPL, atol=1e-6))
            # independent closed form used by libvisualmemory's C++ aligner (complex least squares)
            msx, msy = L.mean(0); mdx, mdy = facelib.TPL.mean(0); a = b = den = 0.0
            for (sx, sy), (dx, dy) in zip(L - [msx, msy], facelib.TPL - [mdx, mdy]):
                a += sx * dx + sy * dy; b += sx * dy - sy * dx; den += sx * sx + sy * sy
            a, b = a / den, b / den; tx, ty = mdx - (a * msx - b * msy), mdy - (b * msx + a * msy)
            self.assertTrue(np.allclose(M, [[a, -b, tx], [b, a, ty]], atol=1e-6))
            M2, _ = cv2.estimateAffinePartial2D(L.astype(np.float32), facelib.TPL.astype(np.float32), method=cv2.LMEDS)
            self.assertTrue(np.allclose(M, M2, atol=1e-3))                        # OpenCV's own similarity estimate agrees on exact data

    def test_checks_and_rejections(self):
        im = np.full((360, 640, 3), 100, np.uint8)
        f = face(250, 100, 100, 120); al, why = H.align_face(im, f["landmarks"]); self.assertEqual(why, ""); self.assertEqual(al.shape, (112, 112, 3))
        for bad, text in ((face(250, 100, 100, 120, order_ok=False)["landmarks"], "implausible"), (face(250, 100, 6, 8)["landmarks"], "too close"), (face(-40, 100, 100, 120)["landmarks"], "edge")):
            al, why = H.align_face(im, bad); self.assertIsNone(al); self.assertIn(text, why)
        nan = face(250, 100, 100, 120)["landmarks"]; nan[2][0] = float("nan"); self.assertEqual(H.align_face(im, nan)[1], "non-finite landmark")


class SFacePath(unittest.TestCase):
    def test_embedding_shapes_normalisation_and_failures(self):
        p = sface_model("s_ok"); e = H.SFaceOnnx(p, H.ModelApprovals(approvals_for(p)))
        self.assertEqual((e.in_name, e.dim), ("data", 128)); v = e.embed(np.full((112, 112, 3), 120, np.uint8)); self.assertEqual(v.shape, (128,))
        n, why = H.normalise_embedding(v, 128); self.assertEqual(why, ""); self.assertAlmostEqual(float(np.linalg.norm(n)), 1.0, places=5)
        self.assertEqual(H.normalise_embedding(np.zeros(128), 128)[1], "near-zero norm"); self.assertEqual(H.normalise_embedding(np.full(128, np.nan), 128)[1], "non-finite value")
        self.assertEqual(H.normalise_embedding(np.ones(64), 128)[1], "wrong dimension")
        # raw-pixel contract: the graph does (x - 127.5) / 128 itself, so a uniform 127.5 image gives the bias only (zero here)
        self.assertLess(float(np.abs(e.embed(np.full((112, 112, 3), 127, np.uint8)) - e.embed(np.full((112, 112, 3), 128, np.uint8))).max()), 3)

    def test_pipeline_rejection_reasons_and_no_face(self):
        sf = H.SFaceOnnx(sface_model("p_sf"), H.ModelApprovals(None), smoke_nonface=True)
        im, f0 = S.person_face_image(1, 100, 1)
        cases = {"accepted": face(f0["x"], f0["y"], 100, 100), "low_detection_score": face(f0["x"], f0["y"], 100, 100, 0.5), "face_too_small": face(300, 100, 30, 30),
                 "not_alignable": face(f0["x"], f0["y"], 100, 100, order_ok=False), "too_blurred": face(f0["x"], f0["y"], 100, 100)}
        for want, fc in cases.items():
            img = np.full_like(im, 110) if want == "too_blurred" else im                      # a flat picture has no sharpness
            det = H.YuNetOnnx(yunet_model("p_" + want, [fc]), H.ModelApprovals(None), smoke_nonface=True)
            out = H.FacePipeline(det, sf).analyze(img); self.assertEqual(len(out), 1, want)
            self.assertEqual(out[0]["reject_reason"] if not out[0]["accepted"] else "accepted", want, str(out[0]))
        det0 = H.YuNetOnnx(yunet_model("p_none", []), H.ModelApprovals(None), smoke_nonface=True); self.assertEqual(H.FacePipeline(det0, sf).analyze(im), [])        # no face -> no embedding
        for mode, why in (("nan", "non-finite"), ("zero", "near-zero")):
            sfb = H.SFaceOnnx(sface_model("p_" + mode, mode=mode), H.ModelApprovals(None), smoke_nonface=True)
            det = H.YuNetOnnx(yunet_model("p_acc_" + mode, [face(f0["x"], f0["y"], 100, 100)]), H.ModelApprovals(None), smoke_nonface=True)
            o = H.FacePipeline(det, sfb).analyze(im)[0]; self.assertFalse(o["accepted"]); self.assertEqual(o["reject_reason"], "embedding_failed"); self.assertIn(why, o["reject_detail"])

    def test_multi_face_and_same_vs_different(self):
        sf = H.SFaceOnnx(sface_model("m_sf"), H.ModelApprovals(None), smoke_nonface=True)
        a1, fa1 = S.person_face_image(1, 100, 1, cx=200); b1, fb1 = S.person_face_image(1, 100, 2, cx=200); c, fc = S.person_face_image(2, 100, 3, cx=200)
        def emb(img, fc):
            det = H.YuNetOnnx(yunet_model("mf_%d" % id(fc), [fc]), H.ModelApprovals(None), smoke_nonface=True); o = H.FacePipeline(det, sf).analyze(img); self.assertTrue(o[0]["accepted"]); return o[0]["embedding"]
        ea, eb, ec = emb(a1, fa1), emb(b1, fb1), emb(c, fc)
        self.assertGreater(float(ea @ eb), float(ea @ ec) + 0.05, "same synthetic pattern must score above a different one (stand-in model: machinery check only)")
        two, f2 = S.person_face_image(2, 100, 4, cx=470)                                         # two faces in one picture
        both = a1.copy(); both[f2["y"]:f2["y"] + 100, f2["x"]:f2["x"] + 100] = two[f2["y"]:f2["y"] + 100, f2["x"]:f2["x"] + 100]
        det = H.YuNetOnnx(yunet_model("mf_two", [fa1, f2]), H.ModelApprovals(None), smoke_nonface=True); o = H.FacePipeline(det, sf).analyze(both)
        self.assertEqual(sum(x["accepted"] for x in o), 2)


class EvalHarness(unittest.TestCase):
    def _manifest(self):
        items, fid = [], 0
        for subset, base in (("dev", 0), ("eval", 50)):
            for pid in range(base, base + 4):
                for k in range(3):
                    fid += 1; size = (30, 50, 80, 120)[(pid + k) % 4]
                    img, f = S.person_face_image(pid, size + 20 if size < 40 else size, fid)
                    items.append({"image": f"{subset}_{pid}_{k}.png", "frame_id": fid, "subset": subset, "ad": f"ad-{subset}-{k % 2}", "width": 640, "height": 360,
                                  "faces": [{"identity": f"P{pid:03d}", "bucket": "medium", "box": [f["x"], f["y"], f["w"], f["h"]], "landmarks": f["landmarks"], "face_px": float(size)}], "_img": img, "_f": f})
            items.append({"image": f"{subset}_none.png", "frame_id": 9000 + base, "subset": subset, "ad": f"ad-{subset}-0", "width": 640, "height": 360, "faces": [], "_img": np.full((360, 640, 3), 110, np.uint8), "_f": None})
        return {"dataset_id": "SYNTHETIC-SELFTEST", "synthetic": True, "items": items}

    def test_machinery_with_oracle_detector(self):
        m = self._manifest(); sf = H.SFaceOnnx(sface_model("e_sf"), H.ModelApprovals(None), smoke_nonface=True)

        class Oracle:                                                      # detector stand-in: finds the marked square when it is >= 30 px; misses nothing else
            mode_tag = staticmethod(lambda: "oracle"); identity = {}; last_rejected = []
            cur = None
            def detect(self, img, min_score=None): return [] if self.cur is None else [{"box": [self.cur["x"], self.cur["y"], self.cur["w"], self.cur["h"]], "score": 0.95, "landmarks": self.cur["landmarks"]}]
        o = Oracle(); pipe = H.FacePipeline(o, sf, {"min_face_px": 20})
        def load(it): o.cur = it["_f"]; return it["_img"]
        res = EV.evaluate_manifest(m, pipe, load, 0.01, report_threshold=False, synthetic_watermark="SYNTHETIC SELFTEST: machinery only")
        self.assertIn("WATERMARK", res); self.assertEqual(res["no_face_frames"], 2); self.assertEqual(res["false_detections_on_no_face_frames"], 0)
        self.assertIn("CAVEAT", res); self.assertEqual(res["faces_ground_truth"], 24)
        self.assertNotIn("candidate_threshold_from_dev_at_target_fmr", res["retrieval"], "no threshold may be produced from a synthetic manifest")
        self.assertEqual(sum(v["gt"] for v in res["detection_by_face_size"].values()), 24)
        self.assertGreater(res["raw_score_summary"]["eval"]["same_person_cosine_median"], res["raw_score_summary"]["eval"]["different_person_cosine_median"])
        self.assertFalse(manifest_check.eligible(m), "a synthetic manifest is never eligible")

    def test_driver_refuses_ineligible_manifests_before_loading_anything(self):
        d = os.path.join(TMP, "refuse"); os.makedirs(d, exist_ok=True)
        cases = {"no_approval": {"dataset_id": "x", "synthetic": False, "items": []},
                 "synthetic": {"dataset_id": "x", "synthetic": True, "approval": {k: "x" for k in manifest_check.APPROVAL_FIELDS}, "items": []},
                 "mixed_identities": {"dataset_id": "x", "synthetic": False, "approval": {k: "x" for k in manifest_check.APPROVAL_FIELDS},
                                      "items": [{"image": "a.png", "subset": "dev", "faces": [{"identity": "P1", "bucket": "small", "box": [0, 0, 5, 5], "landmarks": [[0, 0]] * 5}]},
                                                {"image": "b.png", "subset": "eval", "faces": [{"identity": "P1", "bucket": "small", "box": [0, 0, 5, 5], "landmarks": [[0, 0]] * 5}]}]}}
        for name, m in cases.items():
            p = os.path.join(d, name + ".json"); json.dump(m, open(p, "w"))
            r = subprocess.run([sys.executable, os.path.join(FACE, "eval_face_matching.py"), "--manifest", p, "--images", d, "--yunet", "/none.onnx", "--sface", "/none.onnx", "--approvals", "/none.json"], capture_output=True, text=True)
            self.assertEqual(r.returncode, 2, name + r.stdout + r.stderr); self.assertIn("no model was loaded and no image was read", r.stdout)
        self.assertIn("DISJOINT", subprocess.run([sys.executable, os.path.join(FACE, "eval_face_matching.py"), "--manifest", os.path.join(d, "mixed_identities.json"), "--images", d, "--yunet", "x", "--sface", "x", "--approvals", "x"], capture_output=True, text=True).stdout)

    def test_scale_fixtures(self):
        img, f = S.person_face_image(1, 100, 1, W=1280, H=720, cx=640, cy=360)
        m = {"dataset_id": "SYN", "synthetic": True, "approval": {k: "x" for k in manifest_check.APPROVAL_FIELDS}, "items": [{"image": "src.png", "frame_id": 1, "subset": "dev", "ad": "a", "faces": [{"identity": "P1", "bucket": "large", "box": [f["x"], f["y"], 100, 100], "landmarks": f["landmarks"]}]}]}
        saved = {}
        out, n = MS.build(m, lambda it: img, lambda name, rgb: saved.__setitem__(name, rgb), (30, 50, 80, 120))
        self.assertEqual(n, 4); self.assertTrue(all(v.shape == (360, 640, 3) for v in saved.values()))
        for it in out["items"]:
            g = it["faces"][0]; self.assertAlmostEqual(min(g["box"][2], g["box"][3]), it["target_face_px"], delta=1.0)
            self.assertEqual(it["derived_from"], "src.png"); self.assertEqual(out["approval"], m["approval"])
            lm = np.array(g["landmarks"]); self.assertAlmostEqual(float(lm[1, 0] - lm[0, 0]), 0.4 * g["box"][2], delta=1.0)        # geometry preserved by the scaling
        bad = os.path.join(TMP, "bad_manifest.json"); json.dump({"dataset_id": "x", "approval": {}, "items": []}, open(bad, "w"))
        r = subprocess.run([sys.executable, os.path.join(FACE, "make_scale_fixtures.py"), "--manifest", bad, "--images", TMP, "--out", os.path.join(TMP, "o")], capture_output=True, text=True)
        self.assertEqual(r.returncode, 2); self.assertIn("incomplete approval", r.stdout)


if __name__ == "__main__":
    unittest.main()
