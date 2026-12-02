# Face Search host ONNX backend ("onnx-host"): YuNet + SFace on Ubuntu

Stage 5 of the real Face Search proof of concept (host only). Written 2026-11-26. No XT5 contact, no real weights run on faces (no model-use approval and no approved media exist), frozen Baseline 3 untouched, no commit.

## 1. What it is

A selectable backend `onnx-host` (`--face-backend onnx-host` or `visual_memory.faces.backend`) that runs the YuNet detector and the SFace embedder from ONNX files through OpenCV dnn (CPU), behind the existing interfaces:

```
display JPEG -> YuNetFaceDetector (libvisualmemory, face_yunet.h)  <- OnnxHostYuNetRunner (cv::dnn)
             -> make_similarity_aligner (unchanged)
             -> SFaceEmbedder (libvisualmemory, face_models.h)    <- OnnxHostSFaceRunner (cv::dnn)
             -> FaceIndexer / FaceIndex / faces.db (unchanged)
```

Only the two runner classes are new ONNX-specific code. Decode, geometry, alignment, quality gates, SFace input handling, the index, the API and the dashboard are the code the mock and RKNN backends already use; the mock path and the RKNN path are not modified.

**Why OpenCV dnn.** The Python reference (`scripts/face/host_face_pipeline.py`) uses ONNX Runtime; the C++ host has OpenCV 4.6.0 and no ONNX Runtime headers. A non-biometric check (all-noise tensors, fixed seed, `onnxhost_probe` in the session scratchpad) ran the quarantined `face_detection_yunet_2023mar.onnx` and `face_recognition_sface_2021dec.onnx` through cv::dnn 4.6.0 and ONNX Runtime 1.25 on identical input tensors: the 12 YuNet outputs agree to <= 4.1e-6 (max abs), SFace `fc1` to 1.5e-6 with cosine 1.00000000. So OpenCV 4.6 dnn executes the 2023mar graph correctly; the earlier ~70 px difference seen against OpenCV's `FaceDetectorYN` came from the different padded input size (640x384 vs 640x640), not from the engine. (These two runs used generated noise only: no face and no image of a person.)

## 2. Build and enable (host only)

