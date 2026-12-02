# XT5 synthetic NPU smoke test: readiness review (2026-11-27)

**Nothing was run on a device.** No file was copied to the XT5, nothing was installed, rebooted, restarted, committed or pushed. Baseline 3 is untouched. The exported `.rknn` files were not loaded by this work (host side only: compiled and unit-tested with stub runtimes). Everything below is preparation.

## 1. Status and the blockers that stop execution

| # | Blocker | State |
|---|---|---|
| 1 | Model-use approval covering the XT5 standalone smoke test of the exact hashes below (even for generated non-face inputs) | **PENDING.** `docs/approvals/approvals.json` was corrected on 2026-11-27: hashes and requested scope kept, `approved_by`/`reference`/`date` empty. No authorised reviewer has recorded a decision. The tool refuses incomplete approvals (section 5). |
| 2 | Explicit hardware-test approval | **Not given.** The manifest needs a complete `hardware_approval` block as well. |
| 3 | The two `.rknn` files were produced while the approval record carried an in-session instruction that was later withdrawn | They are **unapproved derived artefacts** (`FACE_MODEL_USE_DECISION_YUNET_SFACE.md` section 8). They must not be copied to the player until blocker 1 is cleared; regenerating them afterwards is cheap (seconds). |
| 4 | Transfer of package, models and inputs to `/storage/sd/npu_smoke/` | Not done (needs approval 2). Procedure in section 8. |

## 2. Artefacts (exact)

| item | value |
|---|---|
| YuNet 2026may FP16, fixed 1x3x384x640 | `yunet_2026may_640x384_fp16.rknn`, 846,303 B, SHA-256 `2cac533b048fb89201650bfd6d04d6358a54baa2c313a9c25b51f93147e5034d` (from ONNX `ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0`) |
| SFace 2021dec FP16 | `sface_2021dec_fp16.rknn`, 19,654,316 B, SHA-256 `2843ded333362216ca244d386c9524cc56a0c19f56d82b3e095c75ff44c5b2a6` (from ONNX `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79`) |
| Package (no models, no inputs) | `stage_npu_smoke_20261127c/npu_smoke_20261127c.tar.gz`, SHA-256 `8467a5fe4f3d91773e77d67bf5db745122580be71f6a8dba5b8b8246b0ba0f40` (rebuild gives the same hash) |
| aarch64 `face_npu_smoke` | SHA-256 `352cd72ae2529c2cd5016ae3e6c8d7a031659a02f75891f7accb1e63ee073427` (cross-built with the existing SDK configuration, `ENABLE_FACE_MODELS=ON`) |
| Package contents | `face_npu_smoke`, `run_npu_smoke.sh` (earlier, image-based mode), `run_npu_synthetic.sh` (`51a53b63d9189a8446facfec35d9175e779ad16c7ed71da31923893224cb719e`), `npu_synthetic_manifest.TEMPLATE.json` (`1d7da0c9204f4b89b4d75dfc58299dd48b5232ae9a69fc15cfb5cd9a84eda215`), `SHA256SUMS` |
| Superseded, untouched | `stage_npu_smoke_20261127b` (`faf99ac1…612fe`) |

## 3. What the synthetic mode does (`face_npu_smoke --synthetic MANIFEST`)

Source: `src/tools/face_npu_smoke{,_synth,_guard}.{h,cpp}` (standalone; not vm_api_server, not the extension).

