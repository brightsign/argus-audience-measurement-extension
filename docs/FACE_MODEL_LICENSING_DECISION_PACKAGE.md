# Face model licensing: decision package for an authorised legal reviewer (prepared 2026-11-26)

**This is an evidence summary, not a legal opinion and not a clearance.** No model in this package is cleared. Nothing was sent to any third party; no weights were downloaded, converted or run for this package (the AuraFace and mirror figures below are file metadata read from public model-hub APIs). Evidence access date for every URL: **2026-11-26** unless marked otherwise. Marks: **[V]** verified from a primary page read on that date, **[V-2]** verified from the earlier compliance review (2026-11-17, `docs/FACE_MODELS_COMPLIANCE.md`), **[U]** unverified / secondhand / inferred.

Two permissions are kept apart throughout:
* **E = internal evaluation** (offline, controlled host, approved media, no redistribution of weights or converted files).
* **R = commercial redistribution** (the weights, or a file derived from them, shipped inside a BrightSign package or used in a commercial product).
A licence notice, or the absence of one, for E says nothing about R. A repository licence (code) does not by itself grant rights in the weights or in the training data.

## Summary table

| # | Model | Code licence | Weights licence | Training-data rights | E | R |
|---|---|---|---|---|---|---|
| 1 | RetinaFace RKNN (shipped in Argus package) | MIT (upstream code), Apache-2.0 (Rockchip scripts) [V] | none found separately [V-2] | WIDER FACE, site states cc by-nc-nd [V-2]; whether these weights used only it [U] | open | **open (already shipping)** |
| 2 | OpenCV Zoo SFace 2021dec | Apache-2.0 (Zoo wrapper) [V-2]; upstream authors: no licence file [V-2] | Zoo directory notice Apache-2.0; author licence none [V-2] | not stated for this file; paper names CASIA-WebFace, VGGFace2, MS-Celeb-1M [V-2] | open | **open** |
| 3a | AuraFace-v1 (`glintr100.onnx`) | Apache-2.0 declared [V] | Apache-2.0 declared on the repo [V]; repo also contains InsightFace-identical files [see 3] | "a commercial dataset ... from various sources" (unnamed) [V] | open | **open: promising, several unanswered questions** |
| 3b | InsightFace buffalo_l / antelopev2 | MIT (code) [V] | **non-commercial research only** (stated by the owner) [V] | MS1M/VGG2/CASIA-class, non-commercial [V] | permitted for research by the owner's statement [V]; BrightSign use to be assessed | **not permitted without a licence from InsightFace** [V] |

## 1. RetinaFace weights already shipped in the Argus package

| item | finding |
|---|---|
| exact file | `install/RK3588/model/RetinaFace.rknn`, 18,854,115 bytes, SHA-256 `151a1df8ce26390fedab7a2551f0ce906e0034ebbfd77458c0d31e3fd90bb41f` (hash re-computed locally 2026-11-26) [V] |
| derived from | `RetinaFace_mobile320.onnx` (1,715,779 bytes, SHA-256 `1061ac88e7c833cf058c3e8eb50367dc5e3daadcc14967b5dede8ac4409b86fa`) converted INT8 with the Rockchip model-zoo `convert.py`; the RK3588 build output is byte-identical to the shipped file [V-2] |
| source-code licence | `airockchip/rknn_model_zoo`: Apache-2.0 [V-2]; `biubug6/Pytorch_Retinaface`: MIT (GitHub API reports `MIT`, re-read 2026-11-26) [V] |
| pretrained-weights licence | **no separate weights notice found** in either repository; the ONNX is fetched from a Rockchip file server by `download_model.sh` [V-2] |
| origin statement | Rockchip README: model "comes from" `github.com/biubug6/Pytorch_Retinaface` [V-2] |
| training data | upstream instructions train on WIDER FACE (+ five-landmark labels by the RetinaFace authors); WIDER FACE page states "Creative Common License (cc by-nc-nd)" [V-2]. That the released `mobilenet0.25` checkpoint was trained exactly so is [U] |
| E | open: dataset terms are non-commercial; no weights statement |
| R | open and already in the shipping Argus package (face/gaze detection); independent of Face Search; INT8 calibration uses one image from the zoo (`test.jpg`, rights not reviewed) [V-2] |
| unanswered | (a) training data of this exact checkpoint; (b) does cc by-nc-nd on WIDER FACE restrict commercial use or derivatives of weights trained on it (legal question); (c) does the MIT notice of the code cover the checkpoint; (d) has BrightSign legal already reviewed this model for the Argus product; (e) is the Rockchip ONNX identical to the upstream checkpoint |
| evidence | https://github.com/biubug6/Pytorch_Retinaface ; https://github.com/airockchip/rknn_model_zoo ; http://shuoyang1213.me/WIDERFACE/ ; local: `scripts/build-models.sh`, `docs/FACE_MODELS_COMPLIANCE.md` section 3 |
| action for reviewer | Decide whether the shipped weights stand as they are (document the basis) or must be replaced; request written position from the upstream owner and Rockchip; check prior internal review. Detector alternative to assess: YuNet (OpenCV Zoo, MIT notice [V]; trained for WIDER Face, model source `ShiqiYu/libfacedetection.train` [V]), same dataset question [U]. |

