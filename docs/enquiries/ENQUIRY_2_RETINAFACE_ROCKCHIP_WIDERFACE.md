# ENQUIRY 2 (DRAFT, NOT SENT): RetinaFace pretrained weights, Rockchip conversion and WIDER FACE provenance

**Status: DRAFT for authorised legal review. Nothing has been sent, posted or submitted; no public issue has been created.** No model is cleared; nothing here is a legal opinion. [V] = primary page read 2026-11-26, [V-2] = 17 Nov review (`docs/FACE_MODELS_COMPLIANCE.md`, `docs/FACE_MODEL_LICENSING_DECISION_PACKAGE.md` section 1), [U] = unverified.

## 1. Addressees and channels (BrightSign personnel must confirm each before sending)
| # | addressee | channel | source | confidence / note |
|---|---|---|---|---|
| 2A | owner of `biubug6/Pytorch_Retinaface` | GitHub issues page (public) | https://github.com/biubug6/Pytorch_Retinaface [V-2] | channel exists; **a public issue is an outward-facing act: the reviewer should prefer a private contact if one can be found** [U] |
| 2A | Rockchip (`airockchip/rknn_model_zoo`) | GitHub issues (public); a non-public Rockchip contact is not listed | https://github.com/airockchip/rknn_model_zoo [V-2] | low; reviewer to find a commercial/legal contact [U] |
| 2B | WIDER FACE dataset owners (Shuo Yang, Ping Luo, Chen Change Loy, Xiaoou Tang; CUHK) | `shuoyang.1213@gmail.com` as the dataset card's point of contact | https://huggingface.co/datasets/CUHK-CSE/wider_face and http://shuoyang1213.me/WIDERFACE/ [V] | **low**: a personal address not shown to handle licensing; no CUHK licensing office found [U] |

## 2. Background (neutral)
[COMPANY] already ships a RetinaFace face detector in an existing product and would use the same model as the detector of a new face-similarity feature. The code repositories are under MIT (upstream) and Apache-2.0 (Rockchip scripts); we found **no separate licence notice for the trained weights**, and the upstream training instructions use WIDER FACE, whose page states Creative Commons cc by-nc-nd [V-2]. We do not treat the weights as cleared.

## 3. Files concerned
| item | detail | SHA-256 |
|---|---|---|
| shipped converted model | `RetinaFace.rknn` (RK3588 build, INT8), 18,854,115 bytes, in the existing package at `RK3588/model/RetinaFace.rknn` | `151a1df8ce26390fedab7a2551f0ce906e0034ebbfd77458c0d31e3fd90bb41f` (re-computed 2026-11-26) |
| source ONNX | `RetinaFace_mobile320.onnx`, 1,715,779 bytes, downloaded by the zoo's `download_model.sh` from a Rockchip file server (`ftrg.zbox.filez.com/.../RetinaFace_mobile320.onnx`) | `1061ac88e7c833cf058c3e8eb50367dc5e3daadcc14967b5dede8ac4409b86fa` |
| other zoo file (not used) | `RetinaFace_resnet50_320.onnx` | not recorded |
| conversion | zoo `convert.py`, INT8, one calibration image `test.jpg` (rights not reviewed [V-2]); the RK3588 build output is byte-identical to the shipped file [V-2] | |
| claimed origin | zoo README: "comes from" `github.com/biubug6/Pytorch_Retinaface`; whether the ONNX equals the upstream `mobilenet0.25` checkpoint is [U] | |

## 4. Intended use (five separate items; please answer each one separately)
| # | Intended use |
|---|---|
| 1 | Internal evaluation of this detector on BrightSign XT5 / RK3588 hardware (and a controlled host) on media with documented consent or licence |
| 2 | Offline ONNX-to-RKNN conversion by [COMPANY] (including re-conversion, FP16 or INT8) |
| 3 | On-device inference only, no cloud transfer of images |
| 4 | Potential commercial deployment in [COMPANY] digital-signage products (the file already ships in an existing product: please treat that as a separate question, item 4a below) |
| 5 | Potential redistribution of the weights (original or converted RKNN form) inside the application package delivered to customers |

## 5. Questions
**To the upstream owner and Rockchip (2A)**
1. **Provenance:** is `RetinaFace_mobile320.onnx` identical to the upstream released `mobilenet0.25` checkpoint? Which file/release, and who produced the Rockchip ONNX?
2. **Weights licence:** under what licence, and from which licensor, are the trained weights distributed (distinct from the MIT/Apache code)? Does Rockchip's Apache-2.0 notice extend to the ONNX and to the converted `.rknn`?
3. **Training data:** which datasets (WIDER FACE only? the five-landmark annotations?) were used for this exact checkpoint?
4. **Derivative/converted rights:** may the INT8/FP16 RKNN conversions be used, and redistributed in a product? Is the calibration image `test.jpg` redistributable?
5. **Commercial inference and redistribution:** are uses 3, 4 and 5 permitted; any conditions?
6. **Attribution and agreements:** notices or additional agreements required; patent position; indemnity; any biometric-use restriction.
**To the WIDER FACE owners (2B)**
7. **Dataset permissions:** in the owners' position, does cc by-nc-nd restrict commercial use, or distribution of weights or converted forms of models trained on WIDER FACE? Is a commercial licence or permission available, on what terms and price?
8. Do the five-point landmark annotations used by RetinaFace (published by its authors) carry additional terms?
9. Update/support, audit, term/termination: any such obligations if permission is granted.
4a. **Existing product:** does any answer change the position for the already-shipped `RetinaFace.rknn`? (reviewer note: BrightSign legal should confirm whether this was reviewed previously.)

## 6. What [COMPANY] will NOT do until written answers are received and recorded by its legal reviewer
No new conversion of any RetinaFace weights, no processing of any person's face with it for the new feature, no packaging or redistribution beyond what already ships, and no statement that the model is commercially cleared.

## 7. Requested response
Written reply naming the licence and licensor, the training data and your position on the converted forms; target [N] business days. Contact: [CONTACT] for [COMPANY]; [AUTHORISED SIGNATORY].

---
**Internal reviewer note (remove before sending).** Open risks: replies from a maintainer are not a licence; the WIDER FACE contact may not handle licensing; a public issue exposes the company's interest; the detector is already shipping, so the answer also bears on the existing product. Alternatives if refused: YuNet (same dataset question [U]) or a detector bundled with a licensed recogniser (enquiry 1). Who decides: [legal owner]. Send only after the owner's written approval.
