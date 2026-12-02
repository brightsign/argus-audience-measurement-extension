#!/usr/bin/env python3
"""Stage B host run (Ubuntu, ONNX Runtime + OpenCV reference): ONE command over the authorised two-person smoke dataset. HOST ONLY. No network, no player, no XT5.

  stage_b_host_run.py --manifest M.json --images DIR --out OUT_DIR --yunet Y.onnx --sface S.onnx --approvals approvals.json
  stage_b_host_run.py ... --synthetic-selftest        ONLY with a manifest flagged "synthetic": true (generated non-face images); the output is watermarked NON-BIOMETRIC

GATES (checked in this order, before any image is decoded or any model is loaded; exit 2 = refused, 3 = model approval):
  1 manifest + handling: prepare_smoke_dataset.validate (complete approval block: consent basis, permitted use, retention, delete_by, custodian, access list, encrypted storage, participants with
    consent, image SHA-256 equal to the files). The unsigned template docs/templates/face_eval_manifest.TEMPLATE.json is refused here.
  2 OUT_DIR must be OUTSIDE the repository, is created 0700 and must be empty or absent (PII lands here: crops, embeddings, model inputs).
  3 approvals.json must hold a COMPLETE record (approved_by, reference, ISO date not in the future, scope incl. host_evaluation) for the exact SHA-256 of BOTH ONNX files
    (yunet_sface_host.ModelApprovals); anything else stops the run before a model is opened.

OUTPUT (all under OUT_DIR, files 0600; nothing leaves OUT_DIR; delete per the manifest, see custody_log.json):
  frames/, smoke_frames_manifest.json, scene_index.json, custody_log.json     from prepare_smoke_dataset (640x360 size ladder 30/50/80/120 px, ad scenes, no-face frame)
  analysis/detections.json     per frame: every ONNX candidate down to score 0.05 (box, score, 5 landmarks, accepted / rejection code, matched manifest identity by IoU) + margin flags
  crops/                       aligned 112x112 RGB crops (PNG) of every alignable detection
  analysis/embeddings.npz      L2-normalised SFace embeddings of accepted faces (+ labels)
  analysis/similarity.json     RAW cosine: same-person and different-person pairs (with face sizes), per-group min/median/max, rank of the first same-person hit per probe. NO threshold, NO match labels.
  analysis/opencv_reference.json   OpenCV FaceDetectorYN / FaceRecognizerSF on the same frames: box IoU, landmark px error, score delta, embedding cosine; ONNX at the symmetric (device) and at the
                                   top-left (OpenCV-native) placement are both compared so the placement effect is separated from implementation differences
  analysis/margin_report.json  faces whose detector score is within --margin of a decision threshold (ours 0.25 decode, 0.60 quality gate, 0.90 OpenCV default)
  xt5_inputs/                  IDENTICAL model inputs for the later XT5 RKNN comparison (uint8-exact; same layout as make_synthetic_inputs.py but magic NPUFAC01):
                               npu_realface_inputs.bin, yunet_in.npz, sface_in.npz, input_index.json, npu_realface_inputs.sha256. THESE ARE BIOMETRIC PII (real faces).
  stage_b_report.json          summary, hashes of every output file, custody addendum.
The smoke test is functional: n = 2 people. It supports no accuracy claim and no threshold; it must never be used to set one."""
import argparse, datetime, hashlib, json, os, struct, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, "validation")); sys.path.insert(0, HERE)
import facelib, yunet_sface_host as H                       # noqa: E402
import prepare_smoke_dataset as PS                           # noqa: E402

THRESHOLDS = {"decode_0.25": 0.25, "quality_gate_0.60": 0.60, "opencv_default_0.90": 0.90}
MAGIC = b"NPUFAC01"


class Refused(Exception):
    def __init__(self, msg, code=2):
        super().__init__(msg); self.code = code


def sha256_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()


