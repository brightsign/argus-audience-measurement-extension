# Face Search phase 2: real-model integration (host only), report

Date 2026-11-17. Scope: host-side only. **Not done, by instruction:** no package built for the player, no install, no reboot, no active-database migration, no XT5 configuration change, no real face processed, no commit, no push.
Third-party weights: one file (SFace FP32 ONNX) downloaded once into `face_models_quarantine/` (outside Git, mode 700) for interface inspection; it was not converted and never saw a face.

| # | deliverable | status | where |
|---|---|---|---|
| 1 | source-aware `faces.db` schema + tests | done (schema v2) | `docs/FACE_SEARCH.md`, `docs/DATABASE_SCHEMAS.md`, `libs/visual-memory/tests/test_face.cpp` |
| 2 | real RetinaFace backend | implemented, host-validated, cross-compiled, **not run on an NPU** | `docs/FACE_SEARCH_MODELS.md` section 1 |
| 3 | SFace licence / provenance assessment | done: **not cleared** beyond local offline evaluation | `docs/FACE_SEARCH_MODELS.md` section 2 |
| 4 | ONNX -> RKNN conversion findings | toolchain validated on a random-weight stand-in; **real weights not converted** (not cleared) | `docs/FACE_SEARCH_MODELS.md` section 2 |
| 5 | host numerical validation | done, 16 / 16 | `scripts/face/face_numeric_validation.py` |
| 6 | limitations for 640x360 display frames | documented | `docs/FACE_SEARCH_MODELS.md` sections 3-4 |
| 7 | XT5 RAM and NPU estimate | updated (phase 1 figure was too low) | `docs/FACE_SEARCH_HW_PLAN.md` |
| 8 | outstanding requirements for approved-media testing | listed | `docs/FACE_SEARCH_HW_PLAN.md` section 6 |

## Test results (all synthetic; no real face anywhere)
| suite | result |
|---|---|
| libvisualmemory unit tests (all) | **214 pass**, 2 disabled (those were disabled before this work) |
| ...of which Face Search | 41 in `test_face.cpp` (aligner, quality gates, analyzer, faces.db v2, source identity, v1 -> v2 migration, model identity and versions, attempts, reindex, modes, model change, lazy loading, restart + reindex, checkpoint-linked and missing JPEGs, biometric block) and 15 in `test_face_models.cpp` (priors, letterbox, decode, whole vs tiles, SFace input / embedder, L2 normalisation) |
| API end to end `tests/api/vm_faces_e2e.py` | 94 checks pass |
| browser `tests/browser/faces_ui_cdp.py` | 42 / 42 |
| numerical validation `scripts/face/face_numeric_validation.py` | 16 / 16 (priors, letterbox, decode, alignment vs numpy + OpenCV, SFace input, SFace ONNX behaviour) |
| unchanged features: display and camera object-search API suites, display Object Search UI | all pass (29 / 29 UI) |
| JS and Go proxy allow-list tests | pass |
| XT5 cross build with `-DENABLE_FACE_MODELS=ON` (RetinaFace and SFace RKNN runners linked into `vm_api_server`) | builds; **never executed on hardware** |

## What changed in the design
* Source-aware identity `(source_type, source_kind, frame_id)`; `camera` is reserved by the schema (a CHECK constraint) and refused by every path.
* Model identity includes the detector mode and the preprocessing version; processing progress is per model and counts attempts; `new` / `retry` / `reindex` bounded modes; `delete_model` / purge of superseded models.
* Lazy model loading and idle release; faces default to NPU core 2; the detector mode (whole vs tiles) is a stored part of the identity.
* Real backends (`RetinaFaceDetector` over `RetinaRunner`, `SFaceEmbedder` over `FaceEmbedRunner`) are plain C++ and host-tested; only the NPU calls (`src/tools/face_models_rknn.cpp`) are RKNN-specific and are off by default (`ENABLE_FACE_MODELS`).

## Headline findings
1. The face quality gate, not the detector, is the binding limit on 640x360 frames: about 11 % of the screen height for a 40 px stored face; whole frame vs tiles was studied geometrically only (no real recall figures exist).
2. SFace expects raw 0..255 RGB 112x112 and returns an un-normalised 128-d vector; the L2 normalisation is done by `FaceIndex`.
3. SFace licence status is unresolved: the upstream repository has no licence and the training data of the released weights is not stated.
4. The earlier memory estimate (+45 to +60 MB) was too low: revised to about +40 to +95 MB (planning value +65 MB) when both face models are loaded.
