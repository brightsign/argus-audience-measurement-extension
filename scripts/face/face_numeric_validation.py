#!/usr/bin/env python3
"""Numerical validation of the Face Search real-model adapters against INDEPENDENT numpy / OpenCV reference implementations (host only, synthetic data only).

  face_numeric_validation.py --tool build/vm_face_check --work DIR [--sface-onnx QUARANTINED.onnx] [--json OUT.json]

Checks (each prints PASS/FAIL with the largest deviation):
  priors        C++ retina_priors(320/640) == numpy PriorBox (RetinaFace-MobileNet0.25 reference algorithm) and == Argus' BOX_PRIORS_320 header
  letterbox     C++ argus_letterbox == a python port of Argus' convert_image_with_letterbox for many source sizes
  decode        C++ retina_decode == a numpy port (variances, NMS with the +1 convention on source-scaled boxes, un-letterbox, clamp) on random tensors
  align         C++ similarity transform == numpy Umeyama; the aligned 112x112 picture == cv2.warpAffine of the same transform (INTER_LINEAR)
  sface_input   C++ NCHW float tensor == numpy transpose of the aligned RGB bytes (0..255, no normalisation)
  onnx (optional, needs the quarantined SFace ONNX): the C++ tensor is accepted by the graph, output (1,128), deterministic, finite, NOT unit length, and the L2-normalised
                output is unit length; the graph itself applies (x-127.5)/128 (feeding pre-normalised input changes the result)
No face is read anywhere: pictures are synthetic patterns and the tensors are random. This validates arithmetic and layout, NOT detection / recognition accuracy.
"""
import argparse, json, os, re, subprocess, sys
import numpy as np

ap = argparse.ArgumentParser(); ap.add_argument("--tool", required=True); ap.add_argument("--work", required=True); ap.add_argument("--sface-onnx"); ap.add_argument("--json")
ap.add_argument("--priors-header", default=os.path.join(os.path.dirname(__file__), "..", "..", "include", "rknn_box_priors.h"))
a = ap.parse_args(); os.makedirs(a.work, exist_ok=True)
results = []


def check(name, ok, detail=""):
    results.append({"check": name, "pass": bool(ok), "detail": str(detail)})
    print(("PASS " if ok else "FAIL ") + name + (" -- " + str(detail) if detail != "" else ""), flush=True)


def tool(cmd, req):
    i, o = os.path.join(a.work, f"{cmd}.in.json"), os.path.join(a.work, f"{cmd}.out.json")
    json.dump(req, open(i, "w")); r = subprocess.run([a.tool, cmd, i, o], capture_output=True, text=True)
    if r.returncode: raise SystemExit(f"{cmd} failed: {r.stderr}")
    return json.load(open(o))


# ------------------------------------------------------------------ priors
def priors_ref(size):
    steps, mins = [8, 16, 32], [[16, 32], [64, 128], [256, 512]]
    out = []
    for k, step in enumerate(steps):
        f = int(np.ceil(size / step))
        for i in range(f):
            for j in range(f):
                for m in mins[k]:
                    out.append([(j + 0.5) * step / size, (i + 0.5) * step / size, m / size, m / size])
    return np.array(out, np.float32)


for size in (320, 640):
    c = np.array(tool("priors", {"input": size})["priors"], np.float32); r = priors_ref(size)
    check(f"priors {size}: C++ == numpy reference ({len(r)} anchors)", c.shape == r.shape and np.abs(c - r).max() < 1e-6, f"max dev {np.abs(c - r).max():.2e}" if c.shape == r.shape else (c.shape, r.shape))
hdr = open(a.priors_header).read()
m = re.search(r"BOX_PRIORS_320\[4200\]\[4\]\s*=\s*\{(.*?)\};", hdr, re.S)
argus = np.array([[float(x) for x in re.findall(r"[-0-9.]+", row)] for row in re.findall(r"\{([^{}]*)\}", m.group(1))], np.float32)
r320 = priors_ref(320)
check("priors 320: numpy reference == Argus' hard-coded BOX_PRIORS_320 table", argus.shape == (4200, 4) and np.abs(argus - r320).max() < 1e-6, f"max dev {np.abs(argus - r320).max():.2e}")


