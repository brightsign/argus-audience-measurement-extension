# XT5 validation: late-frame discovery fix (scenarios D, B, C, E) - executed 24 Nov 2026

Approved scope: install `argus-ext-1795532460.zip` once, keep the mock backend, `allow_real_biometrics` false, live scan on `synth-` only, no configuration change, no SQLite durability change, no further package, no real face, no purge, no commit. Evidence (outside Git): `hw_validation_20261123_face/late_val/` (samplers, session logs, database snapshots, analysis output). Plan that was executed: `docs/FACE_XT5_LATE_FRAME_VALIDATION_PLAN.md`.

**Result in one paragraph.** The fix does what it was built for: on the player, **no eligible picture was missed in any scenario**, including six history rows that the SD card stored 13.6-16.1 s after capture (an I/O stall), and there were no duplicate observations, no excluded-session activity and no regression. Two things need a decision before this scheduler is frozen: (1) **scenario C exposed a defect in the bounded-cost claim**: after eligible traffic, a long excluded-only period never advances the discovery cursor, so the scan range (and its SQL cost) grows with the excluded traffic; (2) the processing tail is dominated by **SD-card I/O stalls** of up to 4.6 s in `db_commit` (and a 9 s API stall), which are not caused by this change but are now measured. Details, evidence and a proposed fix are below. Nothing was fixed on the player; the player is on the candidate in the approved configuration.

## 1. Installed package and rollback

| | |
|---|---|
| Installed | `argus-ext-1795532460.zip`, 74,672,347 bytes, SHA-256 `67494349802a54f1b0a9d9c285ff8b76767e36193e7807c1b6f68956b089bd6a` (verified on the host before upload and on the card before installing) |
| Installer | reviewed `install-on-player-late.sh` (SHA-256 `7724cc9d...`), no `rm` in any non-comment line (gate on the card). My first gate counted the explanatory comment and stopped on its own before anything changed; I corrected the gate and re-ran |
| Install | one run, no `umount busy`, **one reboot** (issued by the installer). Back after about 48 s |
| Read back from the running extension | `vm_api_server` `97ec29c6...`, `argus_display_bridge` `601bbb8d...`, `manifest.json` `36f1732c...`: byte-identical to the package; config `2a03d0f0...` unchanged |
| Rollback | verified on the card before installing: `rollback/argus-ext-1795470933.zip` and `.rollback-copy` (`f753b90c...`), a new byte-verified copy `rollback/argus-ext-1795527712.zip.rollback-copy` (`8837e833...`) of the previously installed package, `argus-config.json.pre-late`, `faces.db.pre-late`, `pop.db.pre-late`, `objects.db.pre-late` (all `cmp`-identical to the live files). After the run: the rollback directory holds 31 files, nothing was deleted |
| Config | mock backend, `allow_real_biometrics` false, `live_scan` true, `index_session_prefixes ["synth-"]`, `discovery_overlap_s` 15 (default, visible in the status config), fair scheduler (legacy off), 6 frames/min, queue 8, 4 pending per session. No key was added or changed |

## 2. Test D - late and out-of-order storage

Six consecutive ads (D1) and the same under Object Search load (D2, one query per second), each followed by an excluded control. 69 Proof-of-Play sessions were run in the whole validation; **all 69 were corroborated with 3 of 3 screenshots**.

Accounting, from read-only copies of `pop.db` and `faces.db` (`account.py`). The scheduler works with identities (history row or checkpoint row); a history row linked to a checkpoint carries the checkpoint's picture. A picture is covered when one of its identities was discovered. Counted = discovered + shared; it must lie between the number of pictures and the number of identities, and the shortfall from the maximum must be explained.

| | D1 plain | D2 + Object Search | B mixed | C | E | F (24 ads) |
|---|---|---|---|---|---|---|
| pictures (own-picture history rows + checkpoints) | 110 | 117 | 114 | 19 | 20 + 19 | 460 |
| identities (pictures + linked history rows) | 127 | 134 | 130 | 22 | 23 + 22 | 531 |
| discovered | 114 | 122 | 116 | 19 | 21 + 19 | 476 |
| shared checkpoint/history captures | 13 | 10 | 11 | 3 | 2 + 2 | 53 |
| frames indexed (live rate) | 21 | 21 | 34 | 5 | see section 5 | 61 |
| intentionally skipped by sampling (rate and per-session cap) | 93 | 101 | 80 | 13 | see section 5 | 415 |
| expired | 0 | 0 | 0 | 0 | 0 | 0 |
| shortfall of counted from the identity maximum | **0** | 2 | 3 | 0 | 0 / 1 | 2 |
| of which explained | n/a | 2 | 3 | n/a | 1 | 2 |
| **pictures missed by discovery** | **0** | **0** | **0** | **0** | **0** | **0** |

