"""compare_realface_dump.py on fabricated tensors only (no face, no model, no image)."""
import io, json, os, stat, sys, tempfile, unittest, contextlib
import numpy as np
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "validation"))
import compare_realface_dump as R

SHAPES = {8: (3840, 80), 16: (960, 40), 32: (240, 20)}   # anchors, cols
WIDTH = {"cls": 1, "obj": 1, "bbox": 4, "kps": 10}


def make_ref(n=2, many=True):
    """Background anchors plus planted 'faces' (decodable boxes, varied scores) built directly as ONNX-like outputs."""
    ref = {}
    for s, (a, _) in SHAPES.items():
        for k, w in WIDTH.items():
            ref[f"{k}_{s}"] = np.zeros((n, a, w), np.float32)
        ref[f"cls_{s}"][:] = 0.05; ref[f"obj_{s}"][:] = 0.001
        ref[f"bbox_{s}"][:, :, 2:] = np.log(3.0)
    for i in range(n):
        ref["cls_16"][i, 10 * 40 + 20, 0] = 0.9; ref["obj_16"][i, 10 * 40 + 20, 0] = 0.9
        ref["cls_8"][i, 30 * 80 + 60, 0] = 0.8; ref["obj_8"][i, 30 * 80 + 60, 0] = 0.8
        if many:
            for j, sc in enumerate((0.95, 0.7, 0.55, 0.4)):
                ref["cls_32"][i, 3 * 20 + 3 * j, 0] = sc; ref["obj_32"][i, 3 * 20 + 3 * j, 0] = sc
    return ref


def make_fc1():
    r = np.random.default_rng(1); b = r.normal(size=(2, 128)) * 3
    return np.stack([b[0] + r.normal(size=128) * .2, b[0] + r.normal(size=128) * .2, b[1] + r.normal(size=128) * .2, b[1] + r.normal(size=128) * .2]).astype(np.float32)


LABELS = ["P001", "P001", "P002", "P002"]


def dump_of(ref, fc1):
    d = {k: v.copy() for k, v in ref.items()}; d["fc1"] = fc1.copy(); return d


