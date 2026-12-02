#!/usr/bin/env python3
"""Host reference face pipeline (YuNet + SFace over ONNX Runtime): image -> faces -> landmarks -> alignment -> embedding -> cosine ranking.  HOST ONLY, no network, no player.

  host_face_pipeline.py analyze --yunet Y.onnx --sface S.onnx --approvals approvals.json IMG [IMG ...] [--out result.json] [--dump-embeddings emb.npz]
  host_face_pipeline.py rank    --yunet Y.onnx --sface S.onnx --approvals approvals.json --query IMG[:FACE_INDEX] --gallery IMG [IMG ...] [--top 10] [--out result.json]
  host_face_pipeline.py smoke   --yunet Y.onnx | --sface S.onnx  --smoke-test-nonface [--kinds noise,gradient,solid,checker] [--count 20] [--out result.json]

GATES
  * analyze / rank load a model ONLY if approvals.json names its exact SHA-256 with an approver, reference, date and 'host_evaluation' scope (yunet_sface_host.ModelApprovals).
    Without that the command stops with exit code 3 and reads no image.
  * smoke needs --smoke-test-nonface, accepts NO image files (generated noise / gradient / solid / checker arrays only), prints a NON-BIOMETRIC watermark and records no identity data.
Output is raw cosine scores ranked high to low; NO identity threshold is applied anywhere (a threshold is calibrated on the dev split of approved media: validation/retrieval_eval.py).
"""
import argparse, json, os, sys, time
import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "validation"))
import yunet_sface_host as H


def _load(a, smoke):
    ap = H.ModelApprovals(getattr(a, "approvals", None), realface=not smoke)
    det = H.YuNetOnnx(a.yunet, ap, smoke_nonface=smoke) if getattr(a, "yunet", None) else None
    emb = H.SFaceOnnx(a.sface, ap, smoke_nonface=smoke) if getattr(a, "sface", None) else None
    return det, emb


def _public(faces):
    return [{k: v for k, v in f.items() if k != "embedding"} for f in faces]


def cmd_analyze(a):
    det, emb = _load(a, False)
    pipe = H.FacePipeline(det, emb)
    res = {"models": {"detector": det.identity, "embedder": emb.identity}, "detector_mode": det.mode_tag(), "images": []}
    dump = {"vectors": [], "image": [], "face": []}
    for p in a.images:
        t0 = time.perf_counter(); faces = pipe.analyze(H.read_image_rgb(p))
        res["images"].append({"image": p, "faces": _public(faces), "accepted": sum(f["accepted"] for f in faces), "rejected": [f["reject_reason"] for f in faces if not f["accepted"]],
                              "detector_rejections": det.last_rejected, "ms": round((time.perf_counter() - t0) * 1000, 1)})
        for i, f in enumerate(faces):
            if f["accepted"]:
                dump["vectors"].append(f["embedding"]); dump["image"].append(p); dump["face"].append(i)
    if a.dump_embeddings and dump["vectors"]:
        np.savez(a.dump_embeddings, vectors=np.array(dump["vectors"], np.float32), image=np.array(dump["image"]), face=np.array(dump["face"]))
    return res


def cmd_rank(a):
    det, emb = _load(a, False)
    pipe = H.FacePipeline(det, emb)
    qpath, _, qi = a.query.partition(":")
    qf = pipe.analyze(H.read_image_rgb(qpath)); qidx = int(qi) if qi else 0
    if qidx >= len(qf) or not qf[qidx]["accepted"]:
        return {"error": "query face unavailable", "query_faces": _public(qf)}
    q = qf[qidx]["embedding"]; rows = []; rejected = []
    for p in a.gallery:
        for i, f in enumerate(pipe.analyze(H.read_image_rgb(p))):
            if f["accepted"]:
                rows.append({"image": p, "face": i, "box": f["box"], "cosine": float(np.dot(q, f["embedding"])), "detector_score": f["score"]})
            else:
                rejected.append({"image": p, "face": i, "reason": f["reject_reason"], "detail": f["reject_detail"]})
    rows.sort(key=lambda r: -r["cosine"])
    return {"models": {"detector": det.identity, "embedder": emb.identity}, "query": {"image": qpath, "face": qidx, "box": qf[qidx]["box"]},
            "ranked": rows[: a.top], "gallery_faces": len(rows), "rejected_faces": rejected, "note": "raw cosine similarity; no identity threshold applied"}


