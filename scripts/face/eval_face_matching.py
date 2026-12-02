#!/usr/bin/env python3
"""Real-face matching evaluation at the BrightSign capture resolution (640x360): detection recall by face size, accepted / rejected faces, same-vs-different person scores, rank-k retrieval,
false matches at a threshold chosen on the DEV split ONLY and reported on the EVAL split, unknown-person (not in the gallery) false-match rate, and a minimum-usable-face-size estimate.

  eval_face_matching.py --manifest M.json --images DIR --yunet Y.onnx --sface S.onnx --approvals approvals.json [--target-fmr 0.001] [--min-face-px N] [--json OUT]

It is a DRIVER over the existing validation tools, not a second implementation: eligibility comes from validation/manifest_check.py (approval block with consent basis, retention, disjoint dev/eval
identities and images, minimum data), models from validation/yunet_sface_host.py (SHA-256 approval gate), statistics from validation/retrieval_eval.py (identity bootstrap, rank-k).
It REFUSES (exit 2) before any model is loaded or any image is read when the manifest is not eligible: missing consent / licence basis, mixed or overlapping dev/eval identities or images, synthetic
manifests. A synthetic manifest can only be run through evaluate_manifest(..., report_threshold=False) by the self-tests, which watermark the output and report no threshold.

Manifest = docs/FACE_TEST_MEDIA_REQUIREMENTS.md section 5 (pseudonymous identities, subset dev|eval, 640x360 frames, per-face box + 5 landmarks). Optional per-face fields used here:
  "in_gallery": false     the person is NOT in the search database: the face is only used as an unknown-person probe (default true)
  "face_px":  number      nominal shorter side of the face box (defaults to min(box w, box h)); the size buckets are <40, 40-64, 65-99, >=100 px (nominal 30 / 50 / 80 / 120)
"""
import argparse, json, os, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "validation"))
import facelib, manifest_check, retrieval_eval, yunet_sface_host as H

CAVEAT = ("CAVEAT: a handful of photographs does not establish real-world reliability. Pair-level rates treat correlated face pairs as independent; quote the identity-bootstrap interval, "
          "never a single rate. A cosine threshold is an operating point chosen on the dev split at a stated false-match rate, not a probability of identity and not a model-documentation value. "
          "Nothing here covers other cameras, lighting, demographics, ages, occlusion or a larger gallery.")
SIZE_EDGES = (40, 65, 100)
SIZE_LABELS = ("30px(<40)", "50px(40-64)", "80px(65-99)", "120px(>=100)")


def size_bucket(px):
    return SIZE_LABELS[sum(px >= e for e in SIZE_EDGES)]


def _iou(a, b):
    return facelib.iou_xywh(a, b)


