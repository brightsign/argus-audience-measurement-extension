#!/usr/bin/env python3
"""Stage B host comparison: ONNX Runtime vs the raw outputs dumped by `face_npu_smoke --realface` on the XT5 (REAL consented faces). Host only.

  compare_realface_dump.py --yunet-onnx Y.onnx --sface-onnx S.onnx --inputs-dir XT5_INPUTS --dump npu_realface_outputs.npz [--report device_report.json]
                           [--detections analysis/detections.json] --json OUT.json

XT5_INPUTS = the xt5_inputs/ directory written by stage_b_host_run.py (yunet_in.npz, sface_in.npz, input_index.json). The dump holds cls_/obj_/bbox_/kps_ {8,16,32} [N,A,C] and fc1 [M,128],
named exactly like compare_device_dump.py. Every metric below has its own status PASS / FAIL / NOT_EXERCISED with a reason; nothing is aggregated away. Overall verdict: PASS only when every
required metric was exercised and passed, INCOMPLETE when a required metric was NOT_EXERCISED and none FAILed, FAIL otherwise.
Stage A obj_8/16/32 raw-cosine FAIL stays on record; criteria are not weakened (cls/obj raw cosine is still reported per tensor; the probability tensors are judged by the probability acceptance of
analyze_obj_floor.prob_acceptance as decided by the owner after Stage A, bbox/kps raw cosine stays required).
PII: the JSON is written 0600; stdout carries only statuses and counts, never tensors, embeddings or coordinates. A two-person smoke set sets NO recognition threshold."""
import argparse, json, os, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, "validation"))
import compare_onnx_rknn as C
import analyze_obj_floor as A

STRIDES = (8, 16, 32)
YN = [f"{k}_{s}" for k in ("cls", "obj", "bbox", "kps") for s in STRIDES]
FLOOR = 0.0018310546875            # FP16 0x1780, the Stage A device clamp of obj_*
CONFIDENT_OBJ = 0.0625             # detection needs obj >= 0.0625 (cls <= 1, decode threshold 0.25)
HEADER = "Stage A obj_8/16/32 raw-cosine FAIL preserved on record; criteria not weakened"


def _st(ok, exercised=True):
    return "NOT_EXERCISED" if not exercised else ("PASS" if ok else "FAIL")


def _m(status, required=True, **kw):
    return {"status": status, "required": required, **kw}


def validate_dump(ry, ref_fc1, got):
    """Refuses (SystemExit) on missing/extra names or shapes that differ from the ONNX reference; NaN is NOT a refusal (it is a FAIL in the metrics)."""
    miss = [n for n in YN + ["fc1"] if n not in got]; extra = [n for n in got if n not in YN + ["fc1"]]
    if miss or extra:
        raise SystemExit(f"dump arrays do not match the expected names: missing {miss}, extra {extra}")
    for n in YN:
        if got[n].shape != np.asarray(ry[n]).shape:
            raise SystemExit(f"{n}: device shape {got[n].shape} != ONNX shape {np.asarray(ry[n]).shape}")
    if got["fc1"].shape != np.asarray(ref_fc1).shape:
        raise SystemExit(f"fc1: device shape {got['fc1'].shape} != ONNX shape {np.asarray(ref_fc1).shape}")


def _pairs(sim, labels):
    same, diff = [], []
    for i in range(len(labels)):
        for j in range(i + 1, len(labels)):
            if labels[i] is None or labels[j] is None:
                continue
            (same if labels[i] == labels[j] else diff).append(sim[i, j])
    return np.asarray(same), np.asarray(diff)


def _stats(v):
    return None if len(v) == 0 else {"n": int(len(v)), "mean": float(np.mean(v)), "min": float(np.min(v)), "max": float(np.max(v))}


