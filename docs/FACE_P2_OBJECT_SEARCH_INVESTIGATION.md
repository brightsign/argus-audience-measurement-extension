# P2: Object Search under-load p50 205 ms vs 299 ms (host + existing evidence only, 2026-11-26)

No request was sent to the XT5 for this study. Data: the two D2 runs (`late_val/D2_objload.jsonl`, 24 Nov, build `1795532460`; `floor_val/D2_objload.jsonl`, 25 Nov, build `1795607988`), the idle run (`floor_val/OS_idle_objload.jsonl`), the event logs, status samplers and the `final_objects.db` copies. Scripts: `hw_validation_20261123_face/p2_ab/` (`compare_existing.py`, `by_session.py`, `by_activity.py`, `objects_in_window.py`, the harness `ab_objsearch.py` and its self-test).

## 1. Are the two measurements comparable?
**Partly. The load generator, query and index size are identical; the process state is not, and the p50 is not a stable statistic for this latency distribution.**

| | old D2 (24 Nov) | new D2 (25 Nov) |
|---|---|---|
| script / query | `objload.py` byte-identical; `POST /api/vm/objects/search {"region_id":1,"top_k":5}`, 1 q/s, 215 s | same |
| query work | stored vector of region 1: **no detection, no embedding**; brute-force scan of the object index (10,000 regions x 1,280 f32, about 51 MB) under the object-index mutex, then hit rows + summary | same |
| index | 10,000 regions (at the cap), `objects.db` 77.47 MB | 10,000 regions, 78.23 MB (+1 %) |
| OK / 429 | 185 / 27 | 193 / 16 |
| p50 / p95 / p99 (OK only) | **205** / 414 / 2,146 | **299** / 461 / 2,832 (1,109 without the first query) |
| first query | 213 ms | **5,976 ms** (cold) |
| process | the **boot-launched** process, about 8 min after the install reboot | a **service-restarted** process (restart (a) 14:06:43), about 4 min old |
| concurrent traffic | 6 eligible ads + 1 excluded control, face live scan | same pattern |
| idle reference (same build, 20 min later) | n/a | p50 202, p95 369, max 487, no 429 |

**What the distribution shows (`by_session.py`, `by_activity.py`).** Both runs are **bimodal**: a fast mode (~190 ms) and a slow mode (~330 ms), arriving in contiguous blocks of 15-60 s (old: blocks of 58 s and 8 s; new: 6, 24, 18 and 53 s).

| | old | new |
|---|---|---|
| fast mode (<250 ms) median | **190** (n 111) | **189** (n 80) |
| slow mode (>=250 ms) median | 343 (n 74) | 327 (n 113) |
| share of OK queries in the slow mode | **40 %** | **59 %** |

The mode medians agree within 5 %. The run p50 moves from 205 to 299 because the slow-mode share crosses 50 %, where the median jumps from one mode to the other. So the "205 vs 299 ms" is largely an artefact of the share of time spent in the slow state, not a shift of the whole distribution. The idle run (same build) was entirely fast (p50 202), and so were the quiet stretches of both D2 runs.

**What does not explain it (with numbers):**
* Face-indexer activity: slow share 43 % (frame processed within +-2 s) vs 39 % (none) in the old run; 61 % vs 57 % in the new one. No association in either run.
* Session type: slow blocks occur in eligible sessions 3-5 (old), session 3 and the excluded control (new); the fast and slow sessions alternate in both runs.
* The tail of the new run: the last 53-query slow block covers about 50 s **after all sessions had finished** (sessions ended at +164 s of 215 s), with the display idle (100 % slow, n = 52). So the slow state is not tied to a concurrent Proof-of-Play session or Face Search work.
* Index growth or auto-indexing: both at the 10,000-region cap; auto regions captured inside the window 18 (old) vs 0 (new), the opposite direction of the effect.
* HTTP 429 ("busy"): not a latency sample; the 429s sit in slow blocks 48 % (old) and 31 % (new) of the time, no clear link.

**Confounders that remain (cannot be separated with the existing data):**
1. **Process type.** The old run was in the boot-launched process, the new one in a service-restarted process: the same distinction as P1 (RSS 168 MB vs 58-83 MB). Whether launch environment (CPU affinity, nice, cgroup, scheduler class, malloc arenas) also changes Object Search latency is untested; no `/proc/<pid>` `Cpus_allowed`, cgroup or `sched` data was captured (only `VmRSS` and `Threads`: 10 threads boot-launched, 9 restarted).
2. **Cold state.** New first query 5,976 ms (empty SQLite/page caches) vs 213 ms. The cold start affects the first third of the new run; it explains the new p99/max, not the p50 (299 with or without the first 10 queries).
3. **Slow-state cause unknown.** Candidates (all unmeasured): OS page-cache eviction of the 51 MB vector table by other writers (`faces.db`, `pop.db`, JPEGs), CPU frequency/governor state, SD-card contention, the object-index mutex held by the camera auto-indexer. The status samplers have no per-second CPU frequency or page-cache data.
4. **No server-side breakdown exists for either run** (section 2).

