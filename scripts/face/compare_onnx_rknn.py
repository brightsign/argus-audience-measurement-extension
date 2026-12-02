#!/usr/bin/env python3
"""ONNX Runtime (FP32 reference) versus RKNN (FP16) comparison for the YuNet detector and the SFace embedder, on IDENTICAL input tensors.

  compare_onnx_rknn.py --task sface --onnx M.onnx --inputs in.npz --rknn-out rknn_out.npz [--json OUT]       # RKNN side precomputed (device dump or earlier simulator run)
  compare_onnx_rknn.py --task yunet --onnx M.onnx --inputs in.npz --rknn-out rknn_out.npz [--json OUT]
  compare_onnx_rknn.py --task sface --onnx M.onnx --rknn M.rknn --inputs in.npz --simulate [--json OUT]       # RKNN-Toolkit2 x86 simulator (needs the rknn venv; not required for tests)

Input file (.npz), identical tensors for both sides:
  sface: x  float32 or uint8 [N,3,112,112]  (RGB 0..255, the aligned-face tensor of sface_input_nchw)
  yunet: x  float32 [N,3,H,W]               (BGR 0..255 as built by yunet_input_bgr), geometry: src_w, src_h (scalars, the original image size; default H, W)
RKNN output file (.npz): one array per ONNX output NAME, first axis N (sface: fc1 [N,128]; yunet: cls_8 ... kps_32). Layout is the ONNX layout (the RKNN runner output order must be mapped
back to the ONNX names by the caller; this script never guesses it).

Reported: per-tensor max/mean |diff| and cosine of the raw outputs; YuNet: faces decoded from both sides with the same decoder (yunet_sface_host.yunet_decode), greedy IoU matching, box IoU and
landmark pixel error, missed / extra faces; SFace: per-sample cosine, pairwise cosine matrices (max |delta similarity|, Kendall tau over the pair similarities, nearest-neighbour agreement).
Verdict against PROPOSED acceptance thresholds (below; to be confirmed by the owner, they are not derived from model documentation). FP16 only: INT8 is out of scope until every FP16 difference
is explained. This script converts nothing and never loads weights without the caller supplying the ONNX path; the conversion itself is scripts/face/convert_face_model_rknn.py (approval-gated).
Uses no face images: the synthetic self-test is scripts/face/tests/test_compare_onnx_rknn.py."""
import argparse, json, os, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "validation"))

THRESHOLDS = {   # PROPOSED
    "tensor_cosine_min": 0.999,            # every raw output tensor, flattened per sample
    "sface_sample_cosine_min": 0.999,
    "sface_pair_sim_max_abs_delta": 0.02,
    "sface_kendall_tau_min": 0.98,
    "sface_nn_agreement_min": 1.0,         # nearest neighbour of every sample identical
    "yunet_missed_faces_max": 0,           # reference faces (score >= decode threshold) without an RKNN counterpart
    "yunet_extra_faces_max": 0,
    "yunet_box_iou_min": 0.90,
    "yunet_landmark_err_px_max": 2.0,      # max over matched faces, source pixels
    "yunet_score_abs_delta_max": 0.05,
}


def _flat(a):
    return np.asarray(a, np.float64).reshape(a.shape[0], -1)


def tensor_stats(ref, got):
    """Per-tensor comparison of raw outputs (first axis = sample)."""
    ref, got = np.asarray(ref, np.float32), np.asarray(got, np.float32)
    if ref.shape != got.shape:
        return {"shape_mismatch": [list(ref.shape), list(got.shape)], "ok": False}
    r, g = _flat(ref), _flat(got)
    finite = bool(np.isfinite(g).all())
    d = np.abs(r - g)
    num = (r * g).sum(1); den = np.linalg.norm(r, axis=1) * np.linalg.norm(g, axis=1)
    cos = np.where(den > 0, num / np.where(den > 0, den, 1), 1.0)
    return {"max_abs": float(d.max()), "mean_abs": float(d.mean()), "cosine_min": float(cos.min()), "finite": finite,
            "ok": finite and float(cos.min()) >= THRESHOLDS["tensor_cosine_min"]}


