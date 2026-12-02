#!/usr/bin/env python3
"""Reanalysis of YuNet obj_* device-vs-ONNX outputs (Stage A, generated non-face tensors). Host only. Uses the approved ONNX (path given by the caller) and the saved XT5 dump.
  analyze_obj_floor.py --onnx Y.onnx --inputs yunet_in.npz --device npu_synth_outputs.npz --json out.json
Reports per head: distribution, floor fraction, unique values / FP16 bit patterns, abs/rel error by ONNX-probability bin, cosine/Pearson above 0.005, decoder score = sqrt(cls*obj)
agreement at several thresholds, top candidates, per-input floor value. Never uses cosine alone."""
import argparse
import json
import numpy as np

BINS = [0, 1e-6, 1e-4, 1e-3, 0.0018, 0.005, 0.01, 0.05, 0.25, 0.5, 0.9, 1.0001]
STRIDES = (8, 16, 32)


def pct(a):
    return {str(p): float(np.percentile(a, p)) for p in (0, 1, 5, 25, 50, 75, 95, 99, 100)}


def analyse(ref_o, dev_o, floor):
    r = ref_o.reshape(len(ref_o), -1).astype(np.float64)
    d = dev_o.reshape(len(dev_o), -1).astype(np.float64)
    out = {"onnx": {"min": float(r.min()), "max": float(r.max()), "mean": float(r.mean()), "pct": pct(r)},
           "device": {"min": float(d.min()), "max": float(d.max()), "mean": float(d.mean()), "pct": pct(d)}}
    out["frac_device_at_floor"] = float(np.mean(np.abs(d - floor) < 1e-6))
    out["frac_device_below_floor"] = float(np.mean(d < floor - 1e-6))
    out["frac_onnx_below_floor"] = float(np.mean(r < floor))
    u, c = np.unique(d.astype(np.float32), return_counts=True)
    order = np.argsort(-c)[:6]
    out["device_unique_count"] = int(len(u))
    out["device_top_values"] = [{"value": float(u[i]), "count": int(c[i]), "fp16_bits": hex(int(np.float16(u[i]).view(np.uint16))),
                                 "roundtrips_fp16": bool(np.float32(np.float16(u[i])) == u[i])} for i in order]
    err = np.abs(d - r)
    rel = err / np.maximum(r, 1e-12)
    out["abs_err"] = {"max": float(err.max()), "mean": float(err.mean()), "pct": pct(err)}
    bins = []
    for lo, hi in zip(BINS[:-1], BINS[1:]):
        m = (r >= lo) & (r < hi)
        if m.any():
            bins.append({"onnx_range": [lo, hi], "n": int(m.sum()), "dev_mean": float(d[m].mean()), "abs_err_max": float(err[m].max()),
                         "abs_err_mean": float(err[m].mean()), "rel_err_median": float(np.median(rel[m])), "rel_err_max": float(rel[m].max())})
    out["by_onnx_bin"] = bins
    m = r > 0.005
    if m.sum() > 2:
        out["above_0.005"] = {"n": int(m.sum()), "cosine": float(r[m] @ d[m] / (np.linalg.norm(r[m]) * np.linalg.norm(d[m]))),
                              "pearson": float(np.corrcoef(r[m], d[m])[0, 1]), "abs_err_max": float(err[m].max()),
                              "rel_err_max": float(rel[m].max()), "rel_err_median": float(np.median(rel[m]))}
    out["cosine_all"] = float((r * d).sum() / (np.linalg.norm(r) * np.linalg.norm(d)))
    out["per_input_floor"] = [float(np.min(row)) for row in d]
    return out


def score(outs, st):
    return np.sqrt(np.clip(outs[f"cls_{st}"], 0, 1) * np.clip(outs[f"obj_{st}"], 0, 1)).reshape(len(outs[f"cls_{st}"]), -1)


