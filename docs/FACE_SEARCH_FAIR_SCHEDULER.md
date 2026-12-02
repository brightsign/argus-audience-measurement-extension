# Face Search: fair live-scan scheduler and per-phase instrumentation (host-validated, not installed)

Implements the two improvements identified in `docs/FACE_SEARCH_SAMPLING_LATENCY_ASSESSMENT.md`. **Host only**: mock models, synthetic frames, nothing installed on the XT5, `baseline_frozen_20261124/` untouched. The XT5 behaviour described here is a prediction until the hardware procedure in section 8 is run.

## 1. What changed (files)

| file | change |
|---|---|
| `libs/visual-memory/include/visualmemory/object_frame_source.h`, `src/object_frame_source.cpp` | `list_scoped_after()` (scope applied in the source query before any limit, oldest first) with a filtering default for any source; `newest_capture_ms()` |
| `libs/visual-memory/include/visualmemory/pop.h`, `src/pop_store.cpp` | `PopStore::display_frames_scoped()`: the prefix restriction is part of the SQL `WHERE`, as exact range comparisons (`session_id >= prefix AND < next(prefix)`: case-sensitive, no LIKE wildcards) |
| `libs/visual-memory/include/visualmemory/face_indexer.h`, `src/face_indexer.cpp` | the scheduler, per-session statistics, per-phase timing, slow-frame log, configuration |
| `libs/visual-memory/include/visualmemory/face_pipeline.h`, `src/face_pipeline.cpp` | crop-encode time measured |
| `libs/visual-memory/include/visualmemory/face_index.h`, `src/face_index.cpp` | crop-file write time and SQLite `COMMIT` time measured in `index_frame` |
| `src/tools/vm_api_server.cpp` | configuration keys; `/api/vm/faces/status` additions |
| `libs/visual-memory/tests/test_face.cpp`, `tests/api/vm_faces_e2e.py` | 17 new library tests, status checks |
| `docs/FACE_SEARCH_FAIR_SCHEDULER.md` (this), `docs/FACE_SEARCH.md`, `docs/FACE_SEARCH_SAMPLING_LATENCY_ASSESSMENT.md` | documentation |

No dashboard change. USB-camera face indexing stays impossible (the only source is the display store). `allow_real_biometrics`, the scope checks, the approval gate and the model allow-list are unchanged.

## 2. Scheduler design

**Discovery (every `discovery_interval_ms`, default 500 ms).** `list_scoped_after(cursor, prefixes, discover_batch)` returns only frames of sessions whose id starts with a configured prefix, oldest first. Excluded frames never leave the database, never occupy a candidate slot, are never read, and never get a progress row. The per-frame scope check in `process()` and the check in discovery stay as a second, independent barrier: a source that ignores the scope (tested with `LeakySource`) still cannot get an excluded frame opened; its frames are counted in `frames_filtered`. An empty scope list admits nothing; a frame without a session never matches a scope. A full batch never ends inside one timestamp (the tail with the last timestamp is deferred to the next cycle). Frames whose JPEG retention already removed, and purged (suppressed) sessions, are not candidates.

**No repeated rescanning of excluded frames.** When a discovery window holds nothing **new** (rows already handled do not count; see `docs/FACE_SEARCH_FLOOR_JUMP.md`), the discovery cursor moves to *(capture time of the newest frame of any session) minus `discovery_floor_lag_s`* (30 s), via an O(1) lookup. A long run of production-only traffic is therefore scanned once; later cycles only look at the last 30 s + the 15 s overlap. Assumption: a frame is stored within 45 s of its capture time (floor lag + overlap). (The first version jumped only when the window returned no row at all, which never happened after eligible traffic: XT5 scenario C, fixed on the host, not yet installed.)

**Pending state.** Per session a list of at most `max_pending_per_session` (4) frames, in capture order; at most `queue_depth` (8) frames in total (the former queue capacity); at most `max_tracked_sessions` (16) sessions. When a list overflows, the interior frame with the smallest gap to its neighbours is dropped, so the first and last frame are kept and the rest stay spread over the session's playback. When the global pool is full, a frame is admitted by removing one from the session holding the most pool relative to its service, key `(pending, dispatched)`; a session whose single pending frame has never been served is protected, and an arrival is turned away rather than displacing a session that is owed more. Frames older than `stale_ttl_s` (600 s) are expired, so there is no historical backlog.