def _unit(v):
    v = np.asarray(v, np.float64)
    return v / np.linalg.norm(v, axis=1, keepdims=True)


def kendall_tau(a, b):
    """Kendall tau-b of two equal-length score lists (O(n^2); n = number of pairs, small)."""
    a, b = np.asarray(a), np.asarray(b)
    n = len(a)
    if n < 2:
        return 1.0
    sa, sb = np.sign(a[:, None] - a[None, :]), np.sign(b[:, None] - b[None, :])
    iu = np.triu_indices(n, 1)
    x, y = sa[iu], sb[iu]
    ca, cb = (x != 0).sum(), (y != 0).sum()
    if ca == 0 or cb == 0:
        return 1.0 if ca == cb else 0.0
    return float((x * y).sum() / np.sqrt(ca * cb))


def sface_compare(ref, got):
    ref, got = np.asarray(ref, np.float64).reshape(len(ref), -1), np.asarray(got, np.float64).reshape(len(got), -1)
    out = {"n": int(len(ref)), "tensor": tensor_stats(ref.astype(np.float32), got.astype(np.float32))}
    if not np.isfinite(got).all() or (np.linalg.norm(got, axis=1) == 0).any():
        out.update({"ok": False, "reason": "RKNN output contains zero or non-finite embeddings"}); return out
    ur, ug = _unit(ref), _unit(got)
    out["sample_cosine_min"] = float((ur * ug).sum(1).min())
    Sr, Sg = ur @ ur.T, ug @ ug.T
    iu = np.triu_indices(len(ref), 1)
    if len(iu[0]):
        out["pair_sim_max_abs_delta"] = float(np.abs(Sr - Sg)[iu].max())
        out["kendall_tau"] = kendall_tau(Sr[iu], Sg[iu])
        for M in (Sr, Sg):
            np.fill_diagonal(M, -2.0)
        out["nn_agreement"] = float((Sr.argmax(1) == Sg.argmax(1)).mean())
    T = THRESHOLDS
    checks = {"sample_cosine": out["sample_cosine_min"] >= T["sface_sample_cosine_min"]}
    if "kendall_tau" in out:
        checks.update({"pair_sim_delta": out["pair_sim_max_abs_delta"] <= T["sface_pair_sim_max_abs_delta"],
                       "kendall": out["kendall_tau"] >= T["sface_kendall_tau_min"], "nn": out["nn_agreement"] >= T["sface_nn_agreement_min"]})
    out["checks"] = checks; out["ok"] = all(checks.values())
    return out


def _iou(a, b):
    ax2, ay2, bx2, by2 = a[0] + a[2], a[1] + a[3], b[0] + b[2], b[1] + b[3]
    iw, ih = max(0.0, min(ax2, bx2) - max(a[0], b[0])), max(0.0, min(ay2, by2) - max(a[1], b[1]))
    inter = iw * ih
    u = a[2] * a[3] + b[2] * b[3] - inter
    return inter / u if u > 0 else 0.0


def match_faces(ref_faces, got_faces):
    """Greedy one-to-one matching by IoU (ref faces in descending score order). Returns (pairs, missed, extra)."""
    used, pairs, missed = set(), [], 0
    for rf in ref_faces:
        best, bi = 0.0, -1
        for j, gf in enumerate(got_faces):
            if j in used:
                continue
            v = _iou(rf["box"], gf["box"])
            if v > best:
                best, bi = v, j
        if bi < 0 or best <= 0.0:
            missed += 1; continue
        used.add(bi); pairs.append((rf, got_faces[bi], best))
    return pairs, missed, len(got_faces) - len(used)