## 2. OpenCV Zoo SFace (the provisional embedder)

| item | finding |
|---|---|
| exact file | `models/face_recognition_sface/face_recognition_sface_2021dec.onnx`, 38,696,353 bytes, SHA-256 `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` (Git LFS pointer, matches the quarantined local copy) [V-2]. Int8 variants (not downloaded): `..._int8.onnx` 9,896,933 bytes `2b0e9419…d78a` [V-2] |
| source-code licence | Zoo wrapper `sface.py`: Apache-2.0 directory notice, copyright "Shenzhen Institute of Artificial Intelligence and Robotics for Society" [V-2]. Original `zhongyy/SFace`: **no LICENSE file**, GitHub `license: null` [V-2] |
| pretrained-weights licence | the Zoo says "All files in this directory are licensed under Apache 2.0"; the Zoo top-level README says "Please refer to licenses of different models" [V-2]. The weights' author published no licence [V-2] |
| training data | not stated for the released file. Paper abstract: CASIA-WebFace, VGGFace2, MS-Celeb-1M; code instructions point to InsightFace's data zoo [V-2]. MS-Celeb-1M was withdrawn by Microsoft in 2019 [V-2] |
| E | Apache-2.0 notice supports local technical evaluation; the training-data question is unanswered |
| R | open: no author licence, unstated training data; Apache-2.0 obligations (licence copy, notices, mark modified files, a converted `.rknn` is a modified work) apply if redistributed |
| unanswered | which datasets produced this checkpoint; whether those dataset terms restrict commercial use of derived weights; whether the author/institution authorises Apache-2.0 redistribution; GDPR/UK provenance of the training sets; whether int8 files share the checkpoint. Public questions #313, #318, #322 (opencv_zoo) and #7, #9 (zhongyy/SFace) had no authoritative answer as of 2026-11-17; one Zoo maintainer reply says the Apache licence "should be clear enough" and gives no dataset information [V-2] |
| evidence | https://github.com/opencv/opencv_zoo/tree/main/models/face_recognition_sface ; https://github.com/zhongyy/SFace ; https://arxiv.org/abs/2205.12010 (DOI 10.1109/TIP.2020.3048632) ; https://huggingface.co/opencv/face_recognition_sface ; https://github.com/opencv/opencv_zoo/issues/313 |
| action for reviewer | Decide whether the Zoo's Apache-2.0 notice is acceptable evidence for E and for R, or whether written confirmation from the author/institution is required (draft in section 5). Until decided the weights stay quarantined. |

## 3. Alternative embedding model: AuraFace-v1 (fal)

