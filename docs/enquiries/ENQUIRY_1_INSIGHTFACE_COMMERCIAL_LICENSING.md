# ENQUIRY 1 (WITHDRAWN / SUPERSEDED 2026-11-26, NOT SENT): InsightFace commercial model licensing

> **WITHDRAWN.** The owner has re-scoped licensing to a free proof of concept only; no commercial recognition-model licence will be purchased, so this enquiry will not be sent. Content kept for the record. See `docs/FACE_MODEL_FREE_POC_SHORTLIST.md`. InsightFace pretrained models stay excluded (owner states non-commercial research only).


**Status: DRAFT for authorised legal/commercial review. Nothing has been sent, posted or submitted.** No model is cleared; nothing here is a legal opinion. Facts marked [V] were read on a primary page on 2026-11-26, [V-2] come from the 17 Nov review (`docs/FACE_MODELS_COMPLIANCE.md`), [U] are unverified.

## 1. Addressee and channel (BrightSign personnel must confirm before sending)
| item | value | source | confidence |
|---|---|---|---|
| addressee | InsightFace licensing (commercial model licensing team) | owner's page "Models Commercial Licensing", https://www.insightface.ai/services/models-commercial-licensing [V] | high that this is the published route |
| channel | `contact@insightface.ai`, "email via your corporate address" | same page [V] | high for the address; **sender must use a corporate address** |
| alternative address | `recognition-oss-pack@insightface.ai` | a mirrored README only [U] | low, possibly outdated; do not use unless the reviewer confirms |
| price | "Custom", not published | same page [V] | n/a |

## 2. Background (neutral)
[COMPANY] develops digital-signage media players with a Rockchip RK3588 NPU. We are assessing face-embedding models for a similarity-search feature that runs on the player. InsightFace's published statements: code under MIT; the pretrained models and the training data with annotations "are available for non-commercial research purposes only"; commercial use of the open recognition models goes through a licence from InsightFace [V]. We do **not** treat any InsightFace model as licensed or cleared for us, and no InsightFace weights have been downloaded, converted or run by [COMPANY] for this enquiry.

## 3. Models and files concerned
| model pack | file (as published) | SHA-256 |
|---|---|---|
| `buffalo_l` (recogniser and detector) | exact file list to be supplied by the licensor | **to be supplied by the licensor** (our documents hold only third-party mirror hashes, not official ones) |
| `antelopev2` | to be supplied by the licensor | to be supplied by the licensor |
| `buffalo_s` | to be supplied by the licensor | to be supplied by the licensor |
| reference only (not a request): OpenCV Zoo `face_recognition_sface_2021dec.onnx` | | `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` |
Please also tell us whether any closed-source/"more accurate" models or an embedded SDK with prebuilt RK3588 bundles are available under the same agreement.

## 4. Intended use (five separate items; please answer each one separately)
| # | Intended use | Needed for |
|---|---|---|
| 1 | Internal evaluation on BrightSign XT5 / RK3588 hardware (and a controlled host), on media with documented consent or licence | evaluation |
| 2 | Offline ONNX-to-RKNN conversion (FP16 or INT8) of the licensed weights by [COMPANY] | evaluation and product |
| 3 | On-device inference only: embeddings computed and stored on the customer's player, no cloud transfer of images or embeddings | product |
| 4 | Potential commercial deployment in [COMPANY] digital-signage products | product |
| 5 | Potential redistribution of the model weights (original or converted RKNN form) inside the application package delivered to customers | product |

## 5. Questions
1. **Internal evaluation:** is a limited or trial evaluation licence available before purchase, on what terms and for how long? Are use items 1-2 covered by it?
2. **Commercial inference and redistribution:** does a commercial licence cover use items 3, 4 and 5, per device, per product or one-off? Any limit on units, territories, customers or sub-licensing?
3. **Pretrained-weight provenance:** for each file named in section 3, who trained it, from what starting point, and which licence applies to it (distinct from the MIT code)?
4. **Training-dataset permissions:** which datasets were used, and does InsightFace warrant that it may license weights trained on them for commercial use and redistribution? Are the datasets' own terms (MS1M/VGG2/CASIA-class sets described as non-commercial) addressed by the licence?
5. **Derivative or converted models:** are RKNN/FP16/INT8 conversions and ONNX re-exports covered, and may the converted file be redistributed? Who owns the conversion?
6. **Pricing and restrictions:** price model and range, minimum commitment, field-of-use or biometric restrictions, prohibited applications.
7. **Attribution and additional agreements:** notices, licence texts, marking of modified files, NDA, a separate SDK agreement.
8. **Patents:** any patent grant or restriction attached to the models.
9. **Indemnity and warranty:** IP infringement, data-provenance and training-data indemnity; liability caps.
10. **Biometric/privacy-law responsibilities:** which responsibilities the licence places on [COMPANY] (consent, DPIA, retention, special-category data), and whether the licensor supports compliance.
11. **Update, support and audit:** model updates, security fixes, support terms, audit/reporting rights.
12. **Term and termination:** duration, renewal, what happens to shipped products on expiry or termination.
13. Do the InspireFace SDK RK3588 bundles fall under the same agreement, and can they be used instead of our own runner?

## 6. What [COMPANY] will NOT do until a written answer is received and recorded by its legal reviewer
No download of the pretrained packs for any product purpose, no conversion, no processing of any person's face, no packaging or redistribution, and no description of any InsightFace model as commercially cleared.

## 7. Requested response
A written reply (PDF or email) naming the covered files with SHA-256 values, the licence draft or terms, and a price indication; target reply within [N] business days. Contact: [CONTACT], on behalf of [COMPANY]; signature block: [AUTHORISED SIGNATORY].

---
**Internal reviewer note (remove before sending).** Open risks: price and field-of-use unknown; open packs are non-commercial and must stay unused; whether one licence can also replace the shipped RetinaFace detector (see enquiry 2); biometric-law duties will remain ours. Who decides: [legal / commercial owner]. Send only after the owner's written approval; keep the reply verbatim; an unsigned email is not a licence.