Order, each step a gate:
1. **Manifest and approvals.** Refuses (exit 2) unless `model_approval` (scope `xt5_smoke_test_standalone`) and `hardware_approval` are complete: non-empty `approved_by`, `reference`, ISO `date` not in the future, none containing `__`, PENDING, UNSIGNED, REPLACE_ME or TODO. `npu_core` must be 2. Report/dump paths must be under `/storage/sd/npu_smoke/`.
2. **Inputs file** SHA-256 must equal the manifest's; format `NPUSYN01` (below).
3. **Model hashes** (both `.rknn`) must equal the manifest **before any `rknn_init`** (exit 3); the runners repeat the check.
4. **60 s baseline** with no model loaded (Argus FPS, Weston FPS, all thermal zones, NPU load). A baseline with fewer than 30 readable polls, more than 3 failed polls, any zone >= 55 C or any stop condition ends the run with exit 5 and nothing loaded.
5. **Load** both models on **NPU core 2** (`rknn_set_core_mask`, core 2 only), query and record the tensor attributes: YuNet 1 input NHWC 640x384x3 and **12 outputs matched by name** `cls_/obj_/bbox_/kps_` x {8,16,32} with element counts A, A, 4A, 10A for A = 3840 / 960 / 240 (anything else is refused); SFace one output, dimension 128. Load time per model and RSS/fd counts are recorded.
6. **Inference** on the generated tensors (one warm-up per model, then `repeat` timed runs per tensor); the guard is consulted before every inference.
7. **Per-model results:** latency p50/p95/max (wall and runner-reported), non-finite count (any = fail), output min/max per YuNet tensor, max difference between repeats of the same input (determinism), SFace raw L2 norm per tensor and `validate_and_normalise_embedding` (dimension 128, finite, non-zero norm, L2 normalised).
8. **Unload** (contexts destroyed, buffers freed): unload time, RSS and open-fd count after; 5 s of cool-down polls.
9. **Outputs:** compact JSON report (`npu_synth_report.json`) and an `.npz` with the raw outputs by ONNX name (`cls_8` ... `kps_32` `[N,A,C]`, `fc1` `[N,128]`, raw un-normalised). The dump is written only for a complete, unstopped, failure-free run.

It never opens a database, a camera, an image or an Argus RKNN context, and writes nothing outside `/storage/sd/npu_smoke/`.

Exit codes: 0 pass, 1 numerical/finite/shape failure, 2 manifest/approvals refused, 3 model hash or NPU init, 4 inputs/report, 5 guard stop/abort.

## 4. Exact preprocessing: ONNX and device receive the same tensors

| | YuNet 2026may | SFace 2021dec |
|---|---|---|
| Generated by | `scripts/face/make_synthetic_inputs.py` (seed 7, non-face: noise, gradient, blocks, flat) | same script |
| Values | integers 0..255 | integers 0..255 |
| Channel order | **BGR** (as OpenCV `FaceDetectorYN`: `blobFromImage(BGR, swapRB=false)`) | **RGB** |
| Geometry | 640x360 content centred in 640x384: **12 zero rows above and below**; coordinates map back as `(v - pad_y)/scale`, `scale = 1` | 112x112 |
| ONNX side | float32 NCHW `[N,3,384,640]`, raw 0..255, no mean/std (the graph takes raw BGR) | float32 NCHW `[N,3,112,112]`, raw 0..255 (the graph itself computes `(x-127.5)/128`) |
| Device side | the runner receives the same float32 NCHW, converts with `lround` (exact for integers) to **uint8 NHWC** BGR and calls `rknn_inputs_set` (`RKNN_TENSOR_UINT8`, `RKNN_TENSOR_NHWC`) | uint8 NHWC RGB from the same integers (NCHW to packed HWC in the tool) |
| Converter settings | `mean=0, std=1`, FP16, no quantisation, fixed `input_size_list [1,3,384,640]`, `optimization_level=3`, target rk3588 | `mean=0, std=1`, FP16, no quantisation |
| Outputs requested | `want_float=1` (device dequantises FP16 to float32) | same |

Because every input value is an integer, the float32 the ONNX Runtime receives and the uint8 the NPU receives are the same numbers: no rounding difference between the two sides. (The 20261127 comparison on the host used non-integer gradient values; the new generator rounds them, so the new numbers are not bit-comparable to that run.) The input file carries uint8 NCHW; the SHA-256 of the file pins the exact tensors.

Input file layout (`NPUSYN01`): 8-byte magic, `u32 ny`, `u32 ns` (little-endian), `ny` x 737,280 bytes (3x384x640) BGR, `ns` x 37,632 bytes (3x112x112) RGB. Default 8 + 8 tensors.

## 5. The approval gate, demonstrated