How to read the shortfall. The listing hides a checkpoint row once a history row links to it. When the link is created before a 500 ms discovery cycle lists the checkpoint, the picture is seen only through the linked history row (counted once, not twice). For every shortfall I found exactly that many linked rows created less than 700 ms after their checkpoint (D2: 138 ms and 607 ms; B: 85, 88 and 127 ms; F: 2 of 7 sub-700 ms pairs). D1 reached the maximum exactly, so its zero is a proof; for the others it is an inference that fits to the row. A missed picture would need a different explanation and none was found. Excluded sessions never contribute to any count.

**Late storage that the previous scheduler loses.** From the stored rows (database `created_at` against capture time, 989 eligible rows): lag p50 1.54 s, p95 3.6 s, p99 8.4 s, maximum 16.1 s; 18 rows later than 5 s and 2 rows later than 15 s. Replaying the old capture-time rule on this exact insertion order (a row is skipped when a later-captured row was already visible for one 500 ms cycle) gives **141 of 989 rows skipped and 20 of 859 pictures lost (2.3%)**; the new scheduler lost none. This is a replay estimate, not a run of the old binary.

**The stall that produced the two rows beyond 15 s (D1, `synth-late-5`).** About 20 s into the session the SD card stalled: one frame spent 5.9 s in `db_commit` and 2.9 s in `frame_lookup` (slow-frame log), the HTTP API did not answer for 9 s, and the display history writer stored six rows 13.6-16.1 s after capture (and never stored six others, which is why that session has 14 history rows instead of 19). All six were discovered. The reason is the design: the window moves with the newest *discovered* eligible capture, not with the wall clock, so a stall freezes the window too. The documented limit (a row stored more than 15 s behind the newest discovered capture is missed) was not reached. Proof-of-Play was unaffected (3 of 3).

Other D checks: no cross-kind duplicates (no capture instant indexed under two identities), 0 duplicate region rows, excluded controls 0 progress rows and 0 observations; Object Search under load: 212 queries, 185 answered (p50 205 ms, p95 411 ms, max 2,575 ms), 27 answered `HTTP 429` by the server's own throttle (no error, no timeout, no 5xx).

## 3. Test B - mixed eligible and excluded traffic

Six eligible sessions interleaved with six excluded `prod-lateb-*` sessions (30 s each), 332 s of playback. Eligible sessions each received frames: indexed 6, 6, 6, 6, 5, 5 (discovered 18-21 each). Excluded: 0 progress rows, 0 observations, 0 crops, `frames_filtered` 0, `frames_out_of_scope` 0, and `discovery_rows_max` stayed 19 (the excluded rows are never returned). Global processing 34 frames in about 6 minutes (5.9/min); pool and per-session bounds held (section 7). No session bypassed the allowlist (the 56-check scope suite agrees).

## 4. Test C - excluded-only traffic, and a defect it exposed

16 excluded sessions (30 s each, 561 s), then one eligible `synth-latec-1`.

| | |
|---|---|
| Excluded frames | 0 progress rows, 0 observations, 0 crops, no pool slot (processed frames did not change during the 9 minutes: 78 before the eligible session) |
| Eligible session afterwards | discovered 19 (+3 shared), **indexed 5**, 0 missed |
| Backlog | none: queue 0, pending 0, `recent_tracked` 19-20 |
| **Cursor** | **did not advance**: `discovery_floor_advances` 0, cursor lag 66 s at the start, 546 s at the end |
| Rows returned per cycle | constant, 15.8 on average (max 19): the tail of the last eligible session, each already handled, so no SQLite lookup per row |
| Discovery cycle (ring mean over the last 512 cycles) | 11 / 16 / 17 / 18 / 9 / 6 ms during the period; contaminated by the I/O stalls (lifetime max 4.5 s); the stall-free typical cost is not separable from this ring (see section 6 for the unaffected intervals) |

