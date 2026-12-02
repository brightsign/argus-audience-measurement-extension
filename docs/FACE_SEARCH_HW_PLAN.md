# Face Search: XT5 resource estimate, model scheduling and hardware-validation plan

Nothing here was measured on an XT5. Every number is an estimate derived from measured figures of earlier work, file sizes and the host conversion of a stand-in model, and is labelled as such. The previous (phase 1) memory estimate of +45 to +60 MB was **too low** and is superseded by this document.

## 1. Model scheduling (implemented and unit-tested on the host)

| rule | implementation |
|---|---|
| disabled by default | `visual_memory.faces.enabled=false`; nothing is created, no model is touched; the real backend additionally needs the `ENABLE_FACE_MODELS` build option (off) and an approved SFace file |
| lazy loading | the worker loads the models on the first frame to process or the first dashboard query, never at start (`models_loaded=false` after start, tested) |
| idle release | after `idle_unload_s` (default 120 s) without use the detector, embedder and analyzer are released (`model_unloads` counter); they reload on demand (`model_loads`), the model identity row stays; tested |
| bounded concurrency | one worker thread, one frame in flight; the detector and the embedder run one after the other under one mutex that dashboard queries share, so no model context is ever used by two threads and at most one face inference runs at a time |
| bounded queues and rate | live queue depth 8, 6 frames/min, bounded backfill (limit 50-100), persisted cursor, `skipped_stale` instead of an unbounded queue |
| NPU cores | faces default to **core 2** (core 0: Argus detectors, about 79 % busy; core 1: MobileNetV2 + YOLOX-S of Visual Memory / object indexing; core 2 was idle in every earlier measurement), so the face models do not time-share an NPU core with the object indexer or with Proof of Play embeddings |
| separation from running services | own `rknn_context`s in `vm_api_server`; Argus' RetinaFace context, model and configuration, Weston, Resilience gRPC, Proof of Play capture and the 1 FPS history are not touched |
| explicit reprocessing | `mode` new (default) / retry (failed frames, at most `max_attempts`, default 3) / reindex (replace the observations of processed frames), always bounded by `limit`, never creating duplicates |

## 2. Updated memory estimate (`vm_api_server`, both face models loaded)

Inputs: `RetinaFace.rknn` 18,854,115 bytes (measured file size); SFace FP16 `.rknn` about 19.65 MB (the stand-in with the identical structure converted to 19,654,124 bytes); together **38.5 MB of model files**.
Calibration from the only measurement available: object indexing (YOLOX-S 10.57 MB + MobileNetV2 about 3.3 MB INT8 = 13.9 MB of model files, loaded on demand) raised `vm_api_server` RSS from 40.2 MB to 70.4 / 76.1 / 74.8 MB (**+30 to +36 MB, about 2.4x the model file bytes**).
The runtime library is shared by all contexts in the process, so the increment of two more contexts is bounded below by the file bytes themselves (the model buffer stays resident, as in `RknnEmbeddingProvider`) and above by the measured proportion.

| component | estimate |
|---|---|
| RetinaFace context (model buffer + runtime state) | 19 MB (1.0x) to 45 MB (2.4x) |
| SFace FP16 context | 20 MB (1.0x) to 47 MB (2.4x) |
| input/output tensors and buffers: decoded 640x360 RGB (0.7 MB), letterbox 320x320x3 (0.3 MB; tiles reuse it), network outputs 4200 x 16 floats (0.27 MB), aligned 112x112x3 (37 KB), crop JPEGs, SQLite page cache | about 2-4 MB |
| **incremental RSS when both face models are loaded** | **about +40 MB (lower bound) to +95 MB (proportional bound); planning value +65 MB** |
| peak `vm_api_server` with Visual Memory + object indexing + faces all loaded | roughly 40 + 33 + 65 = **about 140 MB** (range 115-170 MB); the XT5 reported about 2.7 GiB MemAvailable |
| when idle (nothing used for 120 s) | the face models are released; back to about the object-indexing figure |

Not covered by RSS and **to be measured on hardware**: NPU-side memory of the two new contexts (weights and intermediate buffers may live in DMA / CMA / IOMMU memory; the design notes recorded a CMA pool of 128 MiB with 0 free shown), PSS, and the effect on `/proc/meminfo`.

## 3. NPU and CPU estimate (not measured)

