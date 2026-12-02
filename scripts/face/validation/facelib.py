"""Shared numpy / OpenCV reference code for the Face Search validation procedures (host only).

Independent of the C++ implementation on purpose: scripts/face/face_numeric_validation.py proves the two agree.
No image of a person is read by this module; callers decide what to feed it (approved media only, see docs/FACE_TEST_MEDIA_REQUIREMENTS.md).
"""
import json, math
import numpy as np

TPL = np.array([[38.2946, 51.6963], [73.5318, 51.5014], [56.0252, 71.7366], [41.5493, 92.3655], [70.7299, 92.2041]], np.float64)


def priors(size=320):
    out = []
    for step, mins in zip((8, 16, 32), ((16, 32), (64, 128), (256, 512))):
        f = int(math.ceil(size / step))
        for i in range(f):
            for j in range(f):
                for m in mins:
                    out.append([(j + 0.5) * step / size, (i + 0.5) * step / size, m / size, m / size])
    return np.array(out, np.float32)


def letterbox_params(sw, sh, dw=320, dh=320):
    rw, rh = dw, dh
    a, b = dw / sw, dh / sh
    if a < b:
        scale = np.float32(a); rh = int(sh * scale)
    else:
        scale = np.float32(b); rw = int(sw * scale)
    if rw % 4: rw -= rw % 4
    if rh % 2: rh -= rh % 2
    left = top = 0
    if a < b:
        top = (dh - rh) // 2
        if top % 2: top = max(0, top - top % 2)
    else:
        left = (dw - rw) // 2
        if left % 2: left = max(0, left - left % 2)
    return float(scale), left, top, rw, rh


def letterbox(img_rgb, size=320, bg=114):
    import cv2
    h, w = img_rgb.shape[:2]
    s, xp, yp, rw, rh = letterbox_params(w, h, size, size)
    out = np.full((size, size, 3), bg, np.uint8)
    out[yp:yp + rh, xp:xp + rw] = cv2.resize(img_rgb, (rw, rh), interpolation=cv2.INTER_LINEAR)
    return out, (s, xp, yp, rw, rh)


def decode(loc, sc, lm, pri, model, lb, sw, sh, conf=0.10, nms=0.5, vis=0.25, maxf=128):
    scale, xp, yp, rw, rh = lb
    idx = np.where(sc[:, 1] > conf)[0]
    if len(idx) == 0:
        return []
    p = pri[idx]; l = loc[idx]
    cx = l[:, 0] * 0.1 * p[:, 2] + p[:, 0]; cy = l[:, 1] * 0.1 * p[:, 3] + p[:, 1]
    w = np.exp(l[:, 2] * 0.2) * p[:, 2]; h = np.exp(l[:, 3] * 0.2) * p[:, 3]
    boxes = np.stack([cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2], 1)
    lms = lm[idx].reshape(-1, 5, 2) * 0.1 * p[:, None, 2:4] + p[:, None, 0:2]
    scores = sc[idx, 1]
    order = list(np.argsort(-scores, kind="stable")); alive = [True] * len(order); keep = []
    for ii, i in enumerate(order):
        if not alive[ii]:
            continue
        keep.append(i)
        for jj in range(ii + 1, len(order)):
            if not alive[jj]:
                continue
            j = order[jj]; b0, b1 = boxes[i] * [sw, sh, sw, sh], boxes[j] * [sw, sh, sw, sh]
            iw = max(0.0, min(b0[2], b1[2]) - max(b0[0], b1[0]) + 1); ih = max(0.0, min(b0[3], b1[3]) - max(b0[1], b1[1]) + 1); inter = iw * ih
            u = (b0[2] - b0[0] + 1) * (b0[3] - b0[1] + 1) + (b1[2] - b1[0] + 1) * (b1[3] - b1[1] + 1) - inter
            if (inter / u if u > 0 else 0) > nms:
                alive[jj] = False
    out = []
    for i in keep:
        if len(out) >= maxf:
            break
        if scores[i] < vis:
            continue
        cl = lambda v, lo, hi: min(max(v, lo), hi)
        x1 = cl(boxes[i, 0] * model - xp, 0, rw) / scale; y1 = cl(boxes[i, 1] * model - yp, 0, rh) / scale
        x2 = cl(boxes[i, 2] * model - xp, 0, rw) / scale; y2 = cl(boxes[i, 3] * model - yp, 0, rh) / scale
        x, y = cl(x1, 0, sw), cl(y1, 0, sh); rx, ry = cl(x2, 0, sw), cl(y2, 0, sh)
        if rx - x < 1 or ry - y < 1:
            continue
        out.append({"box": [x, y, rx - x, ry - y], "score": float(scores[i]), "landmarks": ((lms[i] * model - [xp, yp]) / scale).tolist()})
    return out


def tile_origins(w, h, tile=320, overlap=48):
    if w < tile or h < tile:
        return []
    step = max(1, tile - overlap)

    def axis(n):
        if n == tile:
            return [0]
        k = math.ceil((n - tile) / step)
        return [int(round(i * (n - tile) / k)) for i in range(k + 1)]
    return [(x, y) for y in axis(h) for x in axis(w)]


