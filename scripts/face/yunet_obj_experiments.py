#!/usr/bin/env python3
"""Host-only YuNet obj-head experiments (rknn venv, x86 simulator, generated tensors). NEVER touches the approved RKNN files; new artefacts get new names in --out.
  yunet_obj_experiments.py --onnx Y.onnx --inputs yunet_in.npz --out DIR [--export-rknn]
1. makes yunet_2026may_objlogits.onnx (the three pre-Sigmoid obj tensors exported as obj_*; cls/bbox/kps unchanged; the real ONNX stays the reference),
2. builds simulator models for optimisation_level 0..3 of the original and for the logits variant, compares obj outputs / logits against ONNX Runtime and reports min/floor fraction,
3. optionally exports the logits variant for rk3588 under a new filename with SHA-256 + provenance (not executed anywhere)."""
import argparse
import hashlib
import json
import os
import sys

import numpy as np


def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()


def make_logits_onnx(src, dst):
    import onnx
    from onnx import helper
    m = onnx.load(src)
    g = m.graph
    sig = {n.output[0]: n for n in g.node if n.op_type == "Sigmoid" and n.output[0].startswith("obj_")}
    assert len(sig) == 3, sig.keys()
    remap = {}
    for name, n in sig.items():
        remap[name] = n.input[0]
    keep = [n for n in g.node if n not in sig.values()]
    del g.node[:]
    g.node.extend(keep)
    for o in g.output:
        if o.name in remap:
            # the pre-sigmoid tensor becomes the graph output; rename it to the obj_* name so output order/names stay identical
            old = remap[o.name]
            for n in g.node:
                for i, t in enumerate(n.output):
                    if t == old:
                        n.output[i] = o.name
                for i, t in enumerate(n.input):
                    if t == old:
                        n.input[i] = o.name
    onnx.checker.check_model(m)
    onnx.save(m, dst)
    return dst


def ort_run(path, x):
    import onnxruntime as ort
    s = ort.InferenceSession(path, providers=["CPUExecutionProvider"])
    names = [o.name for o in s.get_outputs()]
    res = {n: [] for n in names}
    for i in range(len(x)):
        for n, v in zip(names, s.run(None, {s.get_inputs()[0].name: x[i:i + 1].astype(np.float32)})):
            res[n].append(v)
    return {n: np.concatenate(v, 0) for n, v in res.items()}


def sim_run(onnx_path, x, names, opt_level=3, export=None, hw=(384, 640)):
    from rknn.api import RKNN
    r = RKNN(verbose=False)
    r.config(mean_values=[[0, 0, 0]], std_values=[[1, 1, 1]], target_platform="rk3588", optimization_level=opt_level)
    if r.load_onnx(model=onnx_path, inputs=["input"], input_size_list=[[1, 3, hw[0], hw[1]]]) != 0 or r.build(do_quantization=False) != 0:
        raise SystemExit("build failed")
    if export and r.export_rknn(export) != 0:
        raise SystemExit("export failed")
    if r.init_runtime() != 0:
        raise SystemExit("sim init failed")
    cols = {n: [] for n in names}
    for i in range(len(x)):
        res = r.inference(inputs=[np.ascontiguousarray(x[i:i + 1].transpose(0, 2, 3, 1))], data_format=["nhwc"])
        for n, v in zip(names, res):
            cols[n].append(np.asarray(v))
    r.release()
    return {n: np.concatenate(v, 0) for n, v in cols.items()}


def stats(ref, got):
    r, g = ref.reshape(-1).astype(np.float64), got.reshape(-1).astype(np.float64)
    m = r > 0.005
    return {"dev_min": float(g.min()), "dev_max": float(g.max()), "frac_dev_below_0.0019": float((g < 0.0019).mean()), "frac_onnx_below_0.0018": float((r < 0.0018).mean()),
            "frac_dev_eq_min": float(np.mean(np.abs(g - g.min()) < 1e-6)),
            "cos_all": float(r @ g / (np.linalg.norm(r) * np.linalg.norm(g))),
            "max_abs": float(np.abs(r - g).max()), "n_gt_0.005": int(m.sum()),
            "pearson_gt_0.005": float(np.corrcoef(r[m], g[m])[0, 1]) if m.sum() > 2 else None}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", required=True)
    ap.add_argument("--inputs", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--export-rknn", action="store_true")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    x = np.load(a.inputs)["x"]
    ref = ort_run(a.onnx, x)
    names = list(ref)
    lg = os.path.join(a.out, "yunet_2026may_objlogits.onnx")
    make_logits_onnx(a.onnx, lg)
    refl = ort_run(lg, x)
    res = {"onnx_sha256": sha(a.onnx), "logits_onnx": lg, "logits_onnx_sha256": sha(lg), "outputs": names, "original": {}, "logits": {}}
    for lvl in (0, 1, 2, 3):
        got = sim_run(a.onnx, x, names, lvl)
        res["original"][f"opt{lvl}"] = {h: stats(ref[h], got[h]) for h in ("obj_8", "obj_16", "obj_32")}
        print("orig opt", lvl, {h: (round(v["dev_min"], 6), round(v["cos_all"], 5)) for h, v in res["original"][f"opt{lvl}"].items()}, flush=True)
    exp = os.path.join(a.out, "yunet_2026may_objlogits_640x384_fp16.rknn") if a.export_rknn else None
    for lvl in (0, 3):
        got = sim_run(lg, x, names, lvl, export=exp if lvl == 3 else None)
        d = {}
        for h in ("obj_8", "obj_16", "obj_32"):
            r, g = refl[h].reshape(-1).astype(np.float64), got[h].reshape(-1).astype(np.float64)
            sg = 1 / (1 + np.exp(-g))
            rs = 1 / (1 + np.exp(-r))
            d[h] = {"logit_min_ref": float(r.min()), "logit_min_sim": float(g.min()), "logit_max_abs_err_where_ref>-8": float(np.abs(r - g)[r > -8].max()) if (r > -8).any() else None,
                    "post_cpu_sigmoid": stats(rs, sg)}
        res["logits"][f"opt{lvl}"] = d
        print("logits opt", lvl, {h: (round(v["logit_min_sim"], 3), round(v["post_cpu_sigmoid"]["cos_all"], 5)) for h, v in d.items()}, flush=True)
    if exp:
        res["logits_rknn"] = exp
        res["logits_rknn_sha256"] = sha(exp)
        res["logits_rknn_bytes"] = os.path.getsize(exp)
        json.dump({"derived_from_onnx": os.path.basename(a.onnx), "onnx_sha256": sha(a.onnx), "variant_onnx_sha256": sha(lg), "rknn_sha256": sha(exp), "target": "rk3588", "toolkit": "2.3.0",
                   "note": "EXPERIMENT ONLY: obj outputs are pre-sigmoid logits (apply sigmoid on CPU). Never executed on a device. Not an approved artefact."}, open(exp + ".provenance.json", "w"), indent=1)
    json.dump(res, open(os.path.join(a.out, "experiments.json"), "w"), indent=1)


if __name__ == "__main__":
    sys.exit(main())
