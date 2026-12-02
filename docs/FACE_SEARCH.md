# Face Similarity Search for BrightSign display frames (host implementation, Phase 1)

Status: **host-side proof of concept only.** Nothing is installed on an XT5, no active database is touched, no real face model is packaged and no real face has been processed.
Everything below was tested with SYNTHETIC data (coloured squares with a marker frame) and mock models. Mock similarity scores say nothing about face-recognition accuracy.

Scope: persisted Weston/VOP2 display frames of Proof of Play (history samples and verification checkpoints) **only**. The audience camera is never used, no names are stored,
there is no person/identity table, no enrolment and no automatic labelling. Results are **candidate visually similar faces, not verified identities**; cosine similarity is not a
probability of identity and no threshold has been calibrated. Disabled by default.

## Pipeline

```
stored display JPEG (pop.db, incl. history rows that share a checkpoint JPEG)
  -> FaceDetector   boxes + 5 landmarks             (intended: the RetinaFace RKNN model; mock: SyntheticFaceDetector)
  -> quality gate   score / size                    (rejections are counted by reason)
  -> FaceAligner    5-point similarity transform -> 112x112   (real, model-free code)
  -> quality gate   sharpness of the central half
  -> FaceEmbedder   identity vector                 (intended: OpenCV SFace, 128-d; mock: MockFaceEmbedder)
  -> FaceIndex      faces.db: row + vector + crop + per-frame progress
```

Source code (all under `libs/visual-memory/`): `include/visualmemory/face_interfaces.h` (FaceDetector, FaceAligner, FaceEmbedder, mocks, SyntheticFaceDetector), `face_pipeline.h`
(FaceAnalyzer, quality gates, reason codes), `face_index.h` (faces.db), `face_indexer.h` (bounded asynchronous worker). API handlers are in `src/tools/vm_api_server.cpp`
(`/api/vm/faces/*`), the UI in `dashboard/faces.js`. The libraries contain no model code and no third-party weights.

Reused: `DisplayObjectSource` (JPEG resolution, including linked checkpoint JPEGs), the `ObjectIndexer` design (bounded queue, frames/min limit, persisted cursor, newest-first bounded backfill,
back-off, clean stop), the Proof-of-Play session metadata and the dashboard frame picker (`VMObjects.pickDisplayFrame`). Not touched: audience-camera inference, Weston/VOP2 capture,
Resilience gRPC, the 1 FPS history policy, D5 verification, camera Object Search, display Object Search.

## Model-independent interfaces

* `FaceDetector::detect(rgb, min_score) -> boxes + landmarks + score` (model identity: name, version, sha256).
* `FaceAligner::align(rgb, face) -> 112x112 aligned crop + transform` or a reason (no landmarks, eyes too close, roll too large, implausible layout, cut by the image edge).
* `FaceEmbedder::spec()` returns name, version, sha256, preprocessing id, **dimension**, dtype, metric; `embed(aligned) -> vector`. The dimension is never hard-coded: it is stored in `face_models`
  and checked for every vector. A search only compares vectors whose model identity, preprocessing, dimension, dtype, metric **and aligner** match (`409 incompatible_index` otherwise).
* Mocks for host tests: `MockFaceDetector` (callback), `SyntheticFaceDetector` (finds squares with a magenta frame), `MockFaceEmbedder` (deterministic projection of 8x8 block means).

## faces.db (separate file, `<visual_memory.storage_root>/faces/` by default), schema v2 (source-aware)

A stored frame is identified by **`(source_type, source_kind, frame_id)`**, never by the id alone:
`display / history / <display_history_frames.frame_id>` (also when the history instant shares a checkpoint JPEG), `display / checkpoint / <evidence_id>`, and `camera / "" / <frames.id>` which the schema **reserves but nothing enables**
(a `CHECK` allows only those combinations; every write path, the search, the list, the API and the dashboard are display-only; `face_source_enabled("camera")` is false and indexing a camera frame returns `SourceNotEnabled`, tested).

