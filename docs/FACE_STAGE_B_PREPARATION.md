# Stage B preparation: real-face evaluation on Ubuntu, then XT5 (2026-11-28)

Host-only preparation. **No real face was processed, no volunteer media exists, nothing ran on the XT5, nothing was installed.** Models: YuNet 2026may (`ebafce4e…22f0f0`) and SFace 2021dec (`0ba9fbfa…c34e79`), unchanged; original approved YuNet RKNN `2cac533b…5034d` and SFace RKNN `2843ded3…b2a6` unchanged. Owner decision 2026-11-28: proceed with the original YuNet RKNN, no logits variant, no further synthetic XT5 descent. Baseline 3, production databases and the dashboard are untouched.

## 1. Readiness

| item | state |
|---|---|
| Model-use record | recorded owner decision `POC-FACE-MODELS-2026-11-27-STAGE-A` covers host evaluation, conversion and the standalone XT5 smoke with **generated non-face inputs**. It does **not** cover real human faces (separate media approval). Provenance questions stay open. |
| Ubuntu pipeline | **ready**: `scripts/face/stage_b_host_run.py` (one command, section 3), built from the existing `prepare_smoke_dataset.py`, `yunet_sface_host.py` pipeline and OpenCV reference; 6 new tests, Python face tests 62/62. |
| Manifest gate | **ready and demonstrated**: the unsigned template manifest is refused (exit 2) before any image or model is touched, nothing written; a complete manifest with unsigned model approval is refused with exit 3; output outside the manifest's `storage_path` or inside the repo is refused. |
| Real-model code path | exercised on **generated non-face** frames (a 31-frame synthetic dataset) with the real ONNX files and OpenCV 5.0.0 `FaceDetectorYN`/`FaceRecognizerSF` in self-test mode (watermarked): all stages ran, 0 detections, every face-level metric reported NOT_EXERCISED, 31 YuNet input tensors written with the 12 px bars. This proves the plumbing, not any face behaviour. |
| Probability acceptance (obj_/cls_) | refined: statuses PASS / FAIL / **NOT_EXERCISED**; empty candidate sets never PASS (section 2 of `FACE_YUNET_OBJ_FLOOR_INVESTIGATION.md` appended as section 9). |
| Media | **not started**: no volunteers, consent, manifest, custodian or storage exist (section 7). |
| XT5 real-face test | design only (section 5); needs a package change and a separate approval. |

## 2. Inputs required (all from the custodian, none exist yet)
`face_eval_manifest.json` (template: `docs/templates/face_eval_manifest.TEMPLATE.json`; kind `smoke_functional`, 6 scenarios A1 A2 B1 B2 AB NONE, pseudonyms P001/P002, human-checked box + 5 landmarks per face, SHA-256 per image, a complete approval block incl. `custodian`, `delete_by`, `storage_path`, `access_list`, `encrypted_storage: true`, participant consent references), the six photographs, and the access-controlled `storage_path` volume. `approvals.json` already holds the owner record for both ONNX files.

## 3. The one command (after the manifest exists)
```
cd argus-audience-measurement-extension
M=/home/sree/bs/sqlite_argus/face_models_quarantine
python3 scripts/face/stage_b_host_run.py \
  --manifest  <STORAGE_PATH>/face_eval_manifest.json --images <STORAGE_PATH>/images \
  --out       <STORAGE_PATH>/stage_b_run_001 \
  --yunet $M/yunet/face_detection_yunet_2026may.onnx --sface $M/sface/face_recognition_sface_2021dec.onnx \
  --approvals docs/approvals/approvals.json            # add --margin 0.05 (default) / --sizes 30,50,80,120 (default)
```
Order inside the run: gates (manifest, output location, both model approvals) → `prepare_smoke_dataset` (640x360 size ladder 30/50/80/120 px, ad scenes: Ad 1 = A, Ad 2 = A+B, absent-person scenes, no-face frame) → YuNet (symmetric 12 px pad at 640x384) + alignment + SFace → raw similarity → margin report → OpenCV reference → XT5 input files → hashes and custody addendum. Dry-run proof that it refuses: run the same command with the template manifest (exit 2, nothing written). A real run is refused for a manifest flagged `synthetic`; `--synthetic-selftest` is refused for a real one.

