# Face Similarity Search (BrightSign display only): feasibility assessment

Status: feasibility assessment (2026-11-17). The host-side implementation with mock models followed: see `docs/FACE_SEARCH.md`, `docs/FACE_SEARCH_MODELS.md` and `docs/FACE_SEARCH_HW_PLAN.md`. Still no real model, real face or player change.
Scope: stored Weston/VOP2 display frames in `pop-grpc-demo/pop.db`. No audience-camera face indexing, no names, no identity database.

## 1. Verdict

| Question | Answer |
|---|---|
| Can the pipeline be built on existing code? | Yes. The display frame source, bounded indexer, source-aware keys, checkpoint-linked JPEG handling and the dashboard Object Search structure all exist and can be reused. |
| Can the existing RetinaFace model be reused? | Partly. It is on the player and outputs boxes, scores and 5 landmarks, so alignment is possible. Its fixed 320x320 input makes small faces in a 640x360 frame very small (section 3). Not yet run on a display frame. |
| Can MobileNetV2 object embeddings be used? | No, by requirement and by design (ImageNet appearance features, not identity). |
| Is a face embedding model available? | Candidates exist, but **no model has been selected, downloaded, converted or run**, and the licences are unresolved (section 4). |
| Can it be validated now? | **No. There is no approved face test media** (section 5). |

## 2. Reusable code (verified in the repository)

| Need | Existing piece |
|---|---|
| Read stored display JPEGs, including checkpoint-linked history frames | `DisplayObjectSource` (`libs/visual-memory/src/object_frame_source.cpp`) with the linked-frame fix |
| Unambiguous frame key | `(source_type, kind, id)`: history `frame_id`, or checkpoint `evidence_id` |
| Bounded asynchronous indexing, rate limit, persisted cursor, backfill | `ObjectIndexer` (`libs/visual-memory/src/object_indexer.cpp`) |
| NPU model wrapper for `vm_api_server` | `YoloxDetector` pattern (`src/tools/yolox_detector.{h,cpp}`), own RKNN context on a chosen core |
| Provenance columns (session, media, offset, uncertainty) | `object_regions` in `objects.db` schema v3 |
| Dashboard flow: picker, box selection, results cards, session links | `dashboard/objects.js` |
| Model identity/checksum registry | `object_models` / `pop_models` tables |

Proposed new pieces: a `faces.db` store (separate file, own migration), a `FaceDetector` (RetinaFace), a `FaceEmbedder`, a `FaceIndexer` (same worker pattern, disabled by default), API routes, and a Face Search mode in Visual Search. Camera and display Object Search, Proof of Play and Weston are not touched.

## 3. RetinaFace on 640x360 display frames

Facts verified in the repository and package:
* `model/RetinaFace.rknn` (18.9 MB) is in the RK3588 package. Active config: `input_size [320, 320]`, runs on NPU core 0 inside Argus (`attention_demo`).
* Post-processing (`src/retinaface.cc`) reads three outputs: locations, scores and **landmarks** (`outputs[2]`), with 4,200 priors (320x320). So five facial landmarks are available for alignment.
* Argus applies `CONF_THRESHOLD 0.10`, `VIS_THRESHOLD 0.25`, NMS 0.5, letterbox padding. These are Argus detector settings and would not be changed.
* `vm_api_server` already creates its own RKNN contexts (MobileNetV2, YOLOX-S) on core 1, so a separate RetinaFace context is feasible. Whether that context can use the existing model file unchanged is **not yet verified on the player**.

Geometry (calculation, not measurement). Display frames are 640x360, of which 576x360 is the picture (the 1280x800 visible area scaled by 0.45); the rest is black bars.
* A face of H screen pixels becomes about 0.45 H in the stored frame. Letterboxed into a 320x320 input the 640x360 frame is scaled by 0.5, so the face is about 0.225 H.
* For a face to be about 40 px tall in the stored frame (a common practical floor for recognition, an assumption to be tested), it must be about 90 px tall on the 1280x800 screen, i.e. roughly 11 % of the screen height.
* At the 320x320 detector input the same face is about 20 px, near the lower limit of a 0.25-width RetinaFace.

Consequence: **only fairly large (close-up) faces will be usable, and the detector input scale is the first limit.** Options to evaluate: (a) the existing 320x320 model on the whole letterboxed frame (cheapest, weakest); (b) the same model on overlapping 320x320 tiles at native scale (about 4 tiles per 640x360 frame, 4x the NPU work, higher recall for small faces); (c) a RetinaFace/SCRFD export with a larger fixed input (needs conversion). These must be compared on approved frames. The 640x360 stored resolution cannot be raised, because it is the capture policy and must stay unchanged.

## 4. Face embedding model candidates

