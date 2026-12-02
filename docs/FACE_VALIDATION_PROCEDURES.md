# Face Search: real-model validation procedures (prepared; nothing here has been run on real faces)

All tools are in `scripts/face/validation/` and `scripts/face/`. They were exercised with **synthetic data only**: `scripts/face/validation/selftest.py` (14 / 14 checks: refusal of ineligible data, retrieval and RGB / BGR machinery, detector pipeline smoke, ONNX-vs-RKNN on the random-weight stand-in, performance harness, purge verification).
Those self-tests prove the procedures run and refuse what they must refuse; they produce **no accuracy figure and no threshold**, and no production similarity threshold may be taken from synthetic or random-weight results.

## 0. Gates (all must hold before a real-model step)
| gate | evidence |
|---|---|
| G1 licence review approved for the model in use | `docs/FACE_MODELS_COMPLIANCE.md` plus BrightSign's written decision |
| G2 approved dataset | `manifest_check.py M.json` prints `ELIGIBLE` (approval block, independent disjoint dev / eval identities, counts, 640x360) |
| G3 data-handling controls in place | `docs/FACE_TEST_MEDIA_REQUIREMENTS.md` section 4 (retention, access, encrypted storage, purge plan) |
| G4 for anything on the player: separate approval to install / reboot / configure | outside this document |
`allow_real_biometrics` stays false until G1-G3 are recorded; on the host the procedures below use files, not `faces.db`.

## 1. ONNX versus RKNN FP16 numerical comparison  (`onnx_vs_rknn_compare.py`, rknn venv, toolkit 2.3.0)
1. Synthetic first (no clearance needed with the stand-in): `onnx_vs_rknn_compare.py --onnx standin_random_weights.onnx --build-fp16 --licence-cleared --synthetic 64 --work DIR`.
   Observed on the stand-in: cosine min 0.999999, max |difference| 0.0057, pairwise-cosine difference 1.5e-4, nearest neighbours preserved 100 %.
2. Real model (after G1): same command on the real ONNX, then with approved aligned crops: `--crops CROPS.npz --manifest M.json`. The script refuses `--build-fp16` for a real file without `--licence-cleared` and refuses real crops without an eligible manifest.
3. On the player (after G4): dump the runner's output vectors (float32 `.npy`, same order as the crops) and compare with `--rknn-dump outputs.npy`: this separates conversion error from NPU-runtime error.
4. Suggested review criteria (to be agreed before looking at the result): per-sample cosine >= 0.999, pairwise cosine difference <= 0.01, top-1 nearest neighbour preserved >= 99 %. FP16 only: INT8 needs approved calibration data and a new comparison.

