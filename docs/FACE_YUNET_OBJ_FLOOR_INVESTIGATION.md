# YuNet RKNN `obj_*` floor: host-only investigation (2026-11-28)

Follow-up to the Stage A result in `FACE_XT5_STAGE_A_RESULTS.md` (kept unchanged: **`obj_8/16/32` FAIL the cosine >= 0.999 criterion**). Host only: no XT5 access, no real faces, approved RKNN files untouched, nothing committed. Evidence: `hw_validation_20261123_face/stage_a_synth_20261127/device3/{npu_synth_outputs.npz,obj_floor_analysis.json}`; scripts `scripts/face/analyze_obj_floor.py`, `yunet_obj_experiments.py`, test `scripts/face/tests/test_obj_acceptance.py` (Python face tests 48/48).

## 1. What the device output actually is (Task 1; measured)
Input: 8 generated non-face frames (640x384, BGR 0..255). ONNX Runtime FP32 reference vs the saved XT5 dump.

| head | ONNX min / max / mean | device min / max / mean | device == min value | ONNX < 0.0018 | device unique values | obj > 0.005: n, Pearson, max rel err |
|---|---|---|---|---|---|---|
| obj_8 (30,720 anchors) | 0 / 0.0376 / 3.0e-4 | **0.0018311** / 0.0376 / 1.97e-3 | 29,325 (95.5 %) | 95.4 % | 331 | 418, 0.99996, 2.65 % |
| obj_16 (7,680) | 0 / 0.0169 / 9e-5 | 0.0018311 / 0.0168 / 1.84e-3 | 7,631 (99.4 %) | 99.3 % | 39 | 9, 0.99998, 0.66 % |
| obj_32 (1,920) | 0 / 0.0072 / 1.6e-4 | 0.0018311 / 0.0072 / 1.86e-3 | 1,886 (98.2 %) | 98.1 % | 23 | 6, 0.9987, 3.6 % |

* **The floor is a hard lower clamp, not rounding.** The device minimum is exactly `0.0018310546875` (FP16 bits `0x1780`, round-trips exactly) in all three heads and in all 8 inputs; **no device value is ever below it**, while 95-99 % of ONNX values are below it (down to ~1e-7, and 0.0). The device is not constant: the other 331 / 39 / 23 distinct values follow ONNX closely.
* **Above the floor the device is accurate**: by ONNX range, relative error median 0.3-0.5 % for 0.0018-0.05 (abs error max 3.2e-4); error is larger only in the transition knee just above the floor (0.002-0.005; up to 5.3 % relative, 9e-5 absolute).
* **Below ~0.0018 the device value is the floor**: absolute error there is simply `0.0018311 - p` (up to 0.00183).
* **Decoder level** (`score = sqrt(clip(cls)*clip(obj))`, our `yunet_decode`/`face_yunet.cpp`, threshold 0.25 default; OpenCV `FaceDetectorYN` demo default 0.9): anchors lost/added in the device output at thresholds 0.1, 0.25, 0.5, 0.6, 0.9: **0 / 0**. At 0.05: 1 anchor lost (borderline). Maximum score difference over all anchors 0.0417 (worst case `sqrt(1 * 0.0018311) = 0.0428`). Top-1 anchor identical on the 4 inputs whose ONNX top score is >= 0.076; on the 4 inputs whose ONNX top score is only 0.0065-0.0124 the device top is a floor-driven value (0.038-0.042): irrelevant at a 0.25 threshold. Spearman over the 218 anchors with ONNX score >= 0.05: 0.9997.
* **Limit of this data:** the largest ONNX `obj` is 0.0376 and the largest score 0.125. **No anchor has score near 0.25-0.9**, so the generated inputs say nothing about agreement in the decision region.
* `cls_*` (same ConvSigmoid construction) has ONNX minimum 0.2 on these inputs, so a floor on `cls` would not show; it is **untested** below ~0.002.