Tables: `face_models` (identity = detector name / version / SHA-256 + **detector mode** (`whole320`, `tiles320o48`) + aligner + embedder name / version / SHA-256 + **preprocessing version** + dimension + dtype + metric; `synthetic`),
`face_regions` (one row per face: source identity, session, expected / reported advertisement, capture UTC, playback offset, uncertainty, frame SHA-256, image size, box, landmarks, alignment transform, detector score, face size,
sharpness, eye distance, roll, yaw proxy, model id, crop path, `created_at`, `expires_at`; `UNIQUE(source_type, source_kind, frame_id, bbox, model_id)`), `face_vectors` (BLOB, `ON DELETE CASCADE`),
`face_frame_progress` (**per model**: `PRIMARY KEY(source_type, source_kind, frame_id, model_id)`; status ok | image_unavailable | error, faces found / indexed / rejected, rejection reasons, error, **`attempts`**, first / last attempt time), `face_meta` (live cursor).
No name, person or identity column or table exists. Schema diagram: `docs/DATABASE_SCHEMAS.md`.

* **Model identity and progress.** Any change of detector, detector mode, aligner, embedder (name, version, file hash), preprocessing version or dimension is a different `face_models` row = a separate embedding space with its own progress,
  so after a model change every frame is "new" again for the new model while the old observations stay (searchable only by queries of the old space) until `POST /faces/purge {"superseded_models": true}` or `FaceIndex::delete_model` retires them.
  A search compares only vectors of the query's embedder + preprocessing + dimension + aligner (the detector mode is not part of the embedding space, so faces found with another detector mode but the same embedder are comparable); otherwise `409 incompatible_index`.
* **Explicit bounded reprocessing** (`POST /faces/backfill {"session_id": "<exact id>", "mode": ...}`, always for ONE named session and bounded by `limit`; see "Indexing scope"): `new` (default: frames with no progress for the current model), `retry` (frames whose last attempt failed, at most `max_attempts`, default 3; a frame whose JPEG is back after `image_unavailable`),
  `reindex` (frames already processed: their observations for that model are deleted and re-created **in one transaction**, old crop files are removed only after the commit, a failure leaves the old observations intact). No mode creates duplicates (tested, including after a restart).
* **Migration.** v1 (phase 1, never deployed) is migrated in place by the rebuild procedure with every row and `face_id` kept and a verbatim `faces.db.pre-v2` copy (tested on a hand-built v1 file).
* Deduplication: the unique key plus the progress table; crash recovery: each frame is one transaction (rows, vectors, crop files, progress, cursor), orphan crop and `.tmp` files are deleted on open.
* Retention (configurable, short by default): face data (row + vector + crop) is deleted `embedding_retention_hours` (72 h) after it was indexed; the crop after `crop_retention_hours` (24 h); crop quota `max_crop_mb` (64 MB, oldest first); hard cap `max_faces` (20,000, oldest first). The worker prunes every `housekeeping_interval_s`.
  When a source frame no longer exists in Proof of Play the worker deletes its faces and progress. `POST /api/vm/faces/purge` deletes by session, superseded models or everything (with a confirmation phrase). Face data deletion never touches a source frame. `faces.db` runs with `PRAGMA secure_delete=ON` and a purge ends with `VACUUM`: a plain SQLite `DELETE` was measured to leave every deleted vector in the file, `secure_delete` leaves none (`scripts/face/validation/purge_verify.py`).
* Biometric safeguard: embeddings produced by a real (non-mock) detector or embedder are **refused** unless `visual_memory.faces.allow_real_biometrics` is true. With the real backend nothing is even *loaded* without it (see "Real-model policy"). Mock/synthetic data is always flagged `synthetic`.

## Configuration (`visual_memory.faces`, all optional; nothing runs unless `enabled` is true)