class T(unittest.TestCase):
    def test_faithful_dump_passes(self):
        ref, fc1 = make_ref(), make_fc1()
        o = R.compare(ref, fc1, dump_of(ref, fc1), 2, LABELS)
        self.assertEqual(o["verdict"], "PASS", o["failed"] + o["not_exercised"])
        self.assertEqual(o["failed"], []); self.assertEqual(o["not_exercised"], [])
        self.assertIn("Stage A obj_8/16/32 raw-cosine FAIL preserved", o["header"])

    def test_floor_clamp_on_confident_anchors_fails(self):
        ref, fc1 = make_ref(), make_fc1(); d = dump_of(ref, fc1)
        d["obj_16"] = np.full_like(ref["obj_16"], 0.0018310546875)
        o = R.compare(ref, fc1, d, 2, LABELS)
        m = o["metrics"]["yunet.objectness_floor_effect"]
        self.assertEqual(m["status"], "FAIL"); self.assertGreater(m["onnx_confident_pushed_to_floor"], 0)
        self.assertEqual(o["verdict"], "FAIL")
        self.assertEqual(m["per_stride"]["obj_16"]["device_at_floor_share"], 1.0)

    def test_floor_not_exercised_without_confident_anchors(self):
        ref, fc1 = make_ref(), make_fc1()
        for s in SHAPES:
            ref[f"obj_{s}"][:] = 0.001
        o = R.compare(ref, fc1, dump_of(ref, fc1), 2, LABELS)
        self.assertEqual(o["metrics"]["yunet.objectness_floor_effect"]["status"], "NOT_EXERCISED")
        self.assertEqual(o["metrics"]["yunet.post_nms_face_counts"]["status"], "NOT_EXERCISED")
        self.assertEqual(o["verdict"], "INCOMPLETE")          # not exercised is never a pass

    def test_nan_fails(self):
        ref, fc1 = make_ref(), make_fc1(); d = dump_of(ref, fc1); d["bbox_8"][0, 5, 0] = np.nan
        o = R.compare(ref, fc1, d, 2, LABELS)
        self.assertEqual(o["metrics"]["yunet.shapes_finite"]["status"], "FAIL"); self.assertEqual(o["verdict"], "FAIL")
        d = dump_of(ref, fc1); d["fc1"][1, 3] = np.nan
        o = R.compare(ref, fc1, d, 2, LABELS)
        self.assertEqual(o["metrics"]["sface.embedding_shape_finite"]["status"], "FAIL")

    def test_wrong_shape_and_names_refused(self):
        ref, fc1 = make_ref(), make_fc1(); d = dump_of(ref, fc1); d["cls_8"] = d["cls_8"][:, :100]
        with self.assertRaises(SystemExit): R.compare(ref, fc1, d, 2, LABELS)
        d = dump_of(ref, fc1); del d["kps_32"]
        with self.assertRaises(SystemExit): R.compare(ref, fc1, d, 2, LABELS)
        d = dump_of(ref, fc1); d["extra"] = np.zeros(1)
        with self.assertRaises(SystemExit): R.compare(ref, fc1, d, 2, LABELS)
        d = dump_of(ref, fc1); d["fc1"] = d["fc1"][:3]
        with self.assertRaises(SystemExit): R.compare(ref, fc1, d, 2, LABELS)

    def test_no_candidates_not_exercised(self):
        ref, fc1 = make_ref(), make_fc1()
        for s in SHAPES:
            ref[f"cls_{s}"][:] = 0.05; ref[f"obj_{s}"][:] = 0.05
        o = R.compare(ref, fc1, dump_of(ref, fc1), 2, LABELS)
        for k in ("yunet.candidate_ranking", "yunet.post_nms_face_counts", "yunet.bbox_iou", "yunet.landmark_error_px", "yunet.detection_score_delta"):
            self.assertEqual(o["metrics"][k]["status"], "NOT_EXERCISED", k)
        self.assertIn("yunet.candidate_ranking", o["not_exercised"])

    def test_device_misses_face_fails_post_nms(self):
        ref, fc1 = make_ref(), make_fc1(); d = dump_of(ref, fc1); d["cls_8"][:, 30 * 80 + 60, 0] = 0.05
        o = R.compare(ref, fc1, d, 2, LABELS)
        self.assertEqual(o["metrics"]["yunet.post_nms_face_counts"]["status"], "FAIL")

    def test_sface_wrong_embeddings_fail(self):
        ref, fc1 = make_ref(), make_fc1(); d = dump_of(ref, fc1); d["fc1"] = np.random.default_rng(9).normal(size=fc1.shape).astype(np.float32)
        o = R.compare(ref, fc1, d, 2, LABELS)
        self.assertEqual(o["metrics"]["sface.embedding_cosine"]["status"], "FAIL")

    def test_sface_not_exercised_cases(self):
        ref, fc1 = make_ref(), make_fc1()
        o = R.compare(ref, fc1, dump_of(ref, fc1), 2, ["P001"] * 4)          # one identity
        self.assertEqual(o["metrics"]["sface.nearest_neighbour"]["status"], "NOT_EXERCISED")
        self.assertEqual(o["metrics"]["sface.same_vs_different_separation"]["status"], "NOT_EXERCISED")
        self.assertIn("must NOT be used to set a recognition threshold", o["metrics"]["sface.same_vs_different_separation"]["note"])
        o = R.compare(ref, fc1[:2], {**dump_of(ref, fc1[:2])}, 2, ["P001", "P002"])   # two embeddings only
        self.assertEqual(o["metrics"]["sface.nearest_neighbour"]["status"], "NOT_EXERCISED")

    def test_cls_obj_raw_cosine_reported_not_required(self):
        ref, fc1 = make_ref(), make_fc1()
        m = R.compare(ref, fc1, dump_of(ref, fc1), 2, LABELS)["metrics"]["yunet.raw_cosine_cls_obj_reported"]
        self.assertFalse(m["required"]); self.assertEqual(len(m["per_tensor"]), 6)

    def test_labels_from_and_private_output_and_quiet_stdout(self):
        idx = {"sface": [{"frame": "a.png", "face": 0}, {"frame": "b.png", "face": 1}]}
        det = {"frames": [{"image": "a.png", "detected": [{"face": 0, "gt": {"identity": "P001", "iou": .9}}]}, {"image": "b.png", "detected": [{"face": 1, "gt": None}]}]}
        self.assertEqual(R.labels_from(idx, det), ["P001", None]); self.assertEqual(R.labels_from(idx, None), [None, None])
        with tempfile.TemporaryDirectory() as td:
            p = os.path.join(td, "o.json"); os.chmod(td, 0o700)
            R.write_private(p, "{}"); self.assertEqual(stat.S_IMODE(os.stat(p).st_mode), 0o600)
            os.chmod(p, 0o644); R.write_private(p, "{}"); self.assertEqual(stat.S_IMODE(os.stat(p).st_mode), 0o600)

    def test_main_end_to_end_stdout_has_no_tensor_values(self):
        ref, fc1 = make_ref(), make_fc1()
        with tempfile.TemporaryDirectory() as td:
            ind = os.path.join(td, "in"); os.makedirs(ind)
            np.savez(os.path.join(ind, "yunet_in.npz"), x=np.zeros((2, 3, 384, 640), np.float32)); np.savez(os.path.join(ind, "sface_in.npz"), x=np.zeros((4, 3, 112, 112), np.float32))
            json.dump({"sface": [{"frame": f"f{i}.png", "face": 0} for i in range(4)]}, open(os.path.join(ind, "input_index.json"), "w"))
            np.savez(os.path.join(td, "dump.npz"), **dump_of(ref, fc1))
            outp = os.path.join(td, "r.json")
            orig = R.C.run_onnx
            R.C.run_onnx = lambda path, x, input_name=None: ref if "yunet" in path else {"fc1": fc1}
            try:
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    rc = R.main(["--yunet-onnx", "yunet.onnx", "--sface-onnx", "sface.onnx", "--inputs-dir", ind, "--dump", os.path.join(td, "dump.npz"), "--json", outp])
            finally:
                R.C.run_onnx = orig
            self.assertEqual(stat.S_IMODE(os.stat(outp).st_mode), 0o600)
            self.assertEqual(rc, 1)    # all-None labels: separation / NN NOT_EXERCISED -> INCOMPLETE, never PASS
            out = buf.getvalue(); self.assertLess(len(out), 600); self.assertNotIn("0.9", out.replace("0600", ""))
            self.assertEqual(json.load(open(outp))["verdict"], "INCOMPLETE")

    def test_review_false_positive_on_no_face_frame_fails(self):
        ref, fc1 = make_ref(), make_fc1()
        for s in SHAPES: ref[f"cls_{s}"][:] = 0.05; ref[f"obj_{s}"][:] = 0.05      # ONNX: no face anywhere
        d = dump_of(ref, fc1); d["cls_16"][:, 10 * 40 + 20, 0] = 0.9; d["obj_16"][:, 10 * 40 + 20, 0] = 0.9
        m = R.compare(ref, fc1, d, 2, LABELS)["metrics"]["yunet.post_nms_face_counts"]
        self.assertEqual(m["status"], "FAIL"); self.assertGreater(m["extra"], 0)

    def test_review_nan_never_leaves_probability_metrics_passing(self):
        ref, fc1 = make_ref(), make_fc1(); d = dump_of(ref, fc1); d["cls_8"][0, 5, 0] = np.nan
        o = R.compare(ref, fc1, d, 2, LABELS)
        for k in ("relative_error_probabilities", "background_abs_error", "threshold_crossings", "candidate_ranking", "shapes_finite"):
            self.assertEqual(o["metrics"]["yunet." + k]["status"], "FAIL", k)
        self.assertEqual(o["verdict"], "FAIL")

    def test_review_zero_embeddings_not_exercised_not_crash(self):
        ref, fc1 = make_ref(), make_fc1()[:0]
        o = R.compare(ref, fc1, dump_of(ref, fc1), 2, [])
        self.assertEqual(o["metrics"]["sface.nearest_neighbour"]["status"], "NOT_EXERCISED"); self.assertEqual(o["verdict"], "INCOMPLETE")

    def test_review_identity_ranking_reports_ranks_not_values(self):
        ref, fc1 = make_ref(), make_fc1()
        m = R.compare(ref, fc1, dump_of(ref, fc1), 2, LABELS)["metrics"]["sface.identity_ranking"]
        self.assertEqual(m["status"], "PASS"); self.assertFalse(m["required"]); self.assertEqual(m["top1_onnx"], 4); self.assertEqual(m["top1_rknn"], 4)
        d = dump_of(ref, fc1); d["fc1"] = fc1[[0, 2, 1, 3]]                         # device embeddings of the two people interleaved: clusters broken
        m = R.compare(ref, fc1, d, 2, LABELS)["metrics"]["sface.identity_ranking"]
        self.assertEqual(m["status"], "FAIL"); self.assertLess(m["top1_rknn"], 4)
        self.assertNotIn("sim", json.dumps(m))
        self.assertEqual(R.compare(ref, fc1, dump_of(ref, fc1), 2, ["P001"] * 4)["metrics"]["sface.identity_ranking"]["status"], "NOT_EXERCISED")


if __name__ == "__main__":
    unittest.main()
