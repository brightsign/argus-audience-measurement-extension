# Face Search: two-person functional smoke-test dataset (plan)

Nothing here has been collected, requested or processed. No photograph exists, none may be taken, fetched or composed until section 6 is complete. Not legal advice.
Built on `docs/FACE_TEST_MEDIA_REQUIREMENTS.md` (the evaluation requirements and manifest format are not repeated), `scripts/face/validation/manifest_check.py` and `scripts/face/eval_face_matching.py` (the gate for a real evaluation). Model approval is a separate record: `docs/FACE_MODEL_USE_DECISION_YUNET_SFACE.md`.

## 1. What this dataset is, and is not
**It is a functional smoke test**: does the real YuNet + SFace pipeline run end to end on real faces (detection, five landmarks, alignment, embedding, normalisation, cosine, ranked retrieval) and do its raw numbers look sensible: same-person above different-person, two faces in one image both found, no embedding for a no-face image, failures reported without crashing.

**It is not validation.** Two identities cannot support any statement of recognition accuracy, error rates, a threshold, or "works at 640x360". In particular:
* **No threshold calibration is possible** and none is made. With two identities there is one different-person pair at the identity level; the dev / eval split of `manifest_check.py` (at least 5 dev and 10 eval identities, disjoint) cannot be met, so **`eval_face_matching.py` correctly refuses this manifest** and must not be bent to accept it.
* **Calibration versus evaluation identities:** the two volunteers are the *evaluation* identities of the smoke test. They must never be used to choose a threshold, a quality limit or a model setting that is later quoted as evaluated on them. If any setting is tuned while looking at their scores, say so and treat the results as development data.
* **Report raw cosine scores only** (per pair, with the pair's face sizes), rankings, rejection reasons, latency and memory, and the statement "functional smoke test, n = 2 people, no accuracy claim". No "match / no match" labels, no identity confidence from a cosine value.
* A later real evaluation needs the dataset of `FACE_TEST_MEDIA_REQUIREMENTS.md` (disjoint dev and eval identities, buckets, no-face frames) and its own approval.

## 2. Scenarios (the smoke manifest requires exactly these six images)
| Scenario | Image | Content | File name (pseudonymous) |
|---|---|---|---|
| A1 | 1 | Person A (P001), neutral, frontal, even light | `smoke/A_01.jpg` |
| A2 | 1 | Person A, a different pose / light / expression and a different day or place if practical | `smoke/A_02.jpg` |
| B1 | 1 | Person B (P002), as A1 | `smoke/B_01.jpg` |
| B2 | 1 | Person B, as A2 | `smoke/B_02.jpg` |
| AB | 1 | Person A and Person B together in one image, both faces visible | `smoke/AB_01.jpg` |
| NONE | 1 | No person (room, wall, poster without a face; no photograph of a face on a screen or print) | `smoke/NONE_01.jpg` |

**What to photograph.** Same camera class as a phone; JPEG; at least 1280 px on the long side and faces at least 200 px so that the controlled 30 / 50 / 80 / 120 px sizes are made by *down*-scaling (never upsample). Vary between 1 and 2 of each person: head angle (frontal vs about 20-30 degrees), light (window vs lamp), expression. Avoid glasses changes, hats and heavy make-up unless that variation is deliberate and noted. Photographs are taken by the custodian from consenting adult volunteers only: **no public footage, stock photos, web images, colleagues photographed for another purpose, or unidentified people** (`FACE_TEST_MEDIA_REQUIREMENTS.md` section 1).

## 3. Annotation and manifest
`docs/templates/face_eval_manifest.TEMPLATE.json` has the six scenario entries with every field empty. It is refused by `manifest_check.py`, `eval_face_matching.py` and `prepare_smoke_dataset.py` until completed. The custodian enters: approval block (approver, reference, date, consent basis, permitted use `internal offline evaluation`, retention at most 30 days, delete-by, storage path outside Git and outside the player, access list, `encrypted_storage: true`, custodian), per participant the pseudonym, `adult_confirmed`, consent reference and date, per image the SHA-256, source (who took it, under which consent), size, and per face the **human-checked** box and five landmarks (left eye, right eye, nose, left and right mouth corner, image's left/right). A detector proposal may help to place the boxes after the model approval exists, but ground truth is checked by a person. Names, e-mail addresses and the label-to-person key are never in the manifest.

## 4. From photographs to 640x360 display frames
`scripts/face/prepare_smoke_dataset.py` (reuses `make_scale_fixtures.py`; never loads a model):
1. **Controlled sizes.** `make_scale_fixtures.build()` rescales each face-bearing photograph so the face's shorter box side is 30, 50, 80 and 120 px and cuts a 640x360 window centred on it (other faces in the window keep their transformed boxes). Output `frames/size_*.png`.
2. **Synthetic advertisement scenes.** Face patches (same scaling and landmark mapping) are pasted onto generated backgrounds with no person in them:
   * `ad-1-both`: A (120 px, from A1) and B (50 px, from B1): several people in one advertisement.
   * `ad-2-both`: A (80 px, from A2) and B (30 px, from B2): **the same person in a second advertisement from a different photograph**.
   * `ad-3-B-only` (B at 80 px) and `ad-4-A-only` (A at 50 px): the **absent-person queries** (A absent from ad-3, B absent from ad-4).
   * `ad-5-together-photo`: A and B from the one photograph that contains both, 80 px each.
   * `ad-6-no-people` and `no_people_photo.png` (NONE letterboxed): no-face frames.
3. `scene_index.json` records which scene each person appears in (with source photograph and face size); `smoke_frames_manifest.json` carries every transformed box and landmark.
Composite frames are *synthetic scenes around real faces*: they test geometry, size handling and retrieval across scenes, **not** the real capture path (Weston/VOP2 downscale, letterbox, JPEG) that a real evaluation must use.

Minimum usable face size: the size ladder gives the sizes at which detection / embedding still run and where the production gate (`min_face_px` 40) rejects; with two people this is an observation, not an estimate.

## 5. Data handling (applies to the photographs and everything derived)
| Item | Rule |
|---|---|
| Source | photographs taken by the named custodian from consenting adults, listed per image in the manifest (`source`) |
| Consent | signed `docs/templates/face_eval_consent_form.md` (after privacy / legal review) before any photograph; signed original held by the data owner, separately; manifest holds only `consent_ref` and date; withdrawal is honoured at any time |
| Custodian | one named person responsible for storage, access log and deletion; a second person verifies deletion |
| Local storage | one encrypted host directory **outside the Git working tree and outside player storage** (e.g. a LUKS volume path in the approval); directory mode 700, files 600; no cloud, e-mail, chat, shared drive, personal laptop; the player is not used until a separate approval and then only an SD card under physical control |
| Access | the access list in the approval; every access or copy recorded in `custody_log.json` (`access_events`, `copies_made`) |
| Derived data | resized frames, crops, embeddings, `.npz`, reports with per-face rows, converted-model outputs and any `faces.db` rows are biometric-derived: same retention, location and deletion |
| Retention | the shortest period that completes the test, at most 30 days, with a delete-by date in the manifest; derived frames inherit it |
| Deletion | on the delete-by date, on completion or on withdrawal: delete source images, derived frames, crops, embeddings, outputs, reports with per-face rows and every copy; then fill `custody_log.json` `deletion` (date, who, method, scope, verifier, copies checked); where a player was used, follow the purge procedure of `FACE_TEST_MEDIA_REQUIREMENTS.md` section 4; the SD card and flash can keep unlinked blocks, so physical control and encryption matter more than deletion alone |
| Reports | aggregate numbers may be kept; any table with a per-person row or an identifiable crop is deleted with the data. This repository never receives the images, crops or embeddings |
| Incident | loss or unexpected copy: stop, delete, tell the data owner and legal |

## 6. Gates before the first real run (all must exist; none exists today)
1. Signed model-use decision for the exact files (`FACE_MODEL_USE_DECISION_YUNET_SFACE.md` section 6) and an approvals JSON accepted by `yunet_sface_host.py`.
2. Privacy / legal approval of the volunteer sheet, DPIA / retention record, named custodian and access list.
3. Signed consent from each volunteer; completed manifest passing `prepare_smoke_dataset.py` (hashes, consent, scenario coverage, storage outside Git).
4. Only then: `host_face_pipeline.py analyze / rank` on the smoke images and `prepare_smoke_dataset.py` composites; results as in section 1 and `FACE_HOST_REAL_PIPELINE.md`.

## 7. Tests of the kit
`scripts/face/tests/test_prepare_smoke_dataset.py` uses **generated, non-face** images (coloured patterns), flagged `"synthetic": true`. `--synthetic-selftest` accepts only such a manifest and watermarks every output; a real run refuses a synthetic manifest, and a real-flagged manifest is refused in self-test mode (both tested). The template is refused by `manifest_check.py`, `eval_face_matching.py` and `prepare_smoke_dataset.py`. A smoke manifest can never become eligible for `eval_face_matching.py`.