def yunet_compare(ref_outs, got_outs, src_sizes, in_w, in_h, decode_kwargs=None, pad="topleft"):
    """ref_outs / got_outs: dict name -> [N,...]. src_sizes: list of (src_w, src_h) per sample. Decodes both with the same decoder."""
    import yunet_sface_host as H
    kw = decode_kwargs or {}
    names = sorted(ref_outs)
    res = {"n": int(len(src_sizes)), "tensors": {k: tensor_stats(ref_outs[k], got_outs[k]) for k in names if k in got_outs}}
    missing = [k for k in names if k not in got_outs]
    if missing:
        return {**res, "ok": False, "reason": "RKNN output lacks tensors: " + ",".join(missing)}
    ious, lm_err, score_d, missed, extra, nref = [], [], [], 0, 0, 0
    for i, (sw, sh) in enumerate(src_sizes):
        g = H.yunet_geometry(sw, sh, in_w, in_h, pad=pad)
        rf, _, e1 = H.yunet_decode({k: ref_outs[k][i:i + 1] for k in names}, g, **kw)
        gf, _, e2 = H.yunet_decode({k: got_outs[k][i:i + 1] for k in names}, g, **kw)
        if e1 or e2:
            return {**res, "ok": False, "reason": f"decode error ref='{e1}' rknn='{e2}'"}
        pairs, m, x = match_faces(rf, gf)
        missed += m; extra += x; nref += len(rf)
        for a, b, v in pairs:
            ious.append(v); score_d.append(abs(a["score"] - b["score"]))
            lm_err.append(float(np.max(np.linalg.norm(np.asarray(a["landmarks"]) - np.asarray(b["landmarks"]), axis=1))))
    res.update({"reference_faces": nref, "matched": len(ious), "missed": missed, "extra": extra,
                "box_iou_min": float(min(ious)) if ious else None, "landmark_err_px_max": float(max(lm_err)) if lm_err else None,
                "score_abs_delta_max": float(max(score_d)) if score_d else None})
    T = THRESHOLDS
    checks = {"missed": missed <= T["yunet_missed_faces_max"], "extra": extra <= T["yunet_extra_faces_max"],
              "tensors": all(t.get("ok") for t in res["tensors"].values())}
    if ious:
        checks.update({"iou": min(ious) >= T["yunet_box_iou_min"], "landmarks": max(lm_err) <= T["yunet_landmark_err_px_max"], "score": max(score_d) <= T["yunet_score_abs_delta_max"]})
    res["checks"] = checks; res["ok"] = all(checks.values())
    # With no reference face the face-level checks (missed/extra/IoU/landmarks/score, post-NMS agreement) are vacuous: say so explicitly instead of letting "ok" read as agreement.
    res["face_level_status"] = "NOT_EXERCISED" if nref == 0 else ("PASS" if all(checks[k] for k in checks if k != "tensors") else "FAIL")
    if nref == 0:
        res["face_level_note"] = "no reference face decoded: box/landmark/score/post-NMS agreement NOT EXERCISED (ok reflects raw tensors only)"
    return res


def run_onnx(path, x, input_name=None):
    import onnxruntime as ort
    so = ort.SessionOptions(); so.log_severity_level = 3
    s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
    name = input_name or s.get_inputs()[0].name
    outs = [o.name for o in s.get_outputs()]
    cols = {n: [] for n in outs}
    for i in range(len(x)):
        r = s.run(outs, {name: x[i:i + 1].astype(np.float32)})
        for n, v in zip(outs, r):
            cols[n].append(v)
    return {n: np.concatenate(v, 0) for n, v in cols.items()}


def run_rknn_simulator(rknn_path, x, out_names):
    """RKNN-Toolkit2 x86 simulator (no board). Input NCHW -> NHWC as RKNN expects; outputs are returned in the model's output order, which is mapped to `out_names` by position:
    the caller must have verified that order against the ONNX graph (rknn.inference output order follows the ONNX output order; confirm once on the converted model)."""
    from rknn.api import RKNN   # only in the rknn venv
    r = RKNN(verbose=False)
    if r.load_rknn(rknn_path) != 0 or r.init_runtime() != 0:
        raise SystemExit("RKNN simulator could not load/initialise the model")
    cols = {n: [] for n in out_names}
    for i in range(len(x)):
        res = r.inference(inputs=[np.ascontiguousarray(x[i:i + 1].transpose(0, 2, 3, 1))], data_format=["nhwc"])
        if len(res) != len(out_names):
            raise SystemExit(f"RKNN returned {len(res)} outputs, ONNX has {len(out_names)}")
        for n, v in zip(out_names, res):
            cols[n].append(np.asarray(v))
    r.release()
    return {n: np.concatenate(v, 0) for n, v in cols.items()}


