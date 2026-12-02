# Assessment: live-scan sampling fairness and indexing latency (host-only, read-only)

> Follow-up (2026-11-24): the recommendations of this assessment were implemented on the host only; see `docs/FACE_SEARCH_FAIR_SCHEDULER.md`. Nothing is installed on the XT5.

Method: code reading (`libs/visual-memory/src/face_indexer.cpp`), the sampler logs of the two XT5 mock runs (`hw_validation_20261123_face/live_scan/samples_run1.jsonl`, `scope_val/samples_v4.jsonl`) and a pure-Python model (`scripts/face/assess_live_scan.py`, output in `baseline_frozen_20261124/assessment/`). No player access, no code change, nothing installed. Conclusions marked *model* or *inferred* are not directly measured.

## 1. Why one synthetic session was skipped completely

**Mechanism (code).** `refill_live()` runs only when the queue is empty. It asks the frame source for the **newest `queue_depth` (8) frames** after the cursor, counts every older frame as `skipped_stale`, and moves the cursor to the newest frame taken. The scope filter (`in_scope`) is applied **after** that cut, and a filtered frame still uses one of the 8 slots. Pacing is one frame per `60000 / frames_per_minute` = 10 s, so a queue of 8 takes about 80 s to drain.

**What happened on the XT5** (counters from the sampler): `synth-v4-a1` filled the queue (10 frames processed). `synth-v4-b1` and the 30 s non-synthetic `filter-test-2` followed while the queue was still draining. When the queue emptied, the 8 newest frames were all `filter-test-2` frames, so they were dropped by the filter, and the 19 frames of `synth-v4-b1` were older than the cut and counted stale. Observed: `skipped_stale` 0 to 51, `frames_filtered` 0 to 8, `synth-v4-b1` 0 observations. The model reproduces the mechanism (a1 10 frames, b1 0, the other session filling the slots) but not the exact stale/filtered split (35/24 modelled, 51/8 observed), because session start times were approximated.

**Two distinct flaws, not one.**
1. *Newest-N favours whichever session ended last.* Any burst larger than the queue sacrifices the earlier sessions entirely.
2. *Out-of-scope frames crowd out in-scope frames.* With the restriction `synth-` and real production traffic (many non-synthetic sessions), the newest 8 frames will usually be out of scope, so live scan could starve completely. This matters more than the rate limit itself and is independent of the 6 frames/minute value.

The rate itself is not the limit: 6 frames/minute is 0.1 frame/s, about 0.8% of one core at the observed ~85 ms per frame.

## Recommended strategy (design, not implemented)

Keep the **global** limits exactly as they are (global `frames_per_minute`, global queue cap, `max_faces_per_frame`, one worker, model back-off). Change only *which* frame is next:

1. **Filter first.** Apply the scope before any sampling or stale cut (a `list_after` variant that takes the allowed prefixes, or paging until enough in-scope frames are found). Out-of-scope frames are skipped by cursor advance, cost no slot, and are still counted (`frames_filtered`).
2. **Per-session pending lists with a hard cap** (default 6 frames, `max_pending_per_session`), thinned **evenly in time** rather than newest-first (always keep the first and last frame, drop the interior frame with the smallest neighbour gap). A session then keeps a spread of its play, not just its tail.
3. **Fair pick across sessions**: at each tick take the next frame of the in-scope session with the fewest processed frames (ties: oldest first), i.e. deficit round-robin. A session with zero processed frames always goes first (starvation guard).
4. **Bounded state**: at most `max_tracked_sessions` (default 16, oldest idle session evicted), pending frames expire after a stale TTL (default 10 min), JPEG-retention check before queuing. All memory and work stay O(sessions x cap).
5. **Visibility**: per-session counters (offered, queued, processed, thinned, expired) in `/faces/status` for the last N sessions, so a skipped session is visible instead of silent.
6. **Optional resource budget** instead of a pure count: `max_busy_fraction` (e.g. 5% of one core of indexing time) lets the rate rise while the player is idle, and falls back to the count when slow. Needed before real models, whose cost is unmeasured.

