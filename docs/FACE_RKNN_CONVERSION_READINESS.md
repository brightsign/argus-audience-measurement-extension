# RKNN conversion readiness: YuNet + SFace (2026-11-26)

Readiness only. **No YuNet, SFace or AuraFace weight was converted**, nothing was installed on the XT5, and no approval exists (`FACE_MODEL_USE_DECISION_YUNET_SFACE.md`, approval block unsigned). The only conversions run are of **stand-ins**: the graph structure with deterministic random weights (no pretrained value), as already done for SFace in `FACE_SEARCH_MODELS.md`. `scripts/face/convert_face_model_rknn.py` still refuses without `--confirm-cleared` and a matching SHA-256 and was not run.

## 1. Tooling on this host

| item | status |
|---|---|
| `rknn_venv/` (repo parent dir) | `rknn-toolkit2 2.3.0` (= the player's `librknnrt 2.3.0`), `onnx 1.16.1`, Python 3.12; `from rknn.api import RKNN` imports; x86 simulator usable (used below) |
| `face_venv/` (default `python3`) | onnx 1.23.2, onnxruntime 1.25.0, numpy, scipy; no RKNN. Host reference pipeline runs here |
| PyPI | `rknn-toolkit2` 2.5.0 / 2.3.2 / 2.3.0 / 2.2.0 listed; a 2.5.0 wheel is cached in `/tmp/x` and was **not installed** (2.5.0 would not match the player runtime 2.3.0) |
| `rknn_model_zoo` | not on this host; not needed |
| On-device | `librknnrt 2.3.0` on the XT5; not touched |

## 2. Per-model assessment (static graph + stand-in conversion)

Operator inventories come from the static inspection in `FACE_MODEL_USE_DECISION_YUNET_SFACE.md` section 4 (`onnx.load`, opset 11).

**Operator support: what is and is not established.** I could not retrieve the official RKNN-Toolkit2 per-operator table (search returned release notes only: ONNX opset 12-19 stated as supported; Resize and Sigmoid mentioned in runtime release notes; nothing on PRelu/BatchNorm/Gemm; sources: github.com/airockchip/rknn-toolkit2 releases, github.com/rockchip-linux/rknpu2 README). The evidence below is therefore empirical (toolkit 2.3.0 accepted the graphs), **not** a citation of the support list.

| | YuNet 2023mar | YuNet 2026may | SFace 2021dec |
|---|---|---|---|
| Ops | Conv 53, Relu 15, MaxPool 4, Resize 2, Add 2, Transpose 12, Reshape 12, Sigmoid 6 | same | Sub, Mul, Conv 27, BatchNorm 29, PRelu 27, Dropout, Flatten, Gemm |
| Stand-in (random weights) FP16 rk3588 build with toolkit 2.3.0 | **builds**, `.rknn` 1,006,051 bytes, simulator runs, 12 outputs [1,6400/1600/400,1\|4\|10] in the ONNX order | builds with input fixed to 640x640, same size | builds, 19,654,124 bytes, every op supported, cosine 0.9999992 (earlier work) |
| Stand-in FP16 vs ONNX, input 0..1 | output cosine min 0.9996 (cls_8) to 1.0, all finite, `compare_onnx_rknn` tensor check passes | not repeated | min 0.9999992 |
| Stand-in, input 0..255 (the real input range) | **RKNN outputs non-finite**: ONNX activations reach 8e5 (> FP16 max 65504) with random He-init weights | same | n/a (graph normalises to about +-1) |

* **FP16 overflow risk (YuNet, to check on the real weights).** YuNet takes raw 0..255 BGR. The overflow above comes from random weights (their activation scale is unrelated to the trained model), so it is a stand-in artefact, **not** evidence about the real model, but it makes "all 12 outputs finite on real inputs" a mandatory conversion check. If non-finite or saturated, options in order: confirm the build used `optimization_level=3` vs lower; examine the per-layer activation range from the ONNX run; try hybrid (keep the first conv / head in higher precision) only if the toolkit supports it for rk3588; do **not** rescale the input or weights without a separate decision (it changes the function).
* **Dynamic shapes.** 2026may has symbolic `[1,3,height,width]`: RKNN needs static shapes, so the stand-in was built at 640x640 (a fixed `input_size_list`). 2023mar is already fixed 640x640. A 640x360 frame needs the same padding as the host (top-left of a 640x640 canvas, `yunet_geometry`) or a fixed 640x384 build; the choice must match the decoder (`face_yunet.cpp`, anchors from the input size). The host harness found 2023mar at 640x640 differs from OpenCV's 640x384 run (see `FACE_HOST_REAL_PIPELINE.md`): **decision 2026-11-27: convert at a fixed 640x384 (1x3x384x640) and feed 640x360 frames with symmetric 12 px top/bottom zero padding (`YuNetPad::Symmetric`; mapping `source = (input - pad)/scale`, see `FACE_XT5_NPU_SMOKE_PROCEDURE.md` section 2);** the 2026may graph matched OpenCV and is the recommended reference.
* **opset 11** (both models) is below the toolkit's stated 12-19. The stand-in graphs (opset 11, same as the real files) were accepted by toolkit 2.3.0 in this venv, so no opset upgrade is needed; do not run `onnx.version_converter` on the real files.
* **Resize** (2 nodes, upsampling in the YuNet neck): accepted in the stand-in; the interpolation mode/coordinate transform must be checked against the ONNX result on real weights (box/landmark comparison in `compare_onnx_rknn.py`).
* **PRelu/BatchNorm/Gemm (SFace):** accepted by the stand-in; PRelu with per-channel slopes is the op most likely to behave differently on trained values, hence the rank-agreement check.
* **Layouts.** RKNN takes NHWC input and handles the NCHW graph internally: the simulator call in `compare_onnx_rknn.py` transposes NCHW to NHWC and passes `data_format=["nhwc"]`; the player runners already feed NHWC (uint8 for SFace). YuNet outputs `[1,A,C]` come back in ONNX order (checked in the stand-in: shapes 6400/1600/400 then obj...). Output order must still be re-verified on the real `.rknn` (the C++ runner matches outputs by element count, like the RetinaFace runner).
* **Input dtype / normalisation.** SFace: graph contains `(x-127.5)/128`; `mean_values=[[0,0,0]]`, `std_values=[[1,1,1]]`, feed RGB 0..255 (uint8 NHWC on the player). YuNet: raw **BGR** 0..255, mean 0, std 1; BGR order is supplied by the feeder (the host check showed RGB would be wrong); no swap flag in the RKNN config.
* **Quantisation.** FP16 only (`do_quantization=False`). INT8 is out of scope until every FP16 difference is explained and approved calibration data exists.

## 3. Commands that WOULD be run after approval (host, rknn venv; not run)

```
# 1. approval-gated conversion (refuses without the written approval reference and hash match)
rknn_venv/bin/python3 scripts/face/convert_face_model_rknn.py --onnx face_models_quarantine/sface/face_recognition_sface_2021dec.onnx \
    --expect-sha256 0ba9fbfa…4e79 --out OUT/sface_fp16.rknn --confirm-cleared "<approval reference>"
# YuNet needs its own settings (BGR raw, fixed input size): extend the converter with a --model-kind yunet profile (static input_size_list) before use; today it only carries the SFace profile.
# 2. identical-input comparison (both tasks)
python3 scripts/face/compare_onnx_rknn.py --task sface --onnx MODEL.onnx --inputs aligned_in.npz --rknn OUT/sface_fp16.rknn --simulate --json sface_cmp.json
python3 scripts/face/compare_onnx_rknn.py --task yunet --onnx MODEL.onnx --inputs frames_in.npz --rknn OUT/yunet_fp16.rknn --simulate --json yunet_cmp.json
# 3. or compare device-dumped outputs:  --rknn-out dump.npz   (arrays named like the ONNX outputs, first axis = sample)
```

Proposed acceptance thresholds (in `compare_onnx_rknn.py`, **for owner confirmation**, not derived from documentation): raw output cosine >= 0.999; SFace per-sample cosine >= 0.999, pair-similarity max abs delta <= 0.02, Kendall tau >= 0.98, identical nearest neighbours; YuNet no missed or extra faces, box IoU >= 0.90, landmark error <= 2 px, score delta <= 0.05, all tensors finite.

## 4. Verification checklist (after approval, in this order)
1. Hash of each ONNX equals the approved record; conversion script exits 0; `.rknn` SHA-256 and provenance JSON recorded.
2. Static: `.rknn` input/output names, shapes and dtypes equal the ONNX interface (documented in the decision doc section 4).
3. Synthetic inputs first (finite outputs, FP16 overflow check for YuNet), then approved frames/aligned faces: `compare_onnx_rknn.py` verdict PASS for both models.
4. Differences investigated before any INT8 attempt; results recorded with the toolkit version.
5. Only then: runner changes (YuNet runner is not in the player build yet), `rknn_runner_tests` extension, and a separately approved XT5 test.

## 5. NPU core allocation plan (unchanged)
Argus RetinaFace and YOLO-class detectors on **core 0** (~79% busy), Visual Memory MobileNetV2 and object detector on **core 1**, **Face Search detector and embedder on core 2** (`detector_npu_core`/`embedder_npu_core` default 2 in `vm_api_server.cpp`), one inference at a time, lazy load and idle unload. Conversion does not change this; the simulator runs on the host. Core selection is a runtime call (`rknn_set_core_mask`), not a conversion option. Swapping RetinaFace for YuNet on core 2 would not change core usage; YuNet's expected cost is far below RetinaFace's on the host (3.5-4.8 ms CPU), to be measured on the NPU.

## 6. Files
Added: `scripts/face/compare_onnx_rknn.py`, `scripts/face/rknn_standin_check_yunet.py`, `scripts/face/tests/test_compare_onnx_rknn.py` (13 tests; with the earlier 15, `python3 -m unittest discover -s scripts/face/tests`: 28 tests OK). Evidence: `hw_validation_20261123_face/rknn_readiness_20261126/` (stand-in conversion results, manifest). Stand-in artefacts: `face_work_rknn/` (outside Git).

## 7. Blocked on approvals
* Written model-use approval for YuNet and SFace (and recommended 2026may graph) with hashes.
* ~~Decision on the YuNet build geometry~~: made, fixed 640x384 with symmetric 12 px padding (2026-11-27). Still open: adding a YuNet profile (static `input_size_list` 1x3x384x640, BGR, mean 0 / std 1, FP16, rk3588, output names kept) to the conversion script.
* Approved aligned faces / frames (consent, retention) for step 3 of the checklist.
* Owner confirmation of the acceptance thresholds.
* Nothing is installable on the XT5 without a separate approval (package with `ENABLE_FACE_MODELS=ON`, one reboot).
