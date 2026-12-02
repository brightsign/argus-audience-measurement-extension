# XT5 validation of the discovery floor-jump candidate (25 Nov 2026)

Evidence: `hw_validation_20261123_face/floor_val/` (samplers, session logs, DB copies, snapshots, `MANIFEST.sha256`). Mock backend, `synth-` scope, no real faces, no commit/push.

## 1. Installed package
`argus-ext-1795607988.zip`, SHA-256 `4f24dc815e78588f7a6215b8ef623af84d13dac91cdf805c076886576a8793cc` (verified on host and on the card), reviewed installer (no `rm`/delete), copied as `install-on-player-floor.sh`.
Inside the squashfs, 224 files; only `RK3588/vm_api_server` and `manifest.json` (timestamp) differ from `1795532460`. Bridge present and identical, `ENABLE_FACE_MODELS=OFF`, no test-only backend strings.
Note: `RK3588/model/RetinaFace.rknn` is in both packages (pre-existing detector file, unchanged; gated by `allow_real_biometrics=false`, mock backend active, never loaded).
First install attempt stopped at `umount: Device or resource busy` before any removal (same as 24 Nov); the retry succeeded. One reboot. Rollback/backups (new names): `rollback/argus-ext-1795532460.zip.rollback-copy`, `configs/argus-config.json.pre-floor`, `rollback/{faces,pop,objects}.db.pre-floor`; frozen `1795470933` (+copy) re-verified before install. Config unchanged (`2a03d0f0…`) before and after.

## 2. Discovery floor and bounded query (scenario C)
Six eligible ads, then **17.7 min excluded-only** (32 `ad-b` sessions), then six eligible ads.
| | result |
|---|---|
| floor advances in excluded phase | 726 (0 before; ~0.7/s) |
| eligible rows read in excluded phase | **0** after minute 1 (`discovery_rows` flat at 7,284) |
| `frames_filtered`, progress rows, observations, crops of excluded sessions | 0 / 0 / 0 / 0 (all 633 then 856 observations belong to `synth-`; production progress rows still 29 and 15) |
| persisted cursor | 19 changes, median step 60.6 s of capture time, one per ~60 s (as designed) |
| cursor lag (newest stored frame − persisted cursor) | max 89.8 s from minute 2; first half 87.4 s, second half 88.5 s: **bounded, not growing** (bound ≈ 45 s + 60 s). The 161 s peak in minute 0 is the previous session's pending queue (cursor is held behind the oldest pending frame). |
| discovery latency | rolling p50 1.7-2.3 ms; window-mean slope −0.46 ms/min over minutes 2-17.7 (no growth); p95 3.5-34 ms, max 2.99 s (SD stalls) while the excluded history grew to 5,242 rows |
Handled eligible rows did not pin the cursor.

## 3. Coverage (eligible sessions; sampling skips are not misses)
| | C (12 sessions) | D1+D2+B+F (process 3) |
|---|---|---|
| stored unique pictures | 228 | 803 |
| identities counted (discovered + shared) / possible | 233+29 = 262 / 264 | 840+82 = 922 / 923 |
| frames indexed | 36 + 4 pending finished after restart | 136 |
| skipped intentionally (rate limit / bounded pool, incl. 61 pool-full) | rest of discovered | 704 |
| stored eligible pictures found without coverage | 0 found | 0 found |
| identities not accounted for | 2 | 1 |
**How to read the accounting (clarified 25 Nov, after the baseline decision).** The scheduler counts identities `(kind, frame_id)`. A checkpoint row and the history row linked to it show the same stored picture and are two identities; the scheduler counts that picture once, as "shared" (or discovered through whichever row it saw first). "Stored unique pictures" and "identities" are therefore different units and must not be subtracted from each other. Frames indexed, sampling skips (rate limit, bounded pool, 61 pool-full drops) and discovered pictures are reported separately above; a rate-limited or pool-dropped frame is a skip, not a discovery miss.
Identity totals fell short by 2 in C (262 of 264) and 1 in D/B/F (922 of 923), 3 of 1,187. The only mechanism the code allows for an uncounted identity is a checkpoint row that was linked to its history row inside a stalled discovery cycle (link gaps 0.72-1.64 s, two C pairs overlap stalled intervals): its picture is covered through the history row. `account.py`'s strict 700 ms rule classified the C shortfall "unexplained" (smallest link gap 720 ms).
**Residual uncertainty:** per-identity discovery is not logged, so this is a bounded inference, not a per-identity proof. The correct statement is "no stored eligible picture was found without coverage, no duplicates, and 3 identities are unaccounted for and consistent with the link race", **not** "exactly zero misses". A per-identity proof needs a bounded per-outcome identity counter in the scheduler (`docs/FACE_SEARCH_OPEN_ITEMS.md` P3b). History rows stay listed far longer than the longest observed gap between discovery cycles (8.6 s with 2 s sampling).
Storage lag of eligible frames (1 s poller): 812 frames, p50 1.8 s, p99 5.1 s, **max 6.5 s**; none above 15 s (documented limit 15 s always, 45 s idle). Excluded sessions reached 14.5 s during SD stalls (irrelevant to discovery). Live rate: max 6 frames/minute; queue ≤ 8, pending/session ≤ 4, sessions ≤ 16.
Duplicates over the whole run: 0 duplicate progress rows, 0 capture instants under two identities, 0 duplicate region rows.

