# Face Search: discovery floor jump after eligible traffic (host-validated, NOT installed)

Status: implemented and tested on the host only (24 Nov 2026 hardware validation found the defect; this is the fix). The candidate package has not been installed anywhere; the XT5 still runs
`argus-ext-1795532460.zip`. Hardware plan: `docs/FACE_XT5_FLOOR_JUMP_VALIDATION_PLAN.md`.

## 1. The defect (XT5 scenario C, `docs/FACE_XT5_LATE_FRAME_VALIDATION.md` section 4)

The scheduler reads the window `[cursor - overlap, ...)` every cycle (overlap 15 s; the cursor is the capture time of the newest eligible frame discovered). When a cycle returned no eligible row,
the cursor jumped to *newest stored frame of any session - `discovery_floor_lag_s`* (30 s), so a long excluded-only period was scanned once. But after an eligible session the window still contains the
last 15 s of that session, **already handled**; those rows were returned every cycle, "no row" never held, the jump never fired, and the cursor stayed at the last eligible frame. The returned rows were
bounded, but the SQL time-index range behind them (every excluded row between the pinned cursor and now, tested for its session) grew linearly with the excluded traffic. On the XT5: 0 floor advances,
cursor lag 66 s growing to 546 s in 8 minutes; the cost was tiny at that scale and unbounded in principle. An earlier document claim ("excluded-only traffic returns zero rows") was only true when no
eligible row was in the window.

## 2. The fix (`libs/visual-memory/src/face_indexer.cpp`, `discover_live`)

* A row is **new** when the scheduler had not handled its identity (kind, frame id) before: it is not in the recent set. Every route that makes the scheduler remember a row (queued, dropped by the
  pool, filtered, suppressed, already done in the progress table, shared evidence) counts as new **once**. Rows without a picture yet are deliberately not remembered and **not** counted: they must neither
  keep the cursor pinned forever nor be lost early (see section 3).
* The floor jumps when the window held **no new row and the pages were exhausted** (`!new_row && !more`; if the 8-page budget is used up with rows still to read, nothing may be skipped).
  Target: `newest stored frame (any session) - discovery_floor_lag_s`, only forward, one index probe.
* **Pending frames are untouched.** They live in the bounded per-session pool; the persisted cursor is `min(discovery cursor, oldest pending capture - 1)` (`live_cursor`), unchanged.
* **Restart after a long excluded-only period** used to rescan the whole period once (the persisted cursor stayed at the last eligible frame). A jump is now persisted when it is at least 60 s of capture
  time ahead of the stored cursor (still never beyond a pending frame): at most one small `faces.db` meta write per minute of capture time, only during excluded-only traffic. No SQLite setting changed.
* Unchanged: the scope filter inside SQL (`display_frames_scoped`), per-frame scope check, session tombstones, fair dispatch, the 6 frames/min rate and every bound. A row seen again costs no slot: it is
  recognised in the recent set (or by its progress record after a restart) before anything is queued.

## 3. Maximum supported insertion delay (what "late" means, verified)

The window start after discovery cycle `c` is `W = disc_cursor - overlap`, with `disc_cursor <= max(E, N - floor_lag)` where `E` is the capture time of the newest **eligible** frame discovered and `N` the
newest stored frame of **any** session. A stored frame with capture time `t` is found if it is present at a cycle with `t >= W`. Therefore:

| regime | a late frame is found when | with the defaults (overlap 15 s, floor lag 30 s) |
|---|---|---|
| always (the guarantee) | it is stored while `N - t < overlap` | **delay < 15 s behind the newest stored frame**: identical to before the fix, the jump can only move the window to `N - 45 s`, never closer than that |
| eligible cursor idle (no new eligible frame for 30 s of capture time) | `t >= N - (floor lag + overlap)` | up to **45 s** behind the newest stored frame |
| eligible traffic fresher than `N - 30 s` | `t >= E - overlap` | 15 s behind the newest eligible frame discovered (as before) |

Consequences, each covered by a test:
* the fix cannot discard a frame that was findable before it (the window never moves closer to `N` than the old jump already allowed, and never moves while the window holds a new row);
* a frame **found** late raises the cursor to its capture time (cursor = newest eligible capture discovered), so a frame found 5 s late narrows the window for frames after it to `t_5s - 15 s`: late frames
  must be judged in capture order when they arrive together (`LateInsertsAfterAFloorJump...` inserts the most-late first for that reason, and a plain-eligible regime test already exists in `FaceDiscovery`);
