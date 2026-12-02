# Face Search on the XT5: scope and security validation (2026-11-24)

Scope approved by the owner: install `argus-ext-1795470933.zip`, apply the v2 configuration, verify the fail-closed indexing scope, the dashboard and synthetic live scanning on the **mock** backend. **No real face, no real model, `allow_real_biometrics` false throughout, no USB-camera face indexing, no purge, no production-session backfill, nothing committed.** Evidence (outside Git): `hw_validation_20261123_face/scope_val/`.

## 1. Installed package and hash

| | |
|---|---|
| Package | `argus-ext-1795470933.zip`, SHA-256 `f753b90c43865c08b662bdba63948c9515773eac5593773fcb6abc16d955fd80` (full hash verified on the host and on the card before installing) |
| Rollback | the previous `argus-ext-1795454131.zip` (SHA-256 `c609f711…1a79`, verified) copied to `/storage/sd/rollback/` before the install, and still there afterwards; the active config backed up as `argus-config.json.pre-scope-v4` (`eca43dd4…`); `faces.db` copied to `/storage/sd/rollback/faces.db.pre-scope-v4` (hash identical to the original) |
| Install | one successful install and one reboot. The first install attempt stopped at the unmount (`Device or resource busy`, a short-lived holder of the extension mount, as in the previous test) before anything was removed; the retry succeeded. No other package was touched |
| Installed contents | `vm_api_server`, `argus_display_bridge`, `dashboard/faces.js` and `manifest.json` read back from the running extension are **byte-identical** to the package. The binary contains none of `fake-real`, `TestOnlyFake`, `RknnRetinaRunner`, `RknnSFaceRunner`; the package holds no SFace, `.onnx` or other face-recognition weights (only the camera pipeline's `RetinaFace.rknn`, `yolox_s.rknn`, MobileNet embedder) |
| Preserved | display bridge (pid stable, 0 restarts, 0 RPC errors), Object Search store, Proof-of-Play store, `faces.db` (all pre-install rows unchanged, see 6) |

## 2. Configuration change

Only `visual_memory.faces`: the key `live_session_prefixes` was renamed `index_session_prefixes` (`["synth-"]`). Active SHA-256 `2a03d0f0…4c3c` (`argus-config.live-scan-synth-v2.json`). `enabled` true, `backend` mock, `allow_real_biometrics` false, `live_scan` true, no `approved_*_sha256` lists, no `purge` block, no camera face indexing. Applied by restarting only `vm_api_server` (no reboot). `/api/vm/faces/status` reports `session_scope_enabled true`, `session_prefixes ["synth-"]`, `allow_real_biometrics false`, `halted false`.

## 3. Fail-closed API results on the real XT5 (`tests/api/faces_xt5_scope_security.py`): 56/56

| required rejection | actual result |
|---|---|
| 1 missing `session_id` | no body, `{}`, `{"limit":50}`, frame ids without a session: **400 `scope_required`** |
| 2 incorrect `pop_session_id` | with the production id and with a synthetic id: **400 `unknown_field`** (it is no longer ignored) |
| 3 empty / wildcard | `""` 400 `scope_required`; `"*"` and `" "` 403; `synth-*`, `synth-%` 400 `backfill_refused`; non-string 400; 70-character id 400 |
| 4 multiple ids | a list, `"a,b"`, a `;` separator: 400; the field `session_ids`: 400 `unknown_field` |
| 5 production sessions outside the allow-list | the existing production session, `filter-test-1`, the look-alike `synthetic-1`, upper case `SYNTH-a2-1`, `x-synth-a2-1`, in modes new / retry / reindex: **403 `session_not_authorised`** (all with `limit` 1, so a defective safeguard could touch one frame at most) |
| 6 explicit production frame ids | named under the production session or `filter-test-1`: 403; a synthetic session plus production frame ids: accepted with the foreign ids dropped (`frames_out_of_scope` +2, total 0 frames); `/faces/detect` and search-by-box on production and `filter-test-1` frames: **403** |
| 7 unknown fields | `bogus`, `all`, `scope`, `session_prefixes` (widening the scope), `backend`, `allow_real_biometrics`, `model` on backfill, detect and search: **400 `unknown_field`** |
| 8 real biometric operation without approval | **Not exercisable on this build**: the XT5 binary has no real runner, so no request can reach one. Verified instead: backend mock, `allow_real_biometrics` false, 0 approved models, only the synthetic mock models loaded, 0 load failures, not halted; requests that try to switch the backend or claim approval are refused. The approval gate itself (detect, ROI search, backfill, live scan, no NPU context while blocked, bounded retries, hash allow-list) is verified on the **host** with the test-only `fake-real` backend, not on the player |

Positive controls: detect on a synthetic frame works (marked SYNTHETIC); a scoped backfill of an indexed synthetic session is accepted and re-indexes nothing. Two reruns were needed because of my own test expectations (a wildcard or blank id is refused with 403, not 400; an accepted synthetic request legitimately loads the mock models); the first run's output is kept as `api_scope_run1_expectation_errors.txt`.

**Excluded frames and rows.** After all 56 probes `faces.db` was **byte-identical** to its pre-test copy (same SHA-256): no new progress row, observation, embedding or crop for any session. The indexer counters stayed at 0 frames processed. That the picture of an excluded frame is never *opened* is proven by the host test with a read-counting frame source; on the player it is shown by the absence of any row and counter change, not by observing file reads.

## 4. Dashboard (real XT5, headless Chrome)

`tests/browser/faces_xt5_scope_ui_cdp.py`: **22/22**. The unscoped "Index the 50 most recent frames" button is gone; the indexing action stays disabled until an id is typed; it stays disabled and sends **nothing** (button click and Enter) for a wildcard, a space, two ids, 65 characters, an empty field, a list, the production session, `filter-test-1`, `filter-test-2`, `synthetic-1`, `SYNTH-1`, `x-synth-1`. A synthetic session enables it; the only request the page sent was `{"session_id":"synth-v4-a2","limit":50}`; the run finished 2/2 frames, 4 faces, 0 failed (more frames and observations than before). A first run exposed a flaw in my wait condition (it matched a stale "Backfill done" card); the page's request had been correct, and the test was fixed to wait for a new run.
`faces_xt5_live_cdp.py` (selection, search, thumbnails, comparison, PoP link): **28/28** after two stale expectations were updated: Person 2's top hits now come from several ad-B sessions (all similarity 1.0), and a frame of a non-synthetic session now shows "outside the indexing scope" with no search offered instead of "no face detected" (the intended effect of the fix; screenshot `ui_live/xt5_10_out_of_scope_frame.png`).

## 5. Synthetic live scanning and search

Sessions played through the real Proof-of-Play API: `synth-v4-a1` (ad A), `synth-v4-b1` (ad B), `filter-test-2` (non-synthetic, ad-b, 30 s), then after a service restart `synth-v4-a2` (ad A) and `synth-v4-b2` (ad B). **Every session: `playback_corroborated`, 3 of 3 checkpoints, 3/3 screenshots matching** (mean similarity 0.964–0.994).
- **Automatic indexing:** `synth-v4-a1` 10 frames / 20 faces and, after the restart, `synth-v4-a2` 18 frames / 36 faces and `synth-v4-b2` 17 frames / 21 faces were indexed live. `synth-v4-b1` was **not** indexed live: it followed ad A directly, and the 6 frames/minute cap with the stale-frame rule skipped it (by design, bounded; `skipped_stale` 51-54). It was then indexed by the scoped dashboard backfill (19/19 frames, 25 faces).
- **Session filtering:** `filter-test-2` has **no progress row and no observation**; `frames_filtered` rose to 8 (the remaining frames of that 30 s session were skipped as stale before reaching the filter). The 44 old rows of `filter-test-1` (29) and the production session (15) are unchanged. All 223 observations belong to `synth-` sessions.
- **Cross-ad mock search** (scores are mock artefacts): Person 1 (ad A left) against ad B session `synth-v4-b2`: best 0.878, 17 hits above 0.8; Person 3 (ad A right) against the same session: best 0.599, no hit above 0.8, as intended (Person 3 is not in ad B). Face search by id: client p50 17.7 ms, max 18.5 ms.
- **Restart:** only `vm_api_server` restarted; `faces.db` byte-identical before and after, live cursor unchanged, 0 duplicate observations (no repeated frame+box+model), and live scan indexed a new session afterwards.
- **Queues and models:** queue depth max 8 (cap), `dropped_queue_full` 0, 0 failed frames, 0 DB or detector errors, models loaded once (the mock pair, per process), 0 load failures, no NPU use by the indexer (NPU core 0 80% from the camera, cores 1-2 0%).

## 6. Indexing statistics (final `faces.db`, copy `final_faces.db`, `integrity_check` ok)

| session | progress rows | observations (= crops = vectors) |
|---|---|---|
| `synth-a-1` / `synth-a2-1` / `synth-a2-2` / `synth-b2-1` (earlier test, unchanged) | 19 / 19 / 18 / 19 | 19 / 38 / 36 / 24 |
| `synth-v4-a1` / `synth-v4-b1` / `synth-v4-a2` / `synth-v4-b2` | 10 / 19 / 20 / 17 | 20 / 25 / 40 / 21 |
| `filter-test-1`, production `s-1795017623847-aa6f` (the 44 old rows, unchanged) | 29, 15 | 0 |
| `filter-test-2` | 0 | 0 |

Total 223 observations, 223 vectors, 0 orphan vectors, 0 duplicates. Process counters since the last restart: 37 frames processed, 61 faces, 8 filtered, 0 failed.

## 7. Argus, Object Search and Proof-of-Play regression

Argus capture 29 fps (median over 173 samples, min 28), errors `[]`, ingest `ok` throughout. Object Search answers: by region id 5 results, 206 ms total (p50 200 ms; the first query after idle took 5.7 s, as before). Proof of Play: 5/5 sessions corroborated, 15/15 checkpoints captured; PoP adapter 0 errors. Display bridge running (pid stable across the restart of `vm_api_server`, 0 restarts, 0 RPC errors, `display_health` ok).

## 8. Performance (read-only sampling, 173 samples over ~15 min, 25 during playback)

| measure | previous mock validation | this run |
|---|---|---|
| Argus FPS | median 29, min 28 | median 29, min 28 (29 during playback) |
| Weston preview FPS | 5.0 during a session | 5.0 median during playback (0 between sessions) |
| CPU busy (8 cores) | median 10%, 14% in a session | median 10.5%, p95 16.2%, max 27% |
| `vm_api_server` RSS | 74 MB | 74 MB (max 92 MB in the first instance, during the dashboard backfill burst) |
| MemAvailable | – | min 2.7 GB |
| Indexing time per frame | 107 ms (detect 11.7) | **200 ms** (detect 12.5); the difference is outside the detector (JPEG decode, crop write on the SD card); not investigated |
| Face search by id (client) | p50 16.3 ms | p50 17.7 ms |

No paired "face search disabled" run was made, and no large or destructive SD benchmark.

## 9. Final player health

Installed `argus-ext-1795470933.zip`, one `vm_api_server`, v2 config active, live scan on for `synth-` only, capture 29 fps with no errors, bridge running, PoP and Object Search working, `faces` mock, `allow_real_biometrics` false, indexer idle and not halted. Rollback available: `argus-ext-1795454131.zip` and the configs on the card. No scope restriction failed, so live scan was not disabled.

## 10. Outstanding before any real face recognition

Model licence and provenance approval (SFace and the shipped RetinaFace weights are not cleared); approved evaluation media; a real-backend build (`ENABLE_FACE_MODELS=ON`) and an RKNN conversion check; an on-device test of the approval gate, bounded load retries and hash allow-list with a real runner (host-tested with `fake-real` only); NPU contention with the camera pipeline; calibrated quality and similarity thresholds (the sharpness gate rejects low-edge patterns); purge administrator token and the retention policy for crops and PoP evidence; handling of the 44 old no-face rows (expire from 2026-11-26 17:52Z, or a separately approved purge); the SD card is VFAT, so purged data can remain on the raw card.

## Conclusion

The **mock** Face Search implementation is hardware-validated for the scope and security fixes, the dashboard, synthetic live scanning, restart and regression on the XT5, within the limits above (the real-backend policy gate and "frame never opened" are host-proven, not observed on the player). It is **not** hardware-validated for real face recognition, which was not tested and remains blocked on the items in section 10.