| key | default | meaning |
|---|---|---|
| `enabled` | false | master switch |
| `backend` | "none" | `none`, `rknn` (real RetinaFace + SFace runners: only in a build with `ENABLE_FACE_MODELS`, models loaded lazily; without the build option or an approved SFace file the API reports `models_unavailable`) or `mock` (CLI `--face-backend mock`, host tests) |
| `detector_model` / `embedder_model` | `model/RetinaFace.rknn` / `model/face/sface_fp16.rknn` (not packaged) | real backend model files |
| `detector_npu_core` / `embedder_npu_core` | 2 / 2 | core 0 is Argus, core 1 the object indexer / PoP embeddings |
| `detector_mode` / `tile_overlap` | `whole` / 48 | whole-frame letterbox (default) or native-scale tiles |
| `detector_channel_order` | `rgb` | channel order fed to RetinaFace (`rgb` = what Argus feeds; `bgr` = the upstream training order); part of the stored pipeline identity (`whole320-bgr`); choose by measurement |
| `idle_unload_s` / `max_attempts` | 120 / 3 | models released when idle; retry bound |
| `storage_root` | `<storage_root>/faces` | faces.db + face_crops/ |
| `allow_real_biometrics` | false | persist real face embeddings |
| `embedding_retention_hours` / `crop_retention_hours` | 72 / 24 | 0 disables a rule |
| `max_faces` / `max_crop_mb` | 20000 / 64 | caps |
| `min_face_px` / `min_det_score` / `min_sharpness` / `max_faces_per_frame` | 40 / 0.60 / 8.0 / 8 | **provisional, uncalibrated** quality gates |
| `live_scan` / `frames_per_minute` / `queue_depth` | false / 6 / 8 | live indexing of newly stored frames (bounded, rate limited) |
| `max_pending_per_session` / `max_tracked_sessions` / `stale_ttl_s` / `discovery_interval_ms` / `discover_batch` / `discovery_floor_lag_s` | 4 / 16 / 600 / 500 / 200 / 30 | the fair live scheduler (per-session pending limit, sessions tracked, frame expiry, discovery pacing); `slow_frame_ms` (300) sets the slow-frame log threshold; `legacy_newest_first_scan` (false) selects the first version's scheduler. See `docs/FACE_SEARCH_FAIR_SCHEDULER.md` |
| `index_session_prefixes` (alias `live_session_prefixes`) | (key absent = no scope) | **indexing scope** (see "Indexing scope"). When the key is **present**, whatever its value, every way of indexing (live scan, backfill, retry, reindex, explicit frame ids) and the on-demand detect / search-by-box only touch frames whose Proof-of-Play session id starts with one of the listed prefixes. A value that is not a list, an empty list, or a list without usable strings admits **nothing** (fail closed). The live cursor starts at the time of the first start, so frames stored earlier are never indexed automatically. |
| `approved_detector_sha256` / `approved_embedder_sha256` | `[]` | real models only: SHA-256 (hex, 64 characters) of the model files that may be used; an empty list approves nothing (see "Real-model policy"). Test doubles are exempt. |
| `max_model_load_attempts` / `model_load_backoff_ms` | 3 / 5000 | a failing model load is retried at most this many times, with exponential back-off (cap 5 min), then the indexer halts until the service is restarted |
| `max_backfill_frames` / `backfill_pause_ms` / `housekeeping_interval_s` | 100 / 150 / 300 | |

## API (loopback `vm_api_server`, proxied by the dashboard server; every route is `GET` or a same-origin JSON `POST`)

`GET /api/vm/faces/status` (scope, model, counts, exclusions, indexer, retention), `POST /faces/detect {kind, frame_id}`, `POST /faces/search` (by `{face_id}` or `{kind, frame_id, x, y, w, h}`; options `top_k`, `session_id`,
`expected_media_id`, `source_kind`, `start`, `end`, `min_similarity`, `exclude_query` default true), `POST /faces/backfill` (`session_id` **required**; `limit`, `kind`, `mode` new | retry | reindex, `start`, `end`, `frame_ids`; any other field is refused), `POST /faces/backfill/cancel`, `POST /faces/purge` (`session_id`, `superseded_models`, or `all` + confirmation), `GET /faces`, `GET /faces/{id}`, `GET /faces/{id}/image`.
A search whose box has no detectable, alignable face of acceptable quality returns `status: "rejected"` with the reason and no hits (never a misleading match). There is no upload, enrolment or identify route.