| item | estimate | basis |
|---|---|---|
| RetinaFace per inference | 15-50 ms | the repository documents ~15 ms (`docs/multiple-models.md`) and ~50 ms (`docs/cpp-design.md`); unmeasured |
| SFace per face | 10-40 ms | no measurement; the graph has 9.7 M parameters (MobileNetV2: 3.5 M, 5.9 ms FP16 measured); assumes the same order of magnitude per parameter |
| per display frame, 1-2 faces | about 35-130 ms | detector + embeddings |
| per display frame, 8 faces (the cap) | about 95-370 ms | |
| NPU duty at 6 frames/min | under 4 % of one core in the worst case | arithmetic |
| whole frame vs tiles | 1 vs 4-6 detector inferences per frame (duty 0.5 % vs 2-3 %) | `scripts/face/detector_geometry_study.py` |
| contention | with the defaults the face models are alone on core 2; the object indexer (core 1) and Argus (core 0) are unaffected on paper | design; verify on hardware |
| CPU | JPEG decode about 2 ms, alignment warp, Laplacian, crop encode, letterbox resize (CPU bilinear 640x360 -> 320x180), NMS over at most a few hundred candidates, SQLite insert | small; not measured |

## 4. SD storage (estimates)
Per indexed face: vector 128 x 4 = 512 B, row about 0.5 KB, crop JPEG about 5-10 KB (retained 24 h, quota 64 MB). The default cap of 20,000 faces is about 10-20 MB of database. Writes: one small transaction and one crop per indexed face, bounded by the frames/min limit.

## 5. Hardware-validation plan (every step that touches the player needs separate approval)
0. Preconditions: approved evaluation media (consented or licensed faces) with a data-handling plan; legal / provenance clearance of the SFace weights; faces stay disabled by default.
1. Host, offline: convert the cleared SFace to FP16 RKNN (toolkit 2.3.0), compare simulator vs ONNX numerically on synthetic and then approved aligned faces; record the `.rknn` SHA-256. **No INT8 until approved calibration data.**
2. Host, offline, approved frames only (640x360 Weston-style frames made from the approved media): detector recall by face size, whole frame vs tiles; landmark accuracy; alignment success; same-face retrieval accuracy, different-face false matches and false negatives (calibrate the quality gates and any candidate threshold on a calibration split, report on held-out data); is 640x360 sufficient.
3. Packaging without installation: build with `ENABLE_FACE_MODELS=ON` (already cross-compiles), `faces.enabled=false`, prepare rollback exactly as for the previous packages.
4. XT5 (approval): install with one controlled reboot, faces disabled; regression (camera, Visual Memory, Object Search, D5 correct / wrong / interrupted, history, presentation resumption).
5. XT5 (approval + approved media): enable faces with a bounded backfill of approved Ad frames only (explicit `allow_real_biometrics`), measure p50 / p95 detector, alignment and embedder latency, search latency, CPU, NPU per core, RSS and PSS, NPU/CMA memory, SD writes, Weston preview FPS, queue depth, model load / unload behaviour; verify retention, purge and `faces.db` growth; disable and purge afterwards.
6. Report real results only; no threshold or model tuning on the evaluation data that is then reported as accuracy.

## 6. Exact outstanding requirements before approved-media testing
1. BrightSign legal / data-governance decision on the SFace weights: the Apache-2.0 notice is OpenCV Zoo's, the upstream repository has no licence, the training data of the released weights is not stated (CASIA-WebFace / VGGFace2 / MS1MV2 in the upstream code). Alternatives to consider if it is refused: a different embedder with a clear licence and provenance, or a commercially licensed model.
2. Approved, consented or licensed face media (identities, number of images per identity, resolution, expressions, ads containing faces, same person across ads), with location, access list, retention, deletion and the legal basis for processing biometric data, even for a proof of concept.
3. Written clearance to convert the SFace file (FP16) and to use it offline on that media; then the conversion, numerical comparison and the accuracy study of section 5.
4. The RetinaFace weights already in the package: confirm they may be used for this purpose (their provenance is outside this phase).
5. A decision, after seeing results on approved frames, between whole-frame and tiled detection, and the calibrated values of `min_face_px`, `min_det_score`, `min_sharpness` and any similarity threshold.
6. Separate approval for packaging, installation, reboot, configuration changes on the XT5, active-database changes and any commit / push.
