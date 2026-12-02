# Candidate package `argus-ext-1795702389.zip` (allocator tuning): prepared, NOT installed (2026-11-26)

Nothing was installed, copied to, rebooted or changed on the XT5. The frozen mock baseline 2 (`argus-ext-1795607988.zip`, SHA-256 `4f24dc81…793cc`) and its snapshot `hw_validation_20261123_face/baseline_frozen_20261125/` are untouched. Evidence: `hw_validation_20261123_face/candidate_alloc_20261126/`.

## 1. Identity
| item | value |
|---|---|
| package | `argus-ext-1795702389.zip`, 74,676,460 bytes, SHA-256 **`b928209e3dc1efe102ebf71bdd73be647db79bad4fc6f3fb709d672d29c9edd4`** (host copies: `stage_alloc_20261126/`, `candidate_alloc_20261126/`) |
| `RK3588/vm_api_server` | aarch64, SHA-256 `3cb280082f3c336b6365c0579dc0ee81db0bc097a112833ec606ac2c512839f4`; built in `build_xt5_alloc/` with `ENABLE_FACE_MODELS=OFF`, `ENABLE_TEST_BACKENDS=OFF` (0 `RknnRetinaRunner`/`RknnSFaceRunner`/`fake-real` strings) |
| reviewed installer | `install-on-player-reviewed.sh`, SHA-256 `78c3df8c84dfbc0c3e547c6a669c898a449c1b332778dcf36953eb106184d9a7`: the generated installer with the `rm -f` pruning of older zips removed (nothing is deleted); stops the running service, unzips, runs `ext_npu_argus_install-lvm.sh`, **reboots** |
| source | uncommitted tree; `source_snapshot_candidate.tar.gz`; the only compiled-source difference from the frozen baseline snapshot is `src/tools/vm_api_server.cpp` (`vm_api_server_cpp_vs_baseline.diff`, 75 lines): allocator tuning + `process_malloc` status block + `--no-malloc-tune` |

## 2. Content comparison with the baseline package (224 files each, extracted squashfs, per-file SHA-256: `package_files_diff.txt`)
* **Exactly two files differ:** `manifest.json` (build timestamp) and `RK3588/vm_api_server`. The installer differs only in the generated size/hash lines.
* Identical: Argus `attention_demo` (`6512e73d…`), `dashboard-server`, dashboard files, `argus_display_bridge` (`601bbb8d…1a31b`, present), `RK3588/model/RetinaFace.rknn` (`151a1df8…90bb41f`, the pre-existing shipped detector, never loaded by Face Search while the mock backend is active), `yolox_s.rknn`, the MobileNet embedder, libraries, `bsext_init`, configs. No SFace or other face model; no real-model runner code.
* Preserved: Argus, the display bridge, Object Search, Proof of Play (same binaries/code except the changes above). Face Search stays `mock`, `allow_real_biometrics=false`, scope `synth-`; the config file on the card is not touched by the package (`2a03d0f0…` before and after).

## 3. Behaviour change
`vm_api_server` sets `M_MMAP_THRESHOLD` 512 KiB, `M_TRIM_THRESHOLD` 1 MiB, `M_ARENA_MAX` 8 at the start of `main()` (each skipped when the operator set `MALLOC_*` or `GLIBC_TUNABLES`; `--no-malloc-tune` skips all; results logged to stderr) and reports `process_malloc` in `/api/vm/status` (`tuning`, `settings[{name,candidate_value,source,applied}]`, `heap_in_use_bytes`, `heap_free_bytes`, `heap_arena_bytes`, `mmapped_bytes`, `trimmable_top_bytes`). Host checks: `test_results/` (faces API 0 failures, PoP API 0 failed, objects-auto API all passed, mixed workload benchmark, allocator micro-benchmark, precedence and status-report checks). Host results are not predictions for the 8-core device.

## 4. Deployment instructions (for use only after separate written approval; nothing here was run)
1. **Verify** SHA-256 `b928209e…9edd4` on the host and again on the card after copying (`/storage/sd/argus-ext-1795702389.zip`), and the installer hash; confirm the card still has `argus-ext-1795607988.zip` (+ `rollback/argus-ext-1795532460.zip.rollback-copy`) and the frozen `argus-ext-1795470933.zip`.
2. **Back up under new, non-overwriting names:** `configs/argus-config.json.pre-alloc`, `rollback/{faces,pop,objects}.db.pre-alloc` (and `visual_memory.db` copy if size allows), copy `argus-ext-1795607988.zip` to `rollback/argus-ext-1795607988.zip.rollback-copy` (verify hash). Record the baseline `/api/vm/status`, `/api/vm/faces/status`, `/api/pop/system`, `/api/display/status`.
3. **Install:** `scp` the zip and `install-on-player-reviewed.sh` to `/storage/sd/`; root-shell descent (`bsdrive.py descend-run`); `sh /storage/sd/install-on-player-reviewed.sh` (ends in one `reboot`). If `umount: Device or resource busy` stops it before any removal, retry after a holder scan (as on 24/25 Nov); the single reboot budget is not exceeded by a retry that never reached the removal step.
4. **Post-install checks** (read-only): API up; capture fps ~29; `errors []`; bridge running; PoP and Object Search answer; config sha unchanged; `faces` status `backend mock`, `halted false`, `allow_real_biometrics false`, scope `["synth-"]`; `process_malloc.tuning "tuned"` with three `applied true` settings.
5. Then run the allocator A/B protocol (`docs/FACE_P1_XT5_ALLOCATOR_AB_PROTOCOL.md`) only if separately approved.

## 5. Rollback
* **Trigger (any):** Argus fps < 27 sustained, errors, a database integrity failure, Proof of Play regression, a material Object Search regression, `process_malloc` missing or wrong, or your instruction.
* **Procedure:** root-shell descent; run the previously reviewed installer for `argus-ext-1795607988.zip` (`install-on-player-reviewed.sh` of `candidate_floor_jump_20261125/`, SHA-256 `e9e4de1c…0eae`, whose zip is still on the card); one reboot; restore the config only if it was changed (`configs/argus-config.json.pre-alloc`); databases are restored from the `*.pre-alloc` copies only if an integrity check fails (the package itself changes no schema). Confirm hash `4f24dc81…793cc` is what runs.
* Further fallbacks on the card/host: `argus-ext-1795532460.zip` (`67494349…89bd6a`), frozen baseline `argus-ext-1795470933.zip` (`f753b90c…fd80`).
