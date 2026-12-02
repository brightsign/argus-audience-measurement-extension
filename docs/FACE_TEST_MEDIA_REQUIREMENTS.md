# Face Search: approved test-media requirements

Nothing described here has been collected, requested or processed. This is the **minimum approved dataset** and the handling rules for the real-model validation (`docs/FACE_VALIDATION_PROCEDURES.md`).
`scripts/face/validation/manifest_check.py` encodes the numeric requirements: no evaluation script reports a threshold or an accuracy figure unless the manifest passes it.

## 1. Approval before any collection or processing
* Written approval from BrightSign legal / data governance naming: approver, reference, date, **consent basis** (explicit written consent of each person, or a licensed dataset whose licence permits this use), permitted use (internal offline technical evaluation only), retention, delete-by date, storage path, access list, encrypted storage.
* Biometric data is special-category data in several jurisdictions (GDPR Art. 9, some US state laws): a legal basis, a data-protection impact assessment and a retention / deletion record are part of the approval, even for a proof of concept.
* Consented volunteers must be able to withdraw: their data is deleted on request, and the manifest identifies each person only by a pseudonymous label (P001...), never a name. The key linking labels to people, if any, is held separately by the data owner and never on the evaluation host.
* Licensed datasets: the licence must permit evaluation of a commercial product's model; many face datasets are non-commercial research only (this is exactly the open question for the model weights, see `docs/FACE_MODELS_COMPLIANCE.md`). No dataset is to be used without a documented licence check.
* No audience-camera images, no images of staff or visitors collected for another purpose, no scraped web images.

## 2. How the frames must be produced
Evaluate what the product sees: the **stored 640x360 Weston/VOP2 display frame** (the 1280x800 screen scaled by 0.45, letterboxed, JPEG), produced by the real capture path from an approved advertisement video playing on the player (or, for the host-only stages, by rendering the approved video through the same scaling / letterbox / JPEG steps).
Original high-resolution photographs are not a valid proxy: the usable face size and the compression artefacts at 640x360 are the question being measured.

## 3. Minimum dataset (enforced by `manifest_check.py`)
| requirement | minimum | why |
|---|---|---|
| independent subsets | **dev / calibration** and **eval**, with **disjoint identities** (and preferably disjoint source advertisements) | thresholds and quality gates are calibrated on people the evaluation never sees |
| identities | >= 5 in dev, >= 10 in eval | spread between people |
| frames per identity | >= 5 different frames each (different poses / positions / sizes) | genuine pairs across frames |
| same person in two advertisements | >= 3 eval identities appear in >= 2 different advertisements | cross-advertisement matching |
| multiple distinct faces | >= 20 eval frames with 2 or more faces (different people) | independent handling of several faces |
| face size / quality buckets (eval) | >= 30 faces each of **small** (< 40 px stored), **medium** (40-70 px), **large** (> 70 px) and **blurred** (any size, low sharpness) | recall and rejection by size; small faces are expected to be rejected by the 40 px gate: that behaviour is measured, not assumed |
| no-face frames (eval) | >= 50 frames of the same advertisements without a face (faces absent, crowds of non-faces, posters, text) | false-positive rate of the detector |
| annotations | per face: pseudonymous identity, box, 5 landmarks (left eye, right eye, nose, left and right mouth corner), bucket; two annotators for landmarks on a 10 % sample to estimate annotation error | ground truth for recall, NME, alignment |
| resolution | every frame 640x360 | the stored format |