## 2. RGB versus BGR verification
* **SFace** (`rgb_bgr_check.py --onnx SFACE.onnx --crops CROPS.npz --manifest M.json`): the same aligned eval crops are embedded in RGB and in BGR order and the AUC / EER of genuine versus impostor pairs compared, with a bootstrap over identities. Verdict `RGB` or `BGR` only if the 95 % interval of AUC(rgb) - AUC(bgr) excludes 0, else `INCONCLUSIVE` (keep RGB, the reference wrapper's order). Self-test: a toy embedder that only trusts channel 0 is identified correctly.
* **RetinaFace**: the upstream model was trained on BGR images minus (104,117,123); our shipped RKNN bakes that mean in and Argus feeds RGB. `detector_eval.py --orders rgb,bgr` measures recall, landmark error and alignment deviation in both orders; the C++ detector has an explicit `detector_channel_order` (`rgb` default = Argus) which is part of the stored pipeline identity (`whole320-bgr`). Choose by measurement, never by assumption; do not change Argus.

## 3. Detection and alignment quality; whole frame versus tiles  (`detector_eval.py`)
`detector_eval.py --onnx RetinaFace_mobile320.onnx --manifest M.json --images DIR --modes whole,tiles --orders rgb,bgr --json OUT` (reference detector = the zoo ONNX behind our shipped RKNN, validated against the C++ decode). On the EVAL subset it reports per mode and order: **recall by size bucket** (IoU >= 0.5), **false positives per no-face frame**, **landmark NME** (normalised by the inter-ocular distance), **alignment deviation** from the ground-truth alignment (scale ratio, roll difference, eye-centre shift in the 112 px crop), inferences per frame and host latency.
Pre-register the decision rule before looking at eval results, for example: tiles are adopted only if they raise recall of faces that pass the 40 px gate, or lower the landmark NME, by more than the annotation noise (second-annotator disagreement), and without more than a stated increase in false positives; otherwise whole frame stays. Landmark error matters because a 1-2 px landmark error is a larger fraction of a 22 px whole-frame face than of a 45 px tile face.

## 4. Same-face versus different-face retrieval; false and missed matches  (`retrieval_eval.py`)
Pipeline on the host with approved frames: detect -> align -> SFace -> `EMB.npz` (vectors, identity, frame, ad, bucket, subset) -> `retrieval_eval.py --embeddings EMB.npz --manifest M.json --target-fmr 0.001`.
* The candidate threshold is chosen on **dev only** (the cosine value at which dev impostor pairs reach the target false-match rate) and **reported on eval**; it is never tuned on the data it is reported on.
* Reported on eval: AUC, EER, **false-match rate** (with 95 % Wilson interval and the number of false matches), **missed-match rate** (FNMR, with interval), missed-match rate **across advertisements** and **per size bucket**, **rank-1 / rank-5 identification**. Pairs are always between different frames.
* Reported intervals are **identity-bootstrap** intervals (people resampled) next to the naive pair interval, with the design effect, the number of identities and, if no false match occurs, zero-failure bounds under identity-pair and disjoint-pair units (`stat_bounds.py`; `docs/FACE_DATA_LIFECYCLE.md` section 8). A rule of three over face pairs is not valid. The dev threshold's exceedance count is checked (>= 10).
* Output is an **operating point at a stated false-match rate** with its identity counts and statistical reach, not an identity verdict. Choosing the production operating point, and whether to use a threshold at all, is a product decision after review.
* An ineligible manifest stops the run with exit code 2 and no numbers.

## 5. NPU performance, RSS and latency on the player  (`face_perf_matrix.py`, after G4)
`face_perf_matrix.py --api http://PLAYER:20300 --session SID --out DIR --i-have-approval REF --limit 30 --queries 30` (read-mostly: it starts one bounded backfill on the approved session and changes no configuration).
Phases: **A** baseline with the face models not loaded (verifies lazy loading) -> **B** bounded backfill (RSS growth, NPU load per core, CPU, per-frame time, queue, drops, errors, Argus FPS) -> **C** on-demand detect and search latency (p50 / p95 / max, client side) -> **D** idle release (models unloaded, RSS back).
Repeat the matrix of the object-indexing work for the interaction cases: faces off / faces on / faces + object indexing on both sources, each at least 5 minutes with the advertisement looping: Argus FPS (29), Weston preview FPS, D5 verdicts, NPU load per core (faces on core 2), RSS and PSS of `vm_api_server`, SD writes, `skipped_stale` and drops.
Additionally record: NPU / CMA memory before and after loading the face models (`/proc/meminfo`, NPU memory interfaces), `models_loaded` transitions, and the process RSS after idle release. Hardware numbers replace every estimate in `docs/FACE_SEARCH_HW_PLAN.md`.

## 6. Final hardware-validation procedure (each step needs approval; stop on any failed check)
1. **Preconditions**: G1-G3 recorded; evaluation host and player prepared; shortened retention configured; rollback packages, config and database backups preserved exactly as for the previous installs (pre-install quiesced backups with SHA-256, `objects.db.pre-v3`, both PoP databases, config, autorun).
2. **Host stages first** (no player): sections 1-4 on approved frames. Stop if the gates (cosine, recall, FMR bound) fail their pre-registered criteria.
3. **Build** a package with `ENABLE_FACE_MODELS=ON`, the approved `.rknn` files, `faces.enabled=false`; verify the squashfs and SHA-256; record file names and hashes. No install.
4. **Install** (approval): one controlled reboot, faces still disabled; regression: camera and Argus FPS, Visual Memory, Visual / Object Search, Phase 2 history, D5 correct / wrong / interrupted, presentation resumption, no new errors; keep `database_failures` visible.
5. **Enable** faces for the approved evaluation advertisement only (explicit `allow_real_biometrics`, short retention), run the bounded backfill, check parity: device embeddings versus host ONNX on the same crops (section 1 step 3) and host-versus-device retrieval agreement.
6. **Performance matrix** (section 5) and the retrieval / detection results on device frames.
7. **End of run**: disable faces, `POST /faces/purge` (all), shorten and prune Proof-of-Play history of the evaluation sessions, remove host copies, run `purge_verify.py verify`, restore the baseline configuration, confirm no regression, archive only aggregate results.
8. **Report** real results only, with data sizes, confidence intervals and the statistical reach; no threshold or model tuning on eval data that is then reported as accuracy; state which decisions remain open.

## 7. Stop conditions
Any of: manifest not eligible; an unapproved person or advertisement in the data; a copy outside the controlled locations; a failed purge verification; a regression of Argus FPS, D5 verdicts or presentation playback; the licence decision withdrawn.

## 8. Outstanding decisions (none is taken by this document)
1. BrightSign legal outcome on SFace (and on the RetinaFace weights already shipped).
2. The approved dataset, owner, consent basis and retention.
3. The pre-registered decision criteria of sections 1 and 3 and the accepted operating point (target false-match rate) of section 4.
4. Per-session purge: **implemented on the host** (`docs/FACE_DATA_LIFECYCLE.md`); still open: the PoP owner's evidence-retention policy, `secure_delete` for `pop.db` / `objects.db`, crypto-shredding before production use.
5. Whether INT8 is wanted at all (it needs approved calibration data and a new comparison).
