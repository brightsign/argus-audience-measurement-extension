# Model-use decision (DRAFT for owner signature): YuNet + SFace, AuraFace alternate

**Status: NO APPROVAL EXISTS.** Not legal advice; not a clearance. Written 2026-11-26 from primary pages read in full this session (access date 2026-11-26): [R] = read in full; [U] = not read or from memory. Free proof of concept only: no purchase, no contact with anyone, nothing sent. Downloads were hashed and inspected statically (`onnx.load`, no inference); no model was run, converted or packaged. Quarantine: `/home/sree/bs/sqlite_argus/face_models_quarantine/{sface,yunet}/` (outside Git).

## 1. Selected pair and exact files

| role | file | official source | size | SHA-256 |
|---|---|---|---|---|
| Detector (5 landmarks) | `face_detection_yunet_2023mar.onnx` | opencv_zoo `models/face_detection_yunet/` at commit `48b10fa505aeb51fbd127fc60a5c660040e823b7` (main, 2026-10-20), fetched via the Git LFS media URL; hash equals the LFS pointer oid [R] | 232,589 | `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4` |
| Detector, dynamic-shape re-export (optional) | `face_detection_yunet_2026may.onnx` | same directory; "re-exported from 2023mar with symbolic H/W", default in the Zoo README [R] | 229,738 | `ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0` |
| Embedder | `face_recognition_sface_2021dec.onnx` | opencv_zoo `models/face_recognition_sface/` (downloaded 2026-11-17, hash equals the LFS oid recorded then) | 38,696,353 | `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` |
| Alternate embedder (only if SFace is unsuitable) | `glintr100.onnx` in `fal/AuraFace-v1` (HF revision `af6d057c9b0ec4071d4c49c80e3539258798b609`) | https://huggingface.co/fal/AuraFace-v1 | 260,694,151 [V-2] | `a7933ea5…25c60` [V-2; full hash to be recomputed on download; file NOT downloaded now] |

`face_detection_yunet_2022mar.onnx` is no longer on Zoo `main` (404); not used. Never use the other files in the AuraFace repo (`scrfd_10g_bnkps.onnx`, `1k3d68.onnx`, `2d106det.onnx`, `genderage.onnx`): they are InsightFace-derived components.

## 2. Terms found

| item | code | weights | training data | verdict for free internal POC |
|---|---|---|---|---|
| **YuNet** | Zoo directory: MIT, "Copyright (c) 2020 Shiqi Yu", README "All files in this directory are licensed under MIT" [R]. Upstream training repo `ShiqiYu/libfacedetection.train`: **BSD-3-Clause**, Copyright 2022-2026 Shiqi Yu [R] | The `.onnx` is covered by the Zoo directory's MIT statement; the Zoo points at the upstream file `tasks/task1/onnx/yunet.onnx` @ `a61a4289…` as its source [R]. The MIT text and the BSD-3 text differ (see uncertainty 2) | Upstream README: "YuNet face detection training on WIDER Face" [R]. WIDER FACE site: **Creative Commons cc by-nc-nd**, no separate weights statement [R: shuoyang1213.me/WIDERFACE] | Internal evaluation: clearly permitted by the code/weights notice. The dataset's non-commercial clause is the open point (uncertainty 1) |
| **SFace** | Zoo directory: Apache-2.0 ("All files in this directory are licensed under Apache 2.0"); the LICENSE file is the stock text with **no copyright holder named** [R]. Author repo `zhongyy/SFace`: **no licence file** (GitHub licence field empty, last push 2021-07-27) [R] | Zoo says the files "encode MobileFaceNet instances trained on the SFace loss function" and were converted from the author's code by a third party [R] | **Not stated for this file.** Paper: models trained on CASIA-WebFace, VGGFace2 and MS-Celeb-1M [R, arXiv 2205.12010 abstract]; which one produced the Zoo weights is undocumented. These datasets carry research-use terms; MS-Celeb-1M was withdrawn [U, memory] | Apache-2.0 on its face permits internal use, but the weights' provenance and the upstream licence gap are unresolved |
| **AuraFace glintr100** | Apache-2.0 [R, card + `LICENSE.md`] | Apache-2.0 declared for the repo [R] | "a commercial dataset comprising face images from various sources", unnamed, not released [R]; card says "trained on commercially and publicly available data sources to enable its usage in commercial setting" [R] | Apache-2.0 on its face; basis of fal's rights to the data cannot be verified. Alternate only |

Not read: OpenCV `FaceDetectorYN` / `FaceRecognizerSF` docs.opencv.org pages (blocked by a bot challenge); API facts taken from the local 4.6 header and the Zoo `yunet.py` [R]. The Zoo's own YuNet/SFace demos pair the two models [R].

## 3. What the terms clearly cover, and do not

Clearly (on the face of the notices): downloading and running the files for internal evaluation on a developer machine, including by a company; no fee; licence notices must be kept (MIT/Apache/BSD).

