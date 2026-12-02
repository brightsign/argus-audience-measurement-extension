#!/usr/bin/env python3
"""Toolchain check for the YuNet detector graph WITHOUT converting any third-party weights (same idea as rknn_standin_check.py for SFace).

  rknn_standin_check_yunet.py --graph-from face_detection_yunet_2023mar.onnx --work DIR [--target rk3588]     (run in the rknn venv: rknn-toolkit2 2.3.0 = player librknnrt 2.3.0)

Copies only the GRAPH STRUCTURE (operators, shapes) of the model and fills every weight with deterministic RANDOM values, converts that stand-in to FP16 for rk3588, runs the x86 simulator
and ONNX Runtime on identical random inputs and compares the twelve output tensors (compare_onnx_rknn.tensor_stats). No pretrained value is read into the stand-in; it says nothing about the
accuracy of the real weights (not converted: awaiting approval). Input fixed at 640x640 (RKNN needs static shapes; a dynamic graph is given this size)."""
import argparse, json, os, sys
import numpy as np
import onnx
from onnx import numpy_helper

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
ap = argparse.ArgumentParser(); ap.add_argument("--graph-from", required=True); ap.add_argument("--work", required=True); ap.add_argument("--target", default="rk3588"); ap.add_argument("--json"); ap.add_argument("--input-max", type=float, default=255.0)
a = ap.parse_args(); os.makedirs(a.work, exist_ok=True)
INPUT_MAX = a.input_max
m = onnx.load(a.graph_from); rng = np.random.default_rng(20261126)
kinds = {}
for n in m.graph.node:
    for idx, x in enumerate(n.input):
        kinds.setdefault(x, (n.op_type, idx))
new = []
for t in m.graph.initializer:
    arr = numpy_helper.to_array(t); op, idx = kinds.get(t.name, ("?", 0))
    if arr.dtype.kind != "f":
        v = arr                                               # shape / index constants of Reshape, Resize etc. are structure, not weights
    elif op == "Conv" and idx == 1:
        v = rng.normal(0, np.sqrt(2.0 / int(np.prod(arr.shape[1:]))), arr.shape).astype(arr.dtype)
    elif op == "Conv":
        v = rng.normal(0, 0.05, arr.shape).astype(arr.dtype)
    else:
        v = arr                                               # e.g. Resize scales: graph structure, kept
    new.append(numpy_helper.from_array(np.ascontiguousarray(v), t.name))
del m.graph.initializer[:]; m.graph.initializer.extend(new)
names = {i.name for i in m.graph.initializer}
keep = [i for i in m.graph.input if i.name not in names]; del m.graph.input[:]; m.graph.input.extend(keep)
inp = m.graph.input[0]
for d, v in zip(inp.type.tensor_type.shape.dim, (1, 3, 640, 640)):     # fix a symbolic shape (2026may) to 640x640
    d.ClearField("dim_param"); d.dim_value = v
for o in m.graph.output:
    for d in o.type.tensor_type.shape.dim:
        if d.dim_param:
            d.ClearField("dim_param")
m.doc_string = "STAND-IN: structure of a third-party model with RANDOM weights"
sp = os.path.join(a.work, "yunet_standin_random.onnx"); onnx.save(m, sp)
import onnxruntime as ort
so = ort.SessionOptions(); so.log_severity_level = 3
s = ort.InferenceSession(sp, so, providers=["CPUExecutionProvider"]); iname = s.get_inputs()[0].name; onames = [o.name for o in s.get_outputs()]
xs = [rng.uniform(0, INPUT_MAX, (1, 3, 640, 640)).astype(np.float32) for _ in range(3)]
runs = [s.run(onames, {iname: x}) for x in xs]
ref = {n: np.concatenate([r_[i] for r_ in runs], 0) for i, n in enumerate(onames)}
from rknn.api import RKNN
r = RKNN(verbose=False)
# YuNet takes BGR 0..255 raw, no mean/std (the feeder supplies BGR; see docs/FACE_RKNN_CONVERSION_READINESS.md)
r.config(mean_values=[[0, 0, 0]], std_values=[[1, 1, 1]], target_platform=a.target, optimization_level=3)
res = {"standin": sp, "input_name": iname, "outputs": onames}
if r.load_onnx(model=sp, inputs=[iname], input_size_list=[[1, 3, 640, 640]]) != 0:
    res["error"] = "load_onnx failed"; print(json.dumps(res)); sys.exit(1)
if r.build(do_quantization=False) != 0:
    res["error"] = "build failed"; print(json.dumps(res)); sys.exit(1)
rk = os.path.join(a.work, "yunet_standin_fp16.rknn"); r.export_rknn(rk); res["rknn_bytes"] = os.path.getsize(rk)
if r.init_runtime() != 0:
    res["error"] = "simulator init failed"; print(json.dumps(res)); sys.exit(1)
got = {n: [] for n in onames}
for x in xs:
    out = r.inference(inputs=[np.ascontiguousarray(x.transpose(0, 2, 3, 1))], data_format=["nhwc"])
    res.setdefault("rknn_output_shapes", [list(np.asarray(o).shape) for o in out])
    for n, o in zip(onames, out):
        got[n].append(np.asarray(o))
r.release()
import compare_onnx_rknn as C
res["onnx_output_shapes"] = {n: list(v.shape) for n, v in ref.items()}
res["tensors"] = {}
res["onnx_finite"] = all(bool(np.isfinite(v).all()) for v in ref.values())
res["onnx_abs_max"] = float(max(np.abs(v).max() for v in ref.values()))
res["rknn_finite"] = all(bool(np.isfinite(np.concatenate(g, 0)).all()) for g in got.values())
for n in onames:
    g = np.concatenate(got[n], 0).reshape(ref[n].shape)
    res["tensors"][n] = C.tensor_stats(ref[n], g)
res["all_tensor_cosine_ok"] = all(t.get("ok") for t in res["tensors"].values())
txt = json.dumps(res, indent=1, default=float); print(txt)
if a.json:
    open(a.json, "w").write(txt)