**Dispatch.** One frame per `60 / frames_per_minute` seconds (unchanged global rate, 6/min). The next frame is taken from the session with the fewest dispatches (ties: the session seen first, deterministic), oldest pending frame first. A frame that already has a progress record (for example indexed meanwhile by a manual backfill) is dropped without spending the slot and is never reopened. Selection happens at dispatch time, so a session arriving later is served at the next slot instead of waiting behind a queue committed in advance.

**Persistence and restart.** The persisted cursor (`face_meta.live_cursor_utc_ms`, written in the same transaction as the frame) is the largest time such that everything at or before it is resolved: it is held just behind the oldest pending frame. After a restart the pending frames are rediscovered; frames already indexed are skipped by their progress record (never reopened, no duplicate observation); frames that were thinned or expired before the stop are not resurrected beyond the window of discovery. A model or database back-off keeps the pool (the former scheduler cleared its queue and re-read the source).

**Complexity.** Memory O(max_tracked_sessions x max_pending_per_session) (at most 64 x 8 entries by clamps) plus 16 phase rings of 512 doubles (64 KB). Per discovery: one SQL range scan over rows after the cursor that match the scope (index on `utc_ms`; bounded by the last 30 s after an empty cycle) plus O(batch x sessions). Per dispatch: O(sessions). Per arrival: O(sessions + cap).

**Legacy mode.** `legacy_newest_first_scan: true` runs the first version's algorithm (newest `queue_depth` frames, scope applied afterwards) unchanged, for comparison and rollback only.

**Counter semantics.** `frames_filtered` is now 0 in normal operation (excluded frames are not returned by the source) and counts only frames a source returned out of scope. `skipped_stale` equals `frames_expired`. `dropped_queue_full` counts arrivals turned away or frames displaced because the global pool was full. `queue_depth` is the pending total over all sessions.

## 3. Old versus new session coverage (same synthetic workloads, real indexer, `FaceScheduler.OldAndNewSchedulerOnTheSameWorkloadCoverageComparison`)

Frames indexed per eligible session; 120 frames/min, queue 8, per-session 4. Both schedulers indexed 0 frames of the excluded sessions.

| workload | session | old (newest-8, filter afterwards) | new (fair) |
|---|---|---|---|
| XT5 failure: ad A (20 frames), ad B (19), then a 30-frame non-synthetic session, all before the queue drains | `synth-v4-a1` | 0 | 4 |
| | `synth-v4-b1` | 0 | 4 |
| 5 eligible sessions (8 frames each), then the 40 newest frames excluded | `synth-s0` .. `synth-s4` | 0, 0, 0, 0, 0 | 1, 1, 2, 2, 2 |

In the second workload the whole burst arrives in one instant, so the 8-frame pool is all that can be served (8 frames over 5 sessions: 1-2 each). In the live-streaming tests the shares agree within one frame (five eligible sessions interleaved with five excluded: spread at most 1; three consecutive advertisements: at least 3 frames each). The old scheduler starved every eligible session in both workloads because the newest eight frames were excluded.

## 4. Per-session status (`GET /api/vm/faces/status`, `indexer.sessions`)

Bounded (`max_tracked_sessions`, 16): `session_id`, `frames_discovered`, `frames_indexed` (live and manual backfill), `frames_with_faces`, `frames_quality_rejected` (faces detected, all rejected by a gate), `frames_failed`, `frames_pending`, `frames_skipped_rate`, `frames_expired`, `faces_indexed`, `faces_rejected`, `first_seen_utc_ms`, `last_indexed_utc_ms` (null until the first success). For a session that is only scheduled live, `discovered = indexed + failed + pending + skipped_rate + expired` (tested as a conservation law); frames indexed by a manual backfill add to `frames_indexed` without a discovery. Counts are since the service started; a forgotten session's numbers are gone (`sessions_evicted`). The global counters `frames_filtered`, `dropped_queue_full`, `skipped_stale` are kept next to `frames_discovered`, `frames_skipped_rate`, `frames_expired`, `sessions_tracked`, `sessions_evicted`, `discovery_runs`, `discovery_floor_advances`, `scheduler`. Real output of the host API test after a backfill of one synthetic session (5 frames, `status_sample.json` in the test work directory):

