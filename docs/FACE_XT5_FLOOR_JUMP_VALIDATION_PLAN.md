# XT5 validation plan: discovery floor-jump fix (PROPOSED, NOT APPROVED, NOTHING INSTALLED)

Candidate: see `docs/FACE_SEARCH_FLOOR_JUMP.md` (design, tests, cost) and the candidate package section at the end of this file. Same player (192.168.0.165, `ext_npu_argus`), same approved mock-only
configuration as the 24 Nov validation (config `2a03d0f0...`: mock backend, `allow_real_biometrics=false`, `live_scan=true`, `index_session_prefixes=["synth-"]`, `discovery_overlap_s=15`,
`legacy_newest_first_scan=false`, 6 frames/min, bounded queue). **Requires its own explicit approval before any player change.**

## 0. Install and safety (same pattern as the late-frame validation)

* Install only the candidate zip (hash verified on the host and on the card) with the reviewed installer (no `rm`); back up the running `argus-ext-1795532460.zip` next to the frozen
  `argus-ext-1795470933.zip`, verify rollback hashes, preserve DBs, configs and existing backups; verify that only `vm_api_server` and the manifest differ from the running package; confirm the bridge is packaged,
  `ENABLE_FACE_MODELS=OFF`, no real or test-only backends. One reboot for the install. Service-only restarts as in scenario E (kill by PID, `start-stop-daemon`, `#REBOOT`), at most 3 in the whole run.
* No player configuration change, no database modification, no SQLite durability change, no destructive SD benchmark, no real biometric processing, no purge, no commit or push.
* Stop conditions (disable `live_scan`, roll back to the verified `1795532460` copy): an excluded session gets a progress row, observation or crop; an eligible picture within the supported delay is missed;
  a duplicate observation; `cursor_utc_ms` ahead of the oldest pending frame; the cursor lag still growing after 2 minutes of excluded-only traffic; a material regression (Argus or Weston FPS, Proof of Play, Object
  Search); an unhealthy player; any integrity failure.
* Tooling already exists: `tests/api/faces_xt5_late_sampler.py` (status + storage-lag series), the session driver / Object Search load generator / `account.py` / `old_vs_new.py` in
  `hw_validation_20261123_face/late_val/`, `tests/api/faces_xt5_scope_security.py`, `tests/browser/faces_xt5_scope_ui_cdp.py`, `tests/browser/faces_xt5_live_cdp.py` (now parameterised; the
  session names must be passed explicitly, see its header).

## 1. Scenario order and pass criteria (priority order)

| # | scenario | how | pass criteria |
|---|---|---|---|
| 1 | **C: at least 15 minutes of excluded-only traffic** after a normal eligible session (the eligible rows are inside the window when the traffic changes: the case that failed) | one eligible synthetic ad session (6+ ads in a row), then 15-20 minutes of production-style (non-`synth-`) sessions back to back | `discovery_floor_advances` > 0 within about 60 s of the change and rising; `cursor_utc_ms` (persisted: updates at 60 s of capture time) trails the newest display frame by at most about 105 s (45 s window + 60 s persist granularity) and **no longer grows**; `discovery_rows` stops increasing; discovery phase p50/p95 per interval flat from minute 2 to minute 15; 0 progress rows / observations / crops / `frames_filtered` for the excluded sessions |
| 2 | **Eligible advertisement immediately afterwards** (first frame within seconds of the 15 min) | next scheduled synthetic ad | all frames of the session discovered (`account.py`: counted inside the picture-coverage range, 0 missed), indexed at the 6/min limit, `frames_discovered` equals the eligible rows, no slot used by an older row |
| 3 | **Checkpoint-first and late-history insertion** | natural: PoP stores a checkpoint about 0.4 s after capture, before its history frames; the XT5 SD stall of the previous run also produced rows stored 13-16 s late. Replay `old_vs_new.py` on the new data. (Late rows cannot be injected on the device: no database modification is allowed; the 5/10/14.9/15.1/20 s matrix is host-only.) | 0 missed pictures; `frames_shared_evidence` equals the number of linked history rows whose checkpoint was seen; 0 duplicate observations; 0 capture instants indexed under two identities |
| 4 | **Restart recovery** | (a) service restart between sessions **after at least 2 minutes of excluded-only traffic** (exercises the persisted jump), (b) service restart during a pending-queue drain | (a) first scans small: `discovery_rows_max` in the first cycles and the per-interval discovery cost (recoverable in the first 512 cycles after a start) bounded by about 105 s of traffic, not by the whole excluded period; completed frames recognised by progress (`frames_already_done`), not re-read; (b) pending frames finished, no duplicates, new bridge pid, 0 restarts |
| 5 | **Scope / security regression** | `faces_xt5_scope_security.py` (56 checks), `faces_xt5_scope_ui_cdp.py` (22 checks), live UI test with the **current** session names passed explicitly (28 checks on the host; on the player, those that need a non-`synth-` session in the picker report SKIP, never silent pass) | all refusals still refused; production progress rows unchanged (`filter-test-1` 29, `s-1795017623847-aa6f` 15); 0 non-synth observations; `integrity_check` ok on `faces.db`, `pop.db`, `objects.db` |
| 6 | **Query latency and cursor lag** | `faces_xt5_late_sampler.py status ... 2`: per-interval discovery cost while the ring is not full (first 512 cycles after every start), cursor lag = newest display frame capture minus `cursor_utc_ms`, `discovery_rows`, `discovery_rows_max`, `discovery_floor_advances` | discovery p50 about 1-2 ms (previously 1.44 ms), p99 and max reported with the SD-stall context; cursor lag bounded as in row 1 |
| 7 | **Memory snapshots** | S0 right after each (re)start, S1 after scenario 1, S2 after scenario 2, S3 before the last restart: `scripts/face/xt5_mem_snapshot.sh`, plus the RSS/HWM series (`docs/FACE_XT5_MEMORY_SAMPLING.md`) | report only (no verdict from one run): RSS, anonymous, shared, `/dev/dri`, HWM, process age, counters; compare process lifetimes at equal age |
| 8 | **Argus, Weston, Proof of Play, Object Search health** | as before: Argus FPS (median, plateaus), Weston FPS, PoP sessions corroborated 3/3, Object Search under one query per second (latency p50/p95/max, HTTP 429 counted separately), CPU, SD writes (about 0.17-0.21 MB/s before), bridge errors | no material regression against the 1795532460 numbers; every session corroborated |