**The defect.** The floor jump (cursor to *newest frame of any session - 30 s*) fires only when a cycle returns no eligible row. The window behind the pinned cursor always contains the last 15 s of the previous eligible session, so rows are returned every cycle, the jump never fires, and the cursor stays where the last eligible frame was. The returned rows are bounded, but the SQL range scan behind them walks the index from the pinned cursor to the end and reads every excluded row in between to test its session: **rows examined grow linearly with excluded traffic** (about one per second). My host test passed because it had no eligible rows in the window when the excluded-only period began, and my document said "excluded-only traffic returns zero rows"; that statement is true only when the window holds no eligible row. This contradicts the requirement that discovery overhead stay bounded, even though it is bounded in returned rows and in practice small. Estimate from a host replica on the 30 MB player `pop.db` copy: 531 history rows in range cost 0.55 ms per query pair (about 1 microsecond per row examined, same index plan `ix_pop_hist_time`). Linear extrapolation: about 90 ms per query pair after 24 hours of excluded-only traffic on the host, and the XT5 is slower; at two cycles per second this is a noticeable share of a core. It is bounded by the display-history retention, not by design.

**Update 25 Nov 2026: the proposed fix is implemented and host-tested, not installed (`docs/FACE_SEARCH_FLOOR_JUMP.md`).** Original proposal: Make the floor jump depend on "no *new* eligible row" instead of "no row": count rows that are not already in the recent set, progress, or skipped. With that rule C would have advanced the cursor every cycle and kept the examined range at floor lag plus overlap (45 s of traffic). A host regression test for exactly this case (eligible traffic, then excluded-only) must be added, and scenario C re-run on the player.

## 5. Test E - restart recovery

Procedure: the verified root-shell sequence (kill `vm_api_server` by PID, restart with `start-stop-daemon` and the same arguments, `exit`); no reboot. It stops the presentation for the duration (about 40 s each) and the player software restarted by itself both times; Argus 29 fps, bridge healthy (new pid, 0 restarts, 0 RPC errors) afterwards. Before each kill I took `smaps` and re-read the installed binaries (hashes in section 1).

| | (a) between sessions | (b) during the drain |
|---|---|---|
| Before the restart | `synth-latee-1` finished and drained: 6 progress rows | `synth-latee-2` just ended: 2 indexed, **4 pending**, queue 4 |
| After the restart | `frames_already_done` 4 (the completed frames of the rescanned window), 12 discovered, 4 indexed (frames that had been sampled out, now fresh candidates), 8 skipped | `frames_already_done` 2 (the two completed frames in the window), 15 rediscovered (11 skipped, **4 indexed: the 4 that were pending**), pending 0 |
| Old progress rows | **6 of 6 byte-identical** (attempts 1, same `processed_at`); no row has attempts > 1 | 10 of 10 of `latee-1` unchanged by the second restart; `latee-2` 8 rows |
| Duplicates | 0 duplicate region rows; 0 capture instants under two identities | same |
| Lost | none (pictures 19/19 discovered before the kill, the rest completed after) | |
| Integrity | `faces.db` and `pop.db` `integrity_check` ok | |

Note for the reader: a restart re-offers sampled-out frames inside the 15 s window, so a few extra frames (4 here, within the 6/min budget) are indexed; completed frames are never repeated.

**Not exercised on the device:** purged-session suppression (no purge token, no suppressed session existed; covered by the host tests `FaceDiscovery.PurgedSessionStaysSuppressed...` and the existing purge tests) and a writer interrupted mid-session (the root-shell descent stops the presentation, so restarting during playback was not done, as you instructed).

## 6. Latency (mock models), per frame

Recovered exactly from the sampler (2 s steps, per-frame values from consecutive means): **159 frames** (consecutive back-to-back sessions 120, single session 6, PoP idle 33) in three process segments. Milliseconds.

| phase | p50 | p95 | p99 | max | consecutive p50 / p95 / max | idle p50 / p95 |
|---|---|---|---|---|---|---|
| frame lookup (SQLite read) | 0.6 | 78.6 | 1,589 | 2,539 | 0.6 / 101 / 2,539 | 0.6 / 0.9 |
| JPEG read | 0.5 | 45.5 | 310 | 1,273 | 0.6 / 69 / 1,273 | 0.6 / 0.9 |
| JPEG decode | 3.9 | 5.0 | 5.5 | 6.2 | 3.9 / 5.1 / 5.5 | 4.0 / 4.7 |
| mock inference (detect + align + embed) | 44.2 | 49.9 | 53.2 | 53.5 | 44.4 / 50.2 / 53.5 | 44.2 / 49.8 |
| crop encode | 12.1 | 12.4 | 15.2 | 15.5 | 12.1 / 12.4 / 15.5 | 12.1 / 12.4 |
| crop write | 0.5 | 0.7 | 1.0 | 2.2 | 0.5 / 0.7 / 2.2 | 0.6 / 0.7 |
| SQLite statements | 0.7 | 1.1 | 686 | 1,030 | 0.7 / 1.5 / 1,030 | 0.7 / 0.9 |
| **SQLite commit** | **58.5** | **1,355** | **2,796** | **4,626** | 62 / 1,343 / 4,626 | 52 / 2,017 |
| queue wait (pool to dispatch) | 13,388 | 133,976 | 168,562 | 332,263 | 10,592 / 90,529 / 137,229 | 70,003 / 168,562 |
| **total frame processing** | **116.5** | **1,652** | **2,876** | **4,649** | 121 / 1,652 / 4,649 | 107 / 2,048 |

