# Next phase checklist: real face models, authorised media, NPU validation, retrieval accuracy

Starting point: the frozen mock baseline (`docs/FACE_SEARCH_MOCK_BASELINE.md`). Nothing below is approved or started. Gates in **bold** need the owner's written approval before the step; everything runs host-only until the NPU step.

## 0. Before any real-model code
- [ ] Decide the order of the two fixes from `docs/FACE_SEARCH_SAMPLING_LATENCY_ASSESSMENT.md` (filter-before-sample and fair per-session sampling; per-phase timing). They do not need real models and make the later NPU numbers interpretable.
- [ ] Keep `allow_real_biometrics=false`, backend `mock`, scope `synth-`, USB-camera face indexing off in every config until a gate below says otherwise.

## 1. Model licensing and provenance
- [ ] **Written licence decision** for RetinaFace (shipped weights: WIDER FACE is cc by-nc-nd) and for SFace (upstream repository has no licence, training data unstated). Evidence in `docs/FACE_MODELS_COMPLIANCE.md`; the draft enquiry has not been sent.
- [ ] Record for each approved model: source URL, version, licence text, training-data statement, file SHA-256 (these become `approved_detector_sha256` / `approved_embedder_sha256`).
- [ ] Do not convert, package or run the quarantined SFace weights (`face_models_quarantine/`) until the licence gate is passed.

## 2. Authorised face test media
- [ ] **Approved evaluation media** with documented consent or licence, subject/identity labels, retention and deletion rules (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`). No real face of any person is processed before this.
- [ ] Identity-disjoint split: calibration set, evaluation set, never mixed; include hard cases (pose, blur, lighting, small faces, similar-looking pairs, none-present frames).
- [ ] Storage plan: host only, encrypted, outside Git and outside the player; purge procedure agreed (the card is VFAT: deletion does not erase).

## 3. Host integration (real RetinaFace/SFace, still no player)
- [ ] Build with `ENABLE_FACE_MODELS=ON` on the host; run the existing policy tests with the real runner classes (approval gate, no NPU context while blocked, bounded load retries, hash allow-list) in addition to `fake-real`.
- [ ] Numerical parity of the RKNN conversion against the ONNX reference on the approved media (detector boxes, landmarks, embedding cosine); FP16 conversion check; document tolerances (`scripts/face/validation/`).
- [ ] Detector geometry decision (the display frame is 640x360 letterboxed); yaw/pose gate; replace the provisional sharpness gate (it rejects low-edge patterns).

## 4. NPU validation (needs a package: separate approval)
- [ ] **Approval to install a package containing real weights on the dev XT5** (new hash, new rollback, one reboot).
- [ ] Contention with the camera pipeline (Argus 29 fps, NPU core 0 ~80% today): FPS, error counters, and the NPU core used by the face models, over at least 30 minutes of Proof-of-Play traffic.
- [ ] Per-phase latency and memory with real models (the mock gives ~85 ms per frame, of which ~20 ms is model work); decide the global rate or the busy-fraction budget from measurements, not from the mock.
- [ ] Re-run the on-device scope and security suite (`tests/api/faces_xt5_scope_security.py`, `tests/browser/faces_xt5_scope_ui_cdp.py`) and add the real-backend gate checks that the mock cannot exercise: approval refusal, unapproved hash refusal, bounded retries then halt, no NPU context retained while blocked.

## 5. Retrieval-accuracy measurement
- [ ] Define the protocol before looking at results: identification (rank-1, rank-5), verification (TAR at fixed FAR), distributions of same-identity and different-identity scores, confidence intervals (identity-level FMR bounds, `stat_bounds.py`).
- [ ] Calibrate similarity thresholds on the calibration set only; evaluate once on the held-out set; report failures by condition (small, blurred, pose).
- [ ] State limits in the UI and docs: candidates, not verified identities; similarity is not a probability; display-frame quality (640x360, Weston writeback) bounds accuracy.

## 6. Privacy, retention and operations
- [ ] Retention for embeddings (72 h) and crops (24 h) confirmed; admin purge token provisioned and the purge procedure rehearsed; PoP evidence retention policy decided; handling of the 44 old no-face rows (expire 2026-11-26 17:52Z, or approved purge).
- [ ] Legal/privacy sign-off for any deployment beyond the dev player.