## 4. Restart recovery (2 service-only restarts, 0 extra reboots)
* (b) during drain, 6 pending: new process rediscovered 94 identities, recognised 14 as already done, 4 pending frames finished (progress rows = indexed + pending for those sessions), no duplicates.
* (a) after 3.75 min excluded-only: persisted cursor reused unchanged; first 77 cycles read **0 rows**, p50 1.9 ms, max 2.56 ms, one floor jump on the first cycle.

## 5. Latency and storage stalls (process 3, 136 frames, 2,768 discovery cycles)
discovery p50 1.16 / p95 3.4 / p99 111 / max 2,963 ms (24 Nov: p50 1.44). Per frame: total p50 105 / p95 1,936 / p99 3,238 / max 4,741 ms; `db_commit` p50 56 / p95 1,844 / p99 3,169 / max 4,287 ms; detect 10 ms, crop_encode 12 ms, db_statements p50 0.8 ms. 21 of 182 frames ≥ 300 ms: 19 dominated by `db_commit`, 2 by `frame_lookup`; typical frames (<300 ms) p50 100 ms. Same SD-stall tail as 24 Nov; cause on the SD card still inferred, not proven. Per-cycle discovery means over the first 512 cycles of each start: p50 1.87 / p95 28.9 / p99 72.6 ms.
System: Argus 29 fps throughout (min 28); Weston preview 4.6-4.8 fps while active; CPU busy 19-23%; SD writes 0.17-0.22 MB/s; 0 display RPC errors; bridge 0 restarts; Proof of Play **101/101 corroborated, 3/3 screenshots each**. Object Search (1 q/s during D2): 209 queries, 193 OK, 16 HTTP 429 (throttle), p50 299 / p95 461 / p99 2,832 ms, max 5,976 ms (the first query of the process, cold). Last build: p50 205, p95 411, max 2,575, 27×429. Idle now: p50 202, p95 369, max 487, no 429. **Flagged difference, not attributed** (Object Search code unchanged; under-load p50 rose in the last third of D2 when the excluded control session overlapped); repeat D2 A/B if it matters.

## 6. Memory (measurements only, no verdict)
| process | start | age | RSS / HWM | anon |
|---|---|---|---|---|
| 1 (first after the install reboot) | 65 MB | 1,481 s | 167.8 / 167.8 MB | 126.6 MB (eight ~15 MB per-thread arenas; `/dev/dri` 28.6 MB) |
| 2 (service restart) | 58 MB | 348 s | 73.4 / 80.0 MB | 31.5 MB (arenas 3-5 MB) |
| 3 (service restart) | 58 MB | ~45 min, 136+ frames | 70 / 82.8 MB | not sampled |
Process 1 jumped +64 MB within a minute of its first eligible frames and +17 MB more during excluded-only traffic with no face work; processes 2 and 3 did the same or more work and stayed at 58-83 MB. The 24 Nov run showed the same pattern (first post-reboot process 141.6 MB, later ones 57-74 MB). So: reproduced twice, tied to the boot-launched process rather than to face volume; cause not identified (launch environment, thread arenas, first-use allocations are candidates). Not called a leak: no sustained growth at constant workload was seen. Snapshots only on already approved restarts (`memsnap` in `E_b_restart.log`, `E_a_restart.log`, pre-install in `install_floor.log`).

## 7. Security and regression
`faces_xt5_scope_security.py` **56/56**; `faces_xt5_scope_ui_cdp.py` **22/22** (synthetic backfill of `synth-floorf-10`); `faces_xt5_live_cdp.py` with current sessions **25/26 + 2 SKIP**: the SKIPs are the non-synthetic checks (session no longer in the picker's recent list); the FAIL ("Person 2 matched in ad-B frames") is the harness's name heuristic (expects a token starting with "b"); all five top hits are ad-B sessions at similarity 1.0 (verified through the API). The suite was left unchanged; fix proposed: use `expected_media_id`. To prepare the live UI test I ran the same scoped synthetic backfill on `synth-floorf-23` and `-24`. All three DBs `integrity_check` ok; no purge, no VACUUM, no durability change.

## 8. Final state
Config `2a03d0f0…` unchanged; mock, `allow_real_biometrics=false`, `live_scan=true`, `["synth-"]`, overlap 15 s, 6/min, caps unchanged; indexer idle, 0 errors; Argus 29 fps; bridge running (0 restarts); thermal ~40 °C. `1795527712`, `1795532460`, `1795607988` zips on the card; nothing deleted.

## 9. Recommendation
Scenario C passes (bounded cursor lag and query cost, no excluded work), with no uncovered picture found, 3 of 1,187 identities unaccounted for (section 3) and no duplicates. Recommend promoting `1795607988` to the frozen mock baseline, with three open items: the live-UI harness heuristic, the Object Search under-load difference, and the boot-process memory growth (needs a controlled comparison, e.g. process environment and thread arenas, before real models are considered).
