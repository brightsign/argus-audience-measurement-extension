# Third-party face model compliance report (SFace embedder, RetinaFace detector)

Prepared 2026-11-17 for BrightSign legal / data-governance review. It records **evidence**, not conclusions. It is **not a legal opinion**.
**Neither model is declared commercially cleared.** Nothing in this report was sent to any third party; no issue, comment or e-mail was posted on anyone's behalf.
Evidence was read from public sources on 2026-11-17 (listed in the appendix); items marked *unverified* could not be confirmed from a primary source.

## 1. Summary

| | SFace (provisional embedder) | RetinaFace (detector already shipped in the Argus package) |
|---|---|---|
| file | `face_recognition_sface_2021dec.onnx` | `RetinaFace.rknn` (RK3588 build) |
| copyright / licence notice found | Apache-2.0 (OpenCV Zoo directory notice) | code: MIT (upstream); runtime / conversion scripts: Apache-2.0 (Rockchip model zoo); weights: **no separate notice found** |
| upstream author licence for the weights | **none published** (`zhongyy/SFace`: no LICENSE file; GitHub `license: null`; open issue asking for it, no reply) | MIT licence on the upstream repository (code); weights' terms not stated separately |
| training data of THIS file | **not stated by anyone with authority; asked publicly, unanswered** | WIDER FACE (per the upstream training instructions); dataset site states CC BY-NC-ND |
| commercial use | **open question** (many third parties have asked, no authoritative answer) | **open question** (dataset licence) |
| status | **NOT cleared** for packaging, distribution, real-face use or production | **NOT cleared by this review**; it is already in the shipping Argus package, so the question needs a BrightSign decision |

## 2. SFace

