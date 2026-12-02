# Face Search on the XT5: mock-backend live-scan validation (2026-11-23)

Scope approved by the owner: install `argus-ext-1795454131.zip`, enable live scan on the **mock** backend restricted to `synth-` sessions, play two synthetic advertisements, test the dashboard. **No real model, no real face, `allow_real_biometrics` false throughout, no USB-camera face indexing, no purge token.** Evidence (outside Git): `hw_validation_20261123_face/` (`live_scan/`, `ui_xt5_live/`, `pkg_v2/`, `synth_ads_v2/`). Every similarity below is a **mock artefact**, not face-recognition accuracy.

## 1. Installed package, configuration, rollback

| | |
|---|---|
| Package | `argus-ext-1795454131.zip`, SHA-256 `c609f7114c676880963f9bdf5ce23176c767813ddab0329b814e97d6d1f51a79` (full hash verified on the host and on the card before installing). One reboot. |
| Pre-install checks | `ENABLE_FACE_MODELS=OFF` in the build cache; the real runner classes (`RknnRetinaRunner`, `RknnSFaceRunner`) are not in the binary; the package holds no SFace or other recognition weights (only the camera pipeline's `RetinaFace.rknn`, `yolox_s.rknn` and the MobileNet embedder). |
| Contents vs previous package | identical to `1795452087` except `vm_api_server` (adds `live_session_prefixes`) and `manifest.json`; `argus_display_bridge` kept. |
| Config change | `visual_memory.faces.live_scan` false -> true and new `live_session_prefixes: ["synth-"]` (nothing else; `backend` mock, `allow_real_biometrics` false, no `purge` block). Active SHA-256 `eca43dd4…`. |
| New code | `FaceIndexerConfig.live_session_filter / live_session_prefixes`, counter `frames_filtered`; library test `LiveScanSessionAllowlistAdmitsOnlyListedSessionsAndAnEmptyListAdmitsNothing`. Documented in `docs/FACE_SEARCH.md`. |
| Rollback copies on the card | `/storage/sd/rollback/`: `argus-ext-1795014292.zip` (previous RF-DETR package), `…1795435307.zip` (faces, no bridge), `…1795452087.zip` (faces + bridge, no allowlist). Configs: `argus-config.json.pre-face-search` (original, byte-identical to the pre-install backup, `329c58ec…`), `.faces-mock` (`969c175d…`, live scan off), `.live-scan-synth` (active). |
| Disable live scan | copy `argus-config.json.faces-mock` over `argus-config.json` and restart `vm_api_server` (or reboot). Full rollback: reinstall a zip from `rollback/` with the install procedure; needs approval. |

## 2. Workflow results on the player

**Synthetic ads** (`scripts/face/synthetic_ads.py`): Person 1 (stripes) in A and B, Person 2 (checker) in B only, Person 3 (rings) in A only. The first pair was registered as `synth-ad-a/b`; the player displays the clip larger than its 640×360 capture, so Person 3 was cut off at the frame edge and correctly rejected as too small (kept as `synth-a-1`). Version 2 (`synth-ad-a2/b2`) keeps the markers in the visible area. Sessions: `synth-a-1`, `synth-a2-1`, `synth-b2-1`, `synth-a2-2` (after the service restart), plus the non-synth `filter-test-1` (production ad B). All four synthetic sessions: Proof of Play **playback corroborated**, 3 of 3 checkpoints each, via the existing Weston/VOP2 gRPC path.

| check | result |
|---|---|
| Argus capture, bridge, Proof of Play, Object Search after the install | 29 fps, errors `[]`, `database_failures` 0; bridge running (`pid` stable, 0 restarts, 0 RPC errors); PoP adapter 0 errors; Object Search answers (p50 192 ms) |
| Display history frames discovered automatically | yes: 1 fps history frames of each session, picked up by live scan from the cursor set at start (existing history untouched by live scan) |
| Only `synth-` sessions indexed | **yes**: faces by session `synth-a-1` 19, `synth-a2-1` 38, `synth-b2-1` 24, `synth-a2-2` 36 (live, after the restart) = 117; none from any other session |
| `frames_filtered` | 27 -> 29 for `filter-test-1`: **all 29 stored frames of the non-synth session were filtered**, none read |
| Mock faces and embeddings in `faces.db` | 117 observations (81 vectors in the pulled copy taken before `synth-a2-2`; `integrity_check` ok); detector `synthetic_marker_detector`, embedder `mock_face_embedder`, 128-d |
| Quality gate | cut-off marker -> `face_too_small` (13); checker marker -> `too_blurred` (12, then 4): the provisional sharpness gate rejects low-edge patterns |
| Restart | only `vm_api_server` restarted (no reboot, uptime 826 s): cursor unchanged, 73 faces unchanged (count taken straight after the restart), a new session `synth-a2-2` indexed live afterwards, **0 duplicate observations** (no repeated frame+box); a session-scoped backfill of an already indexed session processed 0 frames |
| Queue and rate limits | `frames_per_minute` 6, queue 8: a 20 s session (1 fps) is sampled (`skipped_stale` 1-2 per session, `dropped_queue_full` 0); the queue drains about 6 frames/min; no errors |

**Dashboard on the real XT5** (`tests/browser/faces_xt5_live_cdp.py`, headless Chrome, screenshots `ui_xt5_live/xt5_*.png`): **28/28**: mock-pipeline banners ("Synthetic test pipeline… say nothing about real face recognition", `synthetic` tags, `SYNTHETIC` model line), index scope counters, frame picker, numbered face boxes, frame facts (session, ad, offset ±252 ms), search results with crops, timestamps, ad names, offsets, quality, Proof-of-Play links, side-by-side compare dialog with the original frame, session link opening `#pop?session=synth-b2-1`, draw-a-box search, a frame without a face (no search offered), no console errors. (The expired-JPEG case is covered on the host, 42/42; it was not created on the production card.)

**Cross-advertisement search** (mock scores): Person 1 from ad A against ad B alone: all 19 Person-1 faces of ad B rank first (0.873–0.878), then the 5 Person-2 faces (≤ 0.66); Person 1 against everything: 0.997–1.000 (same marker, other frames); Person 2 query -> Person 2 in other ad-B frames first; Person 3 against ad B: best 0.60 (no close match); drawn box around Person 1: top 0.95+. Cross-ad scores are below 1.0 because position, background and the real display pipeline change the crop. The scores are properties of the mock embedder.

## 3. Performance (read-only sampling, 20 min window with 5 sessions; no large or destructive tests)

| measure | live scan off, idle (baseline) | live scan on, sessions + indexing |
|---|---|---|
| Argus capture FPS | 29 | median 29, min 28 (28 samples during sessions: 29) |
| Weston preview FPS | – | 5.0 while a session is active; 0 idle |
| PoP checkpoints | – | 15 of 15 captured (`ok`, resilience_grpc) |
| FaceIndexer | – | 68 frames since restart, 0 failed, 0 DB / detector errors, queue max 8 (cap), 0 dropped; detect 11.7 ms, align 4.0 ms, embed 0.7 ms, 107 ms per frame (includes JPEG decode and crop write) |
| Face Search query | – | by face id: client p50 16.3 / p95 18.1 / max 18.5 ms (n=60, LAN), server 6.6 / 7.7 / 8.1 ms; detect on a stored frame p50 31 / p95 54 ms |
| Object Search | – | by region id: p50 192 / p95 197 ms; one outlier of 5.7 s (first query after idle, probably model reload) |
| CPU busy | load 2.4–2.6 | median 10% idle, 14% in a session, 12% while indexing (8 cores) |
| NPU | core 0 84% (camera) | core 0 80–82%, cores 1–2 0% (mock backend uses no NPU) |
| `vm_api_server` RSS | 65 MB | 74 MB |
| SD writes (mmcblk1) | – | 3.5 MB/min quiet, 4.8 MB/min during sessions (all writers; not attributable to face indexing alone) |

Limits: there is no matching "Face Search disabled" run in the same window (the baseline column is a single snapshot of the enabled-idle player); mock indexing does not use the NPU, so **NPU contention with real RetinaFace/SFace is untested**; only the Argus FPS, PoP checkpoints and Object Search latency were observed alongside it.

## 4. Deviations, failures and their causes

1. **An unscoped manual backfill ran against production history (my mistake).** I called `POST /api/vm/faces/backfill` with the field `pop_session_id`; the API's field is `session_id`, so the scope was ignored and the 50 newest unindexed frames were processed: 29 frames of my own non-synth `filter-test-1` and **15 frames of one existing production session** (`s-1795017623847-aa6f`, 18 Nov). The mock detector found no face in any of them: only 44 progress rows (session id, capture time, "no face") were written, no vectors, no crops. This contradicts the safeguard "do not scan existing production display history". The rows expire with the 72 h retention; I did not delete them (no purge token). **On the installed package (1795454131) the backfill API accepts any session**, and the dashboard's "Index the 50 most recent retained display frames" button is unscoped: the allowlist covers live scan only. Backfill must be treated as unscoped until the fix in section 7 is deployed.
2. The first ad pair had Person 3 cut off (display larger than the capture): redesigned, not a software fault.
3. Test-harness errors (stale result cards, an over-strict 0.99 threshold for cross-ad matches) were fixed in `faces_xt5_live_cdp.py`; they were not product defects.
4. The install needed a second attempt: the production `vm_api_server` survived `bsext_init stop` and held the mount (stopped by PID).

## 5. Release blockers for any real backend (recorded as required)

1. `/faces/detect` and ROI search bypass `allow_real_biometrics` (they use `with_analyzer`, which ignores the approval gate).
2. An approval-blocked indexer still loads the real models, registers them, and never unloads the NPU contexts (`face_indexer.cpp`: the blocked branch skips idle unload).
3. Model-load failures retry without a cap (re-reading and re-hashing the file every back-off).
4. Model SHA-256 is recorded but never compared with an approved allowlist.
Do not enable a real backend until these are fixed and separately tested. Other gaps from the audit: no conversion script or packaging for an SFace-class model, no first NPU run, no yaw/pose gate, thresholds uncalibrated, the packaged RetinaFace weights and any SFace weights are not cleared.

## 6. Final state (of the hardware test)

Player healthy (29 fps, no errors, `database_failures` 0, bridge running, PoP and Object Search working, `faces` mock with live scan restricted to `synth-`). Installed: `argus-ext-1795454131.zip`. Not committed. Not done: real-model tests, NPU contention, disabled/enabled paired run, expired-JPEG case on the player, any purge.

## 7. Follow-up after the test (host only: fixes, review, consistency check)

Nothing below is installed on the player; the installed package is still `1795454131`.

**Indexing scope fixed (host).** The defect of item 4.1 (a misspelt field turned a backfill into "every session") is closed on every entry point: a backfill must name one exact session (`session_id`); unknown fields are refused (`unknown_field`); `index_session_prefixes` (alias `live_session_prefixes`) now covers live scan, backfill, retry, reindex, explicit frame ids, `/faces/detect` and search by box; the single per-frame routine refuses an out-of-scope frame without reading it or writing a progress row; a scope key that is not a usable list admits nothing; the dashboard button indexes only the session the operator names. Details and tests: `docs/FACE_SEARCH.md` ("Indexing scope").

**Real-backend blockers fixed (host).** (1) `/faces/detect`, ROI search, backfill and live scan enforce `allow_real_biometrics` before reading a frame; (2) with the real backend nothing is loaded without approval, and a model found real without approval is released at once; (3) load failures are bounded (`max_model_load_attempts`, exponential back-off) then the indexer halts; (4) model hashes must be on `approved_detector_sha256` / `approved_embedder_sha256` (the runner hashes before `rknn_init`). Tested with fake "real" models only; no real model was run.

**The 44 unintended progress rows (read-only review of the pulled copy `faces_copy_after_backfill.db`, sha256 `dd5061b7d039…`, `integrity_check ok`; `scripts/face/review_unintended_progress.py`).**

| session | progress rows | status | faces found / indexed | observations | vectors | retained crops | frames captured | rows created |
|---|---|---|---|---|---|---|---|---|
| `filter-test-1` (non-demo, my own control session) | 29 | all `ok` | 0 / 0 | 0 | 0 | 0 | 2026-11-23 17:47:20-17:47:48Z | 17:51:57-17:52:02Z |
| `s-1795017623847-aa6f` (existing production session) | 15 | all `ok` | 0 / 0 | 0 | 0 | 0 | 2026-11-18 16:00:39-16:00:53Z | 17:52:03-17:52:06Z |

29 + 15 = 44. The copy holds 101 progress rows in all (the rest belong to the four `synth-` sessions), 81 observations and 81 vectors, **none** of which belongs to either session, and no vector without an observation. So the frames of these two sessions produced only "no face" progress rows (session id, frame id, capture time): no embedding, no crop, no box. Their retention horizon is 72 h after creation, i.e. they disappear on their own from 2026-11-26 17:52Z (earlier if housekeeping finds the source frames gone). The copy is a snapshot from before the later `synth-a2-2` session; the player's current file was not re-read.
**Cleanup plan (not executed).** Preferred: the application's own session purge, once an administrator token is provisioned (it is not): `POST /api/vm/faces/purge {"session_id": ..., "scope": "faces", "dry_run": false, "confirm": "purge session", "suppress": true}` per session (29 and 15 rows; a faces-only scope never touches a Proof-of-Play frame; `suppress` also tombstones the session so it cannot be indexed again). Dry run with the application's planner on a scratch copy on the host: `filter-test-1` -> 0 observations, 0 crops, **29 progress rows**; `s-1795017623847-aa6f` -> 0 observations, 0 crops, **15 progress rows**. The plan, the equivalent SQL for review and the dry-run output are printed by the script. Alternative: do nothing and let retention remove them. Nothing was deleted or purged on the player; running even the dry run on the player would append to its audit file, so it was not run there.

**Consistency of the Person 3 scenario.** Intended content: ad A = Person 1 + Person 3; ad B = Person 1 + Person 2. Checked against the faces in the pulled database (box positions in the 640x360 capture; the clip is shown larger than the capture, so ad coordinates are scaled by ~0.74):

| session | faces by position | reading |
|---|---|---|
| `synth-a-1` (first ad A) | 19 on the left (x 110-143), **0 on the right** | Person 1 only: Person 3 sat at the frame edge and was rejected (`face_too_small`, 15 frames found 2 / indexed 1). Consistent with the report, and the reason the ads were redrawn |
| `synth-a2-1` (ad A v2) | 19 left (x 63-96) + 19 right (x 313-346) | Person 1 + Person 3 in every indexed frame: as intended |
| `synth-b2-1` (ad B v2) | 19 right (x 327-359) + only **5** left (x 83-106) | Person 1 in every frame, Person 2 (checker) in only 5: the provisional sharpness gate rejects the checker pattern (`too_blurred`) in the other 14 frames |

Person 3 does not occur in ad B, so "Person 3 against ad B: best 0.60, no close match" is the correct and intended outcome, not a failure. Two corrections to read the earlier statements with: Person 2 is **weakly** covered (5 faces, so "Person 2 ranks first among ad-B faces" rests on 4 other faces), and the first-pair session `synth-a-1` is not a valid "ad A with Person 3" scenario. The report's cross-ad ranking (19 Person-1 faces of ad B first, then the 5 Person-2 faces) matches these numbers exactly.

**Regression (host, after the changes).** Library 250 tests pass (241 + 9 new: scope, fail-closed, real-model policy, bounded loading); `vm_faces_e2e.py` passes including the new scope and fake-real checks; lifecycle stress, Proof-of-Play (`vm_pop_e2e`, provisioning, display e2e), Object Search (manual, auto, display e2e and UI), Go dashboard tests, JS tests and the browser suites (faces 52/52, display panel / search / history, PoP demo) pass; see the summary in the delivery message.

## 8. Prepared package and recommended hardware verification (NOT installed; needs explicit approval)

| | |
|---|---|
| Package | `argus-ext-1795470933.zip`, SHA-256 `f753b90c43865c08b662bdba63948c9515773eac5593773fcb6abc16d955fd80`, 74,449,452 bytes (copy and hash in `hw_validation_20261123_face/pkg_v4/`) |
| Differs from the installed `1795454131` in | `RK3588/vm_api_server` (scope, real-model policy), `RK3588/dashboard/faces.js` (scoped backfill button), `manifest.json`; `argus_display_bridge` kept (sha256 `601bbb8d…1a31b`) |
| Checked in the package | built with `ENABLE_FACE_MODELS=OFF`: no `RknnRetinaRunner` / `RknnSFaceRunner` string, no `fake-real` test backend (host-only option), no SFace or `.onnx` file; models are only `RetinaFace.rknn`, `yolox_s.rknn` and the MobileNet embedder as before |
| Config | `pkg_v4/argus-config.live-scan-synth-v2.json` = the active config with the key renamed to `index_session_prefixes` (`["synth-"]`); the old key still works as an alias; `backend` mock, `allow_real_biometrics` false |

**Recommended verification on the player (after approval; one install, one reboot, no real model):**
1. Verify the package hash on the card; keep `1795454131` as a rollback copy (the installer's move variant puts the replaced zip into `/storage/sd/rollback/`); back up the active config; install; one reboot; confirm capture FPS, errors `[]`, the bridge running, PoP and Object Search answering.
2. Install the v2 config; restart only `vm_api_server` (procedure in the memory notes); `/api/vm/faces/status` must show `session_scope_enabled true`, `session_prefixes ["synth-"]`, `halted false`, `allow_real_biometrics false`.
3. Refusal checks that create nothing: `POST /faces/backfill` with no body, with `pop_session_id`, with `{"limit": 50}`, with a wildcard, with an existing production session id and with `frame_ids` of one: expect 400 `scope_required` / `unknown_field` / 403 `session_not_authorised`; `/faces/detect` on a production frame: 403; compare `faces.db` progress-row counts for every non-`synth-` session before and after (must be unchanged).
4. Dashboard: the backfill button is disabled until a `synth-` id is typed; typing a production id keeps it disabled; the request body is `{"session_id", "limit": 50}`.
5. Play the two synthetic ads under `synth-` ids (existing demo tools): live scan indexes them; a scoped backfill of one `synth-` session processes only that session; `frames_filtered` / `frames_out_of_scope` rise for the other sessions' frames, with no new progress row for them.
6. Spot performance (capture FPS, `vm_api_server` RSS, indexing ms/frame) and compare with section 3; then roll back or leave as approved.
7. Not part of this step: the 44 old progress rows (they expire on 2026-11-26; a purge needs an administrator token that is not provisioned and separate approval), any real model, any purge or VACUUM benchmark on the production card.
