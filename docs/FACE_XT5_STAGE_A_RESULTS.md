# XT5 Stage A synthetic NPU smoke test: results (2026-11-27)

**STATUS (updated after attempt 3, 2026-11-27 18:23-18:29Z): the exported YuNet and SFace RKNN FP16 models RAN on the XT5 NPU (core 2) on generated non-face tensors; the guard stayed clean. Numerical agreement with ONNX: SFace PASS; YuNet 9 of 12 output tensors PASS and the 3 `obj_*` tensors FAIL the provisional raw-cosine criterion (device output floor, section 8.4). Stage A is therefore NOT passed on the owner's provisional criteria; no accuracy claim. Attempts 1 and 2 (below) did not load a model.**

## 1. Attempt 1 (17:30Z): exit 126, root cause now confirmed
`/proc/mounts` and `mountinfo` of the player (read non-disruptively with scp as `brightsign`, saved in `attempt2/mounts`, `mountinfo`):
* `/storage/sd`: `vfat rw,nosuid,nodev,noexec,noatime,nosymfollow,gid=1003,fmask=0002,dmask=0002,...` (device `mmcblk1p1`). **`noexec` is the cause**; VFAT also carries no execute bits (`ls` shows rwxrwxr-x from fmask only).
* `/tmp` and `/usr/local`: `tmpfs rw,relatime` (no noexec); `/dev/shm` tmpfs; `/storage/tmp` tmpfs **noexec**; `/storage/flash` and `/var/lib/brightsign` ext4 **noexec**. (`/usr/local` and `/tmp` are tmpfs on this firmware; this was read, not assumed.)
* Reproduced on the second descent from the SD card: `./face_npu_smoke: Permission denied`, rc 126 (errno EACCES) with the file listed `-rwxrwxr-x`.

## 2. Execution path used in attempt 2 (17:38:47-17:39:27Z, one descent, ~40 s)
* Staged by scp as `brightsign` into `/storage/sd/npu_smoke/` (package, two `.rknn`, inputs, manifest, `STAGE_SHA256SUMS`, wrapper copy, driver). All hashes verified on the host before copying and on the card in the root shell before use: package `8467a5fe…0f40`, inputs `0791aca0…522b9`, YuNet RKNN `2cac533b…5034d`, SFace RKNN `2843ded3…b2a6`, package `SHA256SUMS` OK.
* Binary copied to **`/usr/local/npu_smoke_x/face_npu_smoke`** (new directory, mode 755; nothing overwritten); SHA-256 at the destination `352cd72a…3427` = original. Directory and binary removed by the driver after the run (`ls` shows both candidate paths absent).
* Libraries: loader resolves every dependency (`librknnrt.so`, `libsqlite3.so.0`, `libturbojpeg.so.0` from `/var/volatile/bsext/ext_npu_argus/RK3588/lib`; libc, libstdc++, libm, libpthread from `/usr/lib`; none "not found"). Note: the `librknnrt.so` loaded by the first path entry is the extension's copy, not `/usr/lib/librknnrt.so` (7,259,064 B); its version was not read.
* Wrapper: `run_npu_synthetic_x.sh` (SHA-256 `813e9d35ae1a670c97c763d4c7d0a36337b4fa5be733c4e87292d628e7337489`) differs from the packaged `run_npu_synthetic.sh` in ONE line (`attempt2/wrapper.diff`): `./face_npu_smoke $ARGS` became `${XBIN:-./face_npu_smoke} $ARGS`. The archive and the original wrapper are unmodified. Driver `stage_a2_driver.sh` SHA-256 `9e5068a981d701ce51e0f20f7f8f3a1e171c1f0a7c93899a6509e0211c4af5d4`.

## 3. What ran
| step | result |
|---|---|
| Binary self-test from `/usr/local/npu_smoke_x` (direct) | rc 0, 4 of 4 generated cases behaved (PASS case passes; NaN embedding, 40 px box shift, wrong embedding space are rejected as designed) |
| Wrapper `selftest` | rc 0 |
| Wrapper `describe` | **rc 5, `refused_before_load`**: "baseline not clean (status API unreadable for 3 consecutive polls (safety cannot be verified)): nothing loaded". Nothing was loaded, no `rknn_init`, no NPU job. `npu_core2_load_max_pct` 0. |
| Wrapper `run` | not started (driver stops at the first failure) |