```json
"sessions": [{"session_id": "sa", "frames_discovered": 0, "frames_indexed": 5, "frames_with_faces": 4, "frames_quality_rejected": 0, "frames_failed": 0,
              "frames_pending": 0, "frames_skipped_rate": 0, "frames_expired": 0, "faces_indexed": 5, "faces_rejected": 2,
              "first_seen_utc_ms": 1795525968842, "last_indexed_utc_ms": 1795525969196}],
"scheduler": "fair", "frames_filtered": 0, "dropped_queue_full": 0, "skipped_stale": 0, "sessions_tracked": 1, "slow_frames": 0, "slow_frame_ms": 300.0
```

No image content and no biometric vector is logged or reported anywhere in the new fields.

## 5. Per-phase instrumentation

`indexer.phases` reports, for each phase, `count` (lifetime), `window` (at most 512), `p50_ms`, `p95_ms`, `p99_ms`, `mean_ms` over the last 512 frames, and `max_ms` (lifetime):

| phase | what it measures |
|---|---|
| `discovery` | one discovery cycle: the scoped SQLite query, scope checks, suppression lookups, pool update (per cycle, not per frame) |
| `frame_lookup` | progress and frame-metadata SQLite reads before the picture is opened |
| `jpeg_read` | reading the JPEG file |
| `lock_wait` | waiting for the model lock (shared with dashboard analysis): mutex waiting |
| `jpeg_decode`, `detect`, `align`, `embed` | pipeline stages (`embed` summed over the faces of a frame) |
| `crop_encode` | cropping and JPEG-encoding the accepted faces |
| `crop_write` | writing the crop files (inside the transaction) |
| `db_statements` | SQLite statements of the transaction, excluding the commit and crop writes |
| `db_commit` | the SQLite `COMMIT` (journal sync) |
| `queue_wait` | time a frame spent in the pending pool (scheduling delay, seconds by design) |
| `inference` | detect + align + embed (model work) |
| `storage` | jpeg_read + crop_write + db_statements + db_commit (storage work) |
| `total` | end-to-end processing of the frame (excludes queue_wait) |

`slow_frames` counts frames at or above `slow_frame_ms` (300 ms) and `slow_frame_log` keeps the last 16, each with **its own** per-phase breakdown and dominant phase, because percentiles of separate phases cannot say which phase made a given slow frame slow. One sample per processed frame; samples are recorded under one short lock.

**Host measurements** (`FaceInstrumentation.HostBenchmark...`, 300 frames, two mock faces each, real PopStore JPEG files and `faces.db` on the **host disk**, not the XT5 SD card; ms):

| phase | p50 | p95 | p99 | max | mean |
|---|---|---|---|---|---|
| frame_lookup | 0.071 | 0.150 | 0.217 | 0.243 | 0.083 |
| jpeg_read | 0.043 | 0.062 | 0.120 | 0.161 | 0.047 |
| lock_wait | 0.000 | 0.000 | 0.000 | 0.000 | 0.000 |
| jpeg_decode | 0.721 | 0.900 | 1.431 | 1.551 | 0.755 |
| detect (mock) | 0.298 | 0.361 | 0.515 | 0.931 | 0.297 |
| align | 0.585 | 0.722 | 1.069 | 1.105 | 0.604 |
| embed (mock) | 0.057 | 0.065 | 0.105 | 0.128 | 0.058 |
| crop_encode | 1.553 | 1.911 | 2.774 | 2.989 | 1.601 |
| crop_write | 0.061 | 0.087 | 0.111 | 0.155 | 0.063 |
| db_statements | 0.185 | 0.269 | 0.358 | 0.556 | 0.197 |
| **db_commit** | **5.449** | 5.904 | 8.608 | 9.232 | 5.544 |
| inference | 0.939 | 1.143 | 1.607 | 1.689 | 0.959 |
| storage | 5.752 | 6.296 | 8.872 | 9.620 | 5.850 |
| total | 9.073 | 10.698 | 12.279 | 15.283 | 9.268 |