- **Typical frames (139 below 300 ms):** total p50 113 ms, p95 170 ms; commit p50 55 ms. The compute phases are flat and identical in every condition.
- **Tail:** 20 of 159 frames took 300 ms or more; 15 took more than a second and those 15 account for **62% of all processing time**. The dominant phase was `db_commit` in 12 cases, `frame_lookup` in 4, `jpeg_read` in 2 and `db_statements` in 2: **every slow frame is an SD-card I/O stall** (reads and writes alike, not a CPU or lock effect: `lock_wait` is 0, CPU busy is about 20%). The stalls happen during consecutive back-to-back playback and also when PoP is idle (3 of 33 idle frames), so they are not only contention with the history writer. The one 9.2 s frame coincides with the 9 s API stall and 2 MB of SD writes. No durability setting was touched.
- **Counts versus the target.** Back-to-back sessions: 120 samples (target 100 met). Idle: 33 and single session: 6 (not met): at 6 frames/min and 4 pending per session a drain yields at most 8 idle frames per session; reaching 100 would have needed about 17 isolated sessions each followed by a long gap. The 6/min limit is the reason. The recovered numbers are complete for the frames that ran live; manual backfill frames were excluded.
- **Discovery** (per 2 s interval while the 512-sample ring is not full, i.e. the first four minutes after each process start): 275 intervals, 1,063 cycles, **p50 1.44 ms, p95 9.2 ms, p99 65 ms, max 372 ms** per cycle (the old no-overlap query: mean 3.1 ms). Windowed ring means of 3-16 ms in the long runs include the stalls above (a single 4.5 s cycle adds 9 ms to a 512-cycle mean).
- **Rate:** dispatches are spaced 10 s by construction; observed 5.6/min (D1), 5.9/min (B), 5.9/min (F, 61 frames in 10.3 min). Closely spaced completions (7.2 s) occurred only after a stalled frame. Bounds: queue maximum 8 (cap 8), per-session pending maximum 4 (cap 4), sessions tracked 16 (cap 16), recent set maximum 23, 39 frames dropped at the queue (counted as sampled out), `db_errors` 0, `detector_errors` 0, `embedder_errors` 0, 0 frames failed, 0 expired.

## 7. Memory and SD card

`vm_api_server` (RSS, high-water mark), sampled every 2 s:

| phase | RSS | note |
|---|---|---|
| boot, process 1 | 63 MB | |
| D1 first minute | 100 MB | +36 MB |
| D1 / D2 (Object Search load) | 105 / 112 MB | +7 MB with Object Search |
| B | 114 MB | |
| **C (excluded-only)** | 114 to 138 MB | **+24 MB with no face frame processed** |
| process 1 at the E(a) kill | **VmRSS and VmHWM 141.6 MB** | |
| process 2 (restarted), E(b) kill | VmRSS 65.1 MB, VmHWM 72.4 MB | |
| process 3 during F (24 ads, 61 frames, 10 minutes) | 58-67 MB, HWM 73.8 MB | flat |

`smaps` (process 1 at 141.6 MB): anonymous 100.1 MB (`[heap]` only 1 MB; the rest is memory-mapped arena memory), **`/dev/dri/card0` 28.6 MB shared** (the display/NPU buffers; fixed, also present in the fresh process), file-backed 12.9 MB (binary 5.1, `librknnrt` 4.3, libstdc++, libc, sqlite). Fresh process 2: anonymous 23.4 MB, the same 28.6 MB shared.

