# Face Search mock engineering baseline 2: acceptance (frozen 2026-11-25)

Accepted by the owner on 2026-11-25. This freezes what was tested; it does **not** approve real face recognition. Mock backend, synthetic marker faces, mock similarity scores. The previous baseline (`docs/FACE_SEARCH_MOCK_BASELINE.md`, package `1795470933`) is preserved unchanged.

| item | value |
|---|---|
| Package on the XT5 | `argus-ext-1795607988.zip`, SHA-256 `4f24dc815e78588f7a6215b8ef623af84d13dac91cdf805c076886576a8793cc`, 74,672,667 bytes. Host copies: `stage_floor_20261125/`, `hw_validation_20261123_face/candidate_floor_jump_20261125/` |
| Rollback packages | `argus-ext-1795532460.zip` (SHA-256 `67494349802a54f1b0a9d9c285ff8b76767e36193e7807c1b6f68956b089bd6a`; fair scheduler + late discovery; on the card as `rollback/argus-ext-1795532460.zip.rollback-copy`); `argus-ext-1795470933.zip` (previous frozen baseline, SHA-256 `f753b90c43865c08b662bdba63948c9515773eac5593773fcb6abc16d955fd80`; on the card and in `pkg_v4/`); `argus-ext-1795454131.zip` (older rollback, `pkg_v2/`). None deleted |
| Active config | `visual_memory.faces`: `enabled` true, `backend` `mock`, `allow_real_biometrics` **false**, `live_scan` true, `index_session_prefixes` `["synth-"]`, `discovery_overlap_s` 15, fair scheduler on, rate 6 frames/min, queue/pool caps unchanged, no approved-model lists, no purge token. File SHA-256 `2a03d0f03206eca93192661fd5bc5526414fcde0726ac4b0c6266a3cd76b4c3c` (`pkg_v4/argus-config.live-scan-synth-v2.json`; unchanged before and after the install) |
| Not enabled | real backends, real face models, USB-camera face indexing, purge, `ENABLE_FACE_MODELS` (OFF in the build), test-only backends |
| Source | uncommitted tree (not a git checkout); snapshot `hw_validation_20261123_face/baseline_frozen_20261125/` (`source_snapshot.tar.gz`, `MANIFEST.sha256`) |
| Package content | differs from `1795532460` only in `RK3588/vm_api_server` and `manifest.json` (timestamp); bridge identical; `RetinaFace.rknn` was already shipped and is never loaded (mock backend, `allow_real_biometrics=false`) |

## 1. Accepted functionality
- Fair per-session scheduler with a global rate (6 frames/min), bounded queue (8), per-session pending (4), tracked sessions (16); sessions are served round-robin.
- Late-frame discovery: overlap window 15 s; frames inserted up to 15 s late are always found, up to 45 s when the eligible cursor is idle (floor lag 30 s + overlap 15 s). Later inserts are outside the supported window.
- Bounded discovery cost: after eligible traffic, excluded-only traffic advances the cursor floor (one index probe) and the persisted cursor once per ~60 s of capture time; the per-cycle row scan is bounded (~450-1,050 rows) regardless of how long excluded traffic lasts. Details: `docs/FACE_SEARCH_FLOOR_JUMP.md`.
- Scope: indexing is restricted to `synth-` sessions on every entry point (live scan, backfill, detect, search-by-box); production sessions get no progress rows, observations or crops.
- Restart recovery without duplicates (pending frames recovered, persisted cursor reused).
- Dashboard integration (Face search, scoped backfill action, Display/History/Gallery panels) and Proof of Play, Object Search, Argus unaffected within the tested limits.
- Host tests at the candidate: library suite 289/289; dashboard/API suites listed in `candidate_floor_jump_20261125/test_results/` (faces UI 52/52, faces API, stress, display history 145/145, display search 54/54, D4 auto UI 26/26, D4 display UI 29/29, PoP demo UI 43/43, validation self-test 16/16, and others; logs with SHA-256 in the candidate manifest).

## 2. Hardware results (XT5, 25 Nov 2026, report `docs/FACE_XT5_FLOOR_JUMP_VALIDATION.md`)
- Install: one reboot (first attempt stopped at `umount busy` before any removal; retry succeeded); config unchanged; new non-overwriting backups.
- Scenario C (17.7 min excluded-only after eligible traffic): 726 floor advances, 0 eligible rows read after minute 1, cursor lag 87-90 s and flat, discovery p50 ~2 ms with no upward trend, excluded sessions got 0 progress rows, observations and crops.
- Coverage: 228 + 803 stored eligible pictures with no uncovered picture found; identities not accounted for: 3 of 1,187 (a bounded inference, see section 3 limit 1); 0 duplicates; eligible storage lag max 6.5 s (limit 15 s).
- Restarts: 4 pending frames recovered after a restart during drain; persisted cursor reused after excluded-only traffic (first 77 cycles read 0 rows).
- Latency: discovery p50 1.16 ms; per-frame p50 105 ms; slow tail (p95 1.9 s, max 4.7 s) dominated by `db_commit` SD stalls.
- System: Argus 29 fps; Weston 4.6-4.8 fps while active; CPU 19-23%; Proof of Play 101/101 corroborated; Object Search idle p50 202 ms.
- Security/regression: scope API 56/56, scope UI 22/22, live UI 25/26 + 2 SKIP (the FAIL was the session-name heuristic, since corrected on the host, not re-run); DB `integrity_check` ok.