def gate(a):
    """Raises Refused. Reads the manifest JSON only; no image is decoded and no model opened before it returns."""
    syn_flag = bool(a.synthetic_selftest)
    try:
        m = json.load(open(a.manifest))
    except Exception as e:
        raise Refused(f"cannot read manifest: {e}")
    probs = PS.validate(m, a.images, a.out, syn_flag)
    if probs:
        raise Refused("manifest / handling rules not met:\n  - " + "\n  - ".join(probs))
    out = os.path.realpath(a.out)
    if out == ROOT or out.startswith(ROOT + os.sep):
        raise Refused("OUT_DIR is inside the repository: biometric / PII output must live in the access-controlled storage_path of the manifest")
    sp = (m.get("approval") or {}).get("storage_path")
    if not syn_flag and sp and not (out == os.path.realpath(sp) or out.startswith(os.path.realpath(sp) + os.sep)):
        raise Refused(f"OUT_DIR must be inside the approved storage_path of the manifest ({sp})")
    if os.path.exists(out) and os.listdir(out):
        raise Refused("OUT_DIR exists and is not empty")
    try:
        ap = H.ModelApprovals(a.approvals, realface=not syn_flag)
        for path in (a.yunet, a.sface):
            if syn_flag:
                continue                                           # self-test: models are opened with smoke_nonface (watermarked), never for real faces
            ap.require(path)
    except H.ApprovalError as e:
        raise Refused(f"model approval: {e}", 3)
    return m, ap


def cosine(a, b):
    return float(np.dot(a, b))


def match_identity(box, gt_faces, min_iou=0.3):
    best, bi = None, min_iou
    for g in gt_faces:
        v = facelib.iou_xywh(box, g["box"])
        if v >= bi:
            best, bi = g, v
    return None if best is None else {"identity": best["identity"], "iou": round(bi, 3)}