def run_onnx(path, x):
    import onnxruntime as ort
    s = ort.InferenceSession(path, providers=["CPUExecutionProvider"])
    names = [o.name for o in s.get_outputs()]
    ref = {n: [] for n in names}
    for i in range(len(x)):
        for n, v in zip(names, s.run(None, {s.get_inputs()[0].name: x[i:i + 1].astype(np.float32)})):
            ref[n].append(v)
    return {n: np.concatenate(v, 0) for n, v in ref.items()}


def rank_agreement(a, b, min_n=4):
    """Tie-aware rank agreement between two score vectors. Returns dict(status, spearman, n, tie_fraction_a/b, note).
    Average ranks are used for ties (scipy.stats.spearmanr behaviour). A constant vector has no rank information: spearman is None and the status is NOT_EXERCISED
    (scipy returns NaN with a warning; that NaN must never be read as PASS or FAIL). Fewer than min_n values is also NOT_EXERCISED."""
    a, b = np.asarray(a, np.float64).ravel(), np.asarray(b, np.float64).ravel()
    n = int(a.size)

    def tie_frac(v):
        if v.size == 0:
            return None
        _, c = np.unique(v, return_counts=True)
        return float(c[c > 1].sum() / v.size)
    out = {"n": n, "tie_fraction_onnx": tie_frac(a), "tie_fraction_device": tie_frac(b), "spearman": None}
    if n < min_n:
        out.update(status="NOT_EXERCISED", note=f"fewer than {min_n} values")
        return out
    if np.ptp(a) == 0 or np.ptp(b) == 0:
        out.update(status="NOT_EXERCISED", note="constant vector: no rank information (NaN by scipy)")
        return out
    from scipy.stats import spearmanr
    out.update(status="MEASURED", spearman=float(spearmanr(a, b).correlation), note="average ranks for ties")
    return out


def _st(ok, exercised=True):
    return "NOT_EXERCISED" if not exercised else ("PASS" if ok else "FAIL")