`NpuSynthManifest.PendingApprovalsRefuseAndCompleteApprovalsLoad` (host test) feeds the tool a manifest whose `model_approval` is exactly what the pending `approvals.json` holds (empty fields): load fails with "model_approval incomplete ... refusing". Also refused: missing `hardware_approval`, future dates, `PENDING`/placeholder text, a scope without `xt5_smoke_test_standalone`, `npu_core != 2`, bad hashes. The manifest **template** contains `REPLACE_ME` everywhere and `run_npu_synthetic.sh run` additionally refuses any manifest containing it.

## 6. Safeguards (owner decision 2026-11-27, implemented in the tool)

| rule | implementation |
|---|---|
| 60 s Argus FPS baseline | polls from process start; model loading starts only after 60 s with a clean baseline |
| Poll once per second | `GET http://127.0.0.1:20300/api/vm/status` (`capture.fps`), `/api/display/status` (`fps` = Weston preview, `display_health`), `/api/pop/system` (`thermal[]` zone milli-C, `npu_load`): the same read-only fields the earlier samplers used (`hw_validation_20261123_face/live_scan/sampler.py`) |
| Stop if FPS < 27 on 2 consecutive polls after the baseline | `SafetyGuard` (unit tested: single dips do not stop, dips during baseline are only recorded, two in a row stop) |
| 55 C on any zone: graceful stop | all 7 zones reported by the API (bigcore0/1, littlecore, soc, gpu, center, npu); zone and temperature recorded; the run ends at the next inference boundary, contexts released |
| 70 C: abort immediately | same boundary (an inference lasts milliseconds), exit 5 |
| NPU error / instability | a failed `rknn_run`/`outputs_get` notifies the guard (stop); status API unreadable on 3 consecutive polls stops (safety cannot be verified) |
| History | every poll (t, Argus fps, Weston fps, display health, every zone, NPU load) is in the report; per-zone maximum and baseline/during FPS statistics in `guard` |
| Nothing changed | the tool only issues GETs; no thermal, kernel, cooling, Argus, Weston or PoP setting is written; `run_npu_synthetic.sh` clears the telnet shell's `MALLOC_*`/`GLIBC_TUNABLES` for the child only |

Sensor check from existing logs: the API's thermal list had 7 zones in every 26 Nov sample (names `*-thermal`), max readings 40.7 to 45.3 C, NPU load string `NPU load:  Core0: 77%, Core1:  0%, Core2:  0%,` (`FACE_XT5_NPU_SMOKE_PROCEDURE.md`). The run script also logs the sysfs `thermal_zone*` (type, milli-C) and `/sys/kernel/debug/rknpu/load` before and after as an independent reading. Not verified on a loaded NPU: the sysfs zone list and `rknpu/load` readability under the test's root shell (only the API path is evidenced from logs).

## 7. Actual-device numerical comparison procedure (after the run)

On the host, with the pulled `npu_synth_outputs.npz` and `npu_synth_report.json`:

```
python3 scripts/face/make_synthetic_inputs.py WORK/inputs          # regenerates the identical inputs (seed 7); compare its sha256 with the manifest's
face_venv/bin/python3 scripts/face/compare_device_dump.py \
    --yunet-onnx face_models_quarantine/yunet/face_detection_yunet_2026may.onnx \
    --sface-onnx face_models_quarantine/sface/face_recognition_sface_2021dec.onnx \
    --inputs-dir WORK/inputs --dump npu_synth_outputs.npz --report npu_synth_report.json --json WORK/device_vs_onnx.json
```

The script maps arrays by **name** (refuses missing/extra/misshaped arrays), runs ONNX Runtime on the identical float32 integers, and reuses `compare_onnx_rknn.py`'s checks. Provisional targets (owner decision 2026-11-27): every raw output cosine >= 0.999, SFace embedding cosine >= 0.999, pairwise similarity |delta| <= 0.02, all values finite, existing box/landmark tolerances (no faces are expected in non-face input: any decoded face is itself reported as an extra face), ranking differences investigated (near-ties vs genuine). Not accuracy criteria.

## 8. Exact command lines for the later run (do not execute before approvals)

