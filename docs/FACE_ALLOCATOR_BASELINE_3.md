# Allocator engineering baseline 3: acceptance (frozen 2026-11-26)

Approved by the owner on 2026-11-26. This freezes what is **installed and tested on the dev XT5**. It does not approve real face recognition. Face Search is unchanged from mock baseline 2 (`docs/FACE_SEARCH_MOCK_BASELINE_2.md`): mock backend, `synth-` scope, `allow_real_biometrics=false`. Nothing was installed, rebooted, restarted or changed for this promotion.

## 1. Identity

| item | value |
|---|---|
| Package | `argus-ext-1795702389.zip`, 74,676,460 bytes, SHA-256 `b928209e3dc1efe102ebf71bdd73be647db79bad4fc6f3fb709d672d29c9edd4` (verified on the host and on the card before the install) |
| `RK3588/vm_api_server` | aarch64, SHA-256 `3cb280082f3c336b6365c0579dc0ee81db0bc097a112833ec606ac2c512839f4`; `ENABLE_FACE_MODELS=OFF`, `ENABLE_TEST_BACKENDS=OFF` |
| Reviewed installer | `install-on-player-reviewed.sh`, SHA-256 `78c3df8c84dfbc0c3e547c6a669c898a449c1b332778dcf36953eb106184d9a7` (no deletion of older packages) |
| Difference from mock baseline 2 | only `RK3588/vm_api_server` and `manifest.json` (224 files each; `candidate_alloc_20261126/package_files_diff.txt`). Source delta: `src/tools/vm_api_server.cpp` (allocator tuning `M_MMAP_THRESHOLD` 512 KiB, `M_TRIM_THRESHOLD` 1 MiB, `M_ARENA_MAX` 8; skipped per setting when `MALLOC_*` / `glibc.malloc.*` is set by the operator; `--no-malloc-tune`; `process_malloc` block in `/api/vm/status`) and `src/tools/face_models_rknn.cpp` (model buffer freed after `rknn_init`; not compiled into this package) |
| Active config | file SHA-256 `2a03d0f03206eca93192661fd5bc5526414fcde0726ac4b0c6266a3cd76b4c3c`, unchanged by the install and re-checked after the A/B (via the DWS file API) |
| Source | uncommitted tree (not a git checkout); snapshot `hw_validation_20261123_face/candidate_alloc_20261126/source_snapshot_candidate.tar.gz` |
| Frozen record | `hw_validation_20261123_face/baseline_frozen_allocator_20261126/` (package, installer, sums, diffs, config, docs, A/B analysis, `MANIFEST.sha256`) |
| Installed state | running on the dev XT5 since 2026-11-26 (one install reboot). The currently running `vm_api_server` is a manual tuned launch (arm T2, port 20310 launch line in `alloc_ab/restart_T2.cmd`); a reboot returns to the boot launch, which behaves as arm R (tuned, see section 3) |

## 2. Rollback (preserved, none deleted)

* **Primary rollback:** mock Face Search baseline 2, `argus-ext-1795607988.zip`, SHA-256 `4f24dc815e78588f7a6215b8ef623af84d13dac91cdf805c076886576a8793cc`, 74,672,667 bytes; byte-verified copy on the card `rollback/argus-ext-1795607988.zip.rollback-copy` (SHA verified in the root shell before the install; listing and size re-checked afterwards through DWS; not re-hashed since, needs a root-shell descent). Snapshot `baseline_frozen_20261125/`, installer `e9e4de1c…0eae`.
* Older: `argus-ext-1795532460.zip` (`67494349…bd6a`), frozen `argus-ext-1795470933.zip` (`f753b90c…fd80`), `argus-ext-1795454131.zip`.
* Backups on the card, never overwritten: `configs/argus-config.json.pre-alloc`, `rollback/faces.db.pre-alloc`, `rollback/pop.db.pre-alloc`, `rollback/objects.db.pre-alloc`.
* Rollback procedure: `candidate_alloc_20261126/FACE_P1_CANDIDATE_PACKAGE.md` section 5 (root-shell descent, previously reviewed installer for baseline 2, one reboot; DBs restored only if an integrity check fails).

## 3. Test results (XT5, 2026-11-26; full record `FACE_P1_XT5_ALLOCATOR_AB_RESULTS.md`, evidence `alloc_ab/`, MANIFEST.sha256)

Design: boot tuned arm R, then alternating service-restarted arms N1 T1 N2 T2 (clean allocator environment) plus two operator-override arms PA (`MALLOC_ARENA_MAX=2`) and PG (`GLIBC_TUNABLES=glibc.malloc.arena_max=3`); 6 service restarts + 1 install reboot.

