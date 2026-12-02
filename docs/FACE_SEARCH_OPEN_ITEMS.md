# Face Search mock baseline 2: open engineering items (recorded 2026-11-25)

Baseline: `argus-ext-1795607988.zip` (`docs/FACE_SEARCH_MOCK_BASELINE_2.md`). All three items are host-side or evidence-only work. No XT5 install, reboot or database change is part of any of them without separate approval. Mock backend, `allow_real_biometrics=false`, scope `synth-`, no model changes, no SQLite durability changes.

## P1 Memory: boot-launched `vm_api_server` ~168 MB, restarted processes 58-83 MB

**Observed (two validations, 24 and 25 Nov).** First process after an install reboot: 141.6 MB (24 Nov), 167.8 MB RSS/HWM after 1,481 s (25 Nov; 126.6 MB anonymous in eight ~15 MB per-thread arenas, plus the 28.6 MB `/dev/dri/card0` mapping). Service-restarted processes under the same or heavier face work: 57-83 MB (arenas 3-5 MB). Process 1 grew +64 MB within a minute of its first eligible frames and +17 MB more during excluded-only traffic with no face work.

**Not established.** A leak. No sustained growth at constant workload was observed; the difference follows the launch path (boot vs `start-stop-daemon` from a root shell), not the face volume. Cause unknown.

**Hypotheses to test (each with the evidence that would refute it).**
1. Launch environment: the boot launch (`bsext_init start` under the supervisor) differs from the shell launch in environment variables (`MALLOC_ARENA_MAX`, `MALLOC_*`), limits, cgroup, CPU affinity, stdio. Evidence: compare `/proc/<pid>/environ`, `limits`, `cgroup`, `status` (Cpus_allowed) of the two processes. Existing data: `memsnap` blocks in `floor_val/E_*_restart.log`, `install_floor.log` and the 24 Nov equivalents. Refuted if the environments are identical.
2. Per-thread glibc arenas: many worker threads allocating on different cores create ~15 MB arenas each (seen). Whether it is caused by thread count, affinity or allocation size. Evidence: `/proc/<pid>/smaps` per-arena rollup (`xt5_mem_snapshot.sh`), thread count over time. Host experiment: run the same binary under `MALLOC_ARENA_MAX=2/4/8` against the host mock workload and compare RSS.
3. Long-lived caches: frame/crop caches, SQLite page cache and prepared statements (`PRAGMA cache_size`, not to be changed), the recent-set, the display-frame listing cache. Evidence: instrument cache sizes in `/api/vm/faces/status` and compare to RSS on a host run of 1 h.
4. First-use allocations (RKNN/DRM/Weston-bridge buffers, TurboJPEG, OpenCV) done once and retained. Evidence: RSS step changes aligned with first calls (strace/ltrace on the host build; `memsnap` before/after the first eligible frame).

**Method.** (a) Read the existing snapshots; (b) host soak (Valgrind massif or `heaptrack`, or `MALLOC_TRACE`/`mallinfo2` counters) with the mock backend and synthetic frames; (c) if a player measurement is still needed, ask for approval of a read-only snapshot plan that does not interrupt playback. Do not call it a leak without a sustained slope at constant workload.

**Exit criterion.** A written cause, or a bounded statement ("environment X explains N MB; remainder unexplained"), before real models are considered (they add their own arenas and NPU buffers).

## P2 Object Search under load: p50 205 ms -> 299 ms

