#!/usr/bin/env python3
"""Generates the GENERATED NON-FACE input tensors of the synthetic NPU smoke test (no image, no face, no model weights are read).

  make_synthetic_inputs.py OUT_DIR [--seed 7]

Writes
  OUT_DIR/npu_synthetic_inputs.bin   "NPUSYN01" + u32 ny + u32 ns + ny*[3,384,640] uint8 NCHW BGR + ns*[3,112,112] uint8 NCHW RGB   (what face_npu_smoke --synthetic reads)
  OUT_DIR/yunet_in.npz, sface_in.npz  the SAME integers as float32 (x [N,3,H,W]; yunet also src_w=640, src_h=360) for compare_onnx_rknn.py / the ONNX reference
  OUT_DIR/npu_synthetic_inputs.sha256
Equivalence: every value is an integer 0..255. The ONNX Runtime reference receives it as float32; the RKNN runner on the device converts the same float to uint8 with lround (exact for integers) and
feeds NHWC uint8 (BGR for YuNet, RGB for SFace). YuNet frames are 640x360 content with symmetric 12 px zero padding top and bottom inside the 640x384 canvas (the approved geometry); the
SFace tensors are 112x112 aligned-face-shaped noise/gradients (they are not faces)."""
import argparse, hashlib, os, struct
import numpy as np

ap = argparse.ArgumentParser(); ap.add_argument("out"); ap.add_argument("--seed", type=int, default=7); a = ap.parse_args()
os.makedirs(a.out, exist_ok=True)
r = np.random.default_rng(a.seed)
Y = []
for k in range(8):
    x = np.zeros((3, 384, 640), np.float32)                       # rows 0..11 and 372..383 stay 0 (symmetric padding of the 640x360 content)
    if k % 4 == 0: x[:, 12:372, :] = r.integers(0, 256, (3, 360, 640))
    elif k % 4 == 1: x[:, 12:372, :] = np.rint(np.linspace(0, 255, 640))[None, None, :]
    elif k % 4 == 2:
        for i in range(0, 360, 40):
            for j in range(0, 640, 40): x[:, 12 + i:12 + i + 40, j:j + 40] = r.integers(0, 256, 3)[:, None, None]
    else: x[:, 12:372, :] = r.integers(100, 160)
    Y.append(x)
Y = np.stack(Y)
S = np.concatenate([r.integers(0, 256, (6, 3, 112, 112)).astype(np.float32), np.tile(np.rint(np.linspace(0, 255, 112, dtype=np.float32))[None, None, None, :], (2, 3, 112, 1))])
assert (Y == np.rint(Y)).all() and (S == np.rint(S)).all() and Y.min() >= 0 and Y.max() <= 255 and S.min() >= 0 and S.max() <= 255
blob = b"NPUSYN01" + struct.pack("<II", len(Y), len(S)) + Y.astype(np.uint8).tobytes() + S.astype(np.uint8).tobytes()
open(os.path.join(a.out, "npu_synthetic_inputs.bin"), "wb").write(blob)
np.savez(os.path.join(a.out, "yunet_in.npz"), x=Y, src_w=640, src_h=360); np.savez(os.path.join(a.out, "sface_in.npz"), x=S)
h = hashlib.sha256(blob).hexdigest(); open(os.path.join(a.out, "npu_synthetic_inputs.sha256"), "w").write(h + "  npu_synthetic_inputs.bin\n")
print("inputs sha256", h, "yunet", Y.shape, "sface", S.shape)