def prob_acceptance(ref, dev, thresholds=(0.25, 0.6, 0.9), p_min=0.005, rel_max=0.05, t_min=0.25, margin=0.02, spearman_min=0.999,
                    boundary_band=0.10, min_candidates=4, geometry=None):
    """PROVISIONAL acceptance test for probability (sigmoid) outputs, separate from the raw-tensor cosine criterion (which stays FAIL in the historical Stage A report).
    ref/dev: dicts name->array with cls_/obj_ for strides 8,16,32 (plus bbox_/kps_ for the post-NMS check).
    Every check has a status: PASS, FAIL or NOT_EXERCISED (the data cannot test it: empty candidate set, no anchor near a threshold, too few candidates for a rank statistic).
    NOT_EXERCISED is never counted as PASS. The overall verdict is PASS only if every REQUIRED check was exercised and passed; FAIL if any exercised check failed; otherwise INCOMPLETE.
    Background anchors = ONNX probability below p_min (and ONNX score below the candidate cut t_min): agreement there is bounded absolutely (decision impact: (0.2*t_min)^2 = 0.0025).
    Meaningful candidates = ONNX decoder score sqrt(cls*obj) >= t_min: ranking agreement is measured over these only (tie-aware, rank_agreement), not over the 95-99 % of anchors tied at the device floor.
    finite and background/relative checks are required whenever the corresponding anchors exist; threshold-crossing is exercised only if some ONNX score lies within boundary_band of a threshold;
    post-NMS agreement needs geometry (yunet_geometry dict) and all 12 tensors and is exercised only if the ONNX side decodes at least one face."""
    floor_tol = (0.2 * t_min) ** 2
    out = {"checks": {}, "params": {"p_min": p_min, "rel_max": rel_max, "t_min": t_min, "floor_tol": floor_tol, "margin": margin, "spearman_min": spearman_min,
                                    "boundary_band": boundary_band, "min_candidates": min_candidates}}
    finite = all(np.isfinite(dev[f"{k}_{st}"]).all() for k in ("cls", "obj") for st in STRIDES)
    worst_rel, worst_low_over, worst_low_abs = 0.0, 0.0, 0.0
    n_hi = n_lo = 0
    for k in ("cls", "obj"):
        for st in STRIDES:
            r, d = ref[f"{k}_{st}"].ravel().astype(np.float64), dev[f"{k}_{st}"].ravel().astype(np.float64)
            hi = r >= p_min
            n_hi += int(hi.sum()); n_lo += int((~hi).sum())
            if hi.any():
                worst_rel = max(worst_rel, float((np.abs(d - r)[hi] / r[hi]).max()))
            if (~hi).any():
                worst_low_over = max(worst_low_over, float((d - r)[~hi].max()))
                worst_low_abs = max(worst_low_abs, float(np.abs(d - r)[~hi].max()))
    cross = near_margin = near_band = 0
    for t in thresholds:
        for st in STRIDES:
            sr, sd = score(ref, st), score(dev, st)
            decisive = np.abs(sr - t) >= margin
            cross += int((((sr >= t) != (sd >= t)) & decisive).sum())
            near_margin += int((np.abs(sr - t) < margin).sum())
            near_band += int((np.abs(sr - t) < boundary_band).sum())
    allr = np.concatenate([score(ref, st) for st in STRIDES], 1).ravel()
    alld = np.concatenate([score(dev, st) for st in STRIDES], 1).ravel()
    cand = allr >= t_min
    rk = rank_agreement(allr[cand], alld[cand], min_n=min_candidates)
    rk_all = rank_agreement(allr, alld, min_n=min_candidates)      # reported for the tie investigation only, never used as a check
    # post-NMS agreement
    post = {"status": "NOT_EXERCISED", "note": "no geometry or tensors supplied"}
    if geometry is not None and all(f"{k}_{st}" in ref and f"{k}_{st}" in dev for k in ("cls", "obj", "bbox", "kps") for st in STRIDES):
        import compare_onnx_rknn as C
        import yunet_sface_host as H
        nref = missed = extra = 0
        for i in range(len(ref["cls_8"])):
            rf, _, e1 = H.yunet_decode({k: v[i:i + 1] for k, v in ref.items()}, geometry, score_thr=t_min)
            df, _, e2 = H.yunet_decode({k: v[i:i + 1] for k, v in dev.items()}, geometry, score_thr=t_min)
            if e1 or e2:
                post = {"status": "FAIL", "note": f"decode error ref='{e1}' dev='{e2}'"}; break
            _, m, x = C.match_faces(rf, df)
            nref += len(rf); missed += m; extra += x
        else:
            post = ({"status": "NOT_EXERCISED", "note": "ONNX side decodes no face at the candidate threshold", "reference_faces": 0}
                    if nref == 0 else {"status": _st(missed == 0 and extra == 0), "reference_faces": nref, "missed": missed, "extra": extra})
    out["measured"] = {"finite": bool(finite), "anchors_onnx_ge_p_min": n_hi, "anchors_onnx_lt_p_min": n_lo, "worst_rel_err_above_p_min": worst_rel,
                       "worst_device_over_onnx_below_p_min": worst_low_over, "worst_abs_err_below_p_min": worst_low_abs,
                       "threshold_crossings_decisive": cross, "anchors_within_margin_of_a_threshold": near_margin, "anchors_within_boundary_band": near_band,
                       "meaningful_candidates_onnx_score_ge_t_min": int(cand.sum()), "candidate_rank": rk, "all_anchor_rank_tie_investigation": rk_all}
    c = out["checks"]
    c["finite"] = {"status": _st(finite), "required": True}
    c["relative_error_meaningful_probabilities"] = {"status": _st(worst_rel <= rel_max, n_hi > 0), "required": True, "value": worst_rel}
    c["background_anchor_agreement"] = {"status": _st(worst_low_abs <= floor_tol, n_lo > 0), "required": True, "value": worst_low_abs}
    c["threshold_crossings"] = {"status": _st(cross == 0, near_band >= 1), "required": True, "decisive_crossings": cross, "anchors_in_band": near_band}
    c["candidate_ranking"] = {"status": "NOT_EXERCISED" if rk["status"] != "MEASURED" else _st(rk["spearman"] >= spearman_min), "required": True, "detail": rk}
    c["post_nms_faces"] = {**post, "required": True}
    st_all = [v["status"] for v in c.values() if v["required"]]
    out["verdict"] = "FAIL" if "FAIL" in st_all else ("PASS" if all(x == "PASS" for x in st_all) else "INCOMPLETE")
    out["ok"] = out["verdict"] == "PASS"
    out["not_exercised"] = [k for k, v in c.items() if v["status"] == "NOT_EXERCISED"]
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", required=True)
    ap.add_argument("--inputs", required=True)
    ap.add_argument("--device", required=True)
    ap.add_argument("--json")
    ap.add_argument("--floor", type=float, default=0.00183)
    a = ap.parse_args()
    x = np.load(a.inputs)["x"]
    dev = np.load(a.device)
    ref = run_onnx(a.onnx, x)
    res = {"heads": {}, "decoder": {}}
    for st in STRIDES:
        res["heads"][f"obj_{st}"] = analyse(ref[f"obj_{st}"], dev[f"obj_{st}"], a.floor)
    # decoder: score = sqrt(clip(cls)*clip(obj)); our decoder default threshold 0.25 (yunet_sface_host.yunet_decode); OpenCV FaceDetectorYN default 0.9
    for thr in (0.05, 0.1, 0.25, 0.5, 0.6, 0.9):
        lost = added = 0
        maxd = 0.0
        for st in STRIDES:
            sr, sd = score(ref, st), score(dev, st)
            lost += int(((sr >= thr) & (sd < thr)).sum())
            added += int(((sr < thr) & (sd >= thr)).sum())
            maxd = max(maxd, float(np.abs(sr - sd).max()))
        res["decoder"][str(thr)] = {"anchors_lost_in_device": lost, "anchors_added_in_device": added, "max_abs_score_diff_all_anchors": maxd}
    allr = np.concatenate([score(ref, st) for st in STRIDES], 1)
    alld = np.concatenate([score(dev, st) for st in STRIDES], 1)
    top = []
    for i in range(len(x)):
        ir, idd = np.argsort(-allr[i])[:10], np.argsort(-alld[i])[:10]
        top.append({"input": i, "onnx_top_score": float(allr[i, ir[0]]), "device_top_score": float(alld[i, idd[0]]),
                    "top10_overlap": len(set(ir.tolist()) & set(idd.tolist())), "top1_same_anchor": bool(ir[0] == idd[0]),
                    "max_score_abs_diff": float(np.abs(allr[i] - alld[i]).max()), "max_score_either": float(max(allr[i].max(), alld[i].max()))})
    res["top_candidates"] = top
    res["worst_case_floor_score_cls1"] = float(np.sqrt(a.floor))
    m = allr > 0.05
    if m.sum() > 3:
        from scipy.stats import spearmanr
        res["score_spearman_anchors_onnx_gt_0.05"] = float(spearmanr(allr[m], alld[m]).correlation)
    res["obj_rank_ties"] = {f"obj_{st}": rank_agreement(ref[f"obj_{st}"].ravel(), dev[f"obj_{st}"].ravel()) for st in STRIDES}
    import os, sys
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "validation"))
    import yunet_sface_host as H
    geo = H.yunet_geometry(640, 360, 640, 384, pad="symmetric")       # Stage A input geometry: 640x360 frame, symmetric 12 px padding
    res["proposed_acceptance"] = prob_acceptance(ref, dev, geometry=geo)
    txt = json.dumps(res, indent=1)
    if a.json:
        open(a.json, "w").write(txt)
    print(txt)


if __name__ == "__main__":
    main()