def iou_xywh(a, b):
    ax2, ay2, bx2, by2 = a[0] + a[2], a[1] + a[3], b[0] + b[2], b[1] + b[3]
    iw, ih = max(0, min(ax2, bx2) - max(a[0], b[0])), max(0, min(ay2, by2) - max(a[1], b[1]))
    inter = iw * ih; u = a[2] * a[3] + b[2] * b[3] - inter
    return inter / u if u > 0 else 0.0


class RetinaOnnx:
    """Host reference detector: the RetinaFace ONNX that Rockchip's zoo converted into our shipped RKNN.
    Input NCHW float, trained on BGR images minus the mean (104,117,123) (the RKNN build bakes the mean in, the ONNX needs it outside); the score output is already softmaxed."""

    def __init__(self, onnx_path, channel_order="rgb", mean=(104.0, 117.0, 123.0)):
        import onnxruntime as ort
        self.s = ort.InferenceSession(onnx_path, providers=["CPUExecutionProvider"])
        self.name = self.s.get_inputs()[0].name
        self.order = channel_order; self.mean = np.array(mean, np.float32); self.pri = priors(320); self.inferences = 0

    def _run(self, patch_rgb):
        x = patch_rgb[..., ::-1] if self.order == "bgr" else patch_rgb              # channel order fed to the network
        x = (x.astype(np.float32) - self.mean).transpose(2, 0, 1)[None]
        self.inferences += 1
        loc, sc, lm = self.s.run(None, {self.name: x})
        return loc[0], sc[0], lm[0]

    def detect(self, img_rgb, mode="whole", overlap=48, **kw):
        h, w = img_rgb.shape[:2]
        tiles = tile_origins(w, h, 320, overlap) if mode == "tiles" else []
        if not tiles:
            lbimg, lb = letterbox(img_rgb)
            loc, sc, lm = self._run(lbimg)
            return decode(loc, sc, lm, self.pri, 320, lb, w, h, **kw)
        allf = []
        for (tx, ty) in tiles:
            loc, sc, lm = self._run(img_rgb[ty:ty + 320, tx:tx + 320])
            for f in decode(loc, sc, lm, self.pri, 320, (1.0, 0, 0, 320, 320), 320, 320, **kw):
                x, y, bw, bh = f["box"]
                if (tx > 0 and x <= 2) or (tx + 320 < w and x + bw >= 318) or (ty > 0 and y <= 2) or (ty + 320 < h and y + bh >= 318):
                    continue                                                            # cut by an internal tile border: left to the neighbour
                f["box"] = [x + tx, y + ty, bw, bh]; f["landmarks"] = [[a + tx, b + ty] for a, b in f["landmarks"]]; allf.append(f)
        allf.sort(key=lambda f: -f["score"]); keep = []
        for f in allf:
            if all(iou_xywh(f["box"], k["box"]) <= 0.5 for k in keep):
                keep.append(f)
        return keep


def umeyama(src, dst=TPL):
    src = np.asarray(src, np.float64)
    ms, md = src.mean(0), dst.mean(0); s0, d0 = src - ms, dst - md
    cov = d0.T @ s0 / len(src); U, S, Vt = np.linalg.svd(cov); D = np.eye(2)
    if np.linalg.det(cov) < 0:
        D[1, 1] = -1
    R = U @ D @ Vt; sc = (S * np.diag(D)).sum() / ((s0 ** 2).sum() / len(src))
    M = np.zeros((2, 3)); M[:, :2] = sc * R; M[:, 2] = md - sc * R @ ms
    return M


def align(img_rgb, landmarks):
    import cv2
    M = umeyama(landmarks)
    return cv2.warpAffine(img_rgb, M, (112, 112), flags=cv2.INTER_LINEAR), M


def cosine_matrix(a, b):
    a = a / np.linalg.norm(a, axis=1, keepdims=True); b = b / np.linalg.norm(b, axis=1, keepdims=True)
    return a @ b.T


def auc_eer(genuine, impostor):
    """AUC (probability that a genuine pair scores above an impostor pair; ties count half) and the equal-error rate."""
    g, i = np.sort(np.asarray(genuine, float)), np.sort(np.asarray(impostor, float))
    if len(g) == 0 or len(i) == 0:
        return float("nan"), float("nan")
    lo = np.searchsorted(i, g, side="left"); hi = np.searchsorted(i, g, side="right")
    auc = float(np.mean((lo + 0.5 * (hi - lo)) / len(i)))
    thr = np.unique(np.concatenate([g, i]))
    fnmr = np.array([(g < t).mean() for t in thr]); fmr = np.array([(i >= t).mean() for t in thr])
    k = int(np.argmin(np.abs(fnmr - fmr)))
    return auc, float((fnmr[k] + fmr[k]) / 2)


def load_manifest(path):
    return json.load(open(path))
