# Real-face media collection checklist (two-person functional smoke test)

Separate from the synthetic NPU test. Nothing has been collected. Details: `FACE_EVAL_DATASET_PLAN.md`, `templates/face_eval_consent_form.md`, `templates/face_eval_manifest.TEMPLATE.json`. Not legal advice; privacy/legal review decides the legal basis.

## Before anyone is photographed (custodian completes; refused by tooling otherwise)
- [ ] Two adult volunteers identified to the custodian only; pseudonyms P001 / P002 in all project files.
- [ ] Signed consent per volunteer: purpose (internal biometric face-search PoC), what is processed (photos, derived crops, landmarks, embeddings, similarity scores), who may access, no sharing/redistribution, no commercial use, right to withdraw and have data deleted.
- [ ] Named media custodian; storage location (encrypted, access list); copies on the XT5 SD card only during the approved run.
- [ ] Retention end date and deletion procedure written down, including that SQLite/FAT deletion does not erase raw SD blocks (use a dedicated card that is erased/destroyed per the procedure).
- [ ] Model-use decision recorded by an authorised reviewer (currently PENDING, `approvals/approvals.json`).
- [ ] Manifest completed from the template; `manifest_check.py` accepts it.
- [ ] Hardware-test approval separate for the XT5 run.

## What to capture
- [ ] 6 stills: A1, A2 (different pose/light/day), B1, B2, AB (both in one frame), NONE (no face; not a photo of a face).
- [ ] JPEG, >= 1280 px long side, faces >= 200 px (smaller sizes are made by down-scaling); pose and expression variety; no minors, no bystanders, no identifying backgrounds.
- [ ] Planned ads (host-built from the stills by `prepare_smoke_dataset.py`): Ad 1 = A; Ad 2 = A + B; no-face control.
- [ ] Never use production ads, audience-camera footage, public-footage people or screenshots of faces.

## Run order after approvals
1. Ubuntu ONNX reference (host_face_pipeline / eval_face_matching, raw scores only, no thresholds).
2. Same images through the standalone XT5 NPU app (`face_npu_smoke`, own hardware approval).
3. Compare: boxes, 5 landmarks, aligned crops, SFace embeddings, same- vs different-person cosine, Top-K, latency.
4. Report n=2 raw numbers with "functional smoke test, no accuracy claim".
5. Delete per the retention procedure; record the outcome.
