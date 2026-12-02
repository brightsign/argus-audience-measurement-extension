#!/usr/bin/env python3
"""Convert an APPROVED face-embedding ONNX model to a FP16 RKNN file for the RK3588 (reproducible, hash-pinned, refuses by default).

  convert_face_model_rknn.py --onnx MODEL.onnx --expect-sha256 HEX --out OUT.rknn --confirm-cleared "<approval reference>"  [--target rk3588]

Refuses (exit 2) unless --confirm-cleared carries a non-empty approval reference (the written model-use decision, docs/FACE_SEARCH_REAL_MODEL_PLAN.md section 9) and
refuses (exit 3) unless the SHA-256 of the ONNX file equals --expect-sha256. NEVER run it on the quarantined SFace weights before that approval exists.
Settings follow from the SFace graph (docs/FACE_SEARCH_MODELS.md section 2): the graph normalises itself (Sub 127.5, Mul 1/128), so mean=0 / std=1 and raw 0..255 RGB uint8 input;
FP16, no quantisation (INT8 needs approved calibration data). Run it in the rknn venv (rknn-toolkit2 2.3.0 = the player's librknnrt 2.3.0).
Writes OUT.rknn plus OUT.rknn.provenance.json (toolkit version, input/output SHA-256, settings, approval reference, UTC time). Nothing leaves --out's directory.
"""
import argparse, datetime, hashlib, json, os, sys

ap = argparse.ArgumentParser()
ap.add_argument("--onnx", required=True); ap.add_argument("--expect-sha256", required=True); ap.add_argument("--out", required=True)
ap.add_argument("--confirm-cleared", default=""); ap.add_argument("--target", default="rk3588")
ap.add_argument("--model-kind", choices=["sface", "yunet"], default="sface"); ap.add_argument("--approvals", default="", help="approvals.json; record for this SHA-256 must include scope rknn_conversion_evaluation")
ap.add_argument("--input-hw", default="384,640", help="yunet fixed input H,W")
a = ap.parse_args()

if not a.confirm_cleared.strip():
    sys.stderr.write("refused: --confirm-cleared needs the reference of the written model-use approval; none given, nothing was read or converted\n"); sys.exit(2)
h = hashlib.sha256()
with open(a.onnx, "rb") as f:
    for chunk in iter(lambda: f.read(1 << 20), b""): h.update(chunk)
if h.hexdigest().lower() != a.expect_sha256.strip().lower():
    sys.stderr.write(f"refused: ONNX sha256 {h.hexdigest()} != expected {a.expect_sha256}; nothing converted\n"); sys.exit(3)

if a.approvals:
    rec = [r for r in json.load(open(a.approvals)).get("approvals", []) if str(r.get("sha256", "")).lower() == h.hexdigest()]
    if not rec or "rknn_conversion_evaluation" not in rec[0].get("scope", []) or not all(str(rec[0].get(k, "")).strip() for k in ("approved_by", "reference", "date")):
        sys.stderr.write("refused: approvals.json has no complete record with scope rknn_conversion_evaluation for this SHA-256\n"); sys.exit(4)

from rknn.api import RKNN   # imported only after all gates
r = RKNN(verbose=False)
r.config(mean_values=[[0, 0, 0]], std_values=[[1, 1, 1]], target_platform=a.target, optimization_level=3)
if a.model_kind == "yunet":
    H, W = [int(v) for v in a.input_hw.split(",")]
    ok = r.load_onnx(model=a.onnx, inputs=["input"], input_size_list=[[1, 3, H, W]])
else:
    ok = r.load_onnx(model=a.onnx)
if ok != 0: sys.exit("load_onnx failed")
if r.build(do_quantization=False) != 0: sys.exit("build failed")
if r.export_rknn(a.out) != 0: sys.exit("export_rknn failed")
r.release()
oh = hashlib.sha256(open(a.out, "rb").read()).hexdigest()
try:
    import importlib.metadata as md; tk = md.version("rknn-toolkit2")
except Exception:
    tk = "unknown"
prov = {"onnx_sha256": h.hexdigest(), "rknn_sha256": oh, "rknn_bytes": os.path.getsize(a.out), "target": a.target, "toolkit": tk, "quantization": "none (FP16)",
        "model_kind": a.model_kind, "input_hw": a.input_hw if a.model_kind == "yunet" else "112,112", "mean_std": "0/1 (graph normalises for sface; yunet raw BGR 0..255)", "approval_reference": a.confirm_cleared, "utc": datetime.datetime.now(datetime.timezone.utc).isoformat()}
json.dump(prov, open(a.out + ".provenance.json", "w"), indent=1)
print("wrote", a.out, "sha256", oh)
