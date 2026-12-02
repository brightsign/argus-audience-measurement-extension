# Face Search: accepted mock hardware baseline (frozen 2026-11-24)

The owner accepted the XT5 mock Face Search scope and security validation (`docs/FACE_XT5_SCOPE_SECURITY_VALIDATION.md`). This page freezes what was tested so later work can be compared with it. **Nothing here is real face recognition**: mock backend, synthetic marker faces, mock similarity scores.

## What is frozen

| item | value |
|---|---|
| Package on the XT5 | `argus-ext-1795470933.zip`, SHA-256 `f753b90c43865c08b662bdba63948c9515773eac5593773fcb6abc16d955fd80`, 74,449,452 bytes. Host copies: `hw_validation_20261123_face/pkg_v4/`, the repository root |
| Verified rollback | `argus-ext-1795454131.zip`, SHA-256 `c609f7114c676880963f9bdf5ce23176c767813ddab0329b814e97d6d1f51a79`. On the card in `/storage/sd/rollback/` and on the host in `hw_validation_20261123_face/pkg_v2/` (hashes match) |
| Active config | `visual_memory.faces`: `enabled` true, `backend` `mock`, `allow_real_biometrics` **false**, `live_scan` true, `index_session_prefixes` `["synth-"]`, no approved-model lists, no purge token. File SHA-256 `2a03d0f03206eca93192661fd5bc5526414fcde0726ac4b0c6266a3cd76b4c3c` (`pkg_v4/argus-config.live-scan-synth-v2.json`; the previous config is `argus-config.json.pre-scope-v4` on the card) |
| Not enabled | real backends, USB-camera face indexing, any purge, any model weights for face recognition |
| Face database | `faces.db` before the validation `ef042135…52c6`, after it `ba0d7f40844ba5e0053f733e6d8822af0b1626347076205a825cecbbc3a40e3a` (223 mock observations in 8 `synth-` sessions, plus the 44 old no-face progress rows). Copies in `scope_val/` |
| Source | uncommitted tree (not a git checkout); snapshot `hw_validation_20261123_face/baseline_frozen_20261124/source_snapshot.tar.gz`, SHA-256 `7ae92c367b8a185319d58e6343d1ba505b9fa2514e5ff53e3f73ed77a4539b7d` (sources, tests, scripts, docs; no build output or third-party trees). Hashes of everything frozen: `baseline_frozen_20261124/MANIFEST.sha256` |
| Rebuild | cross-build and packaging steps in `docs/FACE_XT5_LIVE_SCAN_REPORT.md` section 8 (copy changed dashboard files to `install/RK3588/dashboard` before `./package --ext-only --soc RK3588`, with `ARGUS_DISPLAY_BRIDGE` set; the XT5 build has `ENABLE_FACE_MODELS=OFF` and no `ENABLE_TEST_BACKENDS`) |

## Accepted behaviour (hardware-verified)

- Indexing is fail-closed on every entry point: backfill needs one exact in-scope `session_id`; unknown fields, wildcards, lists, production sessions and production frame ids are refused (56/56 checks on the player); detect and search-by-box follow the same scope; the database stayed byte-identical during the refusal tests.
- Dashboard: the unscoped "index the 50 most recent frames" action is gone; the scoped action is disabled for anything outside `synth-` (22/22), and the existing Face search UI works (28/28).
- Live scanning of `synth-` sessions, restart without duplicates, no model other than the mock pair, Argus 29 fps, Weston preview 5 fps, Object Search and Proof of Play (3/3 checkpoints on 5/5 sessions) unaffected.

## Known limits carried by the baseline (not defects of the validation)

1. **Unfair live sampling**: one `synth-` session was skipped completely (assessment: `docs/FACE_SEARCH_SAMPLING_LATENCY_ASSESSMENT.md`, section 1).
2. **Latency figure**: the 107 ms to 200 ms "increase" is an artefact of an EMA snapshot, not a slowdown; occasional 1-3 s frames exist (same document, section 2).
3. The real-backend policy gate (approval, bounded retries, hash allow-list) is proven on the host with the test-only `fake-real` backend only.
4. The 44 old no-face progress rows (29 `filter-test-1`, 15 production `s-1795017623847-aa6f`) remain; they expire from 2026-11-26 17:52Z; a purge needs an administrator token that is not provisioned and separate approval.
5. No paired "Face Search disabled" performance run; SD card is VFAT, so deleted data can remain on the raw card.

## Change control

The player stays on this package and config until a new package is approved. Real-model work happens on the host only, behind `allow_real_biometrics=false`, and any install, reboot, real-model test, purge, commit or push needs separate approval.
