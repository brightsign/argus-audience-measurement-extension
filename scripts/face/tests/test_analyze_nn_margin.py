"""analyze_nn_margin.py on fabricated embeddings (no face, no model)."""
import os, stat, sys, tempfile, unittest
import numpy as np
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "validation"))
import analyze_nn_margin as N


def unit(v):
    v = np.asarray(v, np.float64)
    return v / np.linalg.norm(v, axis=1, keepdims=True)


def base():
    r = np.random.default_rng(3); c = r.normal(size=(3, 64)) * 3
    return np.stack([c[i // 3] + r.normal(size=64) * 0.3 for i in range(9)]).astype(np.float32)


class T(unittest.TestCase):
    def test_identical_passes_strict(self):
        e = base(); o = N.analyse(e, e)
        self.assertEqual(o["strict"]["status"], "PASS"); self.assertEqual(o["strict"]["disagreements"], 0); self.assertEqual(o["margin_aware"]["meaningful_changes"], 0)

    def test_near_tie_swap_is_classified_but_strict_stays_fail(self):
        # sample 0 has two neighbours (1 and 2) at almost the same cosine; the device flips their order by a tiny amount
        e = np.zeros((6, 8)); e[0] = [1, 0, 0, 0, 0, 0, 0, 0]
        e[1] = [1, 0.200, 0, 0, 0, 0, 0, 0]; e[2] = [1, 0, 0.205, 0, 0, 0, 0, 0]
        e[3] = [0, 0, 0, 1, 0, 0, 0, 0]; e[4] = [0, 0, 0, 0, 1, 0, 0, 0]; e[5] = [0, 0, 0, 0, 0, 1, 0, 0]
        ref = e.copy(); got = e.copy(); got[1] = [1, 0.206, 0, 0, 0, 0, 0, 0]; got[2] = [1, 0, 0.200, 0, 0, 0, 0, 0]
        o = N.analyse(ref, got, tie_tol=0.02)
        self.assertEqual(o["strict"]["status"], "FAIL")                               # the original criterion is untouched
        self.assertEqual(o["strict"]["disagreements"], 1)
        self.assertEqual(o["margin_aware"]["near_ties"], 1); self.assertEqual(o["margin_aware"]["meaningful_changes"], 0)
        self.assertEqual(o["disagreements"][0]["class"], "near_tie")

    def test_real_ranking_change_is_meaningful(self):
        e = base(); got = e.copy(); got[[0, 6]] = got[[6, 0]]                          # sample 0 now looks like another identity
        o = N.analyse(e, got, tie_tol=0.02)
        self.assertEqual(o["strict"]["status"], "FAIL"); self.assertGreaterEqual(o["margin_aware"]["meaningful_changes"], 1)
        self.assertTrue(any(r["class"] == "meaningful_change" for r in o["disagreements"]))

    def test_not_exercised_and_shape_refusal(self):
        self.assertEqual(N.analyse(base()[:2], base()[:2])["status"], "NOT_EXERCISED")
        with self.assertRaises(SystemExit):
            N.analyse(base(), base()[:5])

    def test_private_output_and_no_threshold(self):
        with tempfile.TemporaryDirectory() as td:
            p = os.path.join(td, "o.json"); N.write_private(p, "{}"); self.assertEqual(stat.S_IMODE(os.stat(p).st_mode), 0o600)
        self.assertIn("no recognition threshold", N.analyse(base(), base())["no_threshold_note"])


if __name__ == "__main__":
    unittest.main()
