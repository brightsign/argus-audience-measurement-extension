# Stage B XT5 real-face smoke-test package (candidate, host-tested only)

Status 2026-11-28: **built and host-tested. Not installed, not copied to the XT5, not executed.** Baseline 3 (`argus-ext-1795702389.zip`), the Stage A package `npu_smoke_20261127c` and the approved RKNN files are untouched. No face data exists yet and none was processed. Running it needs the separate approvals in section 8.

## 1. Identity

| item | value |
|---|---|
| Package | `npu_smoke_b_20261128a.tar.gz`, SHA-256 `559bd2c0940b5f105e75c564f9a1a6258b8d23377c27d66d447011af4b77ad04` (rebuilt twice: identical) |
| Standalone binary `face_npu_smoke` (aarch64, glibc ≤ 2.27, same NEEDED libraries as Stage A) | SHA-256 `bc900192b58e0ac3e3d39d11dfce4c8bfa82e0d1e9b0bf85a398120af6aaf6fd` |
| Package contents (`npu_smoke_b/`) | `face_npu_smoke`, `run_npu_realface.sh` (`dbf72903…12ec`), `npu_realface_manifest.TEMPLATE.json` (`77f2087d…c4f8`), `SHA256SUMS`. No models, no inputs, no face data, no media manifest. |
| Stage A (unchanged, still the only approved-and-run package) | `npu_smoke_20261127c.tar.gz` `8467a5fe…0f40`, binary `352cd72a…3427` (re-verified byte-identical in `stage_npu_smoke_20261127c/` after the Stage B build) |
| Models (not in the package, not modified) | YuNet RKNN `2cac533b048fb89201650bfd6d04d6358a54baa2c313a9c25b51f93147e5034d`; SFace RKNN `2843ded333362216ca244d386c9524cc56a0c19f56d82b3e095c75ff44c5b2a6`; ONNX sources YuNet `ebafce4e…22f0f0`, SFace `0ba9fbfa…4e79` |
| Build | cross-built with the existing SDK configuration (`ENABLE_FACE_MODELS=ON`, build dir in the session scratchpad); evidence in `/home/sree/bs/sqlite_argus/stage_b_20261128/` (`MANIFEST.sha256`, binary, package, source diff, Stage A source snapshot) |
| Source diff from Stage A | `stage_b_20261128/source_diff_stageA_to_stageB.patch` (289 lines): `face_npu_smoke.cpp`, `face_npu_smoke_synth.{h,cpp}`, `tests/CMakeLists.txt`. **Unchanged:** `face_npu_smoke_core`, `_guard`, `_rknn`, `run_npu_synthetic.sh`, `build_npu_smoke_package.sh`, the Stage A manifest template, the models and their preprocessing. New files: `run_npu_realface.sh`, `npu_realface_manifest.TEMPLATE.json`, `build_npu_realface_package.sh`, `libs/visual-memory/tests/test_face_npu_smoke_realface.cpp`, `scripts/face/compare_realface_dump.py` (+ test) |

Source of truth is the uncommitted tree (not a git checkout).

## 2. What the new mode is

`face_npu_smoke --realface R.json [--describe]` (new flag, mutually exclusive with `--synthetic`). It reuses the Stage A guarded inference unchanged (same `run_synthetic`, same safety guard, same NPU core 2, same runners, same preprocessing) and adds gates in front of it. `--synthetic` still accepts only `NPUSYN01` generated tensors; `--realface` accepts only `NPUFAC01` (the exact uint8 tensors written by `scripts/face/stage_b_host_run.py`); neither accepts the other's file.

Gate order, all before any model is read for `rknn_init` and before the 60 s baseline:

1. Manifest load. Refused (exit 2) unless **all three** approvals are complete (approver, reference, ISO date not in the future, no PENDING / UNSIGNED / REPLACE_ME / TODO / `__`): `model_approval` with scope **`xt5_realface_evaluation`** (the Stage A scope `xt5_smoke_test_standalone` does not cover real faces), `media_approval` with scope `xt5_realface_media`, `hardware_approval`.
2. Data paths (inputs, report, dump, media manifest) must be absolute, free of `..`, and under `/usr/local/` or `/tmp/` (RAM scratch: never the VFAT card, gone after a reboot, not encrypted memory). A path under `/storage/sd/` is allowed only with a complete `sd_storage_approval` (scope `realface_sd_storage`); anything else is refused.
3. Media manifest: SHA-256 must equal `media_manifest_sha256`; content must be an authorised `smoke_functional`, non-synthetic manifest: complete approval block, `encrypted_storage` true, non-empty named `access_list`, evaluation-only use, `delete_by` in the future, ≥ 2 pseudonymous adult participants with consent reference/date, none withdrawn, no name/email/phone field (exit 2).
4. Inputs: SHA-256 must equal `inputs_sha256`; `NPUFAC01` magic, counts 1..64 / 1..256 and exact file size (exit 4).
5. Both RKNN SHA-256 values (exit 3). Then umask 077, 60 s baseline, guarded run (thresholds as owner-approved for Stage A: 27 FPS ×2, 55 °C stop, 70 °C abort, status failures, NPU errors).

It never opens a camera, `faces.db`/`pop.db`/any database or FaceIndexer, and creates no Argus RKNN context. Report and dump are 0600. Console/log output has result lines and counts only; the report has latency, resources, tensor ranges and embedding L2 norms, no embedding or tensor values. The dump (`npu_realface_outputs.npz`: the 12 YuNet tensors `cls_/obj_/bbox_/kps_ 8/16/32` as `[N,A,C]` and `fc1 [M,128]`, all names as the ONNX outputs) is **biometric-derived PII**.

Image mode (`--manifest`, detection + embedding comparison) is unchanged in the binary. It is not part of this package's wrapper and is not needed for Stage B.

## 3. Comparison (host side, after the dump is pulled)

`scripts/face/compare_realface_dump.py` (section "compare_realface_dump.py" of `FACE_STAGE_B_PREPARATION.md`) compares the dump with ONNX Runtime on the identical tensors. Each metric is reported PASS / FAIL / NOT_EXERCISED on its own: shapes and finite values, absolute and relative error, objectness-floor frequency, the key question (ONNX-confident anchors, obj ≥ 0.0625, pushed to the 0.0018310546875 floor on the device), threshold-crossing differences at 0.25 / 0.6 / 0.9, tie-aware candidate ranking, decoded score differences, post-NMS face counts, box IoU, landmark error; for SFace: embedding shape / finite / normalisation, cosine agreement (≥ 0.999), pairwise delta (≤ 0.02), same- vs different-person similarity (descriptive; **no recognition threshold is derived from two people**), nearest-neighbour agreement, latency. Verdict PASS only when every required metric ran and passed, INCOMPLETE if a required one was not exercised, FAIL otherwise. The Stage A obj_8/16/32 cosine FAIL stays on record and no criterion was weakened. The script's real-model path has not been exercised (no media); its tests use fabricated tensors.

## 4. Host verification done (2026-11-28)

| check | result |
|---|---|
| New C++ tests (`test_face_npu_smoke_realface.cpp`, 10 tests) with the existing 17 smoke tests: `face_npu_smoke_tests` | 27/27 pass |
| Covered: new mode needs `RealFaceManifest` (Stage A loader never sets it); Stage A model scope does not satisfy real faces; missing/PENDING/future model, media, hardware approvals refused; media manifest fields required; data paths (RAM scratch vs SD with/without specific approval, `/etc`, `..`); 15 media-manifest defects (synthetic, kind, empty/placeholder approval, encrypted false, empty access list, non-evaluation use, delete_by passed, future date, <2 participants, non-adult, withdrawn, personal-identifier field, non-pseudonymous id, empty consent_ref); media-manifest hash mismatch, inputs hash mismatch, RKNN hash mismatch, `NPUSYN01` rejected as real-face input, truncated / extra / zero-count / short tensor files; NaN/Inf outputs fail with no dump; report labelled `npu-realface-report-v1`, Stage A report text unchanged, 12 + 1 dump arrays | pass |
| Whole visual-memory regression (`ctest`) | 343/343 pass (2 benchmarks disabled by design) |
| Python face suite (`scripts/face/tests`) | 74/74 pass (62 earlier + 12 new) |
| aarch64 cross-build of `face_npu_smoke` with the SDK | builds; NEEDED libs `librknnrt`, `libsqlite3`, `libturbojpeg`, libc/libstdc++/libgcc/libm/libpthread; highest GLIBC symbol 2.27 |
| Real `stage_b_host_run.py` output on generated non-face data | `NPUFAC01` layout matches the C++ parser's size formula |
| Wrapper `run_npu_realface.sh` on the host | `sh -n` clean; refuses SD/home working directories and a missing SHA256SUMS; `cleanup` removes only plain files by name and refuses paths, globs, directories |