Guard history of the refused baseline (5 polls, ~5 s; `device2/npu_synth_report.json`): polls 1-2 fine (Argus fps 30.0, 7 zones 35.2-37.0 °C, display idle); polls 3-5 `argus_fps` = -1 (the `/api/vm/status` read failed) while the display and system endpoints still answered (temperatures and NPU load parsed). Per-zone max 37.0 °C (bigcore0/bigcore1/littlecore/soc), 36.1 (npu, center), 35.2 (gpu).

## 4. Why the guard saw no vm status: evidence and what is NOT known
The guard reads `/api/vm/status` with a 1.5 s socket receive timeout and refuses after 3 consecutive failed polls (by design: telemetry must be valid). Read-only measurements afterwards (60 polls of each endpoint at ~1 Hz from the host, 2026-11-27 ~17:50Z, after restore): `/api/vm/status` **p50 0.243 s, p95 0.281 s, max 2.135 s** (0 failures; 3.7 KB), `/api/display/status` p50 2 ms, `/api/pop/system` p50 8 ms. So `/api/vm/status` is itself slow (about 0.24 s) and shows occasional multi-second stalls that exceed the guard's 1.5 s timeout. This matches the already open item T-1 (unidentified server-wide stalls of 7-13 s; `FACE_SEARCH_OPEN_ITEMS.md`). In the failed baseline the driver had just hashed about 31 MB from the SD card (and the wrapper hashes the 19 MB binary on every call), so SD contention is a plausible trigger, but **this is not proven**; the cause of the three consecutive failures is unconfirmed.
Consequence: the guard is correct to refuse, but its `/api/vm/status` dependency (1.5 s timeout, 3 strikes) is too fragile on this player. The approved binary was not changed.

## 5. Final player state (read-only checks after `exit`, ~17:44-17:55Z)
* DWS reachable; software restored by `exit` (no reboot, no install).
* Argus `capture.fps` 30.0, `dropped_frames` 0; hottest zone 36.1 °C; NPU Core0 82% (Argus), Core1/2 0%.
* `vm_api_server` pid 25716 and `attention_demo` pid 1038 unchanged; mock Face Search `backend mock, enabled, available`.
* `database_failures` 7 (unchanged, no new errors); active config SHA-256 `2a03d0f0…b4c3` unchanged; Baseline 3 untouched (`argus-ext-1795702389.zip` and the rollback zips still on the card; no install).
* Cleanup: the 19 files created in `/storage/sd/npu_smoke/` were deleted one by one through the DWS file API after the reports were pulled; the directory was removed; `/storage/sd` listing contains no `npu_smoke`; `/usr/local/npu_smoke_x` and `/tmp/npu_smoke_x` absent.
* Measurement statements: Argus FPS during inference: not measured (no inference ran; Argus stayed running and was 29-30 fps in the baseline polls). Weston FPS: **not measured, capture idle** (the idle display API value 4.2 is stale and not used). No coexistence claim.

## 6. Decision needed before another attempt (no further descent is authorised)
The binary runs from `/usr/local/npu_smoke_x`; what blocks Stage A is the guard's telemetry. Options (each changes what was approved, so each needs your decision):
1. **Pause the descent's own SD load and retry with the same binary:** avoid hashing large SD files immediately before the baseline (stage hashes earlier or copy the binary and models to tmpfs first), keep the guard unchanged. May or may not avoid a `/api/vm/status` stall.
2. **Relax the guard's vm-status handling** (timeout 1.5 s to about 5 s, or 3 strikes to more) or read Argus FPS from a lighter endpoint: needs a rebuilt binary (new hash), a changed approval, and a new package identity. Fails safe only if "telemetry must be valid" remains true.
3. **Investigate the `/api/vm/status` latency first** (T-1) with no device descent.
All options need a new controlled descent approval.

## 7. Approvals used
Model-use record: project-owner decision (decision document section 8), internal PoC only, not legal clearance; provenance questions open. Hardware: two controlled descents (both used and restored). Stage B and C not approved, not started. Nothing committed or pushed.


