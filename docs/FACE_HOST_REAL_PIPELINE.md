# Host real-face pipeline (YuNet + SFace): implementation, gates and status (2026-11-26)

Host (Ubuntu) work only: no XT5 contact, no install, no database, no commit. **No third-party weight has been run on a face**: no model-use approval and no approved media exist (`docs/FACE_MODEL_USE_DECISION_YUNET_SFACE.md`, section 6 is blank). Everything below that touches the weights used generated non-face inputs only (noise, gradients, solid colours, checkers) and is labelled *non-biometric smoke test*. Baseline 3 and baseline 2 are untouched; faces.db schema, dashboard, REST API and `vm_api_server.cpp` are unchanged.

## 1. What already existed and was reused (not rebuilt)
FaceDetector / FaceAligner / FaceEmbedder interfaces, five-point similarity aligner and ArcFace/SFace template (`face_interfaces.*`), FaceAnalyzer gates and reason codes (`face_pipeline.*`: `low_detection_score` 0.60, `face_too_small` 40 px, `not_alignable`, `too_blurred` 8.0, `embedding_failed`), `sface_input_nchw`, `SFaceEmbedder`, L2 normalisation and vector validation (`detail::l2_normalize`), Retina runners, RKNN runner classes, and the validation toolkit `scripts/face/validation/` (`facelib.py` Umeyama/cosine/AUC-EER, `manifest_check.py` eligibility gate, `retrieval_eval.py` dev-calibrated threshold + identity bootstrap + rank-k, `stat_bounds.py`).

## 2. Files added or modified (exact list)
| file | change |
|---|---|
| `libs/visual-memory/include/visualmemory/face_yunet.h` | **new**: `YuNetRunner` interface, `YuNetGeometry`, `YuNetOutputs`, `YuNetDecodeConfig`, `YuNetRejection`, `YuNetFaceDetector : FaceDetector`, `MockYuNetRunner` (analytic tensors), `validate_and_normalise_embedding`, `face_cosine` |
| `libs/visual-memory/src/face_yunet.cpp` | **new**: BGR NCHW input builder, 3-stride decode (OpenCV `FaceDetectorYN` semantics), NMS, un-mapping, surfaced rejection reasons, embedding validation |
| `libs/visual-memory/CMakeLists.txt` | +1 line: `src/face_yunet.cpp` in the library |
| `libs/visual-memory/tests/test_face_yunet.cpp`, `tests/CMakeLists.txt` | **new** test file (11 tests) added to `visualmemory_tests` (+1 line) |
| `scripts/face/validation/yunet_sface_host.py` | **new**: approval gate (`ModelApprovals`), `YuNetOnnx` (fixed 2023mar / dynamic 2026may), numpy decode twin, alignment + landmark checks, `SFaceOnnx`, `FacePipeline` (quality gates and reason codes), non-face generators |
| `scripts/face/host_face_pipeline.py` | **new** CLI: `analyze`, `rank`, `smoke` |
| `scripts/face/eval_face_matching.py` | **new** evaluation driver over `manifest_check` + `retrieval_eval` (detection recall by face size, unknown-person probes, minimum usable size) |
| `scripts/face/make_scale_fixtures.py` | **new**: 640x360 frames with controlled face sizes from approved sources |
| `scripts/face/tests/standin_models.py`, `scripts/face/tests/test_host_pipeline.py` | **new**: generated stand-in ONNX models + 15 self-tests |
| `docs/FACE_HOST_REAL_PIPELINE.md` | this document |
| evidence | `hw_validation_20261123_face/host_real_pipeline_20261126/` (+ `MANIFEST.sha256`) |