| item | finding |
|---|---|
| exact file | repository `fal/AuraFace-v1` (revision `af6d057c9b0ec4071d4c49c80e3539258798b609`, last modified 2024-08-26) [V]. Recogniser `glintr100.onnx`: 260,694,151 bytes, SHA-256 `a7933ea5330113b01c9b60351d8f4c33003f145d8470ac5f0e52ee2effe25c60` (LFS metadata from the hub API; **file not downloaded**) [V]. Architecture stated: ResNet100 + additive angular margin (ArcFace-style), 512-d output expected [U: not read from the file]. Size is about 6.7x the SFace file: heavier on the NPU, FP16 conversion feasibility not assessed |
| source-code licence | model card front-matter `license: apache-2.0`; `LICENSE.md` in the repo is the choosealicense Apache-2.0 template (front-matter plus text, **no named copyright holder** seen in the first lines) [V] |
| pretrained-weights licence | the Apache-2.0 declaration is on the model repository that holds the weights [V]; its scope and the licensor identity are not spelled out [U] |
| training data | card: "trained on commercially and publicly available data sources to enable its usage in commercial setting" (Overview) and "trained on a commercial dataset comprising face images from various sources" (Training Data) [V]. **Dataset not named, no licence/contract cited, no datasheet** [V]. Announcement post: "Unlike the original ArcFace, which has non-commercial restrictions due to its training data, AuraFace can be used in commercial projects without limitations"; accuracy lower than ArcFace [V]. Training code requested by users (discussion #6), no published code seen [V] |
| **bundled files** | the same repository also lists `2d106det.onnx` (SHA-256 `f001b856…109dbf`) and `scrfd_10g_bnkps.onnx` (`5838f7fe…85b5b91`), whose size and SHA-256 are **identical** to the same-named files in third-party mirrors of InsightFace's `buffalo_l`/`antelopev2` packs (mirror hub metadata); `1k3d68.onnx`, `genderage.onnx` carry InsightFace names too [V for the hash match with the mirror; U that the mirror is faithful to InsightFace's official files]. `glintr100.onnx` in the AuraFace repo has a **different** size and hash than the mirror's `glintr100.onnx` (260,665,334 bytes, `4ab1d643…534cdf`), i.e. it is not the InsightFace file [V against the mirror]. InsightFace states its pretrained models are non-commercial research only (below). So the Apache-2.0 label on this repository covers at least some files that appear to be InsightFace files [U] |
| E | open: Apache-2.0 declared; training-data provenance undocumented |
| R | open: declared commercially usable by the publisher, but (i) dataset unnamed and no rights evidence, (ii) the repo mixes in files identical to non-commercial InsightFace components (only the recogniser would be used, but provenance of the whole repo is unclear), (iii) larger model, lower accuracy than ArcFace per the publisher |
| unanswered | name and licence of the commercial dataset; whether fal holds rights to redistribute weights trained on it; who is the licensor of `glintr100.onnx` and the exact meaning of "Apache-2.0" for it; why InsightFace-identical auxiliary files sit under Apache-2.0; whether the recogniser was initialised from or distilled from an InsightFace/Glint model; indemnity/warranty (none implied by Apache-2.0) |
| evidence | https://huggingface.co/fal/AuraFace-v1 (README, LICENSE.md, file list/LFS metadata via the hub API) ; https://huggingface.co/blog/isidentical/auraface ; https://huggingface.co/fal/AuraFace-v1/discussions/6 ; mirror metadata for comparison: https://huggingface.co/DIAMONIK7777/antelopev2 and https://huggingface.co/public-data/insightface |
| action for reviewer | Treat as the **best-documented candidate found, not as cleared**. Request from the publisher the dataset name/licence, a statement on the bundled InsightFace-named files, and written confirmation of the weights licensor. Evaluate on the host only after the E decision. |

### 3b. Not an alternative: InsightFace pretrained recognisers (buffalo_l, antelopev2)
InsightFace's own README [V]: code under MIT ("no limitation for both academic and commercial usage"); "The training data containing the annotation (and the models trained with these data) are available for non-commercial research purposes only"; downloaded models "follow the above license policy (which is for non-commercial research purposes only)"; for the open-source recognition models (e.g. buffalo_l) the owner directs commercial users to a licensing contact; the python-package README says the pretrained models "are for non-commercial research only". So these give an **R path only via a commercial licence from InsightFace**. Evidence: https://github.com/deepinsight/insightface (README, "License") and its `python-package/README.md`. A commercial licence or SDK from the owner is a legitimate fourth option for the reviewer.