## 3. Known limitations
1. **Identity accounting is not an exact per-identity proof.** 3 of 1,187 identities were not accounted for; the only mechanism the code allows is a checkpoint row linked to its history row inside a stalled cycle (picture covered through the history row). Per-identity discovery is not logged. "No uncovered picture found", not "exactly zero misses".
2. Supported late window is bounded (15 s always, 45 s idle). Frames stored later than that are not discovered.
3. Sampling skips are by design (6 frames/min; bounded pool, 61 pool-full drops in the test); a skipped frame is not indexed.
4. Frame latency has an SD-card stall tail (`db_commit` up to ~4.3 s). Cause inferred, not proven. SQLite durability settings are unchanged.
5. Boot-launched `vm_api_server` memory (~168 MB vs 58-83 MB): unexplained (P1).
6. Object Search under load p50 205 -> 299 ms difference not attributed (P2).
7. The real-backend policy gate (approval, bounded retries, hash allow-list) is proven only with the test-only `fake-real` backend on the host.
8. 44 old no-face progress rows (29 `filter-test-1`, 15 production `s-1795017623847-aa6f`) remain and expire from 2026-11-26 17:52Z; a purge needs the administrator token (not provisioned) and separate approval. The SD card is VFAT: deletion does not erase.
9. No paired "Face Search disabled" performance run. 25 Nov validation used synthetic 20-30 s ad slots only.

## 4. Open engineering issues
`docs/FACE_SEARCH_OPEN_ITEMS.md`: **P1** boot-launched memory, **P2** Object Search A/B, **P3** live UI test (corrected on the host) and identity accounting (residual uncertainty documented). Host/evidence-only; no XT5 action without approval.

## 5. Outstanding model and dataset approvals (none granted)
- Written licence decision for RetinaFace weights (shipped; WIDER FACE CC BY-NC-ND, no separate weights notice) and SFace (no upstream licence, training data unstated). Evidence `docs/FACE_MODELS_COMPLIANCE.md`; no enquiry was sent.
- The quarantined SFace weights (`face_models_quarantine/`) must not be converted, packaged or run until the licence gate passes. They were not used.
- Approved evaluation media with documented consent/licence, identity labels, retention and deletion rules (`docs/FACE_TEST_MEDIA_REQUIREMENTS.md`). No real face is processed before this.
- Legal/privacy sign-off for any deployment beyond the dev player; admin purge token and rehearsed purge procedure.

## 6. Requirements to begin real-model validation
Per `docs/FACE_SEARCH_NEXT_PHASE_CHECKLIST.md`, all gates written and from the owner:
1. Model licence decisions and recorded provenance (URL, version, licence text, training-data statement, SHA-256 -> `approved_*_sha256`).
2. Approved, identity-disjoint evaluation media (calibration vs evaluation), host-only encrypted storage outside Git and the player.
3. Host integration with `ENABLE_FACE_MODELS=ON`; policy tests with the real runner classes; RKNN-vs-ONNX numerical parity on the approved media.
4. P1 closed or bounded (real models add arenas and NPU buffers) and P2 resolved.
5. Then, with separate approval: a package with real weights on the dev XT5 (new hash, new rollback, one reboot), NPU contention test (>= 30 min), per-phase latency and memory, re-run of the scope/security suites with real-backend gate checks, and a pre-defined accuracy protocol.
Until then keep `allow_real_biometrics=false`, backend `mock`, scope `synth-`, USB-camera face indexing off.

## Operational notes (updated)
- Install/rollback: reviewed installer (`install-on-player-reviewed.sh`, no deletion); the installer ends in `reboot`; stop the presentation via the root-shell descent first; a `umount busy` stop before any removal is retried after a holder scan. Service-only restart: kill `vm_api_server` by PID, restart with `start-stop-daemon --start --background --make-pidfile --pidfile /var/run/bsext-vm-api-server.pid --exec $E/vm_api_server -- --config /storage/sd/configs/argus-config.json --base-dir $E --port 20310`.
- Discovery counters to watch in `/api/vm/faces/status`: `discovery_floor_advances` (rises during excluded-only traffic), `discovery_rows` (flat then), `cursor_utc_ms`, phase p50/p95/p99/max rings.
- Architecture: scheduler `libs/visual-memory/src/face_indexer.cpp` (`discover_live`: overlap window, floor jump, `persist_jump_if_due`, `live_cursor` held behind the oldest pending frame); SQL scope filter in `display_frames_scoped`; evidence and reproduction scripts in `hw_validation_20261123_face/floor_val/`.
- Change control: install, reboot, purge, real-model test, commit or push each need separate approval. **Mock Face Search feature development stops with this baseline.**