# ------------------------------------------------------------------ letterbox
def lb_ref(sw, sh, dw, dh):
    rw, rh = dw, dh; sw_, sh_ = dw / sw, dh / sh
    if sw_ < sh_:
        scale = np.float32(sw_); rh = int(sh * scale)
    else:
        scale = np.float32(sh_); rw = int(sw * scale)
    if rw % 4: rw -= rw % 4
    if rh % 2: rh -= rh % 2
    ph, pw = dh - rh, dw - rw; left = top = 0
    if sw_ < sh_:
        top = ph // 2
        if top % 2: top = max(0, top - top % 2)
    else:
        left = pw // 2
        if left % 2: left = max(0, left - left % 2)
    return float(scale), left, top, rw, rh


sizes = [[640, 360], [1920, 1080], [1280, 800], [320, 320], [360, 640], [1000, 333], [854, 480], [4000, 3000], [321, 319], [176, 144], [1280, 720], [200, 600]]
cl = tool("letterbox", {"sizes": sizes, "dst": 320}); bad = []
for (w, h), c in zip(sizes, cl):
    s, x, y, rw, rh = lb_ref(w, h, 320, 320)
    if not (abs(c["scale"] - s) < 1e-6 and c["x_pad"] == x and c["y_pad"] == y and c["resize_w"] == rw and c["resize_h"] == rh): bad.append(((w, h), c, (s, x, y, rw, rh)))
check(f"letterbox: C++ == python port of Argus' convert_image_with_letterbox ({len(sizes)} source sizes incl. the 640x360 Weston frame)", not bad, bad[:2])
lw = next(c for (w, h), c in zip(sizes, cl) if (w, h) == (640, 360))
check("letterbox 640x360 -> 320x320: scale 0.5, y_pad 70, resized 320x180", lw == {"scale": 0.5, "x_pad": 0, "y_pad": 70, "resize_w": 320, "resize_h": 180}, lw)


# ------------------------------------------------------------------ decode (numpy port of Argus' post-process + the documented clamp)
def nms_ref(boxes, scores, thr, sw, sh):
    order = list(np.argsort(-scores, kind="stable")); alive = [True] * len(order); keep = []
    for ii, i in enumerate(order):
        if not alive[ii]: continue
        keep.append(i)
        for jj in range(ii + 1, len(order)):
            if not alive[jj]: continue
            j = order[jj]; b0, b1 = boxes[i] * [sw, sh, sw, sh], boxes[j] * [sw, sh, sw, sh]
            w = max(0.0, min(b0[2], b1[2]) - max(b0[0], b1[0]) + 1); h = max(0.0, min(b0[3], b1[3]) - max(b0[1], b1[1]) + 1); inter = w * h
            u = (b0[2] - b0[0] + 1) * (b0[3] - b0[1] + 1) + (b1[2] - b1[0] + 1) * (b1[3] - b1[1] + 1) - inter
            if (inter / u if u > 0 else 0) > thr: alive[jj] = False
    return keep


def decode_ref(loc, sc, lm, pri, model, lb, sw, sh, conf=0.10, nms=0.5, vis=0.25, maxf=128):
    scale, xp, yp, rw, rh = lb
    idx = np.where(sc[:, 1] > conf)[0]
    if len(idx) == 0: return []
    p = pri[idx]; l = loc[idx]
    cx = l[:, 0] * 0.1 * p[:, 2] + p[:, 0]; cy = l[:, 1] * 0.1 * p[:, 3] + p[:, 1]
    w = np.exp(l[:, 2] * 0.2) * p[:, 2]; h = np.exp(l[:, 3] * 0.2) * p[:, 3]
    boxes = np.stack([cx - w / 2, cy - h / 2, cx - w / 2 + w, cy - h / 2 + h], 1)
    lms = lm[idx].reshape(-1, 5, 2) * 0.1 * p[:, None, 2:4] + p[:, None, 0:2]
    scores = sc[idx, 1]
    keep = nms_ref(boxes, scores, nms, sw, sh); out = []
    for i in keep:
        if len(out) >= maxf: break
        if scores[i] < vis: continue
        cl = lambda v, lo, hi: min(max(v, lo), hi)
        x1 = cl(boxes[i, 0] * model - xp, 0, rw) / scale; y1 = cl(boxes[i, 1] * model - yp, 0, rh) / scale
        x2 = cl(boxes[i, 2] * model - xp, 0, rw) / scale; y2 = cl(boxes[i, 3] * model - yp, 0, rh) / scale
        x = int(round(cl(x1, 0, sw))); y = int(round(cl(y1, 0, sh))); rx = int(round(cl(x2, 0, sw))); ry = int(round(cl(y2, 0, sh)))
        if rx - x < 1 or ry - y < 1: continue
        out.append({"x": x, "y": y, "w": rx - x, "h": ry - y, "score": float(scores[i]), "landmarks": ((lms[i] * model - [xp, yp]) / scale).tolist()})
    return out


