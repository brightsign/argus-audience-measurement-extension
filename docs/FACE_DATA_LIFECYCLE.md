# Face data lifecycle, session-scoped purge and deletion hardening (host design, synthetic data only)

Status: **host-only**. Everything here was built and tested with synthetic data and mock models. Nothing was installed, rebooted, committed or pushed; no XT5 database, file or configuration was read or changed; no real face was processed; no audience-camera biometric indexing exists. Neither SFace nor RetinaFace weights are approved for new real-face evaluation or commercial use (`docs/FACE_MODELS_COMPLIANCE.md` is unchanged).

## 1. Where face images, embeddings and derived data can persist

Three classes of data must not be confused. **Deleting one never authorises deleting another.**

* **A. Face-derived biometric data**: embeddings (templates), face crops (images of a face), boxes / landmarks / quality, per-frame progress rows (they record whether a frame had faces).
* **B. Source media / Proof-of-Play evidence**: stored display frames (JPEG), D5 checkpoint images, history rows, the 5 KB whole-frame vectors. These *contain* faces but are PoP evidence with their own retention requirement.
* **C. Ordinary object vectors**: `objects.db` regions of the object classes and their vectors. Not biometric, **except** crops of the `person` class, which can show faces (class B-like, see row 11).

| # | Location (on the player unless stated) | Content | Class | Retention today | How it is deleted today | Residue risks |
|---|---|---|---|---|---|---|
| 1 | `faces.db` `face_vectors` | 128-d embedding per face (512 B) | **A** | 72 h from *indexing* (`embedding_retention_hours`), cap 20,000 | `prune()`, `delete_session`, `delete_all`; `secure_delete=ON` | free pages (now zeroed), `-journal` pre-images, backups |
| 2 | `faces.db` `face_regions` | box, landmarks, quality, `pop_session_id`, frame id, `frame_sha256`, times | A (metadata) | with the vector | same | same |
| 3 | `faces.db` `face_frame_progress` | per frame and model: faces found / rejected, status, session id | A (metadata: presence or absence of a face) | **same horizon as the observations**: processed time + `embedding_retention_hours` (and capture time + `max_observation_age_hours`); *before the final verification it had no age rule and could stay indefinitely* | `prune()`, `purge_session`, `delete_frame`, `delete_model` | same |
| 4 | `faces.db` `face_meta` | indexer cursor; **new**: purge tombstones `suppressed_session:<id>` (id, time, reason) | operational | tombstone kept until cleared (or optional expiry) | `unsuppress_session`, `prune()` for expiring ones | none (no biometric content) |
| 5 | `faces/face_crops/<id>.jpg` | crop image of a face (longest side <= 160 px) | **A** (an image of a face) | 24 h (`crop_retention_hours`) and a 64 MB quota | unlink (**now after the commit**) | flash blocks after unlink; orphan after a crash (swept at `open()`) |
| 6 | `faces.db.pre-v2`, `objects.db.pre-v3` (migration copies) | whole database as it was | A / C | none: kept until someone deletes them | manual | **a full copy of everything, outside any purge**. v1 was never deployed, so `faces.db.pre-v2` exists only on a host that migrated a v1 file; `objects.db.pre-v3` exists on the dev XT5 |
| 7 | `pop-grpc-demo/pop.db` `display_history_frames` | row per rendered frame: path, sha256, time, whole-frame vector (5 KB), `evidence_id` link | B | JPEG 7 d, row + vector 30 d (`history.*`), 256 MB quota, 50,000 rows | `prune_history` (age / quota); **no per-session delete before this work** | rollback journal, backups |
| 8 | `pop-grpc-demo/pop.db` `display_capture_evidence` | D5 checkpoints: path, hashes, 5 KB vector, status; verdicts in `playback_verifications` | B | 30 d (`evidence_retention_days`) | `prune_evidence` (image only; row and vector stay) | same |
| 9 | `pop/history/YYYY/MM/DD/HH/<src>/*.jpg`, `pop/evidence/...` | the JPEG frames **(they are the faces themselves)** | B | as rows 7 / 8 | unlink | flash blocks; **shared**: a history row with `evidence_id` reuses the checkpoint JPEG and owns no file |
| 10 | `media_reference_frames` (`pop/references`) | reference frames of the *advertisements* | B (ad content, not a session) | with the media asset | media deletion | never touched by a session purge |
| 11 | `objects.db` + object crops | regions (incl. class `person`), 5 KB vectors, crop JPEGs | C (+ person crops can show faces) | 30 d | `ObjectIndex::prune` | not covered by the session purge (open decision, section 9) |
| 12 | `visual-memory/` camera frames + `visual_memory.db` | **audience-camera** frames, vectors | B (audience images) | `retention_hours`, quota | camera retention | out of scope of face search; no face indexing of the camera exists or is enabled |
| 13 | SQLite side files: `-journal`, `-wal`, `-shm`, VACUUM temp | pre-images of changed pages | A / B | transaction lifetime | removed at commit | **unlinked, not overwritten** (section 4) |
| 14 | Backups: quiesced pre-install copies on the host (`hw_validation_*/player_backup`, `frozen_demo_state/db_copy`: `pop-grpc-demo-pop.db`, `objects.db*`), rollback zips, config backups | whole databases | B / C | none | manual | **outside every purge**; the host copies hold PoP rows and vectors (and any real face media would have to be handled the same way) |
| 15 | Host evaluation copies: frames, crops, `.npz` embeddings, annotation files, fingerprint files of `purge_verify.py`, `/tmp/faces_ui_*` test directories | derived or source data | A / B | approval (<= 30 d) | `purge_verify.py verify --absent` | everything on a laptop disk; the synthetic `/tmp/faces_ui_*` leftovers contain no real data and should be removed |
| 16 | API responses and logs | crop / frame images served with `Cache-Control: no-store`; logs carry ids and counts, no vectors | A / B in transit | none | n/a | browser memory / screenshots outside the system |