Not clearly covered: (a) redistribution inside the app package or a customer deliverable (needs notices, and the data question); (b) the converted RKNN files as derivatives (Apache-2.0 §4 requires notices and change statements; both permit derivatives, but the training-data position is unverified); (c) commercial deployment; (d) whether non-commercial dataset terms (WIDER FACE cc by-nc-nd; research-only face datasets) bind trained weights; (e) any statement from the weight authors about use on real people's biometrics (GDPR/BIPA are separate from copyright).

## 4. Static graph interfaces (`onnx.load`, no inference)

* **YuNet 2023mar** (opset 11, IR 6, pytorch 1.7 export; ops Conv 53, Relu 15, MaxPool 4, Resize 2, Add 2, Transpose 12, Reshape 12, Sigmoid 6): input `input` float32 `[1,3,640,640]` (fixed). Twelve outputs, per stride 8/16/32: `cls_{s}` `[1,N,1]`, `obj_{s}` `[1,N,1]`, `bbox_{s}` `[1,N,4]`, `kps_{s}` `[1,N,10]` with N = 6400 / 1600 / 400 (640x640 input). The graph contains Sigmoid for cls/obj; priors and decode (score = sqrt(cls*obj), bbox/kps offsets relative to the stride grid) are NOT in the graph and must be implemented in the adapter (same as OpenCV `FaceDetectorYN`). Input colour order and scaling (BGR 0..255 in OpenCV's wrapper) must be confirmed against the OpenCV source, not assumed.
* **YuNet 2026may**: identical ops; input `[1,3,height,width]` symbolic, outputs `[1,anchors,*]`.
* **SFace 2021dec** (opset 11, IR 6; ops Sub 1, Mul 1, Conv 27, BatchNormalization 29, PRelu 27, Dropout 1, Flatten 1, Gemm 1): input `data` float32 `[1,3,112,112]`; output `fc1` float32 `[1,128]` (not normalised); the graph embeds the `(x-127.5)/128` normalisation (consistent with `kSFacePreprocessing` in the code).
* RKNN note (planning only): no operator in either graph is unusual (PRelu, Resize, Sigmoid, BatchNorm are supported by the RKNN toolkit); this is an operator inventory, not a conversion result.

## 5. Remaining uncertainties

1. Whether WIDER FACE's cc by-nc-nd site statement restricts the YuNet weights, or is only a dataset term. No maintainer statement exists.
2. Zoo YuNet directory says MIT (2020), upstream training repo says BSD-3-Clause (2022-2026): same author, both permissive, but inconsistent; the exact weights file's own licence is not stated.
3. SFace: upstream has no licence; the Zoo Apache-2.0 LICENSE names no copyright holder; which training dataset (CASIA, VGGFace2 or MS-Celeb-1M) produced the file is unstated, and those datasets have research-only terms.
4. AuraFace: training data is an unnamed commercial dataset; fal's right to license the weights cannot be verified from public documents.
5. Whether Apache-2.0/MIT notices are sufficient for RKNN-converted derivatives and for any future packaging (not needed for host evaluation).
6. Face images of real people are biometric data under privacy law; media consent and retention are a separate approval (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`).

## 6. Proposed approval block (owner to complete; **nothing below is approved today**)

> **Model-use approval: NOT GRANTED (blank).** Approver: ______  Date: ______  Reference: ______
>
> Permitted scope if granted: **host-only, internal technical evaluation** on media of consenting people approved separately; ONNX to RKNN FP16 conversion **for evaluation only**; **no** distribution or packaging, **no** deployment on any player beyond an approved dev XT5 run, **no** commercial claims, **no** use on unapproved media, no model other than the hashes below.
>
> `approved_detector_sha256` = `ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0` (`face_detection_yunet_2026may.onnx`; **selected detector** per the owner's 2026-11-27 instruction; dynamic input shape, matches OpenCV `FaceDetectorYN` numerically)
> `approved_embedder_sha256` = `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` (`face_recognition_sface_2021dec.onnx`)
> Comparison only (numerical reference, **not** a selected model; add to an allowlist only if the owner wants it run on approved media): `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4` (`face_detection_yunet_2023mar.onnx`)
> Alternate (only after separate decision): AuraFace `glintr100.onnx` hash to be recomputed from the downloaded file.
>
> The owner accepts uncertainties 1-5 above for internal evaluation only. Until this block is signed: conversion refuses (`--confirm-cleared`), real inference on real faces is not performed, and only synthetic fixtures are used.


## Status 2026-11-27
The owner selected YuNet 2026may + SFace 2021dec as the provisional pair. **This block is still unsigned**: a technical selection is not a model-rights or participant-consent approval. No approval record file exists, so the host pipeline refuses real images (exit 3). Missing: (1) the signed model-use approval above (approver, date, reference); (2) an approved-media manifest with consent, retention, custodian and disjoint calibration/evaluation identities (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`).
