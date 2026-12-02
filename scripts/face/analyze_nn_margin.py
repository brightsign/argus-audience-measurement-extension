#!/usr/bin/env python3
"""SUPPLEMENTARY margin-aware nearest-neighbour analysis (host only). It does NOT replace or alter compare_realface_dump.py: the strict criterion (every embedding has the same nearest
neighbour on ONNX and RKNN, agreement >= 1.0) is recomputed here unchanged and its status stays FAIL when any embedding disagrees. This tool only CLASSIFIES each disagreement:

  near_tie            the similarity ONNX itself assigns to the RKNN-chosen neighbour is within TIE_TOL of ONNX's own top-1 (onnx_top1 - onnx_sim_to_rknn_pick <= TIE_TOL; default
                      THRESHOLDS['sface_pair_sim_max_abs_delta'] = 0.02, the documented ONNX/RKNN pair-similarity tolerance): by ONNX's own scores the two candidates are
                      indistinguishable, so FP16 rounding may legitimately swap them
  meaningful_change   the RKNN neighbour is worse than ONNX's top-1 by more than TIE_TOL in ONNX similarity: a real ranking change

It also reports, per disagreement, how much ONNX similarity is lost by taking the RKNN neighbour (onnx_top1 - onnx_sim_to_rknn_pick) and the observed max |dSim| over all pairs.
No recognition threshold is derived or implied. Output JSON is written 0600; stdout carries counts only, never embeddings or file names.

  analyze_nn_margin.py --sface-onnx S.onnx --inputs-dir XT5_INPUTS --dump npu_realface_outputs.npz --json OUT.json [--tie-tol 0.02]
"""
import argparse, json, os, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, "validation"))
import compare_onnx_rknn as C

TIE_TOL = C.THRESHOLDS["sface_pair_sim_max_abs_delta"]


def analyse(ref_fc1, got_fc1, tie_tol=TIE_TOL, accepted=None):
    ref = np.asarray(ref_fc1, np.float64).reshape(len(ref_fc1), -1); got = np.asarray(got_fc1, np.float64).reshape(len(got_fc1), -1)
    if ref.shape != got.shape:
        raise SystemExit(f"shape mismatch: ONNX {ref.shape} vs device {got.shape}")
    n = len(ref)
    if n < 3:
        return {"status": "NOT_EXERCISED", "reason": "needs >= 3 embeddings", "n": n}
    ur, ug = C._unit(ref), C._unit(got)
    Sr, Sg = ur @ ur.T, ug @ ug.T
    max_d = float(np.abs(Sr - Sg)[np.triu_indices(n, 1)].max())
    np.fill_diagonal(Sr, -2.0); np.fill_diagonal(Sg, -2.0)
    nr, ng = Sr.argmax(1), Sg.argmax(1)
    dis = np.flatnonzero(nr != ng)
    rows = []
    for i in dis:
        srt = np.sort(Sr[i])[::-1]; gap = float(srt[0] - srt[1])
        rows.append({"index": int(i), "onnx_top1": float(srt[0]), "onnx_top1_minus_top2": gap, "onnx_sim_to_rknn_pick": float(Sr[i, ng[i]]),
                     "onnx_similarity_lost": float(srt[0] - Sr[i, ng[i]]), "accepted": None if accepted is None else bool(accepted[i]),
                     "class": "near_tie" if float(srt[0] - Sr[i, ng[i]]) <= tie_tol else "meaningful_change"})
    strict = float((nr == ng).mean()); mc = [r for r in rows if r["class"] == "meaningful_change"]
    return {"status": "MEASURED", "n": n, "tie_tol": tie_tol,
            "strict": {"agreement": strict, "criterion": ">= 1.0 (unchanged)", "status": "PASS" if strict >= 1.0 else "FAIL", "disagreements": int(len(dis))},
            "margin_aware": {"near_ties": sum(r["class"] == "near_tie" for r in rows), "meaningful_changes": len(mc),
                             "agreement_excluding_near_ties": float(1.0 - len(mc) / n), "note": "supplementary and descriptive: the strict FAIL above is not overridden"},
            "max_abs_pair_similarity_delta_onnx_vs_rknn": max_d, "disagreements": rows,
            "no_threshold_note": "no recognition threshold is derived; tie_tol is the documented ONNX/RKNN pair-similarity tolerance, not an identity threshold"}


def write_private(path, text):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(text)
    os.chmod(path, 0o600)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--sface-onnx", required=True); ap.add_argument("--inputs-dir", required=True); ap.add_argument("--dump", required=True); ap.add_argument("--json", required=True)
    ap.add_argument("--tie-tol", type=float, default=TIE_TOL)
    a = ap.parse_args(argv)
    z = np.load(a.dump); got = z["fc1"]
    sin = np.load(os.path.join(a.inputs_dir, "sface_in.npz")); rs = C.run_onnx(a.sface_onnx, sin["x"]); ref = rs["fc1"] if "fc1" in rs else rs[sorted(rs)[0]]
    idx = json.load(open(os.path.join(a.inputs_dir, "input_index.json")))["sface"]
    out = analyse(ref, got, a.tie_tol, [r.get("accepted") for r in idx])
    write_private(a.json, json.dumps(out, indent=1, default=float))
    if out["status"] != "MEASURED":
        print("nn-margin:", out["status"], out.get("reason")); return 1
    s, m = out["strict"], out["margin_aware"]
    print(f"strict NN agreement {s['agreement']:.4f} ({s['status']}, {s['disagreements']} disagreement(s)); near_ties={m['near_ties']} meaningful_changes={m['meaningful_changes']}; json {a.json} (0600)")
    return 0 if s["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