Findings that drove changes (the last one, (f), came from the final verification):  (a) `delete_where` unlinked crop files **before** the commit; (b) no tombstone, so a purge followed by a backfill silently re-created the data; (c) face embedding retention counts from indexing time, so a late-indexed frame could outlive its source JPEG; (d) no per-session release of PoP evidence existed; (e) plain `DELETE` leaves vectors in free pages (fixed earlier with `secure_delete`); (f) `face_frame_progress` was never aged: it kept session id, capture time and whether a frame showed a face for ever, unless the session was purged. It now expires with the observations; consequence, by design: after its progress row expired a frame can be indexed again by an *explicit* backfill (new observations, new expiry, subject to `max_observation_age_hours`), the live scan cannot (cursor), and a purged session cannot (tombstone, which lives in `face_meta` and is not touched by progress expiry). With `embedding_retention_hours = 0` (never) progress also never expires.

## 2. Retention periods, reconciled

Invariant (checked at start-up by `check_retention_consistency`, warnings in the log): **crop <= embedding <= source JPEG <= source metadata**, a tombstone must outlive the source frames, host copies <= the approval.

| data | default | notes |
|---|---|---|
| face crop | 24 h | evaluation run: 12 h |
| face embedding / row / **progress row** | 72 h from indexing (progress: from the time it was processed) | **new** `max_observation_age_hours` (default 0 = off): expiry = the earlier of indexing + 72 h and *capture* + N h, so a late backfill cannot keep faces longer than the source; evaluation run: 24 h |
| history JPEG | 7 d | PoP owner's requirement |
| history row + whole-frame vector | 30 d | |
| checkpoint image | 30 d | D5 evidence |
| purge tombstone | until cleared | optional expiry must exceed the longest source retention (checked) |
| purge audit trail | kept | ids, counts, decisions; no biometric content, no paths |
| host evaluation copies | <= 30 d (approval) | shorter than or equal to the player retention of the same data class where possible |

With the shipped defaults the three face periods are consistent (24 h <= 72 h <= 7 d <= 30 d); the validator flags: crop never expiring, crop > embedding, embedding > history JPEG without a capture-based limit, tombstone shorter than the sources, embeddings that never expire.

## 3. Session-scoped purge (design and implementation)

Code: `libs/visual-memory/include/visualmemory/session_purge.h`, `src/session_purge.cpp`; `FaceIndex::purge_session / session_inventory / suppress_session / maybe_vacuum`; `PopStore::session_media_inventory / purge_session_media / unlink_media_files`. API: `POST /api/vm/faces/purge`. Host tool: `vm_face_lifecycle purge|recover|vacuum|stats|make` (works on **copies** of directories).

**Scopes** (each includes the previous):

| scope | removes | never removes |
|---|---|---|
| `faces` (default) | the session's face observations, vectors, crops, progress rows; writes a tombstone | any Proof-of-Play row or image |
| `faces+history` | + the session's display-history rows (own JPEGs, whole-frame vectors; rows linked to a checkpoint own no file) | checkpoint images, verdicts |
| `faces+history+checkpoints` | + the session's D5 checkpoint **images** (row, hashes, vector and verdict stay, exactly like age-based pruning) | verdict rows, events, other sessions, advertisement reference frames |

