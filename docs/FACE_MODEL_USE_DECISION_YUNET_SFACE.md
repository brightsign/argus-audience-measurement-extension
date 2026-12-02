# Internal POC model-use decision: YuNet 2026may + SFace 2021dec (for authorised review)

**Status: UNSIGNED. Not legal advice. Not a clearance.** Prepared 2026-11-27 from published sources (evidence files with hashes: `docs/licence_evidence/INDEX.md`). Free proof of concept only; no paid licence, nobody contacted. Full research notes, static graph interfaces and operator lists: `FACE_MODEL_USE_DECISION_YUNET_SFACE_RESEARCH_NOTES.md`.

## 1. Exact files (official OpenCV Zoo, commit `48b10fa505aeb51fbd127fc60a5c660040e823b7`)
Local copies were re-hashed on 2026-11-27 in `/home/sree/bs/sqlite_argus/face_models_quarantine/` (outside Git); each hash equals the oid in the Zoo's Git LFS pointer (`licence_evidence/*_LFS_pointer.txt`).

| role | file | bytes | SHA-256 |
|---|---|---|---|
| Detector (5 landmarks) | `face_detection_yunet_2026may.onnx` | 229,738 | `ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0` |
| Embedder (128-d) | `face_recognition_sface_2021dec.onnx` | 38,696,353 | `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` |
| Comparison only, not selected | `face_detection_yunet_2023mar.onnx` | 232,589 | `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4` |

**2026may provenance:** added to the Zoo by commit `26cc381e` (2026-05-22, "add dynamic input Face detection model for OpenCV 5.x ORT engine"); the README calls it "the default model with dynamic input shape ... re-exported from `face_detection_yunet_2023mar`". It is a re-export by a Zoo contributor of the 2023mar graph, not a retrain; so its terms and data position equal those of 2023mar. Numerical agreement with OpenCV was shown on non-face inputs only.

## 2. Requested scope (nothing wider)
Host-only internal POC evaluation on media of consenting adult volunteers (separate media approval); ONNX to RKNN FP16 conversion for evaluation; one XT5 NPU smoke test of a standalone, non-installed package on the same static images; **no** distribution, packaging into the product, commercial use, production use or accuracy claims; no other model; no paid licence.

## 3. Published licence text relied on
* **YuNet (Zoo directory):** "MIT License - Copyright (c) 2020 Shiqi Yu ... Permission is hereby granted, free of charge, to any person obtaining a copy of this software ... to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies ... The above copyright notice and this permission notice shall be included in all copies"; README: "All files in this directory are licensed under MIT License". Upstream training repo `ShiqiYu/libfacedetection.train`: "BSD 3-Clause License, Copyright (c) 2022-2026, Shiqi Yu"; README: "YuNet face detection training on WIDER Face".
* **SFace (Zoo directory):** stock "Apache License Version 2.0, January 2004" text with **no copyright holder named**; README: "All files in this directory are licensed under Apache 2.0 License"; "Model files encode MobileFaceNet instances trained on the SFace loss function". Paper (arXiv 2205.12010): "models trained on CASIA-WebFace, VGGFace2, and MS-Celeb-1M databases".
* **WIDER FACE (YuNet's training data):** site states "License: Creative Common License (cc by-nc-nd)".

## 4. UNRESOLVED pretrained-weight and dataset provenance questions
1. **SFace training data is unstated for the Zoo file.** The paper names three datasets (CASIA-WebFace, VGGFace2, MS-Celeb-1M); which produced these weights is not published, and those datasets carry research-oriented terms (MS-Celeb-1M was withdrawn by its publisher).
2. **No upstream SFace licence:** the author repository `zhongyy/SFace` has no licence file; the Zoo's Apache-2.0 file names no holder. The Zoo's authority to license converted weights is unconfirmed.
3. **WIDER FACE cc by-nc-nd vs YuNet weights:** unknown whether a dataset licence binds weights trained on it; no maintainer statement.
4. **MIT (Zoo, 2020) vs BSD-3-Clause (upstream, 2022-2026):** same author, both permissive, inconsistent; the weights file carries no licence of its own.
5. **Derivatives:** whether MIT/Apache notices alone cover RKNN-converted files, and any later packaging (not needed for host evaluation; relevant to steps 4-5 and any deployment).
6. **2026may specifics:** a third-party re-export; no separate licence or data statement beyond the directory's MIT notice.
7. **Biometric/privacy law** (real faces of volunteers) is separate from copyright; covered by the media approval, not by this record.

## 5. What the owner accepts by signing
That the files are used under the permissive notices above while questions 1-6 stay open; that results are internal POC evidence only; that the models are not distributed or deployed, and that a different outcome (e.g. a maintainer statement or counsel advice) can withdraw the approval and require deleting the files and derived RKNN artefacts.

## 6. Decision block (blank; to be completed only by an authorised reviewer)
Approver: ________________  Title: ________________  Date: ____-__-__  Reference: ________________
Decision: [ ] approved as scoped in section 2   [ ] approved with changes: ________   [ ] not approved

## 7. Approval record the pipeline reads
`docs/approvals/model_use_approval.TEMPLATE.json` (unsigned; copy to `approvals.json` after the decision). Schema (`scripts/face/validation/yunet_sface_host.py`): one record per model with `model_name`, `sha256` (must equal the loaded file), `scope` (must include `host_evaluation`), `approved_by`, `reference`, `date` (ISO, not in the future). Verified 2026-11-27: the loader **refuses** both template records ("incomplete: approved_by, reference, date"), so nothing runs on real images until it is completed. Still missing besides this: the approved-media manifest and consent (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`).


## 8. Project-owner decision recorded (2026-11-27, reference `POC-FACE-MODELS-2026-11-27-STAGE-A`)
The project owner explicitly authorised, in writing in-session, use of the two ONNX files in section 1 and the two derived RKNN FP16 files (YuNet `2cac533b…5034d`, SFace `2843ded3…b2a6`) for the internal, no-cost PoC: model evaluation, ONNX-to-RKNN conversion and numerical comparison, and the standalone XT5 NPU smoke test with generated non-face inputs on NPU core 2. Recorded in `docs/approvals/approvals.json` with the approver identified as "Project owner".
**This is an owner decision only: no personal signature, no legal-review result, no third-party licensing clearance.** Sections 4.1-4.6 (SFace training data, missing upstream licence, WIDER FACE cc by-nc-nd, MIT/BSD inconsistency, derivative terms, 2026may re-export) stay UNRESOLVED and are accepted as open risks for this internal PoC only. Not covered: real human faces (separate media approval), commercial use, redistribution, packaging into the product. Section 6 (reviewer decision block) stays blank. History: an earlier version of this record, filled in by the assistant, was withdrawn the same day and replaced by this one at the owner's explicit statement.