* Main build option: `ENABLE_FACE_ONNX_HOST` (default **OFF**; `message(FATAL_ERROR)` if `CMAKE_CROSSCOMPILING`, so it cannot enter a player package). Adds `src/tools/face_models_onnx_host.cpp`, defines `ARGUS_FACE_ONNX_HOST`, links `opencv_core opencv_dnn`.
* Host test build (the repo's top-level CMake is player-oriented): `cmake -S tests/host/face_onnx_host -B <build> -DFACE_ONNX_HOST=ON` (needs the same SQLite amalgamation / TurboJPEG variables the library tests use). `FACE_ONNX_HOST=OFF` builds the pre-existing host targets.
* Configuration (`visual_memory.faces`): `backend: "onnx-host"`, `detector_model` and `embedder_model` = paths of `.onnx` files, `allow_real_biometrics: true`, `approved_detector_sha256` / `approved_embedder_sha256` = the hashes of exactly those files. Defaults point at the RKNN models, so a half-configured install is refused, not guessed.

## 3. Gates (all enforced; tested)

| gate | behaviour |
|---|---|
| backend not compiled in | status reason says `'onnx-host' needs a host build with ENABLE_FACE_ONNX_HOST`; faces API answers 503 `models_unavailable` |
| model paths not `.onnx` / file missing | no indexer is created; status `reason` = `onnx-host backend refused: ...`; 503 `models_unavailable` carries it |
| `allow_real_biometrics=false` | indexer halted (`halted_kind: approval`), **nothing read or loaded**, detect / search / backfill -> 403 `biometrics_not_approved` |
| hash not in `approved_*_sha256` | the **runner** hashes the file bytes and refuses before parsing anything (error names the hash it saw); the indexer's own hash check (same list) is a second gate. API: 503 `models_unavailable` ("not in the approved model list"); nothing stored. The graph is then built **from the hashed bytes** (no second file read) |
| wrong graph layout | YuNet outputs matched by name (`cls_/obj_/bbox_/kps_` x 8/16/32); anything else refused. The embedding dimension is measured with one all-zero input, never assumed; tensor sizes are checked against the anchor counts of the configured input size |
| non-finite / zero / wrong-size embedding | rejected (validation helper; the index also refuses NaN / zero); never stored |
| model space | `register_model` keys on detector and embedder name, version, **file SHA-256**, detector mode, aligner, preprocessing, dimension; search compares only vectors of the query's space. Mock (`synthetic=1`) and ONNX (`synthetic=0`) rows with the **same 128 dimension** share one faces.db and never see each other (tested at library and API level). ONNX and RKNN SFace are also separate spaces (version strings `2021dec-onnx-opencv-dnn` vs `2021dec-fp16-rknn`) |
| scope, retention, purge | unchanged (session prefix scope `synth-` etc. are config, honoured by the same indexer) |

## 4. Files

Added:
* `src/tools/face_models_onnx_host.h`, `src/tools/face_models_onnx_host.cpp` (the two runners; hash gate; layout checks)
* `tests/host/face_onnx_host/CMakeLists.txt`, `gen_standin_models.py`, `test_face_onnx_host.cpp`
* `tests/api/vm_faces_onnx_host_e2e.py`
* `docs/FACE_ONNX_HOST_BACKEND.md` (this file)

Modified (all inert unless `ARGUS_FACE_ONNX_HOST` / the option is set, except one message string):
* `src/tools/vm_api_server.cpp`: `#ifdef ARGUS_FACE_ONNX_HOST` include block and one `else if (app.face_backend == "onnx-host")` branch next to the `rknn` branch; the "models not available in this build" reason now also mentions `onnx-host`.
* `CMakeLists.txt`: option `ENABLE_FACE_ONNX_HOST` block (OFF by default).

Not touched: libvisualmemory, faces.db schema, the REST API, the dashboard, the RKNN runners, Baseline 3 artifacts, the packaging scripts.

## 5. Tests (run 2026-11-26, Ubuntu x86-64, Release)

Stand-in graphs are GENERATED by `gen_standin_models.py` (fixed seeds; a constant-tensor "YuNet" built from Conv / Reshape that emits chosen faces, a fixed random-projection "SFace" built from AveragePool / Conv): no third-party weights, no faces; "persons" are coloured 6x6 patterns. They test mechanics, **not** recognition accuracy.

* `face_onnx_host_tests` (real runner classes + analyzer + FaceIndex + search): **12/12 pass** (gate refuses unapproved hash before parsing, approved garbage / missing / wrong-layout / bad-size files, hash and measured dimension reported, decode and landmark order in source pixels, two faces per image, no-face graph, same-pattern ranking, NaN / zero rejection, quality rejections with stable reason codes, NaN never stored, mock vs ONNX space separation at equal dimension, `allow_real_biometrics=false` refuses to store).
* `tests/api/vm_faces_onnx_host_e2e.py` (real `vm_api_server --face-backend onnx-host`, temp DBs): **27/27 pass** (refusal reasons for RKNN paths and missing files; approval / hash gates; approved models run; real-model flag and measured dimension in status; same-pattern retrieval; mock and real share a faces.db without crossing; search after restart; no-face graph; non-finite embedder never stored).
* Regression, option OFF (`FACE_ONNX_HOST=OFF`): `visualmemory_tests` 300/300 and `rknn_runner_tests` 9/9 (see below); existing `tests/api/vm_faces_e2e.py` **176 PASS, RESULT PASS** against the OFF binary and **176 PASS, RESULT PASS** against the ON binary. The OFF binary contains no `OnnxHost`, `readNetFromONNX`, `face_models_onnx_host` or OpenCV symbols (strings check: 0 matches).

Library suite (`visualmemory_tests`, option OFF build): **300/300 pass** (2 pre-existing disabled); `rknn_runner_tests`: **9/9 pass**.

## 6. Known behaviour and limits

* **Fixed 2026-11-27:** the analyzer (`face_pipeline.cpp`) now validates every detector output (finite score, box with area, finite landmarks: `invalid_detection`) and every embedding (model dimension, finite, non-zero norm, normalisable: `embedding_failed`) before a face can be `accepted`. `/api/vm/faces/detect` now embeds (nothing stored) so `usable` means a valid embedding exists; the indexer counts refusals in `detector_errors` / `embedder_errors` and stores nothing; search by box / ROI returns the rejection; search by a vector is refused by the index (`InvalidVector`). Regression tests: `FaceAnalyzer.RejectsNonFiniteZeroAndWrongSizeEmbeddingsAsEmbeddingFailedNeverUsable`, `FaceAnalyzer.RejectsInvalidDetectorOutputWithoutCrashing`, `FaceIndexer.NonFiniteEmbeddingsAreRejectedAndCountedNeverStored`, `FaceIndex.SearchRefusesNonFiniteZeroAndWrongSizeQueryVectors`, `OnnxHostPipeline.NonFiniteEmbeddingsNeverReachTheIndex` (updated), and two new checks in `vm_faces_onnx_host_e2e.py`. Results: library suite 304/304, `face_onnx_host_tests` 12/12, `vm_faces_e2e.py` PASS on the OFF and ON builds, `vm_faces_onnx_host_e2e.py` 0 failures, Python face tests 28/28.
* OpenCV dnn is CPU only here; throughput / memory on real YuNet / SFace are measured in the host reference report (`docs/FACE_HOST_REAL_PIPELINE.md`, x86 numbers, not RK3588 predictions).
* The YuNet 2023mar graph is fixed 640x640; the geometry (top-left placement, no upscaling) is the one of `face_yunet.h`.
* The weights have never been run on a face. Nothing here approves them: the owner's model-use decision (`docs/FACE_MODEL_USE_DECISION_YUNET_SFACE.md`, approval block unsigned) and approved evaluation media come first.

## 7. Blocked / remaining

1. Signed model-use approval for the exact files and hashes (YuNet 2023mar `8f2383e4…2fa4`, SFace 2021dec `0ba9fbfa…4e79`; optional 2026may `ebafce4e…f0f0`), then the same hashes in `approved_*_sha256`.
2. Approved evaluation media with consent, retention and disjoint calibration / evaluation identities (Stages 3 and 4: `scripts/face/eval_face_matching.py`).
3. Stage 6 (RKNN conversion) is not started: it converts the weights, which needs the approval in 1.
4. XT5 deployment: package with `ENABLE_FACE_MODELS` and the RKNN runners (not this host backend), hash lists, rollback, one reboot, NPU contention test: separate approval.