### 2.1 Exact artefact
| item | value |
|---|---|
| file name | `face_recognition_sface_2021dec.onnx` |
| path | `models/face_recognition_sface/` in `github.com/opencv/opencv_zoo` |
| size | 38,696,353 bytes |
| SHA-256 (full) | `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` (matches the Git LFS pointer **and** the quarantined local copy; the same value is quoted by third parties in opencv_zoo issue #313) |
| introduced | commit `ba91a3b91d00d76e86540d4013f944bd6b514e39`, 2022-01-06, author Yuantao Feng, "update sface: quantization ready (#35)" (the only commit that changed this file) |
| local copy | `face_models_quarantine/sface/` (outside Git, mode 700, never packaged, never run on a face) |
| graph facts | MobileFaceNet-style, 9,667,074 parameters, input `data` [1,3,112,112], output `fc1` [1,128] (see `docs/FACE_SEARCH_MODELS.md`) |
| other zoo files (not downloaded) | `..._int8.onnx` 9,896,933 bytes SHA-256 `2b0e941e6f16cc048c20aee0c8e31f569118f65d702914540f7bfdc14048d78a`; `..._int8bq.onnx` (block-quantised) |

### 2.2 OpenCV Zoo licence and attribution
* The model directory's `LICENSE` is the **Apache License, Version 2.0** (11,358 bytes, SHA-256 `cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30`); the directory README states "All files in this directory are licensed under Apache 2.0 License".
* The OpenCV Zoo top-level README states: "OpenCV Zoo is licensed under the Apache 2.0 license. **Please refer to licenses of different models.**" (the project itself points to per-model licences).
* `sface.py` in the directory carries the header "Copyright (C) 2021, Shenzhen Institute of Artificial Intelligence and Robotics for Society, all rights reserved. Third party copyrights are property of their respective owners." This is the copyright notice of the **wrapper code**; no separate notice for the weights was found.
* Apache-2.0 obligations if the file were ever redistributed (section 4): give recipients a copy of the licence, retain copyright / attribution notices, mark modified files (a converted `.rknn` is a modified work), and carry over any NOTICE file (none found in the directory). Apache-2.0 also contains a patent grant and a warranty disclaimer. Attribution text to carry: "SFace model files from OpenCV Zoo (Apache-2.0); SFace: Sigmoid-Constrained Hypersphere Loss for Robust Face Recognition, Zhong, Deng et al., IEEE TIP 2021".

### 2.3 Original repository and authors
* Repository: `github.com/zhongyy/SFace` ("Code of TIP2021 Paper SFace ... MxNet and PyTorch versions"). Last commits 2021-06/07 by Zhong Yaoyao. **No LICENSE file** (the raw URL returns 404; GitHub reports `license: null`).
* Paper: Yaoyao Zhong, Weihong Deng, Jiani Hu, Dongyue Zhao, Xian Li, Dongchao Wen. "SFace: Sigmoid-Constrained Hypersphere Loss for Robust Face Recognition", IEEE Transactions on Image Processing, 2021, DOI 10.1109/TIP.2020.3048632; arXiv 2205.12010 (posted 2022-05-24).
* The PyTorch code states it is "adopted from InsightFace and face.evoLVe"; its instructions say the training databases CASIA-WebFace, VGGFace2 and MS1MV2 "can be downloaded from Data Zoo of InsightFace". Open issue #7 on the repository ("What is the license of the PyTorch training code?", 2024-02-29) has no reply; issue #9 (2026-10-01, a company asking which dataset produced the OpenCV Zoo ONNX) has no reply.

### 2.4 Publication and redistribution evidence
| evidence | what it shows |
|---|---|
| OpenCV Zoo README: "SFace is contributed by Yaoyao Zhong" and "ONNX file conversions from original code base thanks to Chengrui Wang" | the first author is named as the contributor of the model to the Zoo, which supports that the Zoo distribution was authorised by her; it is **not a written licence statement about the weights or their training data** |
| Zoo model README: "Model files encode MobileFaceNet instances trained on the SFace loss function" | what the files are; says nothing about the training dataset |
| the same files are mirrored at `huggingface.co/opencv/face_recognition_sface` (updated 2025-06-20; tag `arxiv:2205.12010`; no licence field in the card metadata) | wider redistribution under the OpenCV organisation; no additional licence information |
| paper abstract: models "trained on CASIA-WebFace, VGGFace2, and MS-Celeb-1M" | the datasets the **paper** used; **which of them produced the released 2021dec checkpoint is not stated** |
| public issues asking exactly the open questions: opencv_zoo #313 (opened 2026-07-22, 8 comments from commercial users), #318 (2026-10-01, 6 comments), #322 (2026-11-17), zhongyy/SFace #7 and #9 | the questions below are widely asked; **as of 2026-11-17 no maintainer or author reply answers the training-data or commercial-use question** (one reply on #318, from a Zoo maintainer, says "The Apache 2 license should be clear enough for your usage, right?" and gives no dataset information) |

### 2.5 Outstanding questions (not answered by any evidence found)
1. Which dataset(s) produced the weights in this exact file (CASIA-WebFace, VGGFace2, MS1MV2 / MS-Celeb-1M, a mixture)?
2. Do the dataset licences (CASIA-WebFace research use; VGGFace2 research terms; MS-Celeb-1M withdrawn by Microsoft in 2019 and distributed under non-commercial terms; MS1MV2 a cleaned derivative) restrict commercial use of **weights trained on them**? This is a legal question about derived models that the dataset terms do not answer explicitly.
3. Do the original authors (and their institutions) authorise commercial redistribution of the weights under Apache-2.0, given that their own repository has no licence?
4. Do the training sets contain biometric data collected without consent, and does that affect lawful use in the EU / UK / other jurisdictions (GDPR special-category data; the model is not itself personal data, but its provenance can be relevant to a data-protection impact assessment)?
5. Is the int8 / block-quantised file derived from the same checkpoint (likely, unverified)?
6. Does BrightSign accept the residual risk of Apache-2.0 on a file whose upstream licence is absent, or require written confirmation first?

### 2.6 Contacts and channels (verifiable public channels only; no e-mail addresses were taken from unverified sources)
| party | channel |
|---|---|
| OpenCV Zoo maintainers (Apache-2.0 notice, redistribution) | `github.com/opencv/opencv_zoo/issues` (existing open threads #313, #318, #322); most active contributors by commit count: `fengyuentau`, `WanliZhong`, `ryan1288`, `LaurentBerger`, `Charles-258`; a maintainer who replied on #318: `ShiqiYu` |
| original SFace author and repository owner | GitHub user `zhongyy` (Yaoyao Zhong), `github.com/zhongyy/SFace/issues` (issues #7, #9 open) |
| paper authors / institutions | the author and affiliation block of the IEEE TIP paper (DOI 10.1109/TIP.2020.3048632); the corresponding author named there should be contacted through the publisher or institution (not recorded here: unverified) |
| ONNX conversion contributor | GitHub user `crywang` (Chengrui Wang) |
| dataset owners | CASIA-WebFace (CASIA), VGGFace2 (Oxford VGG), MS-Celeb-1M / MS1MV2 (Microsoft / InsightFace): use each dataset's own contact |

A draft enquiry is in appendix B. **It has not been sent.** Posting on public issue trackers is an outward-facing action for BrightSign to approve; a formal request from BrightSign legal to the author's institution may be more appropriate than another public comment.

## 3. RetinaFace RKNN weights already in the Argus package

### 3.1 Provenance chain (evidence from this repository and the local model-zoo checkout)
| step | evidence |
|---|---|
| shipped file | `install/RK3588/model/RetinaFace.rknn`, 18,854,115 bytes, SHA-256 `151a1df8ce26390fedab7a2551f0ce906e0034ebbfd77458c0d31e3fd90bb41f` (RK3576: `c6317c51357c6ad9f9e849b90ee512017740eb6c2aa0cfafb68982c8b93e908c`; RK3568: `27d6abd7fbfb744b5603df295b3f69e0817a80fe5c661cc174d5b5a5e900affb`) |
| how it was produced | `scripts/build-models.sh` compiles `RetinaFace_mobile320.onnx` with the Rockchip model-zoo `convert.py` (INT8, rknn-toolkit2) and installs the result. **The RK3588 output of that build is byte-identical (same SHA-256) to the shipped file.** |
| ONNX source | `examples/RetinaFace/model/RetinaFace_mobile320.onnx` (1,715,779 bytes, SHA-256 `1061ac88e7c833cf058c3e8eb50367dc5e3daadcc14967b5dede8ac4409b86fa`), fetched by the zoo's `download_model.sh` from Rockchip's file-delivery server (`ftrg.zbox.filez.com`) |
| Rockchip model zoo | `github.com/airockchip/rknn_model_zoo`, **Apache License 2.0**, checkout at commit `c918ec6579494947e4e3b13816ae427d4270085f` (2024-11-11, "Update rknn_model_zoo to V2.3.0") |
| model origin stated by Rockchip | the zoo's RetinaFace README: "The model used in this example comes from the following open source projects: https://github.com/biubug6/Pytorch_Retinaface" |
| upstream project | `biubug6/Pytorch_Retinaface`, **MIT License** ("Copyright (c) 2019", holder name not shown in the licence file), last push 2023-06-28; implements RetinaFace (Deng et al., CVPR 2020) with a MobileNet0.25 backbone |
| quantisation inputs | INT8 with `mean_values=[[104,117,123]]` and a calibration list `dataset.txt` containing one image, `test.jpg` (SHA-256 `25efa6be22e9a7e87a2e8b2020f88ac1cbd38a06b49b2cb379e2bba9fca2b6fc`), supplied by the zoo; its content and rights were not reviewed |
| training data | the upstream instructions train on WIDER FACE with five-landmark annotations published by the RetinaFace authors (hosted on Baidu / Dropbox). The WIDER FACE site states **"Creative Common License (cc by-nc-nd)"**. Whether the released `mobilenet0.25` weights were trained exactly as described is *unverified* |

### 3.2 Licence assessment (evidence only)
* Code and scripts around the model are permissively licensed (MIT, Apache-2.0).
* **No separate licence for the pretrained weights was found**, and they were trained on a dataset whose stated licence is non-commercial / no-derivatives. As for SFace, the effect of dataset terms on derived weights is a legal question not answered by the evidence.
* Our package therefore ships a weight whose commercial-use status is the same open question; this predates the face-search work (Argus uses RetinaFace for face / gaze detection). It needs a BrightSign decision independent of the SFace decision.
* Open questions: (a) confirm the RetinaFace weights were trained on WIDER FACE only; (b) obtain the upstream author's or Rockchip's written position on commercial use of the weights; (c) check whether the WIDER FACE images / annotations used (annotations by the RetinaFace authors) carry additional terms; (d) check whether BrightSign legal already reviewed this model for the Argus product.
* Contacts: `github.com/biubug6/Pytorch_Retinaface/issues` (owner `biubug6`); `github.com/airockchip/rknn_model_zoo/issues` (Rockchip); WIDER FACE dataset page (`shuoyang1213.me/WIDERFACE`); the RetinaFace paper authors (Deng, Guo, Ververas, Kotsia, Zafeiriou; CVPR 2020).

## 4. What must not happen until the review concludes
* The SFace weights stay in quarantine, are not converted, packaged, redistributed or run on a real face.
* `visual_memory.faces.allow_real_biometrics` stays false; face search stays disabled by default; display is the only enabled source; camera biometric indexing is not implemented.
* No statement that either model is "commercially cleared" may be made in product material, release notes or customer documents.

## 5. Recommended next steps for BrightSign (decisions, not actions taken)
1. Decide who owns the review (legal / data governance) and the acceptable evidence standard (written confirmation versus accepting the Apache-2.0 notice).
2. If written confirmation is required: send the enquiry in appendix B to the SFace author / institution and to the OpenCV Zoo maintainers; consider asking for a signed statement of training data and licence for this exact SHA-256.
3. In parallel, evaluate alternatives with unambiguous provenance (a commercially licensed face-recognition model, or an embedder trained on a dataset with explicit commercial terms) so the project is not blocked on one unanswered issue thread.
4. Open the same question for the RetinaFace weights already shipped.
5. Keep the evidence log (appendix A) with the approval record.

## Appendix A. Evidence log (retrieved 2026-11-17)
| source | what was read |
|---|---|
| `raw.githubusercontent.com/opencv/opencv_zoo/main/models/face_recognition_sface/{README.md, LICENSE, sface.py}` | model README (SHA-256 `e090e126f3fb5c0b0b2d84ee644b17e42a70b2e45a90616814970b811e91d063`), Apache-2.0 LICENSE, wrapper source with copyright header (`a2351d8387a0fc6b4ddb5f13f5e30d2afa32bc25ede9d80c39d1ebf212a48ef7`) |
| Git LFS pointers of the three ONNX files | sizes and SHA-256 values quoted above |
| `api.github.com/repos/opencv/opencv_zoo/commits?path=...onnx` | introducing commit ba91a3b9 (2022-01-06) |
| `opencv_zoo/README.md` | "Please refer to licenses of different models" |
| `raw.githubusercontent.com/opencv/opencv/4.x/modules/objdetect/src/face_recognize.cpp` | preprocessing (`blobFromImage(..., swapRB=true)`), template, L2 normalisation (`5d07da1d10ef03378e90aa4969b1bf9671bfdda1b27a0cfb7d5d5bf505e2e3c3`) |
| `github.com/zhongyy/SFace` (README, SFace_torch/README, API metadata, issues #2, #7, #9) | authors' repository, training instructions, no licence, unanswered questions |
| `arxiv.org/abs/2205.12010` | title, authors, DOI 10.1109/TIP.2020.3048632, abstract (datasets used in the paper) |
| `huggingface.co/api/models/opencv/face_recognition_sface` | mirror, tags, no licence field |
| opencv_zoo issues #313, #318, #322 | third-party requests and the one maintainer reply |
| `github.com/biubug6/Pytorch_Retinaface` (LICENSE.MIT, README, API metadata) | MIT licence, WIDER FACE training instructions |
| `shuoyang1213.me/WIDERFACE` | "Creative Common License (cc by-nc-nd)" |
| local: `argus-build-cache/toolkit/rknn_model_zoo` (README, LICENSE, `download_model.sh`, `convert.py`, `dataset.txt`) and `scripts/build-models.sh` | Rockchip provenance chain and hashes |

## Appendix B. Draft enquiry (NOT SENT; for BrightSign legal to adapt and send)
> Subject: Training-data provenance and commercial-use terms for `face_recognition_sface_2021dec.onnx`
>
> We are evaluating the SFace model file distributed in OpenCV Zoo (`models/face_recognition_sface/face_recognition_sface_2021dec.onnx`, 38,696,353 bytes, SHA-256 `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79`) for [describe the product use] .
> The Zoo directory is licensed Apache-2.0 and the Zoo README names Yaoyao Zhong as the contributor; the upstream repository `zhongyy/SFace` has no licence file. Could you please confirm in writing: (1) which training dataset(s) produced this exact checkpoint; (2) whether the weights may be used and redistributed commercially under Apache-2.0, and on whose authority; (3) whether any dataset terms restrict commercial use of weights trained on them; (4) the correct copyright holder and attribution text; (5) a contact for rights questions.
> We will retain your reply as part of our compliance record.