**Not verified (cannot be on the host):** the binary running on the NPU, `--realface` end to end with real RKNN models, the wrapper's thermal/NPU sysfs reads, `--self-test` on aarch64. Stage A showed the shared runner/guard code path on the device; the new gates are exercised only by the host tests above. The first on-device use is therefore an unproven step and will start with `selftest`, then `describe`.

## 5. On-device procedure (for the later, separately approved run)

Do not start any of this without the section 8 approvals. Everything is on RAM scratch; the card holds nothing.

1. Operator transfers the package, the two RKNN files, `npu_realface_inputs.bin`, the media manifest and the filled manifest by an approved encrypted channel to a root shell directory `/usr/local/npu_smoke_b/` (tmpfs, `0700`). Do not place any of them on `/storage/sd`. Verify the package SHA-256 and `SHA256SUMS`, and every file hash against the approved list.
2. Same controlled descent as the approved Stage A attempt (no reboot, no install, no config change; supervisor/presentation stop and the software restart at the end are the only service effects, exactly as approved there), if the new approval repeats that authority.
3. `sh run_npu_realface.sh selftest`, then `sh run_npu_realface.sh describe MANIFEST` (tensor names/shapes must equal the Stage A description: 12 YuNet outputs, SFace `fc1 [1,128]`), then `sh run_npu_realface.sh run MANIFEST`.
4. Pull `npu_realface_report.json` and `npu_realface_outputs.npz` to the custodian's storage over the approved channel; run `compare_realface_dump.py` on the host.
5. Safety checks during the run (read-only, unchanged from Stage A): 60 s Argus FPS baseline, polls at 1 Hz, stop on two consecutive polls < 27 FPS, graceful stop at 55 °C, abort at 70 °C, stop on unreadable status API (3 polls) or NPU error; Argus must still report capture FPS ≥ 27 and the NPU/thermal history is recorded in the report. Expected cost from Stage A: YuNet ≈ 31 ms, SFace ≈ 6 ms per inference on core 2; for ≤ 31 frames × 5 repeats a few seconds of inference after the 60 s baseline.

## 6. Cleanup

In the root shell, in `/usr/local/npu_smoke_b/`: `sh run_npu_realface.sh cleanup npu_realface_inputs.bin npu_realface_outputs.npz npu_realface_report.json media_manifest.json <the filled manifest> <each realface_*.log>`, then remove the models, the wrapper, the binary, `SHA256SUMS`, and the package file by name, then `rmdir`. The scratch is RAM: nothing was written to the VFAT card or flash. A reboot clears whatever remains; removal does **not** prove physical erasure of RAM, and the custodian's retention/deletion plan governs the host copies. Do not use `rm -r`.

## 7. Rollback

Nothing is installed, so there is nothing to roll back on the player: leaving the descent restores the software as in Stage A (`exit` = software restart, no reboot). Baseline 3 and its rollback `argus-ext-1795607988.zip` are not touched by this package. If the player does not return to its previous state, the Stage A restore procedure applies unchanged (`FACE_XT5_SYNTHETIC_NPU_SMOKE_READINESS.md` section 14).

## 8. What is still required before Stage B can run on the XT5

1. Real-face media: two consenting adult volunteers, signed consent, named custodian, encrypted host storage, retention/deletion terms, completed media manifest (`FACE_MEDIA_COLLECTION_CHECKLIST.md`).
2. Ubuntu ONNX real-face run (`stage_b_host_run.py`) and its review.
3. **A new model-use approval whose scope includes `xt5_realface_evaluation`** for the two RKNN hashes (the four records in `docs/approvals/approvals.json` cover `host_evaluation`, `rknn_conversion_evaluation`, `xt5_smoke_test_standalone` only; nothing was added here, and nothing may be added by the assistant).
4. The media/privacy permission (`xt5_realface_media`) naming the media manifest hash.
5. The explicit hardware-test approval naming this package hash `559bd2c0…`, the binary hash `bc900192…`, the RKNN hashes and the inputs hash.
6. If anyone wants real-face data on the card instead of RAM scratch: a separate `realface_sd_storage` approval (not recommended: VFAT, unencrypted).