**Evidence decision** (separate for history and checkpoints; code in the report): `not_requested`, `not_available` (no PoP store), `session_unknown`, `session_not_ended` (a running session is never released), `held` (explicit hold list), `approval_required` (an approval reference is mandatory), `min_retention_not_reached` (approved minimum retention counted from the session end; the report gives the earliest release time), `ok`. Faces are *always* deletable (the safe direction).

**Shared references.** A history row with `evidence_id` reuses the checkpoint JPEG. A checkpoint image is released only if no *retained* history row (of any session) and no other retained row names the same file; those are reported as `kept_shared`. Unlinking is again guarded by a reference check, so even a wrong journal cannot remove a file a retained row still names (tested).

**Sessions whose evidence cannot be deleted yet (policy).** The face-derived data is purged immediately and the session is tombstoned, the evidence stays untouched, and the report lists what was kept, why and the earliest release time. Nothing is scheduled implicitly: the same request is re-run later (idempotent) when the approval exists / the minimum retention has passed, or age-based retention removes the evidence. Tombstones make the faces stay gone meanwhile.

**Dry run.** The default. The plan runs the *same statements and reference rule* inside a transaction that is rolled back, so counts and the file list are exact. It writes one audit line and nothing else (verified: `faces.db` and `pop.db` byte-identical before / after).

**Order and crash safety.** plan -> journal `pending/<op>.job` (tmp + fsync + rename + fsync dir) -> `faces.db` transaction (rows, vectors, progress, tombstone in one commit; crop files unlinked only after the commit) -> `pop.db` transaction -> unlink files -> verify (idempotent re-run finds nothing) -> audit -> journal removed. A failed faces transaction changes nothing and runs nothing else. A failed PoP step after the faces commit reports `partial` and keeps the journal; `recover()` (run at server start-up) re-runs the request (every step is idempotent) and unlinks journaled files unless a retained row names them. Orphan crop files left by an interrupted commit are swept when the index opens.

**Tombstones** (`face_meta` rows, no schema change; faces.db stays v2). A tombstoned session is skipped by the live scan, the backfill candidate list (it does not consume the limit), explicit reindex of named frames (counted as `frames_suppressed`, no progress row) and `index_frame` (new code `SessionSuppressed`, checked again inside the write transaction, so a purge racing an in-flight index wins; tested with a concurrent writer).

**What the purge report and `purge_verify.py` say (four separate outcomes).** The report no longer has one ambiguous `files_unlinked`: `crop_files_unlinked` (face-derived crop images, deleted with the faces) and `pop_files_unlinked` / `pop_files_kept_referenced` (Proof-of-Play evidence JPEGs) are separate. A faces-only purge therefore shows crops > 0 and PoP files = 0 *by design* (the earlier output with `files_unlinked: 0` while the crop count fell was correct but misleading: the counter only counted evidence files). `purge_verify.py verify` prints, and judges, four outcomes on their own: **1 active database** (rows, progress, and no fingerprint of a deleted vector in `faces.db`, `-wal`, `-journal`), **2 face crop files** (the files that belonged to the purged faces are gone; no orphan), **3 PoP evidence** (retained or released, compared with `--expect-evidence`; retained is the correct result of a faces-only purge), **4 backups** (every `--backup` copy that still holds the purged vectors is reported as a retention fact and fails the run only with `--require-backups-purged`: a purge cannot reach a copy). *Why the earlier run said `PURGE INCOMPLETE` although the active database was clean:* it was **not** the retained pre-purge backup (that copy was never passed to the verifier) but the old crop check, written for a whole-database wipe, which demanded that *no crop file exists at all* after a **single-session** purge, while the other sessions legitimately kept their 18,000 crops. The check now compares the crop names recorded by `snapshot` and is judged separately; the retained backup is reported as its own outcome (2,000 fingerprint hits in the pre-purge copy, as expected).

**Audit trail** `faces/purge/purge_audit.jsonl`: append-only, fsync per line: time, op id, event (`dry_run`, `begin`, `complete`, `partial`, `failed`, `recover_begin`, `recovered`), session, scope, reason, approval reference, counts, decisions, verification result. No vectors, images or file paths (tested).

