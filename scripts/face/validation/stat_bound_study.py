#!/usr/bin/env python3
"""Does the "N impostor pairs bound the FMR at 3/N" statement hold? A coverage study of the confidence intervals, on SYNTHETIC embeddings (method study, not a face result).

  stat_bound_study.py [--json OUT] [--quick]

Model (only to create correlated comparisons the way real ones are correlated): each "person" has a latent centre c_i ~ N(0, I_d) and every frame of that person is c_i + N(0, sigma^2 I_d),
so some pairs of people are close together (lookalikes) and all frame pairs of two people share their two centres. The TRUE false-match rate at a threshold t is the probability that a random frame
of a random person scores >= t against a random frame of a different random person (estimated from 4,000 people, so its own error is negligible). We then repeat the experiment a few hundred times with
a SMALL evaluation set (n people x 5 frames, pairs between different frames, exactly the minimum dataset of docs/FACE_TEST_MEDIA_REQUIREMENTS.md) and ask how often each interval contains the truth,
and how often a "zero false matches, therefore FMR < bound" statement is wrong.

The numbers are about statistics: the synthetic score distribution says nothing about SFace, RetinaFace or any real face.
"""
import argparse, json, math, os, sys, time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import stat_bounds as sb

ap = argparse.ArgumentParser(); ap.add_argument("--json"); ap.add_argument("--quick", action="store_true"); a = ap.parse_args()
D, SIGMA, FRAMES = 16, 1.1, 5
MODEL = {"clusters": 0, "rho": 0.0}          # clusters > 0: people belong to groups (a stand-in for look-alike / demographic structure) and share part of their centre


def faces(rng, n):
    centres = rng.normal(0, 1, (n, D))
    if MODEL["clusters"]:
        group = rng.integers(0, MODEL["clusters"], n); gc = np.random.default_rng(99).normal(0, 1, (MODEL["clusters"], D))      # the group centres are a property of the POPULATION
        centres = math.sqrt(MODEL["rho"]) * gc[group] + math.sqrt(1 - MODEL["rho"]) * centres
    v = np.repeat(centres, FRAMES, axis=0) + rng.normal(0, SIGMA, (n * FRAMES, D))
    ident = np.repeat(np.arange(n), FRAMES); frame = np.arange(n * FRAMES)
    v /= np.linalg.norm(v, axis=1, keepdims=True)
    return v, ident, frame


def pairs(v, ident):
    S = v @ v.T; iu = np.triu_indices(len(ident), 1); keep = np.ones(len(iu[0]), bool)      # every face is its own frame here: pairs between different frames
    ai, bi = ident[iu[0]], ident[iu[1]]
    return S[iu], ai == bi, ai, bi


def population(model, targets=(0.02, 0.002)):
    """True population FMR at thresholds chosen for the target rates (estimated from 4,000 people and 3 million random impostor frame pairs)."""
    MODEL.update(model); rng = np.random.default_rng(2024)
    v, ident, _ = faces(rng, 4000); idx = rng.integers(0, len(ident), (3_000_000, 2)); m = ident[idx[:, 0]] != ident[idx[:, 1]]
    sc = np.einsum("ij,ij->i", v[idx[m, 0]], v[idx[m, 1]]); out = {}
    for t_ in targets:
        t = float(np.quantile(sc, 1 - t_)); out[t_] = (t, float((sc >= t).mean()))
    return out


results = {"model": f"latent person centres, d={D}, sigma={SIGMA}, {FRAMES} frames per person; SYNTHETIC", "cases": []}
configs = [(10, 1000 if not a.quick else 80), (25, 400 if not a.quick else 40), (60, 150 if not a.quick else 25)]
B = 200 if not a.quick else 80


def run_scenario(name, model):
    POP = population(model); print(name, "population threshold / true FMR:", POP, flush=True)
    for target, (thr, true_fmr) in POP.items():
        for n, reps in configs:
            t0 = time.time(); r2 = np.random.default_rng(n * 1000 + int(target * 1e4))
            cover = {"naive_wilson_face_pairs": 0, "identity_bootstrap": 0}; zero = 0; wrong = {"naive_3_over_N": 0, "identity_pairs_bound": 0, "disjoint_pairs_bound": 0}; widths = {"naive": [], "boot": []}; deffs = []
            for _ in range(reps):
                v, ident, _ = faces(r2, n); s, g, ai, bi = pairs(v, ident)
                res = sb.identity_bootstrap(s, g, ai, bi, thr, B=B, seed=int(r2.integers(1 << 30)))
                lo_n, hi_n = res["fmr_ci95_naive_wilson (ignores correlation)"]; lo_b, hi_b = res["fmr_ci95_identity_bootstrap"]
                cover["naive_wilson_face_pairs"] += int(lo_n <= true_fmr <= hi_n); cover["identity_bootstrap"] += int(lo_b <= true_fmr <= hi_b)
                widths["naive"].append(hi_n - lo_n); widths["boot"].append(hi_b - lo_b)
                if not math.isnan(res["design_effect_fmr"]): deffs.append(res["design_effect_fmr"])
                if res["false_matches"] == 0:
                    zero += 1; z = res["zero_failure_upper_bounds"]
                    wrong["naive_3_over_N"] += int(true_fmr > z["naive_face_pairs (anti-conservative, do not quote)"]); wrong["identity_pairs_bound"] += int(true_fmr > z["identity_pairs (optimistic)"])
                    wrong["disjoint_pairs_bound"] += int(true_fmr > z["disjoint_identity_pairs (conservative)"])
            row = {"scenario": name, "true_fmr": round(true_fmr, 5), "eval_identities": n, "replications": reps, "face_pairs_per_experiment": int(len(s) - g.sum()),
                   "coverage_of_95pct_interval": {k: round(v_ / reps, 3) for k, v_ in cover.items()}, "median_interval_width": {k: round(float(np.median(w)), 4) for k, w in widths.items()},
                   "median_design_effect": round(float(np.median(deffs)), 1) if deffs else None, "experiments_with_zero_false_matches": zero,
                   "wrong_claim_rate_given_zero_false_matches": {k: round(v_ / zero, 3) if zero else None for k, v_ in wrong.items()}, "seconds": round(time.time() - t0, 1)}
            results["cases"].append(row); print(json.dumps(row), flush=True)


run_scenario("homogeneous people (independent centres)", {"clusters": 0, "rho": 0.0})
run_scenario("grouped people (6 groups share half of their centre: look-alike / demographic structure)", {"clusters": 6, "rho": 0.5})
results["reach_table"] = {f"target_fmr_{t}": {"identities_needed_identity_pairs_basis": sb.identities_needed(t), "identities_needed_disjoint_pairs_basis": sb.identities_needed(t, basis="disjoint")} for t in (0.05, 0.01, 0.001, 1e-4)}
results["old_claim_for_10_identities_5_frames"] = sb.zero_failure_bounds(10, 1100)
results["identification_false_match_probability"] = {f"gallery_{g}": {f"pair_fmr_{f}": round(sb.identification_false_match(f, g), 4) for f in (1e-3, 1e-4, 1e-5, 1e-6)} for g in (100, 1000, 20000)}
print(json.dumps({"reach_table": results["reach_table"], "old_claim_for_10_identities": results["old_claim_for_10_identities_5_frames"], "identification": results["identification_false_match_probability"]}, indent=1))
if a.json: json.dump(results, open(a.json, "w"), indent=1)