def evaluate_manifest(m, pipe, load_image, target_fmr=0.001, report_threshold=False, synthetic_watermark=None):
    items = m["items"]
    rows = []                         # one per ground-truth face
    unmatched_dets = no_face_frames = no_face_fp = 0
    reject_counts = {}
    det_by = {}
    for it in items:
        faces = pipe.analyze(load_image(it)); gts = it.get("faces", [])
        if not gts:
            no_face_frames += 1; no_face_fp += len(faces)
        used = set()
        for g in gts:
            best, bi = 0.0, -1
            for i, f in enumerate(faces):
                if i in used:
                    continue
                v = _iou(g["box"], f["box"])
                if v > best:
                    best, bi = v, i
            px = float(g.get("face_px", min(g["box"][2], g["box"][3]))); sb = size_bucket(px)
            d = det_by.setdefault(sb, {"gt": 0, "detected": 0, "accepted": 0})
            d["gt"] += 1
            row = {"item": it, "gt": g, "size": sb, "detected": False, "accepted": False, "vec": None}
            if best >= 0.5:
                used.add(bi); f = faces[bi]; row["detected"] = True; d["detected"] += 1
                if f["accepted"]:
                    row["accepted"] = True; d["accepted"] += 1; row["vec"] = f["embedding"]
                else:
                    reject_counts[f["reject_reason"]] = reject_counts.get(f["reject_reason"], 0) + 1
            rows.append(row)
        unmatched_dets += len(faces) - len(used)
        for i, f in enumerate(faces):
            if i not in used and not f["accepted"]:
                reject_counts[f["reject_reason"]] = reject_counts.get(f["reject_reason"], 0) + 1
    out = {"faces_ground_truth": len(rows), "frames": len(items), "no_face_frames": no_face_frames,
           "false_detections_on_no_face_frames": no_face_fp, "false_detections_per_no_face_frame": (no_face_fp / no_face_frames) if no_face_frames else None,
           "unmatched_detections_total": unmatched_dets, "rejected_by_reason": reject_counts,
           "detection_by_face_size": {k: {**v, "recall": v["detected"] / v["gt"], "accepted_rate": v["accepted"] / v["gt"]} for k, v in sorted(det_by.items())},
           "quality_gate_min_face_px": pipe.q["min_face_px"], "CAVEAT": CAVEAT}
    if synthetic_watermark:
        out["WATERMARK"] = synthetic_watermark
    use = [r for r in rows if r["accepted"] and r["gt"].get("identity")]
    if len(use) < 4:
        out["retrieval"] = "too few accepted faces for retrieval statistics"; return out
    E = {"vectors": np.array([r["vec"] for r in use], np.float32), "identity": np.array([r["gt"]["identity"] for r in use]),
         "frame": np.array([str(r["item"].get("frame_id", r["item"].get("image"))) for r in use]), "ad": np.array([str(r["item"].get("ad")) for r in use]),
         "bucket": np.array([r["size"] for r in use]), "subset": np.array([r["item"].get("subset") for r in use])}
    ret = retrieval_eval.evaluate(E, target_fmr, report_threshold)
    out["retrieval"] = ret
    out["raw_score_summary"] = {}
    for sub in ("dev", "eval"):
        p = retrieval_eval.pairs(E, E["subset"] == sub)
        g, i = p["scores"][p["genuine"]], p["scores"][~p["genuine"]]
        out["raw_score_summary"][sub] = {"same_person_pairs": int(len(g)), "different_person_pairs": int(len(i)),
                                         "same_person_cosine_median": float(np.median(g)) if len(g) else None, "different_person_cosine_median": float(np.median(i)) if len(i) else None,
                                         "same_person_min": float(g.min()) if len(g) else None, "different_person_max": float(i.max()) if len(i) else None}
    thr = ret.get("candidate_threshold_from_dev_at_target_fmr") if report_threshold else None
    if thr is not None and np.isfinite(thr):
        ev_idx = np.where(E["subset"] == "eval")[0]
        gallery = [k for k in ev_idx if use[k]["gt"].get("in_gallery", True)]
        probes = [k for k in ev_idx if not use[k]["gt"].get("in_gallery", True)]
        if gallery and probes:
            G = E["vectors"][gallery]; S = facelib.cosine_matrix(E["vectors"][probes], G); fr = np.array([E["frame"][k] for k in gallery])
            best = [float(np.max(np.where(fr != E["frame"][pk], S[j], -2.0))) for j, pk in enumerate(probes)]
            fm = int(sum(b >= thr for b in best))
            out["unknown_person_probes"] = {"probes": len(probes), "false_matches_at_dev_threshold": fm, "false_match_rate": fm / len(probes), "gallery_faces": len(gallery),
                                            "note": "top-1 score of a person who is NOT in the gallery against every gallery face of another frame; identity-level uncertainty is large"}
        # per size bucket, eval split: genuine pairs below the threshold (missed matches) and accepted rate -> minimum usable size
        ev = retrieval_eval.pairs(E, E["subset"] == "eval"); idx = ev["idx"]
        per = {}
        for sb in SIZE_LABELS:
            sel = ev["genuine"] & ((E["bucket"][idx][ev["a"]] == sb) | (E["bucket"][idx][ev["b"]] == sb)); s = ev["scores"][sel]
            per[sb] = {"genuine_pairs": int(sel.sum()), "missed_match_rate": float((s < thr).mean()) if len(s) else None}
        out["eval_missed_match_by_face_size"] = per
        usable = None; est = []
        for sb in SIZE_LABELS:
            d = det_by.get(sb); pm = per[sb]
            if not d or d["gt"] < manifest_check.MIN["faces_per_bucket"] or pm["genuine_pairs"] < manifest_check.MIN["faces_per_bucket"]:
                est.append((sb, "insufficient data (< %d faces / pairs)" % manifest_check.MIN["faces_per_bucket"])); continue
            ok = d["detected"] / d["gt"] >= 0.9 and d["accepted"] / d["gt"] >= 0.9 and pm["missed_match_rate"] is not None and pm["missed_match_rate"] <= 0.2
            est.append((sb, "usable" if ok else "not usable")); usable = usable or (sb if ok else None)
        out["minimum_usable_face_size_estimate"] = {"first_usable_bucket": usable, "per_bucket": dict(est),
                                                    "criteria": "recall >= 0.9, accepted >= 0.9 and missed-match rate <= 0.2 at the dev threshold, with >= 30 faces and pairs in the bucket",
                                                    "note": "estimate on this media only; the production quality gate min_face_px (%d) rejects smaller faces before alignment" % pipe.q["min_face_px"]}
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--manifest", required=True); ap.add_argument("--images", required=True); ap.add_argument("--yunet", required=True); ap.add_argument("--sface", required=True)
    ap.add_argument("--approvals", required=True); ap.add_argument("--target-fmr", type=float, default=0.001); ap.add_argument("--min-face-px", type=int, default=None, help="EVALUATION override of the quality gate (default: the production 40)")
    ap.add_argument("--json"); a = ap.parse_args()
    m = json.load(open(a.manifest)); chk = manifest_check.check(m)
    bad = [c for c in chk if c["required"] and not c["pass"]]
    if bad:
        print("REFUSED: the manifest does not meet docs/FACE_TEST_MEDIA_REQUIREMENTS.md; no model was loaded and no image was read.")
        for c in bad:
            print("  FAIL", c["check"], "--", c["detail"])
        sys.exit(2)
    try:
        ap_ = H.ModelApprovals(a.approvals, realface=True)
        det, emb = H.YuNetOnnx(a.yunet, ap_), H.SFaceOnnx(a.sface, ap_)
    except H.ApprovalError as e:
        print("REFUSED (approval gate):", e); sys.exit(3)
    pipe = H.FacePipeline(det, emb, {"min_face_px": a.min_face_px} if a.min_face_px else None)
    res = evaluate_manifest(m, pipe, lambda it: H.read_image_rgb(os.path.join(a.images, it["image"])), a.target_fmr, report_threshold=True)
    res["models"] = {"detector": det.identity, "embedder": emb.identity}; res["detector_mode"] = det.mode_tag(); res["approval_of_media"] = m["approval"]
    s = json.dumps(res, indent=1, default=str); print(s)
    if a.json:
        open(a.json, "w").write(s)
    print(CAVEAT)


if __name__ == "__main__":
    main()
