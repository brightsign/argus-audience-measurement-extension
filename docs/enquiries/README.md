# Face model enquiries: index and review checklist (prepared 2026-11-26)

**All three enquiries are DRAFTS for authorised legal/commercial review. Nothing has been sent, emailed, posted or filed as an issue. No model is cleared.** Nothing is sent until the owner approves in writing, and the legal reviewer decides the sender, channel and wording. A repository or hub licence (Apache-2.0, MIT) is not a right in the weights or in the training data. Evidence base: `docs/FACE_MODELS_COMPLIANCE.md`, `docs/FACE_MODEL_LICENSING_DECISION_PACKAGE.md`, `docs/FACE_MODEL_RIGHTS_HOLDER_ENQUIRIES.md`, `docs/FACE_MODEL_ENQUIRY_PRIORITY.md`.

> **2026-11-26 update: scope is FREE POC ONLY.** Enquiry 1 (InsightFace commercial licensing) is WITHDRAWN/SUPERSEDED and will not be sent. Enquiries 2 and 3 stay drafts, unsent, pending approval. New question drafts for free-POC candidates: `FREE_POC_MAINTAINER_QUESTIONS.md` (NOT SENT). Shortlist: `../FACE_MODEL_FREE_POC_SHORTLIST.md`.

| # | Draft | Addressee / channel (unconfirmed) | Files and SHA-256 named | Suggested order |
|---|---|---|---|---|
| 1 | `ENQUIRY_1_INSIGHTFACE_COMMERCIAL_LICENSING.md` | InsightFace licensing, `contact@insightface.ai` (owner's published route, corporate sender required) | `buffalo_l` / `antelopev2` / `buffalo_s`: hashes **to be supplied by the licensor** | first |
| 2 | `ENQUIRY_2_RETINAFACE_ROCKCHIP_WIDERFACE.md` | biubug6 and Rockchip (public issue trackers only; private contact to be found); WIDER FACE owners (personal address on dataset card, low confidence) | `RetinaFace.rknn` `151a1df8ce26390fedab7a2551f0ce906e0034ebbfd77458c0d31e3fd90bb41f` (18,854,115 B); `RetinaFace_mobile320.onnx` `1061ac88e7c833cf058c3e8eb50367dc5e3daadcc14967b5dede8ac4409b86fa` | same day as 1 (needed regardless: the file already ships) |
| 3 | `ENQUIRY_3_FAL_AURAFACE.md` | fal: no licensing contact found; HF discussions (public); `legal@fal.ai`/`safety@fal.ai` are NOT licensing contacts | `glintr100.onnx` `a7933ea5330113b01c9b60351d8f4c33003f145d8470ac5f0e52ee2effe25c60` (260,694,151 B); other repo files by prefix (full values to be copied from the hub) | same day as 1 |

Reference only: OpenCV Zoo SFace `face_recognition_sface_2021dec.onnx` SHA-256 `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79` (38,696,353 B); its enquiry (draft 2A/2B in `FACE_MODEL_RIGHTS_HOLDER_ENQUIRIES.md`) is held back.

## Each draft states the same five intended uses
(1) internal evaluation on BrightSign XT5 / RK3588; (2) offline ONNX-to-RKNN conversion; (3) on-device inference without cloud transfer; (4) potential commercial deployment in digital-signage products; (5) potential redistribution of the weights inside the application package. Each asks about internal evaluation rights, commercial inference and redistribution rights, weight provenance, training-dataset permissions, converted RKNN model rights, pricing and restrictions, attribution/additional agreements, patents, indemnity, biometric/privacy-law responsibilities, update/support, audit rights and term/termination.

## Reviewer checklist (before anything is sent)
- [ ] Owner's written approval to send each enquiry; who signs: [AUTHORISED SIGNATORY].
- [ ] Sending channel and addressee confirmed by BrightSign personnel (all contact details above are unconfirmed; the fal and WIDER FACE ones are low confidence).
- [ ] Public issue/discussion channels are not used unless the reviewer accepts the disclosure of the company's interest; prefer private contacts.
- [ ] Placeholders replaced: [COMPANY], [CONTACT], [AUTHORISED SIGNATORY], [N] business days; the internal reviewer boxes removed.
- [ ] Missing full hashes filled in (InsightFace official hashes: ask the licensor; AuraFace auxiliary files: copy from the hub listing).
- [ ] No statement anywhere that a model is "cleared" or "commercially licensed"; no personal or project-identifying data in the text.
- [ ] Replies stored verbatim with date and sender; a maintainer's comment is recorded as such and is not a licence.
- [ ] Evaluation (E) and commercial deployment/redistribution (C/R) decided separately for each model and file, with the approved SHA-256, scope and expiry in the decision record (its reference is what `scripts/face/convert_face_model_rknn.py --confirm-cleared` requires).

## Tracking table (reviewer's office completes)
| # | Addressee | Channel confirmed? | Approved by / date | Sent by / date | Reply (summary, date) | Evidence stored at | Decision (E / conversion / C / R) |
|---|---|---|---|---|---|---|---|
| 1 | InsightFace | | | | | | |
| 2A | biubug6 / Rockchip | | | | | | |
| 2B | WIDER FACE owners | | | | | | |
| 3 | fal (AuraFace) | | | | | | |

## Until a written decision exists (unchanged)
Backend `mock`; `allow_real_biometrics=false`; scope `synth-`; no real face model on the player; hash allowlists empty; USB-camera face indexing off; SFace weights quarantined; no AuraFace or InsightFace weights downloaded; no real face processed.