| measure | result |
|---|---|
| RSS median (sustained, 12 min) | untuned 150.3 / 149.3 MB, tuned 81.2 / 79.4 MB, boot tuned 75.3 MB: **about -48%** |
| Peak RSS (HWM) | untuned 163 / 157 MB, tuned 95 / 92 MB: about -43% |
| Anonymous memory / arenas | -65%; 13-14 arenas (116-122 MB) -> 6-7 (19-30 MB) |
| Boot vs restarted, tuned | -7% to -8% (criterion < 15%): passed |
| Latency / throughput | all-request p95 tuned/untuned 0.986 (CI 0.94-1.04); Object Search p95 0.955 (CI 0.88-1.07), p99 1.11 (CI 0.77-1.40); ~8.7 req/s in every arm; A/A spread 5.7%: no regression beyond spread |
| Cost | about 8x minor page faults; +3 points of one core; host CPU busy identical |
| Argus / Weston | Argus min 28 fps (p5 29); Weston 4.0-5.0 fps; SD writes 0.16-0.17 MB/s |
| Face Search | 0 errors, mock, scope `synth-` |
| Override precedence (glibc 2.31) | verified for `MALLOC_ARENA_MAX` and `GLIBC_TUNABLES` (reported operator / not applied; arenas within limits) |
| `process_malloc` | only setting names, flags and byte counts; no environment values |
| DB integrity | `integrity_check` ok on faces/pop/objects copies |

## 4. PoP result and acceptance waiver

**Proof of Play is NOT a strict PASS.** 124 of 128 synthetic sessions reached 3/3 checkpoints (127 of 128 corroborated); the protocol criterion "every session 3/3" is **not met**. The owner explicitly waived it for this allocator baseline promotion only, on 2026-11-26.

Recorded attribution (no demonstrated causal relationship to allocator tuning; tuned arms 3 of 80, untuned 1 of 48; the last 10 sessions of every arm and all 24 of the final tuned arm T2 were 3/3):
* R #1 (0/3): start-up display-capture warm-up (display idle until 1 s before), with cold-cache API stalls.
* R #2 (1/3): SD-card contention during the cold-cache search stall (all API calls 9-18 s, ~1.6 GB read, SQLITE_BUSY at 14:53:05 UTC).
* R #19 (2/3, 7 s stall) and N2 #12 (1/3, 13 s stall, untuned arm): **two unidentified server-wide stalls** (every request class stalls and ends together; SD reads flat; mechanism not found).

## 5. Findings recorded with this baseline

1. **Root-shell environment.** The telnet root shell used for manual launches exports `MALLOC_MMAP_THRESHOLD_=131072`; boot-launched processes do not. This fixed threshold disables glibc's dynamic mmap-threshold ratchet, so **all earlier service-restarted measurements (58-83 MB in the 24/25 Nov validations, and arm PA/PG's inherited setting) were not equivalent to a boot launch**; with the variable removed, an untuned restart reproduces the boot process (150-167 MB). This resolved P1 (not a leak). Operational rule: unset `MALLOC_*` and `GLIBC_TUNABLES` before any manual launch of `vm_api_server`, or the result is not comparable to boot.
2. **`database_failures`** (camera store) is **one cumulative counter of the Argus process** (reset by reboot), not per arm and not per `vm_api_server` process: 4 before the install (previous process, last 11:14:57 UTC); 6 by the end of arm R (last 14:53:05 UTC) and unchanged through T2; 7 at 16:49:57 UTC (55 s after the T2 workload ended, during the read-only DB copy pull). All `SQLITE_BUSY` at `insert.step`; `jpeg_write_failures` 0.
3. Cold-cache search stall (first search after boot reads ~363 MB): pre-existing, independent of the allocator, tracked as T-3.

## 6. Tracked issues (separate from this baseline; none resolved here)

| id | issue | state |
|---|---|---|
| T-1 | Unidentified server-wide API/PoP stalls (R #19 7 s, N2 #12 13 s; all request classes stall together, SD reads flat) | open, no mechanism found; needs server-side lock/phase timing |
| T-2 | Camera-store `SQLITE_BUSY` (`database_failures`, Argus writer vs readers; journal_mode DELETE unchanged by instruction) | open, monitored, count is cumulative per Argus process |
| T-3 | Object/upload search cold-cache blocking (store mutex held during ~363 MB scan) | investigated (`FACE_P2_COLD_CACHE_SEARCH_INVESTIGATION.md`); change design in `FACE_P2_SEARCH_READ_CONNECTION_DESIGN.md` (planning only, not approved) |

## 7. Not done / not approved
Real models, model conversion, real biometric inference, USB-camera face indexing, purge, SQLite durability changes, commit or push. The model-licensing and evaluation-media gates in `FACE_SEARCH_MOCK_BASELINE_2.md` section 5-6 are unchanged (free-POC shortlist: `FACE_MODEL_FREE_POC_SHORTLIST.md`; nothing sent).
