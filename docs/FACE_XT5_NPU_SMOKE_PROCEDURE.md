# XT5 NPU smoke test for Face Search (YuNet + SFace RKNN FP16): prepared, NOT approved, NOT run

Status 2026-11-27. Everything here is host-side preparation. **Nothing was copied to, installed on, run on or measured on the XT5.** Installed Baseline 3 (`argus-ext-1795702389.zip`) and its config are untouched, and this test does not change them. Running any step on the device needs a separate approval (section 7).

## 1. What it is, and is not

A standalone program, `face_npu_smoke` (`src/tools/face_npu_smoke*.cpp`, CMake target built only with `ENABLE_FACE_MODELS`), that:
* verifies the SHA-256 of both RKNN files **before** `rknn_init` (and again inside the runner), loads them on **NPU core 2** only (the manifest refuses any other core; Face Search's allocated core, Argus stays on 0, Visual Memory and objects on 1);
* decodes the approved static 640x360 JPEGs named in the reference, runs YuNet (fixed **640x384** RKNN) -> the existing decode / NMS (`face_yunet.cpp`) -> the existing similarity aligner and quality gates (`FaceAnalyzer`) -> SFace RKNN -> `validate_and_normalise_embedding`;
* compares everything with the ONNX reference produced on the host from the approved ONNX models and writes **one JSON report** (`/storage/sd/npu_smoke/npu_smoke_report.json`; no embeddings in it) plus one log file.

It does **not**: install anything; stop, start or restart any service or the player software; reboot; open `faces.db`, `pop.db`, `objects.db` or any other database (the binary is linked with libvisualmemory, hence `libsqlite3.so.0`, but never constructs a store); touch the camera, the display capture, Argus' or `vm_api_server`'s RKNN contexts, or the configuration; use an NPU core other than 2; read any file not named in the manifest/reference. It is not an extension and is not part of `argus-ext-*.zip`.

## 2. Geometry decision (2026-11-27): fixed 640x384, SYMMETRIC 12 px vertical padding, BGR 0..255

* Display frames are 640x360. YuNet needs height and width as multiples of 32 for its three strides; 360 pads to **384**. **Placement: symmetric, 12 px zero (black, raw BGR 0) rows above and 12 below** (`YuNetPad::Symmetric` in `face_yunet.{h,cpp}`; the smoke tool and `make_npu_reference.py` both use it, so the ONNX reference and the RKNN run see the identical padded input). Mapping back: `source = (input - pad) / scale` per axis (scale 1, pad_x 0, pad_y 12); boxes are clipped to the 640x360 source after un-padding, landmarks are NOT clamped (a landmark may lie in the padding and keeps its negative or >360 source coordinate). OpenCV's own `FaceDetectorYN` places the frame top-left with a zero-initialised canvas (zero is the padding value in both modes); the top-left mode stays available (`YuNetPad::TopLeft`, the library default) for comparison. The earlier <=1e-4 px agreement with OpenCV was measured top-left; symmetric placement changes the network input (a convolutional detector is not exactly translation invariant), so the ONNX reference for THIS smoke test is generated with the same symmetric padding, and a top-left versus symmetric difference on the approved images is a recorded comparison, not an assumption.
* Tests (generated tensors only, no faces): C++ `YuNetPadSymmetric.*` (geometry 0/12, input rows 0-11 and 372-383 zero, picture rows at 12..371, faces at source y 0..40 and 320..360, a face starting above the picture, round trip through +12 px exact to <=1 px for boxes and 1e-2 for landmarks) and Python `test_symmetric_12px_padding_geometry_input_and_mapping_back` (same cases through a stand-in fixed 640x384 ONNX; the independent source = input - 12 formula agrees).
* 640x640 (the 2023mar fixed size) would add 67% more anchors, would not match the host reference geometry (its detections differ by up to ~70 px on noise), and is therefore **not used**. `make_npu_reference.py` refuses a fixed 640x640 model.
* RKNN input is **uint8 NHWC, BGR, 0..255** with conversion `mean 0 / std 1` (so the graph sees the same raw values as in ONNX). SFace input is RGB uint8 NHWC 112x112 (the graph normalises itself), as in `RknnSFaceRunner`.
* The conversion script today carries only the SFace profile; a YuNet profile (static `input_size_list` 1x3x384x640, BGR, mean 0/std 1, FP16, rk3588, output names kept) must be added before the approved conversion (`FACE_RKNN_CONVERSION_READINESS.md`). The YuNet runner refuses a model whose input is not NHWC 640x384x3, which does not have 12 outputs named `cls_/obj_/bbox_/kps_` x {8,16,32}, or whose element counts are not those of the 640x384 anchor grid.

## 3. Package identity (built on the host, 27 Nov 2026)

| item | value |
|---|---|
| Package | `stage_npu_smoke_20261127b/npu_smoke_20261127b.tar.gz`, SHA-256 **`faf99ac1e1dbc405f6a103cf8e7b4eb339fec3b1dec70d3e444382cb795612fe`** (deterministic tar: rebuilding gives the same hash) |
| Contents | `npu_smoke/face_npu_smoke`, `npu_smoke/run_npu_smoke.sh`, `npu_smoke/SHA256SUMS` |
| `face_npu_smoke` (aarch64, dynamic) | SHA-256 `d23e0eb2db7682575c2a45bdc8e1fb5437d00d46002b8c2e40b1c2fc9d16a9df`; cross-built with the existing SDK configuration (`ENABLE_FACE_MODELS=ON`, separate build dir `build_xt5_npusmoke`); needs `librknnrt.so`, `libsqlite3.so.0`, `libturbojpeg.so.0`, glibc <= 2.27, all in the extension's `bin`/`lib` or `/usr/lib` (the run script sets `LD_LIBRARY_PATH` for the child process only) |
| `run_npu_smoke.sh` | SHA-256 `dcaaddcb4edb80070b7d01586b695976ede9ab98c3beb08c4241902c7af0645d` |
| NOT in the package | RKNN models, evaluation images, ONNX reference, manifest: separate approved files, each with its SHA-256 recorded in the approval record |
| Source of truth | `src/tools/face_npu_smoke{,_core,_rknn}.{h,cpp}`, `libs/visual-memory/tests/test_face_npu_smoke.cpp`, `scripts/face/make_npu_reference.py`, `scripts/xt5/{build_npu_smoke_package.sh,run_npu_smoke.sh}` (uncommitted tree) |

## 4. Host verification done

* `face_npu_smoke_tests` (comparison core + YuNet RKNN runner against a **stub** RKNN runtime; no NPU, no weights, no faces): **5/5 pass** (self-test of the comparison accepts identical outputs and rejects NaN embeddings, 40 px shifted boxes and a wrong embedding space; hash gate before `rknn_init`, core 2 pinned, outputs matched by name, wrong shape / unnamed outputs / wrong element count / missing file refused and the context destroyed; manifest refuses any core but 2, a missing approval reference and bad hashes).
* `scripts/face/tests` (Python): 37 pass, including `make_npu_reference.py` refusing without an approval record, refusing non-640x360 images and a fixed 640x640 detector, and writing a reference from stand-in models.
* Library suite and the ONNX host tests are unaffected (separate targets; no existing source file was changed except one CMake block).
* Not verified (no hardware): real RKNN behaviour, output names preserved by the conversion, FP16 numeric agreement, latency, NPU load, device-side TurboJPEG decode vs the host's libjpeg decode (a +/-1 LSB IDCT difference is possible; the thresholds have far more margin than that).

## 5. Pass / fail criteria (PROPOSED, for owner confirmation)

PASS needs all of: every model/image/reference hash matches; every reference face scoring >= 0.60 detected and no device face >= 0.60 without a reference match; box IoU >= 0.90; landmark error <= 2 px; score delta <= 0.05; identical quality-gate verdict per face; per-face embedding cosine to the ONNX embedding >= 0.999; no NaN / Inf / zero / wrong-size output at any stage (`embedding_failed` / `invalid_detection` count must be 0); repeat runs bit-stable (cosine >= 0.99999); with >= 3 matched accepted faces: pairwise similarity |delta| <= 0.02, Kendall tau >= 0.98, identical nearest neighbour for every face. Exit codes: 0 pass, 1 comparison failed, 2 usage/manifest, 3 model gate / NPU init, 4 image/reference/report.
Timing and resources are reported, not gated: decode, YuNet incl. decode/NMS, align, SFace, total per image (p50 / p95 / max over `repeat` timed runs after one warm-up); VmRSS / VmHWM; NPU load and thermal_zone0 before and after.
Expected scale (an expectation, not a measurement): two RKNN contexts, a few tens of MB of process memory; NPU load only on core 2 for a few hundred milliseconds in total. Record the real values.

## 6. Exact device procedure (do not execute without the approvals in section 7)

Host, in a prepared work directory `W` (not the repo):
1. Approvals present (section 7). Convert with the approved procedure; keep the conversion logs and hashes. Record `sha256sum yunet_640x384_fp16.rknn sface_fp16.rknn`.
2. `python3 scripts/face/make_npu_reference.py --yunet face_detection_yunet_2026may.onnx --sface face_recognition_sface_2021dec.onnx --approvals approvals.json --images IMGS --out OUT --yunet-rknn /storage/sd/npu_smoke/yunet_640x384_fp16.rknn --sface-rknn /storage/sd/npu_smoke/sface_fp16.rknn --approval-reference "<approval id>"`; edit `OUT/npu_smoke_manifest.template.json` into `npu_smoke_manifest.json` (fill the two RKNN SHA-256 values and the approval reference; no `REPLACE_ME` may remain).
3. `sha256sum` every file to be copied (package, two models, reference, manifest, images) and keep the list as the device-file hash list.
4. Baseline reading (read-only, from the host): `curl -s http://192.168.0.165:20300/api/vm/status` (`capture.fps` ~29, `errors []`, `runtime.stage1.database_failures` count noted), `/api/pop/system` (npu_load, thermal), and the active config hash `2a03d0f0…4c3c` via the DWS file API. Write them down.

Device (SSH file copy with `sshpass -f ~/.bsp_pw`, root shell through the existing telnet flow; **never** the `#REBOOT` line, never `reboot`, never the supervisor):
5. Create the one directory and copy: `ssh`/`scp` the package, the two `.rknn`, `npu_reference.json`, `npu_smoke_manifest.json` to `/storage/sd/npu_smoke/` and the images to `/storage/sd/npu_smoke/images/` (the directory names in the manifest).
6. Root shell: `cd /storage/sd/npu_smoke && sha256sum package` against the recorded hash, `tar xzf npu_smoke_20261127b.tar.gz` (creates `npu_smoke/`; move the three files next to the models, or run with the extracted directory as cwd and absolute manifest paths; the script requires cwd under `/storage/sd/npu_smoke`), `sha256sum` every other file against the host list. Any mismatch: stop.
7. `sh run_npu_smoke.sh selftest` (no model, no NPU): expect `SELF-TEST OK`.
8. `sh run_npu_smoke.sh describe npu_smoke_manifest.json`: loads both models on core 2 and prints tensor names and sizes; no image. This proves the hash gate, `rknn_init`, core pinning and the YuNet output names. Stop here if it refuses and report the message.
9. From the host while step 10 runs: poll `/api/vm/status` every 2 s (capture fps, errors, `database_failures`) and `/api/pop/system` (thermal, npu_load).
10. `sh run_npu_smoke.sh run npu_smoke_manifest.json`: writes `npu_smoke_report.json` and `run_<timestamp>.log`; prints the verdict and failures.
11. Pull `npu_smoke_report.json` and the log to the host (scp) and re-read the baseline of step 4. Compare: config hash unchanged, no new `database_failures`, `errors []`, Argus fps back to ~29, `vm_api_server` pid unchanged.

**Abort immediately** (do nothing further, leave files in place, report) if: Argus capture fps < 27 in any poll, `/api/vm/status` `errors` non-empty, thermal > 70 C, any service restart or pid change, any change of the config hash, a new `database_failures`, a hash mismatch at any step, the tool exits 3 or 4, or the device shows any sign of instability. The tool itself is bounded (a few images x `repeat` runs, seconds in total).

## 7. Approvals required before any of this runs on the XT5 (none granted)

1. The signed model-use decision for exactly: YuNet 2026may `ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0` and SFace 2021dec `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` (`FACE_MODEL_USE_DECISION_YUNET_SFACE.md`), covering **conversion to RKNN** and **on-device evaluation**. The decision doc's current scope says host-only; device evaluation is an additional scope.
2. The approved RKNN files (their own SHA-256 values and the conversion logs) after a successful host ONNX evaluation and the host ONNX-vs-RKNN comparison (`compare_onnx_rknn.py`).
3. The approved static evaluation images with consent that covers copying them to the player's SD card (VFAT: deletion does not erase), a named custodian, retention and deletion.
4. Separate owner approval of this exact procedure and the pass/fail thresholds in section 5 (they are proposals, not derived from documentation).
5. No reboot, restart or install is requested by this test. If the owner wants any, that is a different approval.

## 8. Rollback and cleanup

There is nothing to roll back in the installed system: no install, no config or database change, no service touched. Baseline 3 stays installed and `argus-ext-1795607988.zip` remains the documented rollback of Baseline 3 (`FACE_ALLOCATOR_BASELINE_3.md`).
The test leaves only files under `/storage/sd/npu_smoke/`. Remove them **individually** (never `rm -r`): `face_npu_smoke`, `run_npu_smoke.sh`, `SHA256SUMS`, `npu_smoke_20261127b.tar.gz`, the two `.rknn` files, `npu_reference.json` (contains embeddings of the approved participants), `npu_smoke_manifest.json`, `npu_smoke_report.json`, each `run_*.log`, each image listed in the reference, then `rmdir` the `images` directory and `/storage/sd/npu_smoke` (which succeeds only when empty). Because the card is VFAT, deletion does not erase the data; retention/deletion rules of the approved media apply, and the images and reference should be removed as soon as the report has been pulled. Leaving the files in place is also harmless (nothing runs them automatically).

## 9. Known gaps / honest caveats
* This is the first test of the YuNet RKNN runner: the output-name assumption (the converter must keep the ONNX names `cls_8 ... kps_32`) is checked by `--describe` and refused otherwise.
* The reference JPEG decode (host libjpeg via OpenCV) and the device decode (TurboJPEG) may differ by one LSB per pixel.
* A 3-face minimum is needed for the ranking comparison; the dataset of the first evaluation (two people, six images) is enough for that only if >= 3 faces are accepted.
* Nothing here is an accuracy claim: it compares the NPU with the ONNX reference on a handful of approved images.

## Provisional safety limits checked against existing device readings (2026-11-27; source: `hw_validation_20261123_face/alloc_ab/arms/*_samples.jsonl`, 3,353 two-second samples from the 26 Nov allocator A/B, mixed API load, Argus + Weston running, no NPU smoke load)
* **Thermal (all zones, max over the whole run):** bigcore0 44.4, bigcore1 45.3, littlecore 43.5, soc 43.5, gpu 40.7, center 41.6, **npu 41.6 °C** (npu p50 39.8, p95 40.7). The 70 °C abort limit is ~25 °C above anything seen; keep it as the hard limit, and add a **55 °C warning** on any zone (stop the run, do not continue to the next image) because it would be ~10 °C above the highest normal reading. Sensors are the `*-thermal` zones reported by `/api/pop/system`; a smoke run must read the same zones before and during the test (idle baseline first). NPU-loaded temperatures are not measured yet.
* **Argus FPS (`capture.fps`):** p50 29, p5 29, p1 28; 3 of 3,344 samples (0.09 %) were below 27 (25, 25, 21 in one 6 s window at the end of the T2 sustained phase, under 4 API clients plus PoP). A single-sample trigger would therefore false-abort on rare load glitches: use **two consecutive polls below 27** (2 s apart) as the abort condition, keep the 27 threshold, and record the baseline fps for 60 s before starting.

## Owner decision (2026-11-27): smoke-test safety rules and provisional numerical criteria — APPROVED
Covers the safety rules and provisional criteria only. It does NOT authorise converting uncleared weights, processing real face images, enabling biometric indexing, running the smoke test on the XT5, replacing the installed extension, commit or push. Baseline 3 unchanged.

**Thermal.** Any relevant zone >= 55 °C: stop the smoke workload gracefully, record zone and temperature, collect diagnostics. >= 70 °C: abort immediately. No change to throttling, kernel settings or cooling. Report the full temperature history and the maximum per monitored zone.
**FPS.** 60 s Argus FPS baseline; poll once per second; stop if FPS < 27 on two consecutive polls after the baseline. Stop immediately on sustained capture failure, NPU runtime failure or serious player instability. Preserve the original Argus and Proof-of-Play configuration.
**Numerical (provisional engineering targets, not final acceptance thresholds for the pretrained models):** raw output cosine >= 0.999; SFace embedding cosine >= 0.999; pairwise similarity difference <= 0.02; all outputs finite; existing proposed box/landmark tolerances (`compare_onnx_rknn.py`) provisionally; investigate ranking changes, separating genuine mismatches from near-tied candidates.
**Watch list:** (1) RGB vs BGR (YuNet = BGR, SFace = RGB); (2) input range/normalisation (both 0..255 raw, graph normalises where applicable); (3) FP16 stability with the correct input range; (4) detector output tensor layout (the decision text says RetinaFace; the model in scope is YuNet 2026may, outputs cls/obj/bbox/kps at strides 8/16/32, order checked by `--describe`; RetinaFace applies only to the mock/earlier runner); (5) symmetric 12-pixel top/bottom padding (640x360 -> 640x384); (6) mapping back to the original 640x360 image.
**Still required before real-model validation:** separate model-use clearance, approved test media, explicit hardware execution approval.
