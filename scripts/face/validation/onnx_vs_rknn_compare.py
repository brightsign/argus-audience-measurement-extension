#!/usr/bin/env python3
"""ONNX Runtime (FP32 reference) versus RKNN FP16 numerical comparison for a face-embedding model, plus preservation of the pairwise similarity structure.

  # host: convert in-process with rknn-toolkit2 2.3.0 (run in the rknn venv) and run the x86 simulator
  onnx_vs_rknn_compare.py --onnx MODEL.onnx --build-fp16 --synthetic 64 --work DIR [--json OUT]
  onnx_vs_rknn_compare.py --onnx MODEL.onnx --build-fp16 --crops CROPS.npz --manifest M.json --work DIR
  # hardware: compare outputs dumped by the player runner (float32 .npy, one row per input, same order) with ONNX
  onnx_vs_rknn_compare.py --onnx MODEL.onnx --rknn-dump outputs.npy --crops CROPS.npz --manifest M.json

Inputs are aligned 112x112 RGB crops (uint8). The synthetic mode uses random patterns (no face). Real crops need an eligible manifest (manifest_check) and are used ONLY on the host.
This script converts a model only when --build-fp16 is given, and the caller must have the licence clearance for that model: it prints a reminder and refuses unless --licence-cleared is passed.

Reported (no pass/fail threshold is imposed here; suggested review criteria are in docs/FACE_VALIDATION_PROCEDURES.md):
  per-sample cosine(ONNX, RKNN), max |difference|, relative L2 error; and the pairwise cosine matrices of ONNX versus RKNN (max |difference|, rank preservation of every sample's nearest neighbours).
"""
import argparse, json, os, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def stats(ref, got):
    cs = np.sum(ref * got, 1) / (np.linalg.norm(ref, axis=1) * np.linalg.norm(got, axis=1))
    rel = np.linalg.norm(ref - got, axis=1) / np.linalg.norm(ref, axis=1)
    n = lambda v: v / np.linalg.norm(v, axis=1, keepdims=True)
    Sr, Sg = n(ref) @ n(ref).T, n(got) @ n(got).T
    nn_ref = np.argsort(-np.where(np.eye(len(ref)) > 0, -2, Sr), 1)[:, :3]; nn_got = np.argsort(-np.where(np.eye(len(ref)) > 0, -2, Sg), 1)[:, :3]
    return {"samples": int(len(ref)), "cosine_min": float(cs.min()), "cosine_mean": float(cs.mean()), "max_abs_diff": float(np.abs(ref - got).max()), "rel_l2_max": float(rel.max()),
            "pairwise_cosine_max_abs_diff": float(np.abs(Sr - Sg).max()) if len(ref) > 1 else None, "nearest_neighbour_top1_preserved": float((nn_ref[:, 0] == nn_got[:, 0]).mean()) if len(ref) > 2 else None}


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--onnx", required=True); ap.add_argument("--build-fp16", action="store_true"); ap.add_argument("--rknn-dump"); ap.add_argument("--crops"); ap.add_argument("--manifest")
    ap.add_argument("--synthetic", type=int); ap.add_argument("--work", default="."); ap.add_argument("--json"); ap.add_argument("--licence-cleared", action="store_true"); ap.add_argument("--target", default="rk3588"); a = ap.parse_args()
    import onnxruntime as ort
    if a.crops:
        import manifest_check
        bad = [c for c in manifest_check.check(json.load(open(a.manifest))) if c["required"] and not c["pass"]] if a.manifest else [{"check": "manifest required with --crops"}]
        if bad: print("NOT ELIGIBLE: real crops need an eligible approved manifest"); sys.exit(2)
        crops = np.load(a.crops, allow_pickle=False)["crops"]
    else:
        rng = np.random.default_rng(3); n = a.synthetic or 32; crops = rng.integers(0, 256, (n, 112, 112, 3)).astype(np.uint8)
    sess = ort.InferenceSession(a.onnx, providers=["CPUExecutionProvider"]); nm = sess.get_inputs()[0].name
    ref = np.concatenate([sess.run(None, {nm: c.transpose(2, 0, 1)[None].astype(np.float32)})[0] for c in crops]).astype(np.float64)
    res = {"onnx": os.path.basename(a.onnx), "inputs": "synthetic random patterns (no face)" if not a.crops else "approved aligned crops (host only)"}
    if a.rknn_dump:
        got = np.load(a.rknn_dump).reshape(len(crops), -1).astype(np.float64); res["mode"] = "rknn output dump (hardware)"
    elif a.build_fp16:
        if not a.licence_cleared:
            print("REFUSED: converting a third-party model needs the licence review to be approved (docs/FACE_MODELS_COMPLIANCE.md). Re-run with --licence-cleared once it is."); sys.exit(3)
        from rknn.api import RKNN
        r = RKNN(verbose=False); r.config(mean_values=[[0, 0, 0]], std_values=[[1, 1, 1]], target_platform=a.target, optimization_level=3)
        if r.load_onnx(model=a.onnx, inputs=[nm], input_size_list=[[1, 3, 112, 112]]) != 0 or r.build(do_quantization=False) != 0: print("conversion failed"); sys.exit(1)
        os.makedirs(a.work, exist_ok=True); out = os.path.join(a.work, "model_fp16.rknn"); r.export_rknn(out); res["rknn_bytes"] = os.path.getsize(out)
        import hashlib; res["rknn_sha256"] = hashlib.sha256(open(out, "rb").read()).hexdigest()
        if r.init_runtime() != 0: print("simulator init failed"); sys.exit(1)
        got = np.concatenate([np.asarray(r.inference(inputs=[c[None]], data_format="nhwc")[0]).reshape(1, -1) for c in crops]).astype(np.float64); r.release(); res["mode"] = "x86 simulator (FP16)"
    else:
        ap.error("--build-fp16 or --rknn-dump is required")
    res.update(stats(ref, got)); print(json.dumps(res, indent=1))
    if a.json: json.dump(res, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()