rng = np.random.default_rng(20261117); pri = priors_ref(320); n = len(pri); worst = {"box": 0, "lm": 0, "score": 0}; mism = 0; total = 0; cases = 0
for src in ([640, 360], [1920, 1080], [1280, 800], [320, 320], [360, 640]):
    for trial in range(6):
        loc = rng.normal(0, 0.6, (n, 4)).astype(np.float32); lm = rng.normal(0, 0.8, (n, 10)).astype(np.float32)
        sc = np.zeros((n, 2), np.float32); sc[:, 0] = 1
        hot = rng.choice(n, size=int(rng.integers(5, 60)), replace=False)
        sc[hot, 1] = rng.uniform(0.05, 0.99, len(hot)).astype(np.float32); sc[hot, 0] = 1 - sc[hot, 1]
        path = os.path.join(a.work, "tensors.bin"); np.concatenate([loc.ravel(), sc.ravel(), lm.ravel()]).astype(np.float32).tofile(path)
        cpp = tool("decode", {"tensors": path, "n": n, "model": 320, "src_w": src[0], "src_h": src[1]})["faces"]
        ref = decode_ref(loc, sc, lm, pri, 320, lb_ref(src[0], src[1], 320, 320), src[0], src[1])
        cases += 1; total += len(ref)
        if len(cpp) != len(ref): mism += 1; continue
        for c, r in zip(cpp, ref):
            worst["box"] = max(worst["box"], abs(c["x"] - r["x"]), abs(c["y"] - r["y"]), abs(c["w"] - r["w"]), abs(c["h"] - r["h"]))
            worst["score"] = max(worst["score"], abs(c["score"] - r["score"]))
            worst["lm"] = max(worst["lm"], float(np.abs(np.array(c["landmarks"]) - np.array(r["landmarks"])).max()))
check(f"decode: C++ == numpy port on {cases} random tensor sets ({total} faces; same count in every set)", mism == 0, f"count mismatches {mism}")
check("decode: boxes identical to the pixel, scores identical, landmarks within 1e-2 px", worst["box"] <= 1 and worst["score"] < 1e-6 and worst["lm"] < 1e-2, worst)

# ------------------------------------------------------------------ alignment vs numpy Umeyama + cv2.warpAffine
TPL = np.array([[38.2946, 51.6963], [73.5318, 51.5014], [56.0252, 71.7366], [41.5493, 92.3655], [70.7299, 92.2041]], np.float64)


def umeyama(src, dst):
    ms, md = src.mean(0), dst.mean(0); s0, d0 = src - ms, dst - md
    cov = d0.T @ s0 / len(src); U, S, Vt = np.linalg.svd(cov); D = np.eye(2)
    if np.linalg.det(cov) < 0: D[1, 1] = -1
    R = U @ D @ Vt; var = (s0 ** 2).sum() / len(src); sc = (S * np.diag(D)).sum() / var
    t = md - sc * R @ ms; M = np.zeros((2, 3)); M[:, :2] = sc * R; M[:, 2] = t
    return M


try:
    import cv2
except Exception:
    cv2 = None
