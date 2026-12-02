#!/usr/bin/env python3
"""Same-face versus different-face retrieval evaluation: false matches, missed matches, ROC / EER, rank-k identification, per size bucket and across advertisements.

  retrieval_eval.py --embeddings EMB.npz --manifest MANIFEST.json [--target-fmr 0.001] [--json OUT]
  retrieval_eval.py --selftest                      (SYNTHETIC clusters: proves the machinery only)

EMB.npz arrays (one row per detected, aligned, embedded face): vectors [N,D] float32 (raw or normalised), identity [N] (pseudonymous label), frame [N], ad [N], bucket [N], subset [N] ('dev'|'eval').

Rules enforced here (docs/FACE_VALIDATION_PROCEDURES.md):
  * the candidate threshold is chosen on the DEV subset ONLY and reported on the EVAL subset: it is never tuned on the data it is reported on;
  * a threshold or any accuracy figure is produced only when the manifest passes manifest_check (approved, not synthetic, independent disjoint identities, enough data);
  * pairs are formed between DIFFERENT frames (a face is never matched with itself or with its own frame);
  * cosine similarity is a score, not a probability; the candidate threshold is an operating point at a stated false-match rate, not a decision of identity.
"""
import argparse, json, math, os, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import facelib, manifest_check, stat_bounds


wilson = stat_bounds.wilson     # NAIVE interval: treats every face pair as an independent trial. Reported only next to the identity-bootstrap interval, never alone.


def pairs(E, mask):
    idx = np.where(mask)[0]; V = E["vectors"][idx]; S = facelib.cosine_matrix(V, V)
    ident, frame, ad = E["identity"][idx], E["frame"][idx], E["ad"][idx]
    same_frame = frame[:, None] == frame[None, :]
    iu = np.triu_indices(len(idx), 1); keep = ~same_frame[iu]
    a, b = iu[0][keep], iu[1][keep]
    g = ident[a] == ident[b]
    return {"idx": idx, "S": S, "scores": S[a, b], "genuine": g, "a": a, "b": b, "ad_cross": ad[a] != ad[b], "ident": ident, "frame": frame, "ad": ad}