None has been downloaded, converted or run. Licence findings come from web search results (secondary mirrors) and **must be verified by someone with the authority to decide**.

| Candidate | Output | Licence status (as found) | Notes |
|---|---|---|---|
| MobileFaceNet / ArcFace `w600k_mbf` (InsightFace buffalo packs) | 512-d | Pretrained packs: **non-commercial research only**; commercial use needs a licence from InsightFace. Code is MIT, weights are not. | Best-known accuracy for its size. Not usable in a shipped product without a licence. |
| SFace (OpenCV Zoo) | 128-d | Reported Apache-2.0 for the model files; training-data terms not checked. | Permissive-looking, smaller vector (512 bytes). Needs 112x112 aligned input. |
| Other MobileFaceNet/ArcFace ONNX/TFLite releases | 128-512-d | Vary; training sets (for example MS-Celeb-1M) have their own consent and licence problems. | Each needs a separate licence and data-provenance check. |

Conversion toolchain: the player runtime is `librknnrt 2.3.0` (from the package). `rknn-toolkit2 2.3.0` is downloadable for this host (Python 3.12, x86_64), the same version used for the existing MobileNetV2 and YOLOX-S models. INT8 quantisation needs a calibration set of face crops, which again needs approved face data. FP16 conversion needs none.

Recommendation for the proof of concept: prototype with a model whose licence permits internal evaluation (SFace is the permissive candidate), and treat the production model and its licence as a separate decision. Report accuracy for the model actually used. Do not tune thresholds on the evaluation data and then report accuracy from the same data.

## 5. Test media: the blocking item

The validation in the specification needs approved, licensed or consented face media: the same face across frames, different faces in one advertisement, the same face across advertisements, multiple faces, small or blurred faces, no-face frames.

* **Nothing suitable has been approved.** The stored Ad A/B/C display frames come from BrightSign demo videos (Ad A and B contain people) whose usage terms for biometric experiments I have not been told. The audience camera frames show real people and are out of scope and must not be used.
* I will not use unlicensed or identifiable images, and I will not invent results. Until media is approved, only the following can be done: host code, unit tests with synthetic non-face data, no-face frames, expired/linked JPEG handling, deduplication and restart recovery (these do not need real faces).
* Needed from you: approved media (for example consented volunteers or a licensed dataset), with the storage location, access list and retention you want.

## 6. Proposed `faces.db` schema (draft for review)

```
face_models(model_id PK, detector_name, detector_version, detector_sha256,
            embedder_name, embedder_version, embedder_sha256, preprocessing, dimension, dtype, metric,
            UNIQUE(...))
face_regions(face_id PK AUTOINCREMENT,
  source_kind TEXT NOT NULL,            -- 'history' | 'checkpoint'
  frame_id INTEGER NOT NULL,            -- history.frame_id or evidence.evidence_id (never alone)
  pop_session_id, expected_media_id, reported_media_id,
  capture_utc_ms, playback_offset_ms, time_uncertainty_ms,
  bbox_x, bbox_y, bbox_w, bbox_h, image_w, image_h,
  landmarks BLOB/JSON (5 points), align_params,
  det_score REAL, quality_json (face_px, blur, pose/score components),
  model_id FK, crop_path, crop_removed_at, created_at, expires_at,
  UNIQUE(source_kind, frame_id, bbox_x, bbox_y, bbox_w, bbox_h, model_id))
face_vectors(face_id PK/FK ON DELETE CASCADE, embedding BLOB)
face_frame_progress(source_kind, frame_id, model_id, status, faces_found, faces_indexed,
                    faces_rejected, reject_reasons JSON, error, processed_at,
                    PRIMARY KEY(source_kind, frame_id, model_id)) WITHOUT ROWID
face_meta(key, value)
```
No names, no person table, no identity labels. Retention is by configurable days for crops and for embeddings (shorter default than frames), plus deletion of a session's faces when that session or its frames are removed. Indexing is disabled by default.

## 7. Planned order of work and what each step needs

| Step | Output | Needs approval or input |
|---|---|---|
| 1 | This assessment | done |
| 2 | Model selection and conversion trial (RetinaFace ONNX source, face embedder, RKNN FP16/INT8) | **licence decision; approved media for INT8 calibration** |
| 3 | Host implementation: `faces.db`, `FaceIndexer`, API, tests with mock detector/embedder | none |
| 4 | Offline validation on approved frames: retrieval accuracy, false matches, false negatives, resolution adequacy | **approved media** |
| 5 | Dashboard Face Search (picker, selectable boxes, manual box, results, exclusions panel) and DB retention | none (mock data) |
| 6 | XT5 memory/performance estimate and deployment plan (no install) | measurements on the host and, later, on hardware with separate approval |

Nothing will be installed, migrated, rebooted or pushed without separate approval.