What this explains, and what it does not. The earlier 125 MB peak was a long-lived process at the same level (this run reached 141.6 MB in about 30 minutes); the earlier 74-92 MB runs were shorter. The growth is **not tied to face frames**: F processed 61 frames in a fresh process with no growth, and C added 24 MB with zero face frames processed. The scheduler's own state is bounded (section 6) and cannot account for it. The 100 MB of anonymous memory in the long-lived process against 23 MB in a fresh one is consistent with allocator retention after transient peaks and page caches of the other stores (PoP, Object Search, camera ingest, dashboard requests), but **which component takes the steps was not measured** (no snapshot between steps; a root shell stops the presentation, so I took `smaps` only at the two approved restarts). Proposed follow-up if the number matters: a read-only `smaps_rollup` and `malloc_info` in `/api/pop/system`, sampled every few seconds. CPU: system busy 17-22%; `vm_api_server` uses about 45-50% of one core continuously (not profiled; I assume the camera ingest path), unchanged between idle and load.

SD-card writes (whole card, all processes): D1 35 MB in 201 s, D2 39 MB, B 78 MB in 373 s, C 123 MB in 598 s, F 108 MB in 619 s: about 0.17-0.21 MB/s during playback, the same for eligible and excluded-only traffic (the display-history capture dominates; discovery only reads).

## 8. Regression and security

| check | result |
|---|---|
| `faces_xt5_scope_security.py` (API, 56 checks) | **56/56**: every probe refused, positive controls pass, no real biometric operation possible, `frames_processed` 65 before and after |
| `faces_xt5_scope_ui_cdp.py` (22 checks) | **22/22** (synthetic session `synth-latef-24`, non-synthetic `prod-latec-1` and `filter-test-1`, production session) |
| `faces_xt5_live_cdp.py` (28 checks) | **fails 3 of 28 as written**: the script is hard-wired to the sessions `synth-a2-1`, `synth-b2-1` and `filter-test-1`, which are no longer in the picker's newest-frames window after about 70 later sessions. With a copy pointed at current sessions: **25/28**; the 3 failures are "Person 3 matched to its own marker first" (the top hits are now many ad-A sessions with equal scores of 1.0, the expectation names specific sessions) and the two picker checks for an old non-synthetic session (the session scrolled out). I judge these test-harness assumptions, not product defects, but I did not prove it by a separate run; the scope UI suite above already covers the out-of-scope message with recent sessions. The repo script is unchanged; the copy is in the evidence folder |
| Argus capture | median 29 fps. 12% of samples were 18-19 fps in two plateaus (about 30 s at 1,100 s into the run, and from 2,600 s to the end including the idle period after the load stopped); this matches the camera's low-light adaptive mode noted earlier and persisted at idle, so it is not load-related; I did not measure scene light |
| Weston preview | 4.6-5.0 fps while a session is active (sampling a transition shows 0 for a moment) |
| Proof of Play | 69 of 69 sessions corroborated, 3 of 3 checkpoints each |
| Display bridge | pid stable (restarts 0), 0 RPC errors over the whole run except the two planned service restarts, which started a new bridge pid |
| Object Search | answers correct; p50 205 ms, p95 411 ms under load; see section 2 |
| Biometrics | mock backend, `allow_real_biometrics` false, `ENABLE_FACE_MODELS` OFF; no real model loaded |
| Production data | `faces.db`: `filter-test-1` 29 and the production session 15 progress rows unchanged, 0 observations outside `synth-`; `integrity_check` ok on `faces.db`, `pop.db` and `objects.db`; no production display history indexed; no database setting changed |

## 9. Final state

`argus-ext-1795532460.zip` installed and running; one `vm_api_server` (pid changes with each restart; RSS 68 MB, HWM 81 MB at the end); configuration identical to the frozen v2 (`2a03d0f0...`); samplers stopped; nothing left running on the host or the player from the test. Rollback available as listed in section 1. The 69 synthetic sessions and about 560 synthetic face observations remain in the stores (retention applies). No commit, no push.

## 10. Recommendation on promoting this scheduler to the frozen baseline

**Not yet.** The late-frame fix is validated on hardware (0 pictures missed in 859 stored; the 2.3% the old rule would have lost are found; deduplication and restart behave; scope and Proof-of-Play unchanged). Before freezing:
1. **Fix the floor-jump rule** (section 4) with a host regression test and re-run scenario C on the player (about 15 minutes). The change is confined to `discover_live`; everything else carries over, but it is a new binary, so it needs your approval to install.
2. Decide how to treat the **SD-card stall tail** (up to 4.6 s commit, 9 s API stall): it is hardware-level and predates this change, but it now matters for the 15 s window assumption. The design held at 16.1 s; I recommend adding the durable insertion-order watermark only if stalls beyond the window are ever seen with a frozen cursor.
3. Optional: a read-only memory breakdown endpoint to settle the RSS question.
