#!/usr/bin/env python3
"""Compares the raw outputs dumped by `face_npu_smoke --synthetic` on the XT5 (exported .rknn, device librknnrt) with ONNX Runtime on the IDENTICAL generated tensors.

  compare_device_dump.py --yunet-onnx Y.onnx --sface-onnx S.onnx --inputs-dir DIR --dump npu_synth_outputs.npz [--json OUT] [--report device_report.json]

DIR = the directory written by make_synthetic_inputs.py (yunet_in.npz, sface_in.npz). The dump holds one array per ONNX output NAME (cls_8 ... kps_32, fc1), first axis = tensor index; the names are
mapped explicitly, never by position. Reuses compare_onnx_rknn.py unchanged: raw output cosine >= 0.999, SFace embedding cosine >= 0.999, pairwise similarity |delta| <= 0.02, Kendall tau, nearest
neighbours, every value finite, YuNet decoded boxes/landmarks (none expected on non-face input). PROVISIONAL engineering criteria (owner decision 2026-11-27), not accuracy claims.
Exit 0 only when both models pass. Loads the ONNX files only when the caller names them; refuses a dump with missing/extra/misshaped arrays."""
import argparse, json, os, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import compare_onnx_rknn as C

YN = [f"{k}_{s}" for k in ("cls", "obj", "bbox", "kps") for s in (8, 16, 32)]


def compare(ry, rs, got, yin, sin):
    """ry/rs: ONNX output dicts for the YuNet / SFace inputs; got: dump arrays by name. Returns the result dict (pure function, unit-tested)."""
    miss = [n for n in YN + ["fc1"] if n not in got]; extra = [n for n in got if n not in YN + ["fc1"]]
    if miss or extra: raise SystemExit(f"dump arrays do not match the expected names: missing {miss}, extra {extra}")
    for n in YN:
        if got[n].shape != np.asarray(ry[n]).shape: raise SystemExit(f"{n}: device shape {got[n].shape} != ONNX shape {np.asarray(ry[n]).shape}")
    ref_fc1 = rs["fc1"] if "fc1" in rs else rs[sorted(rs)[0]]
    if got["fc1"].shape != np.asarray(ref_fc1).shape: raise SystemExit(f"fc1: device shape {got['fc1'].shape} != ONNX shape {np.asarray(ref_fc1).shape}")
    out = {"criteria": "provisional (owner decision 2026-11-27)", "thresholds": C.THRESHOLDS}
    out["yunet"] = C.yunet_compare(ry, {n: got[n] for n in YN}, [(int(yin["src_w"]), int(yin["src_h"]))] * len(yin["x"]), 640, 384, pad="symmetric")
    out["sface"] = C.sface_compare(ref_fc1, got["fc1"])
    out["all_finite"] = bool(all(np.isfinite(got[n]).all() for n in got))
    out["pass"] = bool(out["yunet"].get("ok") and out["sface"].get("ok") and out["all_finite"])
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--yunet-onnx", required=True); ap.add_argument("--sface-onnx", required=True); ap.add_argument("--inputs-dir", required=True)
    ap.add_argument("--dump", required=True); ap.add_argument("--json"); ap.add_argument("--report", help="the device report.json, only to copy latency/resources into the combined result")
    a = ap.parse_args(argv)
    z = np.load(a.dump); got = {k: z[k] for k in z.files}
    yin = np.load(os.path.join(a.inputs_dir, "yunet_in.npz")); sin = np.load(os.path.join(a.inputs_dir, "sface_in.npz"))
    out = compare(C.run_onnx(a.yunet_onnx, yin["x"]), C.run_onnx(a.sface_onnx, sin["x"]), got, yin, sin)
    if a.report and os.path.exists(a.report):
        d = json.load(open(a.report)); r = d.get("run", {})
        out["device"] = {"result": d.get("result"), "yunet_latency": r.get("yunet", {}).get("wall_latency"), "sface_latency": r.get("sface", {}).get("wall_latency"), "load_ms": d.get("load_ms"), "unload_ms": d.get("unload_ms"), "cpu": d.get("cpu")}
    txt = json.dumps(out, indent=1, default=float)
    if a.json: open(a.json, "w").write(txt)
    print(txt)
    return 0 if out["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