- **Typical latency:** 9.1 ms per frame on this host (mock models).
- **Storage versus inference:** storage 5.8 ms (63% of the mean) against inference 1.0 ms (10%), image work (decode + crop encode) 2.4 ms, lookups 0.1 ms. With mock models the model share is unrepresentative; the XT5 detector alone takes about 12 ms.
- **Slow-frame distribution:** a thin tail on this host (p99 1.35x p50, max 1.7x). With the threshold at 11 ms, 12 of 300 frames were slow and **all 12 logged were dominated by `db_commit`**.
- **Does SQLite commit explain the long tail?** On the host, yes: `db_commit` is the largest phase, and it dominates every slow frame. This is consistent with the hypothesis in the assessment (`synchronous=FULL`, `journal_mode=DELETE`), but a fast host disk says nothing about a VFAT SD card. **It is not proven that SD-card latency causes the 1-3 s stalls on the XT5.** That needs the same phase timings from the device (section 8); the slow-frame log was added to make exactly that measurable. Crop writes are small here (0.06 ms) and did not dominate any slow frame.
- **Injected-delay attribution** (tests): a 120 ms stall in the JPEG read lands in `jpeg_read` and its slow frames are attributed to it; a 90 ms stall in the detector lands in `detect`; model time plus storage time never exceed the total.
- **Overhead:** the clock reads and 14 samples of one frame cost 0.24 microseconds (`phase_recording_overhead_us`), about 3 ppm of a 9 ms frame (and of an 85 ms XT5 frame). Stable under concurrency: four threads running dashboard analysis against the model lock while frames are indexed produced consistent, ordered percentiles (`FaceInstrumentation.TimingIsStable...`).

## 6. Regression tests (host)

Library: **267 tests pass** (250 before; 17 new: 13 in `FaceScheduler`, 4 in `FaceInstrumentation`; two older tests updated to the new counter semantics). New coverage:

- five eligible sessions interleaved with five excluded ones: every eligible session served, spread at most 1, excluded pictures never opened, no progress row, only the 30 eligible frames discovered;
- a burst whose newest eight frames are all excluded: both eligible sessions still get at least 3 frames;
- consecutive advertisements arriving before the queue drains: every one gets at least 3 frames, per-session counters equal the `faces.db` rows and faces;
- sustained overload (10 sessions, 100 frames/s offered, limit 2 frames/s): pending total at most 8, per-session at most 3, tracked at most 6, processed at most rate x time + 2, eviction and thinning counted;
- expiry: pending frames older than the TTL expire, the rate-limited frame count is not exceeded, expired count equals `skipped_stale`;
- restart: the cursor stays behind the oldest pending frame, every frame indexed exactly once, no picture opened twice, one face per frame (no duplicate observation); a second restart with nothing pending reads nothing;
- missing JPEGs and checkpoints: a frame with a missing file becomes `image_unavailable` (counted as failed for its session, not as a processing failure), a frame whose retention removed the picture is not a candidate, checkpoint frames are indexed; live scan over a real PopStore indexes the checkpoint too;
- scoped SQL: scope applied before the limit (3 old eligible frames found behind 34 newer excluded ones), exact, case-sensitive prefix matching (`synthetic-`, `SYNTH-`, `other_` vs `otherX1`), several prefixes, empty list and empty entry admit nothing, `nullptr` means no restriction, the default implementation agrees;
- a source that ignores the scope cannot get an excluded frame indexed; a frame indexed meanwhile by a backfill is dropped without spending a rate slot or being reopened;
- a long run of excluded frames is scanned once (the cursor floor) and a late eligible frame inside the lag window is still found;
- per-phase recording: one sample per processed frame, ordered percentiles, injected stalls land in the right phase and slow frame, stable under concurrency, negligible overhead.

