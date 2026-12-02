# Face data lifecycle: first verification on the dev player (2026-11-23)

Player: dev unit 192.168.0.165 (BrightSignOS 9.1.139-debug). Synthetic data and the **mock** face backend only. No real face, no real model, `allow_real_biometrics` untouched (false), audience camera never used, SFace/RetinaFace face weights not packaged or converted. Evidence directory (outside Git): `/home/sree/bs/sqlite_argus/hw_validation_20261123_face/`.

## What was installed

* Package `argus-ext-1795435307.zip` (sha256 `d16b7336...c4083`), built from the working tree (HEAD `b9e61f4` + the uncommitted Face Search work) with `ENABLE_VISUAL_MEMORY=ON ENABLE_VISUAL_EMBEDDINGS=ON`, face RKNN runners OFF. Contains the face library, `/api/vm/faces/*` and `faces.js`, the admin-credential boundary in `vm_api_server` and `dashboard-server`.
* **It replaced a different package that was already on the player: `argus-ext-1795014292.zip` (sha256 `e5f6a0c6...cb68`, built 18 Nov 15:04, 193 MB squashfs, including `model/rfdetr/*` and `model/rfdetr_finetuned/*`)**, which this project did not build and which was not recorded in the earlier notes. Its rfdetr models are therefore no longer in the extension volume (the active config uses retinaface + yolox, which are present). Rollback: the old zip is byte-identical on the card at `/storage/sd/rollback/argus-ext-1795014292.zip` and on the host at `hw_validation_20261123_face/rollback_installed/`; re-install it with the same procedure. The old `/storage/sd/argus-ext-*.zip` pruning was changed to *move* into `/storage/sd/rollback`.
* Active `argus-config.json` untouched (a copy is in `player_backup/`); faces stay **disabled** on the production instance (`/api/vm/faces/status`: `enabled:false, backend:none`). One software restart and the install reboot; no database migration (faces.db is only created when faces are enabled; objects.db and pop.db were **not migrated** (schema versions unchanged: objects 3, pop 2) but are written by normal production operation, e.g. `pop-grpc-demo/pop.db` was modified at 14:42 on 23 Nov; production status after the restart: `errors: []`, 29 fps). **Regression found afterwards: this package omits `argus_display_bridge` and the RF-DETR files; see `docs/FACE_XT5_FOLLOWUP_ASSESSMENT.md`.**

## How it was tested (isolated, never against the production stores)

A second `vm_api_server` (mock provider, mock face backend, own config, own store under `/storage/sd/face-xt5-test/`, port 20473 on loopback, a `socat` relay on 20472) and the aarch64 `vm_face_lifecycle` tool (copied to the tmpfs `/usr/local`, because the SD card is mounted `noexec`). Everything under `face-xt5-test` was deleted afterwards; the production server was never stopped.

## Results (XT5 SD card; host numbers in brackets)

| test | result |
|---|---|
| Concurrent search / detect / list / backfill / purge / housekeeping VACUUM, 25 s, over the LAN (`tests/api/vm_faces_lifecycle_stress.py --remote`) | **all 9 checks PASS**: no 5xx, every purge `complete` and verified, tombstoned sessions stayed empty, other sessions intact, deferred VACUUM ran, no indexer / database error |
| Search latency (LAN + relay, so includes about 15-19 ms of network) | idle p50 19.1 ms; during purge + backfill + VACUUM p50 15.1 ms, **p95 64 ms, worst 3,977 ms** [host loopback: 1.7 / 7.7 / 18 ms] |
| Real purge call under that load | p50 30 ms, **max 5,602 ms** [host 16 / 26 ms]. The test lowers the housekeeping VACUUM threshold to 1 % free / 1 s, i.e. a VACUUM almost every second, which is not the product setting (25 % free, 4 MB, hourly) |
| 20,000-face `faces.db` (21.7 MB) with 20,000 crop files, built through the product `FaceIndex` code | **2,566 s** (128 ms per face including its crop file and commit) |
| Purge of one 2,000-face session with its 2,000 crop files (`SessionPurger`, journaled) | **43.05 s** [host 165 ms]; dry-run 35 ms; `state: complete`, `crop_files_unlinked 2000`, `pop_files_unlinked 0`; verification ok |
| Active database after the purge (pulled copy, `purge_verify.py`) | **PASS**: 0 rows, 0 progress rows, 0 of the 2,000 deleted-vector fingerprints in the file; `integrity_check` ok; 18,000 faces remain |
| Forced VACUUM of that file | **28.6 s** [host 118 ms]; 21.68 MB -> 18.99 MB |
| **Raw scan of the whole 15.9 GB SD partition for the 2,000 purged vectors, after the purge** (`scan.js`, 1,196 s) | **8,205 copies found, all 2,000 distinct vectors still present on the card**, although the active database is clean |

The `bytes_written` counter of the tool reads 0 on the player (`/proc/self/io` is not usable there); the byte figures from the host remain the only ones.

## What this changes

1. **The SD card is VFAT (`noexec,nosuid,nodev`, no permissions, no encryption).** Deleting a file, or SQLite unlinking its rollback journal, removes the directory entry only: the clusters keep their content until reused. `secure_delete` keeps the *live database file* clean (verified) but cannot reach the deleted journals, the deleted crop JPEGs, the earlier crops-and-vectors copies that FAT left behind. **After a purge the data is not recoverable through the application, the API or the database file, but it is still recoverable from the raw card** (here: every purged vector). The earlier statement "flash remanence is a limit" is now a measured fact for this player. Honest deletion of face data on this hardware needs either per-session encryption with key destruction (crypto-shredding, approval item 6) or a card-level erase; neither exists today. Do not describe the purge as secure erasure.
2. **Timings are two to three orders of magnitude slower than on the host.** A session purge or a VACUUM takes tens of seconds, during which the face index mutex is held (searches and indexing wait: observed stalls of 4-5.6 s). VACUUM must stay deferred and rare, and a session purge should be run outside indexing; `maybe_vacuum` defaults (25 % / 4 MB / hourly) were not exercised on the card under traffic, only the aggressive test setting was.
3. Indexing with crops costs about 128 ms per face on this card (fixture build). `live_scan` of real display frames was not enabled and was not measured.

## Not done

Production faces were not enabled (no real display frames were processed); the dashboard UI was not exercised on the player; the host copy of the stress test was re-run after the change (PASS) but the full regression was not repeated; no real model, no camera, no commit or push.

## Mistake made during the test (corrected)

An `scp -r` of the fixture to `/storage/sd/` wrote its `pop` folder into the production event folder `/storage/sd/pop/` (a `pop.db` identical to my fixture and a `pop/` subfolder), plus `cfg.json`, `events.jsonl` and `jobs/` at the card root. I removed exactly those files (the fixture `pop.db` was verified by hash first; production `events.jsonl`, `jobs`, `done`, `enabled`, `shots` were not touched). I could not prove whether a `pop.db` already existed at `/storage/sd/pop/pop.db` before the copy; nothing in the configuration, the backups or the notes refers to one (the production PoP store is `/storage/sd/pop-grpc-demo/pop.db`), and the production services reported no errors afterwards.
