import os, sys, unittest
import numpy as np
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "validation"))
import analyze_obj_floor as A


def make(n=2, seed=0):
    r = np.random.default_rng(seed)
    ref = {}
    for st, a in ((8, 3840), (16, 960), (32, 240)):
        ref[f"cls_{st}"] = r.uniform(0.2, 0.95, (n, a, 1)).astype(np.float32)
        o = 10 ** r.uniform(-7, -1, (n, a, 1)); o[:, :5] = r.uniform(0.5, 0.95, (n, 5, 1))
        ref[f"obj_{st}"] = o.astype(np.float32)
    return ref


def clamp(ref, floor=0.00183):
    dev = {k: v.copy() for k, v in ref.items()}
    for k in dev:
        if k.startswith("obj_"):
            dev[k] = np.maximum(dev[k], floor)
    return dev


class T(unittest.TestCase):
    def test_pure_clamp_candidates_exercised_passes_required_checks(self):
        ref = make(); r = A.prob_acceptance(ref, clamp(ref))
        self.assertEqual(r["checks"]["finite"]["status"], "PASS")
        self.assertEqual(r["checks"]["background_anchor_agreement"]["status"], "PASS")
        self.assertEqual(r["checks"]["candidate_ranking"]["status"], "PASS")
        self.assertEqual(r["checks"]["post_nms_faces"]["status"], "NOT_EXERCISED")   # no geometry supplied
        self.assertEqual(r["verdict"], "INCOMPLETE"); self.assertFalse(r["ok"])

    def test_large_relative_error_fails(self):
        ref = make(); dev = clamp(ref); dev["obj_8"][:, :5] *= 0.8
        r = A.prob_acceptance(ref, dev); self.assertEqual(r["checks"]["relative_error_meaningful_probabilities"]["status"], "FAIL"); self.assertEqual(r["verdict"], "FAIL")

    def test_high_floor_fails(self):
        ref = make(); r = A.prob_acceptance(ref, clamp(ref, 0.01)); self.assertEqual(r["checks"]["background_anchor_agreement"]["status"], "FAIL")

    def test_threshold_crossing_fails(self):
        ref = make(); dev = clamp(ref); ref["obj_8"][0, 7] = 0.5; ref["cls_8"][0, 7] = 0.5; dev["obj_8"][0, 7] = 0.05; dev["cls_8"][0, 7] = 0.5
        r = A.prob_acceptance(ref, dev); self.assertEqual(r["checks"]["threshold_crossings"]["status"], "FAIL")

    def test_nan_fails(self):
        ref = make(); dev = clamp(ref); dev["obj_16"][0, 0, 0] = np.nan; self.assertEqual(A.prob_acceptance(ref, dev)["checks"]["finite"]["status"], "FAIL")

    def test_device_below_onnx_fails(self):
        ref = make(); dev = clamp(ref); dev["obj_32"][:, 100:120] = 0.0; ref["obj_32"][:, 100:120] = 0.004
        self.assertEqual(A.prob_acceptance(ref, dev)["checks"]["background_anchor_agreement"]["status"], "FAIL")

    # ---- NOT_EXERCISED behaviour (owner decision 2026-11-28): an empty candidate set must never read as PASS
    def _background_only(self, n=2):
        r = np.random.default_rng(3); ref = {}
        for st, a in ((8, 3840), (16, 960), (32, 240)):
            ref[f"cls_{st}"] = r.uniform(0.2, 0.4, (n, a, 1)).astype(np.float32)
            ref[f"obj_{st}"] = (10 ** r.uniform(-7, -3, (n, a, 1))).astype(np.float32)
        return ref

    def test_empty_candidate_set_is_not_exercised_never_pass(self):
        ref = self._background_only(); r = A.prob_acceptance(ref, clamp(ref))
        for k in ("threshold_crossings", "candidate_ranking", "post_nms_faces"):
            self.assertEqual(r["checks"][k]["status"], "NOT_EXERCISED", k)
        self.assertEqual(r["verdict"], "INCOMPLETE"); self.assertFalse(r["ok"])
        self.assertEqual(r["checks"]["background_anchor_agreement"]["status"], "PASS")   # exercised and passed, but not sufficient

    def test_failure_in_exercised_check_beats_not_exercised(self):
        ref = self._background_only(); r = A.prob_acceptance(ref, clamp(ref, 0.02)); self.assertEqual(r["verdict"], "FAIL")

    def test_rank_agreement_constant_vector_is_none_not_pass(self):
        r = A.rank_agreement(np.full(100, 0.00183), np.linspace(0, 1, 100))
        self.assertEqual(r["status"], "NOT_EXERCISED"); self.assertIsNone(r["spearman"])
        r = A.rank_agreement(np.linspace(0, 1, 100), np.full(100, 0.5)); self.assertIsNone(r["spearman"])

    def test_rank_agreement_ties_use_average_ranks(self):
        a = np.array([1., 1., 1., 2., 3., 4.]); b = np.array([5., 5., 5., 6., 7., 8.])      # identical tie structure -> perfect agreement
        r = A.rank_agreement(a, b); self.assertEqual(r["status"], "MEASURED"); self.assertAlmostEqual(r["spearman"], 1.0, places=9)
        self.assertAlmostEqual(r["tie_fraction_onnx"], 0.5)

    def test_rank_agreement_too_few(self):
        self.assertEqual(A.rank_agreement(np.array([1., 2., 3.]), np.array([1., 2., 3.]))["status"], "NOT_EXERCISED")

    def test_ties_at_floor_do_not_hide_candidate_disagreement(self):
        ref = make(); dev = clamp(ref)
        for st in (8, 16, 32):
            dev[f"obj_{st}"][:, :5] = 1.45 - ref[f"obj_{st}"][:, :5]          # invert the order of every meaningful candidate (values stay in 0.5-0.95)
        r = A.prob_acceptance(ref, dev); self.assertEqual(r["checks"]["candidate_ranking"]["status"], "FAIL")

    def test_threshold_crossing_exercised_when_anchor_in_band(self):
        ref = self._background_only(); dev = clamp(ref)
        ref["obj_8"][0, 7] = 0.2; ref["cls_8"][0, 7] = 0.2; dev["obj_8"][0, 7] = 0.2; dev["cls_8"][0, 7] = 0.2       # score 0.2: within 0.10 of 0.25
        r = A.prob_acceptance(ref, dev); self.assertEqual(r["checks"]["threshold_crossings"]["status"], "PASS")

    def test_post_nms_exercised_only_with_a_decoded_face(self):
        import yunet_sface_host as H
        g = H.yunet_geometry(640, 360, 640, 384, pad="symmetric")
        def full(n=1):
            o = {}
            for st in (8, 16, 32):
                a = (384 // st) * (640 // st)
                o[f"cls_{st}"] = np.full((n, a, 1), 0.1, np.float32); o[f"obj_{st}"] = np.full((n, a, 1), 1e-5, np.float32)
                o[f"bbox_{st}"] = np.zeros((n, a, 4), np.float32); o[f"kps_{st}"] = np.zeros((n, a, 10), np.float32)
            return o
        ref = full(); r = A.prob_acceptance(ref, clamp(ref), geometry=g)
        self.assertEqual(r["checks"]["post_nms_faces"]["status"], "NOT_EXERCISED")          # no face decodes: never PASS
        ref["cls_8"][0, 1000, 0] = 0.9; ref["obj_8"][0, 1000, 0] = 0.9; dev = clamp(ref)
        r = A.prob_acceptance(ref, dev, geometry=g); self.assertEqual(r["checks"]["post_nms_faces"]["status"], "PASS")
        dev["obj_8"][0, 1000, 0] = 0.001; r = A.prob_acceptance(ref, dev, geometry=g)
        self.assertEqual(r["checks"]["post_nms_faces"]["status"], "FAIL")


if __name__ == "__main__":
    unittest.main()