## Indexing scope: fail closed on every entry point

**The defect (found on the XT5, 2026-11-23).** The first live-scan allowlist (`live_session_prefixes`) covered live scan only. A manual `POST /faces/backfill` carried an optional session field; the test client sent `pop_session_id`
instead of `session_id`, the server ignored the unknown field, and the request meant "the 50 newest unprocessed frames of **any** session". It processed 29 frames of a non-demo session and 15 frames of an existing production
session. The mock detector found no face, so only 44 "no face" progress rows were written (no vector, crop or observation; reviewed read-only in `docs/FACE_XT5_LIVE_SCAN_REPORT.md`). The dashboard's "Index the 50 most recent
retained display frames" button sent exactly that unscoped request.

**The fix (host, library + API + dashboard; tests below).**

| rule | where it is enforced |
|---|---|
| A backfill names **one exact session** (`session_id`, 1..64 characters of letters, digits and `. _ : @ -`). Missing, empty, non-string, wildcard, list or malformed values are refused (`400 scope_required` / `invalid_argument`); there is no "all sessions" form. | API handler **and** `FaceIndexer::request_backfill` (library), so no other caller can omit it |
| Unknown or misspelt request fields are refused (`400 unknown_field`, naming the field): backfill, `/faces/detect`, `/faces/search`. | API |
| With a configured scope (`index_session_prefixes`) a session outside it is refused (`403 session_not_authorised`) for backfill, `detect` and search by box (the picture is not read). | API + library |
| Explicit `frame_ids` must belong to the named session: other sessions' ids are dropped (counted in `frames_out_of_scope`), never processed. | library, candidate selection |
| **Per-frame check in the single processing routine**, used by live scan, backfill, retry, reindex and explicit ids: a frame outside the scope, or outside the exact session the backfill was restricted to, is not read or decoded and leaves **no observation and no progress row** (an unknown frame under a scope is not recorded either). | library `process()` |
| A scope key that is present but not a usable list is a scope that admits nothing (also for live scan). | config parser + library |
| Dashboard: the button indexes **the one session the operator names** (disabled until a valid, in-scope id is typed; there is no index-everything action); the scope is shown. It sends `{"session_id", "limit": 50}` and nothing else. | `dashboard/faces.js` |
| USB-camera face indexing stays impossible: the only frame source is the display (Proof-of-Play) store. | unchanged |

Counters (`/faces/status` -> `indexer`): `frames_filtered` (live frames outside the scope), `frames_out_of_scope` (frames refused by the per-frame check), `backfill_refused_scope`.

## Real-model policy (host work; nothing real has been run)

The real backend (`rknn`, only when built with `ENABLE_FACE_MODELS`, which is OFF in every package so far) is guarded on **every** inference entry point, checked before a model file is read or an NPU context is created:

1. **`allow_real_biometrics`** is enforced for indexing (live, backfill), `POST /faces/detect` and ROI search (`403 biometrics_not_approved`). With the real backend and no approval, **no model is loaded at all**; if a model that turns out to be real is loaded by another factory it is **released at once** (no NPU context is retained) and the indexer halts (`state blocked`, `halted_kind approval`).
2. **Approved model hashes**: the SHA-256 of the detector and of the embedder file must be listed in `approved_detector_sha256` / `approved_embedder_sha256` (per role; an empty list approves nothing). The runner hashes the file **before** `rknn_init`; the indexer checks again after loading and releases a model that is not listed (`403 model_not_approved`, `halted_kind model_not_approved`).
3. **Bounded loading**: at most `max_model_load_attempts` failed loads, exponential back-off from `model_load_backoff_ms` (cap 5 min), no file re-read inside the back-off window; then the indexer halts (`halted_kind model_load_failed`) until the service restarts.
Tested on the host with real-looking fake models (`FaceIndexerModels.*`, `vm_faces_e2e.py` with the test-only `--face-backend fake-real`: compiled only into a host build configured with `-DENABLE_TEST_BACKENDS=ON` (never into a player package; verified: the XT5 binary contains no such string), reachable only as a command-line option, reads no model file).
Not done: any real RetinaFace/SFace run, NPU contention, calibration (see "Mock search is not recognition").

