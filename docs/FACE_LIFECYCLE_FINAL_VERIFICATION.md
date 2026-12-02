# Face data lifecycle: final host-only verification report

Scope: host only, synthetic data and mock models only. **Not done, by design:** no install, reboot, active-database migration, commit or push; nothing was read from or changed on the XT5 (the installed demo is untouched; the `*_live` / `*_xt5` browser tests that target a player were not run); no real face processed; no biometric indexing enabled; the quarantined SFace weights were not converted or used (the numeric validation ran without them); SFace and RetinaFace pretrained weights remain **uncleared** (`docs/FACE_MODELS_COMPLIANCE.md` unchanged). `secure_delete` was not enabled on any other database.

## 1. Purge reporting inconsistencies (resolved)

| question | answer |
|---|---|
| Why `PURGE INCOMPLETE` although the active database had no deleted-vector fingerprints? | **Not** the retained pre-purge backup (that copy was never given to the verifier). The old crop check was written for a whole-database wipe and demanded *no crop file at all* after a **single-session** purge, while the other sessions kept their 18,000 crops. A reporting defect, not a purge defect. |
| Fix | `purge_verify.py` now judges **four outcomes separately**: (1) active database, (2) face crop files (the names recorded before the purge, plus no orphans), (3) PoP evidence (retained / released, compared with `--expect-evidence`), (4) backups (a retention fact; fails the run only with `--require-backups-purged`). |
| Why was `files_unlinked` 0 while the crop count fell? | The counter only counted Proof-of-Play evidence files; crops were counted elsewhere. Correct but misleading. The report now has `crop_files_unlinked` and `pop_files_unlinked` / `pop_files_kept_referenced` (library, API, tool, audit trail). A faces-only purge shows crops > 0 and PoP files = 0. |

Corrected outcomes of the 20,000-face purge of one 2,000-face session (host): active database **PASS** (0 deleted-vector fingerprints, 0 rows, 0 progress rows); face crop files **PASS**; PoP evidence **not part of that fixture** (the selftest covers it: retained after a faces-only purge, released only by the approved `faces+history` step); backup copy taken before the purge **retains all 2,000 vectors** (reported, not a failure). The selftest (16 checks) exercises all four outcomes, including `--require-backups-purged` failing while the active database still reports PASS.

## 2. Retention reconciled

`face_frame_progress` **had no age rule** (it kept session id, capture time and whether a frame showed a face until the session was purged). Now: expires with the observations it describes (processed time + `embedding_retention_hours`; capture time + `max_observation_age_hours` when set); with retention 0 (never) it never expires, the stated consequence of that setting. Purge tombstones live in `face_meta` and are untouched, so purged sessions are still not re-indexed; an *explicit* backfill may re-index a frame whose progress expired (new observations, new expiry); the live scan cannot. Implementation, tests (`ProgressRowsExpireOnTheSameHorizon...`), `docs/FACE_DATA_LIFECYCLE.md` sections 1 and 2 and the start-up consistency check now agree.

## 3. API security boundaries

Found: the backend (loopback) trusted the proxy; the proxy had one optional viewer token (empty by default = LAN-open), a same-origin check (CSRF defence, not authentication) and `/api/vm/faces/purge` on its POST allow-list. **Any dashboard viewer, or anyone on the LAN when no token is set, could purge with only the confirmation phrase.** Fixed (details in `docs/FACE_DATA_LIFECYCLE.md` section 3): separate administrator credential in the `X-VM-Admin-Token` header only (never cookie or query string; viewer token never accepted as admin); proxy refuses the route when `dashboard.vm_admin_token` is unset, needs viewer login + admin header + same-origin; backend independently requires the header against the SHA-256 in `visual_memory.faces.purge.admin_token_sha256` for every deleting operation (empty digest = disabled), constant-time, before body validation; the read-only dry run needs nothing and changes nothing; refused attempts are audited (`denied`, no token text); the dashboard has no purge control. **Residual, unchanged:** plain HTTP (tokens in clear on the LAN: isolated network or SSH tunnel only), no rate limiting / lock-out, viewer-level reads open when `vm_token` is empty.

## 4. Complete regression (host; run on the final code)