**API.** `{"session_id", "scope", "dry_run" (default true), "approval_ref", "reason", "suppress"}`; a real purge also needs `"confirm": "purge session"` **and the administrator credential (next paragraph): the phrase is an anti-accident safeguard, never an authorisation**. The legacy `{"session_id"}` form (faces only, no tombstone) and `{"all": true, "confirm": ...}` remain. Policy configuration `visual_memory.faces.purge`: `evidence_holds`, `history_min_retention_days`, `checkpoint_min_retention_days`, `require_approval_ref`. Nothing is enabled or run on a player.

**API security boundary (reviewed in the final verification).** Before: the backend listens on loopback only and trusts the dashboard proxy; the proxy had a *single* optional token (`dashboard.vm_token`: empty by default = open to the LAN) that only identifies a dashboard viewer, a same-origin (Origin / Referer) check on POSTs (a CSRF defence for browsers, not authentication) and `/api/vm/faces/purge` on its POST allow-list: **any dashboard viewer could have purged, and with no token configured anyone on the LAN could**, the confirmation phrase being the only barrier. After:

| layer | rule |
|---|---|
| dashboard proxy | `/api/vm/faces/purge` is an **administrator route**: refused (403 `admin_disabled`) when `dashboard.vm_admin_token` is not configured (the default); otherwise it needs the viewer login (401 without it) **and** a matching `X-VM-Admin-Token` header (403 `admin_required`), same-origin, JSON body cap. The credential is accepted **only in that header**: not in a cookie (an ambient credential would be CSRF-able), not in the query string; the viewer token is never accepted as the admin credential; constant-time comparison. The header is forwarded upstream. Other face routes keep their viewer-level policy. |
| backend (defence in depth: a local process can reach loopback directly) | everything that deletes (real session purge, wipe-all, retire superseded models, the legacy session delete) needs `X-VM-Admin-Token` whose SHA-256 equals `visual_memory.faces.purge.admin_token_sha256` (only the digest is stored; constant-time; **empty digest = these operations are disabled**, 403 `admin_disabled`). The read-only dry-run preview does not need it and changes nothing. The check runs before the request body is validated. |
| accountability | every refused attempt writes a `denied` line (operation, reason, session id; never the token) to the purge audit trail. |
| dashboard UI | has no purge control; nothing exposes the credential to the page. |

Residual risks, not changed here: the dashboard and API are plain HTTP, so the admin token (and the viewer token) cross the LAN in clear text: use them only on an isolated network or through an SSH tunnel to the loopback port; there is no rate limiting or lock-out of failed attempts; the viewer-level read endpoints (including face crops and frames when face search is enabled) are open to the LAN when `vm_token` is empty (pre-existing, unchanged). Provisioning and rotating the admin token is an operational decision (section 11).

## 4. SQLite security and performance (measured on the host; see section 5 for numbers)

* **`secure_delete`**: ON for `faces.db` only (small file, biometric). Verified: after a session purge **without any VACUUM** 0 residual vector copies in the file (plain `DELETE`: every copy stayed). Cost: deleted pages are overwritten, so a purge writes more (numbers below). It is **not** enabled on `pop.db` / `objects.db`: no demonstrated requirement and no performance assessment on those files (their vectors are whole-frame / object vectors, not face templates); the open decision is listed in section 9. The PoP evidence itself is the JPEG files, which `secure_delete` does not touch.
* **Journal mode.** All databases use the default rollback journal (`journal_mode=DELETE`): there is **no WAL file at all** (asserted by a test). The `wal_checkpoint(TRUNCATE)` before the migration backup is a no-op in this mode. If someone enables WAL, deleted data stays in the WAL (earlier page images) until a `TRUNCATE` checkpoint; the study shows both modes. SQLite never overwrites the freed WAL/journal blocks.
* **Rollback journal pre-images.** While a transaction is open the `-journal` file holds the **original** pages, i.e. the vectors about to be deleted; at commit the file is unlinked, not wiped. On flash media the blocks may survive until reused, whatever SQLite does. This is the real limit of "deletion" and the reason for section 6.
* **VACUUM.** Not needed for confidentiality when `secure_delete` is on (the freed pages are already zero); it only shrinks the file. It rewrites the whole database, takes an exclusive lock and writes about twice the file size to the card (measured). It is therefore **never run per session deletion**: housekeeping calls `maybe_vacuum` at most hourly and only when free pages >= 25 % of the file and >= 4 MB; the explicit wipe operations (`all`, `superseded_models`) still vacuum. The purge report says `vacuum_recommended`.
* **Concurrency.** Measured with a reader (3 s busy timeout, like the product) and a writer (50 ms timeout) running against `faces.db` during VACUUM: see section 5. Face search reads and indexer writes can be delayed for the duration; the indexer backs off on a database error and retries.
* **Backups.** A copy made before a purge keeps every purged vector (tested); an online backup (`sqlite3_backup`) of a purged database carries no residue. Backups are a retention class of their own and are listed in section 1 rows 6 and 14: a purge cannot reach them, so the backup procedure must exclude face data or apply the same retention.
* **Source JPEGs.** They are files, not database content: deleting is `unlink`, with the flash-remanence limit above.
* **Measured on the dev player (2026-11-23, `docs/FACE_XT5_VERIFICATION.md`): the SD card is VFAT, so remanence is not hypothetical.** After a verified purge (active database clean) a raw scan of the card still found all 2,000 purged vectors (8,205 copies). A purge removes data from the application, not from the card; only crypto-shredding or a card-level erase would. A session purge of 2,000 faces + crops took 43 s and a VACUUM 28.6 s on the card (host: 0.17 s and 0.12 s).