## 3. Verified facts (each recorded where it was checked)
* **YuNet graphs (static `onnx.load`)**: 2023mar input `[1,3,640,640]` fixed; 2026may `[1,3,height,width]` symbolic; both 12 outputs `cls|obj|bbox|kps` x strides 8/16/32 (`[1,A,1|1|4|10]`); no mean/scale node at the start of the graph: **raw 0..255 input**.
* **Channel order BGR** (OpenCV `blobFromImage(BGR image, swapRB=false)`); our `ImageView` is RGB, so the adapter swaps. Confirmed numerically: the numpy twin fed this way reproduces **OpenCV 5.0.0 `FaceDetectorYN` with the 2026may graph**: on generated noise/gradient/checker frames at 640x360, landmarks differ by <= 1e-4 px, scores by <= 1e-6, boxes by <= 1.3 px (rounding; OpenCV does not clamp boxes to the picture, we do) (`opencv_crosscheck_nonface.json`).
* **Landmark order**: YuNet raw order `[right eye, left eye, nose, right mouth, left mouth]` names the *subject's* sides, i.e. element 0 is the eye at the **image's left**, which is our `DetectedFace` order and the first row of the template (38.29, 51.70): no re-ordering. A swapped (180 degree) order is refused by the aligner. Asserted by C++ and Python tests; the match with OpenCV's rows above holds element by element. *Not* yet checked on a real face (landmark overlay on approved media is Stage 3).
* **Geometry**: native scale, zero padding right/bottom, no centring; larger frames are scaled down, never up (option `allow_upscale`). **Important**: only the dynamic 2026may graph reproduces OpenCV exactly at 640x360 (OpenCV pads to 640x384). The fixed 2023mar graph must be run at 640x640 under ONNX Runtime, which differs from OpenCV's run on padding-sensitive input (non-face noise: up to ~70 px). Recommendation to the approver: **add `face_detection_yunet_2026may.onnx` (`ebafce4e…f0f0`) to the model-use approval** and use it as the host reference; 2023mar can stay as the fixed-shape candidate for RKNN.
* **SFace**: input RGB raw 0..255 NCHW `[1,3,112,112]` (the graph subtracts 127.5 and multiplies by 1/128), output `fc1 [1,128]` not normalised. ONNX Runtime fed our way equals OpenCV `FaceRecognizerSF.feature` (which swaps BGR to RGB internally): cosine 1.0, max abs diff 2.5e-6. Our alignment equals OpenCV `alignCrop` on generated points (mean abs pixel diff 0.003-0.006 of 255; `facelib.umeyama` equals the C++ aligner's closed form to 1e-6).
* **Embedding validation**: zero, NaN/Inf and wrong-dimension vectors are rejected before storage (`embedding_failed`, with the reason); normalisation is double-accumulated L2. Same behaviour in C++ and Python.
* **Detector score floor**: decode threshold is the report floor (0.25); the 0.60 gate is applied by the pipeline so weak faces are *reported* with `low_detection_score`, not silently dropped.
* **Quality gate vs the 30 px question**: the production gate `face_too_small` (40 px) rejects 30 px faces before alignment; Stage 4 measures at 30 px with `--min-face-px` (an evaluation override, recorded in the output).

## 4. How to run
```
# self-tests (synthetic stand-ins only)
python3 -m unittest discover -s scripts/face/tests -v
ctest / ./tests/visualmemory_tests --gtest_filter='YuNet*:FaceEmbedding*:SFacePre*'

# non-biometric smoke test (generated inputs, quarantined weights, no approval needed, watermarked)
python3 scripts/face/host_face_pipeline.py smoke --yunet face_models_quarantine/yunet/face_detection_yunet_2026may.onnx --smoke-test-nonface

# real images: REFUSED (exit 3) until approvals.json names each model's SHA-256 (approver, reference, date, scope host_evaluation)
python3 scripts/face/host_face_pipeline.py analyze --yunet Y --sface S --approvals approvals.json IMG...
python3 scripts/face/host_face_pipeline.py rank    --yunet Y --sface S --approvals approvals.json --query A.jpg:0 --gallery B.jpg C.jpg D.jpg E.jpg

# evaluation: REFUSED (exit 2) before any model or image is touched unless manifest_check passes (consent basis, retention, disjoint dev/eval identities and images, minimum data)
python3 scripts/face/make_scale_fixtures.py --manifest SRC.json --images DIR --out OUT --sizes 30,50,80,120
python3 scripts/face/eval_face_matching.py --manifest OUT/manifest.json --images OUT --yunet Y --sface S --approvals approvals.json --min-face-px 20 --json result.json
```
Approvals file: `{"approvals":[{"model_name","sha256","scope":["host_evaluation"],"approved_by","reference","date"}]}`; a record with a blank field, `____` placeholder, wrong hash, future date or missing scope is refused. Output is raw cosine; **no identity threshold is applied** anywhere in the CLI; the evaluation chooses a threshold on the dev split only and reports it on the eval split with identity-bootstrap intervals and a caveat block.

## 5. Test results (2026-11-26, host AMD Ryzen AI 9 HX 370, 24 threads)
| suite | result |
|---|---|
| C++ `visualmemory_tests` (new `YuNet*` 9 + `FaceEmbeddingValidation` 1 + `SFacePreprocessing` 1) | new tests **11/11 pass**; full suite **300/300 pass** (2 pre-existing disabled), `cpp_full_suite.txt` |
| C++ `rknn_runner_tests` (existing) | 9/9 pass |
| Python `scripts/face/tests` | **15/15 pass**: approval gate (7 refusal cases + smoke path + CLI gates incl. smoke refuses image files), YuNet BGR/zero-pad, ONNX round trip with 3 faces (3 strides), order and 0.5x down-scale, dynamic graph, decode edge cases (tiny box, NaN/Inf, shape error, NMS), alignment maths vs closed form and OpenCV `estimateAffinePartial2D`, rejection reasons (low score, too small, not alignable, too blurred, embedding NaN, zero), no-face, multi-face, same-vs-different on synthetic patterns, evaluation machinery with an oracle detector (no threshold on synthetic data), driver refusal (no approval / synthetic / mixed identities, before any load), scale fixtures |
| Non-face smoke, CPU ONNX Runtime 1.25, 30 rounds x 4 input kinds | see section 6 |

The stand-in models are generated (fixed seeds) and are not face models; none of these tests says anything about real detection or recognition accuracy.

## 6. Non-biometric smoke test (quarantined weights, generated non-face inputs only)
Evidence: `hw_validation_20261123_face/host_real_pipeline_20261126/smoke_*.json`; baseline of Python+numpy+cv2+ONNX Runtime imports alone: 56.2 MB RSS.
| model | input -> output | latency p50 / p95 / max (ms, 120 runs, host CPU) | peak RSS (incl. 56 MB imports) |
|---|---|---|---|
| YuNet 2023mar (fixed) | `input` float32 `[1,3,640,640]` -> 12 tensors (`cls_8` `[1,6400,1]` ... `kps_32` `[1,400,10]`) | 4.8 / 15.8 / 46.1 | 118 MB |
| YuNet 2026may (dynamic) | `input` `[1,3,height,width]` -> `[1,anchors,*]`; run at 640x384 | 3.5 / 6.7 / 20.0 | 97 MB |
| SFace 2021dec | `data` float32 `[1,3,112,112]` -> `fc1` float32 `[1,128]`, raw norm 2.5-5.4 | 9.7 / 35.9 / 53.3 | 121 MB |
Zero detections on 480 generated non-face frames (as expected). These are x86 host numbers: not predictions for the RK3588 NPU or CPU.

## 7. Blocked on approvals (nothing was worked around)
1. **Model-use approval** (signed block in `FACE_MODEL_USE_DECISION_YUNET_SFACE.md` section 6): exact hashes `8f2383e4…2fa4` (YuNet 2023mar), `0ba9fbfa…4e79` (SFace); recommended addition `ebafce4e…f0f0` (YuNet 2026may), see section 3. Until then `analyze`/`rank`/`eval` refuse, so Stage 3 and 4 cannot run.
2. **Approved evaluation media** with a complete approval block (`FACE_TEST_MEDIA_REQUIREMENTS.md`): consent basis, retention, delete-by, custodian, encrypted storage; at least 5 dev and 10 eval identities, disjoint, different advertisements for dev and eval.
3. A calibration (dev) and an evaluation (eval) split with disjoint identities and frames (enforced by `manifest_check`).
4. Remaining licence uncertainties are recorded in the decision document (WIDER FACE / SFace training data); they do not block host evaluation if the owner accepts them.

## 8. Planned media (for the approvers)
**Stage 3, scenarios A-E (2 consenting people, P001 and P002, minimum)**: A = P001 frontal; B = P001 different pose and lighting; C = P002; D = P001 and P002 together; E = no person. Checks: P001(A,B) cosine above every P001/P002 pair; querying P001 returns A, B (and D) above C; P002 retrieves C (and D); D yields two accepted faces; E yields zero embeddings; deliberately poor frames (blur, profile, 20 px) are reported with reason codes without a crash. Raw cosines are reported; no threshold from model documentation.
**Stage 4 matrix at 640x360** (via `make_scale_fixtures.py`): face size 30 / 50 / 80 / 120 px x {frontal, ~30 degree yaw} x {2 lighting conditions} x {neutral, expressive}; frames with 2-4 people; the same person in two different advertisements; people absent from the gallery (`"in_gallery": false`); at least 50 no-face frames. For a statement beyond the demo, `manifest_check` requires 30 faces per size bucket, 20 multi-face frames and 5/10 dev/eval identities. Identity-labelled evaluation data stay separate from calibration data. A handful of photos cannot claim real-world reliability.

## 9. Status against the task
* Stage 1: model pair selected, decision document with exact filenames/hashes exists (draft, unsigned); no research beyond it was done here.
* Stage 2: C++ adapter and Python reference implemented and tested as above; verified against OpenCV on non-face inputs.
* Stages 3-4: tools and gates ready; **blocked on approvals**, no result exists.
* Stage 5 (backend integration, `vm_api_server`) and Stage 6 (RKNN conversion): not started by this work; conversion stays refused without a signed approval (`convert_face_model_rknn.py --confirm-cleared`). The static graphs show no unusual operator for RKNN (Conv, Relu, MaxPool, Resize, Sigmoid, PRelu, BatchNorm).