*Model results* (same timeline, 1 frame/10 s): observed run, current algorithm a1 10 / b1 0; fair sampler a1 8 / b1 8. Stress, 5 `synth-` plus 5 other sessions, one every 40 s: current algorithm leaves 2 of 5 `synth-` sessions with 0 frames (s1, s3), the fair sampler gives each of the 5 sessions 8 frames. Capacity arithmetic: at 6 frames/minute and 6 frames per session, about one session per minute is fully served; a longer burst degrades to an even thinner share for every session instead of dropping sessions.

**Tests to write first** (host, before any code): reproduce the starvation with the existing `TwoSessions`/`CountingSource` rig plus a non-synthetic noise session newer than the in-scope ones; assert every in-scope session gets at least one frame; assert out-of-scope frames never occupy a slot and are never read; assert global rate, queue cap and tracked-session bounds hold under a 100-session flood; assert restart resumes without duplicates.

## 2. Why the average indexing latency rose from 107 ms to about 200 ms

**Conclusion: typical per-frame latency did not change; the two numbers are snapshots of an exponential moving average pulled up by occasional slow frames.**

- `avg_frame_total_ms` is an EMA (`0.8*prev + 0.2*new`), not a mean over the run, so the value at the last sample depends on how recently a slow frame occurred. The first run's last sample came after a run of normal frames (107 ms); the second run's last sample came four frames after a 1.4 s frame (200 ms).
- Inverting the EMA between samples where exactly one frame was processed recovers per-frame times (69 and 43 frames):

| | run 1 (2026-11-23) | run 2 (this validation) |
|---|---|---|
| typical frames (at most 300 ms) | median 75 ms, mean 85 | median 84 ms, mean 90 |
| slow frames (over 300 ms) | 6 of 69 (9%): 407-2069 ms | 5 of 43 (12%): 946-3329 ms |
| median / mean over all | 75 / 186 ms | 89 / 279 ms |

  The ~10% difference in the typical frame (75 vs 84-89 ms) is within the spread; the model stages (detect 11.7 vs 12.5 ms EMA) did not move.
- **Likely cause of the slow frames (inferred, small sample):** each frame ends in a SQLite commit under `journal_mode=DELETE` and `synchronous=FULL` (`sqlite_store.cpp`, `face_index.cpp`) plus a crop-file write, on a VFAT SD card that also carries the camera store, Proof-of-Play evidence and history frames. Every commit is several fsyncs (journal create, sync, delete). A frame that coincides with another writer waits for the card. Supporting data: in run 2 the SD write volume in the step containing a slow frame had a median of 1004 KiB versus 310 KiB for typical frames, and the display was active (Proof-of-Play capturing) in 60% of slow frames versus 18% of typical; in run 1 the difference was smaller (426 vs 298 KiB, 17% vs 11%). CPU use and read volume did not differ. With 5-6 slow frames per run this is a pointer, not proof.
- Consistent with earlier XT5 measurements of this card (VACUUM 28.6 s, purge 43 s, `docs/FACE_XT5_VERIFICATION.md`).
- **What is not known:** there is no per-phase timing on the player (only detect/align/embed EMAs; JPEG read, decode, crop encode, crop write and DB commit are lumped into "total"), no I/O latency trace, and no run with Proof-of-Play capture disabled. The typical ~60-70 ms outside the models is likewise unattributed.

**Impact:** none on the accepted baseline (queue never overflowed, 0 dropped, 0 failed, capture 29 fps). It matters later: a real RetinaFace/SFace frame is slower, and a 1-3 s stall per ten frames would reduce effective throughput and widen the unfairness in section 1.

**Recommended next steps (host-side, before any real model):** (a) replace the EMA by per-phase histograms (read, decode+detect, align+embed, crop encode, crop write, DB commit) with p50/p95/max and a slow-frame counter in `/faces/status`; (b) on the host, benchmark `index_frame` with `synchronous=FULL` versus a batched commit to quantify the commit share (a durability trade-off to be decided explicitly; face data is rebuildable from the retained frames, but the cursor semantics must stay correct); (c) consider writing crops asynchronously or lower priority; (d) on the XT5 (later, with approval) take a paired run with the new histograms with and without a concurrent Proof-of-Play session.
