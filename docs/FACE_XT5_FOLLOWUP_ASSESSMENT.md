# XT5 follow-up assessment (2026-11-23): package regression, production files, SD performance, deletion, next experiment

Non-destructive. Nothing was installed, restored, rebooted, deleted or changed on the player. Player access was limited to read-only HTTP GETs (status, listings, one config download). Package comparison was done on host copies. Evidence: `hw_validation_20261123_face/`.

## 1. Package regression: `argus-ext-1795014292.zip` (previous) vs `argus-ext-1795435307.zip` (installed)

**Rollback package:** SHA-256 `e5f6a0c6...cb68` (matches the recorded value); `unzip -t` clean; squashfs unpacks; the player-side copy `/storage/sd/rollback/argus-ext-1795014292.zip` was compared byte for byte with it during the install. Installed package SHA-256 `d16b7336...c4083`, also `unzip -t` clean.

**Provenance.** The previous package was built 18 Nov from commit `9e489b4`, which is not in this repository. It comes from a separate RF-DETR workstream (`/home/sree/bs/roboflow/roboflow-poc/rfdetr_port/`, patch `feature-rfdetr-roboflow-xt5-poc_vs_b9e61f4.patch`, i.e. HEAD `b9e61f4` plus RF-DETR). The card also holds that workstream's other material (`argus_rfdetr_ab/`, `argus-rfdetr-ab-testkit-v3.zip`, rtsp-watcher extensions of 19 Nov). The dev player is shared. I did not establish who owned the installed package before replacing it; my notes were stale.

**Content differences (229 vs 231 files; 200 identical).**

| | previous | installed |
|---|---|---|
| `RK3588/argus_display_bridge` (10.5 MB, gRPC bridge to the OS rendered-frame service) | present | **missing** |
| `model/rfdetr/*`, `model/rfdetr_finetuned/*` (backbone.rknn 56 MB x2, detection.onnx) | present | missing |
| `lib/libonnxruntime.so(.1.17.3)`; `attention_demo` links it | present | missing (attention_demo rebuilt without RF-DETR, 27.4 -> 26.3 MB) |
| `configs/config-rfdetr-file.json`, `config-rfdetr-finetuned-file.json` | present | missing |
| Face Search: `/api/vm/faces/*`, `faces.js`, purge + admin-token boundary in `vm_api_server` / `dashboard-server` | absent | present |
| `RK3568/` and `RK3576/` model dirs, manifest entries for LS5 / XS6 | absent | present |
| `vm_api_server` 25.0 -> 30.0 MB, dashboard `vm.js`, `vm.css`, `objects.js`, `index.html`, `manifest.json` (commit `9e489b4` -> `b9e61f4`) | | changed |
| `bsext_init`, other configs, `yolox_s.rknn`, `RetinaFace.rknn`, `visual_memory/` models, 200 other files | identical | identical |
| `argus-exporter`, `bin/mosquitto` (both 2.0.18), `dashboard-server`, `vm_embed_demo`, and 10 libs with unchanged size but a different hash (differ in about 27 bytes in the one I diffed; cause unverified) | | rebuilt |

**Findings.**
1. **Observed regression: the display bridge is missing.** The active config has `visual_memory.display.enabled: true`, `manage_bridge: true`, `pop.capture_backend: resilience_grpc`. `GET /api/display/status` now reports `bridge.binary_present: false, running: false, rpc_errors: 4, capture_available: false`. Rendered-frame capture for Proof of Play evidence, display preview and display-frame object search cannot work. The cause is mine: `package` only includes the bridge when `ARGUS_DISPLAY_BRIDGE` is set or a prebuilt copy sits next to the build, and it skips silently otherwise (`package:310`; the build log shows no bridge line). **Not yet harmful in practice:** no Proof of Play capture has run since the install (newest stored display frame is 18 Nov 16:00; `events_ingested` 0). It will fail on the next session.
2. **RF-DETR is unavailable.** The active config does not use it (no `detector` key), so production is unaffected today. Any RF-DETR A/B config now has no models or ONNX runtime, and the new `attention_demo` has no `detector` handling; whether it ignores the key silently and falls back to YOLOX was not tested.
3. The previous package has **no Face Search code**. Restoring it loses nothing that is enabled on the player.
4. The bridge binary is identical (SHA-256 `601bbb8d...1a31b`) in the previous package, the 9 Nov package and the RF-DETR tree, so it could be repackaged without a rebuild.

