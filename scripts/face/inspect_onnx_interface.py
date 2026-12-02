#!/usr/bin/env python3
"""Inspect the interface of a face-embedding ONNX model WITHOUT any face: tensor names / shapes / dtypes, operator histogram, the first and last nodes
(built-in input normalisation? built-in L2 normalisation?), parameter count, and the behaviour on synthetic NON-FACE inputs (zeros, constant, ramp, noise).

  inspect_onnx_interface.py MODEL.onnx [--json OUT.json]

It never reads an image of a person. The model file is third-party weights that must stay in the quarantine folder (outside Git, not packaged).
"""
import argparse, collections, hashlib, json, os
import numpy as np
import onnx
from onnx import numpy_helper
import onnxruntime as ort

ap = argparse.ArgumentParser(); ap.add_argument("model"); ap.add_argument("--json"); a = ap.parse_args()
m = onnx.load(a.model); g = m.graph
sha = hashlib.sha256(open(a.model, "rb").read()).hexdigest()
init = {i.name: i for i in g.initializer}
dim = lambda t: [d.dim_value if d.dim_value else (d.dim_param or "?") for d in t.type.tensor_type.shape.dim]
dt = lambda t: onnx.TensorProto.DataType.Name(t.type.tensor_type.elem_type)
res = {"file": os.path.basename(a.model), "bytes": os.path.getsize(a.model), "sha256": sha, "ir_version": m.ir_version,
       "opset": {o.domain or "ai.onnx": o.version for o in m.opset_import}, "producer": f"{m.producer_name} {m.producer_version}".strip(),
       "inputs": [{"name": i.name, "shape": dim(i), "dtype": dt(i)} for i in g.input if i.name not in init],
       "outputs": [{"name": o.name, "shape": dim(o), "dtype": dt(o)} for o in g.output]}
ops = collections.Counter(n.op_type for n in g.node); res["ops"] = dict(ops.most_common()); res["nodes"] = len(g.node)
params = sum(int(np.prod(i.dims)) for i in g.initializer); res["parameters"] = params; res["parameter_bytes_fp32"] = params * 4


def desc(n):
    ins = []
    for x in n.input:
        if x in init and init[x].dims and int(np.prod(init[x].dims)) <= 4: ins.append(f"{x}={numpy_helper.to_array(init[x]).tolist()}")
        elif x in init and not init[x].dims: ins.append(f"{x}={numpy_helper.to_array(init[x]).tolist()}")
        else: ins.append(x)
    return f"{n.op_type}({', '.join(ins)}) -> {', '.join(n.output)}"


res["first_nodes"] = [desc(n) for n in g.node[:8]]; res["last_nodes"] = [desc(n) for n in g.node[-8:]]
res["has_l2_normalisation_node"] = any(n.op_type in ("LpNormalization", "ReduceL2") for n in g.node)
res["elementwise_nodes_in_first_12"] = [desc(n) for n in g.node[:12] if n.op_type in ("Sub", "Add", "Mul", "Div")]

sess = ort.InferenceSession(a.model, providers=["CPUExecutionProvider"])
inp = sess.get_inputs()[0]; shape = [d if isinstance(d, int) else 1 for d in inp.shape]
rng = np.random.default_rng(0)
ramp = np.broadcast_to(np.linspace(0, 255, shape[-1], dtype=np.float32), shape).copy()
tests = {"zeros": np.zeros(shape, np.float32), "gray_128": np.full(shape, 128, np.float32), "ramp_0_255": ramp,
         "noise_0_255": rng.uniform(0, 255, shape).astype(np.float32), "noise_pm1": rng.uniform(-1, 1, shape).astype(np.float32)}
beh = {}
for k, x in tests.items():
    y = sess.run(None, {inp.name: x})[0]
    beh[k] = {"shape": list(y.shape), "l2_norm": float(np.linalg.norm(y)), "min": float(y.min()), "max": float(y.max()), "finite": bool(np.isfinite(y).all())}
res["synthetic_behaviour"] = beh
x1 = tests["noise_0_255"]; y1 = sess.run(None, {inp.name: x1})[0]; y2 = sess.run(None, {inp.name: x1.copy()})[0]
res["deterministic"] = bool(np.array_equal(y1, y2))


def cos(p, q): return float(np.dot(p.ravel(), q.ravel()) / (np.linalg.norm(p) * np.linalg.norm(q) + 1e-12))


res["cosine_same_noise_scaled_0_255_vs_pm1"] = cos(y1, sess.run(None, {inp.name: (x1 - 127.5) / 128.0})[0])
ch = [i for i, d in enumerate(shape) if d == 3]
if ch:
    res["cosine_same_noise_channels_reversed"] = cos(y1, sess.run(None, {inp.name: np.flip(x1, axis=ch[0]).copy()})[0])
print(json.dumps(res, indent=1))
if a.json: json.dump(res, open(a.json, "w"), indent=1)