def run(a, m, ap):
    import cv2
    syn = bool(m.get("synthetic"))
    os.makedirs(a.out, mode=0o700, exist_ok=True)
    fm, log = PS.prepare(m, a.images, a.out, [int(s) for s in a.sizes.split(",")], syn)
    for d in ("analysis", "crops", "xt5_inputs"):
        os.makedirs(os.path.join(a.out, d), mode=0o700, exist_ok=True)
    det_sym = H.YuNetOnnx(a.yunet, ap, smoke_nonface=syn, pad="symmetric", score_thr=0.05)
    det_tl = H.YuNetOnnx(a.yunet, ap, smoke_nonface=syn, pad="topleft", score_thr=0.05)
    emb = H.SFaceOnnx(a.sface, ap, smoke_nonface=syn)
    pipe = H.FacePipeline(det_sym, emb, quality={"min_report_score": 0.05})
    rep = {"models": {"detector": det_sym.identity, "embedder": emb.identity}, "detector_mode": det_sym.mode_tag(), "synthetic": syn, "frames": len(fm["items"])}
    if syn:
        rep["WATERMARK"] = PS.WATERMARK
    dets, vec, vlab, crops_idx = [], [], [], []
    yin, sin, yidx, sidx = [], [], [], []
    fr_img = {}
    for it in fm["items"]:
        img = cv2.imread(os.path.join(a.out, "frames", it["image"]), cv2.IMREAD_COLOR)[..., ::-1].copy()
        assert img.shape[:2] == (360, 640), "frames are 640x360"
        fr_img[it["image"]] = img
        g = H.yunet_geometry(640, 360, 640, 384, pad="symmetric")
        yin.append(np.rint(H.yunet_input_bgr(img, g)[0]).astype(np.uint8)); yidx.append({"frame": it["image"]})
        faces = pipe.analyze(img)
        rows = []
        for k, f in enumerate(faces):
            r = {"face": k, "box": f["box"], "score": round(f["score"], 4), "landmarks": f["landmarks"], "face_px": f["face_px"], "accepted": f["accepted"],
                 "reject_reason": f["reject_reason"], "gt": match_identity(f["box"], it.get("faces", []))}
            r["margin_flags"] = {n: abs(f["score"] - t) < a.margin for n, t in THRESHOLDS.items() if abs(f["score"] - t) < a.margin}
            al, why = H.align_face(img, f["landmarks"])
            if al is not None:
                cn = f"{os.path.splitext(it['image'])[0]}_f{k}.png"
                cv2.imwrite(os.path.join(a.out, "crops", cn), al[..., ::-1]); r["crop"] = cn
                sin.append(al.transpose(2, 0, 1).copy()); sidx.append({"frame": it["image"], "face": k, "accepted": f["accepted"]})
            if f["accepted"]:
                vec.append(f["embedding"]); vlab.append({"frame": it["image"], "face": k, "gt": r["gt"], "face_px": f["face_px"], "ad": it.get("ad")})
            rows.append(r)
        dets.append({"image": it["image"], "ad": it.get("ad"), "kind": it.get("kind"), "manifest_faces": len(it.get("faces", [])), "detected": rows,
                     "orientation_note": "gt = manifest annotation matched by box IoU >= 0.3 (None = no annotation)"})
    json.dump({"detector_mode": det_sym.mode_tag(), "frames": dets}, open(os.path.join(a.out, "analysis", "detections.json"), "w"), indent=1)
    rep["faces"] = {"frames_with_annotated_faces": sum(1 for d in dets if d["manifest_faces"]), "annotated": sum(d["manifest_faces"] for d in dets),
                    "detected_candidates": sum(len(d["detected"]) for d in dets), "accepted": len(vec),
                    "rejected": {}, "missed_annotated_faces": 0}
    for d in dets:
        for r in d["detected"]:
            if not r["accepted"]:
                rep["faces"]["rejected"][r["reject_reason"]] = rep["faces"]["rejected"].get(r["reject_reason"], 0) + 1
        miss = [1 for gt in next(i for i in fm["items"] if i["image"] == d["image"]).get("faces", []) if not any((x["gt"] or {}).get("identity") == gt["identity"] and facelib.iou_xywh(x["box"], gt["box"]) >= 0.3 for x in d["detected"])]
        rep["faces"]["missed_annotated_faces"] += len(miss)
    # ---- raw similarity
    V = np.array(vec, np.float32) if vec else np.zeros((0, emb.dim), np.float32)
    np.savez(os.path.join(a.out, "analysis", "embeddings.npz"), vectors=V, labels=np.array([json.dumps(l) for l in vlab]))
    same, diff = [], []
    for i in range(len(vec)):
        for j in range(i + 1, len(vec)):
            li, lj = vlab[i], vlab[j]
            if li["frame"] == lj["frame"] and li["face"] == lj["face"]:
                continue
            gi, gj = (li["gt"] or {}).get("identity"), (lj["gt"] or {}).get("identity")
            if gi is None or gj is None:
                continue
            row = {"a": [li["frame"], li["face"]], "b": [lj["frame"], lj["face"]], "cosine": round(cosine(V[i], V[j]), 4), "face_px": [li["face_px"], lj["face_px"]], "ads": [li["ad"], lj["ad"]]}
            (same if gi == gj else diff).append(row)

    def summ(rows):
        c = [r["cosine"] for r in rows]
        return {"n": len(c), "min": min(c), "median": float(np.median(c)), "max": max(c)} if c else {"n": 0, "status": "NOT_EXERCISED"}
    ranks = []
    for i in range(len(vec)):
        gi = (vlab[i]["gt"] or {}).get("identity")
        if gi is None:
            continue
        cand = [(cosine(V[i], V[j]), (vlab[j]["gt"] or {}).get("identity")) for j in range(len(vec)) if j != i and vlab[j]["frame"] != vlab[i]["frame"] and vlab[j]["gt"]]
        cand.sort(key=lambda t: -t[0])
        r = next((k + 1 for k, (_, idn) in enumerate(cand) if idn == gi), None)
        ranks.append({"probe": [vlab[i]["frame"], vlab[i]["face"]], "identity_pseudonym": gi, "gallery_size": len(cand), "rank_of_first_same_person": r, "top1_cosine": round(cand[0][0], 4) if cand else None})
    sim = {"same_person": summ(same), "different_person": summ(diff), "same_pairs": same, "different_pairs": diff, "probe_ranks": ranks,
           "SCOPE": "functional smoke test, n = 2 people: raw cosine only; no threshold, no match labels, no accuracy claim"}
    json.dump(sim, open(os.path.join(a.out, "analysis", "similarity.json"), "w"), indent=1)
    rep["similarity"] = {"same_person": sim["same_person"], "different_person": sim["different_person"]}
    # ---- margin report
    near = [{"image": d["image"], "face": r["face"], "score": r["score"], "flags": r["margin_flags"], "accepted": r["accepted"], "face_px": r["face_px"]} for d in dets for r in d["detected"] if r["margin_flags"]]
    json.dump({"margin": a.margin, "thresholds": THRESHOLDS, "near_threshold_faces": near, "count": len(near),
               "note": "XT5 real-face test should exercise these (and create more by controlled downscale/blur/pose) so obj/cls agreement is tested at the decision boundary"},
              open(os.path.join(a.out, "analysis", "margin_report.json"), "w"), indent=1)
    rep["near_threshold_faces"] = len(near)
    # ---- OpenCV reference
    rep["opencv_reference"] = opencv_reference(a, fr_img, fm["items"], det_sym, det_tl, emb)
    json.dump(rep["opencv_reference"], open(os.path.join(a.out, "analysis", "opencv_reference.json"), "w"), indent=1)
    # ---- XT5 inputs (uint8-exact, same layout as make_synthetic_inputs.py, magic NPUFAC01)
    X = os.path.join(a.out, "xt5_inputs")
    Y = np.stack(yin) if yin else np.zeros((0, 3, 384, 640), np.uint8)
    S = np.stack(sin) if sin else np.zeros((0, 3, 112, 112), np.uint8)
    with open(os.path.join(X, "npu_realface_inputs.bin"), "wb") as f:
        f.write(MAGIC + struct.pack("<II", len(Y), len(S)) + Y.tobytes() + S.tobytes())
    np.savez(os.path.join(X, "yunet_in.npz"), x=Y.astype(np.float32), src_w=640, src_h=360)
    np.savez(os.path.join(X, "sface_in.npz"), x=S.astype(np.float32))
    json.dump({"yunet": yidx, "sface": sidx, "yunet_layout": "uint8 NCHW BGR, 640x360 frame + symmetric 12 px zero bars in 640x384", "sface_layout": "uint8 NCHW RGB 112x112 aligned crops",
               "PII": "BIOMETRIC: derived from real faces; delete per custody_log.json; never copy outside the approved storage_path"}, open(os.path.join(X, "input_index.json"), "w"), indent=1)
    open(os.path.join(X, "npu_realface_inputs.sha256"), "w").write(sha256_file(os.path.join(X, "npu_realface_inputs.bin")) + "  npu_realface_inputs.bin\n")
    rep["xt5_inputs"] = {"yunet_tensors": int(len(Y)), "sface_tensors": int(len(S)), "dir": os.path.realpath(X), "PII": True}
    # ---- custody addendum + hashes
    files = []
    for root, _, fs in os.walk(a.out):
        for fn in sorted(fs):
            p = os.path.join(root, fn)
            if fn == "stage_b_report.json":
                continue
            os.chmod(p, 0o600)
            files.append({"path": os.path.relpath(p, a.out), "sha256": sha256_file(p), "bytes": os.path.getsize(p)})
    rep["output_files"] = files
    rep["custody"] = {"delete_by": (m.get("approval") or {}).get("delete_by"), "custodian": (m.get("approval") or {}).get("custodian"), "storage_path": os.path.realpath(a.out),
                      "note": "all outputs (frames, crops, embeddings, XT5 inputs, reports with per-face rows) are covered by the manifest retention and deletion rules"}
    json.dump(rep, open(os.path.join(a.out, "stage_b_report.json"), "w"), indent=1); os.chmod(os.path.join(a.out, "stage_b_report.json"), 0o600)
    return rep