### 3c. Other routes noted, not verified
* Train an own embedder on a dataset whose licence permits commercial use (needs a dataset with documented consent; cost and time are large) [U].
* Vendor SDKs with contractual terms [U].
* No other Apache/MIT-weights face recogniser with **documented, commercially usable training data** was verified in this search (searches 2026-11-26 returned InsightFace-derived or undocumented-data models); absence of a finding is not proof none exists.

## 4. Reviewer checklist (one page)

- [ ] **Authority:** who decides (legal / data governance)? Standard of evidence: accept a repository/hub licence notice, or require written confirmation from the weight owner?
- [ ] **E and R decided separately** for each model (1, 2, 3a). Record the decision, the approved SHA-256, scope (host only / on the dev player / packaged) and expiry in the approval record; its reference goes into `convert_face_model_rknn.py --confirm-cleared`.
- [ ] **RetinaFace (shipping):** document the basis for the current package or schedule a replacement; confirm the WIDER FACE cc by-nc-nd position for derived weights; confirm the INT8 calibration image rights.
- [ ] **SFace:** decide on the Apache-2.0 Zoo notice vs. upstream silence and unstated training data; decide whether to send the enquiry (section 5).
- [ ] **AuraFace:** obtain dataset identity/licence and the licensor's confirmation; resolve the InsightFace-identical bundled files; decide whether size/accuracy trade-offs justify evaluation.
- [ ] **InsightFace:** decide whether a commercial licence is worth pursuing.
- [ ] **Data protection:** provenance of training sets (consent for faces) for the DPIA; the product processes biometric data, which is special-category in the EU/UK regardless of the model's licence.
- [ ] **Attribution/notice obligations** if any Apache-2.0/MIT weights are shipped (licence text, notices, modification marks for the converted `.rknn`).
- [ ] **Marketing/documentation rule:** no "commercially cleared" statement until the written decision exists.
- [ ] **Evaluation data** is a separate approval (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`); model clearance does not authorise processing any person's face.

## 5. Draft questions to rights holders (DRAFTS ONLY, NOT SENT)

**To the SFace author/institution and OpenCV Zoo maintainers** (full draft: `docs/FACE_MODELS_COMPLIANCE.md` appendix B): for the file with SHA-256 `0ba9fbfa…4e79`, (1) which dataset(s) produced this checkpoint; (2) may the weights be used and redistributed commercially under Apache-2.0, and on whose authority; (3) do the dataset terms restrict commercial use of weights trained on them; (4) who is the copyright holder and what attribution is required.

**To the RetinaFace owners (`biubug6`, Rockchip) and the WIDER FACE owners:** (1) was the `mobilenet0.25` / `RetinaFace_mobile320.onnx` checkpoint trained only on WIDER FACE; (2) does the dataset's cc by-nc-nd licence restrict commercial use or distribution of weights trained on it, in your position; (3) under what licence does Rockchip distribute the ONNX and the converted `.rknn`; (4) is the INT8 calibration image redistributable.

**To fal (AuraFace):** (1) name and licence of the "commercial dataset", and whether you hold rights to distribute weights trained on it; (2) who is the licensor of `glintr100.onnx` and does the Apache-2.0 declaration cover it; (3) why do `2d106det.onnx`/`scrfd_10g_bnkps.onnx` match InsightFace files under the same licence; (4) was the recogniser initialised or distilled from any non-commercial model; (5) will you provide a written licence statement and any warranty or indemnity for commercial use.

**To InsightFace (only if the reviewer chooses that route):** terms and price for commercial use of the recognition models; whether on-device NPU conversion and redistribution inside a player package is permitted. (Their README lists licensing contacts; no message prepared or sent.)

## 6. What stays unchanged until a written decision exists
Backend `mock`; `allow_real_biometrics=false`; scope `synth-`; no real face model file on the player; model-hash allowlists empty; USB-camera face indexing off; quarantined SFace weights not converted, packaged or run; no AuraFace file downloaded.