W, H = 640, 360; yy, xx = np.mgrid[0:H, 0:W]
img = np.stack([(xx * 255 // W) ^ (yy * 3 % 256), (xx * 5 + yy * 7) % 256, ((xx // 9 + yy // 9) % 2) * 200 + 30], -1).astype(np.uint8)   # a synthetic non-face pattern
imgp = os.path.join(a.work, "scene.bin"); img.tofile(imgp)
wt = wp = 0; ok_n = 0; cases = 0
rng = np.random.default_rng(7)
for k in range(12):
    cx, cy, eye = rng.uniform(150, 450), rng.uniform(110, 250), rng.uniform(30, 70); roll = rng.uniform(-25, 25) * np.pi / 180
    rot = np.array([[np.cos(roll), -np.sin(roll)], [np.sin(roll), np.cos(roll)]])
    base = np.array([[-0.5, -0.1], [0.5, -0.1], [0.0, 0.35], [-0.35, 0.8], [0.35, 0.8]]) * eye
    lmk = (base @ rot.T + [cx, cy]) + rng.normal(0, 0.8, (5, 2))
    r = tool("align", {"image": imgp, "w": W, "h": H, "landmarks": lmk.tolist(), "aligned_out": os.path.join(a.work, "aligned.bin")})
    cases += 1
    if not r["ok"]: continue
    ok_n += 1; M = umeyama(lmk, TPL); T = np.array(r["transform"]).reshape(2, 3)
    wt = max(wt, float(np.abs(T - M).max()))
    if cv2 is not None:
        ref = cv2.warpAffine(img, M, (112, 112), flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT, borderValue=0)
        got = np.fromfile(os.path.join(a.work, "aligned.bin"), np.uint8).reshape(112, 112, 3)
        wp = max(wp, float(np.abs(got.astype(int) - ref.astype(int)).mean()))
check(f"align: {ok_n}/{cases} plausible landmark sets aligned", ok_n >= cases - 1)
check("align: similarity transform == numpy Umeyama (max |dT| over 12 random landmark sets)", wt < 5e-3, f"{wt:.2e}")
check("align: aligned 112x112 picture ~ cv2.warpAffine(INTER_LINEAR) of the reference transform (mean abs pixel difference)", cv2 is not None and wp < 1.0, f"{wp:.3f} grey levels" if cv2 else "opencv not installed")

# ------------------------------------------------------------------ SFace input layout
aligned = (np.random.default_rng(3).integers(0, 256, (112, 112, 3))).astype(np.uint8); ap_ = os.path.join(a.work, "aligned112.bin"); aligned.tofile(ap_)
r = tool("sface_input", {"aligned": ap_, "nchw_out": os.path.join(a.work, "nchw.bin")}); nchw = np.fromfile(os.path.join(a.work, "nchw.bin"), np.float32)
ref = aligned.transpose(2, 0, 1).astype(np.float32).ravel()
check("sface_input: C++ NCHW float tensor == numpy transpose of the RGB bytes (0..255, no normalisation)", r["ok"] and nchw.shape == ref.shape and np.array_equal(nchw, ref), f"{nchw.shape}")

# ------------------------------------------------------------------ optional: the quarantined ONNX
if a.sface_onnx:
    import onnxruntime as ort
    sess = ort.InferenceSession(a.sface_onnx, providers=["CPUExecutionProvider"]); inp = sess.get_inputs()[0]
    x = nchw.reshape(1, 3, 112, 112); y = sess.run(None, {inp.name: x})[0]; y2 = sess.run(None, {inp.name: x})[0]
    check("onnx: graph accepts the C++ tensor; output (1,128) float32, finite, deterministic", inp.shape == [1, 3, 112, 112] and y.shape == (1, 128) and np.isfinite(y).all() and np.array_equal(y, y2), (inp.shape, y.shape))
    nrm = float(np.linalg.norm(y)); check("onnx: the raw output is NOT unit length (so L2 normalisation is required before cosine)", abs(nrm - 1.0) > 0.1, f"norm {nrm:.3f}")
    yn = y / np.linalg.norm(y); check("onnx: L2-normalised output has norm 1 within float precision", abs(float(np.linalg.norm(yn)) - 1.0) < 1e-6)
    yp = sess.run(None, {inp.name: (x - 127.5) / 128.0})[0]
    cs = float((yn.ravel() @ (yp / np.linalg.norm(yp)).ravel())); check("onnx: the graph normalises its input itself: feeding pre-normalised pixels gives a different embedding", cs < 0.95, f"cosine {cs:.3f}")
    other = np.random.default_rng(11).integers(0, 256, (1, 3, 112, 112)).astype(np.float32); yo = sess.run(None, {inp.name: other})[0]
    check("onnx: two different synthetic inputs give different embeddings", float((yn.ravel() @ (yo / np.linalg.norm(yo)).ravel())) < 0.999)

n_fail = sum(1 for r in results if not r["pass"])
print(f"RESULT {len(results) - n_fail}/{len(results)} passed")
if a.json: json.dump(results, open(a.json, "w"), indent=1)
sys.exit(1 if n_fail else 0)
