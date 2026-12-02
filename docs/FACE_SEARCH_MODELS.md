# Face Search: model investigation (RetinaFace detector, SFace provisional embedder)

Status 2026-11-17 (phase 2, host only). Third-party weights: **one file was downloaded, once, for local offline interface inspection only** (SFace FP32 ONNX, section 2). It is in a quarantine folder outside Git
(`face_models_quarantine/`, mode 700), is not packaged, not distributed, was never run on a face, and was **not converted to RKNN**. Nothing was installed on a player.

## 1. RetinaFace (the RK3588 model already in the Argus package)

| item | finding |
|---|---|
| file | `install/RK3588/model/RetinaFace.rknn`, 18,854,115 bytes (the same model Argus runs on NPU core 0; Argus' context, file and configuration are unchanged) |
| input | NHWC uint8 RGB 320x320 (`input_size [320, 320]`); Argus letterboxes with background 114 and feeds `rknn_inputs_set` uint8, no host-side normalisation |
| outputs | three float tensors read in this order by Argus: `loc [4200,4]`, `scores [4200,2]` (index 1 = face), `landms [4200,10]`; 4,200 anchors = 3,200 + 800 + 200 (strides 8 / 16 / 32, min sizes {16,32} / {64,128} / {256,512}) |
| decode | boxes: centre = loc*0.1*prior_wh + prior_xy, size = exp(loc*0.2)*prior_wh; landmarks: lm*0.1*prior_wh + prior_xy; candidates > 0.10, NMS 0.5 on boxes scaled by the source size with a +1 pixel IoU, final score >= 0.25, at most 128 faces |
| letterbox | scale = min(320/w, 320/h); resized width forced to a multiple of 4 and height to an even value; picture centred with an even offset. A 640x360 Weston frame: **scale 0.5, 320x180, x_pad 0, y_pad 70** |
| landmark order | left eye, right eye, nose, left mouth corner, right mouth corner (image left/right): the same order and the same 5-point template as the 112x112 alignment (eyes at x 38.3 and 73.5) |

### Backend status: implemented, host-validated, NOT executed on an NPU
* `libs/visual-memory/{include,src}/face_models.{h,cpp}`: `retina_priors`, `argus_letterbox`, `letterbox_rgb`, `retina_decode`, `RetinaFaceDetector` (whole-frame and tiles), all plain C++, no RKNN.
* `src/tools/face_models_rknn.{h,cpp}`: `RknnRetinaRunner` (the NPU call: its own `rknn_context` in `vm_api_server`, outputs matched by element count 16800 / 8400 / 42000, pinned to NPU core 2 by default). Compiled in the XT5 cross build with `-DENABLE_FACE_MODELS=ON` (**OFF by default**) and linked; never run on hardware.
* Differences from Argus, deliberate and tested: boxes are clamped to the picture area of the letterbox and then to the source image (Argus clamps to the whole 320x320 input, so a box can extend into the padding); landmarks are kept as unclamped floats (clamping distorts the face geometry; Argus truncates to ints); the resize is a CPU bilinear, not Argus' RGA / C resize, so pixels are not bit-identical although the geometry is.

### Host numerical validation (`scripts/face/face_numeric_validation.py`, 16 / 16 checks, synthetic data only)
| check | result |
|---|---|
| priors, C++ vs numpy PriorBox (320 and 640) | identical (max deviation 0) |
| numpy priors vs Argus' hard-coded `BOX_PRIORS_320` table (4,200 rows) | identical |
| letterbox, C++ vs a python port of Argus' `convert_image_with_letterbox` (12 source sizes incl. 640x360, 1920x1080, 1280x800, portrait) | identical |
| decode, C++ vs numpy port, 30 random tensor sets (559 faces, 5 source sizes) | same face count in every set; boxes identical to the pixel; scores identical; landmarks within 6e-5 px |
| alignment, C++ similarity transform vs numpy Umeyama (12 random landmark sets) | max difference 1.4e-4; the aligned 112x112 picture equals `cv2.warpAffine(INTER_LINEAR)` of the reference transform (mean absolute pixel difference 0.000) |
| SFace input tensor, C++ NCHW float vs numpy transpose of the RGB bytes | identical (values 0..255, no normalisation) |

These establish that the arithmetic, layout and coordinate mapping are right. They do **not** establish detection quality: the tensors are random and the pictures synthetic.

## 2. SFace (OpenCV Zoo), provisional embedder

### Licence and provenance assessment
| item | finding |
|---|---|
| exact file | `models/face_recognition_sface/face_recognition_sface_2021dec.onnx` of `github.com/opencv/opencv_zoo`; **38,696,353 bytes, SHA-256 `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79`** (the Git LFS pointer's value; the downloaded file matches both) |
| other files | `..._int8.onnx` 9,896,933 bytes, SHA-256 `2b0e941e6f16cc048c20aee0c8e31f569118f65d702914540f7bfdc14048d78a` (not downloaded); `..._int8bq.onnx` (not downloaded) |
| licence stated | OpenCV Zoo: "All files in this directory are licensed under Apache 2.0" (LICENSE = Apache License 2.0) |
| origin | README: "MobileFaceNet instances trained on the SFace loss function"; "ONNX file conversions from the original code base [github.com/zhongyy/SFace] thanks to Chengrui Wang". Paper: SFace, IEEE TIP 2021 |
| **upstream licence** | **`zhongyy/SFace` has no LICENSE file (404) and GitHub reports `license: null`.** The Apache-2.0 notice is the zoo's, not the original authors' |
| **training data** | **not stated for the released weights.** The upstream code trains on CASIA-WebFace, VGGFace2 and MS1MV2 ("downloaded from the Data Zoo of InsightFace"); the paper reports models trained on CASIA-WebFace, VGGFace2 and MS-Celeb-1M. MS-Celeb-1M was withdrawn by Microsoft in 2019 and was distributed under non-commercial research terms |
| assessment | The Apache-2.0 notice allows local technical evaluation (inspecting the file, comparing numerics). It does **not** settle the right to package or ship the weights: the upstream author has published no licence and the likely training sets carry research-only terms. **Not cleared for packaging, distribution, use on real faces or production.** Final clearance is a BrightSign legal / data-governance decision |
| intended evaluation permission requested | internal offline technical evaluation of the converted model on APPROVED, consented or licensed face media only, on a controlled host, with no distribution of the weights or of converted files |

### ONNX interface (inspected with `scripts/face/inspect_onnx_interface.py`; synthetic non-face inputs only)
| item | finding |
|---|---|
| input tensor | `data`, float32, **[1, 3, 112, 112]**, NCHW, fixed batch 1 |
| built-in normalisation | the first two nodes are `Sub(data, 127.5)` and `Mul(.., 0.0078125)`: the graph normalises itself, so it must be fed **raw pixel values 0..255**; feeding pre-normalised input changes the embedding (cosine -0.30 vs 0..255 on the same noise, measured) |
| channel order | not a property of the graph (no way to tell RGB from BGR). OpenCV's reference wrapper (`FaceRecognizerSF::feature`, source read, Apache-2.0 code) calls `blobFromImage(aligned, 1, Size(112,112), Scalar(0,0,0), swapRB=true)`, i.e. the network receives **RGB**. The graph is an MXNet / InsightFace-style export, which is RGB. **To confirm on approved faces:** channel reversal changes the embedding (cosine 0.82 between RGB and BGR of the same noise) |
| alignment | OpenCV aligns with the same 5-point 112x112 template (38.2946,51.6963 / 73.5318,51.5014 / 56.0252,71.7366 / 41.5493,92.3655 / 70.7299,92.2041) by a similarity transform; the repository's aligner uses that template and matches a numpy Umeyama fit (above) |
| output tensor | `fc1`, float32, **[1, 128]**: the embedding dimension is **128** |
| L2 normalisation | **not** inside the graph (no `LpNormalization` / `ReduceL2`; raw output norm 2.3-5.1 on synthetic inputs, 4.65 on the validation tensor). OpenCV L2-normalises both features before cosine / L2 matching. `FaceIndex` L2-normalises every vector before storing and before searching |
| size / structure | 88 nodes: 27 Conv, 29 BatchNormalization, 27 PRelu, 1 Gemm, Sub, Mul, Dropout, Flatten; **9,667,074 parameters** (38.67 MB FP32). ONNX IR 6, opset 11. The MXNet export lists every initialiser as a graph input (harmless; the converter and ONNX Runtime both accept it) |
| determinism | identical output for identical input on ONNX Runtime |
| the repository's reference thresholds | cosine 0.363 / L2 1.128 (`sface.py`): **not adopted**; thresholds must be calibrated on approved data |

### FP16 RKNN conversion with toolkit 2.3.0
* **The SFace weights were not converted** (not cleared). The toolchain was validated with a **stand-in**: the SFace *graph structure* with **random** weights (`scripts/face/rknn_standin_check.py`; no pretrained value is used).
  `rknn-toolkit2 2.3.0` (the version of the player's `librknnrt 2.3.0`; installed in a dedicated venv with `onnx==1.16.1`, `setuptools<70`, Python 3.12) loads and builds it for rk3588 with **FP16**, and every operator is supported.
  * FP16 `.rknn` size: **19,654,124 bytes (18.7 MiB)** = 50.8 % of the 38.69 MB FP32 file: the estimate used for memory planning.
  * x86 simulator vs ONNX Runtime on 6 random inputs: cosine 0.9999992 (min) / 0.9999993 (mean), max absolute difference 0.0055 on outputs of norm about 13.8, relative L2 error 0.13 %.
  This shows the converter accepts the architecture and FP16 is numerically benign for it; it says **nothing** about the accuracy of the trained weights.
* Conversion settings that follow from the graph: `mean_values=[[0,0,0]]`, `std_values=[[1,1,1]]` (normalisation is inside the graph), feed raw 0..255 pixels (the player runner sends uint8 NHWC RGB), `target_platform=rk3588`, `do_quantization=False`.
* **INT8 calibration was not started** (no approved calibration data).
* Next step once the weights are cleared: run `rknn_standin_check.py`'s conversion path on the real file (a `--confirm-cleared` conversion script is a ten-line change), compare simulator FP16 vs ONNX on synthetic inputs and then on approved aligned faces, and record the `.rknn` SHA-256 (the runner stores it in `faces.db`).

### Backend status
`SFaceEmbedder` (library) and `RknnSFaceRunner` (`src/tools/face_models_rknn.cpp`, player build, ENABLE_FACE_MODELS, never run on hardware) are written and host-tested with a fake runner: spec (name, version, model SHA-256, dimension 128, preprocessing `sface-rgb-0to255-nchw112-v1`, cosine), refusal of a wrong output size, scale invariance and unit-length storage through `FaceIndex`.
**The model file is not packaged**, so the real backend reports `models_unavailable` until an approved `model/face/sface_fp16.rknn` exists.

## 3. Whole frame versus tiles (host feasibility study, `scripts/face/detector_geometry_study.py`; geometry and cost model, no images)

The stored frame holds the 1280x800 screen scaled by 0.45. A face of H pixels on the screen is 0.45 H in the stored frame, 0.225 H at the whole-frame detector input (scale 0.5) and 0.45 H in a native tile.

| face height on screen | % of screen height | stored px | whole-frame detector input px | tile input px | >= 40 px gate |
|---|---|---|---|---|---|
| 60 | 7.5 | 27 | 13.5 | 27 | no |
| 80 | 10.0 | 36 | 18 | 36 | no |
| 100 | 12.5 | 45 | 22.5 | 45 | yes |
| 160 | 20 | 72 | 36 | 72 | yes |
| 300 | 37.5 | 135 | 67.5 | 135 | yes |

* The smallest face the **quality gate** (40 px stored, provisional) accepts is about 89 px on the screen = **11 % of its height**. The smallest face the detector can even propose (smallest anchor 16 px) is 71 px on screen for the whole frame and 36 px for tiles (a floor, not a recall figure).
* So with the provisional gate the gate, not the detector, is the binding limit in both modes. Tiling quadruples the detector's resolution and could improve **landmark precision** for faces of 40-70 px stored (a landmark error of 1-2 px is 5-10 % of a 22 px input face but 2-4 % of a 45 px tile face), which matters for alignment; whether that translates into better recognition **cannot be said without approved media**.
* Cost (inference counts exact; NPU milliseconds not measured here: the repository gives ~15 ms and ~50 ms for RetinaFace in two documents): whole 1 inference per frame; tiles 4 (no overlap) or 6 (48-96 px overlap). At 6 frames per minute the upper-bound NPU duty is 0.5 % (whole) and 2-3 % (tiles): cost is not the argument against tiling; recall, border cuts and duplicates are.
* Implemented and host-tested as an option (`RetinaDetectorConfig::Mode::Tiles`, default **whole**): tile origins (3x2 for 640x360 with a 48 px overlap), coordinate mapping, de-duplication of faces in the overlap by NMS, dropping faces cut by an internal tile border (left to the neighbour). In a synthetic marker proxy a 22 px marker lost in the whole-frame letterbox is found by tiles; this demonstrates mechanics only.
* The detector mode is part of the stored model identity (`detector_mode`, e.g. `whole320` / `tiles320o48`), so switching mode never mixes pipelines silently.
* No new detector input size and no change of the Weston resolution was introduced.

## 4. Remaining limitations for 640x360 display frames
1. Usable faces must be large: about 11 % of the screen height or more for a 40 px stored face; smaller faces are rejected (reported as `face_too_small`), not guessed.
2. Embedding information is limited by the stored resolution: a 40-50 px face is upsampled 2.5-2.8x to 112 px.
3. The picture is a Weston/VOP2 rendering with a 0.45 scale and letterbox bars, JPEG-compressed at the capture quality; compression and scaling artefacts affect small faces most.
4. Faces in the advertisement content (large close-ups) are the realistic use; faces of people in a wide shot will mostly be below the gate.
5. Everything above is a calculation or a synthetic mechanics test; real detection recall and recognition accuracy are unknown until approved media exists.

## 5. Required before any real model touches a face
Legal / data-governance clearance of the SFace weights (upstream licence, training-data provenance); approved, consented or licensed evaluation media with a data-handling plan; conversion and numerical comparison of the cleared model on that media (host); calibration of the quality gates and any similarity threshold on a separate split; hardware validation (separate approval).
