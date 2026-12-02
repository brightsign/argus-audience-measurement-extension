#!/usr/bin/env python3
"""RetinaFace detection and alignment quality on stored-resolution (640x360) frames: whole-frame letterbox versus native-scale tiles, RGB versus BGR input.

  detector_eval.py --onnx RetinaFace_mobile320.onnx --manifest M.json --images DIR [--modes whole,tiles] [--orders rgb,bgr] [--json OUT]
  detector_eval.py --onnx RetinaFace_mobile320.onnx --smoke           (synthetic NON-FACE frames: checks the pipeline runs, reports no accuracy)

Reference detector = the ONNX Rockchip's zoo converted into our shipped RKNN, run with onnxruntime on the host (facelib.RetinaOnnx; its decode is validated against the C++ code).
Per (mode, channel order) it reports, on the EVAL subset only: recall by face-size bucket (IoU >= 0.5), false positives per no-face frame, landmark error (NME, normalised by the
inter-ocular distance), alignment deviation from the ground-truth alignment (scale ratio, roll difference, eye-centre shift in the 112 px crop), inferences per frame, host latency.
It decides nothing: whole frame versus tiles and RGB versus BGR are chosen from these numbers by people, on approved media, never from synthetic data.
"""
import argparse, json, math, os, sys, time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import facelib, manifest_check


def evaluate(det_factory, orders, modes, items, img_loader, overlap=48):
    out = {}
    for order in orders:
        det = det_factory(order)
        for mode in modes:
            hit = {}; miss = {}; fp = 0; nofaces = 0; nme = []; adev = []; lat = []; infer0 = det.inferences; frames = 0
            for it in items:
                img = img_loader(it); frames += 1
                t0 = time.perf_counter(); dets = det.detect(img, mode=mode, overlap=overlap); lat.append((time.perf_counter() - t0) * 1000)
                used = set()
                for f in it.get("faces", []):
                    best, bi = 0.0, -1
                    for j, d in enumerate(dets):
                        if j in used: continue
                        v = facelib.iou_xywh(f["box"], d["box"])
                        if v > best: best, bi = v, j
                    bk = f.get("bucket", "?")
                    if best >= 0.5:
                        used.add(bi); hit[bk] = hit.get(bk, 0) + 1
                        gl = np.array(f["landmarks"], float); dl = np.array(dets[bi]["landmarks"], float); eye = np.linalg.norm(gl[0] - gl[1])
                        if eye > 1:
                            nme.append(float(np.linalg.norm(gl - dl, axis=1).mean() / eye))
                            Mg, Md = facelib.umeyama(gl), facelib.umeyama(dl)
                            adev.append({"scale_ratio": float(math.hypot(*Md[:, 0]) / math.hypot(*Mg[:, 0])), "roll_diff_deg": float(math.degrees(math.atan2(Md[1, 0], Md[0, 0]) - math.atan2(Mg[1, 0], Mg[0, 0]))),
                                         "eye_centre_shift_px": float(np.linalg.norm((Md[:, :2] @ ((gl[0] + gl[1]) / 2) + Md[:, 2]) - (Mg[:, :2] @ ((gl[0] + gl[1]) / 2) + Mg[:, 2])))})
                    else:
                        miss[bk] = miss.get(bk, 0) + 1
                fp += len(dets) - len(used)
                if not it.get("faces"): nofaces += 1
            buckets = {b: {"found": hit.get(b, 0), "missed": miss.get(b, 0), "recall": hit.get(b, 0) / max(1, hit.get(b, 0) + miss.get(b, 0))} for b in sorted(set(hit) | set(miss))}
            out[f"{mode}/{order}"] = {"frames": frames, "recall_by_bucket": buckets, "false_positives_total": fp, "no_face_frames": nofaces, "landmark_nme_mean": float(np.mean(nme)) if nme else None,
                                      "alignment_deviation_mean": {k: float(np.mean([abs(a[k]) if k != "scale_ratio" else a[k] for a in adev])) for k in ("scale_ratio", "roll_diff_deg", "eye_centre_shift_px")} if adev else None,
                                      "inferences_per_frame": (det.inferences - infer0) / max(1, frames), "host_latency_ms_p50": float(np.percentile(lat, 50)), "host_latency_ms_p95": float(np.percentile(lat, 95))}
            det.inferences = infer0 + (det.inferences - infer0)
    return out


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--onnx", required=True); ap.add_argument("--manifest"); ap.add_argument("--images"); ap.add_argument("--modes", default="whole,tiles"); ap.add_argument("--orders", default="rgb,bgr")
    ap.add_argument("--overlap", type=int, default=48); ap.add_argument("--json"); ap.add_argument("--smoke", action="store_true"); a = ap.parse_args()
    modes, orders = a.modes.split(","), a.orders.split(",")
    factory = lambda order: facelib.RetinaOnnx(a.onnx, channel_order=order)
    if a.smoke:
        rng = np.random.default_rng(5); yy, xx = np.mgrid[0:360, 0:640]
        frames = [{"id": i, "faces": []} for i in range(4)]
        imgs = {i: np.stack([(xx * (i + 1)) % 256, (yy * 3 + i * 40) % 256, ((xx // 8 + yy // 8) % 2) * 180 + rng.integers(0, 40, (360, 640))], -1).astype(np.uint8) for i in range(4)}
        r = evaluate(factory, orders, modes, frames, lambda it: imgs[it["id"]], a.overlap)
        for k, v in r.items(): print(f"{k}: {v['inferences_per_frame']:.0f} inference(s)/frame, false positives {v['false_positives_total']} over {v['frames']} synthetic non-face frames, host p50 {v['host_latency_ms_p50']:.0f} ms")
        ok = all(v["inferences_per_frame"] == (1 if k.startswith("whole") else 6) for k, v in r.items())
        print("SMOKE", "PASS" if ok else "FAIL", "(pipeline executes; no accuracy is reported: the frames contain no face)"); sys.exit(0 if ok else 1)
    if not (a.manifest and a.images): ap.error("--manifest and --images are required (or --smoke)")
    m = json.load(open(a.manifest)); bad = [c for c in manifest_check.check(m) if c["required"] and not c["pass"]]
    if bad:
        print("NOT ELIGIBLE: the manifest does not meet docs/FACE_TEST_MEDIA_REQUIREMENTS.md; no detection figure is reported."); [print("  FAIL", c["check"]) for c in bad]; sys.exit(2)
    import cv2
    items = [it for it in m["items"] if it.get("subset") == "eval"]
    load = lambda it: cv2.cvtColor(cv2.imread(os.path.join(a.images, it["image"])), cv2.COLOR_BGR2RGB)
    r = evaluate(factory, orders, modes, items, load, a.overlap); print(json.dumps(r, indent=1))
    if a.json: json.dump(r, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()
