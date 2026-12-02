# Face Search: late-arriving frame discovery (host-validated, not installed)

Fixes the defect found by the XT5 fair-scheduler validation (`docs/FACE_XT5_FAIR_SCHEDULER_VALIDATION.md`, scenario D). **Host only**: mock models, synthetic frames, nothing installed on the XT5, `baseline_frozen_20261124/` untouched. Section 8 lists what is still unproven on hardware.

## 1. Root cause

Proof of Play does not store frames in capture order. On the XT5 a verification checkpoint appeared about 0.4 s after its capture, while the ordinary history frames just before it appeared 1.4-2.5 s after theirs; the history row of the checkpoint instant (linked to the checkpoint's JPEG by `add_history_frame`) appeared last. The scheduler's discovery cursor was the newest discovered capture time and the query was "captured strictly after the cursor", so once the checkpoint row had been discovered, a history frame captured up to ~2 s earlier but stored later was never returned again: about one eligible frame per 20 s advertisement was lost for good (19 stored, 18 discovered). The assumed 30 s lag was not the problem (measured maximum 5.9 s); the problem was a cursor with no tolerance for out-of-order storage. The previous scheduler had the same cursor.

## 2. The fix

**Overlapping discovery (`discovery_overlap_s`, default 15).** Every cycle the scoped query starts at *(discovery cursor - overlap)* instead of at the cursor. The cursor is still the newest eligible capture time discovered; the window behind it is read again each cycle. A frame stored late is found as long as its capture time is within the overlap of the newest discovered one. The query still applies the session scope inside SQL before any limit (excluded frames are never returned), and a full batch is paged (up to 8 pages per cycle) so a busy window cannot hide newer frames behind already-seen ones. A fresh start (no persisted cursor) never reaches back before its own start; a restart rescans the window behind the persisted cursor. `0` restores the previous behaviour. A cycle whose window holds no *new* row (a row never seen by the scheduler; already-handled rows in the window do not count, see `docs/FACE_SEARCH_FLOOR_JUMP.md`) jumps the cursor to *newest frame of any session - `discovery_floor_lag_s`* (30 s), so excluded-only traffic is scanned once.

**Source-aware identity and no repeated work.** Frames are identified by `(source_type = display, source_kind, frame_id)`, never by capture time. A bounded *recent set* (hard cap 8,192 identities, pruned to the rescan window) remembers every identity already handled with its state (pending, dispatched, dropped, skipped), so a frame found again by the overlap costs nothing: it is not queued, not counted, takes no pool slot and no dispatch slot. Identities that were dropped by thinning or expiry stay remembered for the window, so the rescan cannot undo the per-session and global limits. Before a new frame is accepted it is checked against the persisted progress records of **any** model (one primary-key prefix lookup, `FaceIndex::frame_has_progress`), so after a restart the completed frames in the rescanned window are recognised and never reopened (`frames_already_done`). Suppressed (purged) sessions are skipped and remembered, so each suppressed frame is noticed once, not once per rescan. A frame without an available picture is not remembered, so a rescan can still pick it up when the picture appears; a frame whose file is gone at read time gets an `image_unavailable` progress record and is not tried again.

**Shared evidence (checkpoint-linked history frames).** `add_history_frame` links a history row to a checkpoint of the same session and capture instant and then *reuses the checkpoint's JPEG* (`display_history_frames.evidence_id`). The two rows are different identities but one picture. `ObjSrcFrame` now carries `linked_evidence_id`. Rules:
1. discovery: a history frame linked to checkpoint E is **not** queued when `(checkpoint, E)` is pending or dispatched in the recent set, or already has a progress record (any model); it is counted in `frames_shared_evidence`. If the checkpoint was *dropped* (thinned or expired, never indexed) the history frame is a fresh candidate, so the picture is not lost;
2. processing (every route: live, backfill, retry): before the picture is opened, a linked history frame whose checkpoint already has a progress record is recorded as handled (`ok`, zero faces, `error` text naming the checkpoint) and not analysed; an explicit reindex is exempt;
3. timestamps are never used for de-duplication: two distinct frames with the same capture time (same or different sessions) are both indexed, and an equal-timestamp frame stored later is now found.
Observations of a shared picture therefore stay under the identity that was indexed first (usually the checkpoint); the linked history frame shows no faces of its own in the frame view.

**Unchanged:** scope fail-closed checks (SQL and per frame), fairness across sessions, 6 frames/minute, pool capacity 8, 4 pending per session, expiry, persisted-cursor semantics (held behind the oldest pending frame), the legacy scheduler flag, per-phase timing, SQLite durability settings.

## 3. Design review: insertion-order high-watermark versus capture-time overlap

Both PoP tables use `INTEGER PRIMARY KEY AUTOINCREMENT` (`display_history_frames.frame_id`, `display_capture_evidence.evidence_id`): rowids are strictly increasing, never reused after a delete, and assigned under PopStore's single write lock, so rows become visible in rowid order. A durable pair of watermarks (highest history id, highest evidence id seen) and a query `frame_id > hwm_hist` / `evidence_id > hwm_ev` would therefore find **every** late row whatever its delay, would need no window, no recent set and no rescan, and would scan only new rows (primary-key range). It is the stronger guarantee.

Why it is not what was implemented now:
- it is specific to the PoP schema (two id spaces, a union of two tables); the object source interface and the camera source have no such notion, so the interface would grow a schema-specific cursor type;
- two watermarks must be persisted atomically with each frame (today one capture-time value is, and it is shown in the status and used by the dashboard); a restored or recreated `pop.db` with lower ids would leave the watermark ahead of the data and starve the scheduler silently, so an epoch / database-identity check is required;
- the evidence-to-history link is written at history insertion; correctness would have to be argued for the checkpoint row and its later history row as two ids, which the identity rules above handle but a pure watermark does not de-duplicate;
- it was not what was requested; the requested capture-time overlap is generic, small, and measurable.

Chosen: the capture-time overlap with identity de-duplication, with the insertion-order watermark recommended as a second layer *if* stores later than the overlap are ever observed. Evidence for sufficiency: measured storage lag on the XT5 was p50 2.2 s, p95 3.9 s, max 5.9 s (history) and at most 1.3 s (checkpoints), so the 15 s window has a 2.5x margin over the worst observed value.

## 4. Limits (also covered by tests)

1. **A frame stored more than `discovery_overlap_s` behind the newest discovered eligible capture time is still missed** (tested: found at 14.9 s, not found at 15.1 s and 20 s). The window is relative to the newest *eligible* capture seen by the scheduler, not to the wall clock.
2. After a stretch with no eligible frame the cursor jumps to newest-of-any-session minus 30 s; a late eligible frame older than (30 s + 15 s) behind the newest frame of any session is missed.
3. A writer that is interrupted and later writes frames with old capture times more than the overlap behind newer discovered ones loses them (the XT5 history writer does not backfill missed seconds, so this was not observed; an interrupted-writer test on the device is still open).
4. The progress check is by frame identity and ignores the model: a frame in the rescanned window that was indexed with an older model is not re-indexed live after a model change (explicit reindex covers it; the window is 15 s).
5. The recent set is capped at 8,192; beyond that the oldest identities are forgotten (the progress records still prevent re-indexing completed frames; a thinned frame could return once). Never reached in the tests (a 15 s window holds tens of identities).
6. A history frame skipped as shared evidence has a progress-less identity in discovery (it is remembered only for the window); an explicit backfill records it as handled.

## 5. Old versus new discovery (same synthetic workloads, real indexer; `FaceDiscovery.*`)

| workload | old (overlap 0, the frozen candidate) | new (overlap 15 s) |
|---|---|---|
| XT5 replay: 3 sessions x 20 pictures, checkpoints every 4th second stored 0.4 s after capture, history 1.4 / 2.4 s after capture, linked history rows last (75 rows, 60 distinct pictures) | 45 of 60 pictures discovered (15 lost: the frame before each checkpoint) | **60 of 60** discovered; the 15 linked history rows recognised as shared pictures and not indexed twice |
| checkpoint stored before an earlier history frame | the earlier history frame skipped | indexed; the linked history frame not opened; 3 observations for 3 pictures |
| history frames stored 2 / 4 / 6 / 14.9 s late | not found | all found |
| history frames stored 15.1 / 20 s late | not found | **not found (documented limit)** |
| 3 frames at one timestamp, a 4th stored later at the same timestamp | 3 indexed | 4 indexed |
| 5 eligible sessions interleaved with 5 excluded, shuffled storage order, 30 eligible frames | (cursor-dependent) | all 30 discovered, excluded: 0 reads, 0 rows |

The rescan scanned about 5,300 rows over the whole 60-picture replay with at most 22 rows in any cycle (about 330 cycles), i.e. the cost of the window, not of the history.

## 6. Rescan cost and SQLite indexes

The scoped query is `... FROM display_history_frames h WHERE h.status='ok' AND h.utc_ms>=? AND h.utc_ms<=? AND ((h.session_id>=? AND h.session_id<?)) ORDER BY h.utc_ms,h.frame_id LIMIT ?` (and the same on `display_capture_evidence`). `EXPLAIN QUERY PLAN`: `SEARCH TABLE display_history_frames AS h USING INDEX ix_pop_hist_time (utc_ms>? AND utc_ms<?)`; the evidence table has `ix_pop_evd_time`. No new index is needed and none was added. Measured on the host with a real PopStore and rows inserted straight into the table (`FaceDiscovery.TheScopedOverlapQuery...`):

| stored rows | overlap-window query (45 s window) | unbounded query (from 0) |
|---|---|---|
| 20,000 | 0.06 ms median (0.16 ms max) | 2.2 ms |
| 200,000 | 0.05 ms median (0.15 ms max) | 18.9 ms |

The windowed cost does not depend on the history (10x more rows, same time); the unbounded cost is linear, which is what the discovery floor prevents after long excluded-only traffic. With excluded-only traffic and no eligible row in the window the scoped query returns **zero** rows, whatever the amount of traffic (after eligible traffic this held only once the floor-jump fix of `docs/FACE_SEARCH_FLOOR_JUMP.md` was in; the first version pinned the cursor, XT5 scenario C) (`discovery_rows` 0 in the 40 s / 240-frame test), and the scan start stays a fixed distance (floor lag + overlap) behind the newest frame. With eligible traffic the window returns tens of rows per cycle, each already known (recent set, no SQLite lookup), plus one primary-key lookup per genuinely new frame. The per-cycle cost on the XT5 (previously a mean of 3.1 ms per cycle, 1,114 cycles, with the old no-overlap query) must be re-measured with the `discovery` phase; the proposed procedure does so.

## 7. Memory (`vm_api_server` RSS 125 MB on the XT5 versus 74-92 MB before)

- **Device series** (2 s samples, `fair_val/samples_status.jsonl`): about 72 MB right after the service started; about 80 MB after the first seconds; **+10 MB when the mock models were loaded for the first frame** (83 to 93 MB); about 98 MB after six frames; 103-114 MB while the backfill, the scope and security suite and two dashboard test suites ran (frames 14 to 29); 125 MB at the end. The growth is stepwise and tied to workload; the earlier 74-92 MB runs saw fewer operations in one process lifetime (the previous maximum of 92 MB was also reached during a backfill and the UI tests).
- **Not the scheduler's pending storage or caches:** its state is structurally bounded: at most 8 pending frames (about 100 bytes each), 16 sessions, 16 phase rings of 512 doubles (64 KB) and a recent set capped at 8,192 identities (about 1 MB at the cap, tens of entries in practice). Measured (`FaceMemory.*`): after 18,592 discovered frames over 300 sessions the tracked state was 16 sessions, 7 pending, 8,192 identities.
- **Not a per-frame leak:** heap in use (glibc `mallinfo2`) over 3,000 indexed frames grew about 330 KB per 250 frames until frame ~1,800 and then stayed flat (about 20 KB per 250, the test fixture's bookkeeping); process RSS flat after warm-up. The growth phase is SQLite's page cache filling to its fixed 2 MB limit while `faces.db` grows.
- **Likely sources of the 125 MB on the device (inferred, not profiled there):** the idle baseline of the process (72-80 MB, unchanged since the frozen package), the models' working memory (+10 MB), page caches of several databases (each connection up to 2 MB, more after search and UI traffic), JPEG decode and crop buffers, glibc arenas keeping their high-water mark, and the larger number of operations in this run. Confirming the split needs a heap profile or `smaps` snapshots on the player; the proposed validation takes `VmRSS`, `VmHWM` and `smaps_rollup` at fixed points.

## 8. Not validated on hardware

The overlap, the recent set and the shared-evidence rule have only been run against synthetic sources and a host PopStore. Open on the XT5: scenarios B, C and E, an extended run with at least 100 eligible frames per condition, an interrupted-writer observation, the per-cycle `discovery` cost with the overlap, and the RSS split above. See `docs/FACE_XT5_LATE_FRAME_VALIDATION_PLAN.md`.