def run_rknn_simulator_from_onnx(onnx_path, x, out_names, yunet_hw=None):
    """Simulator path for a model exported for rk3588 (load_rknn cannot be simulated): rebuild from the same ONNX with the SAME FP16/config but no target, then run the simulator.
    This checks the converter's graph/FP16 numerics on the host; it is not the exported .rknn on the NPU (device dump comparison via --rknn-out does that)."""
    from rknn.api import RKNN
    r = RKNN(verbose=False)
    r.config(mean_values=[[0, 0, 0]], std_values=[[1, 1, 1]], target_platform="rk3588", optimization_level=3)
    kw = dict(inputs=["input"], input_size_list=[[1, 3, yunet_hw[0], yunet_hw[1]]]) if yunet_hw else {}
    if r.load_onnx(model=onnx_path, **kw) != 0 or r.build(do_quantization=False) != 0 or r.init_runtime() != 0:
        raise SystemExit("simulator build/init failed")
    cols = {n: [] for n in out_names}
    for i in range(len(x)):
        res = r.inference(inputs=[np.ascontiguousarray(x[i:i + 1].transpose(0, 2, 3, 1))], data_format=["nhwc"])
        for n, v in zip(out_names, res):
            cols[n].append(np.asarray(v))
    r.release()
    return {n: np.concatenate(v, 0) for n, v in cols.items()}


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--task", required=True, choices=["yunet", "sface"])
    ap.add_argument("--onnx", required=True); ap.add_argument("--inputs", required=True)
    ap.add_argument("--rknn-out"); ap.add_argument("--rknn"); ap.add_argument("--simulate", action="store_true"); ap.add_argument("--simulate-build", action="store_true", help="rebuild the ONNX in the simulator (no target) with the converter settings")
    ap.add_argument("--json"); ap.add_argument("--pad", default="topleft", choices=["topleft", "symmetric"])
    a = ap.parse_args(argv)
    d = np.load(a.inputs)
    x = d["x"]
    if x.ndim != 4 or x.shape[1] != 3:
        raise SystemExit(f"inputs 'x' must be [N,3,H,W], got {x.shape}")
    ref = run_onnx(a.onnx, x)
    if a.rknn_out:
        z = np.load(a.rknn_out); got = {k: z[k] for k in z.files}
    elif a.simulate_build:
        got = run_rknn_simulator_from_onnx(a.onnx, x, list(ref), (x.shape[2], x.shape[3]) if a.task == "yunet" else None)
    elif a.simulate and a.rknn:
        got = run_rknn_simulator(a.rknn, x, list(ref))
    else:
        raise SystemExit("need --rknn-out NPZ, or --rknn MODEL.rknn --simulate")
    if a.task == "sface":
        k = "fc1" if "fc1" in ref else sorted(ref)[0]
        res = sface_compare(ref[k], got[k])
    else:
        H_, W_ = x.shape[2], x.shape[3]
        sw = int(d["src_w"]) if "src_w" in d.files else W_
        sh = int(d["src_h"]) if "src_h" in d.files else H_
        res = yunet_compare(ref, got, [(sw, sh)] * len(x), W_, H_, pad=a.pad)
    res["thresholds_proposed"] = THRESHOLDS
    res["note"] = "FP16 only; INT8 out of scope until FP16 differences are explained; thresholds are proposals for owner confirmation"
    txt = json.dumps(res, indent=1, default=float)
    if a.json:
        open(a.json, "w").write(txt)
    print(txt)
    return 0 if res.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