| suite | result |
|---|---|
| library (`visualmemory_tests`) | **240 passed**, 2 disabled (pre-existing) |
| faces API end-to-end | 124 checks, 0 failed |
| faces lifecycle stress (concurrent) | PASS (3 further consecutive runs also passed) |
| validation self-test | 16/16 |
| face numeric validation (without the quarantined SFace file) | 11/11 |
| display API e2e | 74 checks, 0 failed |
| objects auto API / objects display API | all passed / all passed |
| Proof-of-Play API / provisioning API | 48 / 11 checks, 0 failed |
| JavaScript (`test_faces.js`, `test_roi.js`) | all passed (12 ROI tests) |
| Go (`dashboard-server`, includes 3 new admin-boundary tests) | ok |
| browser: faces UI / d4 auto / d4 display / display history / display panel / display search / PoP demo / gallery | 42/42, 26/26, 29/29, 145/145, 17/17, 54/54, 43/43, 25/25 |

No failures. Two defects were found *by the new tests* and fixed before this run: the indexer counted a purge-won race (`SessionSuppressed`) as a database error and failed frame (stress test), and the report-field ambiguity above.

## 5. Lifecycle performance (host timings only)

Concurrent searching, indexing, purging, journal recovery and deferred VACUUM: library test (3 searchers, indexer, 9 purges, forced VACUUMs, a journal rolled forward mid-load: no failed write or search, `integrity_check` ok, no orphan rows or crops, 0 residue) and API stress (20 s, 4 search/detect/list clients, reindex loop, purge loop at about 6 per second, housekeeping VACUUM): no 5xx, every purge verified, other sessions intact, tombstoned sessions stay empty, deferred VACUUM ran. Host loopback: search p50 1.6-1.9 ms idle, p95 3.1-3.8 ms and worst 8.6-17 ms under purge + backfill + VACUUM; real purge call p50 16 ms, max 25 ms. Earlier host measurements (20,000-face file, 21.7 MB): purge of 2,000 faces 165 ms and 34.6 MB written; VACUUM 118 ms and 57 MB written; faces.db open 17 s -> 0.035 s after the orphan-sweep fix. **XT5 SD-card performance is unmeasured** (needs its own approval); byte counts are the portable figures.

## 6. Corrected metrics (supersedes earlier statements)

* False-match bound for 10 evaluation identities x 5 frames: about **6.4 % (identity-pair basis) to 45 % (disjoint pairs)**, not 0.25 % (corrected earlier; unchanged).
* "VACUUM starves under traffic" (an interim observation): **wrong**. The 120 s time-out was the 17 s `open()` orphan sweep; with the fix VACUUM under traffic takes about 0.11 s.
* "Purge verification incomplete": a reporting defect (section 1), not a purge defect.
* `files_unlinked`: replaced by separate crop / PoP counters.
* `face_frame_progress`: documented earlier as kept "until the session is purged"; now aged (section 2).
* Library test count 238 -> 240; faces API checks 110 -> 124; selftest 10/14 -> 16.

## 7. Remaining external approvals / decisions

1. Legal / data-governance outcome on SFace and the shipped RetinaFace weights (unchanged: uncleared).
2. Approved evaluation dataset, consent basis, retention and storage.
3. The Proof-of-Play owner's minimum retention for history and checkpoint evidence.
4. Administrator credential: holder, provisioning, rotation, transport (HTTP today), whether lock-out / rate limiting is required.
5. `secure_delete` for `pop.db` / `objects.db` (needs a demonstrated requirement and an SD test); a session purge for `objects.db` person-class crops.
6. Per-session crypto-shredding (key store, crypto library, `faces.db` v3) before any production use of face data.
7. Backup policy for face data, including the existing host copies of XT5 databases.
8. XT5 measurements (purge / VACUUM time and card writes) and any deployment step (build, install, reboot, configuration, first purge): each its own approval.
9. Pre-registered evaluation criteria and the reporting rule (identity-bootstrap intervals, rank metrics, no production threshold).

**Phase status:** feature development on Face Search stops here until model licensing and approved evaluation media are available. Everything is in the working tree, uncommitted (HEAD is still `b9e61f4`).