## 4. Outputs (all under `--out`, mode 0600/0700, never inside the repo)
| output | content |
|---|---|
| `frames/`, `smoke_frames_manifest.json`, `scene_index.json`, `custody_log.json` | the 640x360 test frames and which person is in which ad; custody log with deletion block |
| `analysis/detections.json` | every ONNX candidate down to score 0.05: box, score, 5 landmarks, accepted / rejection code, matched manifest identity (box IoU >= 0.3), margin flags; missed annotated faces counted in the report |
| `crops/` | aligned 112x112 RGB crops (PNG) of every alignable detection (check visually) |
| `analysis/embeddings.npz` | L2-normalised SFace vectors of accepted faces + labels |
| `analysis/similarity.json` | raw cosine, same-person and different-person pairs with face sizes and ads, per-group min/median/max, rank of the first same-person hit per probe. **No threshold, no match labels, no accuracy claim.** |
| `analysis/opencv_reference.json` | OpenCV `FaceDetectorYN` + `FaceRecognizerSF` vs our ONNX pipeline: box IoU, landmark px error (max of 5), score delta, embedding cosine; both ONNX placements (symmetric = device, top-left = OpenCV-native) so the placement effect is separated from implementation differences. NOT_EXERCISED if OpenCV detects nothing. |
| `analysis/margin_report.json` | faces whose detector score is within `--margin` of 0.25 (our decode), 0.60 (quality gate) or 0.90 (OpenCV default) |
| `xt5_inputs/` | `npu_realface_inputs.bin` (layout as `make_synthetic_inputs.py`, magic `NPUFAC01`), `yunet_in.npz`, `sface_in.npz`, `input_index.json`, `.sha256`. uint8-exact: YuNet 640x360 frames in the 640x384 canvas with zero bars (BGR), SFace 112x112 RGB aligned crops of every alignable detection. **These are biometric PII**: they live only in the approved `storage_path`; deleting them follows the manifest retention. |
| `stage_b_report.json` | summary, file hashes, custody. |

## 5. XT5 real-face test requirements (owner list) and design
Must verify: matching face counts and detections; box IoU; five-landmark differences; objectness and classification probability agreement (`obj_`, `cls_` with the provisional probability test, statuses PASS/FAIL/NOT_EXERCISED); detection-threshold crossings; post-NMS agreement; SFace embedding cosine agreement; same-person retrieval ranking; RKNN inference latency; device health (Argus fps, temperatures, database_failures, cleanup).

**Near-threshold coverage (the Stage A gap).** Stage A never produced a score above 0.125, so the decision region is untested on the device. The real-face run must exercise candidates near 0.25 / 0.60 / 0.90. From the approved photographs, with no extra people: (1) the controlled **size ladder** (30 / 50 / 80 / 120 px, down-scaled only) puts the same face at falling detector scores; (2) **Gaussian blur and mild down-up resampling** of the approved photographs (derived and recorded in the custody log) lower scores further; (3) the manifest's second photograph per person with a **different pose/light** supplies naturally weaker detections; (4) the host **margin report** lists the actual frames whose ONNX score is within 0.05 of a threshold; only those are claimed as boundary tests, and the run reports how many exist (if zero, boundary agreement is NOT_EXERCISED and must be said). Additional volunteer images for pose extremes need to be in the manifest before collection (sections 7).

**Native NPU dump comparison.** The comparison must use the **identical** inputs (`xt5_inputs/`) and dump the raw 12 YuNet tensors and the SFace `fc1` as the synthetic mode does, then `compare_device_dump.py` / `analyze_obj_floor.prob_acceptance` against the saved ONNX references. The approved `npu_smoke_20261127c` binary cannot do this unchanged: its `--synthetic` mode only accepts magic `NPUSYN01` and is gated for generated non-face inputs; its image mode (`npu_reference.json`) compares decoded faces and embeddings but does not dump raw `obj_`/`cls_` tensors. Options, both needing the owner's approval: **(a, recommended)** a minimal package `…d` whose synthetic path additionally accepts `NPUFAC01` behind a separate real-face gate (media approval reference, manifest hash, hardware approval, inputs hash), keeping every safety rule (hash before `rknn_init`, core 2, 60 s baseline, two polls < 27 fps, 55/70 °C, status-API failure rule) and producing a new package SHA-256; **(b)** the existing image mode on the same approved JPEG frames (no raw-tensor dump, so `obj_`/`cls_` agreement and threshold crossings would only be inferred from decoded faces). Because a root-shell descent is needed (VFAT `noexec`; stage the binary in `/usr/local` tmpfs), plan one controlled descent and the earlier staging procedure (`FACE_XT5_STAGE_A_RESULTS.md`). **Nothing here may run before the Ubuntu results are reviewed and a separate hardware approval names the package and every file hash.**