**Verdict:** the evidence does **not** show a regression of Object Search, and it does **not** support attributing the p50 change to Face Search: the new build's fast-mode latency equals the old one (189 vs 190 ms), the Object Search code is unchanged between the two builds, the slow state also occurs with the display idle and with no indexer activity, and the same build is fast when idle. A controlled A/B with the harness below is needed only to settle whether the **slow-state share** differs between process types or builds.

## 2. Latency breakdown model and instrumentation gaps
`POST /api/vm/objects/search` with `region_id` (`handle_object_search`, `vm_api_server.cpp`):
1. HTTP: one detached thread per connection (`serve_conn`); no accept queue, but thread start and JSON parse.
2. `NpuGuard`: a **try-lock** on one global flag (`App::searching`) shared by every search, object indexing and the Proof-of-Play embedding runner. If it is taken the request returns **429 immediately** (no waiting): "queue waiting" for Object Search is therefore 0 or a 429, never a delay. (The PoP runner, in contrast, polls for the flag for up to 10 s.)
3. `ObjectIndex::mu`: a mutex also taken by the camera auto-indexer and region inserts; **a request can wait here, and this wait is not timed**.
4. Query vector: one indexed SELECT of the stored vector (no MobileNet, no YOLOX for a region query; for an ROI query the MobileNet embedding on the NPU runs here).
5. Scan: brute-force distance over about 10,000 vectors (51 MB from `object_vectors`); this is the dominant cost and depends on SQLite/page-cache state and CPU.
6. Hits: per hit a region row + crop file existence; then `summary(scope)` over the index.

Already timed by the server (in the response's `status`): `elapsed_ms` (the scan, inside the index) and `total_ms` (from after the guard until the response is built, including waiting for the index mutex and the summary), plus `candidates_scanned`. **`objload.py` recorded only the client latency**, so no existing run has the breakdown; `ab_objsearch.py` records all three and derives the HTTP/thread overhead (`client - total_ms`).
Missing (needs a code change and a new package, not done): the wait for `ObjectIndex::mu`, the vector-fetch time, the summary time, page-cache/SQLite cache hit counters, per-request thread-start time. Detection and embedding do not occur for region queries; for ROI/upload queries only the existing provider timing would apply.

## 3. A/B methodology (`p2_ab/ab_objsearch.py`)
Identical inputs (fixed query list and seed-determined order, the same for both arms), discarded warm-up per arm run, alternation A,B,A,B,A,B with >= 3 repetitions per arm, one in-flight query at fixed rate, 429 counted separately, per-request client/server timings, load markers before/after every arm run, hooks (`--pre-a/--pre-b`) to swap build, config or restart the service before each arm, a bootstrap 95 % CI of median(B)-median(A) **and the same difference inside each latency mode**, per-rep medians and slow-state shares. Decision rule: a difference whose CI contains 0, or that is smaller than the spread between reps of the same arm, is not a regression. Refuses non-loopback URLs unless `--allow-device`.
**Validation:** `p2_ab/test_ab_harness.py` against two local **mock** servers (bimodal latency, B with 3x the slow share and 5 % 429): 13/13 checks pass, including the artefact (p50 differs by about 20 ms while both per-mode differences are about 0). No host build of `vm_api_server` with an object index was available (the host lacks the SQLite/TurboJPEG dev packages and the embedding provider), so the harness has **not** been run against the real service or the real index.

## 4. Proposed next steps
**Host (no approval needed):** (a) build a host `vm_api_server` (needs `libsqlite3-dev` and `libturbojpeg0-dev`, or the scratchpad amalgamation used by the unit-test builds) with a copy of `final_objects.db` and run the harness A/A to measure run-to-run spread, then with `posix_fadvise(DONTNEED)`/cache dropping between arms to test the page-cache hypothesis; (b) optional code change: time the object-index mutex wait and summary (new package, not installed).

**XT5 (needs separate written approval; none requested yet).** Phase 0, **A/A only, no change to the player**: run `ab_objsearch.py --allow-device --a-url=<player> --b-url=<player>` (same URL for both arms, identical process) with 3 reps x (30 s warm-up + 120 s measure) per arm + 20 s settle = about 17 minutes, 1 query/s of the existing `region_id 1` search plus read-only status GETs. Expected impact: the same as D2 (a few 429s for a concurrent Proof-of-Play run; Argus fps unaffected). It gives the run-to-run spread inside one process and shows whether the slow state occurs without any Face Search or PoP work (idle player). **Rollback: none needed** (no install, config or database change; stop the script). Only if the spread is small relative to 100 ms should a Phase 1 be requested: the same A/A in a boot-launched vs a service-restarted process (one reboot, one service restart; rollback = the existing verified package and config backups), which would also capture `/proc/<pid>/{status,cgroup,sched,limits}` for P1.