Also green on the final code: `vm_faces_e2e` (status fields checked), `vm_faces_lifecycle_stress`, Proof of Play (3 suites), display e2e, Object Search auto / display / manual (manual run with a corrected scratch config: 0 failures API, 2/2 UI), Go tests, browser suites faces 52/52, display panel 17/17, display search 54/54, display history 145/145 (one flaky timing assertion on one run, 145/145 on two reruns; unrelated code), Object Search auto, display-objects 29/29, Proof-of-Play demo 43/43. Sanitizers: ASan + UBSan and TSan (address randomisation disabled with `setarch -R`, which the TSan runtime needs on this kernel): 42 indexer tests each, 0 reports.

## 7. Candidate XT5 binary (no package prepared)

`vm_api_server` cross-built for aarch64 with the candidate sources: 30,994,984 bytes, SHA-256 `9ffebe6f5166de004c2bdb3ff3c26e0b8b19a1ef243e1b677a618bf9f5000333` (frozen: 30,087,824 bytes, `f0497c8f…`). No `fake-real`, `TestOnlyFake`, `RknnRetinaRunner` or `RknnSFaceRunner` in it. A package was **not** built: `./package` deletes older zips in the repository root, and no additional package deletion is permitted. A package would differ from the frozen `argus-ext-1795470933.zip` only in `RK3588/vm_api_server` and `manifest.json`.

## 8. Recommended XT5 validation procedure (needs approval; none of it is approved)

1. Prepare and hash a package from the candidate sources (outside the repository root, so no zip is deleted); keep `argus-ext-1795470933.zip` as the verified rollback; back up the active config and `faces.db`.
2. Install by hash (one reboot). Keep the v2 config unchanged: mock backend, `allow_real_biometrics` false, live scan on `synth-` only.
3. Re-run the scope and security suite (`faces_xt5_scope_security.py`, `faces_xt5_scope_ui_cdp.py`, `faces_xt5_live_cdp.py`); the status must show `scheduler fair`, `frames_filtered` 0.
4. Replay the failure case: ad A, ad B and one non-synthetic session back to back (the earlier sequence). Expect every `synth-` session to get frames (4 each at the default limits), `frames_filtered` 0, no progress row for the non-synthetic session, `frames_skipped_rate`/`frames_expired` visible per session.
5. Production-like flood: play non-synthetic sessions only for several minutes, then a `synth-` session; check `discovery` p95 stays small and `discovery_floor_advances` rises.
6. Per-phase device measurements over at least 100 frames with Proof-of-Play capture active and again with it idle: `db_commit`, `crop_write` and `jpeg_read` p50/p95/p99/max and the `slow_frame_log`. Only then state whether commit or SD writes explain the long tail; compare with the 75-90 ms typical and 0.4-3.3 s slow frames of the previous run.
7. Restart `vm_api_server` mid-session: no duplicate observations, cursor behind pending frames, completed frames not reopened.
8. Regression: Argus about 29 fps, Weston preview about 5 fps, Object Search, Proof of Play 3/3, bridge running, memory and CPU against the baseline (`docs/FACE_SEARCH_MOCK_BASELINE.md`).
9. Stop and report; roll back to the frozen package if anything is unhealthy. Not part of this step: the 44 old no-face rows, any real model, any purge.

## 9. Limits

- Fairness is per session at slot granularity (shares within one frame in the tests); weighting by session length or priority is not implemented.
- A restart forgets in-memory counters, per-session history and the pool; frames discovered but unprocessed before the stop are rediscovered only if they are after the persisted cursor, which is held behind the oldest pending frame (frames thinned earlier are not).
- The discovery floor assumes a frame is stored within `discovery_floor_lag_s` of its capture time; a frame written later than that, with an older capture time, would be missed.
- Phase percentiles cover the last 512 frames; the maximum is lifetime. Phase timings are wall-clock and include scheduling by the OS.
- All numbers here are host numbers with mock models; none is an XT5 or real-model figure.