## Mock search is not real recognition

Everything validated on the XT5 so far (`docs/FACE_XT5_LIVE_SCAN_REPORT.md`) used the **synthetic mock backend**: a detector that finds a magenta marker frame and an embedder that averages 8x8x3 block colours of the aligned crop. It proves the data flow (display frames -> index -> search -> dashboard -> Proof-of-Play links), the scoping, the retention and the performance of the plumbing. Its similarity scores are properties of coloured test patterns; they say **nothing** about how well any face model would match real people, about false-match rates, or about NPU load with real models. No real face, RetinaFace/SFace weight or biometric data has been processed. A similarity from a real model would still be "looks similar to the model", not an identity.

## Remaining requirements before any real face is processed

* **Model licensing / provenance:** the packaged RetinaFace weights and any SFace-class embedder are not cleared for this use (`docs/FACE_SEARCH_MODELS.md`, `docs/FACE_MODELS_COMPLIANCE.md`); no conversion/packaging procedure for an embedder exists yet.
* **Privacy:** written approval for processing real faces, approved evaluation media with consent (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`), a retention decision (defaults 72 h / 24 h), the administrator credential for purges (`purge.admin_token_sha256`, not provisioned), secure erasure of old plaintext on the VFAT card (not available: `docs/FACE_XT5_FOLLOWUP_ASSESSMENT.md`) and encryption at rest with per-session keys (proposal only).
* **Engineering:** threshold calibration, yaw/pose gate, NPU contention tests with the camera pipeline, a first NPU run of the real runners, the approved-hash lists filled in for the cleared models.

## Known performance limitations (XT5, mock backend; from the live-scan report)

* SD-card maintenance is slow: a 2,000-face session purge took ~43 s and a VACUUM ~28.6 s on the card (~250x the host), the worst search 3.98 s while a purge ran; purge and VACUUM must run off-peak, never from a request thread (async purge design: `docs/FACE_XT5_FOLLOWUP_ASSESSMENT.md`).
* Indexing throughput is ~107 ms per frame with the mock models and is rate limited (6 frames/min live); real models will be slower and are untested.
* No same-window enabled-vs-disabled comparison exists; NPU contention with real models is untested; one Object Search query after idle took 5.7 s (probable model reload).
* A session's frames older than the newest ~`limit x 20 + 200` display frames are only reachable by a backfill with an explicit `start` / `end` or `frame_ids`.

## Dashboard

Visual Search -> **Face search (BrightSign display)** (selects the BrightSign Display source; the camera has no face search): index scope (frames stored / processed, faces indexed, exclusions by reason, model,
retention, quality limits, indexer state, bounded backfill), choose a Proof-of-Play session and display frame (the shared picker), detected faces as selectable boxes (usable = green, excluded = red dashed with the reason),
draw or type a box, search options (Top-K, session, advertisement, frame role, time window, exclude the query frame, opt-in minimum similarity), results as **visually similar faces** with crop, similarity, timestamp, session, ad,
offset, quality, a compare dialog (query vs result, original frame with the box) and the Open Proof-of-Play session link. Disabled and "models not available" states are explained, and the synthetic pipeline is announced.

## Tests (host, all synthetic)

| suite | result |
|---|---|
| libvisualmemory unit tests `tests/test_face.cpp` (aligner, quality gates, analyzer, faces.db v2, indexer, modes, model change, lazy loading) and `tests/test_face_models.cpp` (priors, letterbox, RetinaFace decode, whole vs tiles, SFace input / embedder) | 41 + 15 face tests (library total in `docs/FACE_SEARCH_PHASE2_REPORT.md`) |
| API end to end `tests/api/vm_faces_e2e.py` (real vm_api_server + PopStore fixture) | see `docs/FACE_SEARCH_PHASE2_REPORT.md` |
| numerical validation `scripts/face/face_numeric_validation.py` (C++ vs numpy / OpenCV references, SFace ONNX interface) | 16 / 16 |
| browser (Chrome CDP) `tests/browser/faces_ui_cdp.py` | see `docs/FACE_SEARCH_PHASE2_REPORT.md` |
| JS `tests/js/test_faces.js` (includes the backfill scope helper), Go `dashboard-server` allow-list tests | pass |
| indexing scope and real-model policy: library `FaceIndexerScope.*` (invalid / missing session, every route, excluded sessions never opened and no progress row, empty scope) and `FaceIndexerModels.*` (no load without approval, release of an unapproved model, hash allow-list, bounded load attempts); API `vm_faces_e2e.py` "INDEXING SCOPE" and "real-model policy" blocks; dashboard `faces_ui_cdp.py` (request bodies recorded) | pass (library 250 tests) |

Covered: schema creation, insertion, embedding persistence and retrieval, multiple faces per frame, history / checkpoint id isolation, deduplication, restart recovery, expired and missing JPEGs, linked checkpoint JPEGs,
top-K and session / ad / kind / time filters, excluding the query, no-face frames, rejected faces by reason, retention and deletion, biometric block, disabled and models-unavailable states, UI interactions and errors.
**Mock similarity values in these tests are artefacts of the mock embedder and must not be quoted as accuracy.**

Run: see the headers of the test files (`libs/visual-memory` tests build with the scratch CMake used for the other host tests; the e2e and CDP tests take the built `vm_api_server`, `vm_pop_fixture` and dashboard server).

Phase 2 (real-model integration, host only): `docs/FACE_SEARCH_PHASE2_REPORT.md`; model compliance evidence: `docs/FACE_MODELS_COMPLIANCE.md`; validation procedures and test-media requirements: `docs/FACE_VALIDATION_PROCEDURES.md`, `docs/FACE_TEST_MEDIA_REQUIREMENTS.md`. See also `docs/FACE_SIMILARITY_FEASIBILITY.md`, `docs/FACE_SEARCH_MODELS.md`, `docs/FACE_SEARCH_HW_PLAN.md`.

## Data lifecycle (host work, see `docs/FACE_DATA_LIFECYCLE.md`)
Session-scoped purge (`POST /api/vm/faces/purge` with `session_id` + `scope`, dry run by default, approval-gated evidence release, tombstone so the indexer cannot re-create purged data, journal + audit trail), `visual_memory.faces.max_observation_age_hours`, deferred thresholded VACUUM (`vacuum_min_interval_s`, `vacuum_min_free_ratio`, `vacuum_min_free_mb`; no VACUUM after a single-session purge), `visual_memory.faces.purge.{evidence_holds, history_min_retention_days, checkpoint_min_retention_days, require_approval_ref}`. Tombstones are `face_meta` rows (`suppressed_session:<id>`): faces.db stays schema v2.

Security of destructive operations: `visual_memory.faces.purge.admin_token_sha256` (SHA-256 hex of the administrator token; empty = real purges, wipe-all and model retirement are disabled) and `dashboard.vm_admin_token` (the same token on the dashboard proxy; empty = `/api/vm/faces/purge` is refused there). The token travels only in the `X-VM-Admin-Token` header. The confirmation phrases are anti-accident guards, never authorisation. Progress rows expire with the observations (`face_frame_progress`); the report separates `crop_files_unlinked` from `pop_files_unlinked`.
