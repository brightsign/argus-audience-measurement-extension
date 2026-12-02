#!/usr/bin/env python3
"""RGB versus BGR preprocessing verification for the SFace embedder.

  rgb_bgr_check.py --onnx SFACE.onnx --crops CROPS.npz --manifest M.json [--json OUT]
  rgb_bgr_check.py --selftest                       (a toy channel-sensitive embedder on synthetic crops: proves the decision procedure only)

The ONNX graph cannot tell which channel order it was trained on (it only subtracts 127.5 and scales by 1/128), and the OpenCV wrapper feeds RGB (blobFromImage swapRB=true).
The decisive evidence is empirical: feed the SAME aligned approved faces in both orders and compare how well genuine pairs separate from impostor pairs.
The correct order gives the higher AUC (lower EER). The check bootstraps over IDENTITIES (not over pairs) so that the verdict reflects variation between people.
CROPS.npz: crops [N,112,112,3] uint8 RGB (aligned), identity [N], frame [N], subset [N]. Only the EVAL subset is used; an ineligible manifest (manifest_check) stops the run.
Verdict wording: 'RGB' / 'BGR' only if the bootstrap 95 % interval of AUC(rgb) - AUC(bgr) excludes 0, otherwise 'INCONCLUSIVE' (keep RGB, the reference wrapper's order).
"""
import argparse, json, os, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import facelib, manifest_check


def pair_scores(emb, ident, frame):
    S = facelib.cosine_matrix(emb, emb); iu = np.triu_indices(len(emb), 1); keep = frame[iu[0]] != frame[iu[1]]
    a, b = iu[0][keep], iu[1][keep]; g = ident[a] == ident[b]
    return S[a, b], g, a, b


def compare(embed_fn, crops, ident, frame, boot=200, seed=0):
    emb = {"rgb": embed_fn(crops), "bgr": embed_fn(crops[..., ::-1].copy())}
    S = {k: facelib.cosine_matrix(e, e) for k, e in emb.items()}
    out = {}
    for k in S:
        s, g, _, _ = pair_scores(emb[k], ident, frame); auc, eer = facelib.auc_eer(s[g], s[~g]); out[k] = {"auc": auc, "eer": eer, "genuine": int(g.sum()), "impostor": int((~g).sum())}
    rng = np.random.default_rng(seed); ids = np.unique(ident); by_id = {i: np.where(ident == i)[0] for i in ids}; diffs = []
    for _ in range(boot):                                   # bootstrap over IDENTITIES: the verdict must hold across people, not just across pairs
        pick = rng.choice(ids, len(ids), replace=True); idx = np.concatenate([by_id[i] for i in pick])
        iu = np.triu_indices(len(idx), 1); keep = frame[idx][iu[0]] != frame[idx][iu[1]]; a_, b_ = idx[iu[0][keep]], idx[iu[1][keep]]
        g = ident[a_] == ident[b_]
        if g.sum() == 0 or (~g).sum() == 0: continue
        v = {k: facelib.auc_eer(S[k][a_, b_][g], S[k][a_, b_][~g])[0] for k in S}; diffs.append(v["rgb"] - v["bgr"])
    lo, hi = (float(np.percentile(diffs, 2.5)), float(np.percentile(diffs, 97.5))) if diffs else (float("nan"), float("nan"))
    out["auc_rgb_minus_bgr"] = {"mean": float(np.mean(diffs)) if diffs else float("nan"), "ci95": [lo, hi], "bootstrap_samples": len(diffs)}
    out["verdict"] = "RGB" if lo > 0 else "BGR" if hi < 0 else "INCONCLUSIVE (keep RGB, the reference wrapper's order)"
    return out


def onnx_embedder(path):
    import onnxruntime as ort
    s = ort.InferenceSession(path, providers=["CPUExecutionProvider"]); n = s.get_inputs()[0].name
    return lambda crops: np.concatenate([s.run(None, {n: c.transpose(2, 0, 1)[None].astype(np.float32)})[0] for c in crops])


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--onnx"); ap.add_argument("--crops"); ap.add_argument("--manifest"); ap.add_argument("--json"); ap.add_argument("--selftest", action="store_true"); a = ap.parse_args()
    if a.selftest:
        rng = np.random.default_rng(2); crops = []; ident = []; frame = []
        for p in range(10):
            pattern = rng.integers(0, 255, (112, 112)).astype(np.uint8)           # the identity lives in the R channel (RGB order); G and B are noise
            for f in range(5):
                c = np.stack([np.clip(pattern + rng.normal(0, 25, (112, 112)), 0, 255), rng.integers(0, 255, (112, 112)), rng.integers(0, 255, (112, 112))], -1).astype(np.uint8)
                crops.append(c); ident.append(f"S{p}"); frame.append(f"S{p}f{f}")
        crops = np.array(crops); toy = lambda cs: cs[:, ::4, ::4, 0].reshape(len(cs), -1).astype(np.float32) - 127.0       # a toy embedder that only trusts channel 0 (R in RGB order)
        r = compare(toy, crops, np.array(ident), np.array(frame), boot=60)
        print(json.dumps(r, indent=1)); ok = r["verdict"] == "RGB" and r["rgb"]["auc"] > r["bgr"]["auc"]
        print("SELFTEST", "PASS" if ok else "FAIL", "(toy embedder on synthetic crops: the procedure identifies the order the embedder was 'trained' on; says nothing about SFace)"); sys.exit(0 if ok else 1)
    if not (a.onnx and a.crops and a.manifest): ap.error("--onnx, --crops and --manifest are required (or --selftest)")
    bad = [c for c in manifest_check.check(json.load(open(a.manifest))) if c["required"] and not c["pass"]]
    if bad: print("NOT ELIGIBLE: manifest does not meet docs/FACE_TEST_MEDIA_REQUIREMENTS.md"); [print("  FAIL", c["check"]) for c in bad]; sys.exit(2)
    z = np.load(a.crops, allow_pickle=False); m = z["subset"] == "eval"
    r = compare(onnx_embedder(a.onnx), z["crops"][m], z["identity"][m], z["frame"][m]); print(json.dumps(r, indent=1))
    if a.json: json.dump(r, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()