Scenario 1 is also the **first measurement of the cost of the previous defect on the player**: the old build's cursor lag grew from 66 s to 546 s in 8 minutes (D/B/C/E/F evidence in `late_val/`).

Also carried over from the previous plan: the lower-load background (the normal presentation), the six consecutive synthetic ads of scenario D with at least 100 eligible stored history frames, and the repeat of D
under Object Search load, so the new build is compared with the old one on the same traffic; the discovery report keeps **discovery misses separate from sampled-out, expired and indexed frames**.

## 2. Time and interruptions

About 90-120 minutes of play: scenario 1 (20 min) + 2 (5 min) + 3 (the rest, natural) + 4 (two restarts, about 40 s of interruption each) + D/B repeats (30 min) + regression suites (20 min). Root-shell snapshots
ride on the restarts already in the plan; no other interruption of the presentation.

## 3. Report (same ten headings as the 24 Nov report)

Installed package and hash; coverage versus the previous build; fairness; dedupe and restart; discovery gaps versus sampling skips; per-phase latency; memory and SD findings; regression; final health and
configuration; recommendation on freezing the baseline (only if scenario 1 shows a bounded cursor lag and no scenario shows a miss).

## 4. Candidate package (built 25 Nov 2026, outside the repository root, NOT installed)

* File: `argus-ext-1795607988.zip` (74,672,667 bytes), **SHA-256 `4f24dc815e78588f7a6215b8ef623af84d13dac91cdf805c076886576a8793cc`**.
  Staged in `stage_floor_20261125/` (no other zip there; the generated `package` script could not delete anything); copy, reviewed installer `install-on-player-reviewed.sh` (the generated script's `rm -f` prune of
  older zips on the card removed; 0 `rm`/`unlink`/`delete` left), source snapshot, diffs and test logs in `hw_validation_20261123_face/candidate_floor_jump_20261125/` (read-only, `MANIFEST.sha256` verified).
* Compared with the running `argus-ext-1795532460.zip` (SHA-256 `67494349...bd6a`): 224 files each; **only `RK3588/vm_api_server` (`97ec29c6...` to `e552f54b...`) and `manifest.json` (build timestamp only) differ.**
  `argus_display_bridge` identical (`601bbb8d...`, packaged), models identical (no new model, no face-recognition or embedding model; the existing detector/object models are unchanged), no
  `fake-real` / test-only backend strings, no face-model runner symbols, `ENABLE_FACE_MODELS=OFF` in the build cache.
* Source change vs the running candidate: `libs/visual-memory/src/face_indexer.cpp` only (production); everything else is tests, docs and test tooling.
* Not touched: `argus-ext-1795470933.zip` (frozen baseline, `f753b90c...`), `argus-ext-1795527712.zip` (`8837e833...`), `argus-ext-1795532460.zip`, and the baseline / fair / late candidate manifests (all re-verified OK).