* a row without a picture yet is picked up as long as it is inside the window (up to 45 s behind `N` with an idle cursor, otherwise 15 s); after that it is abandoned (the old code kept it forever only
  because the cursor never moved, which is the defect);
* the I/O stalls observed on the XT5 (rows stored up to 16.1 s late, p99 8.4 s) are covered because a stall freezes the writer: `N` and `E` freeze with it, so the window freezes too;
* **not covered**: a frame older than 45 s behind `N` (or 15 s behind the newest eligible frame), a writer that is stalled for longer than that and then back-fills old capture times, and a stored row with
  a capture time far in the **future** (a wrong clock) that would pull `N` ahead; this last one existed before the fix.

## 4. Alternative evaluated: insertion-order (rowid) watermarks per table

Both PoP tables are `INTEGER PRIMARY KEY AUTOINCREMENT` (rowids increase and are never reused); rows are eligible from insertion (`status`, `capture_method` are set by the INSERT; `image_available`
only ever flips to 0 later, `kDispEvSel`/`kDispHistSel` filters are insertion-time facts), so two watermarks (`frame_id`, `evidence_id`) would find every row whatever its delay and need no window, no
recent set and no floor. It would be the stronger long-term design. **Not implemented**, because the floor-jump solution passed every correctness test above and the redesign carries real cost:
a second persisted value per table advanced atomically with the progress write; a database-identity/epoch check (a restored or recreated `pop.db` with lower ids would leave the watermark ahead of the
data and starve the scheduler silently); a schema-specific cursor type in the source interface (the object source and camera have no such notion); pending frames still need the persisted watermark held
behind the oldest pending one; excluded rows would still be walked by rowid between scans (cost proportional to new rows, which is fine, but the scope filter and `NOT EXISTS` hiding of linked checkpoints
move into a new query). Recommendation: keep it as the second layer **if** stores later than 45 s are ever observed (none in the 989 rows of the XT5 validation: max 16.1 s).

## 5. Host tests (`FaceFloorJump.*` in `libs/visual-memory/tests/test_face.cpp`; deterministic captures, wall time about 6 ms per simulated second)

| # | requirement | test | result |
|---|---|---|---|
| 1 | eligible traffic, then 15 minutes of excluded-only traffic | `EligibleTrafficThenFifteenMinutesExcludedOnlyThenEligibleAgain` (9,000 excluded rows) | floor advanced (dozens of times, 59-115 per run); rows visited per cycle never above 45 s of traffic + one cycle (541 max); 0 rows returned once the window passed the eligible rows; 0 extra slots |
| 2 | already-processed eligible rows inside the overlap window | same test: the 12 handled rows leave the window after the first jump; `frames_discovered` stays 12, `max_reads_of_one_frame` 1 | pass |
| 3 | eligible traffic resumes after a long excluded period | same test (4 frames, exactly 4 slots, 16 faces) and `...DoesNotGrowWithTheDurationOfExcludedTraffic...` (every duration) | pass, 0 missed |
| 4 | checkpoint stored before an earlier history frame | `ACheckpointStoredBeforeAnEarlierHistoryFrame...AcrossAFloorJump` (history frame 39 s behind the newest stored one, found after a jump moved past the checkpoint) | pass |
| 5 | late inserts at 5, 10, 14.9, 15.1, 20 s (and 30, 44.9 s; 45.1, 60 s) after a jump | `LateInsertsAfterAFloorJumpAreFoundUpTo45Seconds...` | found 7 of 7 up to 44.9 s; 45.1 and 60 s are outside the documented limit |
| 6 | cursor advancement while pending frames remain | `TheFloorAdvancesWhilePendingFramesRemain...` (1 frame/min, 4 pending, 300 s of excluded traffic) | pending stays 4, none expired or skipped, persisted cursor below the oldest pending capture |
| 7 | restart after a prolonged excluded-only period | `RestartAfterProlongedExcludedOnlyTraffic...` (900 s, 9,000 rows) and the restart half of test 6 | first scan 600-670 rows (60 s + 45 s of traffic) instead of 9,000; pending frames finished; nothing re-read; 0 duplicates |
| 8 | several eligible sessions competing | `SeveralEligibleSessionsAfterAFloorJumpShareTheSlotsFairly...` | 3 sessions x 6 frames: service differs by at most 1; 18 discovered, 18 slots, 18 reads |
| 9 | duplicate checkpoint/history evidence | test 4 (history frame linked to the indexed checkpoint) | 1 shared, 2 observation sets for 2 pictures, the duplicate never opened |
| 10 | purged-session suppression | `APurgedSessionStaysSuppressedAcrossFloorJumpsLateInsertsAndARestart` | 5 suppressed rows noticed once each, 0 reads, 0 progress rows, still suppressed after a restart |

