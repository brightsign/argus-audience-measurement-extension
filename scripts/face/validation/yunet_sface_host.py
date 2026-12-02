"""Host reference pipeline for the Face Search proof of concept: YuNet (detector, 5 landmarks) + SFace (embedder) over ONNX Runtime (CPU).

    image -> YuNet -> 5 landmarks -> quality gates -> 5-point alignment (112x112) -> SFace -> L2 normalisation -> cosine

It reuses facelib.py (template, Umeyama alignment, cosine, AUC/EER) and mirrors the decode of libvisualmemory's face_yunet.cpp (numpy twin; the shared facts are written at the top of
libs/visual-memory/include/visualmemory/face_yunet.h). It contains NO weights and reads no image by itself: callers choose the input.

APPROVAL GATE (docs/FACE_MODEL_USE_DECISION_YUNET_SFACE.md, docs/FACE_TEST_MEDIA_REQUIREMENTS.md): a model file is loaded for real-image work ONLY when an approval record names its exact SHA-256
(ModelApprovals.require). The only exception is smoke_nonface=True, used with generated non-face arrays (noise, gradients, solid colours); outputs are then watermarked.
"""
import datetime, hashlib, json, math, os, sys, time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import facelib

STRIDES = (8, 16, 32)
QUALITY_DEFAULTS = {"min_det_score": 0.60, "min_report_score": 0.25, "min_face_px": 40, "min_sharpness": 8.0}   # FaceQualityConfig (face_pipeline.h)
ALIGNER_DEFAULTS = {"min_eye_distance_px": 8.0, "max_eye_tilt_deg": 60.0, "max_outside_fraction": 0.35, "max_fit_residual": 0.35}
REJECT = {"low_score": "low_detection_score", "too_small": "face_too_small", "not_alignable": "not_alignable", "blurred": "too_blurred", "embed_failed": "embedding_failed"}
SMOKE_WATERMARK = "NON-BIOMETRIC SMOKE TEST: model weights NOT approved for real faces; generated non-face input only; no identity information"


class ApprovalError(RuntimeError):
    pass


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class ModelApprovals:
    """approvals.json: {"approvals": [{"model_name", "sha256", "scope": ["host_evaluation", ...], "approved_by", "reference", "date"}]}. A record counts only with every field filled in (no
    blanks or placeholder underscores), an ISO date not in the future, 'host_evaluation' in scope and a SHA-256 equal to the hash of the file being loaded."""

    def __init__(self, path=None, realface=False):
        """realface=True: the models are about to see REAL human faces; the record must then carry 'host_realface_evaluation'. The Stage A scope 'host_evaluation' alone never permits it."""
        self.realface = bool(realface)
        self.records = []
        if path:
            self.records = json.load(open(path)).get("approvals", [])

    def require(self, model_path, smoke_nonface=False):
        sha = sha256_file(model_path)
        ident = {"file": os.path.basename(model_path), "sha256": sha, "approved": False, "smoke_nonface": bool(smoke_nonface)}
        last_bad = None                                   # several records may name one hash (one per scope decision): the first COMPLETE one with the needed scope wins
        for r in self.records:
            if str(r.get("sha256", "")).lower() != sha:
                continue
            bad = [k for k in ("model_name", "approved_by", "reference", "date") if not str(r.get(k, "")).strip() or "__" in str(r.get(k, ""))]
            scope = r.get("scope", []); scope = [scope] if isinstance(scope, str) else scope
            try:
                d = datetime.date.fromisoformat(str(r.get("date")))
                if d > datetime.date.today():
                    bad.append("date in the future")
            except Exception:
                bad.append("date")
            need = "host_realface_evaluation" if (self.realface and not smoke_nonface) else "host_evaluation"
            if need not in scope:
                bad.append(f"scope lacks {need}")
            if bad:
                last_bad = f"approval record for {ident['file']} ({sha[:12]}) is incomplete: {bad}"
                continue
            ident.update(approved=True, model_name=r["model_name"], approved_by=r["approved_by"], reference=r["reference"], date=r["date"], scope=scope)
            return ident
        if smoke_nonface:
            ident["watermark"] = SMOKE_WATERMARK
            return ident
        if last_bad:
            raise ApprovalError(last_bad)
        raise ApprovalError(f"no approval record names SHA-256 {sha} ({ident['file']}); refusing to load a model for real-image work")