**Observed.** During D2 (1 query/s, six consecutive eligible ads, Face Search live): 209 queries, 193 OK, 16 HTTP 429; p50 299 / p95 461 / p99 2,832 / max 5,976 ms (the max is the process's first, cold query). Previous build under the comparable load: p50 205 / p95 411 / max 2,575 / 27 x 429. Idle on the new build: p50 202 / p95 369 / max 487 ms. Object Search code is unchanged between the builds. The rise was concentrated in the last third of D2, when the excluded control session overlapped. Not attributed.

**Confounders to remove.** Different process state (the new run was in a freshly started process, cold caches), different queue/SD activity (excluded control overlap), different corpus size (the object DB grew), different query mix, throttle (429) handling in the load generator.

**Reproducible A/B (host first, player only after approval).**
1. Fix the workload: `objload.py` (1 query/s, same query set and seed, same duration) and the session driver `run_seq.py` with an identical session list; record the corpus size and DB checksum before each run.
2. Equivalent process state: restart the service, wait for the warm-up (discard the first 10 queries), run both arms from the same process age.
3. Arms: A = previous candidate binary (`1795532460`), B = `1795607988`; alternate A,B,A,B (n >= 3 each) to cancel drift; same SD card and DB copy.
4. Metrics: client p50/p95/p99 and the server-side phase timings, 429 count, `faces.db` commit stalls in the same windows (`pct_series.jsonl`), SD write rate. Report medians with a bootstrap interval; a difference smaller than the run-to-run spread is not a regression.
5. Host-only variant: replay the recorded DB copies (`floor_val/final_objects.db`) with a synthetic SD-latency injector.
Do not change models or SQLite settings to improve either arm.

**Exit criterion.** Either "no difference beyond run-to-run spread" or a located cause (DB contention, CPU, scheduling), with the numbers.

## P3 Test correctness and accounting

**(a) Live UI test.** DONE on the host: `tests/browser/faces_xt5_live_cdp.py`, check "Person 2 is matched to Person 2 in ad-B frames" now reads the ad from each hit card (the dashboard prints `ad <expected_media_id>`) and requires `expected_media_id == --ad-b`; the session-name heuristic (a token starting with "b") is removed. The regex was checked offline against the card text format; the test has **not** been re-run against the player (it needs a scoped backfill on the player's database, which is not approved). The original run (25/26 + 2 SKIP) stays on record; the FAIL was the heuristic (all five hits were ad-B at similarity 1.0).

**(b) Identity accounting.** Clarified in `docs/FACE_XT5_FLOOR_JUMP_VALIDATION.md` section 3 (rewritten). Summary: the scheduler counts identities `(kind, frame_id)`; a checkpoint row and its linked history row are two identities of one stored picture, counted once as "shared". The identity total was short by 2 (C: 262 of 264) and 1 (D/B/F: 922 of 923). The "0 pictures missed" statement is therefore **not an exact per-identity proof**; it is "no stored eligible picture was found without coverage, and the identity shortfall (3 of 1,187) fits one explained race". Residual uncertainty: discovery does not log per identity, so the 3 identities cannot be proven to be those linked duplicates. A per-identity proof needs one change to the logging (a bounded counter of identities by outcome, including "linked, counted through the other identity"), to be scheduled only if the owner wants it.

## Status update 2026-11-26
* **P1:** root-cause analysis done on existing evidence and a host reproduction: the excess is glibc arena retention (8 x 15 MB; dynamic mmap/trim threshold plus one thread per connection). Host fix (`mallopt`) cuts the reproduction from 114 MB to 8 MB; not yet verified on a device. Not a leak (no sustained slope). Trigger in the boot process and its launch environment remain unknown. `docs/FACE_P1_MEMORY_INVESTIGATION.md`.
* **P2:** the 205 vs 299 ms p50 difference is mostly a two-speed distribution (fast ~190 ms / slow ~330 ms modes, slow share 40% vs 59%); not attributable to Face Search; no regression shown. A/B harness ready, not run against the XT5. `docs/FACE_P2_OBJECT_SEARCH_INVESTIGATION.md`.

## Status update 2026-11-26 (allocator baseline 3 promoted; see `FACE_ALLOCATOR_BASELINE_3.md`)
* **P1: CLOSED.** Cause: the root shell exports `MALLOC_MMAP_THRESHOLD_=131072`, boot launches do not; fix `mallopt`/arena cap verified on the XT5 (RSS about -48%, no latency/throughput regression beyond spread). Operational rule: unset `MALLOC_*` / `GLIBC_TUNABLES` before manual launches.
* **P2: no regression shown** (Object Search p95 ratio 0.955 across the A/B). The cold-cache blocking is tracked as T-3.
* **T-1 (new, open): unidentified server-wide API/PoP stalls** (7 s and 13 s, all request classes stall together, SD reads flat). The strict PoP criterion was waived for the allocator promotion only (124/128); not a strict PASS.
* **T-2 (new, open): camera-store `SQLITE_BUSY`.** `stage1.database_failures` is one cumulative Argus-process counter (4 before the install; 6 by end of arm R; 7 at 16:49:57 UTC), not per arm.
* **T-3 (new, open): search cold-cache blocking** (store mutex held during the ~363 MB scan). Planning only: `FACE_P2_COLD_CACHE_SEARCH_INVESTIGATION.md`, `FACE_P2_SEARCH_READ_CONNECTION_DESIGN.md`; no implementation without approval.