## 6. Verification done now (no real faces)
* `python3 -m unittest discover -s scripts/face/tests`: **62/62** (14 in `test_obj_acceptance.py`, 6 in `test_stage_b_host_run.py`: template refused before anything, unsigned model approval = exit 3, output outside `storage_path`/inside repo refused, real run refuses a synthetic manifest, full synthetic end-to-end with stand-in models, 0600 modes, magic, symmetric bars, no threshold in similarity output).
* Manual: unsigned template dry-run refused (exit 2, nothing written); real ONNX + OpenCV 5.0.0 on the generated non-face dataset in watermarked self-test mode: stages ran, OpenCV loaded both models (`FaceDetectorYN`, `FaceRecognizerSF`), no face detected, similarity and OpenCV agreement reported NOT_EXERCISED. No C++ was changed.

## 7. Remaining blockers and media collection status
**Not started; nothing collected.** Needed before one real image is read: two consenting adult volunteers (signed consent per `docs/templates/face_eval_consent_form.md`: purpose, processed data incl. embeddings and similarity scores, no sharing, withdrawal and deletion rights); a named **custodian**; encrypted access-controlled storage with an access list; retention end date and deletion procedure (SQLite/FAT deletion does not erase raw SD blocks: dedicated card with destruction/erase procedure for the XT5 step); privacy/legal permission for biometric processing of these two people; the completed manifest (incl. optional extra pose / small-size images to create near-threshold cases); then a **separate XT5 real-face approval** naming package (option a or b), RKNN hashes, the inputs hash and the near-threshold plan. Checklist: `docs/FACE_MEDIA_COLLECTION_CHECKLIST.md`.

## compare_realface_dump.py (host comparison of the XT5 real-face dump)

`scripts/face/compare_realface_dump.py --yunet-onnx Y --sface-onnx S --inputs-dir <xt5_inputs> --dump <npu_realface_outputs.npz> [--report device_report.json] [--detections analysis/detections.json] --json OUT`
compares the 12 YuNet tensors and `fc1` from `face_npu_smoke --realface` with ONNX Runtime on the identical inputs. Header on record: *Stage A obj_8/16/32 raw-cosine FAIL preserved; criteria not weakened.*

* Each metric has its own PASS / FAIL / NOT_EXERCISED (with reason); verdict PASS only if every required metric was exercised and passed, INCOMPLETE if a required one was NOT_EXERCISED and none failed, otherwise FAIL.
* YuNet metrics: shapes/finite, bbox/kps raw cosine (required), cls/obj raw cosine (reported per tensor, not required: the probability tensors are judged by `prob_acceptance`: relative error, background error, threshold crossings at 0.25/0.6/0.9, tie-aware candidate ranking), objectness-floor effect (device share at 0.0018310546875 per stride; ONNX anchors with obj >= 0.0625 pushed to the floor = FAIL; NOT_EXERCISED when no such anchor exists), post-NMS face counts, detection score delta, box IoU, landmark px error, per-tensor abs/rel error.
* SFace metrics: shape/finite/L2 normalisation, per-embedding cosine >= 0.999, pairwise similarity delta <= 0.02, same- vs different-person similarity (descriptive; identities from `detections.json` gt; no threshold is derived from two people), nearest-neighbour agreement (NOT_EXERCISED below 3 embeddings or 2 identities); latency copied from the device report.
* Refuses (exit via SystemExit) a dump with missing/extra arrays or shapes that differ from ONNX; NaN is a FAIL, not a refusal. Output JSON is 0600; stdout prints only verdict and metric names; no tensors, embeddings or coordinates are printed.
* Tests: `scripts/face/tests/test_compare_realface_dump.py` (fabricated tensors only).

## Independent review of compare_realface_dump.py (2026-11-28)
Three defects found and fixed (tests added, Python face suite 78/78): (1) a device false positive on a frame where ONNX decodes no face was reported NOT_EXERCISED and is now FAIL; (2) NaN/Inf in cls/obj left the relative-error, background, threshold-crossing and ranking metrics at PASS (Python `max()` ignores NaN) and they now FAIL; (3) zero SFace embeddings crashed the script and is now NOT_EXERCISED. Added `sface.identity_ranking` (non-required, pseudonyms and ranks only). Open reading for owner confirmation: cls/obj raw cosine is reported but not required (probability metrics decide), the Stage A FAIL header is kept. Known limits: metrics are aggregated over all frames (no per-size-ladder breakdown); the real-model main() path is untested; ranking agreement uses ONNX-side candidates only (false candidates are caught by threshold-crossing and face-count metrics).