def opencv_reference(a, fr_img, items, det_sym, det_tl, emb):
    import cv2
    res = {"opencv": cv2.__version__}
    try:
        cvd = cv2.FaceDetectorYN.create(a.yunet, "", (640, 360), 0.05, 0.3, 5000)
        cvr = cv2.FaceRecognizerSF.create(a.sface, "")
    except Exception as e:
        return {**res, "status": "UNAVAILABLE", "error": str(e)[:200]}
    try:
        return _opencv_reference(a, fr_img, items, det_sym, det_tl, emb, cvd, cvr, res)
    except Exception as e:
        return {**res, "status": "ERROR", "error": str(e)[:200]}


def _opencv_reference(a, fr_img, items, det_sym, det_tl, emb, cvd, cvr, res):
    import cv2
    nref = 0
    stat = {k: {"iou": [], "lm_px": [], "score_d": [], "missed": 0, "extra": 0} for k in ("onnx_symmetric_vs_opencv", "onnx_topleft_vs_opencv")}
    ecos = []
    for it in items:
        bgr = np.ascontiguousarray(fr_img[it["image"]][..., ::-1])
        cvd.setInputSize((640, 360)); _, cv_rows = cvd.detect(bgr)
        cv_faces = [] if cv_rows is None else [{"box": [float(x) for x in r[:4]], "lm": np.array(r[4:14]).reshape(5, 2), "score": float(r[14]), "row": r} for r in cv_rows]
        nref += len(cv_faces)
        for name, det in (("onnx_symmetric_vs_opencv", det_sym), ("onnx_topleft_vs_opencv", det_tl)):
            fs = det.detect(fr_img[it["image"]])
            used = set()
            for c in cv_faces:
                bj, bv = None, 0.3
                for j, f in enumerate(fs):
                    v = facelib.iou_xywh(c["box"], f["box"])
                    if j not in used and v >= bv:
                        bj, bv = j, v
                if bj is None:
                    stat[name]["missed"] += 1; continue
                used.add(bj); f = fs[bj]
                stat[name]["iou"].append(bv); stat[name]["score_d"].append(abs(c["score"] - f["score"]))
                stat[name]["lm_px"].append(float(np.max(np.linalg.norm(c["lm"] - np.array(f["landmarks"]), axis=1))))
            stat[name]["extra"] += len(fs) - len(used)
        for c in cv_faces:                                           # embedding agreement: OpenCV alignCrop+feature vs our aligned crop + ONNX
            try:
                v1 = cvr.feature(cvr.alignCrop(bgr, c["row"])).reshape(-1)
                al, _ = H.align_face(fr_img[it["image"]], c["lm"].tolist())
                if al is not None:
                    v2, _ = H.normalise_embedding(emb.embed(al), emb.dim)
                    if v2 is not None:
                        ecos.append(float(np.dot(v1 / np.linalg.norm(v1), v2)))
            except Exception:
                pass
    res["opencv_faces_total"] = nref
    if nref == 0:
        res["status"] = "NOT_EXERCISED"; res["note"] = "OpenCV detected no face at score >= 0.05: box / landmark / score / embedding agreement NOT EXERCISED"
        return res
    res["status"] = "MEASURED"
    for k, s in stat.items():
        res[k] = {"matched": len(s["iou"]), "missed": s["missed"], "extra": s["extra"], "box_iou_min": min(s["iou"]) if s["iou"] else None,
                  "landmark_err_px_max": max(s["lm_px"]) if s["lm_px"] else None, "score_abs_delta_max": max(s["score_d"]) if s["score_d"] else None}
    res["embedding_cosine_ours_vs_opencv"] = {"n": len(ecos), "min": min(ecos) if ecos else None}
    return res


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--manifest", required=True); ap.add_argument("--images", required=True); ap.add_argument("--out", required=True)
    ap.add_argument("--yunet", required=True); ap.add_argument("--sface", required=True); ap.add_argument("--approvals", required=True)
    ap.add_argument("--sizes", default="30,50,80,120"); ap.add_argument("--margin", type=float, default=0.05)
    ap.add_argument("--synthetic-selftest", action="store_true")
    a = ap.parse_args(argv)
    try:
        m, approvals = gate(a)
    except Refused as e:
        print("REFUSED: no image was decoded, no model was opened, nothing was written.\n" + str(e), file=sys.stderr)
        return e.code
    if a.synthetic_selftest:
        print("SELF-TEST MODE: " + PS.WATERMARK, file=sys.stderr)
    rep = run(a, m, approvals)
    print(json.dumps({k: rep[k] for k in ("faces", "similarity", "near_threshold_faces", "xt5_inputs")}, indent=1))
    print("wrote", os.path.join(a.out, "stage_b_report.json"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
