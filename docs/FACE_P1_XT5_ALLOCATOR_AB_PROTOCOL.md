# P1 XT5 allocator A/B validation: protocol (NOT APPROVED, NOT RUN)

**Status 2026-11-26: prepared on the host only. Nothing in this document has been executed on the XT5; no request was sent to the player, no package installed, no reboot.** Approval text in section 10. Companion: `docs/FACE_P1_MEMORY_INVESTIGATION.md` (mechanism, host results).

## 1. Question and artefacts
Does the allocator tuning (`mallopt`: mmap threshold 512 KiB, trim threshold 1 MiB, arena max 8; `--no-malloc-tune` switches it off) (a) reduce the memory of `vm_api_server` on the RK3588, (b) bring the **boot-launched** process in line with a service-restarted one (the original P1 question), and (c) cost no material latency or CPU on 8 cores? The host result (RSS 161.6 -> 16.3 MB, 24 cores, mock models) **may not reproduce on the RK3588**: 8 cores (up to 64 arenas under default glibc), real NPU contexts, real display frames, glibc 2.31. Nothing below assumes it.

| item | value |
|---|---|
| Candidate package | `stage_alloc_20261126/argus-ext-1795702389.zip`, SHA-256 `b928209e3dc1efe102ebf71bdd73be647db79bad4fc6f3fb709d672d29c9edd4` |
| Candidate binary | `RK3588/vm_api_server`, SHA-256 `3cb280082f3c336b6365c0579dc0ee81db0bc097a112833ec606ac2c512839f4`; `ENABLE_FACE_MODELS=OFF` (no real-model code), no test backends; same binary for every arm |
| Installed baseline (stays until approved) | `argus-ext-1795607988.zip`, SHA-256 `4f24dc815e78588f7a6215b8ef623af84d13dac91cdf805c076886576a8793cc`, config `2a03d0f0...` unchanged |
| New in the binary | allocator tuning; `process_malloc` block in `GET /api/vm/status`: `tuning` (`tuned`/`disabled`), `settings[{name,candidate_value,source,applied}]`, `heap_in_use_bytes`, `heap_free_bytes`, `heap_arena_bytes`, `mmapped_bytes`, `trimmable_top_bytes`. Nothing else differs from the baseline in the compiled sources |
| Harness (host-validated) | `hw_validation_20261123_face/p1_mem/xt5_ab/`: `alloc_ab_workload.py` (client-only phased workload + 2 s sampler), `xt5_mem_snapshot_v2.sh` (read-only root-shell snapshot), `analyze_alloc_ab.py` (summaries, bootstrap comparisons, verdict), `test_analysis.py`, `host_validate.py` |

## 2. Arms and order (one install reboot; service restarts for the rest)
| arm | process | launch | purpose |
|---|---|---|---|
| **R** | boot-launched, tuned | the process started by `bsext_init` right after the single install reboot | the P1 question: boot vs restart |
| **N1, T1, N2, T2** | service-restarted | N = `--no-malloc-tune`, T = tuned; **alternating N1, T1, N2, T2** | allocator effect; repeats give the A/A spread |
| **PA** | service-restarted, short | tuned binary with `MALLOC_ARENA_MAX=2` | precedence: operator environment wins |
| **PG** | service-restarted, short | tuned binary with the glibc tunables variable `glibc.malloc.arena_max=3` | precedence via tunables on the target glibc 2.31 |

Restart procedure (the one already used on 25 Nov, `floor_val/restart_a.cmd`): root-shell descent via `bsdrive.py descend-run`, snapshot, kill `vm_api_server` by PID, relaunch with `start-stop-daemon --start --background --make-pidfile --pidfile /var/run/bsext-vm-api-server.pid --exec $E/vm_api_server -- --config /storage/sd/configs/argus-config.json --base-dir $E --port 20310`, then `#REBOOT` (restarts the player software only). **For manually launched arms the launch goes through `--exec /bin/sh -- -c 'exec $E/vm_api_server ... 2>>/storage/sd/logs/vm_api_server_<arm>.err'`** (the shell execs, so the pid and the pidfile stay valid) so the `mallopt` log lines are kept; N adds `--no-malloc-tune`; PA/PG put `MALLOC_ARENA_MAX=2` / the tunables setting in front of `exec`. The boot-launched arm R has no stderr log: its settings are verified through `process_malloc` and the smaps arena table.