## 8. Attempt 3 (2026-11-27, descent 18:23:45Z-18:29:32Z): inference executed

### 8.1 Preparation and safeguards (all before the descent unless noted)
* Approval record: all four records complete (`approvals.json`, reference `POC-FACE-MODELS-2026-11-27-STAGE-A`, scope includes `xt5_smoke_test_standalone`). Host hashes re-verified: package `8467a5fe…0f40`, binary `352cd72a…3427`, YuNet RKNN `2cac533b…5034d`, SFace RKNN `2843ded3…b2a6`, inputs `0791aca0…522b9`.
* Preflight (read-only, host, 120 polls at 1 Hz, 1.5 s timeout = the guard's): `/api/vm/status` 0 failures, p50 0.254 s, p95 0.345 s, max 0.469 s; `/api/display/status` 0 failures; `/api/pop/system` 0 failures; Argus fps 28-30, dropped 0, errors 0, `database_failures` 7, hottest zone 38.8 C, MemAvailable >= 2835 MB (`pre3/`).
* Memory budget: tmpfs `/usr/local` 1.87 GB free; MemAvailable 3.2 GB; staged tmpfs set 44.6 MB (binary 19.0 MB, two .rknn 20.5 MB, inputs 6.2 MB).
* Staging: scp to `/storage/sd/npu_smoke/` (package, two .rknn, inputs, `npu_synth_manifest_x.json` [`f7ad011c…c9b`: only the three model/input paths changed to `/usr/local/npu_smoke_x/`, hashes unchanged], wrapper copy `run_npu_synthetic_x.sh` [`813e9d35…7489`, identical to attempt 2: one line, executable path], driver `stage_a3_driver.sh` [`b8e71cf5…4a14`]). The original archive and packaged scripts were not modified. The ONNX reference tensors were NOT copied to the card: the tool does not read them (the comparison runs on the host from the pulled dump), which also avoided 25 MB of SD I/O.
* In the root shell (descent): hashes re-verified on the card; the binary, both models and inputs copied to `/usr/local/npu_smoke_x/` and hashed again there (all equal); `sync`; settle rounds (45 s sleep + 30 polls of `/api/vm/status`, 2 s timeout): round 1 had 1 failed poll, round 2 had 0; only then the passive sampler and the wrapper. SD sector counters show no SD reads during settle, baseline or run (sectors_read flat at 4,595,567-4,595,575); SD writes were small (~0.15-0.3 MB/s, Argus store).
* Guard thresholds unchanged (binary unchanged): 60 s baseline, 1 Hz, stop on 2 consecutive polls < 27 fps, 55 C stop, 70 C abort, stop on 3 consecutive unreadable status polls.

### 8.2 What ran (all exit 0)
| step | result |
|---|---|
| binary self-test via wrapper | rc 0, "SELF-TEST OK", 4 of 4 generated cases behaved |
| `describe` (60 s baseline, hash gate, load both models on core 2, tensor attributes, unload) | rc 0 |
| `run` (60 s baseline, then 20 repeats x 8 generated tensors per model = 160 inferences each) | rc 0, result `pass` (tool-level: finite, shapes, determinism, guard clean) |
| guard | `final_action: continue`, `stopped_early: false`; 71 polls, **1 failed poll** (poll 30, t = 30.6 s of the baseline), never 3 consecutive |

### 8.3 Measurements (`device3/npu_synth_report.json`)
| item | YuNet 640x384 FP16 (NHWC input) | SFace 112x112 FP16 |
|---|---|---|
| inferences | 160 (8 tensors x 20) | 160 |
| latency p50 / p95 / max (runner, ms) | 31.43 / 32.20 / 32.68 | 5.79 / 7.84 / 8.46 |
| model load | 87.9 ms | 742.3 ms |
| unload (both models) | 30.7 ms total | |
| finite | 0 non-finite values | 0 invalid embeddings |
| determinism (20 repeats) | max abs diff 0.0 | max abs diff 0.0 |
| other | 12 outputs, names and element counts as expected (`cls_8` 3840, `cls_16` 960, `cls_32` 240, `obj_*` same, `bbox_8` 15360, `bbox_16` 3840, `bbox_32` 960, `kps_8` 38400, `kps_16` 9600, `kps_32` 2400; input 737,280 elements = 1x384x640x3, NHWC); tensor type code 1 (FP16) on input and outputs of `describe` | embedding dimension 128; raw L2 norm 3.82-5.11; after L2 normalisation 1.0000000 +- 5e-9 |

Dump `npu_synth_outputs.npz` (2.59 MB): 13 arrays, shapes `[8, anchors, C]` for the 12 YuNet outputs and `[8, 128]` for `fc1`, float32, equal to the ONNX shapes.
* **Process resources:** RSS 18.8 MB before init, 55.6 MB after loading both models, **66.5 MB peak (HWM) after the run**, 32.2 MB after unload (13.4 MB above the pre-init value: allocator/runtime retention, not investigated); open fds 4, 11, 26, 5. CPU 5.85 s of process time over 7.87 s wall for load + inference = 74 % of one core (includes the model loads). MemAvailable unchanged at ~3.16 GB.
* **NPU core 2 evidence:** `rknn_set_core_mask(RKNN_NPU_CORE_2)` (manifest `npu_core` is refused unless 2). `/sys/kernel/debug/rknpu/load`-sourced status samples during the run show Core2 at 5, 19-20, 41 and **49 % peak** (`npu_core2_load_max_pct` 49) while it was 0 % at all baseline polls; Core0 stayed at 77-84 % (Argus) and Core1 at 0 %.
* **Temperature:** 71 guard polls x 7 zones, per-zone max: bigcore1 39.77, bigcore0 38.85, littlecore 38.85, soc 38.85, center 37.92, gpu 37.00, npu 37.00 C (idle 35.2-37.0 C). No 55 C warning, no 70 C abort.
* **Argus FPS (Argus was running throughout):** baseline mean 29.12 (min 29, max 30, 57 valid polls), during inference 29.0 (min 29, max 29, 13 polls); never < 27. This shows Argus capture rate was unchanged within the 13 s of inference at 1 Hz sampling; it is not a full coexistence validation.
* **Weston FPS: not measured - capture idle.** (The display API value 4.2 is a stale last value and is not used.)

### 8.4 ONNX-versus-XT5 numerical comparison (`compare_device_dump.py`, `device3/device_vs_onnx.json`; host ONNX Runtime FP32, identical generated tensors, symmetric-pad geometry)
| model | result vs provisional criteria |
|---|---|
| **SFace** | **PASS**: embedding cosine min 0.99982 (>= 0.999), max abs 0.0173, pairwise similarity max |delta| 0.00284 (<= 0.02), Kendall tau 1.0, nearest neighbours identical, all finite |
| **YuNet `cls_8/16/32`** | PASS: cosine min 0.9999983 / 0.9999993 / 0.9999997; max abs 0.0065 / 0.0023 / 0.0020 |
| **YuNet `bbox_8/16/32`** (heads behind the transpose warnings) | PASS: cosine min 0.9999798 / 0.9999874 / 0.9999973; max abs 0.047 / 0.0073 / 0.0177 |
| **YuNet `kps_8/16/32`** (heads behind the transpose warnings) | PASS: cosine min 0.9999826 / 0.9999982 / 0.9999838; max abs 0.035 / 0.0046 / 0.0639 |
| **YuNet `obj_8/16/32`** | **FAIL (the criterion is not met)**: cosine min **0.113 / 0.269 / 0.483** |

The compare script exits 1; overall "pass" is **false**. Not relaxed or reinterpreted.

**Investigation of the `obj_*` failure** (host analysis of the same dump): the device `obj_*` values saturate at a floor of **0.0018310546875** (= 15/8192) - 95.5 % / 99.4 % / 98.2 % of the elements of `obj_8/16/32` sit exactly on it - while ONNX values go down to ~1e-7 (median 1.8e-7 / 2.5e-6 / 2.3e-5). The maximum absolute difference is therefore 0.00183 on every `obj_*` tensor, and the cosine is dominated by near-zero elements. For elements where ONNX obj > 0.005 (418 / 9 / 6 elements) the device agrees closely: correlation 0.99996 / 0.99998 / 0.99873, max relative error 2.7 % / 0.7 % / 3.6 %. The decoded detection score sqrt(cls x obj) differs by at most 0.042 / 0.035 / 0.038 and is at most 0.125 in both (generated inputs contain no face), so on these inputs no value approaches a detection threshold. The earlier x86 simulator comparison of the same graph at 0..255 input (obj cosine >= 0.9996) did not show this floor, so it is a property of the NPU execution (output clamp of the sigmoid path), not of the host conversion; the cause is not proven. Whether the floor matters for real faces (obj near 1, where relative error was <= 3.6 %) cannot be judged without real faces and is not claimed.
Decision needed from the owner (not applied here): either keep the raw-cosine criterion for `obj_*` (Stage A stays failed for YuNet) or replace it for probability outputs by an absolute tolerance (e.g. max abs <= 0.002) plus a relative check on elements above 0.005, which these data would meet.

### 8.5 YuNet transpose warnings
The four warned heads (`bbox_8`, `bbox_16`, `kps_8`, `kps_16`) behave on the device like the others: cosine >= 0.99998, max abs difference <= 0.047, finite, shapes equal to ONNX. No device error or warning on any tensor was observed in the guard, the logs or the report. This is evidence on generated tensors only (no faces: decoded boxes/landmarks were not exercised, 0 reference faces).

### 8.6 Intermittent status-API timeouts (T-1) - classification
Two isolated failed `/api/vm/status` polls in this attempt: one in settle round 1 (18:25:25Z, 1 of 30) and one in the guard baseline (1 of 71); never 3 consecutive; the preflight of 120 polls had 0 failures (max 0.469 s) and the attempt-2 post-hoc timing showed one 2.1 s outlier. SD sector counters show no SD reads at those times and only ~0.15-0.3 MB/s of writes, load average 2.0-2.5. The earlier attempt-2 refusal (3 consecutive failures right after ~31 MB of SD reads) is thus explained as an unlucky cluster of the known intermittent server-side stall (open item T-1: other endpoints were fast in the same polls), aggravated at most by SD staging I/O; it is not an Argus health problem (Argus fps 29-30, 0 dropped frames throughout) and not a general HTTP monitoring failure. The guard (unchanged) tolerated the isolated failures as designed. Mechanism of the stall remains unidentified.

### 8.7 Restore and final player state
* Driver finished with `STAGE_A3_DONE_RC_0`; tmpfs files removed in the shell (`/usr/local/npu_smoke_x` absent, `/tmp/npu_smoke_x` absent); the sampler stopped; `exit` restored the player software (no reboot: `vm_api_server` pid 25716 and `attention_demo` pid 1038 are unchanged; DWS answered on the first try).
* DWS reachable. Argus `capture.fps` 29.0, dropped 0, errors []; ingest state ok.
* `vm_api_server` pid 25716 and `attention_demo` pid 1038 unchanged; no failed process; mock Face Search `backend mock, available true`, `allow_real_biometrics` false.
* `database_failures` 7 (unchanged, no new failure); active config SHA-256 `2a03d0f0…b4c3` unchanged; Baseline 3 package `argus-ext-1795702389.zip` (74,676,460 bytes) and the rollback zips still on the card; no installation, no database or config change.
* Hottest zone 33.3 C after the run; NPU Core0 78 % (Argus).
* Cleanup: the 22 files in `/storage/sd/npu_smoke/` were deleted individually through the DWS file API (all HTTP 200) after the report, dump and logs were pulled to `hw_validation_20261123_face/stage_a_synth_20261127/device3/`; the directory was removed and `/storage/sd` no longer lists it. VFAT deletion does not erase the data blocks (the files held only generated tensors and public-weight RKNN derivatives).

### 8.8 Statement of scope
Generated non-face tensors only; no human face was processed; no accuracy or recognition claim; Weston FPS not measured; NPU/Argus coexistence is only observed for the 13 s of inference at 1 Hz sampling. Stage B and C were not started. Nothing committed or pushed.