def sface_metrics(ref_fc1, got_fc1, labels):
    T = C.THRESHOLDS
    if len(ref_fc1) == 0 or len(got_fc1) == 0:
        return {k: _m("NOT_EXERCISED", reason="no SFace embeddings in the input set") for k in ("embedding_shape_finite", "embedding_cosine", "pairwise_similarity", "same_vs_different_separation", "nearest_neighbour", "identity_ranking")}
    ref = np.asarray(ref_fc1, np.float64).reshape(len(ref_fc1), -1); got = np.asarray(got_fc1, np.float64).reshape(len(got_fc1), -1)
    M = {}; n = len(ref)
    fin = bool(np.isfinite(got).all()); nz = fin and bool((np.linalg.norm(got, axis=1) > 0).all())
    M["embedding_shape_finite"] = _m(_st(fin and nz and got.shape[1] == 128, n > 0), n=n, dim=int(got.shape[1]), finite=fin, nonzero=nz)
    if not (fin and nz and n):
        for k in ("embedding_cosine", "pairwise_similarity", "same_vs_different_separation", "nearest_neighbour"):
            M[k] = _m("NOT_EXERCISED" if not n else "FAIL", reason="embeddings unusable (non-finite/zero/absent)")
        return M
    ur, ug = C._unit(ref), C._unit(got)
    nn_ = np.linalg.norm(ug, axis=1)
    M["embedding_shape_finite"]["normalised_l2_min_max"] = [float(nn_.min()), float(nn_.max())]
    M["embedding_shape_finite"]["raw_l2_device_min_max"] = [float(np.linalg.norm(got, axis=1).min()), float(np.linalg.norm(got, axis=1).max())]
    M["embedding_shape_finite"]["status"] = _st(bool(np.allclose(nn_, 1.0, atol=1e-9)) and got.shape[1] == 128)
    cos = (ur * ug).sum(1)
    M["embedding_cosine"] = _m(_st(float(cos.min()) >= T["sface_sample_cosine_min"]), min=float(cos.min()), mean=float(cos.mean()), threshold=T["sface_sample_cosine_min"])
    Sr, Sg = ur @ ur.T, ug @ ug.T; iu = np.triu_indices(n, 1)
    if len(iu[0]):
        d = float(np.abs(Sr - Sg)[iu].max())
        M["pairwise_similarity"] = _m(_st(d <= T["sface_pair_sim_max_abs_delta"]), max_abs_delta=d, threshold=T["sface_pair_sim_max_abs_delta"])
    else:
        M["pairwise_similarity"] = _m("NOT_EXERCISED", reason="fewer than 2 embeddings")
    ids = sorted({x for x in labels if x is not None})
    sr, dr = _pairs(Sr, labels); sg, dg = _pairs(Sg, labels)
    note = "descriptive only: a two-person smoke set must NOT be used to set a recognition threshold"
    if len(sr) and len(dr):
        gap_r = float(sr.min() - dr.max()); gap_g = float(sg.min() - dg.max())
        ok = (abs(sr.mean() - sg.mean()) <= T["sface_pair_sim_max_abs_delta"] and abs(dr.mean() - dg.mean()) <= T["sface_pair_sim_max_abs_delta"] and (gap_r > 0) == (gap_g > 0))
        M["same_vs_different_separation"] = _m(_st(ok), onnx={"same": _stats(sr), "different": _stats(dr), "min_same_minus_max_different": gap_r},
                                               rknn={"same": _stats(sg), "different": _stats(dg), "min_same_minus_max_different": gap_g}, note=note)
    else:
        M["same_vs_different_separation"] = _m("NOT_EXERCISED", reason="needs same-person pairs (an identity with >=2 embeddings) and different-person pairs", identities=len(ids), note=note)
    if n >= 3 and len(ids) >= 2:
        np.fill_diagonal(Sr, -2.0); np.fill_diagonal(Sg, -2.0)
        agree = float((Sr.argmax(1) == Sg.argmax(1)).mean())
        M["nearest_neighbour"] = _m(_st(agree >= T["sface_nn_agreement_min"]), agreement=agree, threshold=T["sface_nn_agreement_min"])
    else:
        M["nearest_neighbour"] = _m("NOT_EXERCISED", reason="needs >=3 embeddings and >=2 identities", n=n, identities=len(ids))
    M["identity_ranking"] = _identity_ranking(ur @ ur.T, ug @ ug.T, labels)
    return M


def _identity_ranking(Sr, Sg, labels):
    """Per labelled probe: rank (1 = best) of the first same-identity embedding among all other labelled embeddings, for ONNX and RKNN. Descriptive and NOT required (n is tiny);
    PASS only when every probe's rank is identical on both sides. Pseudonyms and ranks only: no similarity values per face. No recognition threshold is derived."""
    rows = []
    for i, li in enumerate(labels):
        if li is None:
            continue
        cand = [j for j, lj in enumerate(labels) if j != i and lj is not None]
        if not any(labels[j] == li for j in cand):
            continue
        rk = {}
        for tag, S in (("onnx", Sr), ("rknn", Sg)):
            order = sorted(cand, key=lambda j: -S[i, j]); rk[tag] = 1 + next(r for r, j in enumerate(order) if labels[j] == li)
        rows.append({"probe": i, "identity": li, "candidates": len(cand), "rank_onnx": rk["onnx"], "rank_rknn": rk["rknn"]})
    if not rows or len({labels[i] for i in range(len(labels)) if labels[i] is not None}) < 2:
        return _m("NOT_EXERCISED", required=False, reason="needs >=2 identities and a probe whose identity has another embedding")
    return _m(_st(all(r["rank_onnx"] == r["rank_rknn"] for r in rows)), required=False, top1_onnx=sum(r["rank_onnx"] == 1 for r in rows), top1_rknn=sum(r["rank_rknn"] == 1 for r in rows),
              probes=len(rows), per_probe=rows, note="descriptive only: a two-person smoke set must NOT be used to set a recognition threshold")