**Statistical reach (corrected).** An earlier version of this paragraph said that N impostor pairs bound the false-match rate at about 3/N and that the minimum dataset bounds it at 0.25 %. That was wrong: impostor face pairs are not independent trials (see `docs/FACE_DATA_LIFECYCLE.md` section 8). The independent units are **identities**. 10 eval identities x 5 frames give about 1,100 impostor face pairs but only **45 identity pairs** (and 5 pairs that share nobody). With zero false matches observed the 95 % upper bound on the false-match rate is about **6.4 %** (identity-pair basis, optimistic) to **45 %** (disjoint pairs, conservative) - not 0.25 %. To bound the rate at 1 % one needs about 25 eval identities (identity-pair basis) and at 0.1 % about 78; the conservative basis needs 598 and 5,990. Every report must state the number of identities, the identity-bootstrap interval (`retrieval_eval.py` prints it) and the unit used for any bound; the naive pair-level interval must not be quoted alone (in the coverage study it covered the truth only 47-84 % of the time at a nominal 95 %). A dataset of the minimum size supports a **feasibility statement and ranked-retrieval results (rank-1 / rank-5 with intervals), not a threshold or a production claim**. A search over a 20,000-face index multiplies any pair-level rate by the gallery size (about 20 false matches per query at 1e-3).

## 4. Retention, access and purge
| control | requirement |
|---|---|
| retention | the shortest period that completes the evaluation, **at most 30 days**, with an explicit delete-by date in the manifest; on the player `embedding_retention_hours` / `crop_retention_hours` are set shorter than the defaults (for example 24 h / 12 h) and `max_observation_age_hours` (retention from capture) for the run; the order crop <= embedding <= source JPEG <= source metadata is checked at start-up (`docs/FACE_DATA_LIFECYCLE.md` section 2) |
| storage | one controlled host (encrypted disk) and the test player; no cloud storage, no e-mail, no personal laptops, no copies on shared drives; the player's SD card is physically controlled |
| access | a named access list (in the approval), recorded; the dashboard of the test player is not exposed to the network during the run |
| derived data | embeddings, crops, `faces.db`, `.npz` embeddings, annotation files and reports with per-face rows are **biometric-derived** and follow the same retention and purge; aggregate tables (counts, rates) contain no per-person data and may be kept |
| Proof-of-Play frames | the display-history and checkpoint JPEGs of the evaluation sessions **are the faces themselves** (7-day JPEG / 30-day metadata retention by default): shorten that retention for the run and purge those sessions at the end. A per-session purge now exists on the host (`faces`, `faces+history`, `faces+history+checkpoints` scopes, dry run by default, approval and policy gated; `docs/FACE_DATA_LIFECYCLE.md` section 3); it has not been run on a player. Releasing the evidence itself needs the PoP owner's approval |
| purge procedure | (1) `purge_verify.py snapshot` (fingerprints); (2) a dry run of `POST /api/vm/faces/purge {"session_id": ..., "scope": ...}` then the real purge per session, or `{"all": true, "confirm": "delete all face data"}` (rows, vectors, crops, progress; `secure_delete` + `VACUUM`); (3) remove evaluation copies on the host (frames, crops, embeddings, annotations, converted outputs, fingerprints); (4) shorten / prune Proof-of-Play history of the evaluation sessions; (5) `purge_verify.py verify --all ... --absent <host paths>` must print `PURGE VERIFIED`; (6) record the verification (date, operator, output) with the approval |
| limits | flash storage can keep unlinked blocks until reused, so physical control and encryption matter more than deletion alone; SQLite `secure_delete` was verified to zero deleted vectors in `faces.db` (plain `DELETE` left every copy), but the existing `pop.db` (checkpoint / history embeddings) and `objects.db` do not run `secure_delete` |
| incident | loss or unexpected copy of any file: stop, purge, notify the data owner and legal |

## 5. Manifest format (checked by `manifest_check.py`)
```json
{
  "dataset_id": "...", "synthetic": false,
  "approval": {"approved_by": "...", "approval_ref": "...", "date": "YYYY-MM-DD", "consent_basis": "...", "permitted_use": "internal offline evaluation",
               "retention_days": 30, "delete_by": "YYYY-MM-DD", "storage_path": "...", "access_list": ["..."], "encrypted_storage": true},
  "items": [{"image": "relative/path.jpg", "frame_id": 1, "subset": "dev|eval", "ad": "ad-x", "width": 640, "height": 360,
             "faces": [{"identity": "P001", "bucket": "small|medium|large|blurred", "box": [x, y, w, h], "landmarks": [[x, y], ... 5 points]}]}]
}
```
