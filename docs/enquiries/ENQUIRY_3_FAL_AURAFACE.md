# ENQUIRY 3 (DRAFT, NOT SENT): fal AuraFace-v1 pretrained weights

**Status: DRAFT for authorised legal/commercial review. Nothing has been sent, posted or submitted; no public discussion has been opened.** No model is cleared; nothing here is a legal opinion. [V] = primary page/hub metadata read 2026-11-26, [U] = unverified. No AuraFace file has been downloaded, converted or run.

## 1. Addressee and channel (BrightSign personnel must confirm before sending)
| item | value | source | confidence |
|---|---|---|---|
| addressee | fal (publisher of `fal/AuraFace-v1`); a sales or legal contact is **not identified** | https://huggingface.co/fal/AuraFace-v1 [V] | the reviewer must find a licensing contact via https://fal.ai |
| public channel | model discussions page (discussion #6 already asks for training code) | https://huggingface.co/fal/AuraFace-v1/discussions [V] | channel exists; public and outward-facing: use only if the reviewer approves |
| `legal@fal.ai`, `safety@fal.ai` | listed for acceptable-use and trust-and-safety reports | https://fal.ai/legal/ [V via search] | **neither is stated to handle model-licensing questions: do not use without confirmation** |

## 2. Background (neutral)
The AuraFace-v1 model card declares `license: apache-2.0` and says the model was "trained on a commercial dataset comprising face images from various sources" and "to enable its usage in commercial setting"; the dataset is not named, no contract or licence for it is cited, and no datasheet is published [V]. The same repository also contains files that match the size and SHA-256 of same-named files in third-party mirrors of InsightFace's non-commercial packs [V for the match; U that the mirrors are faithful]. We do not treat AuraFace as cleared.

## 3. Files concerned (repository `fal/AuraFace-v1`, revision `af6d057c9b0ec4071d4c49c80e3539258798b609`, last modified 2024-08-26)
| file | size | SHA-256 | role |
|---|---|---|---|
| `glintr100.onnx` | 260,694,151 bytes | `a7933ea5330113b01c9b60351d8f4c33003f145d8470ac5f0e52ee2effe25c60` (hub LFS metadata) | recogniser (ResNet100 / ArcFace-style, per the card): the file of interest |
| `scrfd_10g_bnkps.onnx` | per hub | prefix `5838f7fe…85b5b91` in our package; **full value to be taken from the hub listing before sending** | detector; matches a same-named InsightFace file in a mirror |
| `2d106det.onnx` | per hub | prefix `f001b856…109dbf`; **full value to be taken from the hub listing** | landmarks; matches a same-named InsightFace file in a mirror |
| `1k3d68.onnx`, `genderage.onnx` | per hub | not recorded | InsightFace-named files |
| reference: mirror `glintr100.onnx` | 260,665,334 bytes | prefix `4ab1d643…534cdf` | different from the AuraFace file |
Reference only: OpenCV Zoo SFace `face_recognition_sface_2021dec.onnx`, SHA-256 `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79`. Of the files above we would use only `glintr100.onnx` (about 6.7x the SFace file; FP16/NPU feasibility not assessed).

## 4. Intended use (five separate items; please answer each one separately)
| # | Intended use |
|---|---|
| 1 | Internal evaluation on BrightSign XT5 / RK3588 hardware (and a controlled host), on media with documented consent or licence |
| 2 | Offline ONNX-to-RKNN conversion (FP16 or INT8) of `glintr100.onnx` by [COMPANY] |
| 3 | On-device inference only, no cloud transfer of images or embeddings |
| 4 | Potential commercial deployment in [COMPANY] digital-signage products |
| 5 | Potential redistribution of the weights (original or converted RKNN form) inside the application package delivered to customers |

## 5. Questions
1. **Internal evaluation:** does the Apache-2.0 declaration cover use items 1-3 for `glintr100.onnx`, and are any additional terms attached?
2. **Commercial inference and redistribution:** may we perform uses 4 and 5 under Apache-2.0 alone, or is a separate agreement needed? Any field-of-use or biometric restriction?
3. **Weight provenance:** who is the licensor and copyright holder of `glintr100.onnx`? Was it trained from scratch, initialised or distilled from any InsightFace/Glint or other model?
4. **Training-dataset permissions:** name and licensor of the "commercial dataset", the terms under which fal obtained it, and written confirmation that fal may license weights trained on it for commercial use and redistribution, including consent/data-protection basis for the faces.
5. **Bundled files:** why do `scrfd_10g_bnkps.onnx`, `2d106det.onnx` (and other InsightFace-named files) in the repository match InsightFace files, and under which licence are they distributed? Do they affect the status of `glintr100.onnx`?
6. **Derivative or converted models:** are RKNN, FP16/INT8 and ONNX re-exports covered, and may we redistribute the converted file? Does anything restrict fine-tuning?
7. **Pricing and restrictions:** is any fee or commercial agreement available or required; support or SLA?
8. **Attribution and agreements:** notices, licence text, marking of modified files, additional agreements.
9. **Patents and indemnity/warranty:** any patent statement; any IP, provenance or data-protection indemnity (Apache-2.0 offers none).
10. **Biometric/privacy-law responsibilities** placed on [COMPANY] as licensee.
11. **Update, support and audit:** model updates or corrections, support, audit rights.
12. **Term and termination:** whether the declaration can be withdrawn and how that affects shipped products.
13. Is an accuracy datasheet (e.g. evaluation on independent benchmarks) available?

## 6. What [COMPANY] will NOT do until a written answer is received and recorded by its legal reviewer
No download of `glintr100.onnx` or any other repository file, no conversion, no processing of any person's face, no packaging or redistribution, no use of the InsightFace-named files, and no description of AuraFace as commercially cleared.

## 7. Requested response
Written reply (email or signed statement) answering questions 1-6 at minimum; target [N] business days. Contact: [CONTACT] for [COMPANY]; [AUTHORISED SIGNATORY].

---
**Internal reviewer note (remove before sending).** Open risks: dataset unnamed; licensor unclear; mixed repository; no licensing contact found; much larger model and lower accuracy than ArcFace per the publisher; an Apache-2.0 declaration on a hub page is not evidence of the training-data rights. Who decides: [legal owner]. Send only after the owner's written approval; a hub discussion reply is not a licence.