def yunet_metrics(ry, got, n_frames, src=(640, 360), in_hw=(640, 384)):
    import yunet_sface_host as H
    T = C.THRESHOLDS; M = {}
    M["shapes_finite"] = _m(_st(all(np.isfinite(got[n]).all() for n in YN)), non_finite_tensors=[n for n in YN if not np.isfinite(got[n]).all()])
    ts = {n: C.tensor_stats(ry[n], got[n]) for n in YN}
    M["raw_cosine_bbox_kps"] = _m(_st(all(ts[n]["ok"] for n in YN if n.startswith(("bbox", "kps")))), per_tensor={n: ts[n].get("cosine_min") for n in YN if n.startswith(("bbox", "kps"))})
    M["raw_cosine_cls_obj_reported"] = _m(_st(all(ts[n]["ok"] for n in YN if n.startswith(("cls", "obj")))), required=False,
                                          per_tensor={n: ts[n].get("cosine_min") for n in YN if n.startswith(("cls", "obj"))},
                                          note=HEADER + "; probability tensors are judged by the probability metrics below")
    err = {}
    for n in YN:
        r, d = np.asarray(ry[n], np.float64).ravel(), np.asarray(got[n], np.float64).ravel()
        e = np.abs(d - r); hi = np.abs(r) >= 0.005
        err[n] = {"max_abs": float(np.nanmax(e)) if np.isfinite(e).any() else None, "max_rel_where_abs_ref_ge_0.005": float(np.nanmax(e[hi] / np.abs(r[hi]))) if hi.any() and np.isfinite(e[hi]).any() else None}
    fl = {}; conf_total = conf_floor = 0
    for s in STRIDES:
        r, d = np.asarray(ry[f"obj_{s}"], np.float64).ravel(), np.asarray(got[f"obj_{s}"], np.float64).ravel()
        atf = np.abs(d - FLOOR) < 1e-6; mid = r > 0.02; conf = r >= CONFIDENT_OBJ
        fl[f"obj_{s}"] = {"device_at_floor_share": float(atf.mean()), "device_at_floor_share_where_onnx_gt_0.02": float(atf[mid].mean()) if mid.any() else None,
                          "onnx_confident_anchors": int(conf.sum()), "onnx_confident_pushed_to_floor": int((conf & atf).sum())}
        conf_total += int(conf.sum()); conf_floor += int((conf & atf).sum())
    M["objectness_floor_effect"] = _m(_st(conf_floor == 0, conf_total > 0), reason=None if conf_total else "no ONNX anchor with obj >= 0.0625: the floor effect on detection could not be tested",
                                      floor_value=FLOOR, per_stride=fl, onnx_confident_anchors=conf_total, onnx_confident_pushed_to_floor=conf_floor)
    g = H.yunet_geometry(src[0], src[1], in_hw[0], in_hw[1], pad="symmetric")
    pa = A.prob_acceptance({n: np.asarray(ry[n]) for n in YN}, {n: np.asarray(got[n]) for n in YN}, geometry=g)
    c = pa["checks"]
    M["relative_error_probabilities"] = _m(c["relative_error_meaningful_probabilities"]["status"], value=c["relative_error_meaningful_probabilities"].get("value"), rule="rel <= 5% for ONNX >= 0.005")
    M["background_abs_error"] = _m(c["background_anchor_agreement"]["status"], value=c["background_anchor_agreement"].get("value"), rule="abs <= 0.0025 below ONNX 0.005")
    if not all(np.isfinite(got[n]).all() for n in YN):
        for k in ("relative_error_probabilities", "background_abs_error"):
            M[k]["status"] = "FAIL"; M[k]["reason"] = "device output contains NaN/Inf"
    M["threshold_crossings"] = _m(c["threshold_crossings"]["status"], decisive_crossings=c["threshold_crossings"].get("decisive_crossings"), anchors_in_band=c["threshold_crossings"].get("anchors_in_band"), thresholds=[0.25, 0.6, 0.9])
    M["candidate_ranking"] = _m(c["candidate_ranking"]["status"], detail=c["candidate_ranking"].get("detail"))
    for k in ("threshold_crossings", "candidate_ranking"):
        if not all(np.isfinite(got[n]).all() for n in YN):
            M[k]["status"] = "FAIL"; M[k]["reason"] = "device output contains NaN/Inf"
    yc = C.yunet_compare({n: np.asarray(ry[n]) for n in YN}, {n: np.asarray(got[n]) for n in YN}, [src] * n_frames, in_hw[0], in_hw[1], pad="symmetric")
    if "reference_faces" not in yc:
        for k in ("detection_score_delta", "post_nms_face_counts", "bbox_iou", "landmark_error_px"):
            M[k] = _m("FAIL", reason=yc.get("reason", "decode failed"))
    else:
        nref, matched, ck = yc["reference_faces"], yc["matched"], yc["checks"]
        # exercised when ONNX decodes a face OR the device invents one (a false positive on a no-face frame must never read as NOT_EXERCISED)
        M["post_nms_face_counts"] = _m(_st(ck["missed"] and ck["extra"], nref > 0 or yc["extra"] > 0), reference_faces=nref, missed=yc["missed"], extra=yc["extra"],
                                       reason=None if (nref or yc["extra"]) else "ONNX decodes no face and the device decodes none")
        M["detection_score_delta"] = _m(_st(ck.get("score", False), matched > 0), max_abs=yc["score_abs_delta_max"], threshold=T["yunet_score_abs_delta_max"])
        M["bbox_iou"] = _m(_st(ck.get("iou", False), matched > 0), min=yc["box_iou_min"], threshold=T["yunet_box_iou_min"])
        M["landmark_error_px"] = _m(_st(ck.get("landmarks", False), matched > 0), max=yc["landmark_err_px_max"], threshold=T["yunet_landmark_err_px_max"])
    return M, err