def evaluate(E, target_fmr, report_threshold):
    out = {"target_fmr": target_fmr}
    dev, ev = pairs(E, E["subset"] == "dev"), pairs(E, E["subset"] == "eval")
    gd, idv = dev["scores"][dev["genuine"]], dev["scores"][~dev["genuine"]]
    auc_d, eer_d = facelib.auc_eer(gd, idv)
    thr_fmr = float(np.quantile(idv, 1 - target_fmr)) if len(idv) else float("nan")
    out["dev"] = {"genuine_pairs": int(len(gd)), "impostor_pairs": int(len(idv)), "auc": auc_d, "eer": eer_d}
    ge, ie = ev["scores"][ev["genuine"]], ev["scores"][~ev["genuine"]]
    auc_e, eer_e = facelib.auc_eer(ge, ie)
    out["eval"] = {"genuine_pairs": int(len(ge)), "impostor_pairs": int(len(ie)), "auc": auc_e, "eer": eer_e}
    if report_threshold:
        fm = int((ie >= thr_fmr).sum()); fn = int((ge < thr_fmr).sum())
        out["candidate_threshold_from_dev_at_target_fmr"] = thr_fmr
        dev_hits = int((idv >= thr_fmr).sum())
        out["dev_threshold_stability"] = {"dev_impostor_pairs_at_or_above_threshold": dev_hits, "stable": dev_hits >= 10,
                                          "note": "a quantile estimated from fewer than ~10 exceedances is unreliable; the dev impostor pairs are also correlated (see the effective numbers below)"}
        ia, ib = ev["ident"][ev["a"]], ev["ident"][ev["b"]]
        st = stat_bounds.identity_bootstrap(ev["scores"], ev["genuine"], ia, ib, thr_fmr)
        out["eval_at_that_threshold"] = {**st, "note": "the interval to quote is the identity bootstrap (people are resampled); the naive Wilson interval treats correlated face pairs as independent and is too narrow"}
        out["eval_statistical_reach"] = {"units": stat_bounds.units(st["identities"], st["impostor_face_pairs"]),
                                         "false_matches_observed": fm, "bootstrap_is_degenerate_with_few_events": fm < 5,
                                         "zero_failure_upper_bounds_if_none_observed": stat_bounds.zero_failure_bounds(st["identities"], st["impostor_face_pairs"]) if fm == 0 else None,
                                         "identification_false_match_probability_at_the_UPPER_bound": {f"gallery_{g}": stat_bounds.identification_false_match(st["fmr_ci95_identity_bootstrap"][1], g) for g in (100, 1000, 20000)},
                                         "note": "a pair-level false-match rate says little about a 1:N search: with G other faces in the index a probe meets about G * FMR false matches. Quote rank-based results and the interval, not a threshold as a decision rule."}
        cross = ev["genuine"] & ev["ad_cross"]; cs = ev["scores"][cross]
        out["eval_cross_advertisement"] = {"genuine_pairs": int(cross.sum()), "missed_match_rate": float((cs < thr_fmr).mean()) if len(cs) else float("nan")}
        buckets = {}
        for bk in sorted(set(E["bucket"][E["subset"] == "eval"])):
            sel = ev["genuine"] & ((E["bucket"][ev["idx"]][ev["a"]] == bk) | (E["bucket"][ev["idx"]][ev["b"]] == bk)); s = ev["scores"][sel]
            buckets[str(bk)] = {"genuine_pairs": int(sel.sum()), "missed_match_rate": float((s < thr_fmr).mean()) if len(s) else float("nan")}
        out["eval_missed_match_by_bucket"] = buckets
    # rank-k identification inside the eval subset (gallery = every other frame)
    S, ident, frame = ev["S"], ev["ident"], ev["frame"]; r1 = r5 = n = 0
    for i in range(len(ident)):
        ok = frame != frame[i]; ok &= np.arange(len(ident)) != i
        if not (ok & (ident == ident[i])).any(): continue
        sc = np.where(ok, S[i], -2.0); top = np.argsort(-sc)[:5]; n += 1
        r1 += int(ident[top[0]] == ident[i]); r5 += int((ident[top] == ident[i]).any())
    out["eval_identification"] = {"probes": n, "rank1": r1 / max(1, n), "rank5": r5 / max(1, n)}
    return out


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--embeddings"); ap.add_argument("--manifest"); ap.add_argument("--target-fmr", type=float, default=0.001)
    ap.add_argument("--json"); ap.add_argument("--selftest", action="store_true"); a = ap.parse_args()
    if a.selftest:
        rng = np.random.default_rng(1); N = 40; D = 128; rows = []
        for subset, idoff in (("dev", 0), ("eval", 100)):
            for pid in range(8):
                centre = rng.normal(0, 1, D)
                for fr in range(6): rows.append((centre + rng.normal(0, 0.9, D), f"S{idoff + pid}", f"{subset}{pid}f{fr}", f"ad{fr % 2}", ("small", "medium", "large", "blurred")[fr % 4], subset))
        E = {"vectors": np.array([r[0] for r in rows], np.float32), "identity": np.array([r[1] for r in rows]), "frame": np.array([r[2] for r in rows]), "ad": np.array([r[3] for r in rows]),
             "bucket": np.array([r[4] for r in rows]), "subset": np.array([r[5] for r in rows])}
        r = evaluate(E, 0.01, report_threshold=False)
        r["WATERMARK"] = "SYNTHETIC GAUSSIAN CLUSTERS: machinery check only. NOT face-recognition accuracy; no threshold is reported."
        print(json.dumps(r, indent=1))
        ok = r["eval"]["genuine_pairs"] > 0 and r["eval"]["impostor_pairs"] > 0 and 0.5 < r["eval"]["auc"] <= 1.0 and "candidate_threshold_from_dev_at_target_fmr" not in r
        # the statistics: a hand-picked threshold on the synthetic eval pairs must show a wider identity-bootstrap interval than the naive one (correlated pairs), and the bound ordering must hold
        ev = pairs(E, E["subset"] == "eval"); thr = float(np.quantile(ev["scores"][~ev["genuine"]], 0.9))
        st = stat_bounds.identity_bootstrap(ev["scores"], ev["genuine"], ev["ident"][ev["a"]], ev["ident"][ev["b"]], thr, B=300)
        wn = st["fmr_ci95_naive_wilson (ignores correlation)"]; wb = st["fmr_ci95_identity_bootstrap"]
        z = stat_bounds.zero_failure_bounds(10, 1100); zv = list(z.values())[1:]
        print("stat check: naive width %.4f, identity-bootstrap width %.4f, design effect %.1f" % (wn[1] - wn[0], wb[1] - wb[0], st["design_effect_fmr"]))
        ok = ok and (wb[1] - wb[0]) > (wn[1] - wn[0]) and st["design_effect_fmr"] > 1.5 and zv[0] < zv[1] < zv[2]
        print("SELFTEST", "PASS" if ok else "FAIL"); sys.exit(0 if ok else 1)
    if not (a.embeddings and a.manifest): ap.error("--embeddings and --manifest are required (or --selftest)")
    m = json.load(open(a.manifest)); chk = manifest_check.check(m); bad = [c for c in chk if c["required"] and not c["pass"]]
    if bad:
        print("NOT ELIGIBLE: the manifest does not meet docs/FACE_TEST_MEDIA_REQUIREMENTS.md; no threshold and no accuracy figure is reported."); [print("  FAIL", c["check"]) for c in bad]; sys.exit(2)
    z = np.load(a.embeddings, allow_pickle=False); E = {k: z[k] for k in ("vectors", "identity", "frame", "ad", "bucket", "subset")}
    r = evaluate(E, a.target_fmr, report_threshold=True); print(json.dumps(r, indent=1))
    if a.json: json.dump(r, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()