### Confounders (stated, not hidden)
1. **Launch path** differs for R (init) and the rest (root shell): R-vs-T compares launch paths *and* nothing else of interest; T-vs-N compares only the allocator because both are launched the same way. R can therefore answer P1 only together with the T/N result.
2. **Process age and workload timing:** every arm uses the same phase clock starting <= 10 s after process start. R starts its workload as soon as the API answers, to catch the first-70-second growth seen on 25 Nov.
3. **Page cache:** cold after the reboot (R only); warm after restarts. R's first minutes include cold DB reads; the post-phase RSS comparison is not affected by that.
4. **Presentation interruption:** each manual restart stops the presentation for about 40 s (root-shell descent) and the player software restart overlaps the first minute of the arm; the same holds for all manual arms. Total interruptions: 6 restarts = about 4 minutes, plus the install reboot.
5. **Concurrent synthetic work:** PoP sessions use `synth-` ids, so the (mock) Face Search live scan runs in every arm; equal across arms, and it keeps the mock baseline configuration.
6. **Run-to-run variance:** the two-speed Object Search latency (`docs/FACE_P2_OBJECT_SEARCH_INVESTIGATION.md`) means a single arm can look slow; the A/A pairs (T1/T2, N1/N2) measure that spread, and the decision rule uses it.

## 3. Phases per arm (same for R, T, N)
| phase | length | traffic |
|---|---|---|
| startup | 3 min | light: one `GET /api/vm/status` per 2 s + sampler |
| sustained | >= 12 min | mixed: 2 clients polling status / `pop/status` / `frames?limit=100` at about 4 req/s each, 1 client Object Search `region_id 1` at 1 q/s, 1 client image-similarity search by upload (40 KB-class JPEG every 10 s, a multi-MB JPEG every 60 s: the large-request-body allocator trigger), PoP synthetic sessions back to back (`--pop-sessions`, device only, `synth-ad-a2:synth-ad-a2`, offsets 2/10/18 s) |
| post | >= 5 min | idle: one status poll per 10 s + sampler |
PA and PG: startup + 2 minutes of the sustained mix + 2 minutes idle (precedence only).
Request budget per full arm: about 7,700 workload requests + about 1,900 sampler requests; the whole plan about 55,000 requests over about 2.3 hours including restarts. NPU: the uploads use the MobileNet embedder (core 1) about 7 times a minute.