Every test prints `[FLOOR]` lines that report **discovery misses separately from sampling**: `eligible stored`, `discovered (+shared, +already done)`, `MISSED`, then `skipped` (sampling), `expired`, `indexed`.
No test shows a missed picture; the tests that need every frame indexed use a pool large enough that the rate/pool thinning (a deliberate skip, counted in `frames_skipped_rate`) does not apply.

## 6. Bounded discovery cost (before the fix versus after)

Scheduler level (`DiscoveryCostDoesNotGrowWithTheDurationOfExcludedTraffic...`; scripted source, 10 production rows per second, 12 eligible rows before the traffic; "before" is the same binary with
the previous trigger `rows == 0` restored for one run, then removed again):

| excluded traffic | rows visited per cycle (last 2 min), before | scan start behind newest, before | floor advances, before | rows visited, **after** | scan start, **after** | floor advances, **after** | new + 10 s-late frame found afterwards |
|---|---|---|---|---|---|---|---|
| 2 min (1,200 rows) | 1,142 | 127.9 s | 0 | **541** | **45.0 s** | 12 | 2 of 2 |
| 5 min (3,000) | 2,952 | 307.9 s | 0 | **541** | **45.0 s** | 34 | 2 of 2 |
| 10 min (6,000) | 5,022 | 45.0 s (note) | 13 (note) | **541** | **45.0 s** | 70 | 2 of 2 |
| 15 min (9,000) | 541 (note) | 45.0 s (note) | 50 (note) | **541** | **45.0 s** | 107 | 2 of 2 |

Note: the scripted source returns at most the newest 5,000 rows of a range, which makes the old rule jump once the range exceeds that (the 10 and 15 minute "before" rows); production SQL has no such cap, so they understate the old growth. Before: linear in the traffic duration. After: constant (45 s of traffic + the rows that arrive within one cycle).

Real SQLite (`RealStoreDiscoveryCostIsFlatAcrossGrowingExcludedTrafficAndTheSqlPlanUsesTheTimeIndex`; PopStore, `DisplayObjectSource`, the production query `display_frames_scoped`; excluded rows written
directly into `display_history_frames`; host SSD, so absolute times are ~10-20x smaller than the XT5 SD card; query and rows examined are what scale):

| excluded rows stored | rows examined, new rule | latency, new rule | rows examined, previous rule | latency, previous rule | discovery phase p50 (running scheduler) | floor advances |
|---|---|---|---|---|---|---|
| 1,200 | 451 | 0.078 ms | 1,208 | 0.147 ms | 0.45 ms | 8-10 |
| 6,000 | 451 | 0.078 ms | 6,008 | 0.49 ms | 0.38 ms | 7-58 |
| 18,000 | 451 | 0.082 ms | 18,008 | 1.42 ms | 0.41-0.72 ms | 15-78 |

Query plan (30-minute run): `SEARCH TABLE display_history_frames AS h USING INDEX ix_pop_hist_time (utc_ms>? AND utc_ms<?)`, no scan. Cursor lag (scan start behind the newest stored frame): 45.0 s in every run.
The previous-rule numbers are the rows and latency the unpinned-cursor query would examine at that moment (a direct query from the eligible cursor), i.e. what each cycle paid. Extrapolated with the XT5
cost of about 1 microsecond per row examined (host replica of the player's `pop.db`), 24 hours of excluded-only traffic would have cost about 90 ms per cycle; after the fix the cost per cycle no longer depends on the duration (host discovery phase p50 0.4-0.7 ms; the XT5 value has to be measured, plan item 6).
The tails (p95 up to 1-3 s) seen while the test wrote rows from a second connection are lock waits on that writer (SQLite busy handler), not query cost; the production writer is in-process.

## 7. What changed, what did not

Changed: `discover_live` trigger (`!new_row && !more`), `persist_jump_if_due`. Not changed: the SQL, the schema, the recent-set bound (8,192), the overlap, the floor lag, the rate, the queue and
per-session bounds, the scope and suppression checks, the mock-only/`ENABLE_FACE_MODELS=OFF` build.

Open (not caused by this change): SD-card stall tail in `db_commit`; the memory attribution question (`docs/FACE_XT5_MEMORY_SAMPLING.md`).