Host (prepare): `python3 scripts/face/make_synthetic_inputs.py WORK/inputs`; fill a copy of `npu_synthetic_manifest.TEMPLATE.json` (inputs hash from `npu_synthetic_inputs.sha256`; approvals only as recorded by the reviewers).
Transfer (after hardware approval): create `/storage/sd/npu_smoke/` and copy the package, the two `.rknn`, `npu_synthetic_inputs.bin` and the manifest with the DWS file API (digest auth, as for the earlier evidence pulls) or the previously reviewed procedure; verify the SHA-256 of each file on the card (`sha256sum`) against section 2 before running.
On the player (root shell, already used for earlier work; no service is stopped):
```
cd /storage/sd/npu_smoke && tar xzf npu_smoke_20261127c.tar.gz --strip-components=1
sh run_npu_synthetic.sh selftest                         # no model, no NPU
sh run_npu_synthetic.sh describe npu_synth_manifest.json # 60 s baseline, load, print tensor attrs, unload
sh run_npu_synthetic.sh run      npu_synth_manifest.json # guarded run; ~70 s baseline + workload + 5 s cool-down
```
Pull `npu_synth_report.json`, `npu_synth_outputs.npz`, `synth_*.log`; then section 7. Clean up as in `FACE_XT5_NPU_SMOKE_PROCEDURE.md` section 8 (remove files individually, the card is VFAT: no secure erase).

## 9. Pass / fail criteria

Device run **passes** only if: exit 0; every gate above held; 12 YuNet outputs with the expected names/element counts; SFace dimension 128; zero non-finite values; SFace raw norms > 0 and normalisable; repeats deterministic or the difference explained; no guard stop/abort; and the host comparison of section 7 passes all provisional targets. Latency, CPU, RSS and temperature are **reported**, not pass/fail (no budget exists yet; the safety limits are the only limits). Record: Argus FPS baseline vs during (min/mean), Weston FPS baseline vs during, per-zone max temperature, NPU core 2 load maximum, RSS before/after load/unload, fd counts.

## 10. The four "transpose: infos length != step_size length" messages

Investigated **with the random-weight stand-in only** (`face_work_rknn/yunet_2026may/yunet_standin_random.onnx`, graph structure only; no real weights were loaded again; scratch scripts in the session scratchpad, results `transpose/`):
* The messages are printed by the RKNN compiler (`librknnc 2.3.0`) during `rknn.build`, four times, as E-level lines, build still succeeds (`rknn building done`).
* The graph has 12 `Transpose` nodes (all `perm [0,2,3,1]`, one per head: the NCHW conv output to NHWC before the Reshape). Building each output head separately (`outputs=[name]`) isolates the source: **`bbox_8`, `bbox_16`, `kps_8`, `kps_16` emit one message each; every other head (`cls_*`, `obj_*`, `bbox_32`, `kps_32`) emits none.** So the four warnings are the 4-channel and 10-channel head transposes at strides 8 and 16.
* **Not geometry dependent:** the stand-in at 640x640 and at 384x640 both give exactly four messages.
* **Numerically unaffected (simulator):** with the stand-in at input 0..1, all 12 tensors are finite with identical shapes to ONNX and cosine >= 0.99958 (`cls_8` lowest; the four warned heads 0.999999 to 1.0). With the REAL weights (simulator rebuild on 2026-11-27, `docs/rknn_conversion_20261127/yunet_cmp.json`): the four warned heads `bbox_8/16`, `kps_8/16` have cosine >= 0.99999 and max abs difference <= 0.034, and all 12 are finite.
* Limits: simulator evidence only; the exported `.rknn` on the NPU is the real test. The messages are most likely about how the compiler splits these transposes for the NPU (an internal info/step length mismatch in the tiling plan), but the cause is **not documented** (searched: nothing in the RKNN-Toolkit2 release notes available here) and the effect on the device (speed, layout) is unknown. If device numerics for exactly those four tensors fail, the next options are a rebuild with a lower `optimization_level` or exporting those heads without the final Transpose, each only with a separate decision.

## 11. Host verification done

`face_npu_smoke_tests` 17/17 (5 earlier + 12 new: approvals gate, manifest refusal of the pending record, input-file parser, npz writer, stub-runner pass with 13 dumped arrays, non-finite / zero-embedding / wrong-dimension failures, NPU-error hook, Stop/Abort hooks, guard FPS/thermal/failure rules, status parsing); `rknn_runner_tests` 9/9; Python face tests 42/42 (4 new: generator layout/padding/integer equality, compare_device_dump pass/fail/refusal). The `.npz` written by the C++ writer was loaded with numpy (dtype float32, shapes and values intact). The aarch64 binary was built; it was not run.

