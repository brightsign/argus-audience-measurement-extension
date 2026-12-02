#!/usr/bin/env python3
"""Generates the STAND-IN ONNX graphs for the host ONNX backend tests into DIR (generated, fixed seeds, no third-party weights, NOT face models) and DIR/standin.json with their SHA-256 values.

  yunet_one.onnx      emits one face (box 240,80,160x160; landmarks at the usual fractions) for ANY input; YuNet's 12 output tensors, fixed 640x640 input
  yunet_two.onnx      emits two faces (60,100,120x120 and 420,100,120x120)
  yunet_none.onnx     emits no face
  sface_ok.onnx       data [1,3,112,112] -> (x-127.5)/128 -> AveragePool 14 -> fixed random projection -> fc1 [1,128] (a different 8x8 colour layout gives a different vector)
  sface_nan.onnx / sface_zero.onnx   non-finite / all-zero output
  garbage.onnx        bytes that are not an ONNX graph
"""
import hashlib, importlib.util, json, os, sys

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("standin_models", os.path.join(here, "..", "..", "..", "scripts", "face", "tests", "standin_models.py"))
sm = importlib.util.module_from_spec(spec); spec.loader.exec_module(sm)


def face(x, y, s):
    return {"x": x, "y": y, "w": s, "h": s, "score": 0.95,
            "landmarks": [[x + .30 * s, y + .38 * s], [x + .70 * s, y + .38 * s], [x + .50 * s, y + .58 * s], [x + .35 * s, y + .78 * s], [x + .65 * s, y + .78 * s]]}


# The graphs below use only operators OpenCV 4.6 dnn imports reliably (Conv, Pool, Sub/Mul/Add, Flatten): the generic stand-ins of scripts/face/tests/standin_models.py (Gemm, keepdims=0 ReduceMean) target ONNX Runtime.
import numpy as np, onnx
from onnx import TensorProto, helper, numpy_helper


def save(graph, path):
    m = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)]); m.ir_version = 8; onnx.checker.check_model(m); onnx.save(m, path)


def make_yunet_dnn(path, faces):
    t = sm.yunet_tensors(faces, 640, 640)
    X = helper.make_tensor_value_info("input", TensorProto.FLOAT, [1, 3, 640, 640])
    z0 = numpy_helper.from_array(np.zeros((1, 3, 1, 1), np.float32), "w0")          # 1x1 conv with zero weights: a scalar-zero field that really consumes the input
    nodes = [helper.make_node("Conv", ["input", "w0"], ["c0"], kernel_shape=[1, 1]), helper.make_node("GlobalAveragePool", ["c0"], ["g0"])]   # g0: [1,1,1,1] zeros
    inits = [z0]; outs = []
    for k, v in t.items():                                  # the constant is the BIAS of a 1x1 conv over the 1x1 field g0 (zero weights): [1,A*k,1,1] -> Reshape [1,A,k]
        n = int(np.prod(v.shape))
        inits.append(numpy_helper.from_array(np.zeros((n, 1, 1, 1), np.float32), "w_" + k)); inits.append(numpy_helper.from_array(v.reshape(n), "b_" + k)); inits.append(numpy_helper.from_array(np.array(v.shape, np.int64), "shp_" + k))
        nodes.append(helper.make_node("Conv", ["g0", "w_" + k, "b_" + k], ["a_" + k], kernel_shape=[1, 1])); nodes.append(helper.make_node("Reshape", ["a_" + k, "shp_" + k], [k]))
        outs.append(helper.make_tensor_value_info(k, TensorProto.FLOAT, list(v.shape)))
    save(helper.make_graph(nodes, "standin_yunet_dnn", [X], outs, inits), path)


def make_sface_dnn(path, dim=128, mode="ok", seed=3):
    rng = np.random.default_rng(seed)
    W = rng.normal(0, 0.1, (dim, 3, 8, 8)).astype(np.float32)                           # fixed random projection of the 8x8x3 pooled colour layout
    X = helper.make_tensor_value_info("data", TensorProto.FLOAT, [1, 3, 112, 112]); Y = helper.make_tensor_value_info("fc1", TensorProto.FLOAT, [1, dim])
    inits = [numpy_helper.from_array(np.array(127.5, np.float32), "mean"), numpy_helper.from_array(np.array(1 / 128, np.float32), "sc"), numpy_helper.from_array(W, "W")]
    nodes = [helper.make_node("Sub", ["data", "mean"], ["s"]), helper.make_node("Mul", ["s", "sc"], ["n"]), helper.make_node("AveragePool", ["n"], ["p"], kernel_shape=[14, 14], strides=[14, 14]),
             helper.make_node("Conv", ["p", "W"], ["g"], kernel_shape=[8, 8])]
    last = "g"
    if mode == "zero":
        inits.append(numpy_helper.from_array(np.array(0.0, np.float32), "z0")); nodes.append(helper.make_node("Mul", ["g", "z0"], ["h"])); last = "h"
    elif mode == "nan":
        inits.append(numpy_helper.from_array(np.array(np.nan, np.float32), "nn")); nodes.append(helper.make_node("Add", ["g", "nn"], ["h"])); last = "h"
    nodes.append(helper.make_node("Flatten", [last], ["fc1"], axis=1))
    save(helper.make_graph(nodes, "standin_sface_dnn", [X], [Y], inits), path)


out = sys.argv[1]; os.makedirs(out, exist_ok=True)
make_yunet_dnn(os.path.join(out, "yunet_one.onnx"), [face(240, 80, 160)])
make_yunet_dnn(os.path.join(out, "yunet_two.onnx"), [face(60, 100, 120), face(420, 100, 120)])
make_yunet_dnn(os.path.join(out, "yunet_none.onnx"), [])
make_sface_dnn(os.path.join(out, "sface_ok.onnx"), mode="ok")
make_sface_dnn(os.path.join(out, "sface_nan.onnx"), mode="nan")
make_sface_dnn(os.path.join(out, "sface_zero.onnx"), mode="zero")
open(os.path.join(out, "garbage.onnx"), "wb").write(b"this is not an onnx graph " * 40)
res = {n: hashlib.sha256(open(os.path.join(out, n), "rb").read()).hexdigest() for n in sorted(os.listdir(out)) if n.endswith(".onnx")}
json.dump(res, open(os.path.join(out, "standin.json"), "w"), indent=1)
print(json.dumps(res, indent=1))