## 2. Mechanism (Task 2)
Measured/derived on the host:
1. **The floor equals the sigmoid of a pre-activation of about -6.30.** `logit(0.0018310546875) = -6.3010`; `sigmoid(-6.3) = 0.0018329` (FP16 neighbours 0x1780 = 0.00183105 and 0x1781 = 0.00183201). The ONNX pre-sigmoid values (outputs of the obj conv, tensors `327/339/351`) on these inputs range **-37.9 ... -3.2** (obj_8; p50 -15.6), -18.3 ... -4.1 (obj_16), -18.3 ... -4.9 (obj_32); 95.4 / 99.3 / 98.1 % are below -6.30 (equal to the fractions below the floor). All device values correspond to a logit of at least -6.30 and agree with ONNX above it.
2. **The heads are tiny and not suspect numerically.** Each obj head is `Conv3x3 (conv1) -> Conv3x3 (conv2, 1 output channel) -> Transpose -> Reshape -> Sigmoid`; conv2 bias -1.91 / -0.147 / -0.119 (not a large negative bias), conv2 weight |max| 2.4-3.3. FP16 itself represents these logits and probabilities easily (FP16 spacing at the floor 9.5e-7; FP16 reaches 6e-8 subnormals), so FP16 precision of the output **does not explain a floor at 0.00183**.
3. **RKNN build log (toolkit 2.3.0, rk3588, opt level 3):** the compiler fuses each 1-channel 3x3 conv with its sigmoid into one NPU op `ConvSigmoid FLOAT16 NPU` (obj heads: `Conv_67/69/71`; cls heads `Conv_55/57/59` likewise), after `swap_reshape_sigmoid` and `fuse_transpose_reshape` rewrites; `conv_eltwise_activation_fuse = 1`. This matches "sigmoid computed inside the NPU conv unit by a lookup/approximation with a limited input range", and the clamp at about -6.3 fits that picture. **That is an inference** (the toolkit's activation implementation is not documented to us).
4. **x86 simulator does not show it** at any optimisation level 0, 1, 2 or 3 (obj min 0.0, cosine 0.9996-0.99999 on the same inputs; `accuracy_analysis` on the simulator: obj cosine 0.99964 / 0.99994 / 0.99963 at the Reshape outputs). So the behaviour is hardware/runtime-specific and **cannot be reproduced or localised layer by layer without the device**. The `accuracy_analysis` device mode was not used (not permitted).
5. **The four `transpose: infos length != step_size length` messages** are emitted by the RKNN compiler for the `bbox_8/16`, `kps_8/16` heads only (previous work); they are **not** on the obj heads, their outputs are accurate on the device (cosine >= 0.99998), and they are independent of the obj floor. No evidence links them.
6. **Rockchip issue #565** (fetched 2026-11-28; "FP16: a single Conv output channel is computed as a constant on RV1126B (correct in INT8 and in the simulator)", Toolkit 2.3.2, **RV1126B**, YOLOv7-tiny-style head): the objectness channel is a flat ~0.0018 after sigmoid, the pre-sigmoid logits are "far too negative (max about -10 vs simulator +2.6)" i.e. **positive contributions appear lost**, the channel has a large negative bias (about -10), the issue persists at optimisation levels 0/1, with the ConvSigmoid fusion removed, correct in INT8, no maintainer answer in the thread (0 comments). Similarities: ~0.0018 post-sigmoid value (which is also sigmoid(-6.3)), FP16, device-only, simulator-correct. **Differences:** different SoC (RV1126B vs RK3588), a large negative bias (ours -0.1 to -1.9), and above all in our data the device tracks ONNX where the logit exceeds -6.3 (433 anchors above 0.005, up to p = 0.0376, i.e. logit -3.2, within 3 %), so positive contributions are **not** lost; only the low tail is clamped. Not shown to be the same defect; at most the same value 0.0018 hints at a shared saturation at logit -6.3. Their "sigmoid removed, still constant" observation (if it also holds for us) would mean the clamp is in the conv output path and a logits export would not help: this is an open risk for fix (a).

## 3. Numerical artefact or real output defect? (Task 2 conclusion)
**It is a genuine device-side output deviation (a saturation of the NPU's sigmoid path at an input of about -6.3), but it is benign for the detector as long as the decision region lies far above it.** It is not a comparison artefact: the device really never outputs less than 0.00183, and the cosine metric is correctly flagging that the tensor *shape* differs from ONNX in the 95-99 % near-zero tail. For the decoder's score threshold of 0.25 an anchor needs `cls*obj >= 0.0625`, i.e. `obj >= 0.0625` (cls <= 1), which is 34x above the floor and in a region where the device relative error was <= 3.6 % (measured only down to obj = 0.0376 on these inputs). The floor can neither remove a true face (it only raises tiny values) nor create a detection (max floor-induced score 0.0428 << 0.25).

## 4. Host-only corrections evaluated (Task 3)
New artefacts (experiments only, never executed anywhere, approved files unchanged; `../face_models_quarantine/rknn_out_experiments/`):

| artefact | SHA-256 |
|---|---|
| `yunet_2026may_objlogits.onnx` (the 3 pre-Sigmoid obj tensors exported as `obj_8/16/32`; everything else identical; checker OK) | `537ec73a622c3ecda3f1a81199fd8dd649003bc0cfb53baca4cac0a7efe9de7e` |
| `yunet_2026may_objlogits_640x384_fp16.rknn` (836,895 B, rk3588, toolkit 2.3.0; + `.provenance.json`) | `59fab97585230f4a7eb1eb768d9ae4f65666473b57869ff6158e05cbf36c43f1` |

Approved reference (unchanged): `yunet_2026may_640x384_fp16.rknn` `2cac533b…5034d`.

| candidate | result on host (simulator, generated tensors) | assessment |
|---|---|---|
| (b) optimisation_level 0/1/2/3, original model | identical outputs at all four levels, no floor (min 0.0) | host cannot distinguish them; the toolkit options do not remove the NPU fusion (issue #565 also reports no effect of levels 0/1) |
| (a) logits export, sigmoid on CPU | logits track ONNX (min -37.84 vs -37.88; max error 0.029 for logit > -8); CPU sigmoid applied afterwards gives the same cosine as the original (0.99999 / 0.99999 / 0.99979) | **Most likely to remove the floor mechanistically** because the NPU sigmoid/ConvSigmoid activation for `obj` is no longer used (only a plain conv remains; the log should show `Conv` instead of `ConvSigmoid` for these layers: not verified). Only a device run can show it; if the clamp is in the conv output path (issue #565 hypothesis) it would not help. The decoder needs `sigmoid()` on the CPU for obj (about 5,000 anchors per frame: negligible) and the runner/`compare` code has to treat `obj_*` as logits for this variant |
| (c) graph surgery (e.g. split the 1-channel conv) | not attempted: no evidence that justifies changing the function; it would add risk without a device to test on | not recommended now |

Geometry (640x384, symmetric 12 px padding) and preprocessing (BGR 0..255, mean 0 std 1) are unchanged.

## 5. Proposed acceptance test for probability outputs (Task 4; separate from the historical raw-tensor cosine criterion)
Implemented as `prob_acceptance()` in `scripts/face/analyze_obj_floor.py` (6 unit tests). Proposal for owner review:

1. All outputs finite.
2. **Meaningful probabilities** (ONNX >= 0.005): relative error <= 5 % (FP16 epsilon 4.9e-4 plus 9-tap accumulation; to be re-derived from real-face data).
3. **Near-zero probabilities** (ONNX < 0.005): `|device - ONNX| <= (0.2 * T_min)^2 = 0.0025` in both directions, where T_min = 0.25 is the lowest decoder threshold. Justification is decision impact, not data fit: an anchor with `obj` below 0.0025 has score <= 0.2 T_min and cannot reach any threshold, whatever the error within that band.
4. **Threshold crossings** for T in {0.25 (decoder), 0.6 (pipeline quality gate), 0.9 (OpenCV default)}: no anchor whose ONNX score differs from T by at least a 0.02 margin may cross T; anchors inside the margin are reported (near-tied), not failed.
5. **Ranking:** Spearman >= 0.999 over anchors with ONNX score >= 0.05; after NMS (existing `yunet_compare`) the same faces (box IoU >= 0.90, landmark error <= 2 px, score delta <= 0.05) with no missed/extra faces.
6. Same absolute/relative logic for `cls_*`, with an additional low-value check once inputs exist that drive `cls` below 0.01.

Honest history: my first formulation also bounded under-estimates below 0.005 at 5 % relative and measured 5.3 % in the knee 0.002-0.005; I replaced it by the decision-impact bound (item 3) because those anchors cannot affect a decision, and I flag that change here for review rather than hiding it. **Result on the Stage A data:** checks 1-3 and 5 (ranking) pass (worst relative error above 0.005: 3.6 %; worst absolute error below 0.005: 0.00183 <= 0.0025; Spearman 0.9997), check 4 passes **vacuously** (0 decisive crossings, 0 anchors within the margin of any threshold): the generated non-face inputs contain no candidate near a threshold, so this run **cannot demonstrate threshold-crossing or ranking behaviour in the decision region**.

## 6. Readiness for authorised real-face evaluation (Task 5)
* YuNet on the XT5 is **technically ready to be tried on approved real-face media** (after the media approvals), provided the acceptance in section 5 is the criterion for `obj_*`/`cls_*` and the raw-cosine FAIL stays recorded. Reason: the floor cannot create or remove detections at thresholds >= 0.25 (analysis above), outputs are finite and deterministic, all other heads pass.
* What stays unverified until real faces: agreement in the decision region (obj >= 0.0625), face-level box/landmark/score agreement after NMS, behaviour of the `cls` sigmoid at very low values, and whether any weak/small/occluded face has obj close to the decision boundary where the 3-5 % relative error (and the knee up to 5.3 %) could matter. A real-face comparison must run ONNX and the standalone NPU tool on the same approved images (planned Stage B).

## 7. Is another synthetic XT5 test needed?
Not needed for the original model. **Optional, only if the owner wants the floor removed:** run the logits variant once on the same 8 generated inputs (needs a new approval for the new file hash, a manifest/tool update that pins its SHA-256 and treats `obj_*` as logits, and one more controlled run): pass = obj logits agree with ONNX logits (abs error <= ~0.1 above -8, finite) and no clamp near -6.3. A more informative synthetic input would add strongly face-like high-contrast patterns that drive `obj` above 0.0625 (generated, not human-face images) so the decision region is exercised.

## 8. Evidence versus inference

| statement | status |
|---|---|
| Device `obj_*` minimum is exactly 0.0018310546875 (0x1780) in all heads and inputs; 95-99 % of anchors sit on it; no value below | **Measured** (saved device dump) |
| Above the floor the device follows ONNX (rel median 0.3-0.5 %, max 3.6 % for p > 0.005) | **Measured**, range limited to p <= 0.0376 |
| Floor = sigmoid(-6.30); ONNX logits are mostly far below that | **Measured/computed** |
| Cause is a saturation of the NPU sigmoid (ConvSigmoid fusion) at an input of about -6.3 | **Inference** (fits the fusion log and the value; not shown) |
| Simulator (levels 0-3) shows no floor; layer-wise localisation impossible without the device | **Measured** (simulator) / limitation |
| Same defect as Rockchip issue #565 | **Not established** (different SoC, large bias there, lost positives there; shared 0.0018 value only) |
| Floor cannot create false detections or remove true faces at decoder thresholds >= 0.25 | **Derived analytically** from the decoder formula (max floor score 0.0428; a detection needs obj >= 0.0625); no counter-example in the data |
| `cls_*` has no floor problem | **Unknown** (not exercised below 0.2) |
| Logits export removes the floor | **Hypothesis**, host simulator consistent, device untested |
| Real-face detection agreement | **Not tested** |

## 9. Owner decision (2026-11-28) and refinements of the probability test
**Owner decision.** The investigation is accepted. Stage B proceeds with the ORIGINAL approved YuNet RKNN (`2cac533b…5034d`, unchanged); the logits variant is NOT deployed and no further synthetic XT5 descent is planned. Preserved as recorded: the `obj_8/16/32` raw-cosine criterion stays **FAIL** in `FACE_XT5_STAGE_A_RESULTS.md` (not retroactively changed); the observed device floor is 0.001831 (FP16 0x1780); the fused-ConvSigmoid saturation cause remains **unproven** (inference only); the SFace agreement, the YuNet tensor counts/shapes and the `cls_*`, `bbox_*`, `kps_*` agreement (including the four warned heads) stand.

**Refinements (provisional; `scripts/face/analyze_obj_floor.py`, 14 tests in `tests/test_obj_acceptance.py`):**
* Every check reports PASS, FAIL or **NOT_EXERCISED**; NOT_EXERCISED is never PASS. Verdict: PASS only if every required check was exercised and passed; FAIL if any exercised check failed; otherwise **INCOMPLETE**. Same for the face-level part of `compare_onnx_rknn.yunet_compare` (`face_level_status`, NOT_EXERCISED when the reference decodes no face; `ok` still only reflects raw tensors).
* Background-anchor agreement (ONNX < 0.005: absolute bound 0.0025) is separated from meaningful-candidate ranking (ONNX decoder score >= 0.25, at least 4 candidates, tie-aware Spearman); post-NMS face agreement needs the decoder geometry and at least one decoded ONNX face; threshold crossings need an anchor within 0.10 of a threshold.
* **How Spearman behaves with ties (measured on the Stage A data).** `scipy.stats.spearmanr` uses average ranks; a constant vector returns NaN (now reported as NOT_EXERCISED). Device values are tied to 99.6 / 99.6 / 99.3 % in `obj_8/16/32` (ONNX itself 82 / 79 / 57 % tied because several generated frames are flat), and the all-anchor rank correlation is meaningless: obj Spearman 0.375 / 0.138 / 0.228; decoder-score Spearman over all 40,320 anchors -0.74. These numbers describe the background anchors (which the floor flattens), not detection ranking, so the old "Spearman >= 0.999 over score >= 0.05" check was not a valid ranking test and is replaced by candidate-only ranking.
* **Stage A data re-evaluated (`device3/obj_floor_analysis_v2.json`):** verdict **INCOMPLETE**. finite PASS; relative error for meaningful probabilities PASS (max 3.6 % over 40,753 anchors); background-anchor agreement PASS (max 0.00183 over 39,887 anchors); threshold crossings **NOT_EXERCISED** (no anchor within 0.10 of a threshold); candidate ranking **NOT_EXERCISED** (0 anchors with ONNX score >= 0.25); post-NMS faces **NOT_EXERCISED** (ONNX decodes no face). Real-face data is required to exercise them.