## 12. Remaining before device execution
1. Authorised reviewer records the model-use decision covering `xt5_smoke_test_standalone` for the two hashes (approvals.json), or a different decision; regenerate the `.rknn` files if the reviewer wants a clean provenance.
2. Explicit hardware-test approval.
3. Operator fills the manifest (never the approval fields on a reviewer's behalf).
4. The real-face evaluation (media collection, `FACE_EVAL_DATASET_PLAN.md`, ONNX reference then the image-based `run_npu_smoke.sh`) stays separate and is not needed for this synthetic test.

## 13. Pre-execution verification (2026-11-27, read-only; nothing run on the device)
| check | result |
|---|---|
| Package `npu_smoke_20261127c.tar.gz` | SHA-256 `8467a5fe4f3d91773e77d67bf5db745122580be71f6a8dba5b8b8246b0ba0f40` equals the `.sha256` file; archive lists only `npu_smoke/{face_npu_smoke,run_npu_smoke.sh,run_npu_synthetic.sh,npu_synthetic_manifest.TEMPLATE.json,SHA256SUMS}`: no model, no input, no installer; inner `SHA256SUMS` all OK; binary is aarch64 ELF (`352cd72a…3427`) |
| RKNN files | yunet `2cac533b…5034d` and sface `2843ded3…b2a6` re-hashed: equal section 2 |
| NPU core | manifest loader rejects any `npu_core != 2` (`face_npu_smoke_synth.cpp`); core mask set via `rknn_set_core_mask(RKNN_NPU_CORE_2)` |
| Approval record | `approvals/approvals.json`: both records `approved_by=""`, `date=""`, status PENDING: the tool must refuse (demonstrated by unit test and section 5). **Not satisfied.** |
| Baseline 3 / Argus / Weston | Not touched by any work so far; the package contains no installer; the synthetic mode opens no camera, no DB and does not start vm_api_server; read-only GETs only |
| Argus FPS source (`/api/vm/status` `capture.fps`) | live, 29.0 on three reads (valid number): usable for the 27 FPS rule |
| Temperature source (`/api/pop/system` `thermal`) | live, 7 zones present (all 34-35 °C idle at 13:5x UTC): usable |
| NPU load (`/api/pop/system` `npu_load`) | live text `Core0: 80%, Core1: 0%, Core2: 0%` (core 0 = Argus; core 2 free) |
| **Weston/display FPS (`/api/display/status` `fps`)** | **INVALID while idle**: state `idle`, detail "no viewer and no Proof of Play session: not polling", `fps` 4.2 and `sample_fps` 5.0615 identical on every read, `last_frame.age_ms` ~84 million (23 h). It is a stale last value, not a live measurement. |

Consequence for item 5 of the owner's message: Argus FPS and temperatures are valid and are the stop rules. A genuine Weston FPS exists only while display capture is polling (a viewer or a Proof-of-Play session). A run that records the idle value would report a false Weston number, so either (a) record Weston FPS as "not measured (capture idle)", or (b) with explicit approval start a read-only display viewer session for the duration (this wakes the capture path and slightly changes the load it is meant to observe). Default: (a); decision needed.

## 14. Correction to section 8 (2026-11-27): how a root shell is reached on this player
Section 8 and `FACE_XT5_NPU_SMOKE_PROCEDURE.md` assume a raw root shell on which "no service is stopped". On this XT5, port 23 is the console log stream, not a root shell. A root shell requires the descent (Ctrl-C, debugger `exit`, BrightSign Shell `exit`), which stops the presentation app and the supervisor (DWS) and ends with `exit` restarting the player software (no reboot). That conflicts with the "no restart of services" instruction, so Stage A was NOT executed. File copy alone (DWS file API / SCP) does not need the descent; running the binary does. Options: (1) one controlled descent with PID/config/`database_failures` snapshots before and after (as in the earlier A/B arms); (2) raw root telnet via `networking.telnet_server` (registry change + reboot; separate approval); (3) another approved path.
