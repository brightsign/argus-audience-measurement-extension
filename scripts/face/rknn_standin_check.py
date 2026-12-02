#!/usr/bin/env python3
"""Validate the ONNX -> RKNN (rk3588, FP16) toolchain for a face-embedding graph WITHOUT converting any third-party weights.

  rknn_standin_check.py --graph-from MODEL.onnx --work DIR [--target rk3588]

It copies only the GRAPH STRUCTURE (operators, tensor shapes, the constant input-normalisation scalars) of MODEL.onnx and fills every weight with deterministic RANDOM values
(the "stand-in"), then
  1. converts the stand-in with rknn-toolkit2 (run it in the rknn venv; toolkit 2.3.0 = the version of the player's librknnrt 2.3.0) to a FP16 .rknn,
  2. runs the x86 simulator and ONNX Runtime on the same random inputs and compares the outputs (cosine, max abs diff, relative error),
  3. reports the .rknn size and the operator support of the toolkit for this graph.
This answers "does the toolchain accept this architecture and how does FP16 behave numerically" and gives a size estimate. It says NOTHING about the accuracy of the real weights,
which have not been converted (they await licence / provenance clearance). Everything it writes stays in --work (outside Git).
"""
import argparse, json, os, sys
import numpy as np
import onnx
from onnx import numpy_helper

ap = argparse.ArgumentParser(); ap.add_argument("--graph-from", required=True); ap.add_argument("--work", required=True); ap.add_argument("--target", default="rk3588"); ap.add_argument("--json")
a = ap.parse_args(); os.makedirs(a.work, exist_ok=True)

# ---- 1. stand-in: same graph, random weights ---------------------------------------------------------------------------------------------
m = onnx.load(a.graph_from); rng = np.random.default_rng(20261117)
kinds = {}
for n in m.graph.node:
    for idx, x in enumerate(n.input):
        kinds.setdefault(x, (n.op_type, idx))
new_init = []; replaced = 0; kept = 0
for t in m.graph.initializer:
    arr = numpy_helper.to_array(t)
    op, idx = kinds.get(t.name, ("?", 0))
    if t.name in ("scalar_op1", "scalar_op2") or arr.size <= 1 and op in ("Sub", "Mul"):      # the constant input normalisation (x-127.5)*(1/128): a graph constant, not a weight
        new = arr; kept += 1
    elif op == "Conv" and idx == 1:
        fan_in = int(np.prod(arr.shape[1:])); new = rng.normal(0, np.sqrt(2.0 / fan_in), arr.shape).astype(arr.dtype); replaced += 1
    elif op == "BatchNormalization":
        new = {1: np.ones, 2: np.zeros, 3: np.zeros, 4: np.ones}.get(idx, np.ones)(arr.shape).astype(arr.dtype) + (rng.normal(0, 0.05, arr.shape).astype(arr.dtype) if idx in (1, 2) else 0); replaced += 1
    elif op == "PRelu":
        new = np.full(arr.shape, 0.25, arr.dtype); replaced += 1
    elif op == "Gemm":
        new = rng.normal(0, 1.0 / np.sqrt(max(1, arr.shape[-1] if arr.ndim > 1 else 1)), arr.shape).astype(arr.dtype); replaced += 1
    else:
        new = rng.normal(0, 0.05, arr.shape).astype(arr.dtype); replaced += 1
    new_init.append(numpy_helper.from_array(np.ascontiguousarray(new), t.name))
del m.graph.initializer[:]; m.graph.initializer.extend(new_init)
# the MXNet-style export lists initializers as graph inputs; keep only the real data input so the converter sees a clean interface
names = {i.name for i in m.graph.initializer}
keep = [i for i in m.graph.input if i.name not in names]; del m.graph.input[:]; m.graph.input.extend(keep)
m.doc_string = "STAND-IN: structure of a third-party model with RANDOM weights (no pretrained weight is included)"
standin = os.path.join(a.work, "standin_random_weights.onnx"); onnx.save(m, standin)
res = {"standin": standin, "initializers_randomised": replaced, "constants_kept": kept, "standin_bytes": os.path.getsize(standin),
       "input": [(i.name, [d.dim_value for d in i.type.tensor_type.shape.dim]) for i in m.graph.input], "output": [o.name for o in m.graph.output]}
print("stand-in written:", json.dumps(res))

# ---- 2. ONNX Runtime reference -------------------------------------------------------------------------------------------------------------
import onnxruntime as ort
sess = ort.InferenceSession(standin, providers=["CPUExecutionProvider"]); inp = sess.get_inputs()[0]
xs = [rng.uniform(0, 255, (1, 3, 112, 112)).astype(np.float32) for _ in range(6)]
ref = [sess.run(None, {inp.name: x})[0] for x in xs]
res["onnx_output_norm_mean"] = float(np.mean([np.linalg.norm(r) for r in ref]))

# ---- 3. RKNN FP16 conversion + simulator ---------------------------------------------------------------------------------------------------
from rknn.api import RKNN
r = RKNN(verbose=False)
r.config(mean_values=[[0, 0, 0]], std_values=[[1, 1, 1]], target_platform=a.target, optimization_level=3)       # normalisation is inside the graph: identity here
ret = r.load_onnx(model=standin, inputs=[inp.name], input_size_list=[[1, 3, 112, 112]]); res["load_onnx"] = ret
ret = r.build(do_quantization=False); res["build_fp16"] = ret
if ret == 0:
    out = os.path.join(a.work, "standin_fp16.rknn"); r.export_rknn(out); res["rknn_bytes"] = os.path.getsize(out)
    ok = r.init_runtime()                                                                      # x86 simulator (no target)
    res["simulator_init"] = ok
    if ok == 0:
        cs, mx, rel = [], [], []
        for x, y in zip(xs, ref):
            o = r.inference(inputs=[x.transpose(0, 2, 3, 1)], data_format="nhwc")[0]            # RKNN takes NHWC; values are the same 0..255 pixels
            o = np.asarray(o).reshape(y.shape)
            cs.append(float((o.ravel() @ y.ravel()) / (np.linalg.norm(o) * np.linalg.norm(y)))); mx.append(float(np.abs(o - y).max())); rel.append(float(np.linalg.norm(o - y) / np.linalg.norm(y)))
        res.update({"fp16_vs_onnx_cosine_min": min(cs), "fp16_vs_onnx_cosine_mean": float(np.mean(cs)), "fp16_vs_onnx_max_abs_diff": max(mx), "fp16_vs_onnx_rel_l2_max": max(rel), "samples": len(cs)})
r.release()
print(json.dumps(res, indent=1))
if a.json: json.dump(res, open(a.json, "w"), indent=1)