## 4. Metrics (all read-only)
* From the harness (every 2 s): `vm_api_server` RSS/HWM and CPU jiffies (`/api/pop/system`), host CPU busy, SD sectors written, Argus capture fps, Weston/display fps, `process_malloc` block. Per request: class, status, latency (429 separate, never a latency sample).
* From `xt5_mem_snapshot_v2.sh` (root shell, only inside the restarts already in the plan: before each kill, plus once at the end of R's sustained phase if a restart is approved there): `RssAnon`/`RssFile`/`RssShmem`, `VmHWM`, arena table (anonymous mappings on a 64 MiB boundary), `minflt`/`majflt`, CPU ticks, voluntary/non-voluntary context switches, thread count, `Cpus_allowed_list`, cgroup, limits, environment **key names only** (values never printed), presence of `MALLOC_*` / tunables names, CPU frequency/governor, thermal. Never run as an extra interruption.
* Page faults and context switches exist only in the snapshots; per-phase deltas therefore come from the snapshot pairs of one arm (the post-phase snapshot is taken just before that arm's end restart).

## 5. Decision criteria (constants in `analyze_alloc_ab.py`)
| criterion | PASS |
|---|---|
| latency | tuned/untuned p95 (all requests, sustained) not above `1 + max(20 %, 2 x A/A spread)` **with** a bootstrap 95 % CI lower bound > 1 (otherwise PASS); Object Search p95 reported separately |
| CPU | host CPU busy (sustained) tuned minus untuned <= 5 points |
| Argus fps | p5 of capture fps >= 27 in every arm |
| PoP | every synthetic session 3/3 checkpoints |
| P1 | R post-phase RSS within 15 % of T post-phase RSS **and** R arena table <= 8 mappings, each < 8 MiB |
| precedence | PA reports `M_ARENA_MAX` source `operator`, not applied, arena mappings <= 2; PG the same with <= 3 |
| allocator effect | INFO: T vs N post-phase RSS reduction, arenas, anonymous memory (reported as measured; no target) |
Overall: PASS only if every criterion with data passes; missing data -> INCOMPLETE. A tuned-arm RSS that is not lower than the untuned arm is a legitimate result (the fix would then not be justified on the device); do not tune the thresholds to improve it.

## 6. Stop conditions (stop the plan, report, restore if asked)
Argus capture fps < 27 for 60 s; `/api/vm/status` `errors` non-empty or ingest not `ok` for > 60 s; `vm_api_server` crash or unexpected restart; PoP checkpoint < 3/3 not explained by a restart overlap; Weston preview below 4 fps while a session is active; thermal above 75 C; any database `integrity_check` failure after the plan; the bridge restarting.

## 7. Package comparison (done on the host, `hw_validation_20261123_face/candidate_alloc_20261126/`)
Installed baseline vs candidate: 224 files in each squashfs; **only `RK3588/vm_api_server` and `manifest.json` differ**; `argus_display_bridge`, Argus (`attention_demo`), `dashboard-server`, dashboard files, models (`RetinaFace.rknn`, `yolox_s.rknn`, MobileNet embedder), libraries and configs are byte-identical; the installer script differs only in the generated volume size and hash. Real biometric processing stays disabled: `ENABLE_FACE_MODELS=OFF` (no runner symbols, no `fake-real`), config `allow_real_biometrics=false`, scope `synth-`.

## 8. Deployment (only after approval)
1. Verify the candidate hash on the host and on the card (`sha256sum`), and the baseline zip and previous rollback copies still on the card; never delete a zip.
2. Back up under **new** names before installing: `configs/argus-config.json.pre-alloc`, `rollback/{faces,pop,objects}.db.pre-alloc`, and the visual-memory store files if desired (copies, not moves).
3. Install with the reviewed installer (no `rm`/deletion; the same one used on 25 Nov) through the root-shell descent; ONE reboot; wait for the API; start arm R immediately.
4. Run arms N1, T1, N2, T2, PA, PG as in section 2; keep every artefact in a new evidence directory with a `MANIFEST.sha256`.
5. At the end: leave the candidate installed only if the owner decides; otherwise roll back.

## 9. Rollback
The baseline `argus-ext-1795607988.zip` (SHA-256 `4f24dc81...793cc`) and the previous rollback `argus-ext-1795532460.zip` (`67494349...089bd6a`) remain on the card/host; rollback = reinstall `1795607988` with the same reviewed installer (one more reboot), config unchanged (the candidate does not touch it), DB copies `*.pre-alloc` available. The candidate changes no schema and no config, so no data migration is involved. Reboot budget: 1 for the install, 1 more only if rollback is needed.

## 10. Exact approval requested (not yet given)
"Approve one controlled installation of `argus-ext-1795702389.zip` (SHA-256 `b928209e...d9edd4`) on the development XT5 192.168.0.165, with new-name backups, the reviewed installer, **at most one reboot** (plus one for rollback only if needed), followed by the allocator A/B plan in `docs/FACE_P1_XT5_ALLOCATOR_AB_PROTOCOL.md`: six service restarts (N1, T1, N2, T2, PA, PG; about 40 s presentation interruption each), read-only workload of about 55,000 requests over about 2.3 hours, root-shell read-only snapshots only inside those restarts, synthetic `synth-` PoP sessions, and no change to the mock Face Search configuration, no real model, no real face, no database purge, no SQLite durability change, no commit or push. The baseline stays frozen and rollback is `1795607988`."

## 11. Host validation of the harness (no device; `p1_mem/xt5_ab/host_validation_output/`)
* `host_validate.py` ran the full chain on the host against the real candidate-source `vm_api_server` (mock provider/detector, loopback only, shortened phases 8/25/8 s): arms N1, T1, N2, T2, PA (operator `MALLOC_ARENA_MAX=2`), PG (operator tunables `arena_max=3`); workload, 2 s sampler, `xt5_mem_snapshot_v2.sh` (run on the host process, read-only) and `analyze_alloc_ab.py`. All arms completed; server logs show the expected `mallopt` lines (applied / left to the operator / disabled).
* **Precedence verified on the host (glibc 2.39):** the `process_malloc` block reports `M_ARENA_MAX` source `operator`, not applied, in PA and PG, and the snapshot arena tables show 0 arenas in PA (limit 2) and 0 in PG (limit 3); tuned T1 shows 1 arena, untuned N1 3 arenas on this short run. glibc 2.31 on the player is **not** covered by this and is the point of arms PA/PG.
* Short-run result (not evidence for the device): T vs N p95 ratio 0.99 (CI95 0.94-1.08), A/A p95 spread 6.6 %, host CPU difference -0.3 points, post-phase RSS 10.4 vs 22.8 MB; the verdict logic returned `INCOMPLETE` because the host has no R arm, Argus/Weston fps or PoP data, as it should.
* `test_analysis.py` (synthetic data): 18 checks pass, including each failure path (latency +60 %, CPU +10 points, boot arm RSS 2x or eight 15 MB arenas, Argus fps 26, PoP 2/3, single arm = INCOMPLETE) and the regression below.
* **Defect found and fixed during validation:** the first analysis parser swallowed the next snapshot section when the arena table was empty and reported PA as having 12 arenas (false FAIL). Parser fixed, regression test added; the snapshot script itself was correct.
* Not exercised on the host: the PoP session thread (`--pop-sessions`, needs the player's PoP runtime), Argus/Weston fps, the BusyBox shell (the snapshot script was run with the host `sh` and checked with `sh -n`), the boot-launched arm.