# ------------------------------------------------------------------------------------------------ YuNet
def yunet_geometry(sw, sh, in_w, in_h, allow_upscale=False, pad="topleft"):
    """pad: "topleft" (OpenCV FaceDetectorYN placement, zero padding right/bottom) or "symmetric" (centred, floor((in-resized)/2) zero pixels before the picture on each axis:
    640x360 in 640x384 -> 12 px top and bottom). Mapping back to the source: (v - pad) / scale. Mirror of visualmemory::yunet_geometry (face_yunet.cpp)."""
    if pad not in ("topleft", "symmetric"):
        raise ValueError("pad must be 'topleft' or 'symmetric'")
    s = min(in_w / sw, in_h / sh)
    if not allow_upscale:
        s = min(s, 1.0)
    rw, rh = min(in_w, max(1, int(round(sw * s)))), min(in_h, max(1, int(round(sh * s))))
    px, py = ((in_w - rw) // 2, (in_h - rh) // 2) if pad == "symmetric" else (0, 0)
    return {"scale": s, "resize_w": rw, "resize_h": rh, "in_w": in_w, "in_h": in_h, "src_w": sw, "src_h": sh, "pad_x": px, "pad_y": py, "pad": pad}


def yunet_input_bgr(img_rgb, g):
    """float32 NCHW, BGR, raw 0..255, resized into a zero canvas at (pad_x, pad_y) (top-left for pad="topleft"; OpenCV FaceDetectorYN: blobFromImage(BGR image, 1.0, size, 0, swapRB=false))."""
    import cv2
    im = img_rgb
    if g["resize_w"] != im.shape[1] or g["resize_h"] != im.shape[0]:
        im = cv2.resize(im, (g["resize_w"], g["resize_h"]), interpolation=cv2.INTER_LINEAR)
    canvas = np.zeros((g["in_h"], g["in_w"], 3), np.float32)
    px, py = g.get("pad_x", 0), g.get("pad_y", 0)
    canvas[py: py + im.shape[0], px: px + im.shape[1]] = im[..., ::-1]
    return np.ascontiguousarray(canvas.transpose(2, 0, 1)[None])


def yunet_decode(outs, g, score_thr=0.25, nms_thr=0.3, max_faces=128, min_box_px=4.0):
    """outs: dict name -> array for cls_/obj_/bbox_/kps_{8,16,32}. Returns (faces, rejected, error). Faces: {"box": [x,y,w,h] ints, "score", "landmarks": 5x[x,y] floats} in SOURCE pixels,
    landmark order = YuNet raw order = image-left eye first (see face_yunet.h)."""
    cands, rejected = [], []
    for st in STRIDES:
        cols, rows = g["in_w"] // st, g["in_h"] // st
        A = rows * cols
        cls, obj, bbox, kps = (np.asarray(outs[f"{k}_{st}"], np.float32) for k in ("cls", "obj", "bbox", "kps"))
        cls, obj = cls.reshape(-1), obj.reshape(-1); bbox = bbox.reshape(-1, 4); kps = kps.reshape(-1, 10)
        if cls.shape[0] != A or obj.shape[0] != A or bbox.shape[0] != A or kps.shape[0] != A:
            return [], rejected, f"stride {st}: tensor sizes {cls.shape[0]},{obj.shape[0]},{bbox.shape[0]},{kps.shape[0]}, expected anchors {A}"
        with np.errstate(invalid="ignore"):
            score = np.sqrt(np.clip(cls, 0, 1) * np.clip(obj, 0, 1))
            idx = np.where(score >= score_thr)[0]                               # NaN never passes
        for i in idx:
            r, c = divmod(int(i), cols); b = bbox[i]; k = kps[i].reshape(5, 2)
            with np.errstate(over="ignore", invalid="ignore"):
                cx, cy, w, h = (c + b[0]) * st, (r + b[1]) * st, float(np.exp(b[2])) * st, float(np.exp(b[3])) * st
            pxo, pyo = g.get("pad_x", 0), g.get("pad_y", 0)
            lm = np.stack([((k[:, 0] + c) * st - pxo) / g["scale"], ((k[:, 1] + r) * st - pyo) / g["scale"]], 1)
            if not (np.isfinite([cx, cy, w, h]).all() and np.isfinite(lm).all()):
                rejected.append({"reason": "non_finite_output", "score": float(score[i])}); continue
            cands.append({"score": float(score[i]), "x": (cx - w / 2 - pxo) / g["scale"], "y": (cy - h / 2 - pyo) / g["scale"], "w": w / g["scale"], "h": h / g["scale"], "lm": lm})
    cands.sort(key=lambda d: -d["score"]); keep = []
    for c in cands:
        if all(facelib.iou_xywh([c["x"], c["y"], c["w"], c["h"]], [k["x"], k["y"], k["w"], k["h"]]) <= nms_thr for k in keep):
            keep.append(c)
        if len(keep) >= max_faces:
            break
    faces = []
    for c in keep:
        x1, y1 = min(max(c["x"], 0), g["src_w"]), min(max(c["y"], 0), g["src_h"]); x2, y2 = min(max(c["x"] + c["w"], 0), g["src_w"]), min(max(c["y"] + c["h"], 0), g["src_h"])
        box = [int(round(x1)), int(round(y1)), int(round(x2 - x1)), int(round(y2 - y1))]
        if x2 <= x1 or y2 <= y1:
            rejected.append({"reason": "box_outside_image", "score": c["score"], "box": box}); continue
        if c["w"] < min_box_px or c["h"] < min_box_px:
            rejected.append({"reason": "box_too_small", "score": c["score"], "box": box}); continue
        faces.append({"box": box, "score": c["score"], "landmarks": c["lm"].tolist()})
    return faces, rejected, ""


class YuNetOnnx:
    def __init__(self, path, approvals, smoke_nonface=False, allow_upscale=False, score_thr=0.25, nms_thr=0.3, pad="topleft"):
        import onnxruntime as ort
        self.pad = pad
        self.identity = approvals.require(path, smoke_nonface)
        so = ort.SessionOptions(); so.log_severity_level = 3
        self.s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
        i = self.s.get_inputs()[0]; self.in_name = i.name; self.in_shape = list(i.shape)
        self.fixed = all(isinstance(d, int) for d in self.in_shape)
        self.out_names = [o.name for o in self.s.get_outputs()]
        need = {f"{k}_{st}" for k in ("cls", "obj", "bbox", "kps") for st in STRIDES}
        if not need <= set(self.out_names):
            raise RuntimeError(f"unexpected YuNet outputs {self.out_names}")
        self.allow_upscale, self.score_thr, self.nms_thr = allow_upscale, score_thr, nms_thr
        self.last_ms = 0.0; self.last_rejected = []

    def mode_tag(self):
        return ("yunet-fixed%dx%d" % (self.in_shape[3], self.in_shape[2]) if self.fixed else "yunet-dynamic") + ("-up" if self.allow_upscale else "") + ("-padsym" if self.pad == "symmetric" else "") + "-bgr255"

    def detect(self, img_rgb, min_score=None):
        h, w = img_rgb.shape[:2]
        if self.fixed:
            in_h, in_w = self.in_shape[2], self.in_shape[3]
        else:
            in_h, in_w = -(-h // 32) * 32, -(-w // 32) * 32                      # OpenCV pads the input up to a multiple of 32
        g = yunet_geometry(w, h, in_w, in_h, self.allow_upscale, self.pad)
        x = yunet_input_bgr(img_rgb, g)
        t0 = time.perf_counter(); res = self.s.run(None, {self.in_name: x}); self.last_ms = (time.perf_counter() - t0) * 1000
        faces, rej, err = yunet_decode(dict(zip(self.out_names, res)), g, max(self.score_thr, min_score or 0), self.nms_thr)
        if err:
            raise RuntimeError(err)
        self.last_rejected = rej
        return faces


# ------------------------------------------------------------------------------------------------ alignment + quality
def check_landmarks(L, cfg=ALIGNER_DEFAULTS):
    """Mirror of SimilarityAligner's plausibility checks. Returns a reason string or ''."""
    L = np.asarray(L, np.float64)
    if not np.isfinite(L).all():
        return "non-finite landmark"
    ex, ey = L[1] - L[0]; eye = math.hypot(ex, ey)
    if not eye >= cfg["min_eye_distance_px"]:
        return "eyes too close together (face too small)"
    if ex <= 0:
        return "landmark order implausible (eyes)"
    if abs(math.degrees(math.atan2(ey, ex))) > cfg["max_eye_tilt_deg"]:
        return "head roll too large"
    eyes_y, mouth_y = (L[0, 1] + L[1, 1]) / 2, (L[3, 1] + L[4, 1]) / 2
    if not (L[2, 1] > eyes_y and mouth_y > L[2, 1] - 0.05 * eye):
        return "landmark layout implausible (nose / mouth)"
    M = facelib.umeyama(L)
    pts = (M[:, :2] @ L.T).T + M[:, 2]
    res = np.mean(np.hypot(*(pts - facelib.TPL).T))
    if res / (facelib.TPL[1, 0] - facelib.TPL[0, 0]) > cfg["max_fit_residual"]:
        return "landmark layout does not fit a face"
    return ""


def align_face(img_rgb, L, cfg=ALIGNER_DEFAULTS):
    """Returns (aligned 112x112 RGB uint8 or None, reason). Cut-by-edge test: share of aligned pixels sampled outside the source (C++: > 0.35)."""
    import cv2
    why = check_landmarks(L, cfg)
    if why:
        return None, why
    M = facelib.umeyama(L)
    out = cv2.warpAffine(img_rgb, M, (112, 112), flags=cv2.INTER_LINEAR)
    ones = cv2.warpAffine(np.full(img_rgb.shape[:2], 255, np.uint8), M, (112, 112), flags=cv2.INTER_LINEAR)
    if float((ones < 255).mean()) > cfg["max_outside_fraction"]:
        return None, "face cut by the image edge"
    return out, ""


def laplacian_variance(rgb):
    g = (0.299 * rgb[..., 0] + 0.587 * rgb[..., 1] + 0.114 * rgb[..., 2]).astype(np.float64)
    if g.shape[0] < 3 or g.shape[1] < 3:
        return 0.0
    lap = 4 * g[1:-1, 1:-1] - g[1:-1, :-2] - g[1:-1, 2:] - g[:-2, 1:-1] - g[2:, 1:-1]
    return float(max(0.0, (lap ** 2).mean() - lap.mean() ** 2))


def normalise_embedding(v, dim):
    v = np.asarray(v, np.float32).reshape(-1)
    if v.size != dim:
        return None, "wrong dimension"
    if not np.isfinite(v).all():
        return None, "non-finite value"
    n = float(np.sqrt((v.astype(np.float64) ** 2).sum()))
    if not n > 1e-6:
        return None, "near-zero norm"
    return (v / n).astype(np.float32), ""


class SFaceOnnx:
    """Input `data` float32 [1,3,112,112], RGB, raw 0..255 (the graph subtracts 127.5 and scales by 1/128 itself); output [1,D] not normalised."""

    def __init__(self, path, approvals, smoke_nonface=False):
        import onnxruntime as ort
        self.identity = approvals.require(path, smoke_nonface)
        so = ort.SessionOptions(); so.log_severity_level = 3
        self.s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
        i, o = self.s.get_inputs()[0], self.s.get_outputs()[0]
        self.in_name, self.in_shape, self.out_name, self.out_shape = i.name, list(i.shape), o.name, list(o.shape)
        if self.in_shape[1:] != [3, 112, 112]:
            raise RuntimeError(f"unexpected embedder input shape {self.in_shape}")
        self.dim = self.out_shape[-1] if isinstance(self.out_shape[-1], int) else 0
        self.last_ms = 0.0

    def embed(self, aligned_rgb):
        x = np.ascontiguousarray(aligned_rgb.astype(np.float32).transpose(2, 0, 1)[None])         # RGB, 0..255, NCHW
        t0 = time.perf_counter(); y = self.s.run(None, {self.in_name: x})[0]; self.last_ms = (time.perf_counter() - t0) * 1000
        return y.reshape(-1)


class FacePipeline:
    """analyze(img_rgb) -> list of faces with status 'accepted' or a stable rejection code (the codes of face_pipeline.h) plus detail; accepted faces carry the L2-normalised embedding."""

    def __init__(self, det, emb, quality=None):
        self.det, self.emb = det, emb
        self.q = {**QUALITY_DEFAULTS, **(quality or {})}

    def analyze(self, img_rgb):
        out = []
        for f in sorted(self.det.detect(img_rgb, self.q["min_report_score"]), key=lambda d: -d["score"]):
            r = {"box": f["box"], "score": f["score"], "landmarks": f["landmarks"], "face_px": min(f["box"][2], f["box"][3]), "accepted": False, "reject_reason": "", "reject_detail": ""}
            out.append(r)
            if f["score"] < self.q["min_det_score"]:
                r.update(reject_reason=REJECT["low_score"], reject_detail=f"detector score {f['score']:.3f}"); continue
            if r["face_px"] < self.q["min_face_px"]:
                r.update(reject_reason=REJECT["too_small"], reject_detail=f"{r['face_px']} px < {self.q['min_face_px']} px"); continue
            al, why = align_face(img_rgb, f["landmarks"])
            if al is None:
                r.update(reject_reason=REJECT["not_alignable"], reject_detail=why); continue
            c = al[28:84, 28:84]                                                   # central half (112 // 4 .. + 56)
            r["sharpness"] = laplacian_variance(c)
            if r["sharpness"] < self.q["min_sharpness"]:
                r.update(reject_reason=REJECT["blurred"], reject_detail=f"sharpness {r['sharpness']:.2f}"); continue
            v, why = normalise_embedding(self.emb.embed(al), self.emb.dim)
            if v is None:
                r.update(reject_reason=REJECT["embed_failed"], reject_detail=why); continue
            r.update(accepted=True, embedding=v)
        return out


def read_image_rgb(path):
    import cv2
    im = cv2.imread(path, cv2.IMREAD_COLOR)
    if im is None:
        raise ValueError(f"cannot read image {path}")
    return im[..., ::-1].copy()


def synthetic_nonface(kind, w=640, h=360, seed=0):
    """Generated NON-FACE inputs for the smoke test: noise | gradient | solid | checker."""
    rng = np.random.default_rng(seed)
    if kind == "noise":
        return rng.integers(0, 256, (h, w, 3), dtype=np.uint8)
    if kind == "gradient":
        x = np.linspace(0, 255, w, dtype=np.float32)[None, :, None]; y = np.linspace(0, 255, h, dtype=np.float32)[:, None, None]
        return np.clip(np.concatenate([np.broadcast_to(x, (h, w, 1)), np.broadcast_to(y, (h, w, 1)), np.broadcast_to((x + y) / 2, (h, w, 1))], 2), 0, 255).astype(np.uint8)
    if kind == "solid":
        return np.full((h, w, 3), (90 + seed * 7) % 256, np.uint8)
    if kind == "checker":
        yy, xx = np.mgrid[0:h, 0:w]; return np.repeat((((xx // 16 + yy // 16) % 2) * 255).astype(np.uint8)[..., None], 3, 2)
    raise ValueError(kind)