def compare(ry, ref_fc1, got, n_frames, labels):
    """Pure function (unit-tested). ry: ONNX YuNet outputs by name [N,A,C]; ref_fc1: ONNX embeddings [M,128]; got: dump arrays; labels: per-embedding identity (str) or None."""
    validate_dump(ry, ref_fc1, got)
    ym, err = yunet_metrics(ry, got, n_frames)
    sm = sface_metrics(ref_fc1, got["fc1"], labels)
    metrics = {**{f"yunet.{k}": v for k, v in ym.items()}, **{f"sface.{k}": v for k, v in sm.items()}}
    req = [v["status"] for v in metrics.values() if v["required"]]
    verdict = "FAIL" if "FAIL" in req else ("PASS" if all(s == "PASS" for s in req) else "INCOMPLETE")
    return {"header": HEADER, "verdict": verdict, "metrics": metrics, "yunet_tensor_errors": err,
            "not_exercised": [k for k, v in metrics.items() if v["status"] == "NOT_EXERCISED"], "failed": [k for k, v in metrics.items() if v["status"] == "FAIL"],
            "no_threshold_note": "n = two people: no recognition threshold may be derived from these similarities", "pii": "outputs describe real faces: custody and deletion rules apply"}


def labels_from(index, detections):
    """Identity per SFace tensor: input_index.json sface rows (frame, face) matched to detections.json gt.identity; None when unknown."""
    det = {}
    if detections:
        for fr in detections.get("frames", []):
            for r in fr.get("detected", []):
                g = r.get("gt"); det[(fr["image"], r["face"])] = g["identity"] if isinstance(g, dict) else None
    return [det.get((s["frame"], s["face"])) for s in index["sface"]]


def write_private(path, text):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(text)
    os.chmod(path, 0o600)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--yunet-onnx", required=True); ap.add_argument("--sface-onnx", required=True); ap.add_argument("--inputs-dir", required=True)
    ap.add_argument("--dump", required=True); ap.add_argument("--report"); ap.add_argument("--detections"); ap.add_argument("--json", required=True)
    a = ap.parse_args(argv)
    z = np.load(a.dump); got = {k: z[k] for k in z.files}
    yin = np.load(os.path.join(a.inputs_dir, "yunet_in.npz")); sin = np.load(os.path.join(a.inputs_dir, "sface_in.npz"))
    index = json.load(open(os.path.join(a.inputs_dir, "input_index.json")))
    det = json.load(open(a.detections)) if a.detections else None
    rs = C.run_onnx(a.sface_onnx, sin["x"]); ref_fc1 = rs["fc1"] if "fc1" in rs else rs[sorted(rs)[0]]
    out = compare(C.run_onnx(a.yunet_onnx, yin["x"]), ref_fc1, got, len(yin["x"]), labels_from(index, det))
    if a.report and os.path.exists(a.report):
        d = json.load(open(a.report)); r = d.get("run", {})
        out["latency"] = {"yunet": r.get("yunet", {}).get("wall_latency"), "sface": r.get("sface", {}).get("wall_latency"), "device_result": d.get("result"), "load_ms": d.get("load_ms")}
    write_private(a.json, json.dumps(out, indent=1, default=float))
    print(f"verdict {out['verdict']}; failed={out['failed']}; not_exercised={out['not_exercised']}; json {a.json} (0600)")
    return 0 if out["verdict"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
