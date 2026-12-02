# Allocator candidate 1795702389 — final acceptance review (2026-11-26)

Evidence only from existing A/B data (`hw_validation_20261123_face/alloc_ab/`) plus read-only GETs of the player. No install, reboot, restart, synthetic session or DB pull was done for this review.

## 1. The four PoP checkpoint failures

Session offsets: captures at +2, +10, +18 s after scheduling. "Stall" = requests of every class finishing together after a long wait (all handlers blocked), taken from `<arm>_requests.jsonl`.

| Session | Result | Window evidence | Classification |
|---|---|---|---|
| R #1 (boot arm, t+181 s) | `capture_unsupported` 0/3 | Display status `idle`, 0.0 fps in the 5 s before; `available` 4.4 fps from +1 s. Cold-cache upload searches already failing at 10 s (500) and API polls 9–20 s. | **Display-capture warm-up right after boot** (confirmed by display status), compounded by the cold-search stall. |
| R #2 (t+213 s) | 1/3 | Every request 9–18 s for the whole 40 s window; SD `sectors_read` 1.24 M → 4.44 M (~1.6 GB, ~20 MB/s) across the stall; SQLITE_BUSY `insert.step` logged at 14:53:05 UTC (= R t+238 s, inside the window). | **Cold-cache SD read saturation + store-mutex hold** (cold upload searches, see `FACE_P2_COLD_CACHE_SEARCH_INVESTIGATION.md`). Strongly correlated; PoP capture path blocking not proven separately. |
| R #19 (t+598 s) | 2/3 | One 7.3 s stall (all classes) starting ~+18 s, i.e. over the third capture. **SD `sectors_read` flat** (cache already warm); writes ~0.5 MB/s; Argus 29 fps, display 4.4–5.0 fps. | **Not cold cache.** Unconfirmed mechanism: a ~7 s global block in vm_api_server (shared lock) at the 18 s capture. |
| N2 #12 (t+417 s) | 1/3 | One 13 s stall (all classes end together) from ~+3 s to +16 s, over captures at +2/+10. **SD reads flat.** Argus/display normal. | **Not cold cache.** Same unconfirmed global-block pattern. Untuned arm. |

Not allocator-attributable: tuned arms 3/80 (R #1, #2, #19), untuned 1/48 (N2 #12), PA/PG/N1/T1/T2 otherwise 100%; the last 10 sessions of every arm, including the final tuned arm T2 (24/24), were 3/3. Recovery is therefore established from existing logs; no extra PoP validation needed.

What is NOT established: what holds the lock in R #19 / N2 #12 (no server-side per-phase timing). The `database_failures` counter did not move during those two (count stayed 6 from 14:53:05 until after T2), so these were waits under the 10 s busy timeout, not failed inserts.

## 2. Camera-store `database_failures`

The counter lives in the Argus process (adapter, since-start), not vm_api_server, so the 6 seen at R end and in the "final" file are one cumulative count, not "6 in R and 6 in T2" (earlier wording corrected).

* Before the install: 4 (previous Argus process, last error 11:14:57 UTC). Reset by the reboot.
* After the reboot: 6 by R end (last at 14:53:05 UTC, R t+238 s, cold-search phase); unchanged through PA, PG, N1, T1, N2, T2 (~1 h 55 min of heavy load) → **no new failures during the entire sustained comparison**.
* Live read now (18:00 UTC): 7. The 7th is at **16:49:57 UTC**, 55 s after the T2 workload ended and during my read-only DB copy pull over DWS (`pull_final_state.py`, hundreds of MB of SD reads). Likely my evidence pull; correlation, not proof.
* All errors: SQLITE_BUSY at `insert.step` (lock contention), `jpeg_write_failures` 0, `dropped_queue_full` 0, `dropped_invalid` 0, `retention_pending` false.

Non-destructive health now (GET only): capture 30 fps, 0 dropped frames, queue 0, last commit within 15 s of the reading, 2,278 frames encoded since boot, retention running, search available, `embeddings_failed` 0, stage-2 failures 0. `PRAGMA integrity_check` = ok on faces/pop/objects copies at 16:49. A fresh integrity check was deliberately NOT repeated: pulling the DBs again is exactly the SD load that likely caused the 7th busy error.

## 3. GO / NO-GO for promotion to frozen baseline

**Recommendation: CONDITIONAL GO.** Owner approved promotion on 2026-11-26 and explicitly waived the strict PoP criterion for this promotion only (PoP is not a strict PASS). Recorded in `FACE_ALLOCATOR_BASELINE_3.md`.

| Item | Assessment |
|---|---|
| Memory | Pass. RSS −48 % (≈150 → 80 MB), peak −43 %, anonymous −65 %, boot vs restart tuned within 8 %. |
| Performance | Pass. Latency/throughput unchanged within the 5.7 % A/A spread; Object Search p95 ratio 0.955; ≈8× minor faults, +3 points of one core. |
| PoP | Strict "all sessions 3/3" criterion FAILED (124/128). 1 failure is boot warm-up, 1 is cold-cache stall, 2 are unexplained global ~7–13 s stalls. Allocator-independent (untuned arm also failed; tuned arms are not worse); steady-state PoP is clean. Treat the strict criterion as not met and the waiver as the owner's call. |
| Camera store | Healthy; failures are lock contention only; none during the sustained comparison; 7th coincides with my evidence pull. |
| Cold cache | Outstanding, pre-existing, not caused by the candidate; store mutex held during a ~363 MB scan blocks status/PoP polls for 10–20 s after boot. Separate fix recommended (own read connection first). |
| Player health | Healthy, running the tuned T2 process; config hash unchanged; mock Face Search, `allow_real_biometrics=false`. |
| Rollback | Byte-verified copy of `argus-ext-1795607988.zip` (SHA 4f24dc81…793cc) verified pre-install; listing/size rechecked via DWS; not re-hashed afterwards (needs a root-shell descent). |

Conditions: (1) record the root-shell `MALLOC_MMAP_THRESHOLD_` finding in operational notes; (2) keep the cold-cache fix as a separate item and do not promote claims of "PoP strict pass"; (3) keep baseline 2 as the rollback image. Frozen baseline 2 and XT5 configuration untouched.