## 5. Measurements

Host disk, SQLite 3.26 amalgamation inside the product (the study's plain-module part used 3.45.1), synthetic random vectors (128-d) with one small file per crop, `scripts/face/lifecycle/sqlite_lifecycle_study.py`, raw data in `docs/test_results/face_lifecycle_sqlite_study.json`. **Times are host-disk times and say little about an SD card; the byte counts (bytes handed to `write()`, journal included) are the portable numbers. SD timings were not measured.**

| faces.db | 2,000 faces / 2.2 MB | 20,000 faces (the `max_faces` cap) / 21.7 MB |
|---|---|---|
| dry run of one session (10 % of faces) | 4 ms | 19 ms |
| purge of that session (secure_delete, one transaction) | 25 ms, 3.5 MB written | 165 ms, **34.6 MB written** |
| residue of the purged vectors afterwards, **no VACUUM** | 0 | 0 |
| copy taken before the purge still holds the vectors | yes | yes |
| free pages after the purge | 1 of 542 | 24 of 5,294 |
| VACUUM alone | 21 ms, 4.0 MB written, file 2.22 -> 1.98 MB | 118 ms, **57.1 MB written** (2.6x the file), 21.7 -> 19.0 MB |
| VACUUM with a reader (search every 20 ms) and a writer (indexer write every 50 ms) running | 18 ms; reader max 18.5 ms, no errors; writer no busy | 113 ms; reader max 105 ms (p95 0.9 ms), no errors; **1 writer attempt of 14 got BUSY** (50 ms timeout) |

Reading the numbers: (1) the purge writes more than the file size because the synthetic sessions are interleaved in time, so almost every page holds one of the purged rows and is journaled and overwritten; real sessions are contiguous in time and should touch fewer pages (not measured). (2) VACUUM costs about 2.6x the file size in card writes: on an SD card this is the number to measure before any scheduling decision; it is deferred and thresholded for that reason. (3) Readers were never blocked for more than the VACUUM duration; a writer can see BUSY, and the indexer backs off and retries. (4) A set-based `DELETE ... IN (SELECT ...)` instead of a row-by-row delete did not reduce the bytes written (34.6 MB vs 34.6 MB), so it was kept only because it is simpler.

**Defect found and fixed by this study.** Opening `faces.db` ran a per-file query without an index on `crop_path` (orphan-crop sweep): O(files x rows), **17 s to open a faces.db with 18,000 crops on the host**, which would have stalled start-up on the XT5. It now loads the referenced names once and looks files up in a set: 0.035 s. (It also made an earlier VACUUM-with-traffic run look like starvation; the diagnosis showed it was the slow open.)

**Residue matrix** (plain SQLite 3.45.1; copies of a 16-byte vector prefix found in each file):

| journal mode | secure_delete | after DELETE: main file / WAL | after checkpoint(TRUNCATE) | after VACUUM |
|---|---|---|---|---|
| DELETE (the product) | off | **107 / -** | - | 0 |
| DELETE (the product) | **on** | **0 / -** | - | 0 |
| WAL | off | 107 / 14 | 107 / 0 | 107 / 0 (VACUUM did not clear it) |
| WAL | on | 100 / 0 (not yet checkpointed: the old pages are still in the main file) | **0 / 0** | 0 |

In rollback-journal mode `secure_delete` alone is sufficient for the main file. The `-journal` file **held all 100 vector copies while a transaction was open** and was unlinked at commit (not wiped). In WAL mode, deleted data survives until a `TRUNCATE` checkpoint, and with `secure_delete` off a WAL-mode VACUUM did not remove it in this run.


## 6. Encryption at rest and controlled key destruction

What the platform gives us: the SD card is documented as FAT32 / exFAT (BrightSign developer documentation): **no POSIX permissions and no documented filesystem encryption**; I found no documented dm-crypt / LUKS support for the SD card (not verified on a device). The Argus build links no crypto library today (only an internal SHA-256).

| option | protects against | does not | cost / unknown |
|---|---|---|---|
| SQLite deletion (`secure_delete`, VACUUM, unlink) | reading the file through the filesystem | flash remanence (wear levelling, FTL, journals, backups); a stolen card with blocks not yet erased | none |
| Full-card / volume encryption (dm-crypt) | a lost or stolen card | an attacker with the running player; does not make deletion stronger by itself | needs OS support (unverified), key storage on the player, boot unattended |
| **Application-level encryption with per-session data keys ("crypto-shredding")**: embeddings and crops are AES-256-GCM encrypted under a random key per PoP session; keys are wrapped by a device key and kept in a small key table / file | the **only** option that makes deletion independent of flash behaviour: destroying the key (a few bytes, in a place that *can* be overwritten, or in RAM-only storage) renders every copy (blocks, backups, journals) unreadable | search needs decrypted vectors in RAM (20,000 x 512 B = 10 MB, acceptable); a compromised running player; the device key must be protected (is there secure storage? unknown) | a crypto library (OpenSSL / mbedTLS on the XT5 SDK: to be confirmed), key management, backup of keys, performance on the ARM core (AES is cheap: tens of MB/s at least; **not measured**), a schema change (faces.db v3) |

Recommendation: do not add encryption for the *proof of concept on synthetic or approved test data* - the controls are short retention, physical control of the card, no backups of face data and the purge verified by `purge_verify.py`. **Before any production use of face embeddings or crops, per-session crypto-shredding is the control that actually delivers "deleted"**; it needs a decision on the key store, a crypto library and a faces.db v3 design, all outside this host phase. Volume encryption alone does not replace it.

## 7. Host tests (all synthetic; `libs/visual-memory/tests/test_face.cpp`, suite `SessionPurge`, 22 tests, plus the API end-to-end)

| required check | test |
|---|---|
| session-specific deletion, unrelated sessions intact, evidence untouched | `AFacesPurgeRemovesOnlyThatSessionsFaceDataAndNeverTouchesProofOfPlayEvidence` |
| multiple frames of the same session (history, linked, checkpoint-only) | the scene (5 faces over 4 frames) used by all tests |
| shared checkpoint references (retained linked history row; another session's reference; later release) | `ASharedCheckpointJpegIsKeptWhile...`, `HistoryRowsLinkedToACheckpointOwnNoFile...` |
| evidence policy (approval, hold, minimum retention, running session, unknown session) | `EvidenceIsReleasedOnlyWith...` |
| dry run changes nothing, exact counts, audit line | `ADryRunIsTheDefault...` |
| repeated purge is idempotent | `ARepeatedPurgeIsIdempotent` |
| transaction failures (faces and PoP, injected with triggers) | `AFailedFacesTransactionChangesNothing...`, `AFailedProofOfPlayStep...` |
| interrupted purge and restart recovery, journal never removes a referenced file | `AnInterruptedPurgeIsRolledForward...`, `...AFailedProofOfPlayStepLeavesAJournal...` |
| file-backed crops removed, orphan sweep | `...CropFilesLeftByAnInterruptedCommitAreSwept...` |
| WAL and backup behaviour | `FacesDbRunsInRollbackJournalMode...`, `IfSomeoneEnablesWal...` |
| secure delete without VACUUM, deferred / thresholded VACUUM | `SecureDeleteLeavesNoVectorBytes...` |
| purge is not undone by the indexer; race with a concurrent writer | `APurgedSessionIsNotIndexedAgain...`, `ASessionPurgeRacingWithIndexing...` |
| verification and audit content | `TheAuditTrailListsDecisions...`, report `verification` |
| retention consistency, capture-based age limit | `RetentionPeriodsOf...`, `ObservationsNeverOutliveTheirSourceFrame...` |
| model retirement (licence withdrawn) | `RetiringAModelRemovesItsDerivedData...` |
| face and PoP file counts reported separately | `AFullReleaseRemovesTheSessionsMediaFiles...`, `ARepeatedPurgeIsIdempotent` (`crop_files_unlinked` vs `pop_files_unlinked`) |
| progress rows expire, tombstones survive | `ProgressRowsExpireOnTheSameHorizonAsTheObservationsWhilePurgeTombstonesSurvive` |
| concurrent search + indexing + purge + journal recovery + forced VACUUM | `ConcurrentSearchIndexingPurgeJournalRecoveryAndForcedVacuumKeepTheIndexConsistent` (library), `tests/api/vm_faces_lifecycle_stress.py` (API) |
| API security boundary | Go: `TestFacePurgeIsRefusedWhenNoAdminCredentialIsConfigured`, `TestFacePurgeNeedsTheAdministratorCredentialNotTheViewerToken`, `TestOtherFaceRoutesAreNotAdminRoutes`; API e2e (403 without / with a wrong / with a misplaced credential, disabled without a digest, `denied` audit lines) |
| four verification outcomes | `scripts/face/validation/selftest.py` (16 checks) |
| API: dry-run default, confirm phrase, approval gate, tombstone, audit, idempotence | `tests/api/vm_faces_e2e.py` (110 checks) |

## 8. Evaluation methodology review (false-match-rate bound)

The earlier statement ("N impostor pairs bound the FMR at about 3/N; 10 identities x 5 frames bound ~0.25 %") **was wrong** and has been corrected in `docs/FACE_TEST_MEDIA_REQUIREMENTS.md`. Impostor face pairs are not independent trials: pairs of the same two people share them, pairs sharing one person are correlated through that person, and frames of one clip are near duplicates. The independent units are **identities**.

`scripts/face/validation/stat_bounds.py`, used by `retrieval_eval.py`, now reports (a) the identity **subset bootstrap** interval for FMR and FNMR at the dev-chosen threshold, (b) the naive Wilson interval only next to it, (c) the design effect and effective number of independent pairs, (d) when no false match is seen, zero-failure bounds under three units (face pairs - not to be quoted; identity pairs - optimistic; disjoint identity pairs - conservative), (e) the 1:N consequence, (f) a stability warning when the dev threshold rests on fewer than ten exceedances. `manifest_check.py` additionally requires that dev and eval share no source image and recommends different advertisements.

Coverage study on synthetic embeddings (a statement about the method, not about faces; `scripts/face/validation/stat_bound_study.py`, results in `docs/test_results/face_stat_bounds_study.json`; 5 frames per person, true rate 2 %):

| eval identities | face pairs | naive 95 % interval covers the truth | identity bootstrap covers | median design effect |
|---|---|---|---|---|
| 10 | 1,125 | 80 % (grouped population 73 %) | 98 % (97 %) | 5.4 (5.8) |
| 25 | 7,500 | 79 % (64 %) | 99 % (96 %) | 6.2 (8.3) |
| 60 | 44,250 | 84 % (47 %) | 100 % (97 %) | 6.7 (12.6) |

The naive interval is overconfident and **gets worse with more frames or people** when people form groups (look-alikes, shared demographics); the bootstrap holds. At a true rate of 0.2 % with only 10 identities the bootstrap itself undercovers (88 %, 83 %) because there are too few events: that is why zero-failure bounds are reported then. In these two synthetic models the old "zero false matches -> FMR < 3/N" claim was not falsified at 0.2 %; with real, heavy-tailed look-alike structure it can be, and ten people cannot exclude it.

What a dataset can demonstrate (95 %, zero false matches observed):

| claim | identities needed (identity-pair basis) | (disjoint-pair, conservative) |
|---|---|---|
| FMR < 5 % | 12 | 118 |
| FMR < 1 % | 25 | 598 |
| FMR < 0.1 % | 78 | 5,990 |
| FMR < 0.01 % | 246 | 59,912 |

With the minimum dataset (10 eval identities) the honest statement is an FMR upper bound of about 6.4 % (identity-pair basis) or 45 % (disjoint pairs), **not 0.25 %**. The minimum dataset supports a *feasibility* statement and ranked-retrieval results only.

**1:N search.** A search compares a probe with every indexed face: the chance of at least one false match is about 1-(1-FMR)^G. At G = 20,000 and a pair FMR of 1e-3 that is practically certain (about 20 false matches per query); even 1e-5 gives 18 %. A pair-level threshold therefore cannot make the result "safe"; the product stays "ranked candidates for human review, similarity shown, no identity assertion", and rank-1 / rank-5 on disjoint evaluation people with their intervals is the metric to report.

**Dev / eval.** Identities and source images are disjoint (enforced), advertisements preferably disjoint; the threshold comes from dev only; the eval interval does not include the extra uncertainty of the dev threshold estimate, which is why the exceedance count is reported.

## 9. Model governance

Unchanged: `docs/FACE_MODELS_COMPLIANCE.md` stays the evidence record; neither SFace nor the shipped RetinaFace weights are approved for new real-face evaluation or commercial use; the real SFace weights are not converted. The interface stays replaceable: detector, aligner and embedder are interfaces; a model's identity (names, versions, hashes, detector mode, preprocessing, dimension) is a separate embedding space with its own progress; a different embedder of another dimension coexists and searches stay within a compatible space; withdrawing a model is `delete_model` (rows, vectors, crops, progress; tested together with a differently-licensed replacement that stays untouched) followed by the deferred or explicit vacuum.

## 10. Performance considerations

* **Under concurrency (host, synthetic, mock backend; `tests/api/vm_faces_lifecycle_stress.py`, 20 s, 4 searching / detecting / listing clients + a reindexing backfill loop + a purge loop (dry run then real purge, about 6 per second) + housekeeping vacuuming whenever 1 % of the pages were free).** Three consecutive runs: no 5xx and no transport error, every purge `complete` and verified, the never-purged sessions kept exactly their faces, sessions tombstoned at the end stayed empty after backfill and reindex, the deferred VACUUM ran from housekeeping, `integrity_check` ok, no orphan vector rows, every crop file has a row and the other way round, no database error in the log. Search latency on loopback with the host disk: idle p50 1.6-1.9 ms (p95 1.8-2.8); while purges, backfills and VACUUMs ran p50 1.8-1.9 ms, p95 3.1-3.8 ms, worst 8.6-17.0 ms; a real purge call p50 16 ms, max 25 ms. The library test with three searcher threads, an indexing thread, nine purges, forced VACUUMs and a journal found after a simulated restart also stays consistent (no failed write, no failed search, 0 residue of the purged session). **These are host timings; the XT5 SD-card timings (orders of magnitude slower) are in `docs/FACE_XT5_VERIFICATION.md`.** The stress run found one defect, fixed: when a purge committed while the indexer was analysing a frame of that session, the indexer counted the (intended) refusal as a database error and a failed frame; it is now counted as `frames_suppressed`.
* Purge cost grows with the session's rows (one delete per row inside one transaction) and secure-delete page overwrites; numbers in section 5. It runs on the request thread under the face index mutex: the indexer and searches wait for it. Run session purges outside peak indexing, or accept the delay shown.
* The PoP step takes the PoP store mutex for its statements; unlinking happens after the commit.
* No VACUUM per purge; deferred and thresholded.
* The journal fsyncs (two) and the audit fsyncs (about 4 lines) add a few milliseconds on flash; **SD timings are not measured** (host disk only).

## 11. Remaining decisions and approvals before any hardware evaluation

0. **The administrator credential**: who holds the token, how it is provisioned (`dashboard.vm_admin_token` on the proxy, its SHA-256 in `visual_memory.faces.purge.admin_token_sha256`), how it is rotated, and over which transport it may be used (plain HTTP today: isolated network or SSH tunnel only).
1. Legal / data-governance decision on SFace and the shipped RetinaFace weights (unchanged).
2. The approved dataset, consent basis and retention; the **PoP owner's approved minimum retention** for history and checkpoint evidence (this design only encodes the gate; defaults are 0 with approval required).
3. Whether `secure_delete` should be enabled for `pop.db` / `objects.db` (needs a demonstrated requirement and an SD performance test), and whether `objects.db` person-class crops and regions need a session purge.
4. Whether to add per-session crypto-shredding (key store, crypto library, faces.db v3) - required before production use of face data.
5. Backup policy: exclude face data from backups or apply the same retention; the existing host copies of XT5 databases (section 1 row 14) need a decision.
6. Housekeeping thresholds (vacuum ratio, interval) and `max_observation_age_hours` for the evaluation run.
7. Per-device measurements: purge / VACUUM time and card writes on the XT5 SD (separate approval; nothing was run there).
8. Pre-registered decision criteria and the reporting rule of section 8 (interval to quote, rank metrics, no production threshold).
9. Deployment: build, install, reboot, configuration and the first purge on a player each need their own approval.