**Recommendation: restore `argus-ext-1795014292.zip` at the next approved window.** It re-adds the bridge and RF-DETR, and nothing is lost: faces are disabled on the player and their XT5 lifecycle tests are finished. Conditions: separate approval (it needs the install procedure and a reboot); ask the owner of the RF-DETR / rtsp-watcher work first; re-take a config hash beforehand; afterwards check `GET /api/display/status` (`binary_present: true`), extension size about 192 MB, `/api/vm/status` `errors: []`. Alternative if the face code must stay on the player: repackage this tree with `ARGUS_DISPLAY_BRIDGE` set (no recompile, another reboot); that still loses RF-DETR, which needs a merge of the two branches. Neither is done.

**Fix needed in the packaging:** `package` must fail, not skip, when the active configuration needs the bridge, and a manifest diff against the installed package must be a pre-install gate (the comparison above is the template).

## 2. Production filesystem integrity

**What happened.** `scp -r` of a fixture to `/storage/sd/` merged its `pop` folder into the existing production folder `/storage/sd/pop/` (scp's own output: `setstat "/storage/sd/pop": Permission denied`), and put `cfg.json`, `events.jsonl` and `jobs/` at the card root. I deleted `pop/pop.db`, `pop/pop/`, `cfg.json`, `events.jsonl`, `jobs` through the DWS file API.

**Verified (from the pre-install listing I took and from live read-only listings).**
* The card-root listing taken before my copy (134 entries) contains **no** `cfg.json`, `events.jsonl` or `jobs`, so those three were mine and nothing of the production data was overwritten there. The only root-level changes now are the expected ones: `argus-ext-1795014292.zip` replaced by `argus-ext-1795435307.zip`, `install-on-player.sh` (1,268 -> 1,321 bytes), directory timestamps of `pop`, `pop-grpc-demo`, `rollback`, `visual-memory`. The original 1,268-byte script is still on the host (`hw_validation_20261109/install-on-player.sh` and the repo copy). The test directory `face-xt5-test` is gone.
* `/storage/sd/pop/` now holds exactly the documented layout: `done/` (136 entries), `enabled` (2 bytes, 6 Nov), `events.jsonl`, `jobs/` (empty), `shots/` (empty). `events.jsonl` is 153,001 bytes and was last written by the player's autorun (12:14, before my copy; my own `events.jsonl` went to the card root).
* The active `argus-config.json` on the card is **byte-identical** to the raw pre-install backup (SHA-256 `329c58ec...`; size 10,992, modified 19 Nov 10:26, same as before). The 10,374-byte file in `player_backup/` is only a reformatted copy.
* Schema-1 `visual-memory/pop.db` (90,112 bytes, 5 Nov 17:40) is unchanged. `pop-grpc-demo/pop.db` (schema 2, 683 events, 136 sessions) was modified at 14:42 today by the running service, not by my test (which only wrote under `face-xt5-test` and `/storage/sd/pop`); the exact write was not identified.

**Not verifiable.** No listing of the contents of `/storage/sd/pop/` exists from before my copy. If a `/storage/sd/pop/pop.db` or `/storage/sd/pop/pop/` had existed, `scp` would have overwritten it silently, and the hash match on what I deleted only proves the deleted file was mine. Evidence that none existed: the production PoP store is configured in `pop-grpc-demo`, the schema-1 store in `visual-memory`; every config since 9 Nov and the docs name no `pop.db` in `/storage/sd/pop`; the documented clean-up on 6 Nov left `{jobs,done,shots}`; the `pop` directory's modification time was 6 Nov 07:44 until my copy, so no direct child had been created or removed since then. This makes a lost file very unlikely but not impossible, and the loss could not be reconstructed from any backup. No further production file was touched in this review.

**Correction to my earlier report:** it said objects.db and pop.db were "untouched". They were not migrated, but both are written continuously by normal operation (corrected in `FACE_XT5_VERIFICATION.md`).

## 3. SD-card performance

**Setup facts.** `/dev/mmcblk1p1` on `/storage/sd`: `vfat rw,nosuid,nodev,noexec,noatime,shortname=mixed,utf8,errors=remount-ro` (no `sync`/`dirsync`). `faces.db` runs rollback-journal mode (default), `synchronous=FULL`, `secure_delete=ON`. Crops are one flat directory `face_crops/<id>.jpg`; each is written as tmp + rename without fsync. Each file costs about 3 directory slots (the 9,996 object crops make a 974,848-byte directory, 97 bytes per file).

**What a session purge does (code, not measured).** One `BEGIN IMMEDIATE`, one set-based `DELETE` (vectors cascade), progress delete, tombstone, one `COMMIT`; then 2,000 `remove()` plus 2,000 `exists()` calls, **all under the face-index mutex**. Around it: journal file written with tmp + fsync + rename + directory fsync, audit append with fsync, journal removal + directory fsync. About a dozen fsyncs in total.

**Measurements available.**

| fact | host | XT5 SD |
|---|---|---|
| purge, 2,000 faces + 2,000 crops (21.7 MB DB, interleaved synthetic sessions) | 165 ms, 34.6 MB written | 43,051 ms (261x) |
| VACUUM of the same file | 118 ms, 57.1 MB written | 28,585 ms (242x) |
| dry run (reads only) | | 35 ms |
| build of 20,000 faces, each its own commit + crop | | 2,566 s = 128 ms per face |
| stress, tiny fixture, VACUUM about every second | search p95 7.7, worst 18 ms | p95 64 ms, **worst 3,977 ms**; purge call p50 30, **max 5,602 ms** |

**Analysis.**
* The 128 ms per face is the best calibration of a durable commit on this card: one commit is two journal fsyncs plus a database fsync, so about 40 ms per fsync. A purge has about a dozen fsyncs, i.e. roughly 0.5 s. **Fsync latency is therefore not the 43 s.**
* Purge and VACUUM slow down by the same factor (about 250x), although VACUUM unlinks nothing. That points to **SQLite page I/O volume** as the common cause: 34.6 MB in 43 s is 0.8 MB/s, VACUUM's 57 MB in 28.6 s is 2.0 MB/s, both far below normal SD throughput, consistent with an SD card that is slow for 4 KB synchronous-style writes. The interleaved synthetic sessions make the purge touch almost every page (journal plus rewrite); real, time-contiguous sessions should write less (not measured).
* If the card sustains about 2 MB/s, the SQLite part of the purge is about 17 s and the **2,000 unlinks plus existence checks take the remaining roughly 26 s (13 ms each)**; at 1 MB/s the split flips (35 s vs 8 s). **The existing data cannot separate the two.** Plausible reasons unlinks are slow without `sync` mounts: FAT chain and directory updates queued behind the gigabytes-per-second page cache while writeback of the 34.6 MB is throttled on this slow card, and linear lookups in a 2 MB flat directory. These are hypotheses.
* **The 4-5.6 s stalls in the stress run are not explained by purge size** (that fixture had about 8 faces per session). They match chains of durable operations queued on the single mutex while housekeeping ran a VACUUM about every second (test setting), or a card-internal stall (garbage collection), which a host test cannot show. Search p95 stayed at 64 ms, so these are rare events.
* **Contention** from production writers (visual-memory frames about every 5 s into a 1.37 GB database, objects.db, PoP) was light and shared the same card; my own raw scan did not overlap the purge or the VACUUM (13:11-13:31 vs 13:04 and 13:31). Its effect was not measured.
* Not separable without new measurements (no further write-heavy benchmark was run, as instructed): the share of SQLite transaction vs unlinks vs fsync vs card behaviour.

**Measurements to ask for later (low write volume, on a dedicated card):** per-phase timers in the purge report (transaction ms, unlink ms, fsync count and ms); `/proc/diskstats` deltas; `strace -c -T` if available; card identity and cluster size (`/sys/block/mmcblk1/device`, `fsck.vfat -n -v`); the same purge on a different medium (the XT5's optional SSD, or an ext4 image) to separate filesystem from card.

**Recommended design (not implemented; feature work is stopped).**
1. *Asynchronous purge.* Synchronous part under 100 ms: write the existing journal, commit one tiny transaction that tombstones the session and marks its rows `purge_pending`, so searches and lists exclude them at once; return 202 with the operation id. A background worker deletes in chunks of about 25-50 faces per transaction, unlinks the chunk's crops after each commit, **releases the mutex between chunks**, then verifies. Progress via a status endpoint; resume after reboot from the existing journal.
2. *Do not hold one mutex for everything.* A separate read-only connection for searches (rollback-journal mode only blocks readers during the commit window; WAL is not recommended because its frames also keep copies).
3. *Maintenance scheduling.* VACUUM and retention pruning only when idle (no search for 60 s, no indexing backlog, no Proof of Play session), at most once a day, never as part of a purge. With encryption (section 4) VACUUM no longer has any confidentiality role.
4. *Fewer files.* Do not store crop files for display-sourced faces; the crop endpoint can render the box from the retained evidence frame on demand. Otherwise use one directory per session.

## 4. Secure deletion

**Result.** Application-level purge succeeded: rows, vectors and progress gone, tombstone set, `integrity_check` ok, active file has 0 of the 2,000 vector fingerprints, 18,000 other faces intact. **Raw-card sanitisation failed:** the scan of all 15.9 GB of `/dev/mmcblk1p1` (1,196 s, read-only) found **8,205 copies, all 2,000 purged vectors present**, about 4 copies each. This says nothing about the purge being faulty; it shows the card keeps deleted data. **No claim of secure erasure is made for any existing data.**

**Where the copies probably are (inferred; only 5 offsets were recorded, 17-51 MB into the partition, none mapped to a file).**
1. Deleted SQLite rollback journals. Every commit copies the original of each page it changes into `faces.db-journal`, then unlinks the file. During the build each new vector row rewrote a page that already held several earlier vectors (512-byte vectors, 4 KB pages), so earlier vectors were copied into journals repeatedly (20,000 commits). The purge's own journal holds the original of nearly every purged page. This fits about 4 copies per vector.
2. FAT does not reuse freed clusters soon: Linux FAT allocates forward from the last allocated cluster, so on a mostly empty 15.9 GB card old clusters survive until the allocator wraps around (expectation from the kernel design; not verified on this kernel).
3. The VACUUM (run after the scan) and its temporary files add further copies; they were not scanned.
4. Deleted crop JPEGs: not covered by the vector scan; the same FAT behaviour predicts they are recoverable (not measured).
5. Below the filesystem: the SD controller's wear levelling can keep older physical pages that a partition-level scan cannot see; the true number of copies can only be larger.

**Wider consequence (inference, not scanned).** Earlier clean-ups on this card were also deletions, including the documented removal of a 649-file test store that included 439 audience-camera frames (docs/VISUAL_MEMORY_PROOF_OF_PLAY.md). Those images may still be recoverable from the raw card. This should be treated as a data-governance finding for the dev player.

**To locate the copies** (needs a root shell, which stops the presentation and DWS, so it is a separate approval): read the boot sector and FAT (a few MB), classify the recorded offsets as free or allocated clusters and name the owning files. No write is involved.

**Proposal for future biometric data: encrypt before it reaches the card, with one key per session.**
* *Threat:* card imaging, FAT residue, copies in journals and backups. Not in scope: a compromised running application.
* *Keys:* a random 256-bit data key per session (DEK); DEKs stored wrapped by a device key (KEK). Row-level encryption of vectors (AES-256-GCM, `libcrypto.so.1.1` is already in the package) with the session's DEK, not whole-file encryption, so a single session can be shredded. Because the rows are ciphertext when written, **rollback journals, deleted pages, FAT residue and backups contain only ciphertext.**
* *Purge:* destroy the session's wrapped DEK (overwrite its fixed-size slot in place, fsync, read back). O(1), independent of card speed, and it makes every copy of that session unreadable, including backups and journals. Row deletion, unlinks and VACUUM become background hygiene.
* *Crops and source images:* encrypt per session with the same DEK (container or `.enc` files). Proof-of-Play evidence frames the faces were derived from need the same treatment, which depends on the PoP owner's retention rules (approval item 3).
* *Backups:* contain ciphertext only; the key slots are not backed up with them (or only under a separate key), so restoring a backup cannot bring a purged session back.
* *Search:* decrypt into RAM at load (20,000 vectors are 10 MB); zero buffers after use.
* *The open decision is where the KEK lives.* Overwriting a slot on FAT/flash is not guaranteed physical erasure either, so the KEK must be somewhere erasure is real: RAM only (re-provisioned at boot from a key service over TLS), or a hardware-protected store. **The BrightDeveloper documentation search returned nothing on secure key storage, encryption at rest, or a secure element on the XT5**, so availability is unverified; the options need confirming with BrightSign engineering. Periodic KEK rotation (re-wrap live DEKs, destroy the old KEK) limits flash remanence of old slots.
* *Schema:* `faces.db` v3 with a `key_id` per session. The current v2 plaintext format must not hold real face data.
* *Test of success for a future experiment:* after a crypto-shred, a raw scan for the **plaintext** fingerprints finds 0 hits anywhere on the card, because plaintext never reached it.

## 5. Final assessment

**Player now (read-only checks, 23 Nov afternoon).** Production running the installed package; `/api/vm/status` `errors: []`, capture 29 fps, ingest ok, `dropped_queue_full` 2 over the runtime, `database_failures` 0; objects index schema 3 with 9,996 regions; PoP adapter running (2 boots, 0 errors); faces disabled (`enabled: false, backend: none, allow_real_biometrics: false`); active config byte-identical to the backup. **Degraded: display bridge absent** (section 1).

**Regression risks.** Bridge absent (observed; fails at the next Proof of Play session or display preview); RF-DETR models, ONNX runtime and configs absent (another workstream's A/B setup would not run, silent fallback untested); several binaries rebuilt (mosquitto, exporter, attention_demo) and only validated by the production player running normally; the player is shared and I replaced a package whose owner I did not confirm.

**Unresolved production-data concerns.** (1) `/storage/sd/pop/pop.db`: probably did not exist, cannot be proved. (2) Residue of earlier deleted data on the card (section 4). (3) `install-on-player.sh` on the card replaced (original kept on the host). (4) The 14:42 write to `pop-grpc-demo/pop.db` is attributed to normal operation but not identified.

**Rollback decision.** Restore `argus-ext-1795014292.zip` (section 1), after approval and owner coordination.

**Requirements for the next controlled hardware experiment.**
1. Written approval, an owner for the player, and a reserved window; confirm nothing else is running on it.
2. Pre-flight inventory saved before touching anything: package name and hash, extension list, full card-root listing, config hash; a package manifest diff against the installed package as a gate; `package` failing when the bridge or models the config needs are missing.
3. A **dedicated test card (or second player)** for anything that purges, vacuums or scans raw devices. No raw scan on the production card (it needs the root shell and stops the presentation).
4. File transfers only to a directory created for the test, through a wrapper that refuses any destination outside it. Never `scp -r` into the card root.
5. Instrumentation from section 3 (phase timers, diskstats, card and filesystem identity) and a defined comparison medium.
6. Acceptance criteria written beforehand, for example: purge API returns in under 1 s; search p99 under a stated limit during background deletion; plaintext fingerprints absent from the raw card after crypto-shred.
7. Synthetic data and mock backend only until model licensing and approved media exist.
8. A verified rollback (package hash checked on the card), abort criteria, and an explicit list of allowed write paths.
9. Evidence: status snapshots and listing diffs before and after.