def _pct(v, p):
    return round(float(np.percentile(v, p)), 3)


def cmd_smoke(a):
    if not a.smoke_test_nonface:
        raise SystemExit("smoke needs --smoke-test-nonface (generated non-face inputs only)")
    det, emb = _load(a, True)
    res = {"WATERMARK": H.SMOKE_WATERMARK, "host_provider": "CPUExecutionProvider"}
    kinds = a.kinds.split(","); lat = {"detector": [], "embedder": []}
    if det:
        found = 0
        res["detector"] = {"identity": det.identity, "input": {"name": det.in_name, "shape": det.in_shape, "dtype": det.s.get_inputs()[0].type},
                           "outputs": [{"name": o.name, "shape": o.shape, "dtype": o.type} for o in det.s.get_outputs()], "mode": det.mode_tag()}
        for n in range(a.count + 1):                  # first round discarded as warm-up
            for k in kinds:
                found += len(det.detect(H.synthetic_nonface(k, 640, 360, n)))
                if n:
                    lat["detector"].append(det.last_ms)
        res["detector"]["detections_on_nonface_inputs"] = found
    if emb:
        res["embedder"] = {"identity": emb.identity, "input": {"name": emb.in_name, "shape": emb.in_shape, "dtype": emb.s.get_inputs()[0].type},
                           "output": {"name": emb.out_name, "shape": emb.out_shape, "dtype": emb.s.get_outputs()[0].type}, "dim": emb.dim}
        norms = []
        for n in range(a.count + 1):
            for k in kinds:
                v = emb.embed(H.synthetic_nonface(k, 112, 112, n)); norms.append(float(np.linalg.norm(v)))
                if n:
                    lat["embedder"].append(emb.last_ms)
        res["embedder"]["raw_norm_min_max"] = [round(min(norms), 3), round(max(norms), 3)]
    for k, v in lat.items():
        if v:
            res[k + "_latency_ms"] = {"n": len(v), "p50": _pct(v, 50), "p95": _pct(v, 95), "max": round(max(v), 3)}
    with open("/proc/self/status") as f:
        st = dict(line.split(":", 1) for line in f if ":" in line)
    res["peak_rss_mb"] = round(int(st["VmHWM"].split()[0]) / 1024, 1)
    res["rss_end_mb"] = round(int(st["VmRSS"].split()[0]) / 1024, 1)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("analyze", "rank", "smoke"):
        p = sub.add_parser(name); p.add_argument("--yunet"); p.add_argument("--sface"); p.add_argument("--out")
        if name != "smoke":
            p.add_argument("--approvals", required=True)
        if name == "analyze":
            p.add_argument("images", nargs="+"); p.add_argument("--dump-embeddings")
        if name == "rank":
            p.add_argument("--query", required=True); p.add_argument("--gallery", nargs="+", required=True); p.add_argument("--top", type=int, default=10)
        if name == "smoke":
            p.add_argument("--smoke-test-nonface", action="store_true"); p.add_argument("--kinds", default="noise,gradient,solid,checker"); p.add_argument("--count", type=int, default=20)
    a = ap.parse_args()
    try:
        res = {"analyze": cmd_analyze, "rank": cmd_rank, "smoke": cmd_smoke}[a.cmd](a)
    except H.ApprovalError as e:
        print("REFUSED (approval gate):", e, file=sys.stderr); sys.exit(3)
    s = json.dumps(res, indent=1, default=str); print(s)
    if a.out:
        open(a.out, "w").write(s)


if __name__ == "__main__":
    main()
