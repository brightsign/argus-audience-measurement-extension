"""Tiny STAND-IN ONNX models for the host-pipeline self-tests. They are generated here (fixed seeds), contain no third-party weights and are NOT face models: the 'detector' emits constant
tensors that decode to a given list of boxes; the 'embedder' is a fixed random projection of the pooled input. They exercise the real ONNX Runtime path (names, shapes, dtypes, decode,
alignment, normalisation, gates) without any face and without any real weights."""
import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

STRIDES = (8, 16, 32)


def _save(graph, path):
    m = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)]); m.ir_version = 8
    onnx.checker.check_model(m); onnx.save(m, path)


def yunet_tensors(faces, in_w=640, in_h=640):
    """faces: list of dict(x,y,w,h,score,landmarks[5][2]) in INPUT pixels -> dict of numpy tensors named like YuNet's outputs (analytic inverse of the decode)."""
    t = {}
    for st in STRIDES:
        A = (in_w // st) * (in_h // st)
        t[f"cls_{st}"] = np.zeros((1, A, 1), np.float32); t[f"obj_{st}"] = np.zeros((1, A, 1), np.float32)
        t[f"bbox_{st}"] = np.zeros((1, A, 4), np.float32); t[f"kps_{st}"] = np.zeros((1, A, 10), np.float32)
    for f in faces:
        side = max(f["w"], f["h"]); st = 8 if side <= 40 else (16 if side <= 100 else 32)
        cx, cy = f["x"] + f["w"] / 2, f["y"] + f["h"] / 2; cols = in_w // st
        col, row = min(max(int(cx / st), 0), cols - 1), min(max(int(cy / st), 0), in_h // st - 1); i = row * cols + col
        t[f"cls_{st}"][0, i, 0] = f["score"]; t[f"obj_{st}"][0, i, 0] = f["score"]
        t[f"bbox_{st}"][0, i] = [cx / st - col, cy / st - row, np.log(f["w"] / st), np.log(f["h"] / st)]
        for n, (px, py) in enumerate(f["landmarks"]):
            t[f"kps_{st}"][0, i, 2 * n] = px / st - col; t[f"kps_{st}"][0, i, 2 * n + 1] = py / st - row
    return t


def make_yunet(path, faces, in_w=640, in_h=640, dynamic=False):
    """Input [1,3,H,W] float32 (fixed like 2023mar, or symbolic like 2026may) -> 12 outputs. Constant tensors + 0*mean(input) so that the graph really consumes its input."""
    t = yunet_tensors(faces, in_w, in_h)
    shape = [1, 3, "height", "width"] if dynamic else [1, 3, in_h, in_w]
    X = helper.make_tensor_value_info("input", TensorProto.FLOAT, shape)
    nodes = [helper.make_node("ReduceMean", ["input"], ["m"], keepdims=0), helper.make_node("Mul", ["m", "zero"], ["z"])]
    inits = [numpy_helper.from_array(np.array(0.0, np.float32), "zero")]; outs = []
    for k, v in t.items():
        inits.append(numpy_helper.from_array(v, "c_" + k)); nodes.append(helper.make_node("Add", ["c_" + k, "z"], [k]))
        outs.append(helper.make_tensor_value_info(k, TensorProto.FLOAT, list(v.shape) if not dynamic else [1, "anchors", v.shape[2]]))
    _save(helper.make_graph(nodes, "standin_yunet", [X], outs, inits), path)


def make_sface(path, dim=128, mode="ok", seed=3):
    """data [1,3,112,112] -> (x-127.5)/128 -> AveragePool 14 -> Flatten (192) -> fixed random Gemm -> fc1 [1,dim]. mode: ok | nan | zero."""
    rng = np.random.default_rng(seed)
    W = rng.normal(0, 1, (192, dim)).astype(np.float32); b = np.zeros(dim, np.float32)
    X = helper.make_tensor_value_info("data", TensorProto.FLOAT, [1, 3, 112, 112]); Y = helper.make_tensor_value_info("fc1", TensorProto.FLOAT, [1, dim])
    inits = [numpy_helper.from_array(np.array(127.5, np.float32), "mean"), numpy_helper.from_array(np.array(1 / 128, np.float32), "sc"), numpy_helper.from_array(W, "W"), numpy_helper.from_array(b, "b")]
    nodes = [helper.make_node("Sub", ["data", "mean"], ["s"]), helper.make_node("Mul", ["s", "sc"], ["n"]), helper.make_node("AveragePool", ["n"], ["p"], kernel_shape=[14, 14], strides=[14, 14]),
             helper.make_node("Flatten", ["p"], ["f"], axis=1), helper.make_node("Gemm", ["f", "W", "b"], ["g"])]
    last = "g"
    if mode == "zero":
        inits.append(numpy_helper.from_array(np.array(0.0, np.float32), "z0")); nodes.append(helper.make_node("Mul", ["g", "z0"], ["fc1"]))
    elif mode == "nan":
        inits.append(numpy_helper.from_array(np.array(np.nan, np.float32), "nn")); nodes.append(helper.make_node("Add", ["g", "nn"], ["fc1"]))
    else:
        nodes.append(helper.make_node("Identity", [last], ["fc1"]))
    _save(helper.make_graph(nodes, "standin_sface", [X], [Y], inits), path)


def person_face_image(person, size, noise_seed, W=640, H=360, cx=320, cy=180):
    """SYNTHETIC non-face picture: grey frame with a size x size square carrying a person-specific seeded colour pattern (+ small per-image noise). Returns (image, face dict)."""
    import cv2
    rng = np.random.default_rng(1000 + person)
    pat = rng.integers(40, 220, (6, 6, 3), dtype=np.uint8)
    sq = cv2.resize(pat, (size, size), interpolation=cv2.INTER_CUBIC).astype(np.int16)
    sq += np.random.default_rng(noise_seed).integers(-6, 7, sq.shape, dtype=np.int16)
    img = np.full((H, W, 3), 110, np.uint8); x0, y0 = cx - size // 2, cy - size // 2
    img[y0:y0 + size, x0:x0 + size] = np.clip(sq, 0, 255).astype(np.uint8)
    f = {"x": x0, "y": y0, "w": size, "h": size, "score": 0.95,
         "landmarks": [[x0 + .30 * size, y0 + .38 * size], [x0 + .70 * size, y0 + .38 * size], [x0 + .50 * size, y0 + .58 * size], [x0 + .35 * size, y0 + .78 * size], [x0 + .65 * size, y0 + .78 * size]]}
    return img, f
